/*
 * MobiClip "mus1" audio decoder (Symbian, Windows Mobile and Palm OS clips)
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * MobiClip mus1 audio.
 *
 * A block is 40 bytes, ten little endian 32 bit words read from the most
 * significant bit, and codes 256 mono samples:
 *
 *   word 0      reflection coefficients of the stages 0, 1, 2, 3, 4, 6 and 7 of an
 *               8 stage lattice filter, as indices of 6, 6, 5, 5, 4, 3 and 3 bits
 *   word 1      the gain index (6 bits) of the four sub-blocks of 64 samples, last
 *               sub-block first, then their pulse phases (2 bits each, first first)
 *   words 2-9   84 pulse levels of 3 bits, 21 per sub-block.  Each pair of words has
 *               ten in the first, ten in the second, and one made of the two spare
 *               bits at the end of the first and the next to last bit of the second.
 *               The last bit of the four second words, in order, is the index of the
 *               reflection coefficient of stage 5.
 *
 * A sub-block is its phase (0 to 3) zeros, then the 21 pulses at every third sample
 * (the level of the pulse in the scale table of the gain index) and zeros up to 64
 * samples.  That excitation goes through the lattice (all pole, 1.15 fixed point)
 * and a one pole filter with the coefficient 28180/32768 and the output is doubled
 * and saturated.
 *
 * The "Mus1" variant is two of them for stereo, whose blocks alternate between the
 * channels.  Everything is 44100 Hz.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "mocmus1_data.h"

#define MUS1_BLOCK_BYTES   40
#define MUS1_BLOCK_SAMPLES 256

typedef struct MocMus1Channel {
    int32_t lattice[8];
    int32_t y;
} MocMus1Channel;

typedef struct MocMus1Context {
    MocMus1Channel ch[2];
} MocMus1Context;

static av_cold int mus1_init(AVCodecContext *avctx)
{
    if (avctx->ch_layout.nb_channels != 1 && avctx->ch_layout.nb_channels != 2)
        return AVERROR_INVALIDDATA;
    avctx->sample_fmt = AV_SAMPLE_FMT_S16;
    if (avctx->sample_rate <= 0)
        avctx->sample_rate = 44100;
    avctx->frame_size = MUS1_BLOCK_SAMPLES;
    return 0;
}

/* the player's multiply and add wrap around in 32 bits */
static inline int32_t mac(int32_t a, int32_t b, int32_t c)
{
    return (int32_t)((uint32_t)a * (uint32_t)b + (uint32_t)c);
}

static void decode_block(MocMus1Channel *c, const uint8_t *src, int16_t *dst, int stride)
{
    uint32_t w[10];
    int32_t k[8], excitation[MUS1_BLOCK_SAMPLES];
    unsigned gain[4], phase[4], pulse[84], k5 = 0;
    int n = 0;

    for (int i = 0; i < 10; i++)
        w[i] = AV_RL32(src + 4 * i);

    k[0] = mus1_k0[w[0] >> 26];
    k[1] = mus1_k0[(w[0] >> 20) & 63];
    k[2] = mus1_k2[(w[0] >> 15) & 31];
    k[3] = mus1_k3[(w[0] >> 10) & 31];
    k[4] = mus1_k4[(w[0] >> 6) & 15];
    k[6] = mus1_k6[(w[0] >> 3) & 7];
    k[7] = mus1_k7[w[0] & 7];

    for (int s = 0; s < 4; s++) {
        gain[s]  = (w[1] >> (8 + 6 * s)) & 63;
        phase[s] = (w[1] >> (2 * s)) & 3;
    }
    for (int i = 2; i < 10; i++) {
        for (int j = 0; j < 10; j++)
            pulse[n++] = (w[i] >> (29 - 3 * j)) & 7;
        if (i & 1) {
            pulse[n++] = ((w[i - 1] & 3) << 1) | ((w[i] >> 1) & 1);
            k5 = (k5 << 1) | (w[i] & 1);
        }
    }
    k[5] = mus1_k5[k5];

    for (int s = 0; s < 4; s++) {
        const int16_t *scale = mus1_gain + 8 * gain[s];
        int32_t *x = excitation + 64 * s;

        memset(x, 0, 64 * sizeof(*x));
        for (int i = 0; i < 21; i++)
            x[phase[s] + 3 * i] = scale[pulse[21 * s + i]];
    }

    for (int i = 0; i < MUS1_BLOCK_SAMPLES; i++) {
        int32_t f = excitation[i];

        for (int j = 7; j >= 0; j--) {
            f = (int32_t)((uint32_t)f - (uint32_t)(mac(k[j], c->lattice[j], 0x4000) >> 15));
            /* the player also writes a ninth cell that nothing reads */
            if (j < 7)
                c->lattice[j + 1] = (int32_t)((uint32_t)c->lattice[j] +
                                              (uint32_t)(mac(k[j], f, 0x4000) >> 15));
        }
        c->lattice[0] = f;
        c->y = (int32_t)((uint32_t)f + (uint32_t)(mac(28180, c->y, 0x4000) >> 15));
        dst[i * stride] = av_clip_int16((int32_t)((uint32_t)c->y * 2));
    }
}

static int mus1_decode(AVCodecContext *avctx, AVFrame *frame,
                       int *got_frame, AVPacket *pkt)
{
    MocMus1Context *s = avctx->priv_data;
    const int channels = avctx->ch_layout.nb_channels;
    const int blocks = pkt->size / MUS1_BLOCK_BYTES;
    int ret;

    if (blocks < channels || blocks % channels)
        return AVERROR_INVALIDDATA;

    frame->nb_samples = blocks / channels * MUS1_BLOCK_SAMPLES;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    for (int b = 0; b < blocks; b++) {
        const int c = b % channels;
        int16_t *dst = (int16_t *)frame->data[0] + c + (b / channels) * MUS1_BLOCK_SAMPLES * channels;

        decode_block(&s->ch[c], pkt->data + b * MUS1_BLOCK_BYTES, dst, channels);
    }
    *got_frame = 1;
    return blocks * MUS1_BLOCK_BYTES;
}

static av_cold void mus1_flush(AVCodecContext *avctx)
{
    MocMus1Context *s = avctx->priv_data;

    memset(s->ch, 0, sizeof(s->ch));
}

const FFCodec ff_mocmus1_decoder = {
    .p.name         = "mocmus1",
    CODEC_LONG_NAME("MobiClip mus1"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_MOCMUS1,
    .priv_data_size = sizeof(MocMus1Context),
    .init           = mus1_init,
    .flush          = mus1_flush,
    FF_CODEC_DECODE_CB(mus1_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16),
};
