/*
 * M3 Movie Player GBS audio decoder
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
 * Decoder for the .gbs audio of M3 Movie Converter 1.x (layout read from
 * ArcheyChen/ReXtal_GBA_M3_video_decoder, whose licence is non-commercial
 * copyleft; this is a separate implementation).
 *
 * Audio is a series of fixed size blocks, each decoded from the state in its
 * own header. There are five modes (extradata byte 0):
 *   0  stereo, 4 bit IMA, 0x400 byte blocks, 8 byte header (two states), a
 *      byte holds the left (low nibble) and right (high) code
 *   1  mono, 3 bit, 0x400 byte blocks, eight codes in three bytes (read as a
 *      big endian 24 bit number, first code in the low bits)
 *   2  mono, 4 bit IMA, 0x200 byte blocks, low nibble first
 *   3  mono, 2 bit, 0x200 byte blocks, four codes a byte, low bits first
 *   4  as 3 with 0x100 byte blocks
 * A header is u16 predictor, u16 step index. Modes 0 and 2 store the
 * predictor offset by 0x8000; 1, 3 and 4 keep it as an unsigned 16 bit
 * number that is centred only on output. Output is the 16 bit value (the
 * player keeps its top 8 bits).
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "m3gbs_data.h"

static const int8_t idx4[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int8_t idx3[8]  = { -1, -1, 2, 6, -1, -1, 2, 6 };

typedef struct M3GBSContext {
    int mode;
    int block, hdr, channels;
} M3GBSContext;

typedef struct Chan {
    int pred, idx;
} Chan;

static int dec4(Chan *c, int code)
{
    c->pred = av_clip_int16(c->pred + m3gbs_diff4[c->idx * 16 + code]);
    c->idx  = av_clip(c->idx + idx4[code], 0, 88);
    return c->pred;
}

static int dec3(Chan *c, int code)
{
    int step = m3gbs_step[c->idx], diff = step >> 2;

    if (code & 2)
        diff += step;
    if (code & 1)
        diff += step >> 1;
    c->pred = av_clip_uintp2(c->pred + ((code & 4) ? -diff : diff), 16);
    c->idx  = av_clip(c->idx + idx3[code & 7], 0, 88);
    return c->pred - 0x8000;
}

static int dec2(Chan *c, int code)
{
    int t = FFMIN(code + c->idx, 352);

    c->pred = av_clip_uintp2(c->pred + m3gbs_delta2[t], 16);
    if (code & 1)
        c->idx = FFMIN(c->idx + 4, 352);
    else
        c->idx = FFMAX(c->idx - 4, 0);
    return c->pred - 0x8000;
}

static av_cold int m3gbs_init(AVCodecContext *avctx)
{
    M3GBSContext *s = avctx->priv_data;

    if (avctx->extradata_size < 1 || avctx->extradata[0] > 4)
        return AVERROR_INVALIDDATA;
    s->mode = avctx->extradata[0];
    switch (s->mode) {
    case 0:  s->block = 0x400; s->hdr = 8; s->channels = 2; break;
    case 1:  s->block = 0x400; s->hdr = 4; s->channels = 1; break;
    case 2:  s->block = 0x200; s->hdr = 4; s->channels = 1; break;
    case 3:  s->block = 0x200; s->hdr = 4; s->channels = 1; break;
    default: s->block = 0x100; s->hdr = 4; s->channels = 1; break;
    }
    if (avctx->ch_layout.nb_channels != s->channels)
        return AVERROR_INVALIDDATA;
    avctx->block_align = s->block;
    avctx->sample_fmt  = AV_SAMPLE_FMT_S16;
    return 0;
}

static int samples_per_block(const M3GBSContext *s)
{
    int data = s->block - s->hdr;

    switch (s->mode) {
    case 0:  return data;
    case 1:  return data / 3 * 8;
    case 2:  return data * 2;
    default: return data * 4;
    }
}

static int m3gbs_decode(AVCodecContext *avctx, AVFrame *frame,
                        int *got_frame, AVPacket *pkt)
{
    M3GBSContext *s = avctx->priv_data;
    const int blocks = pkt->size / s->block, spb = samples_per_block(s);
    int16_t *out;
    int ret;

    if (!blocks || pkt->size % s->block)
        return AVERROR_INVALIDDATA;
    frame->nb_samples = blocks * spb;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    out = (int16_t *)frame->data[0];

    for (int b = 0; b < blocks; b++) {
        const uint8_t *blk = pkt->data + b * s->block, *d = blk + s->hdr;
        const int n = s->block - s->hdr;
        Chan l, r = { 0, 0 };

        if (s->mode == 0) {
            l.pred = (int16_t)(AV_RL16(blk) - 0x8000);
            l.idx  = FFMIN(AV_RL16(blk + 2), 88);
            r.pred = (int16_t)(AV_RL16(blk + 4) - 0x8000);
            r.idx  = FFMIN(AV_RL16(blk + 6), 88);
            for (int i = 0; i < n; i++) {
                *out++ = dec4(&l, d[i] & 15);
                *out++ = dec4(&r, d[i] >> 4);
            }
            continue;
        }
        l.pred = AV_RL16(blk);
        l.idx  = AV_RL16(blk + 2);
        if (s->mode == 2) {
            l.pred = (int16_t)(l.pred - 0x8000);
            l.idx  = FFMIN(l.idx, 88);
            for (int i = 0; i < n; i++) {
                *out++ = dec4(&l, d[i] & 15);
                *out++ = dec4(&l, d[i] >> 4);
            }
        } else if (s->mode == 1) {
            l.idx = FFMIN(l.idx, 88);
            for (int i = 0; i + 3 <= n; i += 3) {
                unsigned v = d[i] << 16 | d[i + 1] << 8 | d[i + 2];

                for (int k = 0; k < 8; k++)
                    *out++ = dec3(&l, (v >> (3 * k)) & 7);
            }
        } else {
            l.idx = FFMIN(l.idx, 352);
            for (int i = 0; i < n; i++)
                for (int k = 0; k < 4; k++)
                    *out++ = dec2(&l, (d[i] >> (2 * k)) & 3);
        }
    }
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_m3gbs_decoder = {
    .p.name         = "m3gbs",
    CODEC_LONG_NAME("M3 Movie Player GBS audio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_M3GBS,
    .priv_data_size = sizeof(M3GBSContext),
    .init           = m3gbs_init,
    FF_CODEC_DECODE_CB(m3gbs_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16),
};
