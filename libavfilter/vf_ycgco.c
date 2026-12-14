/*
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
 * Planar RGB to the YCgCo planes MobiClip DS video carries.
 *
 * The planes stay in the GBRP layout, so mergeplanes can relabel them as
 * YUV afterwards: G takes Y = (R + 2G + B) / 4, B takes
 * Cg = (2G - R - B) / 4 + 128 and R takes Co = (R - B) / 2 + 128, each
 * rounded down.  That is what
 *
 *   geq=g='(r(X,Y)+2*g(X,Y)+b(X,Y))/4':b='(2*g(X,Y)-r(X,Y)-b(X,Y))/4+128':r='(r(X,Y)-b(X,Y))/2+128'
 *
 * writes, sample for sample, without evaluating an expression per sample.
 */

#include "libavutil/frame.h"
#include "libavutil/opt.h"
#include "avfilter.h"
#include "filters.h"
#include "formats.h"
#include "video.h"

#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
#include <arm_neon.h>
#endif

typedef struct YCgCoContext {
    const AVClass *class;
    int yuv420p;
} YCgCoContext;

typedef struct ThreadData {
    AVFrame *in, *out;
} ThreadData;

static int ycgco_slice(AVFilterContext *ctx, void *arg, int jobnr, int nb_jobs)
{
    ThreadData *td = arg;
    const AVFrame *in = td->in;
    AVFrame *out = td->out;
    const int w = in->width, h = in->height;
    const int start = (h * jobnr) / nb_jobs, end = (h * (jobnr + 1)) / nb_jobs;

    for (int y = start; y < end; y++) {
        const uint8_t *sg = in->data[0] + y * in->linesize[0];
        const uint8_t *sb = in->data[1] + y * in->linesize[1];
        const uint8_t *sr = in->data[2] + y * in->linesize[2];
        uint8_t *dy  = out->data[0] + y * out->linesize[0];
        uint8_t *dcg = out->data[1] + y * out->linesize[1];
        uint8_t *dco = out->data[2] + y * out->linesize[2];
        int x = 0;

#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
        const uint16x8_t c512 = vdupq_n_u16(512);
        const uint16x8_t c256 = vdupq_n_u16(256);
        for (; x <= w - 8; x += 8) {
            uint16x8_t g = vmovl_u8(vld1_u8(sg + x));
            uint16x8_t b = vmovl_u8(vld1_u8(sb + x));
            uint16x8_t r = vmovl_u8(vld1_u8(sr + x));
            uint16x8_t g2 = vshlq_n_u16(g, 1);
            uint16x8_t rb = vaddq_u16(r, b);
            uint16x8_t yv  = vshrq_n_u16(vaddq_u16(rb, g2), 2);
            uint16x8_t cgv = vshrq_n_u16(vsubq_u16(vaddq_u16(g2, c512), rb), 2);
            uint16x8_t cov = vshrq_n_u16(vsubq_u16(vaddq_u16(r, c256), b), 1);
            vst1_u8(dy  + x, vmovn_u16(yv));
            vst1_u8(dcg + x, vmovn_u16(cgv));
            vst1_u8(dco + x, vmovn_u16(cov));
        }
#endif
        for (; x < w; x++) {
            const int r = sr[x], g = sg[x], b = sb[x];

            dy[x]  = (r + 2 * g + b) >> 2;
            dcg[x] = (2 * g - r - b + 512) >> 2;
            dco[x] = (r - b + 256) >> 1;
        }
    }
    return 0;
}

static int ycgco_slice_420p(AVFilterContext *ctx, void *arg, int jobnr, int nb_jobs)
{
    ThreadData *td = arg;
    const AVFrame *in = td->in;
    AVFrame *out = td->out;
    const int w = in->width, h = in->height;
    const int pairs = h >> 1;
    const int start_p = (pairs * jobnr) / nb_jobs;
    const int end_p   = (pairs * (jobnr + 1)) / nb_jobs;

    for (int p = start_p; p < end_p; p++) {
        const int y0 = 2 * p, y1 = y0 + 1;
        const uint8_t *sg0 = in->data[0] + y0 * in->linesize[0];
        const uint8_t *sb0 = in->data[1] + y0 * in->linesize[1];
        const uint8_t *sr0 = in->data[2] + y0 * in->linesize[2];
        const uint8_t *sg1 = in->data[0] + y1 * in->linesize[0];
        const uint8_t *sb1 = in->data[1] + y1 * in->linesize[1];
        const uint8_t *sr1 = in->data[2] + y1 * in->linesize[2];
        uint8_t *dy0 = out->data[0] + y0 * out->linesize[0];
        uint8_t *dy1 = out->data[0] + y1 * out->linesize[0];
        uint8_t *du  = out->data[1] + p * out->linesize[1];
        uint8_t *dv  = out->data[2] + p * out->linesize[2];
        int x = 0;

#if ARCH_AARCH64 && HAVE_INTRINSICS_NEON
        const uint16x8_t c512 = vdupq_n_u16(512);
        const uint16x8_t c256 = vdupq_n_u16(256);
        for (; x <= w - 8; x += 8) {
            uint16x8_t g0 = vmovl_u8(vld1_u8(sg0 + x));
            uint16x8_t b0 = vmovl_u8(vld1_u8(sb0 + x));
            uint16x8_t r0 = vmovl_u8(vld1_u8(sr0 + x));
            uint16x8_t g1 = vmovl_u8(vld1_u8(sg1 + x));
            uint16x8_t b1 = vmovl_u8(vld1_u8(sb1 + x));
            uint16x8_t r1 = vmovl_u8(vld1_u8(sr1 + x));

            uint16x8_t g0_2 = vshlq_n_u16(g0, 1), rb0 = vaddq_u16(r0, b0);
            uint16x8_t g1_2 = vshlq_n_u16(g1, 1), rb1 = vaddq_u16(r1, b1);

            vst1_u8(dy0 + x, vmovn_u16(vshrq_n_u16(vaddq_u16(rb0, g0_2), 2)));
            vst1_u8(dy1 + x, vmovn_u16(vshrq_n_u16(vaddq_u16(rb1, g1_2), 2)));

            uint16x8_t cg0 = vshrq_n_u16(vsubq_u16(vaddq_u16(g0_2, c512), rb0), 2);
            uint16x8_t cg1 = vshrq_n_u16(vsubq_u16(vaddq_u16(g1_2, c512), rb1), 2);
            uint16x8_t co0 = vshrq_n_u16(vsubq_u16(vaddq_u16(r0, c256), b0), 1);
            uint16x8_t co1 = vshrq_n_u16(vsubq_u16(vaddq_u16(r1, c256), b1), 1);

            uint16x8_t cg_v = vaddq_u16(cg0, cg1);
            uint16x8_t co_v = vaddq_u16(co0, co1);
            uint16x4_t cg_2x2 = vshrn_n_u32(vpaddlq_u16(cg_v), 2);
            uint16x4_t co_2x2 = vshrn_n_u32(vpaddlq_u16(co_v), 2);
            uint32_t u4 = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(cg_2x2, cg_2x2))), 0);
            uint32_t v4 = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(co_2x2, co_2x2))), 0);
            memcpy(du + (x >> 1), &u4, 4);
            memcpy(dv + (x >> 1), &v4, 4);
        }
