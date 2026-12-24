/*
 * MOFLEX Fast Audio decoder
 * Copyright (c) 2015-2016 Florian Nouwt
 * Copyright (c) 2017 Adib Surani
 * Copyright (c) 2020 Paul B Mahol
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

#include <float.h>
#include <math.h>

#include "libavutil/common.h"
#include "libavutil/intfloat.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "bytestream.h"
#include "codec_internal.h"
#include "decode.h"
#include "fastaudio_tables.h"

typedef struct ChannelItems {
    float f[8];
    float last;
    float history[65];      /* encoder: the input just before the sub-frame */
    /* the decoder's fixed point filter state; the rest is the encoder's */
    int lattice[8];
    int deemphasis;
} ChannelItems;

typedef struct FastAudioContext {
    const AVClass *class;
    float table[8][64];

    ChannelItems *ch;

    /* encoder */
    uint8_t *lookahead;     /* AVOption: the samples after the next frame */
    int lookahead_size;     /* (has to follow lookahead) */
    double window[64 + 256 + 64];
    double lag_window[9];
    float gain[64];
} FastAudioContext;

static av_cold int fastaudio_init(AVCodecContext *avctx)
{
    FastAudioContext *s = avctx->priv_data;

    {
        static const struct { const int16_t *tab; int len; } refl[8] = {
            { fa_refl0, 64 }, { fa_refl0, 64 }, { fa_refl2, 32 }, { fa_refl3, 32 },
            { fa_refl4, 16 }, { fa_refl5, 16 }, { fa_refl6,  8 }, { fa_refl7,  8 },
        };

        for (int i = 0; i < 8; i++)
            for (int j = 0; j < refl[i].len; j++)
                s->table[i][j] = refl[i].tab[j] / 32768.f;
    }

    s->ch = av_calloc(avctx->ch_layout.nb_channels, sizeof(*s->ch));
    if (!s->ch)
        return AVERROR(ENOMEM);

    return 0;
}

static int read_bits(int bits, int *ppos, unsigned *src)
{
    int r, pos;

    pos = *ppos;
    pos += bits;
    r = src[(pos - 1) / 32] >> ((-pos) & 31);
    *ppos = pos;

    return r & ((1 << bits) - 1);
}

static const uint8_t bits[8] = { 6, 6, 5, 5, 4, 0, 3, 3, };


static av_cold int fastaudio_decode_init(AVCodecContext *avctx)
{
    avctx->sample_fmt = AV_SAMPLE_FMT_S16P;
    return fastaudio_init(avctx);
}

/* Q15 product, rounded.  Unsigned so the DS arithmetic wraps as the ARM does. */
static inline int fa_mulr(int a, int b)
{
    return (int)((unsigned)a * b + 0x4000) >> 15;
}

static const int16_t *const fa_refl_tab[8] = {
    fa_refl0, fa_refl0, fa_refl2, fa_refl3, fa_refl4, fa_refl5, fa_refl6, fa_refl7,
};

/* The Wii library saturates every step to 16 bits; the DS one keeps 32 bits
 * and clips only the output.  They agree until a signal overdrives the filter. */
static av_always_inline int fa_sat(int x, int ds)
{
    return ds ? x : av_clip_int16(x);
}

/* The lattice synthesis filter and de-emphasis, in the official decoders'
 * arithmetic.  out holds the excitation on entry. */
static av_always_inline void fa_filter(ChannelItems *ch, const int c[8],
                                       int16_t *out, int len, int ds)
{
    for (int n = 0; n < len; n++) {
        int x = out[n];

        x = fa_sat(x - (unsigned)fa_sat(fa_mulr(c[7], ch->lattice[7]), ds), ds);
        for (int k = 6; k >= 0; k--) {
            const int d = ch->lattice[k];

            x = fa_sat(x - (unsigned)fa_sat(fa_mulr(c[k], d), ds), ds);
            ch->lattice[k + 1] = fa_sat(d + (unsigned)fa_sat(fa_mulr(x, c[k]), ds), ds);
        }
        ch->lattice[0] = x;

        ch->deemphasis = fa_sat(fa_mulr(ch->deemphasis, 0x6e14) + (unsigned)x, ds);
        out[n] = av_clip_int16(ch->deemphasis * 2U);
    }
}

