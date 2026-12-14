/*
 * MobiClip "vid3" video decoder (Symbian ringtone clips, MOR3 files)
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
 * MobiClip vid3 video.
 *
 * This is the video codec of the Symbian MobiClip players for the clip types
 * vid2 and vid3 (it is not the DS/Wii MobiClip bitstream decoded by
 * mobiclip.c).  A picture is 16 bit RGB555, predicted from the previous
 * picture, and is coded as a quad-tree-like split of 8x8 blocks:
 *
 * Every picture starts with two LE32 sizes, A and B, followed by three
 * streams:
 *   - A bytes of motion vectors (one byte per vector: low nibble is dx + 8,
 *     high nibble is dy + 8, so a vector reaches 8 pixels either way);
 *   - B bytes of 16 bit colours (and the 2 bit selector words of palette
 *     blocks);
 *   - the rest is a stream of LE32 words read most significant bit first,
 *     which carries the block modes.  The first bit of the stream is not
 *     used.
 *
 * A block of w x h pixels (8x8, 8x4, 4x8, 4x4, 8x2, 2x8, ... down to 2x1 and
 * 1x2) is read as a bit string:
 *
 *   00      copy the block from the same place of the previous picture
 *   01      copy from the place the next motion vector byte points to
 *   10 [s]  split into two halves, each of them a block of its own.  s is
 *           only present when the block can be split both ways: 0 stacks
 *           the halves (top, bottom), 1 puts them side by side
 *   11 ...  the rest depends on the size of the block:
 *             blocks that have a palette mode (8x8, 8x4, 4x8, 4x4):
 *               1   motion vector copy plus a colour difference
 *               01  palette block(s)
 *               00  flat colour
 *             other blocks with more than two pixels:
 *               0   motion vector copy plus a colour difference
 *               1   flat colour
 *   for blocks of two pixels (2x1, 1x2) the first bit after the 1 picks
 *   10  the same plus a colour difference, 110 a flat colour and 111 two
 *   raw pixels.
 *
 * The colour difference is added to two pixels at once as a 32 bit word, so
 * a carry out of the first pixel disturbs the second one.  Flat colour
 * blocks of at least 2x2 pixels also blend the pixel row above and the pixel
 * column to the left of the block into the new colour, again with some
 * arithmetic on pixel pairs that spills into the unused top bit of the first
 * pixel; all of it is reproduced here because later pictures are predicted
 * from these values.
 *
 * Pictures are kept in buffers 240 pixels wide (the player's own stride), so
 * that blocks that look at pixels left of the picture see the right end of
 * the row above, and a margin of zero pixels is kept above and below.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

#define V3_STRIDE 240
#define V3_MARGIN 16 /* rows above and below the picture */

#define MASK_A 0x7bdf7bdfU /* every bit of a pixel pair but the lowest of R and G */
#define MASK_B 0x04200420U /* the lowest bit of R and G of a pixel pair */

typedef struct MocVid3Context {
    uint16_t *buf[2];       ///< picture buffers, margin included
    int       cur;          ///< index of the buffer the last picture is in
    size_t    buf_size;     ///< in uint16_t

    /* per picture state */
    uint16_t *old, *new;    ///< pixel (0,0) of the previous and the new picture
    const uint8_t *vec, *vec_end;
    const uint8_t *pix, *pix_end;
    const uint8_t *bits, *bits_end;
    uint32_t sr;            ///< bit shift register, refilled from bits
    int err;
} MocVid3Context;

static av_cold int mocvid3_init(AVCodecContext *avctx)
{
    MocVid3Context *c = avctx->priv_data;

    if (avctx->width  <= 0 || avctx->width  > V3_STRIDE || (avctx->width  & 7) ||
        avctx->height <= 0 || avctx->height > 2048     || (avctx->height & 7)) {
        av_log(avctx, AV_LOG_ERROR, "unsupported picture size %dx%d\n",
               avctx->width, avctx->height);
        return AVERROR_INVALIDDATA;
    }
    avctx->pix_fmt = AV_PIX_FMT_RGB555LE;

    c->buf_size = (size_t)V3_STRIDE * (avctx->height + 2 * V3_MARGIN);
    for (int i = 0; i < 2; i++) {
        c->buf[i] = av_calloc(c->buf_size, sizeof(uint16_t));
        if (!c->buf[i])
            return AVERROR(ENOMEM);
    }
    return 0;
}

