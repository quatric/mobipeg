/*
 * Caimans 2.2 GBA Video cartridge muxer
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
 * Replaces the movie of a Caimans 2.2 cartridge (the layout caimans22.c
 * reads) and writes the whole cartridge out.
 *
 * The player is in the ROM, and so are the two stream addresses it starts
 * from (0x2710 for the video records, 0x707720 for the audio), so the new
 * movie has to sit at the same two addresses and the video has to end exactly
 * where the audio begins. The cartridge is an input, named with -base_rom.
 *
 * The old movie's frame count stays the new movie's frame count. A shorter
 * clip is followed by empty delta records (nothing redrawn: the last picture
 * stays up) and its audio by silence. The bytes the clip does not use are
 * spread over the records as zero padding at the end of each one's last
 * chunk, the same way the retail records pad a chunk to an even length, so
 * every record is still well formed and the video ends exactly at the audio.
 */

#include "libavutil/avassert.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "avio.h"
#include "mux.h"

#define VIDEO_OFFSET 0x2710
#define AUDIO_OFFSET 0x707720
#define VIDEO_RATE   16
#define AUDIO_RATE   10512
#define HEADER_SIZE  22
#define GAP          8
#define HOLD_SIZE    294

typedef struct Caimans22MuxContext {
    const AVClass *class;
    char *base_rom;
    int video_idx, audio_idx;
    AVPacket **vq; int nvq, cvq;
    AVPacket **aq; int naq, caq;
    uint8_t *rom;
    int64_t rom_size;
    int old_frames;
} Caimans22MuxContext;

static int load_rom(AVFormatContext *s)
{
    Caimans22MuxContext *c = s->priv_data;
    AVIOContext *in;
    int64_t size, pos = VIDEO_OFFSET;
    int ret;

    if (!c->base_rom || !*c->base_rom) {
        av_log(s, AV_LOG_ERROR, "-base_rom is needed: the Caimans 2.2 cartridge "
               "whose movie is replaced\n");
        return AVERROR(EINVAL);
    }
    if ((ret = avio_open2(&in, c->base_rom, AVIO_FLAG_READ,
                          &s->interrupt_callback, NULL)) < 0)
        return ret;
    size = avio_size(in);
    if (size <= AUDIO_OFFSET || size > (1 << 28)) {
        avio_closep(&in);
        return AVERROR(EINVAL);
    }
    c->rom = av_malloc(size);
    if (!c->rom) {
        avio_closep(&in);
        return AVERROR(ENOMEM);
    }
    ret = avio_read(in, c->rom, size);
    avio_closep(&in);
    if (ret != size)
        return AVERROR(EIO);
    c->rom_size = size;

    /* the demuxer's own test of the layout */
    if (c->rom[0xb2] != 0x96 || AV_RL32(c->rom + 0x213c) != 0x08707720 ||
        AV_RL32(c->rom + 0x2154) != 0x08002710) {
        av_log(s, AV_LOG_ERROR, "%s is not a Caimans 2.2 cartridge\n", c->base_rom);
        return AVERROR(EINVAL);
    }
    while (pos + HEADER_SIZE <= AUDIO_OFFSET) {
        const uint8_t *h = c->rom + pos;
        int len;

        if (h[11] != 0x10 && h[11] != 0x11)
            break;
        len = AV_RB24(h + 1);
        if (len < HEADER_SIZE || pos + len > AUDIO_OFFSET)
            return AVERROR_INVALIDDATA;
        c->old_frames++;
        pos += len + GAP;
    }
    if (!c->old_frames || pos != AUDIO_OFFSET) {
        av_log(s, AV_LOG_ERROR, "the cartridge's video records do not end at the audio\n");
        return AVERROR_INVALIDDATA;
    }
    return 0;
}

