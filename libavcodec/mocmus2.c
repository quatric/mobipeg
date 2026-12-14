/*
 * MobiClip "mus2" audio decoder (Windows Mobile and Palm OS clips)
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
 * MobiClip mus2 audio.
 *
 * A CELP style speech codec for 16000 Hz, 128 samples to a block.  A block is 10, 12,
 * 14 or 20 bytes (chosen by two bits of the header) of little endian 16 bit words:
 *
 *   word 0      bits 15-9  the pitch lag: 127 starts the stream over (every block of a
 *                          stream may be one), 126 is no pitch, else the pitch pulse is
 *                          the excitation 127 - lag samples into the last 256
 *               bits 8-6   index of the factor the gain of the block before is multiplied by
 *               bits 5-0   index in the first of three codebooks
 *   word 1      bits 15-14 the position (0-3) of the first pulse
 *               bits 13-12 the pulse layout, which is also the size of the block
 *               bits 11-6, 5-0   indices in the second and third codebooks
 *   words 2-     the pulses.  Layout 0 has 42 3 bit pulses on every third sample (five
 *               in each of eight words, whose last bits are the 6 + 2 of the last two),
 *               layouts 1, 2 and 3 have 40, 32 or 24 pulses of 2 bits, eight to a word,
 *               on every third, fourth or fifth sample.  A pulse of n bits adds
 *               (2 * value + 1 - 2^n) * gain to the excitation.
 *
 * The vector the codebooks add up with the one of the block before is 8 reflection
 * coefficients (1.15 fixed point); they make a linear prediction filter of order 8
 * (1.14) by the step up recursion.  The filter of a block is the one of the block before
 * moving in four steps of 32 samples; the excitation is the pulses and a copy of the
 * past excitation at the pitch lag under a trapezoid window.  A block that restarts the
 * stream uses its filter for all of its samples and has no pitch pulse.
 *
 * The "Mus2" variant is two of them for stereo, with blocks alternating between the
 * channels.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "mocmus2_data.h"

#define MUS2_BLOCK_SAMPLES 128

typedef struct MocMus2Channel {
    int32_t exc[2][2 * MUS2_BLOCK_SAMPLES]; /* the excitation, kept for the pitch pulse */
    int32_t vector[8];                      /* the reflection coefficients of the last block */
    int32_t lpc[2][8];                      /* the filters of the last two blocks */
    int32_t ring[8];                        /* the last samples of the synthesis filter */
    int32_t gain;
    int     parity;
} MocMus2Channel;

typedef struct MocMus2Context {
    MocMus2Channel ch[2];
} MocMus2Context;

/* sizes of the blocks by their layout */
static const uint8_t mus2_size[4]     = { 20, 14, 12, 10 };
/* and the words and the distance between pulses of the 2 bit layouts */
static const uint8_t mus2_words[4]    = { 8, 5, 4, 3 };
static const uint8_t mus2_distance[4] = { 3, 3, 4, 5 };

/* the size of the block that starts at src, 0 if it is not all there */
static int block_size(const uint8_t *src, int size)
{
    int n;

    if (size < 4)
        return 0;
    n = mus2_size[(AV_RL16(src + 2) >> 12) & 3];
    return n <= size ? n : 0;
}

/* the player's multiply and add wrap around in 32 bits */
#define MUL(a, b) ((int32_t)((uint32_t)(a) * (uint32_t)(b)))
#define ADD(a, b) ((int32_t)((uint32_t)(a) + (uint32_t)(b)))

