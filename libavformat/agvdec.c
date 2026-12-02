/*
 * AGV1 (EZ-Flash GBA video player) demuxer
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
 * AGV1, the stream format of the GBA Video Studio and EZ-Flash players of
 * https://gbavideo.github.io (AgvHeaderFixed in player_sd.c): ten LE32
 * words - "AGV1", frames, vblanks per frame, audio rate, audio bytes per
 * vblank, audio offset, keyframe interval, 15 s and 30 s seek steps in
 * frames, Timer 0 reload - then one LE32 offset per frame (bit 31 marks a
 * keyframe), padded to 16 bytes, the frames, and signed 8-bit mono PCM at
 * the audio offset. The player runs at seek15 / 15 frames a second (60 /
 * vblanks per frame for short seek steps) and paces the video by the audio.
 * Offsets are from the start of the file, or from the header when a stream
 * is built into a .gba ROM (at 0x2000 or 0x10000) and the first offset says
 * so, as the player decides it. In an .aga audio file every frame points at
 * one cover picture.
 */

#include "libavutil/channel_layout.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavcodec/agv.h"

#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define AGV_MAGIC      MKTAG('A', 'G', 'V', '1')
#define AGV_HDR        40
#define AUDIO_CHUNK    4096

typedef struct AGVDemuxContext {
    uint32_t *offsets;
    uint32_t *ends;        /* where each frame ends: .aga frames share one picture */
    uint32_t nb_frames, audio_off, audio_size, audio_rate;
    uint32_t frame;
    int64_t  audio_pos;    /* bytes of audio sent */
    AVRational fps;
} AGVDemuxContext;

static const int64_t header_pos[] = { 0, 0x2000, 0x10000 };

static int header_ok(const uint8_t *p)
{
    uint32_t frames = AV_RL32(p + 4), vpf = AV_RL32(p + 8), rate = AV_RL32(p + 12);
    return AV_RL32(p) == AGV_MAGIC && frames && frames < 2000000 &&
           vpf && vpf < 60 && rate >= 1000 && rate <= 65536;
}

static int agv_probe(const AVProbeData *p)
{
    for (int i = 0; i < FF_ARRAY_ELEMS(header_pos); i++)
        if (p->buf_size >= header_pos[i] + AGV_HDR && header_ok(p->buf + header_pos[i]))
            return i ? AVPROBE_SCORE_MAX / 2 : AVPROBE_SCORE_MAX;
    return 0;
}

