/*
 * ADS-era (Majesco) GBA Video decoder
 * Copyright (c) 2026 the FFmpeg developers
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
 * Video half of the ADS-era GBA Video stack, the in-house codec Majesco used
 * before the GCC-era carts moved to ActImagine VX.
 *
 * A packet is one chunk: an 8-byte header, an LZMA-compressed codebook and an
 * LZMA-compressed plane of block indices covering several frames.
 *
 * A codebook always holds 256 entries and is planar *across* entries, not
 * within one: all 256 entries' luma first, then all their Cb, then all their
 * Cr. Chroma is subsampled 4:1 horizontally, with either one sample per block
 * row or a single sample for the whole block depending on the stream's mode
 * (see setup_geometry).
 *
 * Both the luma region and the chroma region are delta-coded: each is a
 * running sum modulo 256, which the ROM undoes in StreamBase::UnPredictLuminance
 * and StreamBase::UnPredictChrominance. The two chroma components are summed as
 * one contiguous run, Cb flowing into Cr.
 *
 * Frames are then intra: a frame is a plain lookup of absolute pixels out of
 * that codebook, with no temporal prediction at all.
 *
 * The colour transform is exact, taken from the IWRAM converter at 0x030004f8:
 *     R = clip(Y + 2*Cr)   G = clip(Y - Cr - Cb/2)   B = clip(Y + 2*Cb)
 * with signed chroma.
 */

#include "libavutil/imgutils.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "adslzma.h"
#include "majesco.h"

#define FRAME_W    240          /* the GBA's screen; every stream is this wide */
#define NB_ENTRIES 256

typedef struct ADSVideoContext {
    int blk_w, blk_h;
    int grid_w, grid_h;
    int chroma_rows;            /* chroma samples per block, per component */
    int luma_region;            /* bytes of luma in the codebook */

    uint8_t *luma;              /* expanded planes, one byte per sample */
    int8_t  *cb, *cr;

    uint8_t *codebook;
    int codebook_size;

    uint8_t *index;             /* block indices for the whole chunk */
    int index_size;

    int inflate;                /* Hydrogen carts compress with Inflate */
    int nb_frames;              /* frames carried by the current chunk */
    int next_frame;             /* how many of them we have emitted */
    int64_t chunk_pts;          /* timestamp of the chunk's first frame */
} ADSVideoContext;

static av_cold int ads_video_init(AVCodecContext *avctx)
{
    ADSVideoContext *s = avctx->priv_data;

    avctx->pix_fmt = AV_PIX_FMT_RGB24;
    /* The demuxer says which compressor the cart uses: the Dragon Ball GT
     * lineage is LZMA, the Hydrogen one (Dora) is Inflate. */
    s->inflate = avctx->extradata_size >= 1 && avctx->extradata[0];
    return 0;
}

/** Decompress one blob, whichever compressor this cart uses. */
static int decode_blob(ADSVideoContext *s, const uint8_t *src, int src_size,
                       uint8_t **dst, int *dst_size)
{
    uint32_t out_size;
    uint8_t *out;
    int ret;

    if (!s->inflate)
        return ff_ads_lzma_decode_blob(src, src_size, dst, dst_size);

    if (src_size < 8)
        return AVERROR_INVALIDDATA;
    out_size = ff_majesco_get_output_size(src, src_size);
    /* Retail Dora streams carry up to 1100 frames in one chunk. Their valid
     * expanded index planes reach 4,664,000 bytes, just over the old arbitrary
     * 4 MB guard. Eight MB still bounds hostile allocations comfortably. */
    if (!out_size || out_size > (1 << 23))
        return AVERROR_INVALIDDATA;

    out = av_malloc(out_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!out)
        return AVERROR(ENOMEM);

    ret = ff_majesco_inflate(src, src_size, out, out_size);
    if (ret < 0) {
        av_free(out);
        return ret;
    }
    *dst      = out;
    *dst_size = out_size;
    return ret;
}

static av_cold int ads_video_close(AVCodecContext *avctx)
{
    ADSVideoContext *s = avctx->priv_data;

    av_freep(&s->luma);
    av_freep(&s->cb);
    av_freep(&s->cr);
    av_freep(&s->codebook);
    av_freep(&s->index);
    return 0;
}

/* ROM 0xea70 in the Hydrogen build, and the same switch in every IWRAM
 * routine that walks pixels: the mode nibble picks the block size. */
static const uint8_t block_dims[8][2] = {
    { 4, 4 }, { 4, 4 }, { 4, 3 }, { 4, 3 },
    { 3, 3 }, { 3, 3 }, { 4, 2 }, { 4, 2 },
};

