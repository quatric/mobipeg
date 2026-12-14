/*
 * vid2gba video and audio decoders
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
 * Decoders for the video and audio of vid2gba cartridges
 * (https://github.com/BrandonKowalski/vid2gba, MIT).
 *
 * Video: every record updates 2x2 blocks of an 8 bit paletted 240x160 page
 * from a per-record codebook of four palette indices; two pages alternate, so
 * a block left alone keeps what the frame before the previous one drew. A
 * record with bit 1 set starts a group of pictures and carries the 256 entry
 * RGB555 palette. The packet is exactly one record.
 *
 * Audio: IMA ADPCM in independent blocks, 2048 samples in vid2gba and one
 * VBlank's worth on the VMKFS carts (the block size is block_align). Each
 * block starts with a 4 byte state (predictor, step index) that is not itself
 * a sample, so the ordinary IMA WAV decoder, which emits it, cannot be used.
 */

#include "libavutil/intreadwrite.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

#define V2G_PAGE_W 240
#define V2G_PAGE_H 160

#define V2G_AUDIO_BLOCK_SAMPLES 2048
#define V2G_AUDIO_BLOCK_BYTES   (4 + V2G_AUDIO_BLOCK_SAMPLES / 2)

typedef struct V2GVideoContext {
    uint8_t  page[2][V2G_PAGE_W * V2G_PAGE_H];
    uint8_t  pal[256][3];
    int      x_off, y_off;
    unsigned count;
} V2GVideoContext;

static av_cold int v2g_video_init(AVCodecContext *avctx)
{
    V2GVideoContext *s = avctx->priv_data;

    if (avctx->extradata_size < 4)
        return AVERROR_INVALIDDATA;
    s->x_off = AV_RL16(avctx->extradata);
    s->y_off = AV_RL16(avctx->extradata + 2);

    if (avctx->width < 2 || avctx->height < 2 ||
        (avctx->width | avctx->height) & 1 ||
        s->x_off + avctx->width  > V2G_PAGE_W ||
        s->y_off + avctx->height > V2G_PAGE_H)
        return AVERROR_INVALIDDATA;

    avctx->pix_fmt = AV_PIX_FMT_RGB24;
    return 0;
}

static inline void v2g_expand(uint8_t *dst, unsigned c)
{
    for (int i = 0; i < 3; i++) {
        unsigned v = (c >> (5 * i)) & 31;
        dst[i] = (v << 3) | (v >> 2);
    }
}

static int v2g_video_decode(AVCodecContext *avctx, AVFrame *frame,
                            int *got_frame, AVPacket *pkt)
{
    V2GVideoContext *s = avctx->priv_data;
    const uint8_t *d = pkt->data;
    const int size = pkt->size;
    const int w = avctx->width, h = avctx->height;
    const int bw = w / 2, total = bw * (h / 2);
    uint8_t pal[256][3];
    int have_pal, cb_len, p = 4, b = 0, ret;
    const uint8_t *cb;
    uint8_t *page = s->page[s->count & 1];

    if (size < 4)
        return AVERROR_INVALIDDATA;
    have_pal = d[0] & 2;
    cb_len   = AV_RL16(d + 2);
    if (cb_len > 256)
        return AVERROR_INVALIDDATA;
    if (have_pal) {
        if (size < p + 512)
            return AVERROR_INVALIDDATA;
        for (int i = 0; i < 256; i++)
            v2g_expand(pal[i], AV_RL16(d + p + 2 * i));
        p += 512;
    }
    if (size - p < cb_len * 4)
        return AVERROR_INVALIDDATA;
    cb = d + p;
    p += cb_len * 4;

    while (b < total) {
        int op;

        if (p >= size)
            return AVERROR_INVALIDDATA;
        op = d[p++];
        if (op < 0x80) {
            b += op + 1;
            continue;
        }
        op -= 0x7f;
        if (b + op > total || size - p < op)
            return AVERROR_INVALIDDATA;
        for (; op; op--, b++) {
            int idx = d[p++];
            const uint8_t *e;
            uint8_t *dst;

            if (idx >= cb_len)
                return AVERROR_INVALIDDATA;
            e   = cb + idx * 4;
            dst = page + (s->y_off + (b / bw) * 2) * V2G_PAGE_W +
                  s->x_off + (b % bw) * 2;
            dst[0]              = e[0];
            dst[1]              = e[1];
            dst[V2G_PAGE_W]     = e[2];
            dst[V2G_PAGE_W + 1] = e[3];
        }
    }

    if (have_pal)
        memcpy(s->pal, pal, sizeof(pal));
    s->count++;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < h; y++) {
        const uint8_t *src = page + (s->y_off + y) * V2G_PAGE_W + s->x_off;
        uint8_t *out = frame->data[0] + y * frame->linesize[0];

        for (int x = 0; x < w; x++)
            memcpy(out + 3 * x, s->pal[src[x]], 3);
    }
    if (have_pal) {
        frame->pict_type = AV_PICTURE_TYPE_I;
        frame->flags    |= AV_FRAME_FLAG_KEY;
    } else {
        frame->pict_type = AV_PICTURE_TYPE_P;
    }
    *got_frame = 1;
    return size;
}

