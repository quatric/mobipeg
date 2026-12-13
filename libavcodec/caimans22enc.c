/*
 * Caimans 2.2 GBA Video encoders (video and audio)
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
 * Encoders for the Caimans 2.2 GBA Video codecs that libavcodec/caimans22dec.c
 * reads.
 *
 * Video. A picture is 240x104 (rows 28..131 of the 240x160 Mode 3 screen,
 * the rest stays black) cut into 4x4 tiles. A tile is either left alone, or
 * is one cell of the "simple" cache (a 6 byte cell: four luma values, one for
 * each 2x2 quarter, and a chroma pair for the tile), or is four cells of the
 * "complex" cache (one per quarter, each cell four luma values and its own
 * chroma pair). Each luma value is turned into a pixel through one of two
 * RGB555 tables that round differently, which lays a checkerboard of the two
 * over every 2x2 quarter. Both caches have 256 slots that records replace:
 * a key record (type 0x10) clears everything and writes dense codebooks, a
 * delta record (0x11) rewrites the slots it names and then lists the tiles
 * that change.
 *
 * The encoder is vector quantisation. A key picture trains both codebooks
 * with k-means over the picture's own tiles; a delta picture skips the tiles
 * that are close enough, codes the rest with the best cell already in a
 * cache, and where a new cell is worth its 48 bits writes it over the least
 * recently used slot. The choices are made on distortion + lambda * bits, and
 * the encoder keeps the same frame buffer and caches the decoder will have, so
 * its picture is the decoder's picture bit for bit (-recon dumps it).
 *
 * Audio. The player's own IMA ADPCM: 4 bit codes, the usual step table with the
 * index steps {-1,-1,-1,-1,2,4,7,12}, an extra step/2 for the largest
 * magnitude, state carried over the whole stream, no block headers. The
 * encoder picks the code that lands closest to each sample.
 */

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/file_open.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "adpcm_data.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

#define WIDTH       240
#define HEIGHT      160
#define DISPLAY_Y   28
#define CODED_H     104
#define TILES_X     (WIDTH / 4)
#define TILES_Y     (CODED_H / 4)
#define NTILES      (TILES_X * TILES_Y)
#define NSLOT       256
#define NEW_BITS    48                  /* a six byte cache update */
#define HEADER_SIZE 22
#define MAX_RECORD  65000
#define SIMPLE      0
#define COMPLEX     1

typedef struct Cell {
    uint8_t idx[4];
    int8_t  d1, d2;
} Cell;

typedef struct Cache {
    Cell     cell[NSLOT];
    uint16_t pix[NSLOT][8];             /* what the decoder's cell holds */
    uint8_t  valid[NSLOT];
    uint8_t  dirty[NSLOT];
    int      last_use[NSLOT];
} Cache;

typedef struct TileOp {
    uint8_t kind;                       /* 0 skip, 1 simple, 2 complex */
    uint8_t idx[4];
} TileOp;

typedef struct TileInfo {
    int      e0;                        /* error of leaving the tile as it is */
    int      fitted;
    Cell     simple;
    int      simple_err;
    Cell     quad[4];
    int      quad_err[4];
    double   gain;
} TileInfo;

typedef struct Decision {
    int    kind;
    double j;
    int    new_simple;                  /* simple cell must be installed */
    Cell   simple;
    int    slot;                        /* simple slot, if existing */
    int    new_quad[4];
    Cell   quad[4];
    int    qslot[4];
} Decision;

typedef struct Caimans22EncContext {
    const AVClass *class;
    double  lambda;
    int     keyint;
    int     max_record;
    int     key_simple, key_complex;
    char   *recon;
    FILE   *recon_fp;

    uint8_t tab[2][512];
    uint8_t e8[32];

    Cache   cache[2];
    uint16_t fb[WIDTH * HEIGHT];
    uint16_t save_fb[WIDTH * HEIGHT];
    int     frame_no, since_key;
    double  cur_lambda;
    int     keyframe;

    uint8_t  tt[NTILES][16][3];
    TileInfo info[NTILES];
    TileOp   ops[NTILES];
    uint32_t seed;
    uint8_t  buf[MAX_RECORD + 4096];
    int      buf_len;
} Caimans22EncContext;

/* ------------------------------------------------------------------ */
/* the decoder's pixel model                                          */

static inline uint16_t mkpix(const Caimans22EncContext *s, int t, int idx, int d1, int d2)
{
    const int dr = 2 * d2, dg = -d2 - ((d1 + 1) >> 1), db = 2 * d1;

    return s->tab[t][128 + idx + dr] |
           s->tab[t][128 + idx + dg] << 5 |
           s->tab[t][128 + idx + db] << 10;
}

static void cache_set(Caimans22EncContext *s, int which, int slot, const Cell *c)
{
    Cache *k = &s->cache[which];
    uint16_t pair[4][2];

    for (int i = 0; i < 4; i++)
        for (int t = 0; t < 2; t++)
            pair[i][t] = mkpix(s, t, c->idx[i], c->d1, c->d2);
    if (which == COMPLEX) {
        k->pix[slot][0] = pair[0][0];
        k->pix[slot][1] = pair[1][1];
        k->pix[slot][2] = pair[2][1];
        k->pix[slot][3] = pair[3][0];
    } else {
        for (int i = 0; i < 4; i++)
            for (int t = 0; t < 2; t++)
                k->pix[slot][2 * i + t] = pair[i][t];
    }
    k->cell[slot]  = *c;
    k->valid[slot] = 1;
}

