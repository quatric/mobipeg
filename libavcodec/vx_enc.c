/*
 * MobiClip / ActImagine DS (.vx) Video encoder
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
 *
 * Produces spec-valid ActImagine ".vx" (VXDS) video streams that the matching
 * decoder (and the actimagine Python reference) reconstruct.
 *
 * Intra path: every 16x16 macroblock is split (h-split then v-split) down to
 * 8x8, each 8x8 DC-predicted per plane and its residual forward-DCT'd,
 * quantized and CAVLC-coded (a port of the reference "SimpleKeyframeOnly" +
 * "encode_residu_blocks" strategy).
 *
 * Inter path (P-frames): each 16x16 macroblock is motion-searched against up
 * to three previous reconstructed frames (ref0..ref2, exactly the ring the
 * decoder maintains), the MV is coded as a median-predicted delta (or a "skip"
 * when the MV equals the prediction), and an optional CAVLC residual is coded
 * on top of the motion-compensated prediction. A Lagrangian RD decision picks,
 * per macroblock, between the cheapest inter candidate and a full intra
 * encoding. A keyframe (all-intra frame) is emitted every `keyint` frames.
 *
 * Rate control: the VX container carries ONE global quantizer for the whole
 * stream (there is no per-frame QP in the bitstream), so classic per-frame QP
 * modulation is impossible. When a target bit rate is requested the encoder
 * instead probes the first frame at a ladder of quantizers and locks the single
 * global quantizer whose extrapolated rate is closest to the target. The chosen
 * value is handed to the muxer (as NEW_EXTRADATA side data) so it lands in the
 * file header.
 */

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/mem.h"
#include "libavutil/file.h"
#include "libavutil/file_open.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"
#include "put_bits.h"
#include "put_golomb.h"

#include "gba_vx.h"
#include "mathops.h"
#include "vx_cavlc_vlc.h"

static const uint8_t coeff_token_table_index[17] = {
    0, 0, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3
};

static const uint16_t quant4x4_tab[6][3] = {
    { 0x0A, 0x0D, 0x10 }, { 0x0B, 0x0E, 0x12 }, { 0x0D, 0x10, 0x14 },
    { 0x0E, 0x12, 0x17 }, { 0x10, 0x14, 0x19 }, { 0x12, 0x17, 0x1D },
};

static const uint8_t residu_mask_new_tab[32] = {
    0x00, 0x08, 0x04, 0x02, 0x01, 0x1F, 0x0F, 0x0A,
    0x05, 0x0C, 0x03, 0x10, 0x0E, 0x0D, 0x0B, 0x07,
    0x09, 0x06, 0x1E, 0x1B, 0x1A, 0x1D, 0x17, 0x15,
    0x18, 0x12, 0x11, 0x1C, 0x14, 0x13, 0x16, 0x19,
};

static const uint8_t zigzag_scan[16] = {
    0*4+0, 1*4+0, 0*4+1, 0*4+2,
    1*4+1, 2*4+0, 3*4+0, 2*4+1,
    1*4+2, 0*4+3, 1*4+3, 2*4+2,
    3*4+1, 3*4+2, 2*4+3, 3*4+3,
};

static const double dct_gradient[4][4] = {
    {  1.0,  1.0,  1.0,  1.0 },
    {  1.0,  0.5, -0.5, -1.0 },
    {  1.0, -1.0, -1.0,  1.0 },
    {  0.5, -1.0,  1.0, -0.5 },
};

static const int cavlc_suffix_limit[7] = { 0, 3, 6, 12, 24, 48, 0x8000 };

/* The GBA Video (VX++) flavour: the same block grammar and transform with its
 * own mode numbers, zigzag order, residual coding and segment framing. These
 * tables are the decoder's (vx.c). */
static const uint8_t vxgb_zigzag_scan[16] = {
    0, 4, 1, 2, 5, 8, 12, 9, 6, 3, 7, 10, 13, 14, 11, 15,
};
static const uint8_t vxgb_mode_map[24] = {
     1,  2,  0,  4,  7,  3, 11, 15,  9,  5, 14,  6,
    12, 13,  8, 16, 23, 10, 22, 19, 20, 17, 21, 18,
};
static const uint8_t vxpp_residu_mask_tab[64] = {
    0x00, 0x0F, 0x1F, 0x08, 0x02, 0x01, 0x04, 0x3F,
    0x0A, 0x05, 0x0E, 0x0B, 0x03, 0x0C, 0x10, 0x0D,
    0x07, 0x2F, 0x06, 0x09, 0x20, 0x1B, 0x1E, 0x17,
    0x1A, 0x1D, 0x15, 0x11, 0x13, 0x12, 0x18, 0x14,
    0x1C, 0x37, 0x3B, 0x3E, 0x19, 0x2B, 0x21, 0x27,
    0x16, 0x2A, 0x2E, 0x25, 0x22, 0x3D, 0x2D, 0x28,
    0x24, 0x35, 0x23, 0x3A, 0x33, 0x2C, 0x29, 0x30,
    0x26, 0x31, 0x3C, 0x32, 0x39, 0x36, 0x34, 0x38,
};
/* where the cartridge keeps the coefficient codebook (see libavformat/gbavx.c) */
#define VXPP_CODEBOOK_OFFSET 0x9ae4

/* macroblock modes we emit (subset of the 24 the decoder understands) */
enum {
    MODE_VSPLIT_NORES   = 0,
    MODE_INTER0_NORES   = 1,   /* ref0, mv = pred,   no residual  ("skip") */
    MODE_HSPLIT_NORES   = 2,
    MODE_INTER0D_NORES  = 4,   /* ref0, mv = pred+delta, no residual */
    MODE_INTER1D_NORES  = 5,   /* ref1, delta,       no residual */
    MODE_INTER2D_NORES  = 6,   /* ref2, delta,       no residual */
    MODE_INTER1_NORES   = 9,   /* ref1, mv = pred,   no residual */
    MODE_INTER0_RES     = 12,  /* ref0, mv = pred,   residual */
    MODE_INTER2_NORES   = 14,  /* ref2, mv = pred,   no residual */
    MODE_INTRA4         = 15,
    MODE_INTER0D_RES    = 16,  /* ref0, delta,       residual */
    MODE_INTER1D_RES    = 17,  /* ref1, delta,       residual */
    MODE_INTER2D_RES    = 18,  /* ref2, delta,       residual */
    MODE_INTER1_RES     = 20,  /* ref1, mv = pred,   residual */
    MODE_INTER2_RES     = 21,  /* ref2, mv = pred,   residual */
    MODE_NOTILE_RES     = 22,  /* intra DC, residual */
    MODE_NOTILE_NORES   = 11,  /* intra DC, no residual */
};

typedef struct MV { int x, y; } MV;
typedef struct MBlock { int x, y, w, h; } MBlock;

typedef struct VXEncContext {
    const AVClass *class;
    int quantizer;               /* option: 12..161 (global QP / CQP) */
    int keyint;                  /* option: keyframe interval */
    int me_range;                /* option: motion search range (luma px) */

    uint16_t qtab[3];
    double   qscale[3];          /* 64.0 / qtab[i] */
    double   lambda;             /* RD Lagrange multiplier (from qtab) */

    int width, height;

    uint8_t *rec[3];             /* current reconstruction (as the decoder produces) */
    uint8_t *goal[3];            /* target VX-YUV planes from the input image */
    int stride[3];

    /* up to three previous reconstructed frames (ref0 = most recent).
     * refplane[r][p] mirrors rec[p]'s layout exactly. */
    uint8_t *refplane[3][3];
    int      nref;               /* how many references are populated */

    MV  *vectors;                /* per-16x16 MV predictor grid (mirrors decoder) */
    int  vectors_stride;

    uint8_t *coeff_y;  int coeff_y_stride;  int coeff_y_size;
    uint8_t *coeff_uv; int coeff_uv_stride; int coeff_uv_size;

    /* rate control */
    int64_t  target_bits;        /* per-frame bit budget, 0 = CQP */
    int      rc_locked;          /* quantizer chosen yet? */
    int      lookahead;          /* frames buffered before the QP is locked */
    int      emit_extradata;     /* attach the global QP to the next packet */

    /* lookahead FIFO of input frames (RC only) */
    AVFrame **fifo;
    int       fifo_len;
    int       fifo_cap;
    int       draining;          /* EOF reached, flushing the FIFO */

    int64_t  frame_index;

    PutBitContext pb;
    /* VX++ (GBA Video) flavour */
    int vxpp;
    const uint8_t *zz;           /* zigzag scan in use */
    int segment;                 /* option: frames per seek segment, 0 = one */
    char *rom;                   /* option: cartridge holding the codebook */
    uint8_t mode_inv[24];        /* decode_mb case -> coded mode number */
    uint8_t mask_inv[64];        /* residual mask -> coded index */
    uint16_t coef_code[2][16][32];  /* [last][run][level] -> code, no sign */
    uint8_t  coef_len[2][16][32];
    uint8_t *frame_buf;          /* one frame's bits */
    int      frame_buf_size;
    int      frame_bits;         /* bits of the frame just encoded */
    uint8_t *seg;                /* bits of the segment being built */
    int64_t  seg_cap, seg_bits;
    int      seg_frames;
    int64_t  seg_pts;
    char    *recon;              /* option: dump each reconstruction here */
    double   deadzone;           /* option: rounding offset of the VX++ quantizer */
    double   lambda_scale;       /* option: scales the RD multiplier, 0 = as is */
    FILE    *recon_fp;
} VXEncContext;