/* The switch inside StreamBase::UnPredictChrominance: how many Cb (and Cr)
 * samples an entry carries. Even modes keep one for the whole block; the odd
 * ones keep one per block row, except mode 5, which keeps two for a 3x3
 * block rather than three. */
static const uint8_t chroma_dims[8] = { 1, 4, 1, 3, 1, 2, 1, 2 };

/* Mode 5 is the one mode with fewer chroma samples than block rows: two for a
 * 3x3 block. Which rows share a sample is not in the notes on the routine, so
 * this is read off the output. Indexing by row, as the other modes do, reads
 * the next entry's chroma for the last row (and past the Cb region for entry
 * 255) and stripes every third row. Of the layouts that keep both samples,
 * rows 0 and 1 sharing the first lines chroma jumps up with luma edges best on
 * every mode 5 movie tried (Cartoon Network, Nicktoons, Proud Family, TMNT). */
static const uint8_t mode5_chroma_row[3] = { 0, 0, 1 };

/**
 * Block geometry comes from the mode nibble in the chunk header; the grid is
 * always 60 blocks wide, so the height follows from the index plane's size.
 */
static int setup_geometry(AVCodecContext *avctx, int per_frame, int mode)
{
    ADSVideoContext *s = avctx->priv_data;
    int blk_w = block_dims[mode][0], blk_h = block_dims[mode][1];
    int grid_w = FRAME_W / blk_w, grid_h;

    if (per_frame <= 0 || per_frame % grid_w)
        return AVERROR_INVALIDDATA;

    grid_h = per_frame / grid_w;

    if (s->grid_w == grid_w && s->grid_h == grid_h && s->luma)
        return 0;

    s->blk_w  = blk_w;
    s->blk_h  = blk_h;
    s->grid_w = grid_w;
    s->grid_h = grid_h;

    av_freep(&s->luma);
    av_freep(&s->cb);
    av_freep(&s->cr);

    s->luma = av_calloc(grid_w * blk_w, grid_h * blk_h);
    s->cb   = av_calloc(grid_w, grid_h * blk_h);
    s->cr   = av_calloc(grid_w, grid_h * blk_h);
    if (!s->luma || !s->cb || !s->cr)
        return AVERROR(ENOMEM);

    return ff_set_dimensions(avctx, grid_w * blk_w, grid_h * blk_h);
}

/** Running sum modulo 256, the inverse of the encoder's byte-wise delta. */
static void undelta(uint8_t *p, int len)
{
    unsigned acc = 0;

    for (int i = 0; i < len; i++)
        p[i] = acc = (acc + p[i]) & 0xff;
}

static int decode_chunk(AVCodecContext *avctx, const AVPacket *avpkt)
{
    ADSVideoContext *s = avctx->priv_data;
    const uint8_t *buf = avpkt->data;
    int nb_frames, size_a, size_b, ret, per_frame;

    /* Do not leave a partially parsed chunk live after an error. The receive
     * API may be called again after returning invalid data; stale frame counts
     * would otherwise make it expand a freed or missing index buffer. */
    s->nb_frames = s->next_frame = 0;

    if (avpkt->size < 8)
        return AVERROR_INVALIDDATA;

    nb_frames = AV_RL32(buf) >> 16;
    size_a    = (AV_RL32(buf + 4) & 0x1FFF) * 4;
    size_b    = (AV_RL32(buf + 4) >> 13)    * 4;

    if (!nb_frames || !size_a || !size_b ||
        8 + (int64_t)size_a + size_b > avpkt->size)
        return AVERROR_INVALIDDATA;

    av_freep(&s->codebook);
    av_freep(&s->index);

    ret = decode_blob(s, buf + 8, size_a, &s->codebook, &s->codebook_size);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "could not decompress video codebook: %s\n",
               av_err2str(ret));
        return ret;
    }

    ret = decode_blob(s, buf + 8 + size_a, size_b, &s->index, &s->index_size);
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "could not decompress video index: %s\n",
               av_err2str(ret));
        return ret;
    }

    if (s->index_size % nb_frames) {
        av_log(avctx, AV_LOG_ERROR,
               "video index size %d is not divisible by %d frames\n",
               s->index_size, nb_frames);
        return AVERROR_INVALIDDATA;
    }
    per_frame = s->index_size / nb_frames;
    ret = setup_geometry(avctx, per_frame, AV_RL32(buf) & 7);
    if (ret < 0)
        return ret;

    /* How much chroma an entry carries is per-mode, see chroma_dims. */
    s->luma_region = NB_ENTRIES * s->blk_w * s->blk_h;
    s->chroma_rows = chroma_dims[AV_RL32(buf) & 7];

    if (s->codebook_size < s->luma_region + 2 * NB_ENTRIES * s->chroma_rows) {
        av_log(avctx, AV_LOG_ERROR,
               "codebook holds %d bytes, which is not a %dx%d codebook\n",
               s->codebook_size, s->blk_w, s->blk_h);
        return AVERROR_INVALIDDATA;
    }

    /* Undo the delta coding: luma is one run, Cb and Cr together are another
     * (StreamBase::UnPredictLuminance / UnPredictChrominance). */
    undelta(s->codebook, s->luma_region);
    undelta(s->codebook + s->luma_region, 2 * NB_ENTRIES * s->chroma_rows);

    s->nb_frames  = nb_frames;
    s->next_frame = 0;
    s->chunk_pts  = avpkt->pts;

    return 0;
}

