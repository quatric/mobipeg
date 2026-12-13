/*
 * FastVideo DS (Metroid Prime Hunters: First Hunt) video encoder
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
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
 * Encoder for the "FVDS" movies of the First Hunt demo, written against the
 * decoder in fvfh.c.
 *
 * Only block types whose effect stays inside the block are used, so the
 * encoder's reconstruction is exactly the decoder's:
 *
 *   - copy of the previous picture, with or without a motion vector
 *   - four colour palettes on 4x4 blocks (two stored colours and the two
 *     thirds between them, two bits per pixel)
 *
 * Every 8x8 block is one of: copied, copied with a motion vector, four 4x4
 * palette blocks, or a split into four 4x4 blocks that are copied or
 * palettised one by one. The edge-blending fill, the colour-offset motion
 * blocks and the stretched 8x8 palette are never written; the decoder reads
 * them, the encoder does without.
 *
 * Three streams are written, as the decoder reads them in parallel: motion
 * vector indices (bytes), colours (16 bit words) and control bits (32 bit
 * words, MSB first).
 */

#include <limits.h>
#include <math.h>

#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

typedef struct FVFHEncContext {
    const AVClass *class;
    int thresh;         /* mean squared error per pixel under which a block is copied */
    int range;          /* motion search range, 0 for none */

    int width, height;
    uint16_t *prev, *cur;   /* reconstructed pictures, width * height */

    uint8_t *idx;       /* motion vector indices */
    uint8_t *col;       /* colour words */
    uint8_t *ctl;       /* control words */
    int idx_n, col_n, ctl_n;
    uint32_t acc;
    int nbits;
    int frame_num;
} FVFHEncContext;

static inline int pix_err(unsigned a, unsigned b)
{
    int d0 = (int)((a >> 10) & 31) - (int)((b >> 10) & 31);
    int d1 = (int)((a >>  5) & 31) - (int)((b >>  5) & 31);
    int d2 = (int)( a        & 31) - (int)( b        & 31);
    return d0 * d0 + d1 * d1 + d2 * d2;
}

static inline void put_bit(FVFHEncContext *s, int b)
{
    s->acc = (s->acc << 1) | (b & 1);
    if (++s->nbits == 32) {
        AV_WL32(s->ctl + s->ctl_n, s->acc);
        s->ctl_n += 4;
        s->acc = 0;
        s->nbits = 0;
    }
}

static void flush_bits(FVFHEncContext *s)
{
    if (s->nbits) {
        AV_WL32(s->ctl + s->ctl_n, s->acc << (32 - s->nbits));
        s->ctl_n += 4;
        s->acc = 0;
        s->nbits = 0;
    }
}

/* palette entries 2 and 3 are the thirds between the two stored colours;
 * the same rounding as the decoder's */
static void make_palette(unsigned c0, unsigned c1, uint16_t pal[4])
{
    unsigned c2 = 0, c3 = 0;
    for (int sh = 10; sh >= 0; sh -= 5) {
        unsigned a = (c0 >> sh) & 31, b = (c1 >> sh) & 31;
        c2 = (c2 << 5) + (b + 2 * a + 1) / 3;
        c3 = (c3 << 5) + (a + 2 * b + 1) / 3;
    }
    pal[0] = c0;
    pal[1] = c1;
    pal[2] = c2;
    pal[3] = c3;
}

typedef struct Pal4 {
    uint16_t c0, c1;
    uint32_t indices;
    uint16_t rec[16];
    int err;
} Pal4;

static int assign_pal4(const uint16_t px[16], unsigned c0, unsigned c1,
                       Pal4 *out, int assign[16])
{
    uint16_t pal[4];
    int sse = 0;

    make_palette(c0, c1, pal);
    out->c0 = c0;
    out->c1 = c1;
    out->indices = 0;
    for (int k = 0; k < 16; k++) {
        int best = INT_MAX, bi = 0;
        for (int i = 0; i < 4; i++) {
            int e = pix_err(px[k], pal[i]);
            if (e < best) {
                best = e;
                bi   = i;
            }
        }
        assign[k]       = bi;
        out->rec[k]     = pal[bi];
        out->indices   |= (uint32_t)bi << (2 * k);
        sse            += best;
    }
    out->err = sse;
    return sse;
}

