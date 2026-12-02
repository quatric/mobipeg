/*
 * AGV1 (EZ-Flash GBA video player) encoder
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
 * AGV1 encoder (bitstream described in agvdec.c). The cell decisions follow
 * the GBA Video Studio encoder of https://gbavideo.github.io
 * (agv_batch_encode.py): skip a cell whose change is under the skip
 * threshold, fill a flat one, otherwise split it into two colours, or four
 * (k-means) when two leave too much error. A frame over its byte budget
 * gives up four-colour cells, then the least-changed cells, then two-colour
 * cells. Unlike the original, skipped and simplified cells are compared
 * against what the player actually shows.
 */

#include <stdlib.h>

#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "agv.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

typedef struct AGVEncContext {
    const AVClass *class;
    int skip_thr, solid_thr, mode2_thr;
    int max_frame_bytes;
    double bpf;            /* bytes per frame -b:v allows, 0: no budget */
    int64_t frame_num;
    uint16_t *recon;       /* what the player shows, BGR555, 240x160 */
    /* per-cell analysis */
    uint8_t  mode[AGV_CELLS];
    uint16_t words[AGV_CELLS][6];
    uint16_t m2[AGV_CELLS][3];
    uint16_t solid[AGV_CELLS];
    int err2[AGV_CELLS], span[AGV_CELLS], diff[AGV_CELLS];
    int64_t order[AGV_CELLS];  /* sort key << 12 | cell */
} AGVEncContext;

static const int mode_words[4] = { 0, 1, 3, 6 };

static inline uint16_t bgr555(int r, int g, int b)
{
    return (r >> 3) | (g >> 3) << 5 | (b >> 3) << 10;
}

static inline int expand5(int c)
{
    return c << 3 | c >> 2;
}

static av_cold int agv_encode_init(AVCodecContext *avctx)
{
    AGVEncContext *s = avctx->priv_data;

    if (avctx->width != AGV_WIDTH || avctx->height != AGV_HEIGHT) {
        av_log(avctx, AV_LOG_ERROR, "AGV1 is %dx%d only (scale=%d:%d)\n",
               AGV_WIDTH, AGV_HEIGHT, AGV_WIDTH, AGV_HEIGHT);
        return AVERROR(EINVAL);
    }
    s->recon = av_calloc(AGV_WIDTH * AGV_HEIGHT, sizeof(*s->recon));
    if (!s->recon)
        return AVERROR(ENOMEM);
    if (avctx->bit_rate > 0 && avctx->time_base.num > 0)
        s->bpf = avctx->bit_rate / 8.0 * avctx->time_base.num / avctx->time_base.den;
    return 0;
}

static int dist2(const int *a, const int *b)
{
    return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) +
           (a[2] - b[2]) * (a[2] - b[2]);
}

static int farthest(int px[16][3], const int *from)
{
    int best = 0, bd = -1;
    for (int i = 0; i < 16; i++) {
        int d = dist2(px[i], from);
        if (d > bd)
            bd = d, best = i;
    }
    return best;
}

