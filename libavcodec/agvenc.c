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
 * AGV1 encoder (bitstream described in agvdec.c): a port of the frame
 * encoder of gbavideo's GBA Video Studio (agv_batch_encode.py, by Kestrel,
 * https://github.com/gbavideo/gbavideo.github.io) that gives its frames
 * byte for byte. Each 4x4 cell is skipped when it barely changed, filled
 * when flat, otherwise split into two colours, or four (k-means) when two
 * leave too much error. A frame over its byte budget gives up four-colour
 * cells, then the least-changed cells, then two-colour cells.
 */

#include <stdlib.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "agv.h"
#include "avcodec.h"
#include "bytestream.h"
#include "codec_internal.h"
#include "encode.h"

typedef struct AGVEncContext {
    const AVClass *class;
    int kbps;
    int skip_thr, solid_thr, mode2_thr;
    int max_frame_bytes;
    int64_t frame_num;
    uint8_t prev[AGV_CELLS][16][3];
} AGVEncContext;

/* Per-cell analysis of one frame. */
typedef struct Cell {
    int mode, sub, demoted_a, demoted_c;
    int span, max_diff, mean_diff, diff_score, mode2_err;
    uint16_t c_solid, m2[3], m3[6];
} Cell;

static const int agv_words[4] = { 0, 1, 3, 6 };

static inline uint16_t rgb555(int r, int g, int b)
{
    return ((r >> 3) & 31) | ((g >> 3) & 31) << 5 | ((b >> 3) & 31) << 10;
}

static inline int dist2(const int *a, const int *b)
{
    return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) +
           (a[2] - b[2]) * (a[2] - b[2]);
}

static int argmax16(const int *v)
{
    int best = 0;
    for (int i = 1; i < 16; i++)
        if (v[i] > v[best])
            best = i;
    return best;
}

