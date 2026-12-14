/*
 * GbaVideo Game Boy Advance cartridge demuxer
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
 * Lesser General Public License as published by the Free Software
 * Foundation; either version 2.1 of the License, or (at your option)
 * any later version.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * Demuxer for the .gba ROMs written by soaresden/GbaVideo (the layout was
 * read from its sources; nothing is copied).
 *
 * The player is followed, on a 256 byte boundary, by a "GBAV" container:
 * u16 version (1), u16 count, count u32 offsets of "VID1" videos. A video has
 * a 64 byte header (see below), a table of key pictures with the audio
 * decoder state at each, a table of picture offsets, the pictures and the
 * audio. Time is counted in VBlanks (59.7275 Hz).
 *
 * The audio is one IMA ADPCM stream, low nibble first, started from a zero
 * state, that is only restartable at key pictures, where the file keeps the
 * state. So audio packets are one key interval long, each with the stored
 * state put in front as the 4 byte block header the vid2gba_audio decoder
 * reads, and the last one is padded and trimmed with skip samples.
 *
 * The title banner (8 sprites of tiles) is not exposed.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define GBAV_HEADER      64
#define GBAV_MAX_VIDEOS  256
#define GBAV_CYCLES      280896
#define GBAV_CLOCK       16777216
#define GBAV_SCAN_LIMIT  (1 << 20)
#define GBAV_MAX_FRAMES  (1 << 22)
#define GBAV_MAX_BLOCK   (1 << 20)    /* audio bytes in one packet */

typedef struct GBAVContext {
    const AVClass *class;
    int      video;                 /* option: which video */

    int64_t  base, vid;             /* container, video in the file */
    int64_t  size;
    unsigned nframes, vpf, w, h, spv, ki, nkeys;
    int64_t  ftab, ktab, audio_off, audio_bytes, vend;
    int      has_audio;
    unsigned vi, ai, ablocks, ablock_bytes, ablock_samples;
    int64_t  total_samples;
    int      video_idx, audio_idx;
} GBAVContext;

static int gbav_find(const uint8_t *d, int len, int64_t *base)
{
    for (int64_t off = 0; off + 8 <= len; off += 256) {
        unsigned count;

        if (memcmp(d + off, "GBAV", 4) || AV_RL16(d + off + 4) != 1)
            continue;
        count = AV_RL16(d + off + 6);
        if (count < 1 || count > GBAV_MAX_VIDEOS)
            continue;
        /* the player carries the string too: the first video has to be there */
        if (off + 8 + 4 <= len) {
            int64_t v = off + AV_RL32(d + off + 8);

            if (v + 4 <= len && memcmp(d + v, "VID1", 4))
                continue;
        }
        *base = off;
        return 0;
    }
    return -1;
}

static int gbav_probe(const AVProbeData *p)
{
    int64_t base;

    return gbav_find(p->buf, p->buf_size, &base) == 0 ? AVPROBE_SCORE_MAX : 0;
}

