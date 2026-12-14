/*
 * ActImagine Mobiclip GBA v1 codec core (BGR555 video, 2-bit ADPCM / PCM audio)
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
 *
 * Ported from the "mobiclip" Rust crate by JidouGhost-TL (MIT OR Apache-2.0),
 * whose decoders are tested byte for byte against the retail ARM routines.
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
 * The codec of the early ActImagine Mobiclip streams in GBA games.
 *
 * Video is BGR555 at the GBA's own size. An intra frame is a grid of 16x16
 * blocks, each two 15 bit colours and sixteen 2 bit indices into a four colour
 * palette (the two plus the thirds between them), one sample per 4x4 pixels,
 * which is then filled out by the GBA's bit-trick BGR555 averaging, first along
 * the rows and then down the columns. An inter frame has three streams: a
 * bit stream of block decisions, a stream of 16 bit pixels and a stream of
 * motion bytes. Every 8x8 block is skipped (copy), copied from a motion offset,
 * split in two, or coded as motion plus a 16 bit delta added to each pixel, or
 * filled with one colour; the 2x1 and 1x2 leaves can also carry two literal
 * pixels. Type 2 frames get a 50/50 filter across the 8x8 block edges afterwards.
 *
 * The audio is either PCM16 reduced to 8 bit, or a 2 bit ADPCM that uses an
 * IMA-style step table. Both are kept bit exact, including the 16 bit
 * truncation of the delta table at its top steps.
 *
 * There is no libavcodec dependency here, so the vectors from the crate can be
 * run against it on their own (test_gbamobi.py).
 */

#include <stdint.h>
#include <string.h>

#include "gbamobi.h"

#define RL16(p) ((uint16_t)((p)[0] | ((p)[1] << 8)))
#define RL32(p) ((uint32_t)((p)[0] | ((p)[1] << 8) | ((p)[2] << 16) | ((uint32_t)(p)[3] << 24)))

/* ---------------------------------------------------------------- video -- */

static inline uint16_t avg(uint16_t a, uint16_t b)
{
    return (((a & 0x7BDF) + (b & 0x7BDF)) >> 1) | (a & 0x0420);
}

/* the same, keeping the low green bit of the second operand */
static inline uint16_t avg_second(uint16_t a, uint16_t b)
{
    return (((a & 0x7BDF) + (b & 0x7BDF)) >> 1) | (b & 0x0420);
}

/* two pixels at once, as the ARM code does it: the shift carries the low bit of
 * the upper pixel into the top of the lower one, and that is kept */
static inline uint32_t avg_packed(uint32_t a, uint32_t b)
{
    return (((a & 0x7BDF7BDFu) + (b & 0x7BDF7BDFu)) >> 1) | (a & 0x04200420u);
}

static inline uint32_t avg_packed_second(uint32_t a, uint32_t b)
{
    return (((a & 0x7BDF7BDFu) + (b & 0x7BDF7BDFu)) >> 1) | (b & 0x04200420u);
}

static inline uint32_t third(uint32_t first, uint32_t second, int shift)
{
    uint32_t a = (first >> shift) & 31, b = (second >> shift) & 31;

    return (b + 2 * a + 1) / 3;
}

static void palette(uint16_t c0, uint16_t c1, uint16_t pal[4])
{
    pal[0] = c0;
    pal[1] = c1;
    pal[2] = (third(c0, c1, 10) << 10) | (third(c0, c1, 5) << 5) | third(c0, c1, 0);
    pal[3] = (third(c1, c0, 10) << 10) | (third(c1, c0, 5) << 5) | third(c1, c0, 0);
}