/* Analyse one cell: fills mode/words and the fallbacks used under a budget. */
static void analyse_cell(AGVEncContext *s, int c, int px[16][3], int key)
{
    const uint16_t *rec = s->recon + (c / AGV_CELLS_W) * 4 * AGV_WIDTH + (c % AGV_CELLS_W) * 4;
    int sum[3] = { 0 }, mn[4] = { 255, 255, 255, 255 }, mx[4] = { 0 };
    int span = 0, mean[3];

    for (int i = 0; i < 16; i++) {
        int l = (px[i][0] * 77 + px[i][1] * 150 + px[i][2] * 29) >> 8;
        for (int k = 0; k < 3; k++) {
            sum[k] += px[i][k];
            mn[k] = FFMIN(mn[k], px[i][k]);
            mx[k] = FFMAX(mx[k], px[i][k]);
        }
        mn[3] = FFMIN(mn[3], l);
        mx[3] = FFMAX(mx[3], l);
    }
    for (int k = 0; k < 4; k++)
        span = FFMAX(span, mx[k] - mn[k]);
    s->span[c]  = span;
    s->solid[c] = bgr555(sum[0] >> 4, sum[1] >> 4, sum[2] >> 4);

    s->diff[c] = 0;
    if (!key) {
        int maxd = 0, sumd = 0;
        for (int i = 0; i < 16; i++) {
            uint16_t p = rec[(i >> 2) * AGV_WIDTH + (i & 3)];
            int pr[3] = { p & 31, p >> 5 & 31, p >> 10 & 31 }, md = 0;
            if (px[i][0] >> 3 == pr[0] && px[i][1] >> 3 == pr[1] && px[i][2] >> 3 == pr[2])
                continue;
            for (int k = 0; k < 3; k++) {
                int d = abs(px[i][k] - expand5(pr[k]));
                md = FFMAX(md, d);
                sumd += d;
            }
            maxd = FFMAX(maxd, md);
        }
        s->diff[c] = sumd + (maxd << 3);
        if (maxd <= s->skip_thr && (sumd >> 4) <= s->skip_thr) {
            s->mode[c] = 0;
            return;
        }
    }

    if (span <= s->solid_thr) {
        s->mode[c] = 1;
        s->words[c][0] = s->solid[c];
        s->err2[c] = 0;
        return;
    }

    /* two colours from the farthest-point pair */
    mean[0] = sum[0] >> 4; mean[1] = sum[1] >> 4; mean[2] = sum[2] >> 4;
    {
        int p0 = farthest(px, mean), p1 = farthest(px, px[p0]);
        int hi_sum[3] = { 0 }, nhi = 0, lo[3], hi[3], err = 0;
        unsigned bits = 0;
        p0 = farthest(px, px[p1]);
        for (int i = 0; i < 16; i++) {
            if (dist2(px[i], px[p1]) < dist2(px[i], px[p0])) {
                bits |= 1 << i;
                nhi++;
                for (int k = 0; k < 3; k++)
                    hi_sum[k] += px[i][k];
            }
        }
        for (int k = 0; k < 3; k++) {
            hi[k] = nhi ? (hi_sum[k] + nhi / 2) / nhi : 0;
            lo[k] = nhi < 16 ? (sum[k] - hi_sum[k] + (16 - nhi) / 2) / (16 - nhi) : 0;
        }
        for (int i = 0; i < 16; i++) {
            const int *r = bits >> i & 1 ? hi : lo;
            int e = 0;
            for (int k = 0; k < 3; k++)
                e = FFMAX(e, abs(px[i][k] - r[k]));
            err += e;
        }
        s->err2[c] = err >> 4;
        s->m2[c][0] = bgr555(lo[0], lo[1], lo[2]);
        s->m2[c][1] = bgr555(hi[0], hi[1], hi[2]);
        s->m2[c][2] = bits;
        if (s->err2[c] <= s->mode2_thr) {
            if (s->m2[c][0] == s->m2[c][1]) {
                s->mode[c] = 1;
                s->words[c][0] = s->m2[c][0];
            } else {
                s->mode[c] = 2;
                memcpy(s->words[c], s->m2[c], sizeof(s->m2[c]));
            }
            return;
        }

        /* four colours: farthest-point seeds, two k-means passes */
        {
            int cent[4][3], idx[16], p2, p3, d01[16], d012[16];
            int64_t acc[4][3];
            int cnt[4];
            uint16_t col[4], fb;
            unsigned m0 = 0, m1 = 0;

            for (int i = 0; i < 16; i++)
                d01[i] = FFMIN(dist2(px[i], px[p0]), dist2(px[i], px[p1]));
            p2 = 0;
            for (int i = 1; i < 16; i++)
                if (d01[i] > d01[p2]) p2 = i;
            for (int i = 0; i < 16; i++)
                d012[i] = FFMIN(d01[i], dist2(px[i], px[p2]));
            p3 = 0;
            for (int i = 1; i < 16; i++)
                if (d012[i] > d012[p3]) p3 = i;
            memcpy(cent[0], px[p0], sizeof(cent[0]));
            memcpy(cent[1], px[p2], sizeof(cent[1]));
            memcpy(cent[2], px[p3], sizeof(cent[2]));
            memcpy(cent[3], px[p1], sizeof(cent[3]));
            for (int it = 0; it < 3; it++) {
                memset(acc, 0, sizeof(acc));
                memset(cnt, 0, sizeof(cnt));
                for (int i = 0; i < 16; i++) {
                    int b = 0, bd = dist2(px[i], cent[0]);
                    for (int j = 1; j < 4; j++) {
                        int d = dist2(px[i], cent[j]);
                        if (d < bd)
                            bd = d, b = j;
                    }
                    idx[i] = b;
                    cnt[b]++;
                    for (int k = 0; k < 3; k++)
                        acc[b][k] += px[i][k];
                }
                if (it == 2)
                    break;
                for (int j = 0; j < 4; j++)
                    if (cnt[j])
                        for (int k = 0; k < 3; k++)
                            cent[j][k] = (acc[j][k] + cnt[j] / 2) / cnt[j];
            }
            fb = s->m2[c][0];
            for (int j = 0; j < 4; j++) {
                if (cnt[j])
                    fb = bgr555((acc[j][0] + cnt[j] / 2) / cnt[j],
                                (acc[j][1] + cnt[j] / 2) / cnt[j],
                                (acc[j][2] + cnt[j] / 2) / cnt[j]);
                col[j] = fb;
            }
            for (int i = 0; i < 8; i++) {
                m0 |= idx[i] << (2 * i);
                m1 |= idx[i + 8] << (2 * i);
            }
            s->mode[c] = 3;
            memcpy(s->words[c], col, sizeof(col));
            s->words[c][4] = m0;
            s->words[c][5] = m1;
        }
    }
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* cells in the given mode (any coded one for mode < 0), by key ascending */
static int sort_cells(AGVEncContext *s, int mode, const int *key)
{
    int n = 0;
    for (int c = 0; c < AGV_CELLS; c++)
        if (mode < 0 ? s->mode[c] > 0 : s->mode[c] == mode)
            s->order[n++] = (int64_t)key[c] << 12 | c;
    qsort(s->order, n, sizeof(*s->order), cmp_i64);
    return n;
}

static int frame_words(const AGVEncContext *s)
{
    int w = 0;
    for (int c = 0; c < AGV_CELLS; c++)
        w += mode_words[s->mode[c]];
    return w;
}

/* Give up detail, cheapest loss first, until the frame fits its budget. */
static void fit_budget(AGVEncContext *s, int key, int gop)
{
    int budget = s->max_frame_bytes, max_words, words = frame_words(s), n;

    if (s->bpf > 0) {
        /* shortcut: per-frame shares as the Studio splits them (keyframes
         * 4.4x, inter 1.15x of the rate after the keyframe surplus), not a
         * rate controller that carries savings over */
        double base = s->bpf * gop / (gop + 3.4);
        int share = key ? FFMAX(lrint(base * 4.4), 3200) : FFMAX(lrint(base * 1.15), 750);
        budget = budget > 0 ? FFMIN(budget, share) : share;
    }
    max_words = (budget - AGV_MODE_BYTES) / 2;
    if (budget <= 0 || words <= max_words)
        return;
    /* 1. four colours -> two, least added error first */
    n = sort_cells(s, 3, s->err2);
    for (int i = 0; i < n && words > max_words; i++) {
        int c = s->order[i] & 4095;
        s->mode[c] = 2;
        memcpy(s->words[c], s->m2[c], sizeof(s->m2[c]));
        words -= 3;
    }
    /* 2. inter frames: keep the least-changed cells as they are */
    if (!key && words > max_words) {
        n = sort_cells(s, -1, s->diff);
        for (int i = 0; i < n && words > max_words; i++) {
            int c = s->order[i] & 4095;
            words -= mode_words[s->mode[c]];
            s->mode[c] = 0;
        }
    }
    /* 3. two colours -> one, flattest first */
    if (words > max_words) {
        n = sort_cells(s, 2, s->span);
        for (int i = 0; i < n && words > max_words; i++) {
            int c = s->order[i] & 4095;
            s->mode[c] = 1;
            s->words[c][0] = s->solid[c];
            words -= 2;
        }
    }
}

static int agv_encode_frame(AVCodecContext *avctx, AVPacket *pkt,
                            const AVFrame *frame, int *got_packet)
{
    AGVEncContext *s = avctx->priv_data;
    int key = !s->frame_num || frame->pict_type == AV_PICTURE_TYPE_I ||
              (avctx->gop_size > 0 && s->frame_num % avctx->gop_size == 0);
    uint16_t last = 0;
    uint8_t *p;
    int words, size, ret;

    for (int c = 0; c < AGV_CELLS; c++) {
        int px[16][3];
        const uint8_t *src = frame->data[0] + (c / AGV_CELLS_W) * 4 * frame->linesize[0] +
                             (c % AGV_CELLS_W) * 12;
        for (int i = 0; i < 16; i++)
            for (int k = 0; k < 3; k++)
                px[i][k] = src[(i >> 2) * frame->linesize[0] + (i & 3) * 3 + k];
        analyse_cell(s, c, px, key);
    }
    fit_budget(s, key, FFMAX(avctx->gop_size, 1));

    words = frame_words(s);
    size  = FFALIGN(AGV_MODE_BYTES + 2 * words, 4);
    if ((ret = ff_get_encode_buffer(avctx, pkt, size, 0)) < 0)
        return ret;
    memset(pkt->data, 0, size);
    p = pkt->data + AGV_MODE_BYTES;
    for (int c = 0; c < AGV_CELLS; c++) {
        int mode = s->mode[c];
        uint16_t pal[4];
        unsigned idx = 0;
        uint16_t *rec = s->recon + (c / AGV_CELLS_W) * 4 * AGV_WIDTH + (c % AGV_CELLS_W) * 4;

        /* keyframes: a fill in the colour the player last wrote costs nothing */
        if (key && mode == 1 && s->words[c][0] == last)
            mode = 0;
        pkt->data[c >> 2] |= mode << ((c & 3) * 2);
        for (int i = 0; i < mode_words[mode]; i++, p += 2)
            AV_WL16(p, s->words[c][i]);

        switch (mode) {
        case 0:
            if (!key)
                continue;
            pal[0] = last;
            break;
        case 1:
            pal[0] = last = s->words[c][0];
            break;
        case 2:
            pal[0] = last = s->words[c][0];
            pal[1] = s->words[c][1];
            for (int i = 0; i < 16; i++)
                idx |= (s->words[c][2] >> i & 1) << (2 * i);
            break;
        default:
            memcpy(pal, s->words[c], sizeof(pal));
            last = pal[3];
            idx = s->words[c][4] | (unsigned)s->words[c][5] << 16;
            break;
        }
        for (int i = 0; i < 16; i++)
            rec[(i >> 2) * AGV_WIDTH + (i & 3)] = pal[idx >> (2 * i) & 3];
    }
    av_shrink_packet(pkt, FFALIGN(p - pkt->data, 4));
    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    s->frame_num++;
    *got_packet = 1;
    return 0;
}

static av_cold int agv_encode_close(AVCodecContext *avctx)
{
    AGVEncContext *s = avctx->priv_data;
    av_freep(&s->recon);
    return 0;
}

#define OFFSET(x) offsetof(AGVEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "skip_threshold",  "largest change (0-255) an inter cell may ignore", OFFSET(skip_thr),  AV_OPT_TYPE_INT, { .i64 = 5 }, 0, 255, VE },
    { "solid_threshold", "largest spread (0-255) of a cell coded as one colour", OFFSET(solid_thr), AV_OPT_TYPE_INT, { .i64 = 4 }, 0, 255, VE },
    { "mode2_threshold", "largest mean error (0-255) of a two-colour cell", OFFSET(mode2_thr), AV_OPT_TYPE_INT, { .i64 = 9 }, 0, 255, VE },
    { "max_frame_bytes", "hard byte cap per frame (0: none)", OFFSET(max_frame_bytes), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 30000, VE },
    { NULL },
};

static const AVClass agv_class = {
    .class_name = "AGV1 encoder",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault agv_defaults[] = {
    { "b", "0" },     /* no budget unless -b:v or -max_frame_bytes asks */
    { "g", "24" },
    { NULL },
};

const FFCodec ff_agv_encoder = {
    .p.name         = "agv",
    CODEC_LONG_NAME("AGV1 (EZ-Flash GBA video)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AGV,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .p.priv_class   = &agv_class,
    .priv_data_size = sizeof(AGVEncContext),
    .init           = agv_encode_init,
    FF_CODEC_ENCODE_CB(agv_encode_frame),
    .close          = agv_encode_close,
    .defaults       = agv_defaults,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
};