static int gbav_read_header(AVFormatContext *s)
{
    GBAVContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t h[GBAV_HEADER], *head;
    unsigned count;
    int64_t avail, next;
    int len, ret;
    AVStream *vst, *ast;

    m->size = avio_size(pb);
    if (m->size < 0x200)
        return AVERROR_INVALIDDATA;
    avail = FFMIN(m->size, GBAV_SCAN_LIMIT);
    head  = av_malloc(avail);
    if (!head)
        return AVERROR(ENOMEM);
    avio_seek(pb, 0, SEEK_SET);
    len = avio_read(pb, head, avail);
    ret = len > 0 ? gbav_find(head, len, &m->base) : -1;
    av_free(head);
    if (ret < 0)
        return AVERROR_INVALIDDATA;

    avio_seek(pb, m->base + 6, SEEK_SET);
    count = avio_rl16(pb);
    if ((unsigned)m->video >= count) {
        av_log(s, AV_LOG_ERROR, "No video %d (%u in the cartridge)\n", m->video, count);
        return AVERROR(EINVAL);
    }
    avio_seek(pb, m->base + 8 + 4 * (int64_t)m->video, SEEK_SET);
    m->vid = m->base + avio_rl32(pb);
    next   = m->size;
    if ((unsigned)m->video + 1 < count)
        next = m->base + avio_rl32(pb);
    if (m->vid < m->base || m->vid + GBAV_HEADER > m->size ||
        avio_seek(pb, m->vid, SEEK_SET) < 0 ||
        avio_read(pb, h, GBAV_HEADER) != GBAV_HEADER || memcmp(h, "VID1", 4))
        return AVERROR_INVALIDDATA;
    m->vend = (next > m->vid && next <= m->size) ? next : m->size;

    m->w         = AV_RL16(h + 4);
    m->h         = AV_RL16(h + 6);
    m->vpf       = h[8];
    m->has_audio = h[9] & 1;
    m->spv       = AV_RL16(h + 10);
    m->ki        = AV_RL16(h + 14);
    m->nframes   = AV_RL32(h + 16);
    m->nkeys     = AV_RL32(h + 20);
    m->ftab      = AV_RL32(h + 24);
    m->ktab      = AV_RL32(h + 28);
    m->audio_off   = AV_RL32(h + 32);
    m->audio_bytes = AV_RL32(h + 36);

    if (m->w < 4 || m->w > 160 || m->h < 4 || m->h > 128 || m->w & 3 || m->h & 3 ||
        !m->vpf || !m->nframes || m->nframes > GBAV_MAX_FRAMES ||
        m->ftab + 4 * (int64_t)m->nframes > m->vend - m->vid ||
        m->ktab + 8 * (int64_t)m->nkeys > m->vend - m->vid)
        return AVERROR_INVALIDDATA;

    vst = avformat_new_stream(s, NULL);
    if (!vst)
        return AVERROR(ENOMEM);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_GBAV;
    vst->codecpar->width      = m->w;
    vst->codecpar->height     = m->h;
    vst->codecpar->format     = AV_PIX_FMT_BGR555LE;
    avpriv_set_pts_info(vst, 64, (int64_t)GBAV_CYCLES * m->vpf, GBAV_CLOCK);
    vst->avg_frame_rate = (AVRational){ GBAV_CLOCK, GBAV_CYCLES * m->vpf };
    vst->duration       = m->nframes;
    {
        int pa = (int16_t)AV_RL16(h + 40), pd = (int16_t)AV_RL16(h + 42);

        /* the affine background maps a picture pixel to 256/pa by 256/pd
         * screen pixels */
        if (pa > 0 && pd > 0 && pa != pd)
            vst->sample_aspect_ratio = vst->codecpar->sample_aspect_ratio =
                (AVRational){ pd, pa };
    }
    m->video_idx = vst->index;
    m->audio_idx = -1;

    if (m->has_audio && m->spv && m->spv <= 608 && !(m->spv & 1) && m->ki &&
        m->nkeys == (m->nframes + m->ki - 1) / m->ki &&
        (int64_t)m->ki * m->vpf * m->spv / 2 + 4 <= GBAV_MAX_BLOCK) {
        int ok = 1;

        m->total_samples  = (int64_t)m->nframes * m->vpf * m->spv;
        m->ablock_samples = m->ki * m->vpf * m->spv;
        m->ablock_bytes   = 4 + m->ablock_samples / 2;
        m->ablocks        = m->nkeys;
        if (m->audio_off + (m->total_samples + 1) / 2 > m->vend - m->vid ||
            m->audio_bytes < (m->total_samples + 1) / 2)
            ok = 0;
        /* key pictures have to be on a regular grid and carry a legal state */
        avio_seek(pb, m->vid + m->ktab, SEEK_SET);
        for (unsigned i = 0; ok && i < m->nkeys; i++) {
            unsigned frame = avio_rl32(pb);

            avio_rl16(pb);
            if (avio_r8(pb) > 88 || avio_r8(pb) || frame != i * m->ki || avio_feof(pb))
                ok = 0;
        }
        if (ok) {
            ast = avformat_new_stream(s, NULL);
            if (!ast)
                return AVERROR(ENOMEM);
            ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
            ast->codecpar->codec_id    = AV_CODEC_ID_VID2GBA_AUDIO;
            ast->codecpar->sample_rate = av_rescale((int64_t)m->spv, GBAV_CLOCK, GBAV_CYCLES);
            ast->codecpar->block_align = m->ablock_bytes;
            av_channel_layout_default(&ast->codecpar->ch_layout, 1);
            avpriv_set_pts_info(ast, 64, 1, ast->codecpar->sample_rate);
            ast->duration = m->total_samples;
            m->audio_idx  = ast->index;
        } else {
            av_log(s, AV_LOG_WARNING, "Audio tables are not usable, audio ignored\n");
        }
    }
    return 0;
}