/* coded mode number for a decode_mb case */
static inline void put_mode(VXEncContext *s, int mode)
{
    set_ue_golomb(&s->pb, s->vxpp ? s->mode_inv[mode] : mode);
}

/* What the GBA decoder stores in its vector context: the arithmetic sum
 * x + (y << 8) read back as two bytes (vx.c gba_mv_context). */
static inline MV gba_mv_context(MV v)
{
    uint16_t packed = (uint16_t)v.x + ((uint16_t)v.y << 8);
    MV out = { sign_extend(packed, 8), sign_extend(packed >> 8, 8) };
    if (out.x < 0)
        out.y++;
    return out;
}

/* ---- plane access (plane 0 = Y full res, 1/2 = U/V half res) ---- */

static inline void rec_set(VXEncContext *s, int plane, int x, int y, int v)
{
    int step = plane ? 2 : 1;
    s->rec[plane][(y / step) * s->stride[plane] + (x / step)] = v;
}

/* Where the pixel at luma position (x, y) lives in a plane laid out like
 * rec[plane]; x and y must not be negative. */
static av_always_inline uint8_t *plane_ptr(const VXEncContext *s, uint8_t *const *planes,
                                           int plane, int x, int y)
{
    const int shift = !!plane;
    return planes[plane] + (y >> shift) * s->stride[plane] + (x >> shift);
}

/* reference pixel fetch, byte-for-byte identical to the decoder's px_get so
 * motion compensation reconstructs the same pixels the decoder will. */
static inline int ref_px(VXEncContext *s, int r, int plane, int x, int y)
{
    int step = plane ? 2 : 1;
    int cw = s->width / step, ch = s->height / step;
    int cx = (x < 0) ? -1 : x / step;
    int cy = (y < 0) ? -1 : y / step;
    if (cx < 0) cx += cw;
    if (cy < 0) cy += ch;
    return s->refplane[r][plane][cy * s->stride[plane] + cx];
}

static inline int coeff_y_get(VXEncContext *s, int x, int y)
{
    int cx = (x < 0) ? -1 : x / 4, cy = (y < 0) ? -1 : y / 4;
    return s->coeff_y[(cy + 1) * s->coeff_y_stride + (cx + 1)];
}
static inline void coeff_y_set(VXEncContext *s, int x, int y, int v)
{
    s->coeff_y[(y / 4 + 1) * s->coeff_y_stride + (x / 4 + 1)] = v;
}
static inline int coeff_uv_get(VXEncContext *s, int x, int y)
{
    int cx = (x < 0) ? -1 : x / 8, cy = (y < 0) ? -1 : y / 8;
    return s->coeff_uv[(cy + 1) * s->coeff_uv_stride + (cx + 1)];
}
static inline void coeff_uv_set(VXEncContext *s, int x, int y, int v)
{
    s->coeff_uv[(y / 8 + 1) * s->coeff_uv_stride + (x / 8 + 1)] = v;
}

/* ---- DC prediction into the reconstruction buffer (matches decoder) ---- */

static void predict_dc(VXEncContext *s, MBlock b, int plane)
{
    const int step = plane ? 2 : 1, stride = s->stride[plane];
    uint8_t *dst = plane_ptr(s, s->rec, plane, b.x, b.y);
    int dc = 128;
    int sx = b.w / 2, sy = b.h / 2;

    /* the row above and the column to the left, each luma position counted
     * (so a chroma sample counts twice) */
    if (b.y != 0) {
        const uint8_t *above = plane_ptr(s, s->rec, plane, b.x, b.y - 1);
        for (int i = 0; i < b.w; i++) sx += above[i / step];
    }
    if (b.x != 0) {
        const uint8_t *left = plane_ptr(s, s->rec, plane, b.x - 1, b.y);
        for (int i = 0; i < b.h; i++) sy += left[(i / step) * stride];
    }
    if (b.x != 0 && b.y != 0)
        dc = ((sx / b.w) + (sy / b.h) + 1) / 2;
    else if (b.x == 0 && b.y != 0)
        dc = sx / b.w;
    else if (b.x != 0 && b.y == 0)
        dc = sy / b.h;
    for (int j = 0; j < b.h / step; j++)
        memset(dst + j * stride, dc, b.w / step);
}

/* ---- forward transform: residual (goal - rec) -> quantized levels ---- */

/* The transform is the 4x4 product of dct_gradient[] with itself, divided by
 * 16 and scaled by 64 / qtab.  Its entries are 1 and 1/2, so twice the matrix
 * is all integers and the unscaled coefficient is an integer over 4 -- small
 * enough that summing it in doubles, as this used to, never rounded.  Work it
 * out in integers, a row pass and a column pass, and leave to floating point
 * only the final scaling, which is done exactly as before. */
static av_always_inline void dct_gradient_x2(int r0, int r1, int r2, int r3, int out[4])
{
    const int a = r0 + r3, b = r1 + r2, c = r0 - r3, d = r1 - r2;

    out[0] = 2 * (a + b);
    out[1] = 2 * c + d;
    out[2] = 2 * (a - b);
    out[3] = c - 2 * d;
}

static int encode_dct(VXEncContext *s, int x, int y, int plane, int level[16])
{
    const int stride = s->stride[plane];
    const uint8_t *goal = plane_ptr(s, s->goal, plane, x, y);
    const uint8_t *rec  = plane_ptr(s, s->rec,  plane, x, y);
    int rows[4][4];
    double avg[16];
    int any = 0;

    for (int j = 0; j < 4; j++, goal += stride, rec += stride)
        dct_gradient_x2(goal[0] - rec[0], goal[1] - rec[1],
                        goal[2] - rec[2], goal[3] - rec[3], rows[j]);

    for (int xres = 0; xres < 4; xres++) {
        int col[4];

        dct_gradient_x2(rows[0][xres], rows[1][xres], rows[2][xres], rows[3][xres], col);
        for (int yres = 0; yres < 4; yres++) {
            double acc = col[yres] / 64.0;
            acc *= s->qscale[(yres & 1) + (xres & 1)];
            avg[xres * 4 + yres] = acc;
        }
    }

    for (int i = 0; i < 16; i++) {
        if (s->vxpp) {
            /* round toward zero past a dead zone: far fewer +-1 tokens for a
             * small loss, the usual trade at the rates a cartridge allows */
            const double v = avg[s->zz[i]];
            level[i] = av_clip((int)(v < 0 ? -floor(-v + s->deadzone)
                                           :  floor( v + s->deadzone)),
                               -2047, 2047);
        } else {
            level[i] = (int)lrint(avg[s->zz[i]]);
        }
        if (level[i]) any = 1;
    }
    return any;
}

/* ---- inverse transform: add levels back to reconstruction (matches decoder) ---- */