static int fastaudio_decode(AVCodecContext *avctx, AVFrame *frame,
                            int *got_frame, AVPacket *pkt)
{
    FastAudioContext *s = avctx->priv_data;
    GetByteContext gb;
    int subframes;
    int ret;

    subframes = pkt->size / (40 * avctx->ch_layout.nb_channels);
    if (subframes <= 0 || subframes > INT_MAX / 256)
        return AVERROR_INVALIDDATA;
    frame->nb_samples = subframes * 256;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    bytestream2_init(&gb, pkt->data, pkt->size);

    for (int subframe = 0; subframe < subframes; subframe++) {
        for (int channel = 0; channel < avctx->ch_layout.nb_channels; channel++) {
            ChannelItems *ch = &s->ch[channel];
            int16_t *out = (int16_t *)frame->extended_data[channel] + 256 * subframe;
            unsigned src[10];
            int inds[4], pads[4];
            int c[8];
            int pos = 0;

            for (int i = 0; i < 10; i++)
                src[i] = bytestream2_get_le32(&gb);

            /* c[7] filters first; the sixth has no bits of its own here */
            for (int i = 0; i < 8; i++)
                c[i] = fa_refl_tab[i][read_bits(bits[i], &pos, src)];

            for (int i = 0; i < 4; i++)
                inds[3 - i] = read_bits(6, &pos, src);

            for (int i = 0; i < 4; i++)
                pads[3 - i] = read_bits(2, &pos, src);

            memset(out, 0, 256 * sizeof(*out));
            for (int i = 0, index5 = 0; i < 4; i++) {
                const int16_t *pulse = fa_pulse[inds[i]];

                for (int j = 0, tmp = 0; j < 21; j++) {
                    /* The last sample's three bits are the upper ones of tmp, the
                     * four bits that close the two words of this sub-block; the
                     * lowest one only selects c[5] and is no part of the sample. */
                    const int v = j == 20 ? tmp >> 1 : read_bits(3, &pos, src);

                    out[i * 64 + pads[i] + j * 3] = pulse[v];

                    if (j % 10 == 9)
                        tmp = 4 * tmp + read_bits(2, &pos, src);
                    if (j == 20)
                        index5 = FFMIN(2 * index5 + tmp % 2, 63);
                }

                c[5] = fa_refl5[index5 & 15];
            }

            fa_filter(ch, c, out, 256, avctx->profile == 1);
        }
    }

    *got_frame = 1;

    return pkt->size;
}

static av_cold int fastaudio_close(AVCodecContext *avctx)
{
    FastAudioContext *s = avctx->priv_data;

    av_freep(&s->ch);

    return 0;
}

#include "encode.h"
#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
#include <arm_neon.h>
#endif

/*
 * The encoder is the one of koori0831's MoflexTool, operation for operation,
 * so that the same samples give the same bytes.  The filter of a sub-frame
 * comes from a linear prediction analysis of the pre-emphasised input (the
 * decoder de-emphasises), its reflection coefficients quantized with the
 * tables the decoder reads them from.  Each of the four groups of a
 * sub-frame is then 21 pulses, three samples apart from one of four starting
 * points and of eight levels times a common gain, chosen to bring the
 * decoder's output as close to the input as they can: least squares for the
 * amplitudes, then a descent on the quantized levels for a few gains around
 * the one the amplitudes ask for.
 *
 * The analysis window reaches 64 samples past the sub-frame.  A frame is
 * coded when it comes, so those samples have to be handed over beforehand in
 * the "lookahead" option, which the MobiClip muxers do; without them the
 * window sees silence there, which costs next to nothing but is no longer
 * what MoflexTool writes.
 *
 * None of the arithmetic below may be contracted into fused multiply-adds:
 * the results have to be those of the separate operations.
 */
