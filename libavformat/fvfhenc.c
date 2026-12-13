/*
 * FVDS (Metroid Prime Hunters: First Hunt) muxer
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

/**
 * @file
 * Writes the layout fvfhdec.c reads:
 *
 *   36 byte header: "FVDS", frame count, width, height, frame rate (16.16),
 *   sample rate, total data size, largest frame data size, 0
 *
 *   per frame: 16 byte header (data size, distance to the previous frame
 *   header, distance to the next one, frame index), then in the data size
 *   LE32 video size, video, LE32 audio size, audio (FastAudio blocks of 40
 *   bytes, 256 samples each)
 *
 *   a frame header with a data size of 0 ends the file
 *
 * The demuxer reads the two distances and the index only to skip them, and
 * nothing in the layout says whether they are relative or absolute: they are
 * written as byte distances between frame headers, which has not been checked
 * against a file the First Hunt player accepts.
 *
 * The file has no .fv extension of its own to find it by (FastVideoDS uses
 * it too), so ask for it with -f fvfh.
 */

#include <limits.h>

#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "mux.h"

#define FVFH_HEADER_SIZE   36
#define FVFH_FRAME_HEADER  16
#define FVFH_AUDIO_BLOCK   40
#define FVFH_AUDIO_SAMPLES 256

typedef struct FVFHMuxContext {
    AVPacket *video;            /* the frame waiting for its audio */
    uint8_t *audio;             /* audio blocks not yet written */
    unsigned audio_alloc;
    int audio_size;
    int video_stream;
    int audio_stream;
    int sample_rate;
    uint32_t rate;              /* frames per second, 16.16 fixed point */
    uint32_t frame_count;
    int64_t audio_blocks;       /* audio blocks written */
    uint32_t largest;           /* largest frame data size */
    int64_t last_header;        /* where the previous frame header is, or -1 */
} FVFHMuxContext;

static int fvfh_write_header(AVFormatContext *s)
{
    FVFHMuxContext *c = s->priv_data;
    AVStream *vst = NULL, *ast = NULL;
    AVRational fps;

    c->video_stream = c->audio_stream = -1;
    for (unsigned i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (vst || st->codecpar->codec_id != AV_CODEC_ID_FVFH)
                return AVERROR(EINVAL);
            vst = st;
            c->video_stream = i;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (ast || st->codecpar->codec_id != AV_CODEC_ID_FASTAUDIO)
                return AVERROR(EINVAL);
            ast = st;
            c->audio_stream = i;
        } else {
            return AVERROR(EINVAL);
        }
    }
    if (!vst || vst->codecpar->width <= 0 || vst->codecpar->height <= 0 ||
        ((vst->codecpar->width | vst->codecpar->height) & 7))
        return AVERROR(EINVAL);
    if (!(s->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
        av_log(s, AV_LOG_ERROR, "FVDS output must be seekable\n");
        return AVERROR(EINVAL);
    }
    if (ast) {
        if (ast->codecpar->ch_layout.nb_channels != 1) {
            av_log(s, AV_LOG_ERROR, "FVDS audio is mono\n");
            return AVERROR(EINVAL);
        }
        c->sample_rate = ast->codecpar->sample_rate;
        if (c->sample_rate < 4000 || c->sample_rate > 96000)
            return AVERROR(EINVAL);
    } else {
        c->sample_rate = 32768;
    }

    fps = av_guess_frame_rate(s, vst, NULL);
    if (fps.num <= 0 || fps.den <= 0)
        fps = av_inv_q(vst->time_base);
    if (fps.num <= 0 || fps.den <= 0)
        return AVERROR(EINVAL);
    c->rate = av_rescale(65536, fps.num, fps.den);
    if (!c->rate)
        return AVERROR(EINVAL);

    c->video = av_packet_alloc();
    if (!c->video)
        return AVERROR(ENOMEM);
    c->last_header = -1;

    avio_wl32(s->pb, MKTAG('F', 'V', 'D', 'S'));
    avio_wl32(s->pb, 0);                        /* frames, patched */
    avio_wl32(s->pb, vst->codecpar->width);
    avio_wl32(s->pb, vst->codecpar->height);
    avio_wl32(s->pb, c->rate);
    avio_wl32(s->pb, c->sample_rate);
    avio_wl32(s->pb, 0);                        /* total data size, patched */
    avio_wl32(s->pb, 0);                        /* largest frame data, patched */
    avio_wl32(s->pb, 0);
    return 0;
}

/* Point the previous frame header's "next" distance at pos. */
static void link_previous(AVFormatContext *s, FVFHMuxContext *c, int64_t pos)
{
    int64_t end;

    if (c->last_header < 0)
        return;
    end = avio_tell(s->pb);
    avio_seek(s->pb, c->last_header + 8, SEEK_SET);
    avio_wl32(s->pb, pos - c->last_header);
    avio_seek(s->pb, end, SEEK_SET);
}