static int agv_read_header(AVFormatContext *s)
{
    AGVDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t h[AGV_HDR];
    int64_t base = -1, size = avio_size(pb);
    AVStream *vst, *ast;
    uint32_t vpf, seek15, fps, rel_first;

    for (int i = 0; i < FF_ARRAY_ELEMS(header_pos) && base < 0; i++)
        if (avio_seek(pb, header_pos[i], SEEK_SET) >= 0 &&
            avio_read(pb, h, AGV_HDR) == AGV_HDR && header_ok(h))
            base = header_pos[i];
    if (base < 0)
        return AVERROR_INVALIDDATA;

    c->nb_frames  = AV_RL32(h + 4);
    vpf           = AV_RL32(h + 8);
    c->audio_rate = AV_RL32(h + 12);
    c->audio_off  = AV_RL32(h + 20);
    seek15        = AV_RL32(h + 28);
    c->offsets = av_malloc_array(c->nb_frames + 1, sizeof(*c->offsets));
    if (!c->offsets)
        return AVERROR(ENOMEM);
    for (uint32_t i = 0; i < c->nb_frames; i++)
        c->offsets[i] = avio_rl32(pb);
    if (avio_feof(pb))
        return AVERROR_INVALIDDATA;
    c->offsets[c->nb_frames] = c->audio_off;
    rel_first = (AGV_HDR + c->nb_frames * 4 + 15) & ~15;
    if (base > 0 && (c->offsets[0] & 0x7FFFFFFF) <= rel_first + 32)
        for (uint32_t i = 0; i <= c->nb_frames; i++)
            c->offsets[i] += base;
    c->audio_off = c->offsets[c->nb_frames];
    c->ends = av_malloc_array(c->nb_frames + 1, sizeof(*c->ends));
    if (!c->ends)
        return AVERROR(ENOMEM);
    c->ends[c->nb_frames] = c->audio_off;
    for (int64_t i = c->nb_frames - 1; i >= 0; i--) {
        uint32_t a = c->offsets[i] & 0x7FFFFFFF, b = c->offsets[i + 1] & 0x7FFFFFFF;
        c->ends[i] = b == a ? c->ends[i + 1] : b;
        b = c->ends[i];
        if (b < a || b - a < AGV_MODE_BYTES || (size > 0 && b > size))
            return AVERROR_INVALIDDATA;
    }

    fps = seek15 >= 75 ? seek15 / 15 : 60 / vpf;
    c->fps = av_make_q(fps ? fps : 20, 1);
    /* the writer pads the audio with 4 KiB and a marker; play what the video spans */
    c->audio_size = av_rescale(c->nb_frames, c->audio_rate * (int64_t)c->fps.den, c->fps.num);
    if (size > 0)
        c->audio_size = FFMIN(c->audio_size, FFMAX(size - c->audio_off, 0));

    vst = avformat_new_stream(s, NULL);
    ast = avformat_new_stream(s, NULL);
    if (!vst || !ast)
        return AVERROR(ENOMEM);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_AGV;
    vst->codecpar->width      = AGV_WIDTH;
    vst->codecpar->height     = AGV_HEIGHT;
    vst->avg_frame_rate = vst->r_frame_rate = c->fps;
    vst->duration   = c->nb_frames;
    avpriv_set_pts_info(vst, 64, c->fps.den, c->fps.num);
    for (uint32_t i = 0; i < c->nb_frames; i++)
        if (c->offsets[i] >> 31)
            av_add_index_entry(vst, c->offsets[i] & 0x7FFFFFFF, i, 0, 0, AVINDEX_KEYFRAME);

    ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
    ast->codecpar->codec_id    = AV_CODEC_ID_PCM_S8;
    ast->codecpar->sample_rate = c->audio_rate;
    ast->codecpar->ch_layout   = (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
    ast->codecpar->bits_per_coded_sample = 8;
    ast->duration = c->audio_size;
    avpriv_set_pts_info(ast, 64, 1, c->audio_rate);
    return 0;
}

static int agv_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    AGVDemuxContext *c = s->priv_data;
    int64_t audio_ts = c->audio_pos;
    int64_t video_ts = av_rescale(c->frame, c->audio_rate * (int64_t)c->fps.den, c->fps.num);
    int ret;

    if (c->frame < c->nb_frames && (video_ts <= audio_ts || c->audio_pos >= c->audio_size)) {
        uint32_t off = c->offsets[c->frame] & 0x7FFFFFFF;
        uint32_t end = c->ends[c->frame];
        if (avio_seek(s->pb, off, SEEK_SET) < 0)
            return AVERROR(EIO);
        if ((ret = av_get_packet(s->pb, pkt, end - off)) < 0)
            return ret;
        if (c->offsets[c->frame] >> 31)
            pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = c->frame++;
        pkt->duration = 1;
        return 0;
    }
    if (c->audio_pos < c->audio_size) {
        int n = FFMIN(AUDIO_CHUNK, c->audio_size - c->audio_pos);
        if (avio_seek(s->pb, c->audio_off + c->audio_pos, SEEK_SET) < 0)
            return AVERROR(EIO);
        if ((ret = av_get_packet(s->pb, pkt, n)) < 0)
            return ret;
        pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->stream_index = 1;
        pkt->pts = pkt->dts = c->audio_pos;
        pkt->duration = ret;
        c->audio_pos += ret;
        return 0;
    }
    return AVERROR_EOF;
}

static int agv_read_seek(AVFormatContext *s, int stream_index, int64_t ts, int flags)
{
    AGVDemuxContext *c = s->priv_data;
    AVStream *vst = s->streams[0];
    int idx;

    if (stream_index == 1)
        ts = av_rescale(ts, c->fps.num, c->audio_rate * (int64_t)c->fps.den);
    idx = av_index_search_timestamp(vst, ts, flags | AVSEEK_FLAG_BACKWARD);
    if (idx < 0)
        return -1;
    c->frame = ffstream(vst)->index_entries[idx].timestamp;
    c->audio_pos = av_rescale(c->frame, c->audio_rate * (int64_t)c->fps.den, c->fps.num);
    return 0;
}

static int agv_read_close(AVFormatContext *s)
{
    AGVDemuxContext *c = s->priv_data;
    av_freep(&c->offsets);
    av_freep(&c->ends);
    return 0;
}

const FFInputFormat ff_agv_demuxer = {
    .p.name         = "agv",
    .p.long_name    = NULL_IF_CONFIG_SMALL("AGV1 (EZ-Flash GBA video player)"),
    .p.extensions   = "agv,gv3,aga",
    .priv_data_size = sizeof(AGVDemuxContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_probe     = agv_probe,
    .read_header    = agv_read_header,
    .read_packet    = agv_read_packet,
    .read_seek      = agv_read_seek,
    .read_close     = agv_read_close,
};
