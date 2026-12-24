/*
 * MobiClip scene change detection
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

/*
 * The official MobiClip VfW codec places a key frame when more than a set
 * percentage of the picture has changed ("Detection threshold", default 90)
 * and at the latest every "Maximum Interval" (default 10 seconds).  The
 * interval is x264's keyint; this file is the picture change test.
 *
 * A block has "changed" when predicting it from its own neighbours is cheaper
 * than the best motion compensated match in the previous frame.  This was
 * fitted to the key frames of .mo files made with the official tools; it is
 * not the codec's own code.
 */

#ifndef AVCODEC_MOBICLIP_KEYFRAME_H
#define AVCODEC_MOBICLIP_KEYFRAME_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "libavutil/common.h"
#include "libavutil/macros.h"

#define MOBI_SC_BLOCK 8   /* at half resolution: one macroblock */
#define MOBI_SC_RANGE 6
#define MOBI_SC_BIAS  48  /* SAD by which intra must lose to inter */

/* Halve a luma plane; dst is w/2 x h/2 and tightly packed. */
static inline void mobiclip_sc_downscale(uint8_t *dst, const uint8_t *src,
                                         ptrdiff_t stride, int w, int h)
{
    for (int y = 0; y < h / 2; y++) {
        const uint8_t *a = src + 2 * y * stride, *b = a + stride;
        for (int x = 0; x < w / 2; x++)
            *dst++ = (a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2;
    }
}

static inline int mobiclip_sc_intra_cost(const uint8_t *cur, int w, int x, int y)
{
    const uint8_t *blk  = cur + y * w + x;
    const uint8_t *top  = y ? blk - w : blk;
    int left[MOBI_SC_BLOCK], sum = 0, v = 0, h = 0, d = 0, dc;

    for (int i = 0; i < MOBI_SC_BLOCK; i++) {
        left[i] = blk[i * w - !!x];
        sum    += left[i] + top[i];
    }
    dc = (sum + MOBI_SC_BLOCK) / (2 * MOBI_SC_BLOCK);

    for (int j = 0; j < MOBI_SC_BLOCK; j++)
        for (int i = 0; i < MOBI_SC_BLOCK; i++) {
            int p = blk[j * w + i];
            v += abs(p - top[i]);
            h += abs(p - left[j]);
            d += abs(p - dc);
        }
    return FFMIN3(v, h, d);
}

/*
 * Percentage test on two half resolution planes: returns 1 when more than
 * threshold percent of the blocks of cur have changed since prev.
 */
static inline int mobiclip_sc_is_cut(const uint8_t *cur, const uint8_t *prev,
                                     int w, int h, int threshold)
{
    int blocks = (w / MOBI_SC_BLOCK) * (h / MOBI_SC_BLOCK), changed = 0;

    for (int y = 0; y + MOBI_SC_BLOCK <= h; y += MOBI_SC_BLOCK)
        for (int x = 0; x + MOBI_SC_BLOCK <= w; x += MOBI_SC_BLOCK) {
            int limit = mobiclip_sc_intra_cost(cur, w, x, y) - MOBI_SC_BIAS;
            int match = 0;

            for (int dy = -MOBI_SC_RANGE; dy <= MOBI_SC_RANGE && !match; dy++)
                for (int dx = -MOBI_SC_RANGE; dx <= MOBI_SC_RANGE && !match; dx++) {
                    int sad = 0;
                    for (int j = 0; j < MOBI_SC_BLOCK; j++) {
                        const uint8_t *c = cur + (y + j) * w + x;
                        const uint8_t *p = prev + av_clip(y + j + dy, 0, h - 1) * w;
                        for (int i = 0; i < MOBI_SC_BLOCK; i++)
                            sad += abs(c[i] - p[av_clip(x + i + dx, 0, w - 1)]);
                    }
                    match = sad <= limit;
                }
            changed += !match;
        }

    return changed * 100 > threshold * blocks;
}

#endif /* AVCODEC_MOBICLIP_KEYFRAME_H */
