/*
 * GBAV video decoder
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
 * Lesser General Public License as published by the Free Software
 * Foundation; either version 2.1 of the License, or (at your option)
 * any later version.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * Decoder for the video of the .gba ROMs of soaresden/GbaVideo (the layout
 * was read from its sources; nothing is copied).
 *
 * The picture is cut into 4x4 blocks, each one of: taken from the previous
 * picture, one 2x2 pattern from a 256 entry codebook enlarged to 4x4, four
 * 2x2 patterns from a second codebook, or one flat colour. A record may
 * replace either codebook (key pictures replace both); the codebooks stay
 * until replaced. Two 160x128 pages alternate, the new picture is written to
 * the one the previous picture is not on. Pixels are GBA BGR555.
 */

#include "libavutil/intreadwrite.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

#define GBAV_PAGE_W 160
#define GBAV_PAGE_H 128

enum {
    GBAV_SKIP, GBAV_V1, GBAV_V4, GBAV_FILL,
};

typedef struct GBAVContext {
    uint16_t page[2][GBAV_PAGE_W * GBAV_PAGE_H];
    uint16_t cb1[256 * 4], cb4[256 * 4];
    int      cur;                   /* page holding the last picture */
} GBAVContext;

static av_cold int gbav_init(AVCodecContext *avctx)
{
    if (avctx->width < 4 || avctx->width > GBAV_PAGE_W || avctx->width & 3 ||
        avctx->height < 4 || avctx->height > GBAV_PAGE_H || avctx->height & 3)
        return AVERROR_INVALIDDATA;
    avctx->pix_fmt = AV_PIX_FMT_BGR555LE;
    return 0;
}

static int gbav_decode(AVCodecContext *avctx, AVFrame *frame,
                       int *got_frame, AVPacket *pkt)
{
    GBAVContext *s = avctx->priv_data;
    const uint8_t *d = pkt->data;
    const int size = pkt->size;
    const int bw = avctx->width >> 2, bh = avctx->height >> 2, nb = bw * bh;
    uint16_t *dst = s->page[s->cur ^ 1];
    const uint16_t *ref = s->page[s->cur];
    int flags, p = 2, pay, ret;

    if (size < 2)
        return AVERROR_INVALIDDATA;
    flags = AV_RL16(d);
    for (int i = 0; i < 2; i++) {
        uint16_t *cb = i ? s->cb1 : s->cb4;
        int n;

        if (!(flags & (1 << i)))
            continue;
        if (size - p < 2)
            return AVERROR_INVALIDDATA;
        n  = AV_RL16(d + p);
        p += 2;
        if (n > 256 || size - p < n * 8)
            return AVERROR_INVALIDDATA;
        for (int j = 0; j < n * 4; j++, p += 2)
            cb[j] = AV_RL16(d + p);
    }

    if (size - p < (nb + 3) >> 2)
        return AVERROR_INVALIDDATA;
    pay = p + ((nb + 3) >> 2);

    for (int bi = 0; bi < nb; bi++) {
        int t = (d[p + (bi >> 2)] >> ((bi & 3) * 2)) & 3;
        int o = (bi / bw) * 4 * GBAV_PAGE_W + (bi % bw) * 4;

        switch (t) {
        case GBAV_SKIP:
            for (int y = 0; y < 4; y++)
                memcpy(dst + o + y * GBAV_PAGE_W, ref + o + y * GBAV_PAGE_W, 4 * sizeof(*dst));
            break;
        case GBAV_V1: {
            const uint16_t *c;

            if (pay >= size)
                return AVERROR_INVALIDDATA;
            c = s->cb1 + d[pay++] * 4;
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++)
                    dst[o + y * GBAV_PAGE_W + x] = c[(y >> 1) * 2 + (x >> 1)];
            break;
        }
        case GBAV_V4:
            if (size - pay < 4)
                return AVERROR_INVALIDDATA;
            for (int q = 0; q < 4; q++) {
                const uint16_t *c = s->cb4 + d[pay++] * 4;
                uint16_t *qo = dst + o + (q >> 1) * 2 * GBAV_PAGE_W + (q & 1) * 2;

                qo[0] = c[0];
                qo[1] = c[1];
                qo[GBAV_PAGE_W]     = c[2];
                qo[GBAV_PAGE_W + 1] = c[3];
            }
            break;
        default: {
            uint16_t col;

            if (size - pay < 2)
                return AVERROR_INVALIDDATA;
            col  = AV_RL16(d + pay);
            pay += 2;
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++)
                    dst[o + y * GBAV_PAGE_W + x] = col;
        }
        }
    }
    s->cur ^= 1;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < avctx->height; y++)
        for (int x = 0; x < avctx->width; x++)
            AV_WL16(frame->data[0] + y * frame->linesize[0] + 2 * x,
                    dst[y * GBAV_PAGE_W + x]);
    /* a picture that replaces both codebooks is a key picture */
    if ((flags & 3) == 3) {
        frame->pict_type = AV_PICTURE_TYPE_I;
        frame->flags    |= AV_FRAME_FLAG_KEY;
    } else {
        frame->pict_type = AV_PICTURE_TYPE_P;
    }
    *got_frame = 1;
    return size;
}

const FFCodec ff_gbav_decoder = {
    .p.name         = "gbav",
    CODEC_LONG_NAME("GbaVideo cartridge video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_GBAV,
    .priv_data_size = sizeof(GBAVContext),
    .init           = gbav_init,
    FF_CODEC_DECODE_CB(gbav_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_BGR555LE),
};