static void analyse_cell(AGVEncContext *s, Cell *c, int idx, int px[16][3],
                         int key, int skip_thr, int solid_thr, int mode2_thr)
{
    int mn[4] = { 255, 255, 255, 255 }, mx[4] = { 0 }, sum[3] = { 0 };
    int d0[16], d1[16], p0, p1, mean[3];

    for (int k = 0; k < 16; k++) {
        int l = (px[k][0] * 77 + px[k][1] * 150 + px[k][2] * 29) >> 8;
        for (int ch = 0; ch < 4; ch++) {
            int v = ch < 3 ? px[k][ch] : l;
            mn[ch] = FFMIN(mn[ch], v);
            mx[ch] = FFMAX(mx[ch], v);
        }
        for (int ch = 0; ch < 3; ch++)
            sum[ch] += px[k][ch];
    }
    c->span = FFMAX(FFMAX(mx[0] - mn[0], mx[1] - mn[1]), FFMAX(mx[2] - mn[2], mx[3] - mn[3]));

    if (!key) {
        int maxd = 0, sumd = 0;
        for (int k = 0; k < 16; k++) {
            const uint8_t *q = s->prev[idx][k];
            int md = 0;
            if ((px[k][0] >> 3) == (q[0] >> 3) && (px[k][1] >> 3) == (q[1] >> 3) &&
                (px[k][2] >> 3) == (q[2] >> 3))
                continue;
            for (int ch = 0; ch < 3; ch++) {
                int d = abs(px[k][ch] - q[ch]);
                md = FFMAX(md, d);
                sumd += d;
            }
            maxd = FFMAX(maxd, md);
        }
        c->max_diff   = maxd;
        c->mean_diff  = sumd >> 4;
        c->diff_score = sumd + (maxd << 3);
    } else {
        c->max_diff = c->mean_diff = 255;
        c->diff_score = 1000000;
    }

    c->c_solid = ((sum[0] >> 7) & 31) | ((sum[1] >> 7) & 31) << 5 | ((sum[2] >> 7) & 31) << 10;
    c->sub = c->mode2_err = 0;
    c->demoted_a = c->demoted_c = 0;

    if (!key && c->max_diff <= skip_thr && c->mean_diff <= skip_thr) {
        c->mode = 0;
        return;
    }
    if (c->span <= solid_thr) {
        c->mode = 1;
        return;
    }

    /* Two-colour split: farthest from the mean, then the farthest pair. */
    for (int ch = 0; ch < 3; ch++)
        mean[ch] = sum[ch] >> 4;
    for (int k = 0; k < 16; k++)
        d0[k] = dist2(px[k], mean);
    p0 = argmax16(d0);
    for (int k = 0; k < 16; k++)
        d0[k] = dist2(px[k], px[p0]);
    p1 = argmax16(d0);
    for (int k = 0; k < 16; k++)
        d1[k] = dist2(px[k], px[p1]);
    p0 = argmax16(d1);
    for (int k = 0; k < 16; k++)
        d0[k] = dist2(px[k], px[p0]);

    {
        int hi_cnt = 0, sum_hi[3] = { 0 }, m_hi[3], m_lo[3], err = 0, eff_thr;
        int pmin = 255, pmax = 0;
        unsigned bits = 0;

        for (int k = 0; k < 16; k++) {
            if (d1[k] < d0[k]) {
                bits |= 1 << k;
                hi_cnt++;
                for (int ch = 0; ch < 3; ch++)
                    sum_hi[ch] += px[k][ch];
            }
            for (int ch = 0; ch < 3; ch++) {
                pmin = FFMIN(pmin, px[k][ch]);
                pmax = FFMAX(pmax, px[k][ch]);
            }
        }
        for (int ch = 0; ch < 3; ch++) {
            m_hi[ch] = lrint((double)sum_hi[ch] / FFMAX(1, hi_cnt));
            m_lo[ch] = lrint((double)(sum[ch] - sum_hi[ch]) / FFMAX(1, 16 - hi_cnt));
        }
        for (int k = 0; k < 16; k++) {
            const int *r = bits >> k & 1 ? m_hi : m_lo;
            int e = 0;
            for (int ch = 0; ch < 3; ch++)
                e = FFMAX(e, abs(px[k][ch] - r[ch]));
            err += e;
        }
        err >>= 4;
        /* Subtitle edges in the bottom band always get four colours. */
        c->sub = idx >= 1500 && pmin <= 28 && pmax >= 195;
        eff_thr = c->sub ? 1 : mode2_thr;
        c->mode2_err = c->sub ? err + 5000 : err;
        c->m2[0] = rgb555(m_lo[0], m_lo[1], m_lo[2]);
        c->m2[1] = rgb555(m_hi[0], m_hi[1], m_hi[2]);
        c->m2[2] = bits;

        if (!c->sub && c->m2[0] == c->m2[1] && err <= eff_thr) {
            c->c_solid = c->m2[0];
            c->mode = 1;
            return;
        }
        if (err <= eff_thr) {
            c->mode = 2;
            return;
        }
    }

    /* Four colours: farthest-point seeds, then two k-means passes. */
    {
        int m01[16], m012[16], d2[16], p2, p3, b[16], cnt[4];
        float cent[4][3], sums[4][3];
        uint16_t fallback = c->m2[0];

        for (int k = 0; k < 16; k++)
            m01[k] = FFMIN(d0[k], d1[k]);
        p2 = argmax16(m01);
        for (int k = 0; k < 16; k++) {
            d2[k] = dist2(px[k], px[p2]);
            m012[k] = FFMIN(m01[k], d2[k]);
        }
        p3 = argmax16(m012);
        for (int ch = 0; ch < 3; ch++) {
            cent[0][ch] = px[p0][ch];
            cent[1][ch] = px[p2][ch];
            cent[2][ch] = px[p3][ch];
            cent[3][ch] = px[p1][ch];
        }
        for (int it = 0; it < 3; it++) {
            memset(cnt, 0, sizeof(cnt));
            memset(sums, 0, sizeof(sums));
            for (int k = 0; k < 16; k++) {
                float best = 0;
                b[k] = 0;
                for (int j = 0; j < 4; j++) {
                    float dr = px[k][0] - cent[j][0], dg = px[k][1] - cent[j][1],
                          db = px[k][2] - cent[j][2];
                    float d = dr * dr + dg * dg + db * db;
                    if (!j || d < best) {
                        best = d;
                        b[k] = j;
                    }
                }
                cnt[b[k]]++;
                for (int ch = 0; ch < 3; ch++)
                    sums[b[k]][ch] += px[k][ch];
            }
            if (it < 2)
                for (int j = 0; j < 4; j++)
                    if (cnt[j])
                        for (int ch = 0; ch < 3; ch++)
                            cent[j][ch] = sums[j][ch] / cnt[j];
        }
        c->m3[4] = c->m3[5] = 0;
        for (int k = 0; k < 16; k++)
            c->m3[4 + (k >> 3)] |= b[k] << ((k & 7) * 2);
        for (int j = 0; j < 4; j++) {
            if (cnt[j])
                fallback = rgb555(lrintf(sums[j][0] / cnt[j]), lrintf(sums[j][1] / cnt[j]),
                                  lrintf(sums[j][2] / cnt[j]));
            c->m3[j] = fallback;
        }
        c->mode = 3;
    }
}