static void idct_add(VXEncContext *s, int x, int y, int plane, const int *lvl)
{
    const int stride = s->stride[plane];
    uint8_t *rec = plane_ptr(s, s->rec, plane, x, y);
    int dct[16];

    for (int i = 0; i < 16; i++)
        dct[s->zz[i]] = lvl[i] * s->qtab[(s->zz[i] & 1) + ((s->zz[i] >> 2) & 1)];

    dct[0] += 1 << 5;

    for (int i = 0; i < 4; i++) {
        int z0 = dct[i+4*0] + dct[i+4*2];
        int z1 = dct[i+4*0] - dct[i+4*2];
        int z2 = (dct[i+4*1] >> 1) - dct[i+4*3];
        int z3 = dct[i+4*1] + (dct[i+4*3] >> 1);
        dct[i+4*0] = z0 + z3; dct[i+4*1] = z1 + z2;
        dct[i+4*2] = z1 - z2; dct[i+4*3] = z0 - z3;
    }
    for (int i = 0; i < 4; i++) {
        int z0 = dct[0+4*i] + dct[2+4*i];
        int z1 = dct[0+4*i] - dct[2+4*i];
        int z2 = (dct[1+4*i] >> 1) - dct[3+4*i];
        int z3 = dct[1+4*i] + (dct[3+4*i] >> 1);
        rec[i + 0*stride] = av_clip_uint8(rec[i + 0*stride] + ((z0+z3) >> 6));
        rec[i + 1*stride] = av_clip_uint8(rec[i + 1*stride] + ((z1+z2) >> 6));
        rec[i + 2*stride] = av_clip_uint8(rec[i + 2*stride] + ((z1-z2) >> 6));
        rec[i + 3*stride] = av_clip_uint8(rec[i + 3*stride] + ((z0-z3) >> 6));
    }
}

/* ---- CAVLC symbol writers ---- */

static inline void put_vlc(PutBitContext *pb, const int8_t *len, const int8_t *bits, int sym)
{
    put_bits(pb, len[sym], bits[sym]);
}

/* Encode one 4x4 residual (level[] in zigzag order); returns total_coeff. */
static int encode_residu_cavlc(VXEncContext *s, const int level_in[16], int nc, int plane)
{
    PutBitContext *pb = &s->pb;
    int level[16];
    int n = 16;

    memcpy(level, level_in, sizeof(level));

    while (n > 0 && level[n - 1] == 0) n--;

    if (n == 0) {
        int tab = coeff_token_table_index[nc];
        put_vlc(pb, vx_coeff_token_len[tab], vx_coeff_token_bits[tab], 0);
        return 0;
    }

    int total_coeff = n;

    int runs[16], nruns = 0;
    int zeros_left = 0;
    {
        int nz[16], nnz = 0;
        int cur_run = 0;
        for (int i = n - 1; i >= 0; i--) {
            if (i < n - 1 && level[i] == 0) {
                cur_run++;
                zeros_left++;
            } else if (i < n - 1) {
                runs[nruns++] = cur_run;
                cur_run = 0;
                nz[nnz++] = level[i];
            } else {
                nz[nnz++] = level[i];
            }
        }
        for (int i = 0; i < nnz; i++) level[i] = nz[i];
        total_coeff = nnz;
        n = nnz;
    }

    int trailing_ones = 0, t1sign[3];
    while (trailing_ones < 3 && trailing_ones < total_coeff &&
           abs(level[trailing_ones]) == 1) {
        t1sign[trailing_ones] = level[trailing_ones] < 0 ? 1 : 0;
        trailing_ones++;
    }

    int coeff_token_sym = (total_coeff << 2) + trailing_ones;
    {
        int tab = coeff_token_table_index[nc];
        put_vlc(pb, vx_coeff_token_len[tab], vx_coeff_token_bits[tab], coeff_token_sym);
    }

    if (total_coeff != 16)
        put_vlc(pb, vx_total_zeros_tabs[total_coeff].len,
                    vx_total_zeros_tabs[total_coeff].bits, zeros_left);

    int run_idx = 0;
    int suffix_length = 0;
    int zl = zeros_left;
    for (int i = 0; i < total_coeff; i++) {
        if (i < trailing_ones) {
            put_bits(pb, 1, t1sign[i]);
        } else {
            int lc = level[i];
            int signbit = lc < 0 ? 1 : 0;
            int mag = abs(lc) - 1;
            int level_prefix = FFMIN(mag >> suffix_length, 15);
            int real_suffix_length = (level_prefix == 15) ? 11 : suffix_length;
            int level_suffix = mag - (level_prefix << suffix_length);

            put_bits(pb, level_prefix + 1, 1);   /* the zeros, then the one */
            if (real_suffix_length)
                put_bits(pb, real_suffix_length, level_suffix);
            put_bits(pb, 1, signbit);

            if (abs(lc) > cavlc_suffix_limit[suffix_length + 1])
                suffix_length++;
        }

        if (i == total_coeff - 1)
            break;
        if (zl == 0)
            continue;

        int run_before = runs[run_idx++];
        if (zl < 7)
            put_vlc(pb, vx_run_tabs[zl].len, vx_run_tabs[zl].bits, run_before);
        else
            put_vlc(pb, vx_run7_len, vx_run7_bits, run_before);
        zl -= run_before;
    }

    return total_coeff;
}

/* ---- 8x8 residual block (4 luma 4x4 + interleaved U/V) ---- */

/* where each mask sits in residu_mask_new_tab[] */
static const uint8_t residu_mask_index_tab[32] = {
     0,  4,  3, 10,  2,  8, 17, 15,  1, 16,  7, 14,  9, 13, 12,  6,
    11, 26, 25, 29, 28, 23, 30, 22, 24, 31, 20, 19, 27, 21, 18,  5,
};

static int residu_mask_index(int mask)
{
    return residu_mask_index_tab[mask];
}

typedef struct ResiduLevels {
    int ly[4][16], lu[16], lv[16];
    int mask;
} ResiduLevels;

/* Transform the block's residual; returns 1 if any of it is worth coding. */
static int residu_block_levels(VXEncContext *s, int x, int y, ResiduLevels *l)
{
    int m0, m1, m2, m3, mu, mv;

    m0 = encode_dct(s, x  , y  , 0, l->ly[0]);
    m1 = encode_dct(s, x+4, y  , 0, l->ly[1]);
    m2 = encode_dct(s, x  , y+4, 0, l->ly[2]);
    m3 = encode_dct(s, x+4, y+4, 0, l->ly[3]);
    mu = encode_dct(s, x, y, 1, l->lu);
    mv = encode_dct(s, x, y, 2, l->lv);

    l->mask = m0 * 1 + m1 * 2 + m2 * 4 + m3 * 8 +
              (s->vxpp ? (mu ? 16 : 0) + (mv ? 32 : 0) : ((mu || mv) ? 16 : 0));
    return l->mask != 0;
}

/* One coefficient of a VX++ block: the cartridge's own code when the codebook
 * is at hand and the token is in its direct range, else the escape (9 bit
 * prefix, last, 6 bit run, 12 bit level), which can carry any token. */
static void put_vxpp_token(VXEncContext *s, int last, int run, int level)
{
    const int v = FFABS(level);
    if (v < 32 && run < 16 && s->coef_len[last][run][v]) {
        put_bits(&s->pb, s->coef_len[last][run][v], s->coef_code[last][run][v]);
        put_bits(&s->pb, 1, level < 0);
    } else {
        put_bits(&s->pb, 9, 0x0F);
        put_bits(&s->pb, 1, last);
        put_bits(&s->pb, 6, run);
        put_bits(&s->pb, 12, av_clip(level, -2047, 2047) & 0xFFF);
    }
}

static void put_vxpp_block(VXEncContext *s, const int level[16])
{
    int last = 15, run = 0;
    while (last > 0 && !level[last])
        last--;
    for (int i = 0; i <= last; i++) {
        if (!level[i]) {
            run++;
            continue;
        }
        put_vxpp_token(s, i == last, run, level[i]);
        run = 0;
    }
}