#endif
        for (; x < w; x += 2) {
            int cg_sum = 0, co_sum = 0;
            for (int dx = 0; dx < 2 && x + dx < w; dx++) {
                const int r0 = sr0[x + dx], g0 = sg0[x + dx], b0 = sb0[x + dx];
                const int r1 = sr1[x + dx], g1 = sg1[x + dx], b1 = sb1[x + dx];
                dy0[x + dx] = (r0 + 2 * g0 + b0) >> 2;
                dy1[x + dx] = (r1 + 2 * g1 + b1) >> 2;
                cg_sum += ((2 * g0 - r0 - b0 + 512) >> 2) + ((2 * g1 - r1 - b1 + 512) >> 2);
                co_sum += ((r0 - b0 + 256) >> 1) + ((r1 - b1 + 256) >> 1);
            }
            du[x >> 1] = cg_sum >> 2;
            dv[x >> 1] = co_sum >> 2;
        }
    }
    return 0;
}

static int query_formats(const AVFilterContext *ctx,
                         AVFilterFormatsConfig **cfg_in,
                         AVFilterFormatsConfig **cfg_out)
{
    const YCgCoContext *s = ctx->priv;
    static const enum AVPixelFormat in_fmts[]  = { AV_PIX_FMT_GBRP, AV_PIX_FMT_NONE };
    static const enum AVPixelFormat out_420[]  = { AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE };
    int ret;

    if ((ret = ff_formats_ref(ff_make_pixel_format_list(in_fmts), &cfg_in[0]->formats)) < 0)
        return ret;
    return ff_formats_ref(ff_make_pixel_format_list(s->yuv420p ? out_420 : in_fmts),
                          &cfg_out[0]->formats);
}

static int filter_frame(AVFilterLink *inlink, AVFrame *in)
{
    AVFilterContext *ctx = inlink->dst;
    const YCgCoContext *s = ctx->priv;
    AVFilterLink *outlink = ctx->outputs[0];
    ThreadData td;
    AVFrame *out;

    if (!s->yuv420p && av_frame_is_writable(in)) {
        out = in;
    } else {
        out = ff_get_video_buffer(outlink, outlink->w, outlink->h);
        if (!out) {
            av_frame_free(&in);
            return AVERROR(ENOMEM);
        }
        av_frame_copy_props(out, in);
        if (s->yuv420p) {
            out->colorspace  = AVCOL_SPC_YCGCO;
            out->color_range = AVCOL_RANGE_JPEG;
        }
    }

    td.in  = in;
    td.out = out;
    if (s->yuv420p) {
        ff_filter_execute(ctx, ycgco_slice_420p, &td, NULL,
                          FFMIN(outlink->h >> 1, ff_filter_get_nb_threads(ctx)));
    } else {
        ff_filter_execute(ctx, ycgco_slice, &td, NULL,
                          FFMIN(outlink->h, ff_filter_get_nb_threads(ctx)));
    }

    if (out != in)
        av_frame_free(&in);
    return ff_filter_frame(outlink, out);
}

#define OFFSET(x) offsetof(YCgCoContext, x)
#define FLAGS AV_OPT_FLAG_FILTERING_PARAM | AV_OPT_FLAG_VIDEO_PARAM
static const AVOption ycgco_options[] = {
    { "yuv420p", "output YUV420P directly instead of GBRP", OFFSET(yuv420p),
      AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    { NULL }
};

AVFILTER_DEFINE_CLASS(ycgco);

static const AVFilterPad ycgco_inputs[] = {
    {
        .name         = "default",
        .type         = AVMEDIA_TYPE_VIDEO,
        .filter_frame = filter_frame,
    },
};

const FFFilter ff_vf_ycgco = {
    .p.name        = "ycgco",
    .p.description = NULL_IF_CONFIG_SMALL("Convert planar RGB to MobiClip DS YCgCo planes, kept in GBRP order."),
    .p.priv_class  = &ycgco_class,
    .p.flags       = AVFILTER_FLAG_SLICE_THREADS,
    .priv_size     = sizeof(YCgCoContext),
    FILTER_INPUTS(ycgco_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_QUERY_FUNC2(query_formats),
};