static uint16_t exit_colour(const Cell *c)
{
    return c->mode == 1 ? c->c_solid : c->mode == 2 ? c->m2[0] : c->m3[3];
}

/* Payload words; a key frame's mode-1 runs of one colour cost nothing. */
static int payload_words(const Cell *cells, int key)
{
    int w = 0;
    uint16_t prev = 0;
    for (int i = 0; i < AGV_CELLS; i++) {
        w += agv_words[cells[i].mode];
        if (key) {
            if (cells[i].mode == 1 && cells[i].c_solid == prev)
                w--;
            prev = exit_colour(&cells[i]);
        }
    }
    return w;
}

static const Cell *sort_cells;
static int sort_key;

static int cmp_cells(const void *a, const void *b)
{
    const Cell *ca = sort_cells + *(const int *)a, *cb = sort_cells + *(const int *)b;
    int va = sort_key == 0 ? ca->mode2_err : sort_key == 1 ? ca->diff_score : ca->span;
    int vb = sort_key == 0 ? cb->mode2_err : sort_key == 1 ? cb->diff_score : cb->span;
    /* the index tie-break keeps the order stable, like NumPy's mergesort */
    return va != vb ? (va > vb) - (va < vb) : *(const int *)a - *(const int *)b;
}

static int sorted_list(const Cell *cells, int *list, int (*pick)(const Cell *, void *),
                       void *opaque, int key)
{
    int n = 0;
    for (int i = 0; i < AGV_CELLS; i++)
        if (pick(&cells[i], opaque))
            list[n++] = i;
    sort_cells = cells;
    sort_key   = key;
    qsort(list, n, sizeof(*list), cmp_cells);
    return n;
}

static int pick_m3(const Cell *c, void *o) { return c->mode == 3 && !c->sub; }
static int pick_m2(const Cell *c, void *o) { return c->mode == 2 && !c->sub; }
static int pick_static(const Cell *c, void *o)
{
    const int *t = o;
    return c->mode > 0 && !c->sub && c->mean_diff <= t[0] && c->max_diff <= t[1];
}

static av_cold int agv_encode_init(AVCodecContext *avctx)
{
    AGVEncContext *s = avctx->priv_data;

    if (avctx->width != AGV_WIDTH || avctx->height != AGV_HEIGHT) {
        av_log(avctx, AV_LOG_ERROR, "AGV is %dx%d only (got %dx%d); scale first, e.g. -s %dx%d\n",
               AGV_WIDTH, AGV_HEIGHT, avctx->width, avctx->height, AGV_WIDTH, AGV_HEIGHT);
        return AVERROR(EINVAL);
    }
    if (avctx->bit_rate > 0)
        s->kbps = avctx->bit_rate / 1000;
    if (avctx->gop_size <= 0) /* gbavideo: one key frame a second */
        avctx->gop_size = FFMAX(1, lrint(av_q2d(av_inv_q(avctx->time_base))));
    return 0;
}