int ff_gbamobi_iframe(const uint8_t *frame, int size, uint16_t *fb,
                      int w, int h)
{
    const uint8_t *blk = frame;

    if (w <= 0 || h <= 0 || w % 16 || h % 16)
        return -1;
    if (size < (w / 16) * (h / 16) * 8)
        return -1;

    for (int by = 0; by < h; by += 16) {
        for (int bx = 0; bx < w; bx += 16, blk += 8) {
            uint16_t pal[4];
            uint32_t bits = RL32(blk + 4);

            palette(RL16(blk), RL16(blk + 2), pal);
            for (int sy = 0; sy < 4; sy++) {
                uint16_t *row = fb + (by + sy * 4) * w + bx;

                for (int sx = 0; sx < 16; sx += 4, bits >>= 2)
                    row[sx] = pal[bits & 3];
            }
        }
    }

    /* fill in along every fourth row */
    for (int y = 0; y < h; y += 4) {
        uint16_t *row = fb + y * w;
        int x = 0;

        for (; x + 4 < w; x += 4) {
            uint16_t p0 = row[x], p4 = row[x + 4], p2 = avg(p0, p4);

            row[x + 1] = avg(p0, p2);
            row[x + 2] = p2;
            row[x + 3] = avg_second(p2, p4);
        }
        row[w - 3] = row[w - 2] = row[w - 1] = row[w - 4];
    }

    /* then down the columns, two pixels per step */
    for (int y = 0; y + 4 < h; y += 4) {
        uint16_t *r0 = fb + y * w;

        for (int x = 0; x < w; x += 2) {
            uint32_t p0 = r0[x] | ((uint32_t)r0[x + 1] << 16);
            uint32_t p4 = r0[4 * w + x] | ((uint32_t)r0[4 * w + x + 1] << 16);
            uint32_t p2 = avg_packed(p0, p4);
            uint32_t p1 = avg_packed(p0, p2);
            uint32_t p3 = avg_packed_second(p2, p4);

            r0[w + x]         = p1;
            r0[w + x + 1]     = p1 >> 16;
            r0[2 * w + x]     = p2;
            r0[2 * w + x + 1] = p2 >> 16;
            r0[3 * w + x]     = p3;
            r0[3 * w + x + 1] = p3 >> 16;
        }
    }
    for (int i = 1; i < 4; i++)
        memcpy(fb + (h - 4 + i) * w, fb + (h - 4) * w, w * sizeof(*fb));
    return 0;
}

typedef struct PState {
    const uint8_t *ctrl;     /* block decisions, read 32 bits at a time, MSB first */
    int ctrl_left;
    uint32_t word;
    int nbits;
    const uint8_t *pix;      /* 16 bit pixels */
    int pix_left;
    const uint8_t *mv;       /* motion bytes */
    int mv_left;
    const uint16_t *prev;
    uint16_t *dst;
    int w, h;
} PState;

static int get_bit(PState *s)
{
    int bit;

    if (!s->nbits) {
        if (s->ctrl_left < 4)
            return -1;
        s->word = RL32(s->ctrl);
        s->ctrl += 4;
        s->ctrl_left -= 4;
        s->nbits = 32;
    }
    bit = s->word >> 31;
    s->word <<= 1;
    s->nbits--;
    return bit;
}

static int get_pixel(PState *s)
{
    int v;

    if (s->pix_left < 2)
        return -1;
    v = RL16(s->pix);
    s->pix += 2;
    s->pix_left -= 2;
    return v;
}

static int get_motion(PState *s, int *dx, int *dy)
{
    if (s->mv_left < 1)
        return -1;
    *dx = (s->mv[0] & 15) - 8;
    *dy = (s->mv[0] >> 4) - 8;
    s->mv++;
    s->mv_left--;
    return 0;
}

static inline uint16_t ref_pixel(const PState *s, int x, int y)
{
    x = x < 0 ? 0 : x > s->w - 1 ? s->w - 1 : x;
    y = y < 0 ? 0 : y > s->h - 1 ? s->h - 1 : y;
    return s->prev[y * s->w + x];
}

/* copy the block at (x + dx, y + dy) of the previous frame, plus delta, with the
 * coordinates clamped into the picture */
static void copy_block(PState *s, int x, int y, int w, int h, int dx, int dy,
                       uint16_t delta)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            s->dst[(y + j) * s->w + x + i] =
                (uint16_t)(ref_pixel(s, x + i + dx, y + j + dy) + delta);
}