#pragma STDC FP_CONTRACT OFF

#define FA_ORDER     8
#define FA_GROUP     64
#define FA_PULSES    21
#define FA_HISTORY   65     /* samples before a sub-frame that the analysis reads */
#define FA_LOOKAHEAD 64
#define FA_WINDOW    (FA_HISTORY - 1 + 256 + FA_LOOKAHEAD)

static const uint8_t fa_table_size[8] = { 64, 64, 32, 32, 16, 16, 8, 8 };

static void fa_put_bits(uint32_t *words, int *pos, int bits, unsigned value)
{
    if (!bits)
        return;
    words[*pos >> 5] |= (value & ((1U << bits) - 1)) << (32 - (*pos & 31) - bits);
    *pos += bits;
}

/* What the decoder makes of n excitation samples, in place. */
static void fa_synthesize(ChannelItems *ch, const float m[8], float *buf, int n)
{
    float f0 = ch->f[0], f1 = ch->f[1], f2 = ch->f[2], f3 = ch->f[3];
    float f4 = ch->f[4], f5 = ch->f[5], f6 = ch->f[6], f7 = ch->f[7];
    float last = ch->last;
    const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3];
    const float m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];

    for (int i = 0; i < n; i++) {
        float x = buf[i];

        x -= m0 * f0; f0 += m0 * x;
        x -= m1 * f1; f1 += m1 * x;
        x -= m2 * f2; f2 += m2 * x;
        x -= m3 * f3; f3 += m3 * x;
        x -= m4 * f4; f4 += m4 * x;
        x -= m5 * f5; f5 += m5 * x;
        x -= m6 * f6; f6 += m6 * x;
        x -= m7 * f7; f7 += m7 * x;
        f0 = f1; f1 = f2; f2 = f3; f3 = f4;
        f4 = f5; f5 = f6; f6 = f7; f7 = x;
        last = x + last * 0.86f;
        buf[i] = last * 2.f;
    }
    ch->f[0] = f0; ch->f[1] = f1; ch->f[2] = f2; ch->f[3] = f3;
    ch->f[4] = f4; ch->f[5] = f5; ch->f[6] = f6; ch->f[7] = f7;
    ch->last = last;
}

/* Reflection coefficients of the autocorrelation r[0..FA_ORDER]. */
static void fa_levinson(const double *r, double *k)
{
    double a[FA_ORDER + 1] = { 0 }, tmp[FA_ORDER + 1];
    double err = r[0];

    for (int i = 1; i <= FA_ORDER; i++) {
        double acc = r[i], ki;

        for (int j = 1; j < i; j++)
            acc += a[j] * r[i - j];
        ki = err > 0 ? -acc / err : 0;
        ki = av_clipd(ki, -0.999, 0.999);
        k[i - 1] = ki;
        memcpy(tmp, a, sizeof(tmp));
        for (int j = 1; j < i; j++)
            a[j] = tmp[j] + ki * tmp[i - j];
        a[i] = ki;
        err *= 1 - ki * ki;
    }
}

#define FA_PULSES_PAD 24    /* padded stride for SIMD-friendly 21-element rows */

typedef struct FAPadGram {
    double G[FA_PULSES][FA_PULSES_PAD];
    double L[FA_PULSES][FA_PULSES_PAD];
    double inv_L[FA_PULSES];
    double inv_Gjj[FA_PULSES];
} FAPadGram;