static int agv_encode_frame(AVCodecContext *avctx, AVPacket *pkt,
                            const AVFrame *frame, int *got_packet)
{
    AGVEncContext *s = avctx->priv_data;
    int fps = FFMAX(1, lrint(av_q2d(av_inv_q(avctx->time_base))));
    int key = s->frame_num % avctx->gop_size == 0, first = s->frame_num == 0;
    int kbps = s->kbps;
    int skip_t  = s->skip_thr >= 0 ? s->skip_thr : kbps >= 1200 ? 3 : kbps >= 75 ? 5 : kbps >= 52 ? 6 : kbps >= 38 ? 8 : 10;
    int solid_t = s->solid_thr >= 0 ? s->solid_thr : kbps >= 1200 ? 2 : kbps >= 75 ? 4 : kbps >= 52 ? 5 : 6;
    int m2_t    = s->mode2_thr >= 0 ? s->mode2_thr : kbps >= 1200 ? 5 : kbps >= 75 ? 9 : kbps >= 52 ? 11 : kbps >= 38 ? 13 : 15;
    int kf_int = avctx->gop_size;
    /* shortcut: steady-state budget per GOP (a key frame costs 4 P frames); the
     * gbavideo tool also spreads the whole file's remaining budget, which needs
     * the frame count up front. Upgrade if long encodes drift off target. */
    double target_bpf = 400 + kbps * 950.0 / fps;
    double base = target_bpf * kf_int / (kf_int + 3.0);
    int max_bytes = key ? (first ? 29400 : FFMIN(28800, FFMAX(3200, lrint(base * 4.4))))
                        : FFMIN(26000, FFMAX(750, lrint(base * 1.15)));
    int max_words;
    Cell *cells;
    int *list;
    uint8_t *p;

    if (s->max_frame_bytes)
        max_bytes = FFMIN(max_bytes, s->max_frame_bytes);
    max_words = FFMAX(0, (max_bytes - AGV_MODE_BYTES) / 2);
    int cur, size, ret;

    cells = av_malloc_array(AGV_CELLS, sizeof(*cells));
    list  = av_malloc_array(AGV_CELLS, sizeof(*list));
    if (!cells || !list) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    for (int i = 0; i < AGV_CELLS; i++) {
        int px[16][3];
        const uint8_t *src = frame->data[0] + (i / AGV_CELLS_W) * 4 * frame->linesize[0] + (i % AGV_CELLS_W) * 12;
        for (int k = 0; k < 16; k++)
            for (int ch = 0; ch < 3; ch++)
                px[k][ch] = src[(k >> 2) * frame->linesize[0] + (k & 3) * 3 + ch];
        analyse_cell(s, &cells[i], i, px, key, skip_t, first ? 1 : solid_t,
                     first ? FFMIN(3, m2_t) : m2_t);
    }

    /* Over budget: four colours -> two, static cells -> skipped, two -> one. */
    cur = payload_words(cells, key);
    if (cur > max_words) {
        int n = sorted_list(cells, list, pick_m3, NULL, 0);
        n = FFMIN(n, (cur - max_words + 2) / 3);
        for (int i = 0; i < n; i++) {
            cells[list[i]].mode = 2;
            cells[list[i]].demoted_a = 1;
        }
        cur = payload_words(cells, key);
    }
    if (!key && cur > max_words) {
        int t[2] = { max_words < 1400 ? 32 : max_words < 2100 ? 22 : 14,
                     max_words < 1400 ? 52 : max_words < 2100 ? 38 : 26 };
        int n = sorted_list(cells, list, pick_static, t, 1), saved = 0;
        for (int i = 0; i < n && saved < cur - max_words; i++) {
            saved += agv_words[cells[list[i]].mode];
            cells[list[i]].mode = 0;
            cells[list[i]].demoted_a = 0;
        }
        cur -= saved;
    }
    if (cur > max_words) {
        int n = sorted_list(cells, list, pick_m2, NULL, 2);
        n = FFMIN(n, (cur - max_words + 1) / 2);
        for (int i = 0; i < n; i++) {
            cells[list[i]].mode = 1;
            cells[list[i]].demoted_a = 0;
            cells[list[i]].demoted_c = 1;
        }
    }

    size = AGV_MODE_BYTES + 2 * payload_words(cells, key);
    size = FFALIGN(size, 4);
    if ((ret = ff_get_encode_buffer(avctx, pkt, size, 0)) < 0)
        goto end;
    memset(pkt->data, 0, size);
    p = pkt->data + AGV_MODE_BYTES;
    {
        uint16_t prev = 0;
        for (int i = 0; i < AGV_CELLS; i++) {
            Cell *c = &cells[i];
            int m = c->mode;
            if (key && m == 1 && c->c_solid == prev)
                m = 0;
            if (key)
                prev = exit_colour(c);
            pkt->data[i >> 2] |= m << ((i & 3) * 2);
            if (m == 1) {
                bytestream_put_le16(&p, c->c_solid);
            } else if (m == 2) {
                for (int j = 0; j < 3; j++)
                    bytestream_put_le16(&p, c->m2[j]);
            } else if (m == 3) {
                for (int j = 0; j < 6; j++)
                    bytestream_put_le16(&p, c->m3[j]);
            }
        }
    }

    /* The reference is the source for coded cells, or the demoted reconstruction. */
    for (int i = 0; i < AGV_CELLS; i++) {
        Cell *c = &cells[i];
        const uint8_t *src = frame->data[0] + (i / AGV_CELLS_W) * 4 * frame->linesize[0] + (i % AGV_CELLS_W) * 12;
        if (!c->mode)
            continue;
        for (int k = 0; k < 16; k++) {
            uint16_t col;
            if (c->demoted_a)
                col = c->m2[c->m2[2] >> k & 1 ? 1 : 0];
            else if (c->demoted_c)
                col = c->c_solid;
            else {
                memcpy(s->prev[i][k], src + (k >> 2) * frame->linesize[0] + (k & 3) * 3, 3);
                continue;
            }
            s->prev[i][k][0] = (col & 31) << 3;
            s->prev[i][k][1] = (col >> 5 & 31) << 3;
            s->prev[i][k][2] = (col >> 10 & 31) << 3;
        }
    }

    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    s->frame_num++;
    *got_packet = 1;
    ret = 0;
end:
    av_free(cells);
    av_free(list);
    return ret;
}

