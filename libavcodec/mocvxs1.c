/*
 * MobiClip "vxs1" video decoder (Symbian clips)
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
 * MobiClip vxs1 video.
 *
 * The vxs1 clips of the Symbian players are the frames of the GBA Video
 * "VXGB" codec (ff_vx_decode_gba_vframe in vx.c): 16x16 macroblocks, intra
 * and inter prediction from up to three of the last pictures, and 4x4 integer
 * transforms, with the quantizer index of the clip header.  The only
 * differences from a GBA cartridge are in the container: every frame is a
 * packet of its own, a bitstream of 16 bit little endian words read most
 * significant bit first, and it is not padded or aligned.
 *
 * Like the player's code, the decoder keeps four pictures with a pitch of 256
 * bytes, the two chroma planes interleaved byte by byte in one array, and
 * motion vectors may point outside the picture, into a margin around the
 * buffers.
 */

#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "get_bits.h"
#include "vx.h"

#define VXS1_STRIDE 256
/* the same room the motion vector check of vx.c allows around the pictures */
#define VXS1_MARGIN (160 * VXS1_STRIDE)

typedef struct MocVxs1Context {
    VXPic    pic[4];
    uint8_t *arena;
    size_t   arena_size;
    size_t   slot_size;
    uint8_t *bits;
    unsigned bits_size;
    uint16_t qtab[3];
    int      cur;
} MocVxs1Context;

static void vxs1_reset(AVCodecContext *avctx)
{
    MocVxs1Context *c = avctx->priv_data;

    /* the player starts from black luma and neutral chroma */
    memset(c->arena, 0, c->arena_size);
    for (int i = 0; i < 4; i++) {
        uint8_t *base = c->arena + VXS1_MARGIN + i * c->slot_size;

        memset(base + VXS1_STRIDE * avctx->height, 0x80, VXS1_STRIDE * avctx->height / 2);
    }
    c->cur = 0;
}

static av_cold int vxs1_init(AVCodecContext *avctx)
{
    MocVxs1Context *c = avctx->priv_data;
    const int h = avctx->height;

    avctx->pix_fmt = AV_PIX_FMT_RGB24;
    if (avctx->width < 16 || avctx->width > VXS1_STRIDE || avctx->width % 16 ||
        avctx->height < 16 || avctx->height > VXS1_STRIDE || avctx->height % 16 ||
        avctx->extradata_size < 4)
        return AVERROR_INVALIDDATA;
    if (ff_vx_calc_qtab(AV_RL32(avctx->extradata), c->qtab) < 0)
        return AVERROR_INVALIDDATA;

    c->slot_size  = VXS1_STRIDE * h * 3 / 2;
    c->arena_size = 2 * VXS1_MARGIN + 4 * c->slot_size;
    c->arena      = av_malloc(c->arena_size);
    if (!c->arena)
        return AVERROR(ENOMEM);
    for (int i = 0; i < 4; i++) {
        uint8_t *base = c->arena + VXS1_MARGIN + i * c->slot_size;

        c->pic[i].data[0] = base;
        c->pic[i].data[1] = base + VXS1_STRIDE * h;
        c->pic[i].data[2] = base + VXS1_STRIDE * h + 1;
        for (int p = 0; p < 3; p++)
            c->pic[i].linesize[p] = VXS1_STRIDE;
    }
    vxs1_reset(avctx);
    return 0;
}

static av_cold int vxs1_close(AVCodecContext *avctx)
{
    MocVxs1Context *c = avctx->priv_data;

    av_freep(&c->arena);
    av_freep(&c->bits);
    c->bits_size = 0;
    return 0;
}

static void vxs1_flush(AVCodecContext *avctx)
{
    vxs1_reset(avctx);
}

static int vxs1_decode(AVCodecContext *avctx, AVFrame *frame,
                       int *got_frame, AVPacket *pkt)
{
    MocVxs1Context *c = avctx->priv_data;
    VXPic *dst = &c->pic[c->cur], refs[3];
    const int size = pkt->size & ~1;
    GetBitContext gb;
    int ret;

    if (size < 2)
        return AVERROR_INVALIDDATA;
    av_fast_padded_malloc(&c->bits, &c->bits_size, size);
    if (!c->bits)
        return AVERROR(ENOMEM);
    /* 16 bit little endian words, most significant bit first */
    for (int i = 0; i < size; i += 2) {
        c->bits[i]     = pkt->data[i + 1];
        c->bits[i + 1] = pkt->data[i];
    }
    if ((ret = init_get_bits8(&gb, c->bits, size)) < 0)
        return ret;

    for (int i = 0; i < 3; i++)
        refs[i] = c->pic[((c->cur - 1 - i) % 4 + 4) % 4];
    ret = ff_vx_decode_gba_vframe(avctx, &gb, avctx->width, avctx->height,
                                  c->qtab, dst, refs);
    if (ret < 0)
        return ret;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < avctx->height; y++) {
        const uint8_t *ly = dst->data[0] + y * VXS1_STRIDE;
        const uint8_t *lu = dst->data[1] + (y >> 1) * VXS1_STRIDE;
        const uint8_t *lv = dst->data[2] + (y >> 1) * VXS1_STRIDE;
        uint8_t *out      = frame->data[0] + y * frame->linesize[0];

        for (int x = 0; x < avctx->width; x++) {
            int luma = ly[x];
            int u    = lu[x & ~1] - 128;
            int v    = lv[x & ~1] - 128;

            out[3 * x    ] = av_clip_uint8(luma + 2 * v);
            out[3 * x + 1] = av_clip_uint8(luma - (u >> 1) - v);
            out[3 * x + 2] = av_clip_uint8(luma + 2 * u);
        }
    }
    c->cur = (c->cur + 1) % 4;

    frame->pict_type = (pkt->flags & AV_PKT_FLAG_KEY) ? AV_PICTURE_TYPE_I
                                                      : AV_PICTURE_TYPE_P;
    if (pkt->flags & AV_PKT_FLAG_KEY)
        frame->flags |= AV_FRAME_FLAG_KEY;
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_mocvxs1_decoder = {
    .p.name         = "mocvxs1",
    CODEC_LONG_NAME("MobiClip vxs1 (Symbian)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_MOCVXS1,
    .priv_data_size = sizeof(MocVxs1Context),
    .init           = vxs1_init,
    .close          = vxs1_close,
    .flush          = vxs1_flush,
    FF_CODEC_DECODE_CB(vxs1_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
};