/* Cholesky factor (A + eps I) once per pad, and solve L L' x = b. */
static void fa_factor(FAPadGram *pg)
{
    double trace = 0, eps;

    for (int i = 0; i < FA_PULSES; i++)
        trace += pg->G[i][i];
    eps = 1e-9 * trace / FA_PULSES + 1e-30;
    for (int i = 0; i < FA_PULSES; i++) {
        for (int j = 0; j <= i; j++) {
            double s = pg->G[i][j] + (i == j ? eps : 0);

            for (int k = 0; k < j; k++)
                s -= pg->L[i][k] * pg->L[j][k];
            if (i == j) {
                double d = sqrt(FFMAX(s, 1e-300));
                pg->L[i][i] = d;
                pg->inv_L[i] = 1.0 / d;
            } else {
                pg->L[i][j] = s * pg->inv_L[j];
            }
        }
        pg->inv_Gjj[i] = pg->G[i][i] > 0 ? 1.0 / pg->G[i][i] : 0.0;
    }
}

static void fa_solve_factored(const FAPadGram *pg, const double *b, double *x)
{
    double y[FA_PULSES];

    for (int i = 0; i < FA_PULSES; i++) {
        double s = b[i];

        for (int k = 0; k < i; k++)
            s -= pg->L[i][k] * y[k];
        y[i] = s * pg->inv_L[i];
    }
    for (int i = FA_PULSES - 1; i >= 0; i--) {
        double s = y[i];

        for (int k = i + 1; k < FA_PULSES; k++)
            s -= pg->L[k][i] * x[k];
        x[i] = s * pg->inv_L[i];
    }
}

/* Starting point, gain and levels of the pulses whose response comes
 * closest to target.  pg[pad] holds the pre-factored Gram matrix for each
 * starting point. */
static void fa_search_group(const double hd[FA_GROUP], const FAPadGram pg[4],
                            const float *gain_tab, const double *target,
                            int *best_pad, int *best_gain, int best_levels[FA_PULSES])
{
    double best_err = DBL_MAX;
    double b_all[FA_GROUP], b[FA_PULSES], amp[FA_PULSES], gq[FA_PULSES_PAD];
    int q[FA_PULSES];

    *best_pad = *best_gain = 0;
    for (int j = 0; j < FA_PULSES; j++)
        best_levels[j] = 4;

    for (int pj = 0; pj < FA_GROUP; pj++) {
        const int len = FA_GROUP - pj;
        const double *tp = target + pj;
        int n = 0;
#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
        float64x2_t acc0 = vdupq_n_f64(0.0);
        float64x2_t acc1 = vdupq_n_f64(0.0);
        for (; n <= len - 4; n += 4) {
            acc0 = vaddq_f64(acc0, vmulq_f64(vld1q_f64(hd + n),     vld1q_f64(tp + n)));
            acc1 = vaddq_f64(acc1, vmulq_f64(vld1q_f64(hd + n + 2), vld1q_f64(tp + n + 2)));
        }
        double sum = vaddvq_f64(vaddq_f64(acc0, acc1));
#else
        double sum = 0;
#endif
        for (; n < len; n++)
            sum += hd[n] * tp[n];
        b_all[pj] = sum;
    }

    for (int pad = 0; pad < 4; pad++) {
        const FAPadGram *p = &pg[pad];
        double peak = 0;
        int g0 = 0;

        for (int j = 0; j < FA_PULSES; j++)
            b[j] = b_all[pad + 3 * j];
        fa_solve_factored(p, b, amp);
        for (int j = 0; j < FA_PULSES; j++)
            peak = FFMAX(peak, fabs(amp[j]));
        while (g0 < 63 && gain_tab[g0] * 7 < peak)
            g0++;

        for (int gi = FFMAX(0, g0 - 4); gi <= FFMIN(63, g0 + 3); gi++) {
            const double gain = gain_tab[gi];
            const double inv_gain = 1.0 / gain;
            double u[FA_PULSES_PAD] = { 0 };
            double bg[FA_PULSES];
            double err = 0;

            for (int j = 0; j < FA_PULSES; j++) {
                q[j] = av_clip(lrint((amp[j] * inv_gain + 7) * 0.5), 0, 7);
                u[j] = 2 * q[j] - 7;
                bg[j] = b[j] * inv_gain;
            }
            /* the error of levels u = 2q - 7 is g^2 u'Gu - 2 g u'b */
            for (int j = 0; j < FA_PULSES; j++) {
                const double *row = p->G[j];
#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
                float64x2_t acc0 = vdupq_n_f64(0.0);
                float64x2_t acc1 = vdupq_n_f64(0.0);
                for (int l = 0; l < 20; l += 4) {
                    acc0 = vaddq_f64(acc0, vmulq_f64(vld1q_f64(row + l),     vld1q_f64(u + l)));
                    acc1 = vaddq_f64(acc1, vmulq_f64(vld1q_f64(row + l + 2), vld1q_f64(u + l + 2)));
                }
                gq[j] = vaddvq_f64(vaddq_f64(acc0, acc1)) + row[20] * u[20];
#else
                double sum = 0;
                for (int l = 0; l < FA_PULSES; l++)
                    sum += row[l] * u[l];
                gq[j] = sum;
#endif
            }
            for (int pass = 0; pass < 3; pass++) {
                int changed = 0;
                for (int j = 0; j < FA_PULSES; j++) {
                    const int u0 = (int)u[j];
                    const double u_opt = u0 + (bg[j] - gq[j]) * p->inv_Gjj[j];
                    const int best_q = av_clip(lrint((u_opt + 7.0) * 0.5), 0, 7);
                    const int best_u = 2 * best_q - 7;

                    if (best_u != u0) {
                        const double d = best_u - u0;
                        const double *row = p->G[j];
#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
                        const float64x2_t dv = vdupq_n_f64(d);
                        for (int l = 0; l < 20; l += 4) {
                            vst1q_f64(gq + l,     vaddq_f64(vld1q_f64(gq + l),     vmulq_f64(vld1q_f64(row + l),     dv)));
                            vst1q_f64(gq + l + 2, vaddq_f64(vld1q_f64(gq + l + 2), vmulq_f64(vld1q_f64(row + l + 2), dv)));
                        }
                        gq[20] += row[20] * d;
#else
                        for (int l = 0; l < FA_PULSES; l++)
                            gq[l] += row[l] * d;
#endif
                        q[j] = best_q;
                        u[j] = best_u;
                        changed = 1;
                    }
                }
                if (!changed)
                    break;
            }
            for (int j = 0; j < FA_PULSES; j++)
                err += u[j] * (gain * gq[j] - 2.0 * b[j]);
            err *= gain;
            if (err < best_err) {
                best_err   = err;
                *best_pad  = pad;
                *best_gain = gi;
                memcpy(best_levels, q, sizeof(q));
            }
        }
    }
}