static inline int perr(const Caimans22EncContext *s, uint16_t p, const uint8_t *t)
{
    const int r = s->e8[p & 31] - t[0];
    const int g = s->e8[(p >> 5) & 31] - t[1];
    const int b = s->e8[(p >> 10) & 31] - t[2];

    return 3 * r * r + 4 * g * g + 2 * b * b;
}

/* tile pixel (row, col) of quarter q, pixel k */
static inline int quad_pos(int q, int k)
{
    return ((q >> 1) * 2 + (k >> 1)) * 4 + (q & 1) * 2 + (k & 1);
}

static int simple_err(const Caimans22EncContext *s, const uint16_t *sp,
                      const uint8_t tt[16][3])
{
    int e = 0;

    for (int q = 0; q < 4; q++) {
        const uint16_t *p = sp + 2 * q;

        e += perr(s, p[0], tt[quad_pos(q, 0)]) + perr(s, p[1], tt[quad_pos(q, 1)]) +
             perr(s, p[1], tt[quad_pos(q, 2)]) + perr(s, p[0], tt[quad_pos(q, 3)]);
    }
    return e;
}

static int quad_err(const Caimans22EncContext *s, const uint16_t *cp,
                    const uint8_t tt[16][3], int q)
{
    return perr(s, cp[0], tt[quad_pos(q, 0)]) + perr(s, cp[1], tt[quad_pos(q, 1)]) +
           perr(s, cp[2], tt[quad_pos(q, 2)]) + perr(s, cp[3], tt[quad_pos(q, 3)]);
}

/* ------------------------------------------------------------------ */
/* fitting a cell to target pixels                                    */

static const uint8_t quad_tab[4] = { 0, 1, 1, 0 };

static void fit_chroma(const uint8_t *const *tp, int n, int *d1, int *d2)
{
    double su = 0, sv = 0;

    for (int p = 0; p < n; p++) {
        const double y = (2.0 * tp[p][0] + 4.0 * tp[p][1] + tp[p][2]) / 7.0;

        su += (tp[p][2] - y) / 2;
        sv += (tp[p][0] - y) / 2;
    }
    *d1 = av_clip(lrint(su / n), -90, 90);
    *d2 = av_clip(lrint(sv / n), -90, 90);
}

/* the luma index that, with this chroma, comes closest to the n target pixels */
static int best_y(const Caimans22EncContext *s, const uint8_t *const *tp,
                  const uint8_t *tsel, int n, int d1, int d2, int *err)
{
    const int dr = 2 * d2, dg = -d2 - ((d1 + 1) >> 1), db = 2 * d1;
    const int lo = FFMAX(0, -128 - FFMIN3(dr, dg, db));
    const int hi = FFMIN(255, 383 - FFMAX3(dr, dg, db));
    long sum = 0;
    int y0, best = INT_MAX, by;

    for (int p = 0; p < n; p++)
        sum += 3 * (tp[p][0] - dr) + 4 * (tp[p][1] - dg) + 2 * (tp[p][2] - db);
    y0 = av_clip((int)lrint((double)sum / (9.0 * n)), lo, hi);
    by = y0;
    for (int y = FFMAX(lo, y0 - 4); y <= FFMIN(hi, y0 + 4); y++) {
        int e = 0;

        for (int p = 0; p < n; p++) {
            const uint8_t *tab = s->tab[tsel[p]];
            const int r = s->e8[tab[128 + y + dr]] - tp[p][0];
            const int g = s->e8[tab[128 + y + dg]] - tp[p][1];
            const int b = s->e8[tab[128 + y + db]] - tp[p][2];

            e += 3 * r * r + 4 * g * g + 2 * b * b;
        }
        if (e < best) {
            best = e;
            by   = y;
        }
    }
    *err = best;
    return by;
}

static void fit_quad(const Caimans22EncContext *s, const uint8_t tt[16][3], int q,
                     Cell *c, int *err)
{
    const uint8_t *tp[4];
    int d1, d2, total = 0;

    for (int k = 0; k < 4; k++)
        tp[k] = tt[quad_pos(q, k)];
    fit_chroma(tp, 4, &d1, &d2);
    c->d1 = d1;
    c->d2 = d2;
    for (int k = 0; k < 4; k++) {
        int e;

        c->idx[k] = best_y(s, &tp[k], &quad_tab[k], 1, d1, d2, &e);
        total += e;
    }
    *err = total;
}

static void fit_simple(const Caimans22EncContext *s, const uint8_t tt[16][3],
                       Cell *c, int *err)
{
    const uint8_t *all[16];
    int d1, d2, total = 0;

    for (int i = 0; i < 16; i++)
        all[i] = tt[i];
    fit_chroma(all, 16, &d1, &d2);
    c->d1 = d1;
    c->d2 = d2;
    for (int q = 0; q < 4; q++) {
        const uint8_t *tp[4];
        int e;

        for (int k = 0; k < 4; k++)
            tp[k] = tt[quad_pos(q, k)];
        c->idx[q] = best_y(s, tp, quad_tab, 4, d1, d2, &e);
        total += e;
    }
    *err = total;
}