static int decode_block(PState *s, int x, int y, int w, int h)
{
    int leaf = w * h == 2, b, dx, dy, c;

    if ((b = get_bit(s)) < 0)
        return -1;
    if (!b) {
        if ((b = get_bit(s)) < 0)
            return -1;
        if (!b) {
            copy_block(s, x, y, w, h, 0, 0, 0);
        } else {
            if (get_motion(s, &dx, &dy) < 0)
                return -1;
            copy_block(s, x, y, w, h, dx, dy, 0);
        }
        return 0;
    }

    if (leaf) {
        if ((b = get_bit(s)) < 0)
            return -1;
        if (!b) {                           /* motion and delta */
            if (get_motion(s, &dx, &dy) < 0 || (c = get_pixel(s)) < 0)
                return -1;
            copy_block(s, x, y, w, h, dx, dy, c);
        } else {
            if ((b = get_bit(s)) < 0)
                return -1;
            if (!b) {                       /* fill */
                if ((c = get_pixel(s)) < 0)
                    return -1;
                for (int j = 0; j < h; j++)
                    for (int i = 0; i < w; i++)
                        s->dst[(y + j) * s->w + x + i] = c;
            } else {                        /* two literal pixels */
                int p0 = get_pixel(s), p1 = get_pixel(s);

                if (p0 < 0 || p1 < 0)
                    return -1;
                s->dst[y * s->w + x] = p0;
                if (w == 2)
                    s->dst[y * s->w + x + 1] = p1;
                else
                    s->dst[(y + 1) * s->w + x] = p1;
            }
        }
        return 0;
    }

    if ((b = get_bit(s)) < 0)
        return -1;
    if (!b) {
        if ((b = get_bit(s)) < 0)
            return -1;
        if (!b) {                           /* split into top and bottom */
            if (h < 2 || decode_block(s, x, y, w, h / 2) < 0)
                return -1;
            return decode_block(s, x, y + h / 2, w, h / 2);
        }
        if (w < 2 || decode_block(s, x, y, w / 2, h) < 0)   /* left and right */
            return -1;
        return decode_block(s, x + w / 2, y, w / 2, h);
    }
    if ((b = get_bit(s)) < 0)
        return -1;
    if (!b) {                               /* motion and delta */
        if (get_motion(s, &dx, &dy) < 0 || (c = get_pixel(s)) < 0)
            return -1;
        copy_block(s, x, y, w, h, dx, dy, c);
    } else {                                /* fill */
        if ((c = get_pixel(s)) < 0)
            return -1;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                s->dst[(y + j) * s->w + x + i] = c;
    }
    return 0;
}

int ff_gbamobi_pframe(const uint8_t *frame, int size, const uint16_t *prev,
                      uint16_t *dst, int w, int h)
{
    PState s = { 0 };
    int ctrl_len, pix_len;

    if (w <= 0 || h <= 0 || w % 8 || h % 8 || size < 4)
        return -1;
    ctrl_len = RL16(frame);
    pix_len  = RL16(frame + 2);
    if (size < 4 + ctrl_len + pix_len)
        return -1;
    s.ctrl      = frame + 4;
    s.ctrl_left = ctrl_len;
    s.pix       = frame + 4 + ctrl_len;
    s.pix_left  = pix_len;
    s.mv        = frame + 4 + ctrl_len + pix_len;
    s.mv_left   = size - 4 - ctrl_len - pix_len;
    s.prev = prev;
    s.dst  = dst;
    s.w    = w;
    s.h    = h;

    for (int by = 0; by < h; by += 8)
        for (int bx = 0; bx < w; bx += 8)
            if (decode_block(&s, bx, by, 8, 8) < 0)
                return -1;
    return 0;
}

void ff_gbamobi_deblock(uint16_t *fb, int w, int h)
{
    /* across the vertical edges: the pixel right of each one */
    if (w > 8) {
        for (int y = 0; y < h; y++) {
            uint16_t *row = fb + y * w;

            for (int x = 7; x + 1 < w; x += 8)
                row[x + 1] = avg_second(row[x], row[x + 1]);
        }
    }
    /* and the horizontal ones: the row below each */
    for (int y = 8; y < h; y += 8) {
        const uint16_t *above = fb + (y - 1) * w;
        uint16_t *below = fb + y * w;

        for (int x = 0; x < w; x += 2) {
            uint32_t a = above[x] | ((uint32_t)above[x + 1] << 16);
            uint32_t b = below[x] | ((uint32_t)below[x + 1] << 16);
            uint32_t m = avg_packed_second(a, b);

            below[x]     = m;
            below[x + 1] = m >> 16;
        }
    }
}