/* Fit two colours to the 16 pixels of a 4x4 block, by least squares along the
 * line the palette lies on, and keep the best palette the decoder can form. */
static void fit_pal4(const uint16_t px[16], Pal4 *best)
{
    static const int t3[4] = { 0, 3, 1, 2 };    /* thirds: palette 0, 1, 2, 3 */
    int ch[16][3];
    int far_a = 0, far_b = 0, far_d = -1;
    unsigned c0, c1;

    for (int k = 0; k < 16; k++) {
        ch[k][0] = (px[k] >> 10) & 31;
        ch[k][1] = (px[k] >>  5) & 31;
        ch[k][2] =  px[k]        & 31;
    }
    for (int a = 0; a < 16; a++)
        for (int b = a + 1; b < 16; b++) {
            int d = pix_err(px[a], px[b]);
            if (d > far_d) {
                far_d = d;
                far_a = a;
                far_b = b;
            }
        }

    if (far_d <= 0) {       /* one colour */
        int assign[16];
        assign_pal4(px, px[0], px[0], best, assign);
        return;
    }

    c0 = px[far_a];
    c1 = px[far_b];
    best->err = INT_MAX;
    for (int iter = 0; iter < 6; iter++) {
        Pal4 cand;
        int assign[16];
        double s_uu = 0, s_ut = 0, s_tt = 0, vu[3] = { 0 }, vt[3] = { 0 };
        double det;
        unsigned n0 = 0, n1 = 0;

        assign_pal4(px, c0, c1, &cand, assign);
        if (cand.err < best->err)
            *best = cand;
        if (!cand.err)
            break;

        for (int k = 0; k < 16; k++) {
            double t = t3[assign[k]] / 3.0, u = 1.0 - t;
            s_uu += u * u;
            s_ut += u * t;
            s_tt += t * t;
            for (int c = 0; c < 3; c++) {
                vu[c] += u * ch[k][c];
                vt[c] += t * ch[k][c];
            }
        }
        det = s_uu * s_tt - s_ut * s_ut;
        if (det < 1e-6)
            break;
        for (int c = 0; c < 3; c++) {
            double a = (vu[c] * s_tt - vt[c] * s_ut) / det;
            double b = (vt[c] * s_uu - vu[c] * s_ut) / det;
            int ia = av_clip((int)lrint(a), 0, 31);
            int ib = av_clip((int)lrint(b), 0, 31);
            n0 = (n0 << 5) | ia;
            n1 = (n1 << 5) | ib;
        }
        if (n0 == c0 && n1 == c1)
            break;
        c0 = n0;
        c1 = n1;
    }
}

static void emit_pal(FVFHEncContext *s, const Pal4 *p)
{
    AV_WL16(s->col + s->col_n + 0, p->c0);
    AV_WL16(s->col + s->col_n + 2, p->c1);
    AV_WL16(s->col + s->col_n + 4, p->indices & 0xFFFF);
    AV_WL16(s->col + s->col_n + 6, p->indices >> 16);
    s->col_n += 8;
}

static void get_block(const uint16_t *pic, int stride, int x, int y,
                      int w, int h, uint16_t *dst)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            dst[j * w + i] = pic[(y + j) * stride + x + i];
}

static void put_block(uint16_t *pic, int stride, int x, int y,
                      int w, int h, const uint16_t *src)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            pic[(y + j) * stride + x + i] = src[j * w + i];
}

static int block_err(const uint16_t *a, const uint16_t *pic, int stride,
                     int x, int y, int w, int h, int limit)
{
    int sse = 0;
    for (int j = 0; j < h; j++) {
        const uint16_t *b = pic + (y + j) * stride + x;
        for (int i = 0; i < w; i++)
            sse += pix_err(a[j * w + i], b[i]);
        if (sse >= limit)
            return sse;
    }
    return sse;
}

static void copy_block(FVFHEncContext *s, int x, int y, int w, int h,
                       int dx, int dy)
{
    for (int j = 0; j < h; j++)
        memcpy(s->cur + (y + j) * s->width + x,
               s->prev + (y + j + dy) * s->width + x + dx, w * sizeof(uint16_t));
}