/* Reconstruct and write a block from its levels. */
static void encode_residu_levels(VXEncContext *s, int x, int y, const ResiduLevels *l)
{
    const int (*ly)[16] = l->ly;
    const int *lu = l->lu, *lv = l->lv;
    const int mask = l->mask;

    idct_add(s, x  , y  , 0, ly[0]);
    idct_add(s, x+4, y  , 0, ly[1]);
    idct_add(s, x  , y+4, 0, ly[2]);
    idct_add(s, x+4, y+4, 0, ly[3]);
    idct_add(s, x, y, 1, lu);
    idct_add(s, x, y, 2, lv);

    if (s->vxpp) {
        const int *blocks[6] = { ly[0], ly[1], ly[2], ly[3], lu, lv };
        set_ue_golomb(&s->pb, s->mask_inv[mask]);
        for (int n = 0; n < 6; n++)
            if (mask & (1 << n))
                put_vxpp_block(s, blocks[n]);
        return;
    }
    set_ue_golomb(&s->pb, residu_mask_index(mask));

    if (mask & 1) {
        int nc = (coeff_y_get(s, x-1, y) + coeff_y_get(s, x, y-1) + 1) / 2;
        coeff_y_set(s, x, y, encode_residu_cavlc(s, ly[0], nc, 0));
    } else coeff_y_set(s, x, y, 0);

    if (mask & 2) {
        int nc = (coeff_y_get(s, x+4-1, y) + coeff_y_get(s, x+4, y-1) + 1) / 2;
        coeff_y_set(s, x+4, y, encode_residu_cavlc(s, ly[1], nc, 0));
    } else coeff_y_set(s, x+4, y, 0);

    if (mask & 4) {
        int nc = (coeff_y_get(s, x-1, y+4) + coeff_y_get(s, x, y+4-1) + 1) / 2;
        coeff_y_set(s, x, y+4, encode_residu_cavlc(s, ly[2], nc, 0));
    } else coeff_y_set(s, x, y+4, 0);

    if (mask & 8) {
        int nc = (coeff_y_get(s, x+4-1, y+4) + coeff_y_get(s, x+4, y+4-1) + 1) / 2;
        coeff_y_set(s, x+4, y+4, encode_residu_cavlc(s, ly[3], nc, 0));
    } else coeff_y_set(s, x+4, y+4, 0);

    if (mask & 16) {
        int nc = (coeff_uv_get(s, x-1, y) + coeff_uv_get(s, x, y-1) + 1) / 2;
        int cu = encode_residu_cavlc(s, lu, nc, 1);
        int cv = encode_residu_cavlc(s, lv, nc, 2);
        coeff_uv_set(s, x, y, (cu + cv + 1) / 2);
    } else coeff_uv_set(s, x, y, 0);
}

static void encode_residu_block(VXEncContext *s, int x, int y)
{
    ResiduLevels l;

    residu_block_levels(s, x, y, &l);
    encode_residu_levels(s, x, y, &l);
}

static void clear_total_coeff(VXEncContext *s, MBlock b)
{
    for (int y = 0; y < b.h; y += 8)
        for (int x = 0; x < b.w; x += 8) {
            coeff_y_set(s, b.x+x, b.y+y, 0);
            coeff_y_set(s, b.x+x, b.y+y+4, 0);
            coeff_y_set(s, b.x+x+4, b.y+y, 0);
            coeff_y_set(s, b.x+x+4, b.y+y+4, 0);
            coeff_uv_set(s, b.x+x, b.y+y, 0);
        }
}

static MBlock half_left(MBlock b)  { return (MBlock){ b.x, b.y, b.w/2, b.h }; }
static MBlock half_right(MBlock b) { return (MBlock){ b.x + b.w/2, b.y, b.w/2, b.h }; }
static MBlock half_up(MBlock b)    { return (MBlock){ b.x, b.y, b.w, b.h/2 }; }
static MBlock half_down(MBlock b)  { return (MBlock){ b.x, b.y + b.h/2, b.w, b.h/2 }; }

/* ---- intra macroblock (recursive split to 8x8, DC-predicted) ---- */

static void encode_mb_intra(VXEncContext *s, MBlock b)
{
    ResiduLevels levels;

    if (b.w > b.h) {                     /* v-split */
        put_mode(s, MODE_VSPLIT_NORES);
        encode_mb_intra(s, half_left(b));
        encode_mb_intra(s, half_right(b));
        if (b.w == 8 && b.h >= 8)
            clear_total_coeff(s, b);
        return;
    }
    if (b.h > 8) {                       /* h-split */
        put_mode(s, MODE_HSPLIT_NORES);
        encode_mb_intra(s, half_up(b));
        encode_mb_intra(s, half_down(b));
        if (b.w >= 8 && b.h == 8)
            clear_total_coeff(s, b);
        return;
    }

    /* 8x8 leaf: DC-predict each plane, then optionally code the residual */
    predict_dc(s, b, 0);
    predict_dc(s, b, 1);
    predict_dc(s, b, 2);

    if (residu_block_levels(s, b.x, b.y, &levels)) {
        put_mode(s, MODE_NOTILE_RES);
        set_ue_golomb(&s->pb, 2);        /* Y: DC */
        set_ue_golomb(&s->pb, 0);        /* UV: DC */
        encode_residu_levels(s, b.x, b.y, &levels);
    } else {
        put_mode(s, MODE_NOTILE_NORES);
        set_ue_golomb(&s->pb, 2);
        set_ue_golomb(&s->pb, 0);
    }
}

/* ---- motion estimation / compensation (16x16, whole macroblock) ---- */

static inline int mv_in_bounds(VXEncContext *s, MBlock b, MV v)
{
    return !(b.x + v.x < 0 || b.x + v.x + b.w > s->width ||
             b.y + v.y < 0 || b.y + v.y + b.h > s->height);
}

static int mc_sad_luma(VXEncContext *s, MBlock b, MV v, int r)
{
    /* the caller has checked mv_in_bounds(), so there is no wrap-around */
    const uint8_t *goal = plane_ptr(s, s->goal, 0, b.x, b.y);
    const uint8_t *ref  = plane_ptr(s, s->refplane[r], 0, b.x + v.x, b.y + v.y);
    const int stride = s->stride[0];
    int sad = 0;

    for (int j = 0; j < b.h; j++, goal += stride, ref += stride)
        for (int i = 0; i < b.w; i++)
            sad += abs(goal[i] - ref[i]);
    return sad;
}

/* diamond search around the predictor + zero MV; returns best MV, sets *sad. */
static MV motion_search(VXEncContext *s, MBlock b, MV pred, int r, int *out_sad)
{
    static const int dx4[4] = {  1, -1,  0,  0 };
    static const int dy4[4] = {  0,  0,  1, -1 };
    MV cand[2] = { pred, { 0, 0 } };
    MV best = { 0, 0 };
    int best_sad = INT_MAX, have = 0;

    for (int c = 0; c < 2; c++) {
        if (!mv_in_bounds(s, b, cand[c]))
            continue;
        int sad = mc_sad_luma(s, b, cand[c], r);
        if (!have || sad < best_sad) { best = cand[c]; best_sad = sad; have = 1; }
    }
    if (!have) { *out_sad = INT_MAX; return best; }

    for (int step = FFMAX(1, s->me_range); step >= 1; step >>= 1) {
        int improved = 1;
        while (improved) {
            improved = 0;
            for (int d = 0; d < 4; d++) {
                MV t = { best.x + dx4[d] * step, best.y + dy4[d] * step };
                if (!mv_in_bounds(s, b, t))
                    continue;
                int sad = mc_sad_luma(s, b, t, r);
                if (sad < best_sad) { best = t; best_sad = sad; improved = 1; }
            }
        }
    }
    *out_sad = best_sad;
    return best;
}

/* Build the motion-compensated prediction into rec[] (mirrors predict_inter)
 * and record the MV into the predictor grid. */
static void mc_predict(VXEncContext *s, MBlock b, MV v, int r)
{
    for (int plane = 0; plane < 3; plane++) {
        int step = plane ? 2 : 1;

        if (mv_in_bounds(s, b, v)) {
            /* no wrap-around: every row is one run of reference pixels (the
             * rows of a chroma plane are fetched per row, as the vertical
             * position rounds per row) */
            for (int j = 0; j < b.h; j += step)
                memcpy(plane_ptr(s, s->rec, plane, b.x, b.y + j),
                       plane_ptr(s, s->refplane[r], plane, b.x + v.x, b.y + j + v.y),
                       b.w / step);
            continue;
        }
        for (int j = 0; j < b.h; j += step)
            for (int i = 0; i < b.w; i += step)
                rec_set(s, plane, b.x + i, b.y + j,
                        ref_px(s, r, plane, b.x + i + v.x, b.y + j + v.y));
    }
    s->vectors[(b.y / 16 + 1) * s->vectors_stride + (b.x / 16 + 1)] =
        s->vxpp ? gba_mv_context(v) : v;
}

/* Emit one inter macroblock (16x16): mode word, MV delta if any, residual if
 * requested. rec[] and the predictor grid are updated to the decoded result. */
static void encode_inter_mb(VXEncContext *s, MBlock b, int r, MV mv, MV pred,
                            int residual)
{
    static const int mode_tab[2][2][3] = {
        /* [residual][delta][ref] */
        { { MODE_INTER0_NORES,  MODE_INTER1_NORES,  MODE_INTER2_NORES  },
          { MODE_INTER0D_NORES, MODE_INTER1D_NORES, MODE_INTER2D_NORES } },
        { { MODE_INTER0_RES,    MODE_INTER1_RES,    MODE_INTER2_RES    },
          { MODE_INTER0D_RES,   MODE_INTER1D_RES,   MODE_INTER2D_RES   } },
    };
    int delta = (mv.x != pred.x) || (mv.y != pred.y);
    int mode = mode_tab[!!residual][delta][r];

    put_mode(s, mode);
    if (delta) {
        set_se_golomb(&s->pb, mv.x - pred.x);
        set_se_golomb(&s->pb, mv.y - pred.y);
    }

    mc_predict(s, b, mv, r);

    if (residual) {
        for (int dy = 0; dy < b.h; dy += 8)
            for (int dx = 0; dx < b.w; dx += 8)
                encode_residu_block(s, b.x + dx, b.y + dy);
    } else {
        clear_total_coeff(s, b);
    }
}

