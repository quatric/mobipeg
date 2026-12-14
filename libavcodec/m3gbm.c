/*
 * M3 Movie Player GBM video decoder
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
 * Decoder for the .gbm video of M3 Movie Converter 1.x, as played by the
 * M3 Movie Player and by ArcheyChen/ReXtal_GBA_M3_video_decoder (the layout
 * was read from that player's source, which is under a non-commercial
 * copyleft licence; this is a separate implementation).
 *
 * A picture is 240x160 RGB555 and refers to the one before it. A record is
 * three streams: a bit stream (read as little endian 32 bit words, most
 * significant bit first), 16 bit colours and byte codes. The picture is cut
 * into 8x8 blocks, each one either left as it was, copied from an offset
 * (code: -8..7 rows, -8..7 columns, as a plain pixel distance), copied with a
 * packed colour difference added, filled with one colour, or halved again in
 * either direction, down to 2x1 and 1x2 blocks.
 *
 * The colour difference is added to two pixels at once as a 32 bit word with
 * bit 15 of each cleared first, so a carry out of the first pixel reaches the
 * second one; that is what the player does and it is reproduced here. Single
 * column blocks are added one pixel at a time and wrap at 16 bits.
 *
 * The record's bit stream length is stored XORed with a key that depends on
 * the converter generation (file header byte 0x10: 6, 5 or 4).
 */

#include "libavutil/intreadwrite.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

#define M3_W 240
#define M3_H 160
#define M3_PIXELS (M3_W * M3_H)

typedef struct M3GBMContext {
    uint16_t cur[M3_PIXELS];
    uint16_t ref[M3_PIXELS];
    uint16_t key;

    /* per record */
    const uint8_t *fl, *pal, *pay;
    int      flbytes, palbytes, paybytes;
    int      bitpos, palpos, paypos;
    int      err;
} M3GBMContext;

static int bit(M3GBMContext *c)
{
    int w = c->bitpos >> 5, pos = c->bitpos & 31;
    uint32_t v = 0;

    if (c->bitpos >= c->flbytes * 8) {
        c->err = 1;
        return 0;
    }
    /* the stream is words; the bytes past its end read as zero */
    for (int i = 0; i < 4; i++) {
        int o = 4 * w + i;

        if (o < c->flbytes)
            v |= (uint32_t)c->fl[o] << (8 * i);
    }
    c->bitpos++;
    return (v >> (31 - pos)) & 1;
}

static int bits2(M3GBMContext *c)
{
    int hi = bit(c);

    return (hi << 1) | bit(c);
}

static int colour(M3GBMContext *c)
{
    int v;

    if (c->palbytes - c->palpos < 2) {
        c->err = 1;
        return 0;
    }
    v = AV_RL16(c->pal + c->palpos);
    c->palpos += 2;
    return v;
}

static int code_offset(M3GBMContext *c)
{
    int code;

    if (c->paypos >= c->paybytes) {
        c->err = 1;
        return 0;
    }
    code = c->pay[c->paypos++];
    return ((code >> 4) - 8) * M3_W + (code & 15) - 8;
}

static int src_ok(M3GBMContext *c, int x, int y, int w, int h, int off)
{
    int first = y * M3_W + x + off;
    int last  = (y + h - 1) * M3_W + x + off + w;

    if (first < 0 || last > M3_PIXELS) {
        c->err = 1;
        return 0;
    }
    return 1;
}

static void op_copy(M3GBMContext *c, int x, int y, int w, int h, int off)
{
    if (!src_ok(c, x, y, w, h, off))
        return;
    for (int r = 0; r < h; r++) {
        int d = (y + r) * M3_W + x;

        for (int i = 0; i < w; i++)
            c->cur[d + i] = c->ref[d + i + off];
    }
}

static void op_delta(M3GBMContext *c, int x, int y, int w, int h, int off, uint16_t delta)
{
    if (!src_ok(c, x, y, w, h, off))
        return;
    for (int r = 0; r < h; r++) {
        int d = (y + r) * M3_W + x;

        if (w == 1) {
            c->cur[d] = c->ref[d + off] + delta;
            continue;
        }
        for (int i = 0; i < w; i += 2) {
            uint32_t v = c->ref[d + i + off] | ((uint32_t)c->ref[d + i + off + 1] << 16);

            v = (v & 0x7FFF7FFF) + (delta | ((uint32_t)delta << 16));
            c->cur[d + i]     = v & 0xFFFF;
            c->cur[d + i + 1] = v >> 16;
        }
    }
}

static void op_fill(M3GBMContext *c, int x, int y, int w, int h, uint16_t col)
{
    for (int r = 0; r < h; r++)
        for (int i = 0; i < w; i++)
            c->cur[(y + r) * M3_W + x + i] = col;
}

enum { HALVES_V, HALVES_H };

/* how a block is halved: the bit stream picks the first (0) or second (1)
 * option; a block with only one possible split reads no bit */