static int fvfh_write_record(AVFormatContext *s)
{
    FVFHMuxContext *c = s->priv_data;
    const int video_size = c->video->size;
    /* whole audio blocks up to the end of this video frame, less those written */
    const int64_t due = av_rescale_rnd((int64_t)c->sample_rate * 65536 *
                                       (c->frame_count + 1LL), 1,
                                       (int64_t)c->rate * FVFH_AUDIO_SAMPLES,
                                       AV_ROUND_DOWN) - c->audio_blocks;
    int blocks = FFMIN(FFMAX(due, 0), c->audio_size / FVFH_AUDIO_BLOCK);
    const int audio_size = blocks * FVFH_AUDIO_BLOCK;
    const int64_t data_size = 4LL + video_size + 4 + audio_size;
    int64_t pos = avio_tell(s->pb);

    if (video_size <= 0 || data_size > INT32_MAX || c->frame_count == UINT32_MAX)
        return AVERROR(EINVAL);

    link_previous(s, c, pos);
    avio_wl32(s->pb, data_size);
    avio_wl32(s->pb, c->last_header < 0 ? 0 : pos - c->last_header);
    avio_wl32(s->pb, 0);                        /* next, patched */
    avio_wl32(s->pb, c->frame_count);
    avio_wl32(s->pb, video_size);
    avio_write(s->pb, c->video->data, video_size);
    avio_wl32(s->pb, audio_size);
    if (audio_size > 0)
        avio_write(s->pb, c->audio, audio_size);

    c->audio_size -= audio_size;
    if (c->audio && c->audio_size > 0)
        memmove(c->audio, c->audio + audio_size, c->audio_size);
    c->audio_blocks += blocks;
    c->largest = FFMAX(c->largest, data_size);
    c->last_header = pos;
    c->frame_count++;
    av_packet_unref(c->video);
    return 0;
}

static int fvfh_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    FVFHMuxContext *c = s->priv_data;
    int ret;

    if (pkt->stream_index == c->video_stream) {
        /* a frame is written when the next one comes, by which time the
         * audio that goes with it has */
        if (c->video->size && (ret = fvfh_write_record(s)) < 0)
            return ret;
        return av_packet_ref(c->video, pkt);
    }
    if (pkt->stream_index == c->audio_stream) {
        uint8_t *audio;
        if (pkt->size <= 0 || pkt->size % FVFH_AUDIO_BLOCK ||
            pkt->size > INT_MAX - c->audio_size)
            return AVERROR(EINVAL);
        audio = av_fast_realloc(c->audio, &c->audio_alloc,
                                c->audio_size + pkt->size);
        if (!audio)
            return AVERROR(ENOMEM);
        c->audio = audio;
        memcpy(c->audio + c->audio_size, pkt->data, pkt->size);
        c->audio_size += pkt->size;
        return 0;
    }
    return AVERROR(EINVAL);
}

static int fvfh_write_trailer(AVFormatContext *s)
{
    FVFHMuxContext *c = s->priv_data;
    int64_t pos;
    int ret;

    if (c->video->size && (ret = fvfh_write_record(s)) < 0)
        return ret;

    /* the frame header with no data that ends the file */
    pos = avio_tell(s->pb);
    link_previous(s, c, pos);
    avio_wl32(s->pb, 0);
    avio_wl32(s->pb, c->last_header < 0 ? 0 : pos - c->last_header);
    avio_wl32(s->pb, 0);
    avio_wl32(s->pb, c->frame_count);

    pos = avio_tell(s->pb);
    avio_seek(s->pb, 4, SEEK_SET);
    avio_wl32(s->pb, c->frame_count);
    avio_seek(s->pb, 0x18, SEEK_SET);
    avio_wl32(s->pb, pos - FVFH_HEADER_SIZE - FVFH_FRAME_HEADER);
    avio_wl32(s->pb, c->largest);
    avio_seek(s->pb, pos, SEEK_SET);
    return 0;
}

static void fvfh_deinit(AVFormatContext *s)
{
    FVFHMuxContext *c = s->priv_data;

    av_packet_free(&c->video);
    av_freep(&c->audio);
    c->audio_alloc = c->audio_size = 0;
}

const FFOutputFormat ff_fvfh_muxer = {
    .p.name           = "fvfh",
    .p.long_name      = NULL_IF_CONFIG_SMALL("FVDS (Metroid Prime Hunters: First Hunt)"),
    .p.audio_codec    = AV_CODEC_ID_FASTAUDIO,
    .p.video_codec    = AV_CODEC_ID_FVFH,
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .priv_data_size   = sizeof(FVFHMuxContext),
    .flags_internal   = FF_OFMT_FLAG_MAX_ONE_OF_EACH |
                        FF_OFMT_FLAG_ONLY_DEFAULT_CODECS,
    .write_header     = fvfh_write_header,
    .write_packet     = fvfh_write_packet,
    .write_trailer    = fvfh_write_trailer,
    .deinit           = fvfh_deinit,
};