/* ---- per-macroblock RD save / restore (a 16x16 MB touches only its own
 * reconstruction region, its 4x4 + 2x2 coeff cells, one predictor-grid entry
 * and the bit writer). ---- */

typedef struct MBSave {
    PutBitContext pb;
    MV vec;
    uint8_t rec_y[16*16];
    uint8_t rec_u[8*8];
    uint8_t rec_v[8*8];
    uint8_t coeff_y[4*4];
    uint8_t coeff_uv[2*2];
} MBSave;

static void mb_save(VXEncContext *s, MBlock b, MBSave *sv)
{
    sv->pb  = s->pb;
    sv->vec = s->vectors[(b.y / 16 + 1) * s->vectors_stride + (b.x / 16 + 1)];
    for (int j = 0; j < 16; j++)
        memcpy(sv->rec_y + j*16, s->rec[0] + (b.y+j)*s->stride[0] + b.x, 16);
    for (int j = 0; j < 8; j++) {
        memcpy(sv->rec_u + j*8, s->rec[1] + (b.y/2+j)*s->stride[1] + b.x/2, 8);
        memcpy(sv->rec_v + j*8, s->rec[2] + (b.y/2+j)*s->stride[2] + b.x/2, 8);
    }
    for (int j = 0; j < 4; j++)
        memcpy(sv->coeff_y + j*4, s->coeff_y + (b.y/4+1+j)*s->coeff_y_stride + b.x/4+1, 4);
    for (int j = 0; j < 2; j++)
        memcpy(sv->coeff_uv + j*2, s->coeff_uv + (b.y/8+1+j)*s->coeff_uv_stride + b.x/8+1, 2);
}

static void mb_restore(VXEncContext *s, MBlock b, const MBSave *sv)
{
    s->pb = sv->pb;
    s->vectors[(b.y / 16 + 1) * s->vectors_stride + (b.x / 16 + 1)] = sv->vec;
    for (int j = 0; j < 16; j++)
        memcpy(s->rec[0] + (b.y+j)*s->stride[0] + b.x, sv->rec_y + j*16, 16);
    for (int j = 0; j < 8; j++) {
        memcpy(s->rec[1] + (b.y/2+j)*s->stride[1] + b.x/2, sv->rec_u + j*8, 8);
        memcpy(s->rec[2] + (b.y/2+j)*s->stride[2] + b.x/2, sv->rec_v + j*8, 8);
    }
    for (int j = 0; j < 4; j++)
        memcpy(s->coeff_y + (b.y/4+1+j)*s->coeff_y_stride + b.x/4+1, sv->coeff_y + j*4, 4);
    for (int j = 0; j < 2; j++)
        memcpy(s->coeff_uv + (b.y/8+1+j)*s->coeff_uv_stride + b.x/8+1, sv->coeff_uv + j*2, 2);
}

static int64_t mb_ssd(VXEncContext *s, MBlock b)
{
    int64_t d = 0;
    for (int plane = 0; plane < 3; plane++) {
        const int step = plane ? 2 : 1, stride = s->stride[plane];
        const uint8_t *rec  = plane_ptr(s, s->rec,  plane, b.x, b.y);
        const uint8_t *goal = plane_ptr(s, s->goal, plane, b.x, b.y);

        for (int j = 0; j < b.h / step; j++, rec += stride, goal += stride) {
            unsigned row = 0;
            for (int i = 0; i < b.w / step; i++) {
                int e = rec[i] - goal[i];
                row += e * e;
            }
            d += row;
        }
    }
    return d;
}

/* Encode a candidate (bounded by save/restore by the caller), returning the RD
 * cost J = SSD + lambda * bits. Leaves the encoder state holding the candidate. */
static double try_candidate_inter(VXEncContext *s, MBlock b, int r, MV mv, MV pred,
                                  int residual)
{
    int bits0 = put_bits_count(&s->pb);
    encode_inter_mb(s, b, r, mv, pred, residual);
    int bits = put_bits_count(&s->pb) - bits0;
    return (double)mb_ssd(s, b) + s->lambda * bits;
}

static double try_candidate_intra(VXEncContext *s, MBlock b)
{
    int bits0 = put_bits_count(&s->pb);
    encode_mb_intra(s, b);
    int bits = put_bits_count(&s->pb) - bits0;
    return (double)mb_ssd(s, b) + s->lambda * bits;
}

/* Decide + emit one 16x16 macroblock of a P-frame. */
static void encode_pframe_mb(VXEncContext *s, MBlock b, MV pred)
{
    struct { int r; MV mv; int residual; } best = { 0, { 0, 0 }, 0 };
    double best_J = DBL_MAX;
    int have_inter = 0;
    MBSave sv;

    mb_save(s, b, &sv);

    /* inter candidates: best MV per available reference, with and without
     * residual (a skip is just the no-residual case when MV == predictor). */
    for (int r = 0; r < s->nref; r++) {
        int sad;
        MV mv = motion_search(s, b, pred, r, &sad);
        if (sad == INT_MAX)
            continue;
        for (int res = 0; res < 2; res++) {
            double J = try_candidate_inter(s, b, r, mv, pred, res);
            mb_restore(s, b, &sv);
            if (J < best_J) {
                best_J = J;
                best.r = r; best.mv = mv; best.residual = res;
                have_inter = 1;
            }
        }
    }

    /* intra candidate */
    {
        double J = try_candidate_intra(s, b);
        mb_restore(s, b, &sv);
        if (!have_inter || J < best_J) {
            encode_mb_intra(s, b);   /* commit intra */
            return;
        }
    }

    encode_inter_mb(s, b, best.r, best.mv, pred, best.residual);
}

/* ---- whole-frame encoders ---- */

static void reset_frame_state(VXEncContext *s)
{
    memset(s->rec[0], 0, s->stride[0] * s->height);
    memset(s->rec[1], 0, s->stride[1] * (s->height/2));
    memset(s->rec[2], 0, s->stride[2] * (s->height/2));
    memset(s->coeff_y,  0, s->coeff_y_size);
    memset(s->coeff_uv, 0, s->coeff_uv_size);
    memset(s->vectors, 0, (size_t)(s->height/16 + 1) * s->vectors_stride * sizeof(*s->vectors));
}

static int mid_pred3(int a, int b, int c)
{
    return FFMAX(FFMIN(a, b), FFMIN(FFMAX(a, b), c));
}

static void encode_iframe(VXEncContext *s)
{
    for (int y = 0; y < s->height; y += 16)
        for (int x = 0; x < s->width; x += 16)
            encode_mb_intra(s, (MBlock){ x, y, 16, 16 });
}

static void encode_pframe(VXEncContext *s)
{
    for (int y = 0; y < s->height; y += 16) {
        for (int x = 0; x < s->width; x += 16) {
            int by = y / 16, bx = x / 16;
            MV left  = s->vectors[(by + 1) * s->vectors_stride + (bx + 0)];
            MV above = s->vectors[(by + 0) * s->vectors_stride + (bx + 1)];
            MV aright = s->vectors[(by + 0) * s->vectors_stride + (bx + 2)];
            MV pred = {
                mid_pred3(left.x, above.x, aright.x),
                mid_pred3(left.y, above.y, aright.y),
            };
            encode_pframe_mb(s, (MBlock){ x, y, 16, 16 }, pred);
        }
    }
}

/* ---- RGB24 -> VX-YUV target planes ---- */