static int c22_write_header(AVFormatContext *s)
{
    Caimans22MuxContext *c = s->priv_data;
    AVStream *vst = NULL;
    AVRational fps;

    c->video_idx = c->audio_idx = -1;
    for (unsigned i = 0; i < s->nb_streams; i++) {
        AVCodecParameters *p = s->streams[i]->codecpar;

        if (p->codec_id == AV_CODEC_ID_CAIMANS22 && c->video_idx < 0) {
            c->video_idx = i;
            vst = s->streams[i];
        } else if (p->codec_id == AV_CODEC_ID_CAIMANS22_AUDIO && c->audio_idx < 0) {
            c->audio_idx = i;
        } else {
            av_log(s, AV_LOG_ERROR, "one caimans22 video and one caimans22_audio stream\n");
            return AVERROR(EINVAL);
        }
    }
    if (!vst || c->audio_idx < 0) {
        av_log(s, AV_LOG_ERROR, "a Caimans movie has video and audio\n");
        return AVERROR(EINVAL);
    }
    if (vst->codecpar->width != 240 || vst->codecpar->height != 160) {
        av_log(s, AV_LOG_ERROR, "Caimans 2.2 pictures are 240x160\n");
        return AVERROR(EINVAL);
    }
    fps = av_guess_frame_rate(s, vst, NULL);
    if (fps.num != VIDEO_RATE * fps.den) {
        av_log(s, AV_LOG_ERROR, "Caimans 2.2 runs at %d frames per second\n", VIDEO_RATE);
        return AVERROR(EINVAL);
    }
    {
        AVCodecParameters *ap = s->streams[c->audio_idx]->codecpar;

        if (ap->ch_layout.nb_channels != 1 || ap->sample_rate != AUDIO_RATE) {
            av_log(s, AV_LOG_ERROR, "Caimans 2.2 audio is mono at %d Hz\n", AUDIO_RATE);
            return AVERROR(EINVAL);
        }
    }
    return load_rom(s);
}

static int queue_push(AVPacket ***q, int *n, int *cap, const AVPacket *pkt)
{
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 256;
        AVPacket **nq = av_realloc_array(*q, nc, sizeof(**q));

        if (!nq)
            return AVERROR(ENOMEM);
        *q   = nq;
        *cap = nc;
    }
    if (!((*q)[*n] = av_packet_clone(pkt)))
        return AVERROR(ENOMEM);
    (*n)++;
    return 0;
}

static int c22_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    Caimans22MuxContext *c = s->priv_data;

    if (pkt->stream_index == c->video_idx)
        return queue_push(&c->vq, &c->nvq, &c->cvq, pkt);
    if (pkt->stream_index == c->audio_idx)
        return queue_push(&c->aq, &c->naq, &c->caq, pkt);
    return 0;
}

/* a delta record that changes nothing */
static void hold_record(uint8_t *d)
{
    memset(d, 0, HOLD_SIZE);
    d[0] = 1;
    d[1] = 0;
    d[2] = HOLD_SIZE >> 8;
    d[3] = HOLD_SIZE & 0xFF;
    AV_WL16(d + 4, 240);
    AV_WL16(d + 6, 104);
    d[8]  = 1;
    d[11] = 0x11;
    AV_WL16(d + 12, HOLD_SIZE - 10);
    AV_WL16(d + 18, 104);
    AV_WL16(d + 20, 240);
    AV_WL16(d + HEADER_SIZE,           0x2100);
    AV_WL16(d + HEADER_SIZE + 2,       36);
    AV_WL16(d + HEADER_SIZE + 36,      0x2300);
    AV_WL16(d + HEADER_SIZE + 36 + 2,  36);
    AV_WL16(d + HEADER_SIZE + 72,      0x3100);
    AV_WL16(d + HEADER_SIZE + 72 + 2,  200);
}

/* make the record `extra` bytes longer: zeros at the end of its last chunk */
static int grow_record(uint8_t *d, int len, int extra)
{
    int pos = HEADER_SIZE, last = -1;

    while (pos + 4 <= len) {
        const int cl = AV_RL16(d + pos + 2);

        if (cl < 4 || pos + cl > len)
            return AVERROR_INVALIDDATA;
        last = pos;
        pos += cl;
    }
    if (last < 0 || pos != len)
        return AVERROR_INVALIDDATA;
    if (AV_RL16(d + last + 2) + extra > 0xFFFF || len + extra - 10 > 0xFFFF)
        return AVERROR(ENOSPC);
    AV_WL16(d + last + 2, AV_RL16(d + last + 2) + extra);
    AV_WB24(d + 1, len + extra);
    AV_WL16(d + 12, len + extra - 10);
    return 0;
}