static void encode_block(FVFHEncContext *s, const AVFrame *frame, int bx, int by)
{
    const int W = s->width, H = s->height;
    uint16_t src[64], sub[4][16];
    Pal4 pal[4];
    int copy[4];
    int e0, best_e, best_dx = 0, best_dy = 0, lim = s->thresh * 64;
    /* compact order of the four 4x4 blocks: TL TR BL BR */
    static const int ox[4] = { 0, 4, 0, 4 }, oy[4] = { 0, 0, 4, 4 };

    for (int j = 0; j < 8; j++) {
        const uint8_t *row = frame->data[0] + (by + j) * frame->linesize[0] + bx * 2;
        for (int i = 0; i < 8; i++)
            src[j * 8 + i] = AV_RL16(row + 2 * i) & 0x7FFF;
    }

    e0 = block_err(src, s->prev, W, bx, by, 8, 8, INT_MAX);
    if (e0 <= lim) {
        put_bit(s, 0);
        put_bit(s, 0);
        copy_block(s, bx, by, 8, 8, 0, 0);
        return;
    }

    best_e = e0;
    for (int dy = -s->range; dy <= s->range; dy++) {
        for (int dx = -s->range; dx <= s->range; dx++) {
            int e;
            if (!dx && !dy)
                continue;
            if (dx < -8 || dx > 7 || dy < -8 || dy > 7)
                continue;
            if (bx + dx < 0 || bx + dx + 8 > W || by + dy < 0 || by + dy + 8 > H)
                continue;
            e = block_err(src, s->prev, W, bx + dx, by + dy, 8, 8, best_e);
            if (e < best_e) {
                best_e  = e;
                best_dx = dx;
                best_dy = dy;
            }
        }
    }
    if ((best_dx || best_dy) && best_e <= lim) {
        put_bit(s, 0);
        put_bit(s, 1);
        s->idx[s->idx_n++] = ((best_dy + 8) << 4) | (best_dx + 8);
        copy_block(s, bx, by, 8, 8, best_dx, best_dy);
        return;
    }

    for (int q = 0; q < 4; q++) {
        get_block(src, 8, ox[q], oy[q], 4, 4, sub[q]);
        copy[q] = block_err(sub[q], s->prev, W, bx + ox[q], by + oy[q], 4, 4,
                            INT_MAX) <= s->thresh * 16;
        if (!copy[q])
            fit_pal4(sub[q], &pal[q]);
    }

    if (!copy[0] && !copy[1] && !copy[2] && !copy[3]) {
        /* not copied, not split, not a motion block, not a fill, not the
         * stretched palette: four palettes */
        put_bit(s, 1);
        put_bit(s, 1);
        put_bit(s, 0);
        put_bit(s, 1);
        put_bit(s, 0);
        for (int q = 0; q < 4; q++) {
            emit_pal(s, &pal[q]);
            put_block(s->cur, W, bx + ox[q], by + oy[q], 4, 4, pal[q].rec);
        }
        return;
    }

    /* split: width in halves, then each half in height halves; the blocks
     * come in the order TL BL TR BR */
    put_bit(s, 1);
    put_bit(s, 0);
    put_bit(s, 1);
    {
        static const int order[4] = { 0, 2, 1, 3 };
        for (int n = 0; n < 4; n++) {
            int q = order[n];
            if (n == 0 || n == 2) {     /* the 4x8 node: split in height */
                put_bit(s, 1);
                put_bit(s, 0);
                put_bit(s, 0);
            }
            if (copy[q]) {
                put_bit(s, 0);
                put_bit(s, 0);
                copy_block(s, bx + ox[q], by + oy[q], 4, 4, 0, 0);
            } else {
                put_bit(s, 1);
                put_bit(s, 1);
                put_bit(s, 0);
                put_bit(s, 1);
                emit_pal(s, &pal[q]);
                put_block(s->cur, W, bx + ox[q], by + oy[q], 4, 4, pal[q].rec);
            }
        }
    }
}

