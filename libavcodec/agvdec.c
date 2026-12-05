/*
 * AGV1 (EZ-Flash GBA video player) decoder
 * Copyright (c) 2026 quatric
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
 * AGV1 video, as played by the GBA Video Studio / EZ-Flash players of
 * https://gbavideo.github.io (decode_agv_frame() in player_sd.c).
 *
 * A frame is 240x160 BGR555 in 2400 4x4 cells, raster order. It opens with
 * 600 bytes of 2-bit cell modes (four cells a byte, low bits first), then
 * little-endian 16-bit words in cell order:
 *   0  no words: keep the cell (inter frame) or fill it with the last
 *      colour written (keyframe)
 *   1  one colour: fill
 *   2  c0, c1, mask: pixel i is c1 when bit i is set
 *   3  four colours, then two words of 2-bit indices (pixels 0-7, 8-15)
 * The "last colour" is the fill colour, c0, or the fourth colour.
 */

#include "libavutil/common.h"

#include "agv.h"
#include "avcodec.h"
#include "bytestream.h"
#include "codec_internal.h"
#include "decode.h"

typedef struct AGVDecContext {
    AVFrame *frame;
} AGVDecContext;

static av_cold int agv_decode_init(AVCodecContext *avctx)
{
    AGVDecContext *s = avctx->priv_data;
    int ret;

    avctx->pix_fmt = AV_PIX_FMT_BGR555LE;
    if ((ret = ff_set_dimensions(avctx, AGV_WIDTH, AGV_HEIGHT)) < 0)
        return ret;
    s->frame = av_frame_alloc();
    return s->frame ? 0 : AVERROR(ENOMEM);
}

static int agv_decode_frame(AVCodecContext *avctx, AVFrame *rframe,
                            int *got_frame, AVPacket *avpkt)
{
    AGVDecContext *s = avctx->priv_data;
    AVFrame *f = s->frame;
    int key = !!(avpkt->flags & AV_PKT_FLAG_KEY);
    GetByteContext gb;
    uint16_t last = 0;
    int ret;

    if (avpkt->size < AGV_MODE_BYTES)
        return AVERROR_INVALIDDATA;
    if (!f->data[0] && !key)
        av_log(avctx, AV_LOG_WARNING, "inter frame without a keyframe\n");
    if ((ret = ff_reget_buffer(avctx, f, 0)) < 0)
        return ret;

    bytestream2_init(&gb, avpkt->data + AGV_MODE_BYTES, avpkt->size - AGV_MODE_BYTES);
    for (int i = 0; i < AGV_CELLS; i++) {
        int mode = avpkt->data[i >> 2] >> ((i & 3) * 2) & 3;
        uint16_t *dst = (uint16_t *)(f->data[0] + (i / AGV_CELLS_W) * 4 * f->linesize[0]) +
                        (i % AGV_CELLS_W) * 4;
        uint16_t pal[4];
        unsigned idx;

        switch (mode) {
        case 0:
            if (!key)
                continue;
            pal[0] = last;
            idx = 0;
            break;
        case 1:
            pal[0] = last = bytestream2_get_le16(&gb);
            idx = 0;
            break;
        case 2: {
            unsigned mask;
            pal[0] = last = bytestream2_get_le16(&gb);
            pal[1] = bytestream2_get_le16(&gb);
            mask = bytestream2_get_le16(&gb);
            idx = 0;
            for (int k = 0; k < 16; k++)
                idx |= (mask >> k & 1) << (2 * k);
            break;
        }
        default:
            for (int k = 0; k < 4; k++)
                pal[k] = bytestream2_get_le16(&gb);
            last = pal[3];
            idx  = bytestream2_get_le16(&gb);
            idx |= bytestream2_get_le16(&gb) << 16;
            break;
        }
        for (int y = 0; y < 4; y++) {
            uint16_t *row = (uint16_t *)((uint8_t *)dst + y * f->linesize[0]);
            for (int x = 0; x < 4; x++)
                row[x] = pal[idx >> (2 * (4 * y + x)) & 3];
        }
    }

    f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_P;
    if (key)
        f->flags |= AV_FRAME_FLAG_KEY;
    else
        f->flags &= ~AV_FRAME_FLAG_KEY;
    if ((ret = av_frame_ref(rframe, f)) < 0)
        return ret;
    *got_frame = 1;
    return avpkt->size;
}

static void agv_decode_flush(AVCodecContext *avctx)
{
    AGVDecContext *s = avctx->priv_data;
    av_frame_unref(s->frame);
}

static av_cold int agv_decode_close(AVCodecContext *avctx)
{
    AGVDecContext *s = avctx->priv_data;
    av_frame_free(&s->frame);
    return 0;
}

const FFCodec ff_agv_decoder = {
    .p.name         = "agv",
    CODEC_LONG_NAME("AGV1 (EZ-Flash GBA video)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AGV,
    .priv_data_size = sizeof(AGVDecContext),
    .init           = agv_decode_init,
    FF_CODEC_DECODE_CB(agv_decode_frame),
    .flush          = agv_decode_flush,
    .close          = agv_decode_close,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