static void rgb24_to_goal(VXEncContext *s, const AVFrame *frame)
{
    int w = s->width, h = s->height;

    for (int y = 0; y < h; y++) {
        const uint8_t *row = frame->data[0] + (ptrdiff_t)y * frame->linesize[0];
        for (int x = 0; x < w; x++) {
            int r = row[x*3+0], g = row[x*3+1], b = row[x*3+2];
            int yy = (2*r + 4*g + b + 3) / 7;
            s->goal[0][y * s->stride[0] + x] = av_clip_uint8(yy);
        }
    }
    for (int cy = 0; cy < h/2; cy++) {
        for (int cx = 0; cx < w/2; cx++) {
            int su = 0, sv = 0;
            for (int dy = 0; dy < 2; dy++) {
                const uint8_t *row = frame->data[0] + (ptrdiff_t)(cy*2+dy) * frame->linesize[0];
                for (int dx = 0; dx < 2; dx++) {
                    int r = row[(cx*2+dx)*3+0], b = row[(cx*2+dx)*3+2];
                    /* the luma pass has this already (it never clips) */
                    int yy = s->goal[0][(cy*2+dy) * s->stride[0] + cx*2+dx];
                    su += (b - yy) / 2 + 128;
                    sv += (r - yy) / 2 + 128;
                }
            }
            s->goal[1][cy * s->stride[1] + cx] = av_clip_uint8((su + 2) / 4);
            s->goal[2][cy * s->stride[2] + cx] = av_clip_uint8((sv + 2) / 4);
        }
    }
}

/* ---- reference-frame ring ---- */

static void set_qtab(VXEncContext *s, int q)
{
    int qx = q % 6, qy = q / 6;
    double qstep;
    for (int i = 0; i < 3; i++) {
        s->qtab[i]   = quant4x4_tab[qx][i] << qy;
        s->qscale[i] = 64.0 / s->qtab[i];
    }
    /* SSD-domain Lagrange multiplier J = SSD + lambda*bits. A residual level of
     * 1 reconstructs to ~qtab/64 in the pixel domain, so the effective quant
     * step is qtab[0]/64; H.264's lambda ~= 0.85*qstep^2 for SSD carries over. */
    qstep = s->qtab[0] / 64.0;
    s->lambda = 0.85 * qstep * qstep * (s->lambda_scale > 0 ? s->lambda_scale : 1.0);
}

static void push_reference(VXEncContext *s)
{
    /* shift ref2 <- ref1 <- ref0, then copy the freshly reconstructed frame
     * into ref0 (ref0 = most recent, exactly the decoder's pic ring). */
    uint8_t *tmp[3];
    for (int p = 0; p < 3; p++) tmp[p] = s->refplane[2][p];
    for (int r = 2; r > 0; r--)
        for (int p = 0; p < 3; p++)
            s->refplane[r][p] = s->refplane[r-1][p];
    for (int p = 0; p < 3; p++) {
        s->refplane[0][p] = tmp[p];
        int h = p ? s->height/2 : s->height;
        memcpy(s->refplane[0][p], s->rec[p], (size_t)s->stride[p] * h);
    }
    if (s->nref < 3)
        s->nref++;
}

/* Encode one already-loaded frame (goal[] set) into a bitstream and return the
 * byte count. When commit is set, the reconstruction is pushed as a reference
 * and the on-disk byte-swap is applied to buf; otherwise the frame is encoded
 * only to measure its size (state still advances so references stay coherent). */
static int encode_frame_bits(VXEncContext *s, uint8_t *buf, int cap, int is_key,
                             int commit)
{
    int nbytes;
    reset_frame_state(s);
    init_put_bits(&s->pb, buf, cap);
    if (is_key) encode_iframe(s);
    else        encode_pframe(s);
    while (!s->vxpp && put_bits_count(&s->pb) % 16)
        put_bits(&s->pb, 1, 0);
    s->frame_bits = put_bits_count(&s->pb);
    flush_put_bits(&s->pb);
    nbytes = (s->frame_bits + 7) / 8;
    push_reference(s);
    if (commit && !s->vxpp)
        for (int i = 0; i + 1 < nbytes; i += 2)
            FFSWAP(uint8_t, buf[i], buf[i + 1]);
    return nbytes;
}

/* ---- rate control: pick the single global quantizer from a target rate ---- */

static void rc_reset_refs(VXEncContext *s)
{
    s->nref = 0;
}

/* Probe the buffered lookahead window (real I + P encoding) at a ladder of
 * quantizers and lock the one whose average frame size is closest to budget.
 * Only the low end of 12..161 is useful: each +6 doubles the quant tables, so
 * past ~q40 every residual (DC included) quantizes to zero and the picture
 * collapses toward flat grey. Retail Kirby is q28. */
static int probe_quantizer(VXEncContext *s, AVCodecContext *avctx)
{
    static const int ladder[] = { 12, 16, 20, 24, 28, 32, 36, 40 };
    int cap = s->width * s->height * 4 + 1024;
    uint8_t *scratch = av_malloc(cap);
    int chosen = s->quantizer, n = s->fifo_len;
    double best_err = DBL_MAX;

    if (!scratch || n <= 0) {
        av_free(scratch);
        return av_clip(s->quantizer, 12, 40);
    }

    for (int i = 0; i < FF_ARRAY_ELEMS(ladder); i++) {
        int q = ladder[i];
        int64_t total = 0;
        double avg, err;

        set_qtab(s, q);
        rc_reset_refs(s);
        for (int f = 0; f < n; f++) {
            rgb24_to_goal(s, s->fifo[f]);
            total += encode_frame_bits(s, scratch, cap, f == 0, 0) * 8;
        }
        avg = (double)total / n;
        err = fabs(avg - (double)s->target_bits);
        if (err < best_err) { best_err = err; chosen = q; }
    }

    av_free(scratch);
    rc_reset_refs(s);
    return av_clip(chosen, 12, 40);
}

/* Encode one buffered/live frame straight into an output packet. */
static int emit_frame(VXEncContext *s, AVCodecContext *avctx, AVPacket *pkt,
                      const AVFrame *frame)
{
    int max_bytes = s->width * s->height * 4 + 1024;
    int is_key = (s->frame_index % s->keyint) == 0 || s->nref == 0;
    int ret, nbytes;

    rgb24_to_goal(s, frame);

    if ((ret = ff_get_encode_buffer(avctx, pkt, max_bytes, 0)) < 0)
        return ret;

    nbytes = encode_frame_bits(s, pkt->data, max_bytes, is_key, 1);
    av_shrink_packet(pkt, nbytes);

    if (is_key)
        pkt->flags |= AV_PKT_FLAG_KEY;

    /* hand the (RC-chosen) global quantizer to the muxer for the file header */
    if (s->emit_extradata) {
        uint8_t *sd = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, 4);
        if (sd)
            AV_WL32(sd, s->quantizer);
        s->emit_extradata = 0;
    }

    s->frame_index++;
    return 0;
}

/* ---- lifecycle ---- */

static av_cold int vxenc_init(AVCodecContext *avctx)
{
    VXEncContext *s = avctx->priv_data;

    if (!s->zz)
        s->zz = zigzag_scan;
    if (avctx->width % 16 || avctx->height % 16) {
        av_log(avctx, AV_LOG_ERROR, "dimensions must be multiples of 16\n");
        return AVERROR(EINVAL);
    }
    if (s->quantizer < 12 || s->quantizer > 161) {
        av_log(avctx, AV_LOG_ERROR, "quantizer must be in 12..161\n");
        return AVERROR(EINVAL);
    }
    s->width  = avctx->width;
    s->height = avctx->height;

    if (avctx->bit_rate > 0) {
        AVRational fr = avctx->framerate.num ? avctx->framerate : (AVRational){ 30, 1 };
        s->target_bits = av_rescale(avctx->bit_rate, fr.den, fr.num);
        if (s->target_bits < 1)
            s->target_bits = 1;
        /* buffer several GOPs so the quantizer probe samples real inter
         * behaviour across more than just the (often atypical) opening scene. */
        s->lookahead = av_clip(FFMAX(s->keyint * 4, 32), 1, 96);
        s->fifo_cap = s->lookahead + 2;
        s->fifo = av_calloc(s->fifo_cap, sizeof(*s->fifo));
        if (!s->fifo)
            return AVERROR(ENOMEM);
    }

    set_qtab(s, s->quantizer);

    s->stride[0] = s->width;
    s->stride[1] = s->stride[2] = s->width / 2;
    s->rec[0]  = av_malloc(s->stride[0] * s->height);
    s->rec[1]  = av_malloc(s->stride[1] * (s->height/2));
    s->rec[2]  = av_malloc(s->stride[2] * (s->height/2));
    s->goal[0] = av_malloc(s->stride[0] * s->height);
    s->goal[1] = av_malloc(s->stride[1] * (s->height/2));
    s->goal[2] = av_malloc(s->stride[2] * (s->height/2));
    for (int r = 0; r < 3; r++) {
        s->refplane[r][0] = av_malloc(s->stride[0] * s->height);
        s->refplane[r][1] = av_malloc(s->stride[1] * (s->height/2));
        s->refplane[r][2] = av_malloc(s->stride[2] * (s->height/2));
        if (!s->refplane[r][0] || !s->refplane[r][1] || !s->refplane[r][2])
            return AVERROR(ENOMEM);
    }
    s->coeff_y_stride  = s->width / 4 + 1;
    s->coeff_uv_stride = s->width / 8 + 1;
    s->coeff_y_size    = (s->height/4 + 1) * s->coeff_y_stride;
    s->coeff_uv_size   = (s->height/8 + 1) * s->coeff_uv_stride;
    s->coeff_y  = av_malloc(s->coeff_y_size);
    s->coeff_uv = av_malloc(s->coeff_uv_size);
    s->vectors_stride = s->width / 16 + 2;
    s->vectors = av_malloc((size_t)(s->height/16 + 1) * s->vectors_stride * sizeof(*s->vectors));
    if (!s->rec[0] || !s->rec[1] || !s->rec[2] || !s->goal[0] || !s->goal[1] ||
        !s->goal[2] || !s->coeff_y || !s->coeff_uv || !s->vectors)
        return AVERROR(ENOMEM);

    /* header quantizer (patched by the muxer if RC later picks another) */
    avctx->extradata = av_mallocz(4 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!avctx->extradata)
        return AVERROR(ENOMEM);
    avctx->extradata_size = 4;
    AV_WL32(avctx->extradata, s->quantizer);

    return 0;
}

