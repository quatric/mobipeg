/*
 * Nintendo Pokemon GBA FVMV video and audio decoders
 * Copyright (c) 2026 the FFmpeg developers
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/**
 * @file
 * Native FVMV decoding: bit-exact models of the cartridge player's IWRAM
 * routines from schlarpc/gba-video-re (fvmv_ref.c, fvmv_audio_ref.c). They
 * replace running the cartridge's own ARM code under Unicorn, so FVMV needs
 * no external library.
 */

#include "libavutil/channel_layout.h"
#include "libavutil/common.h"
#include "libavutil/thread.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "fvmv_audio_ref.h"
#include "fvmv_ref.h"

typedef struct FVMVVideoContext {
    fvmv_dec dec;
} FVMVVideoContext;

typedef struct FVMVAudioContext {
    fvmv_audio dec;
} FVMVAudioContext;

static av_cold int fvmv_video_init(AVCodecContext *avctx)
{
    FVMVVideoContext *s = avctx->priv_data;
    int ret;

    if ((ret = ff_set_dimensions(avctx, FVMV_W, FVMV_H)) < 0)
        return ret;
    avctx->pix_fmt = AV_PIX_FMT_BGR555LE;
    ff_fvmv_init(&s->dec);
    return 0;
}

static int fvmv_video_decode(AVCodecContext *avctx, AVFrame *frame,
                             int *got_frame, AVPacket *pkt)
{
    FVMVVideoContext *s = avctx->priv_data;
    const uint8_t *pic;
    int ret;

    if (pkt->size < 8)
        return AVERROR_INVALIDDATA;
    if (ff_fvmv_decode_frame(&s->dec, pkt->data, pkt->size) < 0)
        av_log(avctx, AV_LOG_WARNING, "FVMV frame ran past its data\n");
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    pic = ff_fvmv_last_frame(&s->dec);
    for (int y = 0; y < FVMV_H; y++)
        memcpy(frame->data[0] + y * frame->linesize[0], pic + y * FVMV_W * 2, FVMV_W * 2);
    frame->pict_type = pkt->pts ? AV_PICTURE_TYPE_P : AV_PICTURE_TYPE_I;
    if (!pkt->pts)
        frame->flags |= AV_FRAME_FLAG_KEY;
    *got_frame = 1;
    return pkt->size;
}

static av_cold void fvmv_audio_tables_once(void)
{
    ff_fvmv_audio_tables();
}

static av_cold int fvmv_audio_init(AVCodecContext *avctx)
{
    static AVOnce once = AV_ONCE_INIT;
    FVMVAudioContext *s = avctx->priv_data;

    ff_thread_once(&once, fvmv_audio_tables_once);
    ff_fvmv_audio_init(&s->dec);
    av_channel_layout_uninit(&avctx->ch_layout);
    avctx->ch_layout   = (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
    avctx->sample_fmt  = AV_SAMPLE_FMT_U8;
    avctx->sample_rate = 65536;
    return 0;
}

static int fvmv_audio_decode(AVCodecContext *avctx, AVFrame *frame,
                             int *got_frame, AVPacket *pkt)
{
    FVMVAudioContext *s = avctx->priv_data;
    int blocks = pkt->size / FVMV_ABLOCK_BYTES, ret;

    if (!pkt->size || pkt->size % FVMV_ABLOCK_BYTES)
        return AVERROR_INVALIDDATA;
    frame->nb_samples = blocks * FVMV_AOUT_BYTES;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    for (int b = 0; b < blocks; b++) {
        int32_t syn[FVMV_ABLOCK_SAMPLES];
        int8_t pcm[FVMV_AOUT_BYTES];
        uint8_t *dst = frame->data[0] + b * FVMV_AOUT_BYTES;

        ff_fvmv_audio_synth(&s->dec, pkt->data + b * FVMV_ABLOCK_BYTES, syn);
        ff_fvmv_audio_output(&s->dec, syn, FVMV_ABLOCK_SAMPLES, pcm);
        for (int i = 0; i < FVMV_AOUT_BYTES; i++)
            dst[i] = pcm[i] ^ 0x80;
    }
    *got_frame = 1;
    return pkt->size;
}

const FFCodec ff_fvmv_decoder = {
    .p.name         = "fvmv",
    CODEC_LONG_NAME("Nintendo Pokemon GBA FVMV Video"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_FVMV,
    .priv_data_size = sizeof(FVMVVideoContext),
    .init           = fvmv_video_init,
    FF_CODEC_DECODE_CB(fvmv_video_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_PIXFMTS(AV_PIX_FMT_BGR555LE),
};

const FFCodec ff_fvmv_audio_decoder = {
    .p.name         = "fvmv_audio",
    CODEC_LONG_NAME("Nintendo Pokemon GBA FVMV audio"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_FVMV_AUDIO,
    .priv_data_size = sizeof(FVMVAudioContext),
    .init           = fvmv_audio_init,
    FF_CODEC_DECODE_CB(fvmv_audio_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_U8),
};