#define OFFSET(x) offsetof(AGVEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption agv_options[] = {
    { "kbps", "gbavideo's rate setting: cell thresholds and frame budget (-b:v overrides)",
      OFFSET(kbps), AV_OPT_TYPE_INT, { .i64 = 150 }, 10, 100000, VE },
    { "skip_threshold", "largest change (0-255) an inter cell may ignore (-1: from the rate)",
      OFFSET(skip_thr), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 255, VE },
    { "solid_threshold", "largest spread (0-255) of a cell coded as one colour (-1: from the rate)",
      OFFSET(solid_thr), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 255, VE },
    { "mode2_threshold", "largest mean error (0-255) of a two-colour cell (-1: from the rate)",
      OFFSET(mode2_thr), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 255, VE },
    { "max_frame_bytes", "hard byte cap per frame, e.g. 9600 for an .aga cover (0: budget only)",
      OFFSET(max_frame_bytes), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 30000, VE },
    { NULL },
};

static const AVClass agv_encoder_class = {
    .class_name = "agv encoder",
    .item_name  = av_default_item_name,
    .option     = agv_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault agv_defaults[] = {
    { "b", "0" }, /* so -kbps applies unless -b:v is given */
    { "g", "0" }, /* one key frame a second, as gbavideo */
    { NULL },
};

const FFCodec ff_agv_encoder = {
    .p.name         = "agv",
    CODEC_LONG_NAME("AGV1 (EZ-Flash GBA video)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AGV,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .priv_data_size = sizeof(AGVEncContext),
    .p.priv_class   = &agv_encoder_class,
    .init           = agv_encode_init,
    FF_CODEC_ENCODE_CB(agv_encode_frame),
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
    .defaults       = agv_defaults,
};