static void rc_lock(VXEncContext *s, AVCodecContext *avctx)
{
    s->quantizer = probe_quantizer(s, avctx);
    set_qtab(s, s->quantizer);
    AV_WL32(avctx->extradata, s->quantizer);
    s->rc_locked = 1;
    s->emit_extradata = 1;
    av_log(avctx, AV_LOG_INFO,
           "vx rate control: locked global quantizer %d (~%"PRId64" bits/frame target, "
           "%d-frame lookahead)\n", s->quantizer, s->target_bits, s->fifo_len);
}

/* pop the oldest buffered frame and encode it into pkt */
static int emit_oldest(VXEncContext *s, AVCodecContext *avctx, AVPacket *pkt)
{
    AVFrame *f = s->fifo[0];
    int ret = emit_frame(s, avctx, pkt, f);
    av_frame_free(&s->fifo[0]);
    memmove(s->fifo, s->fifo + 1, (--s->fifo_len) * sizeof(*s->fifo));
    return ret;
}

static int vxenc_encode(AVCodecContext *avctx, AVPacket *pkt,
                        const AVFrame *frame, int *got_packet)
{
    VXEncContext *s = avctx->priv_data;
    int ret;

    /* --- constant-quantizer path: straight 1-in/1-out --- */
    if (!s->target_bits) {
        if (!frame) { *got_packet = 0; return 0; }
        if ((ret = emit_frame(s, avctx, pkt, frame)) < 0)
            return ret;
        *got_packet = 1;
        return 0;
    }

    /* --- rate-control path: lookahead buffer, then drain --- */
    if (frame) {
        AVFrame *clone = av_frame_clone(frame);
        if (!clone)
            return AVERROR(ENOMEM);
        s->fifo[s->fifo_len++] = clone;

        if (!s->rc_locked) {
            if (s->fifo_len < s->lookahead) { /* keep buffering */
                *got_packet = 0;
                return 0;
            }
            rc_lock(s, avctx);
        }
        if ((ret = emit_oldest(s, avctx, pkt)) < 0)
            return ret;
        *got_packet = 1;
        return 0;
    }

    /* EOF: lock if we never reached the lookahead target, then drain */
    if (!s->rc_locked && s->fifo_len > 0)
        rc_lock(s, avctx);
    if (s->fifo_len > 0) {
        if ((ret = emit_oldest(s, avctx, pkt)) < 0)
            return ret;
        *got_packet = 1;
        return 0;
    }
    *got_packet = 0;
    return 0;
}

static av_cold int vxenc_close(AVCodecContext *avctx)
{
    VXEncContext *s = avctx->priv_data;
    for (int i = 0; i < 3; i++) {
        av_freep(&s->rec[i]);
        av_freep(&s->goal[i]);
        for (int r = 0; r < 3; r++)
            av_freep(&s->refplane[r][i]);
    }
    av_freep(&s->coeff_y);
    av_freep(&s->coeff_uv);
    av_freep(&s->vectors);
    av_freep(&s->frame_buf);
    av_freep(&s->seg);
    if (s->recon_fp)
        fclose(s->recon_fp);
    s->recon_fp = NULL;
    if (s->fifo) {
        for (int i = 0; i < s->fifo_len; i++)
            av_frame_free(&s->fifo[i]);
        av_freep(&s->fifo);
    }
    return 0;
}

#define OFFSET(x) offsetof(VXEncContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "quantizer", "VX global quantizer (12=best quality/largest .. 161=worst/smallest); "
                   "used directly unless a target bit rate is set",
      OFFSET(quantizer), AV_OPT_TYPE_INT, { .i64 = 28 }, 12, 161, VE },
    { "keyint", "maximum keyframe (all-intra frame) interval",
      OFFSET(keyint), AV_OPT_TYPE_INT, { .i64 = 12 }, 1, 600, VE },
    { "me_range", "motion search range in luma pixels",
      OFFSET(me_range), AV_OPT_TYPE_INT, { .i64 = 16 }, 0, 64, VE },
    { NULL },
};