static av_cold int mocvid3_close(AVCodecContext *avctx)
{
    MocVid3Context *c = avctx->priv_data;

    av_freep(&c->buf[0]);
    av_freep(&c->buf[1]);
    return 0;
}

static int get_bit_v3(MocVid3Context *c)
{
    uint32_t bit = c->sr >> 31;

    c->sr <<= 1;
    if (!c->sr) {                   /* only the end marker was left */
        uint32_t w;

        if (c->bits_end - c->bits < 4) {
            c->err = 1;
            return 0;
        }
        w       = AV_RL32(c->bits);
        c->bits += 4;
        c->sr   = (w << 1) | 1;
        bit     = w >> 31;
    }
    return bit;
}

static int get_vec(MocVid3Context *c)
{
    int b;

    if (c->vec == c->vec_end) {
        c->err = 1;
        return 0;
    }
    b = *c->vec++;
    return ((b >> 4) - 8) * V3_STRIDE + (b & 15) - 8;
}

static unsigned get_pix(MocVid3Context *c)
{
    unsigned v;

    if (c->pix_end - c->pix < 2) {
        c->err = 1;
        return 0;
    }
    v = AV_RL16(c->pix);
    c->pix += 2;
    return v;
}

static void copy_block(MocVid3Context *c, ptrdiff_t dst, ptrdiff_t src, int w, int h)
{
    for (int y = 0; y < h; y++)
        memcpy(c->new + dst + y * V3_STRIDE, c->old + src + y * V3_STRIDE,
               w * sizeof(uint16_t));
}

static uint32_t rd_pair(const uint16_t *p)
{
    return p[0] | (uint32_t)p[1] << 16;
}

static void wr_pair(uint16_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 16;
}

/* motion vector copy and a colour difference added to every pixel */
static void copy_add_block(MocVid3Context *c, ptrdiff_t dst, int w, int h)
{
    ptrdiff_t src = dst + get_vec(c);
    unsigned dc   = get_pix(c);
    uint32_t dc2  = dc | dc << 16;

    for (int y = 0; y < h; y++) {
        const uint16_t *s = c->old + src + y * V3_STRIDE;
        uint16_t *d       = c->new + dst + y * V3_STRIDE;

        if (w == 1)
            d[0] = s[0] + dc;
        else
            for (int x = 0; x < w; x += 2)
                wr_pair(d + x, rd_pair(s + x) + dc2);
    }
}

/*
 * One new colour at pixel `mid` is the average of the colour `col` and the
 * pixel `before`; `before` and `after` become 3:1 and 1:3 mixes.  The two
 * bits that the average drops come from col or from the old pixel, turn and
 * turn about.
 */
static void blend3(uint16_t *p, ptrdiff_t before, ptrdiff_t mid, ptrdiff_t after,
                   uint32_t col2, int even)
{
    uint32_t c_a = col2 & MASK_A, c_b = col2 & MASK_B;
    uint32_t n   = p[before];
    uint32_t n_a = n & MASK_A, n_b = n & MASK_B;
    uint32_t dm  = even ? n_b : c_b;
    uint32_t dout = even ? c_b : n_b;
    uint32_t x0  = dm | (c_a + n_a) >> 1;
    uint32_t t   = x0 & MASK_A;

    p[mid]    = x0;
    p[before] = dout | (t + n_a) >> 1;
    p[after]  = dout | (t + c_a) >> 1;
}