static int split_options(int w, int h, int *a, int *b)
{
    *a = *b = -1;
    switch ((w << 4) | h) {
    case 0x88: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x84: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x48: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x28: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x44: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x82: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x24: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x42: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x22: *a = HALVES_V; *b = HALVES_H; return 2;
    case 0x18: *a = HALVES_V; return 1;
    case 0x14: *a = HALVES_V; return 1;
    case 0x81: *a = HALVES_H; return 1;
    case 0x41: *a = HALVES_H; return 1;
    }
    return 0;
}

static void block(M3GBMContext *c, int x, int y, int w, int h)
{
    int op;

    if (c->err)
        return;
    op = bits2(c);

    if (op == 2 && ((w == 1 && h == 2) || (w == 2 && h == 1))) {
        int off = code_offset(c);
        uint16_t d = colour(c);

        op_delta(c, x, y, w, h, off, d);
        return;
    }
    switch (op) {
    case 0:
        return;
    case 1:
        op_copy(c, x, y, w, h, code_offset(c));
        return;
    case 2: {
        int a, b, n = split_options(w, h, &a, &b), pick = a;

        if (n == 2)
            pick = bit(c) ? b : a;
        if (c->err || n == 0)
            return;
        if (pick == HALVES_V) {
            block(c, x, y, w, h / 2);
            block(c, x, y + h / 2, w, h / 2);
        } else {
            block(c, x, y, w / 2, h);
            block(c, x + w / 2, y, w / 2, h);
        }
        return;
    }
    default:
        if ((w == 1 && h == 2) || (w == 2 && h == 1)) {
            /* a flat block, or two colours */
            int two = bit(c);
            uint16_t c0 = colour(c), c1 = c0;

            if (two)
                c1 = colour(c);
            if (c->err)
                return;
            if (h == 2) {
                op_fill(c, x, y, 1, 1, c0);
                op_fill(c, x, y + 1, 1, 1, c1);
            } else {
                op_fill(c, x, y, 1, 1, c0);
                op_fill(c, x + 1, y, 1, 1, c1);
            }
            return;
        }
        if (bit(c) == 0) {
            int off = code_offset(c);
            uint16_t d = colour(c);

            op_delta(c, x, y, w, h, off, d);
        } else {
            op_fill(c, x, y, w, h, colour(c));
        }
    }
}

static av_cold int m3gbm_init(AVCodecContext *avctx)
{
    M3GBMContext *c = avctx->priv_data;
    int version = avctx->extradata_size ? avctx->extradata[0] : 6;

    if (avctx->width != M3_W || avctx->height != M3_H)
        return AVERROR_INVALIDDATA;
    avctx->pix_fmt = AV_PIX_FMT_BGR555LE;
    /* converter generation: 4 is not scrambled, 5 and 6 are, with their keys */
    c->key = version == 5 ? 0xD6AC : version == 4 ? 0x0000 : 0xD669;
    return 0;
}

static int m3gbm_decode(AVCodecContext *avctx, AVFrame *frame,
                        int *got_frame, AVPacket *pkt)
{
    M3GBMContext *c = avctx->priv_data;
    const uint8_t *d = pkt->data;
    int ret, flbytes, palbytes;

    if (pkt->size < 4)
        return AVERROR_INVALIDDATA;
    flbytes  = AV_RL16(d) ^ c->key;
    palbytes = AV_RL16(d + 2);
    if (pkt->size - 4 < flbytes + palbytes)
        return AVERROR_INVALIDDATA;

    c->fl       = d + 4;
    c->flbytes  = flbytes;
    c->pal      = c->fl + flbytes;
    c->palbytes = palbytes;
    c->pay      = c->pal + palbytes;
    c->paybytes = pkt->size - 4 - flbytes - palbytes;
    c->bitpos = c->palpos = c->paypos = c->err = 0;

    /* the pictures stay as they are where nothing is coded */
    memcpy(c->ref, c->cur, sizeof(c->cur));
    for (int by = 0; by < M3_H / 8 && !c->err; by++)
        for (int bx = 0; bx < M3_W / 8 && !c->err; bx++)
            block(c, bx * 8, by * 8, 8, 8);
    if (c->err) {
        /* leave the picture as it was: the next record starts from it */
        memcpy(c->cur, c->ref, sizeof(c->cur));
        return AVERROR_INVALIDDATA;
    }

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < M3_H; y++)
        for (int x = 0; x < M3_W; x++)
            AV_WL16(frame->data[0] + y * frame->linesize[0] + 2 * x, c->cur[y * M3_W + x]);
    frame->pict_type = (frame->flags & AV_FRAME_FLAG_KEY) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_P;
    if (pkt->flags & AV_PKT_FLAG_KEY) {
        frame->flags    |= AV_FRAME_FLAG_KEY;
        frame->pict_type = AV_PICTURE_TYPE_I;
    }
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_m3gbm_decoder = {
    .p.name         = "m3gbm",
    CODEC_LONG_NAME("M3 Movie Player GBM video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_M3GBM,
    .priv_data_size = sizeof(M3GBMContext),
    .init           = m3gbm_init,
    FF_CODEC_DECODE_CB(m3gbm_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_BGR555LE),
};