static const AVClass vxenc_class = {
    .class_name = "vx encoder",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_vx_encoder = {
    .p.name         = "vx",
    CODEC_LONG_NAME("ActImagine VX Video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_VX,
    .priv_data_size = sizeof(VXEncContext),
    .p.priv_class   = &vxenc_class,
    .init           = vxenc_init,
    FF_CODEC_ENCODE_CB(vxenc_encode),
    .close          = vxenc_close,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};

/* ======================================================================== */
/* VX++ (GBA Video)                                                          */
/*                                                                           */
/* The cartridge stores one continuous bitstream cut into seek segments. A   */
/* segment opens with its own ue(v) quantizer and holds whole frames, a      */
/* single 1 bit between consecutive frames and nothing after the last one.   */
/* Every packet this encoder returns is one segment, in the "GVX1" form      */
/* gbavxdec.c reads (libavcodec/gba_vx.h); the muxer lays the segments out   */
/* end to end.                                                               */
/* ======================================================================== */

/* Invert the cartridge's coefficient codebook. A cell is indexed by the top 12
 * bits of the stream: bits 0-3 are the code length including its trailing sign
 * bit, 4-8 the level, 9-14 the zero run before it, 15 whether it ends the
 * block. Codes starting 0000011 are the escapes and have no direct cell. */
static void vxpp_build_coef_tables(VXEncContext *s, const uint8_t *blob)
{
    for (int idx = 0; idx < GBA_VX_VLC_TABLE_SIZE / 2; idx++) {
        const unsigned cell = AV_RL16(blob + 2 * idx);
        const int len = cell & 15, level = (cell >> 4) & 31;
        const int run = (cell >> 9) & 63, last = cell >> 15;
        const int code_len = len - 1;

        if ((idx >> 5) == 3 || len < 2 || len > 13 || !level || run > 15)
            continue;
        if (s->coef_len[last][run][level])
            continue;
        s->coef_code[last][run][level] = idx >> (12 - code_len);
        s->coef_len[last][run][level]  = code_len;
    }
}

/* Append nbits bits (MSB first) to the segment. */
static int vxpp_seg_append(VXEncContext *s, const uint8_t *src, int nbits)
{
    const int64_t need = ((s->seg_bits + nbits) >> 3) + 2;
    const int sh = s->seg_bits & 7, nbytes = (nbits + 7) >> 3;
    uint8_t *dst;

    if (need > s->seg_cap) {
        int64_t cap = FFMAX(need, s->seg_cap * 2 + 65536);
        uint8_t *p = av_realloc(s->seg, cap);
        if (!p)
            return AVERROR(ENOMEM);
        memset(p + s->seg_cap, 0, cap - s->seg_cap);
        s->seg     = p;
        s->seg_cap = cap;
    }
    dst = s->seg + (s->seg_bits >> 3);
    for (int i = 0; i < nbytes; i++) {
        int b = src[i];
        if (i == nbytes - 1 && (nbits & 7))
            b &= 0xFF << (8 - (nbits & 7));
        dst[i] |= b >> sh;
        if (sh)
            dst[i + 1] |= (b << (8 - sh)) & 0xFF;
    }
    s->seg_bits += nbits;
    return 0;
}

static int vxpp_flush_segment(VXEncContext *s, AVCodecContext *avctx, AVPacket *pkt)
{
    const int payload = (s->seg_bits + 7) >> 3;
    int ret;

    if ((ret = ff_get_encode_buffer(avctx, pkt, GBA_VX_PACKET_HEADER_SIZE + payload, 0)) < 0)
        return ret;
    AV_WL32(pkt->data,      GBA_VX_PACKET_MAGIC);
    AV_WL32(pkt->data + 4,  0);
    AV_WL32(pkt->data + 8,  s->seg_bits);
    AV_WL32(pkt->data + 12, s->seg_frames);
    memcpy(pkt->data + GBA_VX_PACKET_HEADER_SIZE, s->seg, payload);
    memset(s->seg, 0, FFMIN(s->seg_cap, (int64_t)payload + 2));

    pkt->pts      = s->seg_pts;
    pkt->dts      = s->seg_pts;
    pkt->duration = s->seg_frames;
    pkt->flags   |= AV_PKT_FLAG_KEY;
    s->seg_bits   = 0;
    s->seg_frames = 0;
    return 0;
}

static int vxpp_encode(AVCodecContext *avctx, AVPacket *pkt,
                       const AVFrame *frame, int *got_packet)
{
    VXEncContext *s = avctx->priv_data;
    int first, ret;

    *got_packet = 0;
    if (!frame) {
        if (!s->seg_frames)
            return 0;
        if ((ret = vxpp_flush_segment(s, avctx, pkt)) < 0)
            return ret;
        *got_packet = 1;
        return 0;
    }

    first = !s->seg_frames;
    if (first) {
        uint8_t q[8] = { 0 };
        PutBitContext qpb;

        init_put_bits(&qpb, q, sizeof(q));
        set_ue_golomb(&qpb, s->quantizer);
        ret = put_bits_count(&qpb);
        flush_put_bits(&qpb);
        if ((ret = vxpp_seg_append(s, q, ret)) < 0)
            return ret;
        s->seg_pts = frame->pts;
        s->nref    = 0;
    } else {
        static const uint8_t marker = 0x80;
        if ((ret = vxpp_seg_append(s, &marker, 1)) < 0)
            return ret;
    }

    rgb24_to_goal(s, frame);
    encode_frame_bits(s, s->frame_buf, s->frame_buf_size,
                      first || !(s->seg_frames % s->keyint), 1);
    if ((ret = vxpp_seg_append(s, s->frame_buf, s->frame_bits)) < 0)
        return ret;
    if (s->recon_fp) {
        fwrite(s->rec[0], 1, (size_t)s->stride[0] * s->height, s->recon_fp);
        fwrite(s->rec[1], 1, (size_t)s->stride[1] * (s->height / 2), s->recon_fp);
        fwrite(s->rec[2], 1, (size_t)s->stride[2] * (s->height / 2), s->recon_fp);
    }
    s->seg_frames++;

    if (s->segment && s->seg_frames >= s->segment) {
        if ((ret = vxpp_flush_segment(s, avctx, pkt)) < 0)
            return ret;
        *got_packet = 1;
    }
    return 0;
}

static av_cold int vxpp_init(AVCodecContext *avctx)
{
    VXEncContext *s = avctx->priv_data;
    uint8_t *extra;
    int ret;

    if (avctx->width > 256 || avctx->height > 160) {
        av_log(avctx, AV_LOG_ERROR,
               "GBA Video frames are at most 256x160, not %dx%d\n",
               avctx->width, avctx->height);
        return AVERROR(EINVAL);
    }
    if (avctx->bit_rate > 0) {
        av_log(avctx, AV_LOG_WARNING,
               "gba_vx has one quantizer per segment and no rate control; "
               "choose -quantizer instead of a bit rate\n");
        avctx->bit_rate = 0;
    }
    s->vxpp = 1;
    s->zz   = vxgb_zigzag_scan;
    for (int i = 0; i < 24; i++)
        s->mode_inv[vxgb_mode_map[i]] = i;
    for (int i = 0; i < 64; i++)
        s->mask_inv[vxpp_residu_mask_tab[i]] = i;

    if ((ret = vxenc_init(avctx)) < 0)
        return ret;

    if (s->recon && *s->recon && !(s->recon_fp = avpriv_fopen_utf8(s->recon, "wb"))) {
        av_log(avctx, AV_LOG_ERROR, "cannot write %s\n", s->recon);
        return AVERROR(EIO);
    }
    s->frame_buf_size = avctx->width * avctx->height * 8 + 4096;
    s->frame_buf = av_malloc(s->frame_buf_size);
    if (!s->frame_buf)
        return AVERROR(ENOMEM);

    /* the codec parameters the decoder takes: tag, quantizer, codebook */
    av_freep(&avctx->extradata);
    extra = av_mallocz(GBA_VX_VXPP_EXTRADATA_SIZE + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!extra)
        return AVERROR(ENOMEM);
    avctx->extradata      = extra;
    avctx->extradata_size = GBA_VX_VXPP_EXTRADATA_SIZE;
    AV_WL32(extra,     GBA_VX_MAGIC_VXPP);
    AV_WL32(extra + 4, 0);

    if (s->rom && *s->rom) {
        uint8_t *map;
        size_t size;

        if ((ret = av_file_map(s->rom, &map, &size, 0, avctx)) < 0)
            return ret;
        if (size < VXPP_CODEBOOK_OFFSET + GBA_VX_VLC_BLOB_SIZE) {
            av_file_unmap(map, size);
            av_log(avctx, AV_LOG_ERROR, "%s is too short to be a cartridge\n", s->rom);
            return AVERROR(EINVAL);
        }
        memcpy(extra + GBA_VX_EXTRADATA_SIZE, map + VXPP_CODEBOOK_OFFSET,
               GBA_VX_VLC_BLOB_SIZE);
        av_file_unmap(map, size);
        vxpp_build_coef_tables(s, extra + GBA_VX_EXTRADATA_SIZE);
    } else {
        av_log(avctx, AV_LOG_WARNING,
               "no cartridge given with -rom: every coefficient is written with "
               "the long escape code, which decodes but is several times larger\n");
    }
    return 0;
}

#define VXPP_OFFSET(x) offsetof(VXEncContext, x)
static const AVOption vxpp_options[] = {
    { "quantizer", "global quantizer of every segment (12=best quality/largest .. 161)",
      VXPP_OFFSET(quantizer), AV_OPT_TYPE_INT, { .i64 = 28 }, 12, 161, VE },
    { "keyint", "all-intra frame interval inside a segment (a segment's first frame always is)",
      VXPP_OFFSET(keyint), AV_OPT_TYPE_INT, { .i64 = 1000 }, 1, 100000, VE },
    { "me_range", "motion search range in luma pixels",
      VXPP_OFFSET(me_range), AV_OPT_TYPE_INT, { .i64 = 16 }, 0, 64, VE },
    { "segment", "frames per seek segment, 0 for one segment; the cartridge needs a "
                 "multiple of 7 so audio and video seek together",
      VXPP_OFFSET(segment), AV_OPT_TYPE_INT, { .i64 = 196 }, 0, 1 << 20, VE },
    { "rom", "retail cartridge to take the coefficient codebook from",
      VXPP_OFFSET(rom), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { "deadzone", "quantizer rounding offset: 0.5 rounds to nearest, less spends fewer bits on small coefficients",
      VXPP_OFFSET(deadzone), AV_OPT_TYPE_DOUBLE, { .dbl = 0.36 }, 0.05, 0.5, VE },
    { "rd_scale", "scales the Lagrange multiplier that trades distortion for bits in mode decisions",
      VXPP_OFFSET(lambda_scale), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.1, 20, VE },
    { "recon", "debugging: write every frame's reconstruction (planar 4:2:0) to this file",
      VXPP_OFFSET(recon), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, VE },
    { NULL },
};

static const AVClass vxpp_class = {
    .class_name = "gba_vx encoder",
    .item_name  = av_default_item_name,
    .option     = vxpp_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_gba_vx_encoder = {
    .p.name         = "gba_vx",
    CODEC_LONG_NAME("ActImagine GBA VX++ Video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_GBA_VX,
    .priv_data_size = sizeof(VXEncContext),
    .p.priv_class   = &vxpp_class,
    .init           = vxpp_init,
    FF_CODEC_ENCODE_CB(vxpp_encode),
    .close          = vxenc_close,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB24),
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