static void flat_block(MocVid3Context *c, ptrdiff_t dst, int w, int h)
{
    unsigned col = get_pix(c);
    uint16_t *p  = c->new;

    if (w < 2 || h < 2) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                p[dst + y * V3_STRIDE + x] = col;
        return;
    }
    for (int y = 2; y < h; y++)
        for (int x = 2; x < w; x++)
            p[dst + y * V3_STRIDE + x] = col;

    for (int x = 0; x < w; x++)
        blend3(p, dst - V3_STRIDE + x, dst + x, dst + V3_STRIDE + x,
               col | col << 16, !(x & 1));
    for (int y = 0; y < h; y++) {
        ptrdiff_t q = dst + y * V3_STRIDE;

        blend3(p, q - 1, q, q + 1, col | col << 16, !(y & 1));
    }
}

/* two colours, two more in between, and a 2 bit selector per pixel of 4x4 */
static void palette_block(MocVid3Context *c, uint16_t pal[4])
{
    unsigned c0 = get_pix(c), c1 = get_pix(c);
    unsigned p2 = 0, p3 = 0;

    for (int sh = 10; sh >= 0; sh -= 5) {
        unsigned a = (c0 >> sh) & 31, b = (c1 >> sh) & 31;

        p2 = p2 << 5 | (b + 2 * a + 1) / 3;
        p3 = p3 << 5 | (a + 2 * b + 1) / 3;
    }
    pal[0] = c0;
    pal[1] = c1;
    pal[2] = p2;
    pal[3] = p3;
}

static void palette4_block(MocVid3Context *c, ptrdiff_t dst)
{
    uint16_t pal[4];
    uint32_t sel;

    palette_block(c, pal);
    sel  = get_pix(c);
    sel |= get_pix(c) << 16;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            c->new[dst + y * V3_STRIDE + x] = pal[(sel >> (2 * (4 * y + x))) & 3];
}

/* a 4x4 grid of colours placed on the odd rows and columns of an 8x8 block,
 * the pixels in between are averages */
static void palette8_block(MocVid3Context *c, ptrdiff_t dst)
{
    uint16_t pal[4], *p = c->new;
    uint32_t sel;
    int k = 0;

    palette_block(c, pal);
    sel  = get_pix(c);
    sel |= get_pix(c) << 16;
    for (int y = 1; y < 8; y += 2) {
        ptrdiff_t q = dst + y * V3_STRIDE;
        uint32_t prev = p[q - 1] & MASK_A;

        for (int j = 0; j < 4; j++) {
            unsigned s = pal[(sel >> (2 * k++)) & 3];
            uint32_t m = s & MASK_A;

            p[q + 2 * j + 1] = s;
            p[q + 2 * j]     = (s & MASK_B) | (prev + m) >> 1;
            prev = m;
        }
    }
    for (int j = 0; j < 4; j++) {
        ptrdiff_t q = dst + 2 * j;
        uint32_t w[5];

        for (int i = 0; i < 5; i++)         /* rows 7, 5, 3, 1, -1 */
            w[i] = rd_pair(p + q + (7 - 2 * i) * V3_STRIDE);
        for (int i = 0; i < 4; i++)         /* rows 6, 4, 2, 0 */
            wr_pair(p + q + (6 - 2 * i) * V3_STRIDE,
                    (w[i] & MASK_B) | ((w[i] & MASK_A) + (w[i + 1] & MASK_A)) >> 1);
    }
}