/* ---------------------------------------------------------------- audio -- */

static const uint16_t step_table[89] = {
        7,     8,     9,    10,    11,    12,    13,    14,    16,    17,    19,    21,
       23,    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,
       73,    80,    88,    97,   107,   118,   130,   143,   157,   173,   190,   209,
      230,   253,   279,   307,   337,   371,   408,   449,   494,   544,   598,   658,
      724,   796,   876,   963,  1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
     2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
     7132,  7845,  8630,  9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22358, 24633, 27086, 29794, 32767,
};

typedef struct AdpcmState {
    int32_t pred;
    int step;
} AdpcmState;

/* 4 bytes: i16 predictor, u16 step index */
static int adpcm_init(AdpcmState *st, const uint8_t *p)
{
    int step = RL16(p + 2);

    if (step > 88)
        return -1;
    st->pred = (int16_t)RL16(p);
    st->step = step;
    return 0;
}

/* sixteen samples from one word, two bits each, low bits first. The deltas are
 * half a step, one and a half steps and their negatives, each cut to 16 bits;
 * the step goes up one for an odd code and down one for an even one. */
static void adpcm_word(AdpcmState *st, uint32_t word, int8_t *out, int stride)
{
    uint32_t pred = st->pred;
    int step = st->step;

    for (int i = 0; i < 16; i++, word >>= 2) {
        int code = word & 3, half = step_table[step] / 2, whole = step_table[step] + half;
        int16_t delta = code == 0 ? half : code == 1 ? whole : code == 2 ? -half : -whole;

        pred += (uint32_t)(int32_t)delta;
        out[i * stride] = (pred >> 8) & 0xff;
        step = code & 1 ? (step < 88 ? step + 1 : 88) : (step ? step - 1 : 0);
    }
    st->pred = pred;
    st->step = step;
}

int ff_gbamobi_audio_samples(int channels, int codec, const uint8_t *frame,
                             int size)
{
    int64_t n, per, payload, half;

    if (size < 4 || channels < 1 || channels > 2)
        return -1;
    n = RL32(frame);
    payload = size - 4;
    half = payload / 2;

    if (codec == GBAMOBI_AUDIO_ADPCM2) {
        per = (channels == 1 ? n : n >> 1) / 32;
        if (channels == 1 ? payload < 4 + 4 * per : half < 4 + 4 * per)
            return -1;
        return per * 16;
    }
    if (codec == GBAMOBI_AUDIO_PCM16) {
        per = (channels == 1 ? n : n >> 1) / 2;
        if (channels == 1 ? payload < per * 2 : half < per * 2)
            return -1;
        return per;
    }
    return -1;
}

int ff_gbamobi_audio_frame(int channels, int codec, const uint8_t *frame,
                           int size, int8_t *out, int out_cap)
{
    const uint8_t *payload = frame + 4;
    int samples = ff_gbamobi_audio_samples(channels, codec, frame, size);
    int half = (size - 4) / 2;

    if (samples < 0 || (int64_t)samples * channels > out_cap)
        return -1;

    if (codec == GBAMOBI_AUDIO_ADPCM2) {
        AdpcmState st[2];

        for (int c = 0; c < channels; c++)
            if (adpcm_init(&st[c], payload + c * half) < 0)
                return -1;
        for (int i = 0; i < samples / 16; i++)
            for (int c = 0; c < channels; c++)
                adpcm_word(&st[c], RL32(payload + c * half + 4 + 4 * i),
                           out + i * 16 * channels + c, channels);
    } else {
        for (int c = 0; c < channels; c++)
            for (int i = 0; i < samples; i++)
                out[i * channels + c] = (int16_t)RL16(payload + c * half + 2 * i) >> 8;
    }
    return samples * channels;
}