/* Move the filter over one chosen group exactly as the decoder will, so the
 * search for the next one starts from the decoder's state.  The floating point
 * search only approximates its rounding and saturation. */
static double fa_error(const ChannelItems *ch, const int c[8], int gain, int pad,
                       const int levels[FA_PULSES], const float *in, int ds)
{
    ChannelItems trial = *ch;
    int16_t out[FA_GROUP] = { 0 };
    double err = 0;

    for (int j = 0; j < FA_PULSES; j++)
        out[pad + 3 * j] = fa_pulse[gain][levels[j]];
    fa_filter(&trial, c, out, FA_GROUP, ds);
    for (int i = 0; i < FA_GROUP; i++) {
        const double d = out[i] / 32768.f - in[i];
        err += d * d;
    }
    return err;
}

static void fa_commit(ChannelItems *ch, const int idx[8], int *gain, int pad,
                      int levels[FA_PULSES], const float *in, int ds)
{
    int16_t out[FA_GROUP] = { 0 };
    int c[8];
    double best;

    for (int i = 0; i < 8; i++)
        c[i] = fa_refl_tab[i][idx[i]];

    /* one refinement pass in the decoder's own arithmetic */
    best = fa_error(ch, c, *gain, pad, levels, in, ds);
    for (int j = 0; j < FA_PULSES; j++) {
        const int start = levels[j];
        int keep = start;

        for (int v = FFMAX(start - 1, 0); v <= FFMIN(start + 1, 7); v += 2) {
            double err;

            levels[j] = v;
            err = fa_error(ch, c, *gain, pad, levels, in, ds);
            if (err < best) {
                best = err;
                keep = v;
            }
        }
        levels[j] = keep;
    }

    for (int j = 0; j < FA_PULSES; j++)
        out[pad + 3 * j] = fa_pulse[*gain][levels[j]];
    fa_filter(ch, c, out, FA_GROUP, ds);

    for (int i = 0; i < 8; i++)
        ch->f[i] = ch->lattice[7 - i] / 32768.f;
    ch->last = ch->deemphasis / 32768.f;
}