static void block(MocVid3Context *c, ptrdiff_t dst, int w, int h)
{
    int has_palette = (w == 8 || w == 4) && (h == 8 || h == 4) && w * h >= 16;

    if (c->err)
        return;
    if (!get_bit_v3(c)) {
        copy_block(c, dst, get_bit_v3(c) ? dst + get_vec(c) : dst, w, h);
        return;
    }
    if (w * h == 2) {
        if (!get_bit_v3(c)) {
            copy_add_block(c, dst, w, h);
        } else if (!get_bit_v3(c)) {
            flat_block(c, dst, w, h);
        } else {
            unsigned a = get_pix(c), b = get_pix(c);

            c->new[dst] = a;
            c->new[dst + (w == 2 ? 1 : V3_STRIDE)] = b;
        }
        return;
    }
    if (!get_bit_v3(c)) {
        int side = w > 1 && h > 1 ? get_bit_v3(c) : w > 1;

        if (side) {
            block(c, dst, w / 2, h);
            block(c, dst + w / 2, w / 2, h);
        } else {
            block(c, dst, w, h / 2);
            block(c, dst + (h / 2) * V3_STRIDE, w, h / 2);
        }
        return;
    }
    if (has_palette) {
        if (get_bit_v3(c)) {
            copy_add_block(c, dst, w, h);
        } else if (get_bit_v3(c)) {
            if (w == 8 && h == 8) {
                if (get_bit_v3(c)) {
                    palette8_block(c, dst);
                } else {
                    palette4_block(c, dst);
                    palette4_block(c, dst + 4);
                    palette4_block(c, dst + 4 * V3_STRIDE);
                    palette4_block(c, dst + 4 * V3_STRIDE + 4);
                }
            } else {
                palette4_block(c, dst);
                if (w == 8)
                    palette4_block(c, dst + 4);
                else if (h == 8)
                    palette4_block(c, dst + 4 * V3_STRIDE);
            }
        } else {
            flat_block(c, dst, w, h);
        }
    } else if (!get_bit_v3(c)) {
        copy_add_block(c, dst, w, h);
    } else {
        flat_block(c, dst, w, h);
    }
}

static int mocvid3_decode(AVCodecContext *avctx, AVFrame *frame,
                          int *got_frame, AVPacket *pkt)
{
    MocVid3Context *c = avctx->priv_data;
    unsigned vec_size, pix_size;
    int ret;

    if (pkt->size < 8)
        return AVERROR_INVALIDDATA;
    vec_size = AV_RL32(pkt->data);
    pix_size = AV_RL32(pkt->data + 4);
    if (vec_size > pkt->size - 8 || pix_size > pkt->size - 8 - vec_size)
        return AVERROR_INVALIDDATA;

    c->vec      = pkt->data + 8;
    c->vec_end  = c->vec + vec_size;
    c->pix      = c->vec_end;
    c->pix_end  = c->pix + pix_size;
    c->bits     = c->pix_end;
    c->bits_end = pkt->data + pkt->size;
    c->bits_end -= (c->bits_end - c->bits) & 3;
    c->sr       = 0x80000000;
    c->err      = 0;

    if (pkt->flags & AV_PKT_FLAG_KEY) {
        memset(c->buf[0], 0, c->buf_size * sizeof(uint16_t));
        memset(c->buf[1], 0, c->buf_size * sizeof(uint16_t));
    }
    c->old = c->buf[c->cur]     + V3_MARGIN * V3_STRIDE;
    c->new = c->buf[c->cur ^ 1] + V3_MARGIN * V3_STRIDE;

    get_bit_v3(c);                  /* the first bit is not used */
    for (int by = 0; by < avctx->height / 8 && !c->err; by++)
        for (int bx = 0; bx < avctx->width / 8 && !c->err; bx++)
            block(c, by * 8 * V3_STRIDE + bx * 8, 8, 8);
    if (c->err)
        return AVERROR_INVALIDDATA;
    c->cur ^= 1;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < avctx->height; y++) {
        const uint16_t *s = c->new + y * V3_STRIDE;
        uint8_t *d        = frame->data[0] + y * frame->linesize[0];

        for (int x = 0; x < avctx->width; x++)
            AV_WL16(d + 2 * x, s[x] & 0x7fff);
    }
    frame->pict_type = (pkt->flags & AV_PKT_FLAG_KEY) ? AV_PICTURE_TYPE_I
                                                      : AV_PICTURE_TYPE_P;
    if (pkt->flags & AV_PKT_FLAG_KEY)
        frame->flags |= AV_FRAME_FLAG_KEY;
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_mocvid3_decoder = {
    .p.name         = "mocvid3",
    CODEC_LONG_NAME("MobiClip vid3 (Symbian)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_MOCVID3,
    .priv_data_size = sizeof(MocVid3Context),
    .init           = mocvid3_init,
    .close          = mocvid3_close,
    FF_CODEC_DECODE_CB(mocvid3_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_RGB555LE),
};
