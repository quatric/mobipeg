/*
 * AGV1 (EZ-Flash GBA video player) muxer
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
 * AGV1 writer (layout in agvdec.c), laid out as the GBA Video Studio of
 * https://gbavideo.github.io writes it (write_agv1_container() in
 * agv_batch_encode.py). The frame table comes first, so everything is held
 * until the trailer.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavcodec/agv.h"

#include "avformat.h"
#include "avio_internal.h"
#include "internal.h"
#include "mux.h"

#define AGV_HDR 40
#define DEFAULT_AUDIO_RATE 21024    /* the Studio's rate: Timer 0 = 0xFCE2 */

typedef struct AGVMuxContext {
    AVIOContext *video, *audio;
    uint32_t *offsets;          /* frame start in the video buffer, bit 31 = key */
    unsigned nb_frames, cap;
    int audio_rate, fps;
    unsigned kf_int;            /* spacing of the first two keyframes */
} AGVMuxContext;

static int agv_init(AVFormatContext *s)
{
    AGVMuxContext *c = s->priv_data;
    AVStream *vst = NULL;
    int ret;

    for (int i = 0; i < s->nb_streams; i++) {
        AVCodecParameters *par = s->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO && !vst && par->codec_id == AV_CODEC_ID_AGV) {
            vst = s->streams[i];
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO && !c->audio_rate &&
                   par->codec_id == AV_CODEC_ID_PCM_S8 && par->ch_layout.nb_channels == 1) {
            c->audio_rate = par->sample_rate;
        } else {
            av_log(s, AV_LOG_ERROR, "AGV1 holds one agv video stream and one "
                   "mono pcm_s8 audio stream (stream %d is neither)\n", i);
            return AVERROR(EINVAL);
        }
    }
    if (!vst) {
        av_log(s, AV_LOG_ERROR, "AGV1 needs an agv video stream\n");
        return AVERROR(EINVAL);
    }
    c->fps = vst->avg_frame_rate.num > 0 ? lrint(av_q2d(vst->avg_frame_rate))
                                         : lrint(1 / av_q2d(vst->time_base));
    if (c->fps < 5 || c->fps > 60) {
        av_log(s, AV_LOG_ERROR, "AGV1 plays at a whole frame rate of 5-60 (set -r)\n");
        return AVERROR(EINVAL);
    }
    if (!c->audio_rate)
        c->audio_rate = DEFAULT_AUDIO_RATE;
    if ((ret = avio_open_dyn_buf(&c->video)) < 0 ||
        (ret = avio_open_dyn_buf(&c->audio)) < 0)
        return ret;
    return 0;
}

static int agv_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    AGVMuxContext *c = s->priv_data;
    int key = !!(pkt->flags & AV_PKT_FLAG_KEY);

    if (s->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        avio_write(c->audio, pkt->data, pkt->size);
        return 0;
    }
    if (c->nb_frames >= c->cap) {
        unsigned cap = c->cap ? c->cap * 2 : 1024;
        uint32_t *o = av_realloc_array(c->offsets, cap, sizeof(*o));
        if (!o)
            return AVERROR(ENOMEM);
        c->offsets = o;
        c->cap = cap;
    }
    if (!c->nb_frames && !key) {
        av_log(s, AV_LOG_ERROR, "AGV1 must start on a keyframe\n");
        return AVERROR(EINVAL);
    }
    if (key && c->nb_frames && !c->kf_int)
        c->kf_int = c->nb_frames;
    c->offsets[c->nb_frames++] = avio_tell(c->video) | (uint32_t)key << 31;
    avio_write(c->video, pkt->data, pkt->size);
    return 0;
}

static int agv_write_trailer(AVFormatContext *s)
{
    AGVMuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t *video = NULL, *audio = NULL;
    int vsize = avio_get_dyn_buf(c->video, &video);
    int asize = avio_get_dyn_buf(c->audio, &audio);
    unsigned n = c->nb_frames;
    uint32_t hdr = FFALIGN(AGV_HDR + 4 * n, 16), audio_off, need;
    unsigned kf_int = c->kf_int ? c->kf_int : FFMAX(n, 1);

    if (!n)
        return AVERROR(EINVAL);
    for (unsigned i = 0; i < n; i++)
        if (!!(c->offsets[i] >> 31) != !(i % kf_int)) {
            av_log(s, AV_LOG_WARNING, "keyframes are not every %u frames; "
                   "the player seeks to multiples of that (set -g)\n", kf_int);
            break;
        }
    audio_off = FFALIGN(hdr + vsize, 16);
    need = FFALIGN((uint32_t)((n * (int64_t)c->audio_rate + c->fps - 1) / c->fps) + 4096, 16);

    avio_wl32(pb, MKTAG('A', 'G', 'V', '1'));
    avio_wl32(pb, n);
    avio_wl32(pb, FFMAX(1, lrint(60.0 / c->fps)));
    avio_wl32(pb, c->audio_rate);
    avio_wl32(pb, FFMAX(32, lrint(c->audio_rate / 60.0)));
    avio_wl32(pb, audio_off);
    avio_wl32(pb, kf_int);
    avio_wl32(pb, 15 * c->fps);
    avio_wl32(pb, 30 * c->fps);
    avio_wl32(pb, (65536 - lrint(16777216.0 / c->audio_rate)) & 0xFFFF);
    for (unsigned i = 0; i < n; i++)
        avio_wl32(pb, c->offsets[i] + hdr);
    ffio_fill(pb, 0, hdr - (AGV_HDR + 4 * n));
    avio_write(pb, video, vsize);
    ffio_fill(pb, 0, audio_off - hdr - vsize);
    avio_write(pb, audio, FFMIN(asize, need));
    ffio_fill(pb, 0, need - FFMIN(asize, need) - 16);
    avio_write(pb, "ARV45OK!", 8);   /* the Studio's end marker, 16 bytes from the end */
    ffio_fill(pb, 0, 8);
    return 0;
}

static void agv_deinit(AVFormatContext *s)
{
    AGVMuxContext *c = s->priv_data;
    ffio_free_dyn_buf(&c->video);
    ffio_free_dyn_buf(&c->audio);
    av_freep(&c->offsets);
}

const FFOutputFormat ff_agv_muxer = {
    .p.name         = "agv",
    .p.long_name    = NULL_IF_CONFIG_SMALL("AGV1 (EZ-Flash GBA video player)"),
    .p.extensions   = "agv",
    .p.video_codec  = AV_CODEC_ID_AGV,
    .p.audio_codec  = AV_CODEC_ID_PCM_S8,
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .priv_data_size = sizeof(AGVMuxContext),
    .init           = agv_init,
    .write_packet   = agv_write_packet,
    .write_trailer  = agv_write_trailer,
    .deinit         = agv_deinit,
    .flags_internal = FF_OFMT_FLAG_MAX_ONE_OF_EACH,
};