static void fa_encode_subframe(FastAudioContext *s, ChannelItems *ch,
                               const float *samples, const float *lookahead,
                               uint8_t *dst, int ds)
{
    float x[FA_HISTORY + 256 + FA_LOOKAHEAD], m[8], h[FA_GROUP];
    double hd[FA_GROUP];
    double win[FA_WINDOW], r[FA_ORDER + 1], refl[FA_ORDER];
    double corr[FA_PULSES][FA_GROUP + 1];
    FAPadGram pg[4];
    int idx[8], gains[4], pads[4], levels[4][FA_PULSES];
    uint32_t words[10] = { 0 };
    ChannelItems impulse = { { 0 } };
    int pos = 0;

    memcpy(x, ch->history, sizeof(ch->history));
    memcpy(x + FA_HISTORY, samples, 256 * sizeof(*x));
    if (lookahead)
        memcpy(x + FA_HISTORY + 256, lookahead, FA_LOOKAHEAD * sizeof(*x));
    else
        memset(x + FA_HISTORY + 256, 0, FA_LOOKAHEAD * sizeof(*x));
    memcpy(ch->history, x + 256, sizeof(ch->history));

    /* the filter: 64 samples of the past, the sub-frame and 64 samples of
     * what follows, pre-emphasised in single precision */
    for (int i = 0; i < FA_WINDOW; i++) {
        const float pre = x[i + 1] - 0.86f * x[i];
        win[i] = pre * s->window[i];
    }
    for (int k = 0; k <= FA_ORDER; k++) {
        int i = k;
#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
        float64x2_t acc0 = vdupq_n_f64(0.0);
        float64x2_t acc1 = vdupq_n_f64(0.0);
        for (; i <= FA_WINDOW - 4; i += 4) {
            acc0 = vaddq_f64(acc0, vmulq_f64(vld1q_f64(win + i),     vld1q_f64(win + i - k)));
            acc1 = vaddq_f64(acc1, vmulq_f64(vld1q_f64(win + i + 2), vld1q_f64(win + i - k + 2)));
        }
        double sum = vaddvq_f64(vaddq_f64(acc0, acc1));
#else
        double sum = 0;
#endif
        for (; i < FA_WINDOW; i++)
            sum += win[i] * win[i - k];
        r[k] = sum * s->lag_window[k];
    }
    r[0] = r[0] + 1e-9;
    fa_levinson(r, refl);
    for (int i = 0; i < 8; i++) {
        double best = DBL_MAX;

        idx[i] = 0;
        for (int j = 0; j < fa_table_size[i]; j++) {
            const double d = fabs(s->table[i][j] - refl[i]);
            if (d < best) {
                best   = d;
                idx[i] = j;
            }
        }
        m[7 - i] = s->table[i][idx[i]];
    }

    /* its response to a pulse, and that response's correlation with itself */
    memset(h, 0, sizeof(h));
    h[0] = 1;
    fa_synthesize(&impulse, m, h, FA_GROUP);
    for (int i = 0; i < FA_GROUP; i++)
        hd[i] = h[i];
    for (int d = 0; d < FA_PULSES; d++) {
        corr[d][0] = 0;
        for (int i = 0; i < FA_GROUP; i++) {
            /* a single precision product, summed in double */
            const float product = i + 3 * d < FA_GROUP ? h[i + 3 * d] * h[i] : 0;
            corr[d][i + 1] = corr[d][i] + product;
        }
    }
    for (int pad = 0; pad < 4; pad++) {
        for (int j = 0; j < FA_PULSES; j++)
            for (int l = j; l < FA_PULSES; l++)
                pg[pad].G[j][l] = pg[pad].G[l][j] = corr[l - j][FA_GROUP - pad - 3 * l];
        fa_factor(&pg[pad]);
    }

    for (int g = 0; g < 4; g++) {
        const float *in = x + FA_HISTORY + g * FA_GROUP;
        ChannelItems ringing = *ch;
        float buf[FA_GROUP] = { 0 };
        double target[FA_GROUP];
        float gain;

        /* what is left to the pulses once the filter has rung out */
        fa_synthesize(&ringing, m, buf, FA_GROUP);
        for (int i = 0; i < FA_GROUP; i++) {
            const float left = in[i] - buf[i];
            target[i] = left;
        }
        fa_search_group(hd, pg, s->gain, target, &pads[g], &gains[g], levels[g]);

        memset(buf, 0, sizeof(buf));
        gain = s->gain[gains[g]];
        for (int j = 0; j < FA_PULSES; j++)
            buf[pads[g] + 3 * j] = gain * (2 * levels[g][j] - 7);
        fa_commit(ch, idx, &gains[g], pads[g], levels[g], in, ds);
    }

    for (int i = 0; i < 8; i++)
        fa_put_bits(words, &pos, bits[i], idx[i]);
    for (int g = 3; g >= 0; g--)
        fa_put_bits(words, &pos, 6, gains[g]);
    for (int g = 3; g >= 0; g--)
        fa_put_bits(words, &pos, 2, pads[g]);
    for (int g = 0; g < 4; g++) {
        const int *q = levels[g];

        for (int j = 0; j < 20; j++) {
            fa_put_bits(words, &pos, 3, q[j]);
            /* the last pulse and a bit of the sixth coefficient share the
             * four bits that close the two words of a group */
            if (j == 9)
                fa_put_bits(words, &pos, 2, q[20] >> 1);
            if (j == 19)
                fa_put_bits(words, &pos, 2, (q[20] & 1) << 1 | (idx[5] >> (3 - g) & 1));
        }
    }
    for (int i = 0; i < 10; i++)
        AV_WL32(dst + 4 * i, words[i]);
}