static int gbav_read_audio(AVFormatContext *s, AVPacket *pkt)
{
    GBAVContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    const int64_t first = (int64_t)m->ai * m->ablock_samples;
    const int64_t n     = FFMIN(m->ablock_samples, m->total_samples - first);
    const int nbytes    = (n + 1) / 2;
    uint8_t st[8];
    int ret;

    if (avio_seek(pb, m->vid + m->ktab + 8 * (int64_t)m->ai + 4, SEEK_SET) < 0 ||
        avio_read(pb, st, 4) != 4)
        return AVERROR_INVALIDDATA;
    if ((ret = av_new_packet(pkt, m->ablock_bytes)) < 0)
        return ret;
    memset(pkt->data, 0, pkt->size);
    AV_WL16(pkt->data, AV_RL16(st));
    pkt->data[2] = st[2];
    /* every block starts on a byte: a key interval has an even sample count */
    if (avio_seek(pb, m->vid + m->audio_off + first / 2, SEEK_SET) < 0 ||
        avio_read(pb, pkt->data + 4, nbytes) != nbytes)
        return AVERROR_INVALIDDATA;
    pkt->stream_index = m->audio_idx;
    pkt->pts = pkt->dts = first;
    pkt->duration = n;
    pkt->flags   |= AV_PKT_FLAG_KEY;
    pkt->pos      = m->vid + m->audio_off + first / 2;
    if (n < m->ablock_samples) {
        uint8_t *sd = av_packet_new_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, 10);

        if (!sd)
            return AVERROR(ENOMEM);
        AV_WL32(sd + 4, m->ablock_samples - n);
    }
    m->ai++;
    return 0;
}

static int gbav_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    GBAVContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t fo, fe;
    uint8_t t[8];
    int ret, size;

    /* audio first when its start is not after the next picture */
    if (m->audio_idx >= 0 && m->ai < m->ablocks &&
        (m->vi >= m->nframes || (int64_t)m->ai * m->ki <= m->vi))
        return gbav_read_audio(s, pkt);
    if (m->vi >= m->nframes)
        return AVERROR_EOF;

    if (avio_seek(pb, m->vid + m->ftab + 4 * (int64_t)m->vi, SEEK_SET) < 0 ||
        avio_read(pb, t, m->vi + 1 < m->nframes ? 8 : 4) < 0)
        return AVERROR_INVALIDDATA;
    fo = AV_RL32(t);
    if (m->vi + 1 < m->nframes)
        fe = AV_RL32(t + 4);
    else if (m->has_audio && m->audio_off > fo)
        fe = m->audio_off;
    else
        fe = m->vend - m->vid;
    if (fo < m->ftab || fe <= fo || fe > m->vend - m->vid || fe - fo > (1 << 20))
        return AVERROR_INVALIDDATA;
    size = fe - fo;

    if (avio_seek(pb, m->vid + fo, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    if ((ret = av_get_packet(pb, pkt, size)) != size)
        return ret < 0 ? ret : AVERROR_INVALIDDATA;
    pkt->stream_index = m->video_idx;
    pkt->pts = pkt->dts = m->vi;
    pkt->duration = 1;
    pkt->pos      = m->vid + fo;
    /* the first record of each interval replaces both codebooks */
    if (pkt->size >= 2 && (AV_RL16(pkt->data) & 3) == 3)
        pkt->flags |= AV_PKT_FLAG_KEY;
    m->vi++;
    return 0;
}

#define OFFSET(x) offsetof(GBAVContext, x)
static const AVOption gbav_options[] = {
    { "video", "index of the video to demux", OFFSET(video), AV_OPT_TYPE_INT,
      { .i64 = 0 }, 0, GBAV_MAX_VIDEOS - 1, AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass gbav_class = {
    .class_name = "GbaVideo cartridge demuxer",
    .item_name  = av_default_item_name,
    .option     = gbav_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_gbav_demuxer = {
    .p.name         = "gbav",
    .p.long_name    = NULL_IF_CONFIG_SMALL("GbaVideo Game Boy Advance video cartridge"),
    .p.extensions   = "gba",
    .p.priv_class   = &gbav_class,
    .priv_data_size = sizeof(GBAVContext),
    .read_probe     = gbav_probe,
    .read_header    = gbav_read_header,
    .read_packet    = gbav_read_packet,
};