static int c22_write_trailer(AVFormatContext *s)
{
    Caimans22MuxContext *c = s->priv_data;
    const int64_t region = AUDIO_OFFSET - VIDEO_OFFSET;
    const int64_t audio_room = c->rom_size - AUDIO_OFFSET;
    int64_t total = 0, audio_len = 0, pos = 0, units;
    uint8_t *video = NULL;
    int nrec = c->old_frames, per, rem, ret = AVERROR(ENOMEM);

    if (!c->nvq || !c->naq) {
        av_log(s, AV_LOG_ERROR, "no video or no audio was written\n");
        return AVERROR(EINVAL);
    }
    if (c->nvq > nrec) {
        av_log(s, AV_LOG_ERROR, "the cartridge holds %d frames (%d s); the clip has %d\n",
               nrec, nrec / VIDEO_RATE, c->nvq);
        return AVERROR(EINVAL);
    }
    for (int i = 0; i < c->nvq; i++) {
        const AVPacket *p = c->vq[i];

        if (p->size < HEADER_SIZE || (p->size & 1) || AV_RB24(p->data + 1) != p->size) {
            av_log(s, AV_LOG_ERROR, "frame %d is not a Caimans record\n", i);
            return AVERROR_INVALIDDATA;
        }
        total += p->size + GAP;
    }
    total += (int64_t)(nrec - c->nvq) * (HOLD_SIZE + GAP);
    if (total > region) {
        av_log(s, AV_LOG_ERROR, "the video needs %"PRId64" bytes but the movie only has "
               "room for %"PRId64"; raise -lambda or shorten the clip\n", total, region);
        return AVERROR(ENOSPC);
    }
    for (int i = 0; i < c->naq; i++)
        audio_len += c->aq[i]->size;
    if (audio_len > audio_room) {
        av_log(s, AV_LOG_ERROR, "the audio needs %"PRId64" bytes but the movie only has "
               "room for %"PRId64"\n", audio_len, audio_room);
        return AVERROR(ENOSPC);
    }

    video = av_mallocz(region);
    if (!video)
        goto end;
    units = (region - total) / 2;
    per   = units / nrec;
    rem   = units % nrec;
    for (int i = 0; i < nrec; i++) {
        const int extra = 2 * (per + (i < rem));
        int len;

        if (i < c->nvq) {
            len = c->vq[i]->size;
            memcpy(video + pos, c->vq[i]->data, len);
        } else {
            len = HOLD_SIZE;
            hold_record(video + pos);
        }
        if (extra && (ret = grow_record(video + pos, len, extra)) < 0) {
            av_log(s, AV_LOG_ERROR, "cannot pad record %d\n", i);
            goto end;
        }
        pos += len + extra + GAP;
    }
    av_assert0(pos == region);

    avio_write(s->pb, c->rom, VIDEO_OFFSET);
    avio_write(s->pb, video, region);
    for (int i = 0; i < c->naq; i++)
        avio_write(s->pb, c->aq[i]->data, c->aq[i]->size);
    for (int64_t i = audio_len; i < audio_room; i += 4096) {
        static const uint8_t zero[4096];

        avio_write(s->pb, zero, FFMIN(4096, audio_room - i));
    }
    av_log(s, AV_LOG_INFO, "%d of %d frames, video %"PRId64" of %"PRId64" bytes "
           "(the rest is padding), audio %"PRId64" of %"PRId64" bytes\n",
           c->nvq, nrec, total, region, audio_len, audio_room);
    ret = 0;
end:
    av_free(video);
    return ret;
}

static void c22_deinit(AVFormatContext *s)
{
    Caimans22MuxContext *c = s->priv_data;

    for (int i = 0; i < c->nvq; i++)
        av_packet_free(&c->vq[i]);
    for (int i = 0; i < c->naq; i++)
        av_packet_free(&c->aq[i]);
    av_freep(&c->vq);
    av_freep(&c->aq);
    av_freep(&c->rom);
}

#define OFFSET(x) offsetof(Caimans22MuxContext, x)
#define ENC AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "base_rom", "Caimans 2.2 cartridge whose movie is replaced",
      OFFSET(base_rom), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, ENC },
    { NULL },
};

static const AVClass c22_muxer_class = {
    .class_name = "caimans22 muxer",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFOutputFormat ff_caimans22_muxer = {
    .p.name         = "caimans22",
    .p.long_name    = NULL_IF_CONFIG_SMALL("Caimans 2.2 GBA Video cartridge, movie replaced"),
    .p.audio_codec  = AV_CODEC_ID_CAIMANS22_AUDIO,
    .p.video_codec  = AV_CODEC_ID_CAIMANS22,
    .p.priv_class   = &c22_muxer_class,
    .priv_data_size = sizeof(Caimans22MuxContext),
    .write_header   = c22_write_header,
    .write_packet   = c22_write_packet,
    .write_trailer  = c22_write_trailer,
    .deinit         = c22_deinit,
    .p.flags        = AVFMT_NOTIMESTAMPS,
};
