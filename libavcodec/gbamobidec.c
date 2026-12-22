/*
 * ActImagine Mobiclip GBA v1 video and audio decoders
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
 *
 * Ported from the "mobiclip" Rust crate by JidouGhost-TL (MIT OR Apache-2.0).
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
 * Decoders for the early ActImagine Mobiclip streams of GBA games (see
 * gbamobi.c for the codec). A video packet is the container's frame type byte
 * followed by the frame; an audio packet is one audio frame as stored, and the
 * audio codec id of the container header is the extradata (little endian u32).
 */

#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "gbamobi.h"

typedef struct GbaMobiVideoContext {
    uint16_t *ref, *cur;
    int have_ref;
} GbaMobiVideoContext;

typedef struct GbaMobiAudioContext {
    int codec;
    int8_t *buf;
    unsigned buf_size;
} GbaMobiAudioContext;

static av_cold int gbamobi_video_init(AVCodecContext *avctx)
{
    GbaMobiVideoContext *s = avctx->priv_data;

    if (avctx->width <= 0 || avctx->height <= 0 ||
        avctx->width % 8 || avctx->height % 8)
        return AVERROR_INVALIDDATA;
    avctx->pix_fmt = AV_PIX_FMT_BGR555LE;
    s->ref = av_calloc((size_t)avctx->width * avctx->height, sizeof(*s->ref));
    s->cur = av_calloc((size_t)avctx->width * avctx->height, sizeof(*s->cur));
    if (!s->ref || !s->cur)
        return AVERROR(ENOMEM);
    return 0;
}

static av_cold int gbamobi_video_close(AVCodecContext *avctx)
{
    GbaMobiVideoContext *s = avctx->priv_data;

    av_freep(&s->ref);
    av_freep(&s->cur);
    return 0;
}

static int gbamobi_video_decode(AVCodecContext *avctx, AVFrame *frame,
                                int *got_frame, AVPacket *pkt)
{
    GbaMobiVideoContext *s = avctx->priv_data;
    const int w = avctx->width, h = avctx->height;
    int type, ret;

    if (pkt->size < 1)
        return AVERROR_INVALIDDATA;
    type = pkt->data[0];

    switch (type) {
    case GBAMOBI_FRAME_I:
        ret = ff_gbamobi_iframe(pkt->data + 1, pkt->size - 1, s->cur, w, h);
        break;
    case GBAMOBI_FRAME_P:
    case GBAMOBI_FRAME_P_DEBLOCK:
        if (!s->have_ref) {
            av_log(avctx, AV_LOG_ERROR, "Inter frame without a reference\n");
            return AVERROR_INVALIDDATA;
        }
        ret = ff_gbamobi_pframe(pkt->data + 1, pkt->size - 1, s->ref, s->cur, w, h);
        if (ret >= 0 && type == GBAMOBI_FRAME_P_DEBLOCK)
            ff_gbamobi_deblock(s->cur, w, h);
        break;
    default:
        av_log(avctx, AV_LOG_ERROR, "Unknown frame type %d\n", type);
        return AVERROR_INVALIDDATA;
    }
    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Damaged frame\n");
        return AVERROR_INVALIDDATA;
    }

    FFSWAP(uint16_t *, s->ref, s->cur);
    s->have_ref = 1;

    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            AV_WL16(frame->data[0] + y * frame->linesize[0] + 2 * x, s->ref[y * w + x]);

    frame->pict_type = type == GBAMOBI_FRAME_I ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_P;
    if (type == GBAMOBI_FRAME_I)
        frame->flags |= AV_FRAME_FLAG_KEY;
    *got_frame = 1;
    return pkt->size;
}

static av_cold int gbamobi_audio_init(AVCodecContext *avctx)
{
    GbaMobiAudioContext *s = avctx->priv_data;

    if (avctx->extradata_size < 4)
        return AVERROR_INVALIDDATA;
    s->codec = AV_RL32(avctx->extradata);
    if (s->codec != GBAMOBI_AUDIO_PCM16 && s->codec != GBAMOBI_AUDIO_ADPCM2) {
        av_log(avctx, AV_LOG_ERROR, "Audio codec %d is not supported\n", s->codec);
        return AVERROR_PATCHWELCOME;
    }
    if (avctx->ch_layout.nb_channels < 1 || avctx->ch_layout.nb_channels > 2)
        return AVERROR_INVALIDDATA;
    avctx->sample_fmt = AV_SAMPLE_FMT_U8;
    return 0;
}

static av_cold int gbamobi_audio_close(AVCodecContext *avctx)
{
    GbaMobiAudioContext *s = avctx->priv_data;

    av_freep(&s->buf);
    s->buf_size = 0;
    return 0;
}

static int gbamobi_audio_decode(AVCodecContext *avctx, AVFrame *frame,
                                int *got_frame, AVPacket *pkt)
{
    GbaMobiAudioContext *s = avctx->priv_data;
    const int ch = avctx->ch_layout.nb_channels;
    int samples, ret;

    samples = ff_gbamobi_audio_samples(ch, s->codec, pkt->data, pkt->size);
    if (samples < 0)
        return AVERROR_INVALIDDATA;
    if (!samples)
        return pkt->size;

    /* 4 values per input byte at most, whichever codec */
    av_fast_malloc(&s->buf, &s->buf_size, (size_t)pkt->size * 4 + 64);
    if (!s->buf)
        return AVERROR(ENOMEM);
    ret = ff_gbamobi_audio_frame(ch, s->codec, pkt->data, pkt->size, s->buf,
                                 s->buf_size);
    if (ret < 0)
        return AVERROR_INVALIDDATA;

    frame->nb_samples = samples;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    /* signed to unsigned 8 bit */
    for (int i = 0; i < samples * ch; i++)
        frame->data[0][i] = s->buf[i] ^ 0x80;
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_gbamobi_decoder = {
    .p.name         = "gbamobi",
    CODEC_LONG_NAME("ActImagine Mobiclip GBA v1 Video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_GBAMOBI,
    .priv_data_size = sizeof(GbaMobiVideoContext),
    .init           = gbamobi_video_init,
    .close          = gbamobi_video_close,
    FF_CODEC_DECODE_CB(gbamobi_video_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    CODEC_PIXFMTS(AV_PIX_FMT_BGR555LE),
};

const FFCodec ff_gbamobi_audio_decoder = {
    .p.name         = "gbamobi_audio",
    CODEC_LONG_NAME("ActImagine Mobiclip GBA v1 audio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_GBAMOBI_AUDIO,
    .priv_data_size = sizeof(GbaMobiAudioContext),
    .init           = gbamobi_audio_init,
    .close          = gbamobi_audio_close,
    FF_CODEC_DECODE_CB(gbamobi_audio_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_U8),
};