static av_cold int fastaudio_encode_init(AVCodecContext *avctx)
{
    FastAudioContext *s = avctx->priv_data;

    avctx->frame_size = 256;
    /* a Hann window centred on the sub-frame */
    for (int i = 0; i < FA_WINDOW; i++)
        s->window[i] = 0.5 - 0.5 * cos(2 * M_PI * (i + 0.5) / FA_WINDOW);
    /* a noise floor and a lag window keep the quantized filter of a pure
     * tone from ringing */
    s->lag_window[0] = 1.003;
    for (int k = 1; k <= FA_ORDER; k++)
        s->lag_window[k] = exp(-0.5 * pow(2 * M_PI * 0.004 * k, 2));
    for (int i = 0; i < 64; i++)
        s->gain[i] = av_int2float((i + 1) << 20) * powf(2.f, 116.f);
    return fastaudio_init(avctx);
}

/* One channel of one frame.  Each channel carries its own filter history and
 * synthesis state and writes its own 40 bytes, so the channels are encoded
 * side by side; the bitstream is the same as encoding them one after the
 * other. */
typedef struct FastAudioChannelJob {
    FastAudioContext *s;
    int channel;
    const float *samples;
    const float *lookahead;   /* NULL when the frame has none */
    uint8_t *dst;
} FastAudioChannelJob;

static int fastaudio_encode_channel(AVCodecContext *avctx, void *arg)
{
    const FastAudioChannelJob *job = arg;

    fa_encode_subframe(job->s, &job->s->ch[job->channel], job->samples,
                       job->lookahead, job->dst, avctx->profile == 1);
    return 0;
}