/**
 * Expand one frame out of the codebook. Frames are intra: once the codebook
 * has been un-delta'd its entries are absolute pixels, so a frame is a plain
 * lookup with no dependency on the frame before it.
 */
static void expand_frame(ADSVideoContext *s, const uint8_t *idx)
{
    const int bw = s->blk_w, bh = s->blk_h, cr = s->chroma_rows;
    const int width = s->grid_w * bw;
    const uint8_t *cb_base = s->codebook + s->luma_region;
    const uint8_t *cr_base = cb_base + NB_ENTRIES * cr;

    for (int by = 0; by < s->grid_h; by++) {
        for (int bx = 0; bx < s->grid_w; bx++) {
            unsigned e = idx[by * s->grid_w + bx];
            const uint8_t *l = s->codebook + e * bw * bh;

            for (int j = 0; j < bh; j++) {
                int row = (by * bh + j) * width + bx * bw;
                int c   = (by * bh + j) * s->grid_w + bx;
                int k   = e * cr + (cr == 1  ? 0 :
                                    cr < bh ? mode5_chroma_row[j] : j);

                for (int i = 0; i < bw; i++)
                    s->luma[row + i] = l[j * bw + i];

                s->cb[c] = (int8_t)cb_base[k];
                s->cr[c] = (int8_t)cr_base[k];
            }
        }
    }
}

static int emit_frame(AVCodecContext *avctx, AVFrame *frame)
{
    ADSVideoContext *s = avctx->priv_data;
    int ret;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;

    for (int y = 0; y < avctx->height; y++) {
        uint8_t *dst = frame->data[0] + y * frame->linesize[0];

        for (int x = 0; x < avctx->width; x++) {
            int luma = s->luma[y * avctx->width + x];
            int cb   = s->cb[y * s->grid_w + x / s->blk_w];
            int cr   = s->cr[y * s->grid_w + x / s->blk_w];

            *dst++ = av_clip_uint8(luma + 2 * cr);
            *dst++ = av_clip_uint8(luma - cr - (cb >> 1));
            *dst++ = av_clip_uint8(luma + 2 * cb);
        }
    }

    frame->pict_type = AV_PICTURE_TYPE_I;
    frame->flags    |= AV_FRAME_FLAG_KEY;
    return 0;
}

static int ads_video_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    ADSVideoContext *s = avctx->priv_data;
    int ret, per_frame;

    while (s->next_frame >= s->nb_frames) {
        AVPacket *avpkt = av_packet_alloc();

        if (!avpkt)
            return AVERROR(ENOMEM);
        ret = ff_decode_get_packet(avctx, avpkt);
        if (ret >= 0)
            ret = decode_chunk(avctx, avpkt);
        av_packet_free(&avpkt);
        if (ret < 0)
            return ret;
    }

    per_frame = s->index_size / s->nb_frames;
    expand_frame(s, s->index + s->next_frame * per_frame);

    ret = emit_frame(avctx, frame);
    if (ret < 0)
        return ret;

    /* A chunk carries several frames but only one timestamp, so space them
     * out here; otherwise every frame in a chunk shares a pts. */
    if (s->chunk_pts != AV_NOPTS_VALUE)
        frame->pts = s->chunk_pts + s->next_frame;
    frame->duration = 1;
    s->next_frame++;

    return 0;
}

static void ads_video_flush(AVCodecContext *avctx)
{
    ADSVideoContext *s = avctx->priv_data;

    s->nb_frames = s->next_frame = 0;
}

const FFCodec ff_ads_gba_decoder = {
    .p.name         = "ads_gba",
    CODEC_LONG_NAME("ADS-era GBA Video (Majesco)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_ADS_GBA,
    .priv_data_size = sizeof(ADSVideoContext),
    .init           = ads_video_init,
    .close          = ads_video_close,
    FF_CODEC_RECEIVE_FRAME_CB(ads_video_receive_frame),
    .flush          = ads_video_flush,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
};