static inline int feat_dist(const Cell *a, const Cell *b)
{
    int d = 0;

    for (int i = 0; i < 4; i++)
        d += (a->idx[i] - b->idx[i]) * (a->idx[i] - b->idx[i]);
    d += 4 * ((a->d1 - b->d1) * (a->d1 - b->d1) + (a->d2 - b->d2) * (a->d2 - b->d2));
    return d;
}

/* the cell of cache `which` that looks best on the tile: q is the quarter for
 * COMPLEX, ignored for SIMPLE */
static int find_existing(const Caimans22EncContext *s, int which, const Cell *ideal,
                         const uint8_t tt[16][3], int q, int *best_err)
{
    const Cache *k = &s->cache[which];
    int short_d[3] = { INT_MAX, INT_MAX, INT_MAX }, short_s[3] = { -1, -1, -1 };
    int best = -1;

    *best_err = INT_MAX;
    for (int i = 0; i < NSLOT; i++) {
        int d;

        if (!k->valid[i])
            continue;
        d = feat_dist(&k->cell[i], ideal);
        if (d < short_d[2]) {
            int j = 2;

            while (j > 0 && d < short_d[j - 1]) {
                short_d[j] = short_d[j - 1];
                short_s[j] = short_s[j - 1];
                j--;
            }
            short_d[j] = d;
            short_s[j] = i;
        }
    }
    for (int j = 0; j < 3; j++) {
        int e;

        if (short_s[j] < 0)
            break;
        e = which == SIMPLE ? simple_err(s, k->pix[short_s[j]], tt)
                            : quad_err(s, k->pix[short_s[j]], tt, q);
        if (e < *best_err) {
            *best_err = e;
            best      = short_s[j];
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* tile decisions                                                     */

static void ensure_fit(Caimans22EncContext *s, int t)
{
    TileInfo *ti = &s->info[t];

    if (ti->fitted)
        return;
    fit_simple(s, s->tt[t], &ti->simple, &ti->simple_err);
    for (int q = 0; q < 4; q++)
        fit_quad(s, s->tt[t], q, &ti->quad[q], &ti->quad_err[q]);
    ti->fitted = 1;
}

static void eval_tile(Caimans22EncContext *s, int t, int allow_new, Decision *d)
{
    TileInfo *ti = &s->info[t];
    const double lam = s->cur_lambda;
    const int sbits = s->keyframe ? 9 : 10, cbits = s->keyframe ? 33 : 34;
    int es, eq[4], qs[4], slot;
    double j_simple, j_complex = 0;

    memset(d, 0, sizeof(*d));
    d->j    = DBL_MAX;
    d->kind = 0;
    if (!s->keyframe) {
        d->j = ti->e0 + lam;
        if (ti->e0 < 9 * lam)
            return;
    }
    ensure_fit(s, t);

    /* one simple cell */
    slot = find_existing(s, SIMPLE, &ti->simple, s->tt[t], 0, &es);
    if (slot >= 0 && es + lam * sbits < d->j) {
        d->j = es + lam * sbits;
        d->kind = 1;
        d->new_simple = 0;
        d->slot = slot;
    }
    if (allow_new) {
        j_simple = ti->simple_err + lam * (sbits + NEW_BITS);
        if (j_simple < d->j) {
            d->j = j_simple;
            d->kind = 1;
            d->new_simple = 1;
            d->simple = ti->simple;
        }
    }

    /* four complex cells */
    for (int q = 0; q < 4; q++) {
        int e;

        qs[q] = find_existing(s, COMPLEX, &ti->quad[q], s->tt[t], q, &e);
        eq[q] = qs[q] >= 0 ? e : INT_MAX / 8;
    }
    {
        Decision c = { 0 };

        for (int q = 0; q < 4; q++) {
            const double fresh = ti->quad_err[q] + lam * NEW_BITS;

            if (allow_new && fresh < eq[q]) {
                c.new_quad[q] = 1;
                c.quad[q]     = ti->quad[q];
                j_complex    += fresh;
            } else {
                c.qslot[q] = qs[q];
                j_complex += eq[q];
            }
        }
        j_complex += lam * cbits;
        if (j_complex < d->j) {
            int ok = 1;

            for (int q = 0; q < 4; q++)
                ok &= c.new_quad[q] || c.qslot[q] >= 0;
            if (ok) {
                c.kind = 2;
                c.j    = j_complex;
                *d     = c;
            }
        }
    }
}

static int count_victims(const Caimans22EncContext *s, int which)
{
    const Cache *k = &s->cache[which];
    int n = 0;

    for (int i = 0; i < NSLOT; i++)
        n += !k->valid[i] || k->last_use[i] < s->frame_no;
    return n;
}

static int take_victim(Caimans22EncContext *s, int which)
{
    Cache *k = &s->cache[which];
    int best = -1, age = INT_MAX;

    for (int i = 0; i < NSLOT; i++) {
        const int a = k->valid[i] ? k->last_use[i] : -2;

        if (k->valid[i] && k->last_use[i] >= s->frame_no)
            continue;
        if (a < age) {
            age  = a;
            best = i;
        }
    }
    return best;
}

/* settle a tile; installs any new cells and marks what it uses */
static void decide_tile(Caimans22EncContext *s, int t, int allow_new)
{
    Decision d;
    TileOp *op = &s->ops[t];

    eval_tile(s, t, allow_new, &d);
    if (d.kind) {
        int need[2] = { 0, 0 };

        need[SIMPLE]  = d.kind == 1 && d.new_simple;
        for (int q = 0; q < 4; q++)
            need[COMPLEX] += d.kind == 2 && d.new_quad[q];
        if (need[SIMPLE] > count_victims(s, SIMPLE) ||
            need[COMPLEX] > count_victims(s, COMPLEX)) {
            eval_tile(s, t, 0, &d);
        }
    }
    memset(op, 0, sizeof(*op));
    op->kind = d.kind;
    if (d.kind == 1) {
        int slot = d.slot;

        if (d.new_simple) {
            slot = take_victim(s, SIMPLE);
            cache_set(s, SIMPLE, slot, &d.simple);
            s->cache[SIMPLE].dirty[slot] = 1;
        }
        s->cache[SIMPLE].last_use[slot] = s->frame_no;
        op->idx[0] = slot;
    } else if (d.kind == 2) {
        for (int q = 0; q < 4; q++) {
            int slot = d.qslot[q];

            if (d.new_quad[q]) {
                slot = take_victim(s, COMPLEX);
                cache_set(s, COMPLEX, slot, &d.quad[q]);
                s->cache[COMPLEX].dirty[slot] = 1;
            }
            s->cache[COMPLEX].last_use[slot] = s->frame_no;
            op->idx[q] = slot;
        }
    }
}

static void render_tile(Caimans22EncContext *s, int t, const TileOp *op)
{
    const int x = (t % TILES_X) * 4, y = DISPLAY_Y + (t / TILES_X) * 4;
    uint16_t *d = s->fb + y * WIDTH + x;

    if (op->kind == 1) {
        const uint16_t *p = s->cache[SIMPLE].pix[op->idx[0]];

        for (int q = 0; q < 4; q++) {
            uint16_t *o = d + (q >> 1) * 2 * WIDTH + (q & 1) * 2;

            o[0]         = p[2 * q];
            o[1]         = p[2 * q + 1];
            o[WIDTH]     = p[2 * q + 1];
            o[WIDTH + 1] = p[2 * q];
        }
    } else if (op->kind == 2) {
        for (int q = 0; q < 4; q++) {
            const uint16_t *p = s->cache[COMPLEX].pix[op->idx[q]];
            uint16_t *o = d + (q >> 1) * 2 * WIDTH + (q & 1) * 2;

            o[0]         = p[0];
            o[1]         = p[1];
            o[WIDTH]     = p[2];
            o[WIDTH + 1] = p[3];
        }
    }
}

/* ------------------------------------------------------------------ */
/* k-means for the key picture's codebooks                            */

static uint32_t rnd(Caimans22EncContext *s)
{
    s->seed = s->seed * 1664525u + 1013904223u;
    return s->seed >> 8;
}

static float dist6(const float *a, const float *b)
{
    float d = 0;

    for (int i = 0; i < 6; i++)
        d += (a[i] - b[i]) * (a[i] - b[i]);
    return d;
}

static int kmeans(Caimans22EncContext *s, const float (*v)[6], int n, int k,
                  float (*c)[6])
{
    float *d2 = av_malloc_array(n, sizeof(*d2));
    int *asg = av_malloc_array(n, sizeof(*asg));
    double (*sum)[6] = av_calloc(k, sizeof(*sum));
    int *cnt = av_calloc(k, sizeof(*cnt));

    if (!d2 || !asg || !sum || !cnt) {
        av_free(d2); av_free(asg); av_free(sum); av_free(cnt);
        return AVERROR(ENOMEM);
    }
    memcpy(c[0], v[rnd(s) % n], sizeof(c[0]));
    for (int i = 0; i < n; i++)
        d2[i] = dist6(v[i], c[0]);
    for (int j = 1; j < k; j++) {
        double total = 0, r;
        int pick = n - 1;

        for (int i = 0; i < n; i++)
            total += d2[i];
        if (total <= 0) {
            memcpy(c[j], v[rnd(s) % n], sizeof(c[j]));
        } else {
            r = (double)rnd(s) / (double)(1 << 24) * total;
            for (int i = 0; i < n; i++) {
                r -= d2[i];
                if (r <= 0) {
                    pick = i;
                    break;
                }
            }
            memcpy(c[j], v[pick], sizeof(c[j]));
        }
        for (int i = 0; i < n; i++)
            d2[i] = FFMIN(d2[i], dist6(v[i], c[j]));
    }
    for (int it = 0; it < 8; it++) {
        memset(sum, 0, k * sizeof(*sum));
        memset(cnt, 0, k * sizeof(*cnt));
        for (int i = 0; i < n; i++) {
            float bd = FLT_MAX;
            int bj = 0;

            for (int j = 0; j < k; j++) {
                const float d = dist6(v[i], c[j]);

                if (d < bd) {
                    bd = d;
                    bj = j;
                }
            }
            asg[i] = bj;
            d2[i]  = bd;
            cnt[bj]++;
            for (int m = 0; m < 6; m++)
                sum[bj][m] += v[i][m];
        }
        for (int j = 0; j < k; j++) {
            if (cnt[j]) {
                for (int m = 0; m < 6; m++)
                    c[j][m] = sum[j][m] / cnt[j];
            } else {
                int far = 0;

                for (int i = 1; i < n; i++)
                    if (d2[i] > d2[far])
                        far = i;
                memcpy(c[j], v[far], sizeof(c[j]));
                d2[far] = 0;
            }
        }
    }
    av_free(d2); av_free(asg); av_free(sum); av_free(cnt);
    return 0;
}

static void center_to_cell(const Caimans22EncContext *s, const float *c, Cell *cell)
{
    int d1 = av_clip(lrintf(c[4] / 2), -90, 90), d2 = av_clip(lrintf(c[5] / 2), -90, 90);
    const int dr = 2 * d2, dg = -d2 - ((d1 + 1) >> 1), db = 2 * d1;
    const int lo = FFMAX(0, -128 - FFMIN3(dr, dg, db));
    const int hi = FFMIN(255, 383 - FFMAX3(dr, dg, db));

    cell->d1 = d1;
    cell->d2 = d2;
    for (int i = 0; i < 4; i++)
        cell->idx[i] = av_clip(lrintf(c[i]), lo, hi);
}

static void cell_to_feat(const Cell *c, float *f)
{
    for (int i = 0; i < 4; i++)
        f[i] = c->idx[i];
    f[4] = 2 * c->d1;
    f[5] = 2 * c->d2;
}

/* ------------------------------------------------------------------ */
/* bit stream output                                                  */

typedef struct Out {
    uint8_t *p;
    int      n;
} Out;

static void put_chunk_head(Out *o, unsigned tag)
{
    AV_WL16(o->p + o->n, tag);
    o->n += 4;                          /* the length is filled in at the end */
}

static void end_chunk(Out *o, int start)
{
    if ((o->n - start) & 1)
        o->p[o->n++] = 0;
    AV_WL16(o->p + start + 2, o->n - start);
}

typedef struct MaskWriter {
    Out *o;
    int  mpos;
    int  bit;                           /* next bit, 31..0; -1 = need a word */
} MaskWriter;

static void mask_put(MaskWriter *m, int b)
{
    if (m->bit < 0) {
        m->mpos = m->o->n;
        AV_WL32(m->o->p + m->o->n, 0);
        m->o->n += 4;
        m->bit = 31;
    }
    if (b) {
        const uint32_t v = AV_RL32(m->o->p + m->mpos) | 1u << m->bit;

        AV_WL32(m->o->p + m->mpos, v);
    }
    m->bit--;
}

static void emit_dense(Out *o, unsigned tag, const Cache *k)
{
    const int st = o->n;
    int n = 0;

    put_chunk_head(o, tag);
    while (n < NSLOT && k->valid[n])
        n++;
    for (int i = 0; i < n; i++) {
        memcpy(o->p + o->n, &k->cell[i], 6);
        o->n += 6;
    }
    end_chunk(o, st);
}

static void emit_sparse(Out *o, unsigned tag, const Cache *k)
{
    const int st = o->n;

    put_chunk_head(o, tag);
    for (int g = 0; g < NSLOT / 32; g++) {
        uint32_t mask = 0;

        for (int b = 0; b < 32; b++)
            if (k->dirty[g * 32 + b])
                mask |= 0x80000000U >> b;
        AV_WL32(o->p + o->n, mask);
        o->n += 4;
        for (int b = 0; b < 32; b++) {
            if (k->dirty[g * 32 + b]) {
                memcpy(o->p + o->n, &k->cell[g * 32 + b], 6);
                o->n += 6;
            }
        }
    }
    end_chunk(o, st);
}

static void emit_raster(Caimans22EncContext *s, Out *o, int key)
{
    const int st = o->n;
    MaskWriter m = { o, 0, -1 };

    put_chunk_head(o, key ? 0x3000 : 0x3100);
    for (int t = 0; t < NTILES; t++) {
        const TileOp *op = &s->ops[t];

        if (key) {
            mask_put(&m, op->kind == 2);
            if (op->kind == 2) {
                for (int q = 0; q < 4; q++)
                    o->p[o->n++] = op->idx[q];
            } else {
                o->p[o->n++] = op->idx[0];
            }
        } else {
            mask_put(&m, op->kind != 0);
            if (op->kind) {
                mask_put(&m, op->kind == 2);
                if (op->kind == 2) {
                    for (int q = 0; q < 4; q++)
                        o->p[o->n++] = op->idx[q];
                } else {
                    o->p[o->n++] = op->idx[0];
                }
            }
        }
    }
    end_chunk(o, st);
}

static void finish_record(Out *o, int key)
{
    uint8_t *h = o->p;
    const int len = o->n;

    h[0] = key ? 0 : 1;
    AV_WB24(h + 1, len);
    AV_WL16(h + 4, WIDTH);
    AV_WL16(h + 6, CODED_H);
    h[8]  = 1;
    h[9]  = 0;
    h[10] = 0;
    h[11] = key ? 0x10 : 0x11;
    AV_WL16(h + 12, len - 10);
    AV_WL32(h + 14, 0);
    AV_WL16(h + 18, CODED_H);
    AV_WL16(h + 20, WIDTH);
}

/* ------------------------------------------------------------------ */
/* pictures                                                           */

static void load_targets(Caimans22EncContext *s, const AVFrame *f)
{
    for (int t = 0; t < NTILES; t++) {
        const int x = (t % TILES_X) * 4, y = DISPLAY_Y + (t / TILES_X) * 4;

        for (int r = 0; r < 4; r++)
            memcpy(s->tt[t][r * 4], f->data[0] + (y + r) * f->linesize[0] + 3 * x, 12);
        memset(&s->info[t], 0, sizeof(s->info[t]));
        s->info[t].e0 = 0;
    }
}

static void measure_skip(Caimans22EncContext *s)
{
    for (int t = 0; t < NTILES; t++) {
        const int x = (t % TILES_X) * 4, y = DISPLAY_Y + (t / TILES_X) * 4;
        int e = 0;

        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++)
                e += perr(s, s->fb[(y + r) * WIDTH + x + c], s->tt[t][r * 4 + c]);
        s->info[t].e0 = e;
    }
}

static int build_key(Caimans22EncContext *s)
{
    float (*sv)[6] = av_malloc_array(NTILES, sizeof(*sv));
    float (*cv)[6] = av_malloc_array(NTILES * 4, sizeof(*cv));
    float (*sc)[6] = av_malloc_array(NSLOT, sizeof(*sc));
    float (*cc)[6] = av_malloc_array(NSLOT, sizeof(*cc));
    int ret = 0, ks, kc;

    if (!sv || !cv || !sc || !cc) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    for (int t = 0; t < NTILES; t++) {
        ensure_fit(s, t);
        cell_to_feat(&s->info[t].simple, sv[t]);
        for (int q = 0; q < 4; q++)
            cell_to_feat(&s->info[t].quad[q], cv[t * 4 + q]);
    }
    ks = FFMIN(s->key_simple, NTILES);
    kc = FFMIN(s->key_complex, NTILES * 4);
    if ((ret = kmeans(s, (const float (*)[6])sv, NTILES, ks, sc)) < 0 ||
        (ret = kmeans(s, (const float (*)[6])cv, NTILES * 4, kc, cc)) < 0)
        goto end;
    for (int j = 0; j < ks; j++) {
        Cell c;

        center_to_cell(s, sc[j], &c);
        cache_set(s, SIMPLE, j, &c);
        s->cache[SIMPLE].last_use[j] = s->frame_no;
    }
    for (int j = 0; j < kc; j++) {
        Cell c;

        center_to_cell(s, cc[j], &c);
        cache_set(s, COMPLEX, j, &c);
        s->cache[COMPLEX].last_use[j] = s->frame_no;
    }
end:
    av_free(sv); av_free(cv); av_free(sc); av_free(cc);
    return ret;
}

/* drop the cells no tile uses and renumber the rest */
static void compact_caches(Caimans22EncContext *s)
{
    for (int which = 0; which < 2; which++) {
        Cache *k = &s->cache[which];
        int used[NSLOT] = { 0 }, map[NSLOT], n = 0;
        Cache nk;

        for (int t = 0; t < NTILES; t++) {
            const TileOp *op = &s->ops[t];

            if (which == SIMPLE && op->kind == 1)
                used[op->idx[0]] = 1;
            else if (which == COMPLEX && op->kind == 2)
                for (int q = 0; q < 4; q++)
                    used[op->idx[q]] = 1;
        }
        memset(&nk, 0, sizeof(nk));
        for (int i = 0; i < NSLOT; i++) {
            map[i] = -1;
            if (used[i] && k->valid[i]) {
                map[i] = n;
                nk.cell[n] = k->cell[i];
                memcpy(nk.pix[n], k->pix[i], sizeof(nk.pix[n]));
                nk.valid[n] = 1;
                nk.last_use[n] = s->frame_no;
                n++;
            }
        }
        for (int i = n; i < NSLOT; i++)
            nk.last_use[i] = -1;
        if (!n) {                       /* nothing was valid: keep a blank cell */
            Cell blank = { { 0 } };

            *k = nk;
            cache_set(s, which, 0, &blank);
            k->last_use[0] = s->frame_no;
            n = 1;
        } else {
            *k = nk;
        }
        for (int t = 0; t < NTILES; t++) {
            TileOp *op = &s->ops[t];

            if (which == SIMPLE && op->kind == 1)
                op->idx[0] = map[op->idx[0]] < 0 ? 0 : map[op->idx[0]];
            else if (which == COMPLEX && op->kind == 2)
                for (int q = 0; q < 4; q++)
                    op->idx[q] = map[op->idx[q]] < 0 ? 0 : map[op->idx[q]];
        }
    }
}

static int encode_picture(Caimans22EncContext *s, int key, Out *o)
{
    int ret;

    s->keyframe = key;
    for (int t = 0; t < NTILES; t++)
        s->info[t].fitted = 0;
    memset(s->ops, 0, sizeof(s->ops));
    if (key) {
        for (int w = 0; w < 2; w++) {
            memset(&s->cache[w], 0, sizeof(s->cache[w]));
            for (int i = 0; i < NSLOT; i++)
                s->cache[w].last_use[i] = -1;
        }
        memset(s->fb, 0, sizeof(s->fb));
        if ((ret = build_key(s)) < 0)
            return ret;
        for (int t = 0; t < NTILES; t++)
            decide_tile(s, t, 0);
        compact_caches(s);
    } else {
        int order[NTILES], n = 0;

        for (int w = 0; w < 2; w++)
            memset(s->cache[w].dirty, 0, NSLOT);
        for (int t = 0; t < NTILES; t++) {
            Decision base, fresh;

            if (s->info[t].e0 < 9 * s->cur_lambda)
                continue;
            eval_tile(s, t, 0, &base);
            eval_tile(s, t, 1, &fresh);
            s->info[t].gain = base.j - fresh.j;
            order[n++] = t;
        }
        /* biggest gains first: they get the free cache slots */
        for (int i = 1; i < n; i++) {
            const int v = order[i];
            int j = i;

            while (j > 0 && s->info[order[j - 1]].gain < s->info[v].gain) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = v;
        }
        for (int i = 0; i < n; i++)
            decide_tile(s, order[i], 1);
    }
    for (int t = 0; t < NTILES; t++)
        render_tile(s, t, &s->ops[t]);

    o->n = HEADER_SIZE;
    if (key) {
        emit_dense(o, 0x2000, &s->cache[COMPLEX]);
        emit_dense(o, 0x2200, &s->cache[SIMPLE]);
    } else {
        emit_sparse(o, 0x2100, &s->cache[COMPLEX]);
        emit_sparse(o, 0x2300, &s->cache[SIMPLE]);
    }
    emit_raster(s, o, key);
    finish_record(o, key);
    return 0;
}

static int c22_encode(AVCodecContext *avctx, AVPacket *pkt,
                      const AVFrame *frame, int *got_packet)
{
    Caimans22EncContext *s = avctx->priv_data;
    Cache save_cache[2];
    int key, ret, tries = 0, nchg = 0;
    Out o = { s->buf, 0 };

    if (!frame)
        return 0;
    load_targets(s, frame);
    measure_skip(s);
    s->cur_lambda = s->lambda;
    for (int t = 0; t < NTILES; t++)
        nchg += s->info[t].e0 >= 9 * s->cur_lambda;
    key = !s->frame_no || s->since_key >= s->keyint || nchg > NTILES * 11 / 20;

    memcpy(s->save_fb, s->fb, sizeof(s->save_fb));
    memcpy(save_cache, s->cache, sizeof(save_cache));
    for (;;) {
        if ((ret = encode_picture(s, key, &o)) < 0)
            return ret;
        if (o.n <= s->max_record || tries >= 10)
            break;
        /* too big for the player's liking: cheaper choices, same start */
        s->cur_lambda *= 1.5;
        tries++;
        memcpy(s->fb, s->save_fb, sizeof(s->save_fb));
        memcpy(s->cache, save_cache, sizeof(save_cache));
        measure_skip(s);
    }
    if (o.n > MAX_RECORD) {
        av_log(avctx, AV_LOG_ERROR, "frame %d needs %d bytes, over the record limit\n",
               s->frame_no, o.n);
        return AVERROR(EINVAL);
    }
    if (o.n > s->max_record)
        av_log(avctx, AV_LOG_WARNING, "frame %d is %d bytes, over -max_record %d\n",
               s->frame_no, o.n, s->max_record);

    if ((ret = ff_get_encode_buffer(avctx, pkt, o.n, 0)) < 0)
        return ret;
    memcpy(pkt->data, s->buf, o.n);
    pkt->flags |= key ? AV_PKT_FLAG_KEY : 0;
    if (s->recon_fp) {
        uint8_t row[WIDTH * 2];

        for (int y = 0; y < HEIGHT; y++) {
            for (int x = 0; x < WIDTH; x++)
                AV_WL16(row + 2 * x, s->fb[y * WIDTH + x]);
            fwrite(row, 1, sizeof(row), s->recon_fp);
        }
    }
    s->since_key = key ? 1 : s->since_key + 1;
    s->frame_no++;
    *got_packet = 1;
    return 0;
}

static av_cold int c22_init(AVCodecContext *avctx)
{
    Caimans22EncContext *s = avctx->priv_data;
    static const int threshold[2] = { 2, 5 };

    if (avctx->width != WIDTH || avctx->height != HEIGHT) {
        av_log(avctx, AV_LOG_ERROR, "Caimans 2.2 pictures are %dx%d\n", WIDTH, HEIGHT);
        return AVERROR(EINVAL);
    }
    for (int t = 0; t < 2; t++) {
        for (int value = -128; value < 384; value++) {
            int q;

            if (value <= 0)
                q = 0;
            else if (value > 247)
                q = 31;
            else {
                const int base = value & ~7;

                q = value - base <= threshold[t] ? base >> 3 : (base + 8) >> 3;
            }
            s->tab[t][value + 128] = q;
        }
    }
    for (int i = 0; i < 32; i++)
        s->e8[i] = (i << 3) | (i >> 2);
    s->seed = 12345;
    s->max_record = FFMIN(s->max_record, MAX_RECORD);
    if (s->recon && *s->recon && !(s->recon_fp = avpriv_fopen_utf8(s->recon, "wb"))) {
        av_log(avctx, AV_LOG_ERROR, "cannot write %s\n", s->recon);
        return AVERROR(EIO);
    }
    return 0;
}

static av_cold int c22_close(AVCodecContext *avctx)
{
    Caimans22EncContext *s = avctx->priv_data;

    if (s->recon_fp)
        fclose(s->recon_fp);
    s->recon_fp = NULL;
    return 0;
}

#define OFFSET(x) offsetof(Caimans22EncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption c22_options[] = {
    { "lambda", "weighted squared error one bit is worth: higher is smaller and coarser",
      OFFSET(lambda), AV_OPT_TYPE_DOUBLE, { .dbl = 150 }, 1, 100000, VE },
    { "keyint", "most frames between key pictures; scene changes add more",
      OFFSET(keyint), AV_OPT_TYPE_INT, { .i64 = 160 }, 1, 100000, VE },
    { "max_record", "pictures are made cheaper until they fit this many bytes",
      OFFSET(max_record), AV_OPT_TYPE_INT, { .i64 = 8192 }, 1024, MAX_RECORD, VE },
    { "key_simple", "simple cells a key picture starts with",
      OFFSET(key_simple), AV_OPT_TYPE_INT, { .i64 = 128 }, 1, NSLOT, VE },
    { "key_complex", "complex cells a key picture starts with",
      OFFSET(key_complex), AV_OPT_TYPE_INT, { .i64 = 192 }, 1, NSLOT, VE },
    { "recon", "debugging: write the frame the decoder will show (RGB555LE) here",
      OFFSET(recon), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { NULL },
};

static const AVClass c22_class = {
    .class_name = "caimans22",
    .item_name  = av_default_item_name,
    .option     = c22_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_caimans22_encoder = {
    .p.name         = "caimans22",
    CODEC_LONG_NAME("Caimans 2.2 GBA Video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_CAIMANS22,
    .priv_data_size = sizeof(Caimans22EncContext),
    .p.priv_class   = &c22_class,
    .init           = c22_init,
    FF_CODEC_ENCODE_CB(c22_encode),
    .close          = c22_close,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};

/* ------------------------------------------------------------------ */
/* audio                                                              */

typedef struct Caimans22AudioEncContext {
    int predictor, step_index;
} Caimans22AudioEncContext;

static int a22_encode(AVCodecContext *avctx, AVPacket *pkt,
                      const AVFrame *frame, int *got_packet)
{
    static const int8_t index_table[8] = { -1, -1, -1, -1, 2, 4, 7, 12 };
    Caimans22AudioEncContext *s = avctx->priv_data;
    const int16_t *in;
    int n, total, ret;

    if (!frame)
        return 0;
    n     = frame->nb_samples;
    total = FFALIGN(n, 32);             /* the player works in blocks of 32 */
    in    = (const int16_t *)frame->data[0];
    if ((ret = ff_get_encode_buffer(avctx, pkt, total / 2, 0)) < 0)
        return ret;
    memset(pkt->data, 0, total / 2);

    for (int i = 0; i < total; i++) {
        const int target = i < n ? in[i] : s->predictor;
        int best = 0, best_err = INT_MAX, best_pred = 0, step, mag;

        s->step_index = av_clip(s->step_index, 0, 88);
        step = ff_adpcm_step_table[s->step_index];
        for (int nib = 0; nib < 16; nib++) {
            int diff = step >> 3, pred, err;

            mag = nib & 7;
            if (mag & 1) diff += step >> 2;
            if (mag & 2) diff += step >> 1;
            if (mag & 4) diff += step;
            if (mag == 7) diff += step >> 1;
            if (nib & 8) diff = -diff;
            pred = av_clip(s->predictor + diff, -32768, 32767);
            err  = FFABS(pred - target);
            if (err < best_err) {
                best_err  = err;
                best      = nib;
                best_pred = pred;
            }
        }
        s->predictor   = best_pred;
        s->step_index += index_table[best & 7];
        pkt->data[i >> 1] |= i & 1 ? best << 4 : best;
    }
    pkt->duration = total;
    *got_packet = 1;
    return 0;
}

static av_cold int a22_init(AVCodecContext *avctx)
{
    if (avctx->ch_layout.nb_channels != 1) {
        av_log(avctx, AV_LOG_ERROR, "Caimans audio is mono\n");
        return AVERROR(EINVAL);
    }
    avctx->frame_size = 512;
    return 0;
}

const FFCodec ff_caimans22_audio_encoder = {
    .p.name         = "caimans22_audio",
    CODEC_LONG_NAME("Caimans GBA modified IMA ADPCM"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_CAIMANS22_AUDIO,
    .priv_data_size = sizeof(Caimans22AudioEncContext),
    .init           = a22_init,
    FF_CODEC_ENCODE_CB(a22_encode),
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16),
    .p.capabilities = AV_CODEC_CAP_SMALL_LAST_FRAME,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