static int fastaudio_encode_frame(AVCodecContext *avctx, AVPacket *avpkt,
                                  const AVFrame *frame, int *got_packet_ptr)
{
    FastAudioContext *s = avctx->priv_data;
    const int channels = avctx->ch_layout.nb_channels;
    const int have = s->lookahead_size == channels * FA_LOOKAHEAD * sizeof(float);
    float lookahead[2][FA_LOOKAHEAD];
    FastAudioChannelJob jobs[2];
    int ret;

    if (frame->nb_samples != 256) {
        av_log(avctx, AV_LOG_ERROR, "Frame size must be exactly 256 samples (got %d)\n", frame->nb_samples);
        return AVERROR(EINVAL);
    }
    if ((ret = ff_alloc_packet(avctx, avpkt, 40 * channels)) < 0)
        return ret;
    for (int channel = 0; channel < channels; channel++) {
        if (have)
            memcpy(lookahead[channel], s->lookahead + channel * sizeof(lookahead[channel]),
                   sizeof(lookahead[channel]));
        jobs[channel] = (FastAudioChannelJob) {
            .s         = s,
            .channel   = channel,
            .samples   = (const float *)frame->extended_data[channel],
            .lookahead = have ? lookahead[channel] : NULL,
            .dst       = avpkt->data + 40 * channel,
        };
    }
    avctx->execute(avctx, fastaudio_encode_channel, jobs, NULL, channels, sizeof(jobs[0]));
    /* it was for this frame only */
    s->lookahead_size = 0;

    *got_packet_ptr = 1;
    return 0;
}


static const AVClass fastaudio_decoder_class = {
    .class_name = "fastaudio decoder",
    .item_name  = av_default_item_name,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_fastaudio_decoder = {
    .p.name         = "fastaudio",
    CODEC_LONG_NAME("MobiClip FastAudio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_FASTAUDIO,
    .p.priv_class   = &fastaudio_decoder_class,
    .priv_data_size = sizeof(FastAudioContext),
    .init           = fastaudio_decode_init,
    FF_CODEC_DECODE_CB(fastaudio_decode),
    .close          = fastaudio_close,
    .p.capabilities = AV_CODEC_CAP_DR1,
};

static const AVOption fastaudio_encoder_options[] = {
    { "lookahead", "the 64 samples per channel that follow the next frame, as native floats, "
                   "one channel after the other; used for that frame only",
      offsetof(FastAudioContext, lookahead), AV_OPT_TYPE_BINARY, { .str = NULL }, 0, 0,
      AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_ENCODING_PARAM | AV_OPT_FLAG_RUNTIME_PARAM },
    { NULL }
};

static const AVClass fastaudio_encoder_class = {
    .class_name = "fastaudio encoder",
    .item_name  = av_default_item_name,
    .option     = fastaudio_encoder_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static void fastaudio_flush(AVCodecContext *avctx)
{
    FastAudioContext *s = avctx->priv_data;
    memset(s->ch, 0, avctx->ch_layout.nb_channels * sizeof(*s->ch));
}

const FFCodec ff_fastaudio_encoder = {
    .p.name         = "fastaudio",
    CODEC_LONG_NAME("MobiClip FastAudio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_FASTAUDIO,
    .p.priv_class   = &fastaudio_encoder_class,
    .priv_data_size = sizeof(FastAudioContext),
    .init           = fastaudio_encode_init,
    FF_CODEC_ENCODE_CB(fastaudio_encode_frame),
    .close          = fastaudio_close,
    .flush          = fastaudio_flush,
    .p.capabilities = AV_CODEC_CAP_ENCODER_FLUSH | AV_CODEC_CAP_SLICE_THREADS,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_FLTP),
    CODEC_CH_LAYOUTS(AV_CHANNEL_LAYOUT_MONO, AV_CHANNEL_LAYOUT_STEREO),
};