static int fvfh_encode_frame(AVCodecContext *avctx, AVPacket *pkt,
                             const AVFrame *frame, int *got_packet)
{
    FVFHEncContext *s = avctx->priv_data;
    int size, ret;
    uint16_t *tmp;

    s->idx_n = s->col_n = s->ctl_n = 0;
    s->acc   = 0;
    s->nbits = 0;

    put_bit(s, 0);      /* the decoder skips the first control bit */
    for (int by = 0; by < s->height; by += 8)
        for (int bx = 0; bx < s->width; bx += 8)
            encode_block(s, frame, bx, by);
    flush_bits(s);
    /* the player reads colours as 16 bit and control bits as 32 bit words */
    while (s->idx_n & 3)
        s->idx[s->idx_n++] = 0;

    size = 8 + s->idx_n + s->col_n + s->ctl_n;
    if ((ret = ff_get_encode_buffer(avctx, pkt, size, 0)) < 0)
        return ret;
    AV_WL32(pkt->data,     s->idx_n);
    AV_WL32(pkt->data + 4, s->col_n);
    memcpy(pkt->data + 8,                      s->idx, s->idx_n);
    memcpy(pkt->data + 8 + s->idx_n,           s->col, s->col_n);
    memcpy(pkt->data + 8 + s->idx_n + s->col_n, s->ctl, s->ctl_n);

    if (!s->frame_num)
        pkt->flags |= AV_PKT_FLAG_KEY;
    s->frame_num++;

    tmp     = s->prev;
    s->prev = s->cur;
    s->cur  = tmp;

    *got_packet = 1;
    return 0;
}

static av_cold int fvfh_encode_init(AVCodecContext *avctx)
{
    FVFHEncContext *s = avctx->priv_data;
    int blocks;

    if (avctx->width < 8 || avctx->height < 8 ||
        (avctx->width | avctx->height) & 7) {
        av_log(avctx, AV_LOG_ERROR,
               "FVDS frames are a whole number of 8x8 blocks, not %dx%d\n",
               avctx->width, avctx->height);
        return AVERROR(EINVAL);
    }
    s->width  = avctx->width;
    s->height = avctx->height;
    blocks    = (s->width / 8) * (s->height / 8);

    s->prev = av_mallocz((size_t)s->width * s->height * sizeof(*s->prev));
    s->cur  = av_mallocz((size_t)s->width * s->height * sizeof(*s->cur));
    s->idx  = av_malloc(blocks + 4);
    s->col  = av_malloc((size_t)blocks * 32);
    s->ctl  = av_malloc((size_t)blocks * 4 + 8);
    if (!s->prev || !s->cur || !s->idx || !s->col || !s->ctl)
        return AVERROR(ENOMEM);

    return 0;
}

static av_cold int fvfh_encode_close(AVCodecContext *avctx)
{
    FVFHEncContext *s = avctx->priv_data;

    av_freep(&s->prev);
    av_freep(&s->cur);
    av_freep(&s->idx);
    av_freep(&s->col);
    av_freep(&s->ctl);
    return 0;
}

#define OFFSET(x) offsetof(FVFHEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption fvfh_options[] = {
    { "thresh", "mean squared error per pixel, in 5 bit colour steps, under which a block is copied from the previous picture",
      OFFSET(thresh), AV_OPT_TYPE_INT, { .i64 = 4 }, 0, 3 * 31 * 31, VE },
    { "range", "motion search range in pixels, 0 for none",
      OFFSET(range), AV_OPT_TYPE_INT, { .i64 = 7 }, 0, 7, VE },
    { NULL },
};

static const AVClass fvfh_encoder_class = {
    .class_name = "fvfh encoder",
    .item_name  = av_default_item_name,
    .option     = fvfh_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_fvfh_encoder = {
    .p.name         = "fvfh",
    CODEC_LONG_NAME("FastVideo DS (Metroid Prime Hunters: First Hunt)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_FVFH,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .priv_data_size = sizeof(FVFHEncContext),
    .p.priv_class   = &fvfh_encoder_class,
    .init           = fvfh_encode_init,
    .close          = fvfh_encode_close,
    FF_CODEC_ENCODE_CB(fvfh_encode_frame),
    CODEC_PIXFMTS(AV_PIX_FMT_BGR555LE),
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