static void step_up(int32_t *v)
{
    int32_t t3, t4;

    t3 = MUL(v[0], v[1]);
    v[0] = ADD(v[0], t3 >> 15);
    t3 = MUL(v[1], v[2]);
    t4 = MUL(v[0], v[2]);
    v[0] = ADD(v[0], t3 >> 15);
    v[1] = ADD(v[1], t4 >> 15);
    t3 = MUL(v[2], v[3]);
    t4 = MUL(v[0], v[3]);
    v[0] = ADD(v[0], t3 >> 15);
    t3 = MUL(v[1], v[3]);
    v[2] = ADD(v[2], t4 >> 15);
    v[1] = ADD(v[1], t3 >> 15);
    t3 = MUL(v[3], v[4]);
    t4 = MUL(v[0], v[4]);
    v[0] = ADD(v[0], t3 >> 15);
    v[3] = ADD(v[3], t4 >> 15);
    t3 = MUL(v[2], v[4]);
    t4 = MUL(v[1], v[4]);
    v[1] = ADD(v[1], t3 >> 15);
    v[2] = ADD(v[2], t4 >> 15);
    t3 = MUL(v[4], v[5]);
    t4 = MUL(v[0], v[5]);
    v[0] = ADD(v[0], t3 >> 15);
    v[4] = ADD(v[4], t4 >> 15);
    t3 = MUL(v[3], v[5]);
    t4 = MUL(v[1], v[5]);
    v[1] = ADD(v[1], t3 >> 15);
    t3 = MUL(v[2], v[5]);
    v[3] = ADD(v[3], t4 >> 15);
    v[2] = ADD(v[2], t3 >> 15);
    t3 = MUL(v[5], v[6]);
    t4 = MUL(v[0], v[6]);
    v[0] = ADD(v[0], t3 >> 15);
    v[5] = ADD(v[5], t4 >> 15);
    t3 = MUL(v[4], v[6]);
    t4 = MUL(v[1], v[6]);
    v[1] = ADD(v[1], t3 >> 15);
    v[4] = ADD(v[4], t4 >> 15);
    t3 = MUL(v[3], v[6]);
    t4 = MUL(v[2], v[6]);
    v[2] = ADD(v[2], t3 >> 15);
    v[3] = ADD(v[3], t4 >> 15);
    t3 = MUL(v[6], v[7]);
    t4 = MUL(v[0], v[7]);
    v[0] = ADD(v[0], t3 >> 15);
    v[6] = ADD(v[6], t4 >> 15);
    t3 = MUL(v[5], v[7]);
    t4 = MUL(v[1], v[7]);
    v[1] = ADD(v[1], t3 >> 15);
    v[5] = ADD(v[5], t4 >> 15);
    t3 = MUL(v[4], v[7]);
    t4 = MUL(v[2], v[7]);
    v[2] = ADD(v[2], t3 >> 15);
    t3 = MUL(v[3], v[7]);
    v[4] = ADD(v[4], t4 >> 15);
    v[3] = ADD(v[3], t3 >> 15);
}

/* the synthesis filter over n samples of the excitation x */
static void synth(MocMus2Channel *c, const int32_t *a, const int32_t *x, int32_t *y, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t acc = (uint32_t)x[i] << 14;

        for (int k = 0; k < 8; k++)
            acc += (uint32_t)a[k] * (uint32_t)c->ring[7 - k];
        y[i] = (int32_t)acc >> 14;
        memmove(c->ring, c->ring + 1, 7 * sizeof(c->ring[0]));
        c->ring[7] = y[i];
    }
}