static const int16_t v2g_steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41,
    45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190,
    209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499,
    2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
    8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385,
    24623, 27086, 29794, 32767,
};

static const int8_t v2g_index[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8,
};

static av_cold int v2g_audio_init(AVCodecContext *avctx)
{
    if (avctx->ch_layout.nb_channels != 1)
        return AVERROR_INVALIDDATA;
    /* a block is the 4 byte state and its nibbles; 1028 bytes (2048 samples)
     * in vid2gba, 4 + samples per VBlank / 2 on the VMKFS carts */
    if (!avctx->block_align)
        avctx->block_align = V2G_AUDIO_BLOCK_BYTES;
    if (avctx->block_align < 8 || avctx->block_align > (1 << 20))
        return AVERROR_INVALIDDATA;
    avctx->sample_fmt = AV_SAMPLE_FMT_S16;
    return 0;
}

static int v2g_audio_decode(AVCodecContext *avctx, AVFrame *frame,
                            int *got_frame, AVPacket *pkt)
{
    const int block_bytes   = avctx->block_align;
    const int block_samples = (block_bytes - 4) * 2;
    const int blocks        = pkt->size / block_bytes;
    int16_t *out;
    int ret;

    if (!blocks || pkt->size % block_bytes)
        return AVERROR_INVALIDDATA;
    for (int i = 0; i < blocks; i++)
        if (pkt->data[i * block_bytes + 2] > 88)
            return AVERROR_INVALIDDATA;

    frame->nb_samples = blocks * block_samples;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    out = (int16_t *)frame->data[0];

    for (int i = 0; i < blocks; i++) {
        const uint8_t *blk = pkt->data + i * block_bytes;
        int pred  = (int16_t)AV_RL16(blk);
        int index = blk[2];

        for (int j = 0; j < block_samples; j++) {
            int nib  = (blk[4 + j / 2] >> (4 * (j & 1))) & 15;
            int step = v2g_steps[index];
            int diff = step >> 3;

            if (nib & 4)
                diff += step;
            if (nib & 2)
                diff += step >> 1;
            if (nib & 1)
                diff += step >> 2;
            pred += (nib & 8) ? -diff : diff;
            pred  = av_clip_int16(pred);
            index = av_clip(index + v2g_index[nib], 0, 88);
            *out++ = pred;
        }
    }
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_vid2gba_decoder = {
    .p.name         = "vid2gba",
    CODEC_LONG_NAME("vid2gba cartridge video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_VID2GBA,
    .priv_data_size = sizeof(V2GVideoContext),
    .init           = v2g_video_init,
    FF_CODEC_DECODE_CB(v2g_video_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
};

const FFCodec ff_vid2gba_audio_decoder = {
    .p.name         = "vid2gba_audio",
    CODEC_LONG_NAME("vid2gba / VMKFS cartridge IMA ADPCM audio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_VID2GBA_AUDIO,
    .init           = v2g_audio_init,
    FF_CODEC_DECODE_CB(v2g_audio_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16),
};