/* one block, whose size block_size() has checked; 128 samples to dst */
static void decode_block(MocMus2Channel *c, const uint8_t *src, int16_t *dst, int stride)
{
    const int lag    = AV_RL16(src) >> 9;
    const int hw2    = AV_RL16(src + 2);
    const int layout = (hw2 >> 12) & 3;
    const int intra  = lag == 127;
    const int phase  = hw2 >> 14;
    int32_t *hist, *old, *out, *x;
    int32_t v[8], lpc[8], y[MUS2_BLOCK_SAMPLES], gain, step, bias;
    int p = intra ? 1 : c->parity;

    if (intra) {
        c->gain   = MUS2_GAIN0;
        c->parity = 1;
        memset(c->ring, 0, sizeof(c->ring));
        p = 1;
    }
    hist = c->exc[p];                   /* this block's excitation, after the history */
    old  = c->exc[p ^ 1];               /* the block before it */
    x    = hist + MUS2_BLOCK_SAMPLES;

    if (intra) {
        memset(x, 0, MUS2_BLOCK_SAMPLES * sizeof(*x));
    } else {
        memcpy(hist, old + MUS2_BLOCK_SAMPLES, MUS2_BLOCK_SAMPLES * sizeof(*hist));
        if (lag == 126) {
            memset(x, 0, MUS2_BLOCK_SAMPLES * sizeof(*x));
        } else {
            const int32_t *s = old + 127 - lag;

            x[0] = s[0] >> 4;
            for (int i = 1; i < 7; i++)
                x[i] = MUL(s[i], i + 1) >> 4;
            for (int i = 7; i < 121; i++)
                x[i] = s[i] >> 1;
            for (int i = 121; i < 127; i++)
                x[i] = MUL(s[i], 128 - i) >> 4;
            x[127] = s[127] >> 4;
        }
    }

    gain = c->gain = MUL(mus2_gain[(AV_RL16(src) >> 6) & 7], c->gain) >> 13;

    /* the pulses */
    step = ADD(gain, gain);
    if (layout) {
        const uint8_t *q = src + 4;

        bias = (int32_t)(0u - (uint32_t)MUL(3, gain));
        for (int w = 0; w < mus2_words[layout]; w++, q += 2) {
            const int word = AV_RL16(q);

            for (int j = 0; j < 8; j++) {
                const int pos = phase + mus2_distance[layout] * (8 * w + j);

                x[pos] = (int32_t)((uint32_t)x[pos] + MUL(step, (word >> (14 - 2 * j)) & 3) + bias);
            }
        }
    } else {
        const uint8_t *q = src + 4;
        unsigned bits = 0;
        int pos = phase;

        bias = (int32_t)(0u - (uint32_t)MUL(7, gain));
        for (int w = 0; w < 8; w++, q += 2) {
            const int word = AV_RL16(q);

            for (int j = 0; j < 5; j++, pos += 3)
                x[pos] = (int32_t)((uint32_t)x[pos] + MUL(step, (word >> (13 - 3 * j)) & 7) + bias);
            bits = (bits << 1) | (word & 1);
        }
        x[pos]     = (int32_t)((uint32_t)x[pos]     + MUL(step, (bits >> 5) & 7) + bias);
        x[pos + 3] = (int32_t)((uint32_t)x[pos + 3] + MUL(step, (bits >> 2) & 7) + bias);
    }

    /* the filter */
    for (int k = 0; k < 8; k++)
        v[k] = intra ? mus2_base[k] : c->vector[k];
    for (int k = 0; k < 8; k++)
        v[k] = ADD(v[k], mus2_cb0[8 * (AV_RL16(src) & 63) + k] +
                         mus2_cb1[8 * ((hw2 >> 6) & 63) + k] +
                         mus2_cb2[8 * (hw2 & 63) + k]);
    memcpy(c->vector, v, sizeof(v));
    step_up(v);
    for (int k = 0; k < 8; k++)
        lpc[k] = -(v[k] >> 1);

    if (intra) {
        memcpy(c->lpc[1], lpc, sizeof(lpc));
        synth(c, lpc, x, y, MUS2_BLOCK_SAMPLES);
        /* the player writes the samples over the oldest excitation of the other buffer */
        memcpy(c->exc[0], y, sizeof(y));
        out = c->exc[0];
    } else {
        const int32_t *prev = c->lpc[p ^ 1];     /* the filter of the block before */
        int32_t mid[8], a[8];

        memcpy(c->lpc[p], lpc, sizeof(lpc));
        for (int k = 0; k < 8; k++)
            mid[k] = ADD(lpc[k], prev[k]) >> 1;
        for (int k = 0; k < 8; k++)
            a[k] = ADD(mid[k], prev[k]) >> 1;
        synth(c, a, x, y, 32);
        synth(c, mid, x + 32, y + 32, 32);
        for (int k = 0; k < 8; k++)
            a[k] = ADD(mid[k], lpc[k]) >> 1;
        synth(c, a, x + 64, y + 64, 32);
        synth(c, lpc, x + 96, y + 96, 32);
        memcpy(old, y, sizeof(y));
        out = old;
    }
    c->parity ^= 1;

    for (int i = 0; i < MUS2_BLOCK_SAMPLES; i++)
        dst[i * stride] = av_clip_int16(out[i]);
}

static av_cold int mus2_init(AVCodecContext *avctx)
{
    if (avctx->ch_layout.nb_channels != 1 && avctx->ch_layout.nb_channels != 2)
        return AVERROR_INVALIDDATA;
    avctx->sample_fmt = AV_SAMPLE_FMT_S16;
    if (avctx->sample_rate <= 0)
        avctx->sample_rate = 16000;
    avctx->frame_size = MUS2_BLOCK_SAMPLES;
    return 0;
}

static int mus2_decode(AVCodecContext *avctx, AVFrame *frame,
                       int *got_frame, AVPacket *pkt)
{
    MocMus2Context *s = avctx->priv_data;
    const int channels = avctx->ch_layout.nb_channels;
    int blocks = 0, size, ret;

    /* the blocks, then perhaps two bytes that pad the chunk to a multiple of four */
    for (int pos = 0; (size = block_size(pkt->data + pos, pkt->size - pos)); pos += size)
        blocks++;
    blocks -= blocks % channels;
    if (!blocks)
        return AVERROR_INVALIDDATA;

    frame->nb_samples = blocks / channels * MUS2_BLOCK_SAMPLES;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    for (int b = 0, pos = 0; b < blocks; b++, pos += size) {
        const int ch = b % channels;
        int16_t *dst = (int16_t *)frame->data[0] + ch +
                       (b / channels) * MUS2_BLOCK_SAMPLES * channels;

        size = block_size(pkt->data + pos, pkt->size - pos);
        decode_block(&s->ch[ch], pkt->data + pos, dst, channels);
    }
    *got_frame = 1;
    return pkt->size;
}

static av_cold void mus2_flush(AVCodecContext *avctx)
{
    MocMus2Context *s = avctx->priv_data;

    memset(s->ch, 0, sizeof(s->ch));
}

const FFCodec ff_mocmus2_decoder = {
    .p.name         = "mocmus2",
    CODEC_LONG_NAME("MobiClip mus2"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_MOCMUS2,
    .priv_data_size = sizeof(MocMus2Context),
    .init           = mus2_init,
    .flush          = mus2_flush,
    FF_CODEC_DECODE_CB(mus2_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16),
};
