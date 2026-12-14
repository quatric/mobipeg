/*
 * vid2gba cartridge demuxer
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
 * Demuxer for the .gba ROMs written by vid2gba
 * (https://github.com/BrandonKowalski/vid2gba, MIT), and for the bare
 * "VID2GBA\0" container inside them.
 *
 * The player in the ROM carries a "VGBAPTR\0" marker followed by the ROM
 * address of the container; the container is a 160 byte header, a table of
 * videos, and the data. Offsets inside it are relative to its start. Video
 * frames are records of unknown length (the decoder walks them), audio is
 * IMA ADPCM in 1028 byte blocks. The cart's splash, menu and subtitles are
 * not exposed.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define V2G_MAGIC          "VID2GBA\0"
#define V2G_MARKER         "VGBAPTR\0"
#define V2G_VERSION        4
#define V2G_HEADER_SIZE    160
#define V2G_VIDEO_ENTRY    64
#define V2G_ROM_BASE       0x08000000u
#define V2G_PAGE_W         240
#define V2G_PAGE_H         160
#define V2G_AUDIO_SAMPLES  2048
#define V2G_AUDIO_BLOCK    (4 + V2G_AUDIO_SAMPLES / 2)
#define V2G_MAX_RECORD     32768
#define V2G_MAX_FRAMES     (1 << 22)

typedef struct V2GContext {
    const AVClass *class;
    int      video;                 /* option: which video of the cart */

    int64_t  base;                  /* container offset in the file */
    int64_t  size;
    unsigned nframes, fps, rate, audio_samples, nblocks, total_blocks;
    int64_t  audio_off;
    uint32_t *foff;

    unsigned vi, ai;
    int      video_idx, audio_idx;
    uint8_t  buf[V2G_MAX_RECORD];
} V2GContext;

/* Finds the container in a ROM or a bare container file. */
static int v2g_locate(const uint8_t *d, int len, int64_t size, int64_t *base)
{
    if (len >= 8 && !memcmp(d, V2G_MAGIC, 8)) {
        *base = 0;
        return 0;
    }
    if (len < 0xB0 || memcmp(d + 0xAC, "VGBA", 4))
        return -1;
    for (int i = 0xC0; i + 12 <= len; i++) {
        uint32_t ptr;

        if (d[i] != 'V' || memcmp(d + i, V2G_MARKER, 8))
            continue;
        ptr = AV_RL32(d + i + 8);
        if (ptr < V2G_ROM_BASE || ptr - V2G_ROM_BASE + V2G_HEADER_SIZE > size)
            return -1;
        *base = ptr - V2G_ROM_BASE;
        return 0;
    }
    return -1;
}

static int v2g_probe(const AVProbeData *p)
{
    int64_t base;

    if (p->buf_size >= 12 && !memcmp(p->buf, V2G_MAGIC, 8) &&
        AV_RL32(p->buf + 8) == V2G_VERSION)
        return AVPROBE_SCORE_MAX;
    if (p->buf_size < 0xB0 || memcmp(p->buf + 0xAC, "VGBA", 4))
        return 0;
    /* the marker sits after the player's code; a short buffer may not hold it */
    if (v2g_locate(p->buf, p->buf_size, INT64_MAX >> 1, &base) == 0)
        return AVPROBE_SCORE_MAX;
    return AVPROBE_SCORE_EXTENSION + 1;
}

/* Length of the record at d: what the decoder consumes. */
static int v2g_rec_len(const uint8_t *d, int size, int total)
{
    int p = 4, cb_len, b = 0;

    if (size < 4)
        return -1;
    cb_len = AV_RL16(d + 2);
    if (cb_len > 256)
        return -1;
    if (d[0] & 2)
        p += 512;
    p += cb_len * 4;
    while (b < total) {
        int op;

        if (p >= size)
            return -1;
        op = d[p++];
        if (op < 0x80) {
            b += op + 1;
        } else {
            op -= 0x7f;
            if (b + op > total || size - p < op)
                return -1;
            p += op;
            b += op;
        }
    }
    return p;
}

static int v2g_read_header(AVFormatContext *s)
{
    V2GContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t hdr[V2G_HEADER_SIZE], ent[V2G_VIDEO_ENTRY], title[33];
    unsigned x_off, y_off, w, h, vcount, frames_off;
    int64_t size = avio_size(pb), foff_end;
    uint8_t *tmp;
    AVStream *vst, *ast;
    int len, ret;

    if (size < V2G_HEADER_SIZE)
        return AVERROR_INVALIDDATA;
    m->size = size;

    tmp = av_malloc(1 << 17);
    if (!tmp)
        return AVERROR(ENOMEM);
    avio_seek(pb, 0, SEEK_SET);
    len = avio_read(pb, tmp, FFMIN(size, 1 << 17));
    ret = len > 0 ? v2g_locate(tmp, len, size, &m->base) : -1;
    av_free(tmp);
    if (ret < 0)
        return AVERROR_INVALIDDATA;

    if (avio_seek(pb, m->base, SEEK_SET) < 0 ||
        avio_read(pb, hdr, sizeof(hdr)) != sizeof(hdr) ||
        memcmp(hdr, V2G_MAGIC, 8) || AV_RL32(hdr + 8) != V2G_VERSION) {
        av_log(s, AV_LOG_ERROR, "Not a vid2gba container (or an unsupported version)\n");
        return AVERROR_INVALIDDATA;
    }

    vcount = AV_RL32(hdr + 148);
    m->rate = AV_RL32(hdr + 36);
    if (!m->rate)
        m->rate = 13379;

    if (vcount) {
        if (vcount > 4096 || m->video >= vcount) {
            av_log(s, AV_LOG_ERROR, "Video %d requested, the cart has %u\n",
                   m->video, vcount);
            return AVERROR(EINVAL);
        }
        if (avio_seek(pb, m->base + AV_RL32(hdr + 152) +
                          (int64_t)m->video * V2G_VIDEO_ENTRY, SEEK_SET) < 0 ||
            avio_read(pb, ent, sizeof(ent)) != sizeof(ent))
            return AVERROR_INVALIDDATA;
        m->nframes       = AV_RL32(ent);
        frames_off       = AV_RL32(ent + 4);
        m->audio_off     = AV_RL32(ent + 8);
        m->audio_samples = AV_RL32(ent + 12);
        w     = AV_RL16(ent + 24);
        h     = AV_RL16(ent + 26);
        x_off = AV_RL16(ent + 28);
        y_off = AV_RL16(ent + 30);
        m->fps = AV_RL32(ent + 56);
    } else {
        if (m->video) {
            av_log(s, AV_LOG_ERROR, "The cart holds one video\n");
            return AVERROR(EINVAL);
        }
        m->nframes       = AV_RL32(hdr + 24);
        frames_off       = AV_RL32(hdr + 48);
        m->audio_off     = AV_RL32(hdr + 44);
        m->audio_samples = AV_RL32(hdr + 40);
        w     = AV_RL16(hdr + 28);
        h     = AV_RL16(hdr + 30);
        x_off = AV_RL16(hdr + 32);
        y_off = AV_RL16(hdr + 34);
        m->fps = AV_RL32(hdr + 16);
    }

    if (!m->nframes || m->nframes > V2G_MAX_FRAMES || m->fps < 1 || m->fps > 1000 ||
        w < 2 || h < 2 || (w | h) & 1 ||
        x_off + w > V2G_PAGE_W || y_off + h > V2G_PAGE_H)
        return AVERROR_INVALIDDATA;
    m->total_blocks = (w / 2) * (h / 2);

    foff_end = m->base + frames_off + (int64_t)m->nframes * 4;
    if (foff_end > size)
        return AVERROR_INVALIDDATA;
    m->foff = av_malloc_array(m->nframes, sizeof(*m->foff));
    if (!m->foff)
        return AVERROR(ENOMEM);
    if (avio_seek(pb, m->base + frames_off, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    for (unsigned i = 0; i < m->nframes; i++) {
        m->foff[i] = avio_rl32(pb);
        if (avio_feof(pb))
            return AVERROR_INVALIDDATA;
    }

    vst = avformat_new_stream(s, NULL);
    if (!vst)
        return AVERROR(ENOMEM);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_VID2GBA;
    vst->codecpar->width      = w;
    vst->codecpar->height     = h;
    if ((ret = ff_alloc_extradata(vst->codecpar, 4)) < 0)
        return ret;
    AV_WL16(vst->codecpar->extradata,     x_off);
    AV_WL16(vst->codecpar->extradata + 2, y_off);
    avpriv_set_pts_info(vst, 64, 1, m->fps);
    vst->avg_frame_rate = (AVRational){ m->fps, 1 };
    vst->duration       = m->nframes;
    m->video_idx        = vst->index;
    m->audio_idx        = -1;

    m->nblocks = (m->audio_samples + V2G_AUDIO_SAMPLES - 1) / V2G_AUDIO_SAMPLES;
    if (m->nblocks && m->base + m->audio_off + (int64_t)m->nblocks * V2G_AUDIO_BLOCK <= size) {
        ast = avformat_new_stream(s, NULL);
        if (!ast)
            return AVERROR(ENOMEM);
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = AV_CODEC_ID_VID2GBA_AUDIO;
        ast->codecpar->sample_rate = m->rate;
        av_channel_layout_default(&ast->codecpar->ch_layout, 1);
        ast->codecpar->block_align = V2G_AUDIO_BLOCK;
        avpriv_set_pts_info(ast, 64, 1, m->rate);
        ast->duration = m->audio_samples;
        m->audio_idx  = ast->index;
    }

    memcpy(title, hdr + 60, 32);
    title[32] = 0;
    if (title[0])
        av_dict_set(&s->metadata, "title", title, 0);
    return 0;
}

static int v2g_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    V2GContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int audio, ret, n, len;
    int64_t off;

    audio = m->audio_idx >= 0 && m->ai < m->nblocks &&
            (m->vi >= m->nframes ||
             (int64_t)m->ai * V2G_AUDIO_SAMPLES * m->fps <= (int64_t)m->vi * m->rate);
    if (!audio && m->vi >= m->nframes)
        return AVERROR_EOF;

    if (audio) {
        int64_t remain = (int64_t)m->audio_samples - (int64_t)m->ai * V2G_AUDIO_SAMPLES;

        off = m->base + m->audio_off + (int64_t)m->ai * V2G_AUDIO_BLOCK;
        if (avio_seek(pb, off, SEEK_SET) < 0)
            return AVERROR_EOF;
        if ((ret = av_get_packet(pb, pkt, V2G_AUDIO_BLOCK)) != V2G_AUDIO_BLOCK)
            return ret < 0 ? ret : AVERROR_INVALIDDATA;
        pkt->stream_index = m->audio_idx;
        pkt->pts = pkt->dts = (int64_t)m->ai * V2G_AUDIO_SAMPLES;
        pkt->duration = FFMIN(remain, V2G_AUDIO_SAMPLES);
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = off;
        if (remain < V2G_AUDIO_SAMPLES) {
            uint8_t *sd = av_packet_new_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, 10);

            if (!sd)
                return AVERROR(ENOMEM);
            AV_WL32(sd + 4, V2G_AUDIO_SAMPLES - remain);
        }
        m->ai++;
        return 0;
    }

    off = m->base + m->foff[m->vi];
    if (off < 0 || off + 4 > m->size)
        return AVERROR_INVALIDDATA;
    if (avio_seek(pb, off, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    n = avio_read(pb, m->buf, FFMIN(V2G_MAX_RECORD, m->size - off));
    if (n < 4)
        return AVERROR_INVALIDDATA;
    len = v2g_rec_len(m->buf, n, m->total_blocks);
    if (len < 0) {
        av_log(s, AV_LOG_ERROR, "Damaged record %u\n", m->vi);
        return AVERROR_INVALIDDATA;
    }
    if ((ret = av_new_packet(pkt, len)) < 0)
        return ret;
    memcpy(pkt->data, m->buf, len);
    pkt->stream_index = m->video_idx;
    pkt->pts = pkt->dts = m->vi;
    pkt->duration = 1;
    pkt->pos      = off;
    if (m->buf[0] & 2)
        pkt->flags |= AV_PKT_FLAG_KEY;
    m->vi++;
    return 0;
}

static int v2g_read_close(AVFormatContext *s)
{
    V2GContext *m = s->priv_data;

    av_freep(&m->foff);
    return 0;
}

#define OFFSET(x) offsetof(V2GContext, x)
static const AVOption v2g_options[] = {
    { "video", "index of the video to demux on a cart that holds several",
      OFFSET(video), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 4095,
      AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass v2g_class = {
    .class_name = "vid2gba demuxer",
    .item_name  = av_default_item_name,
    .option     = v2g_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_vid2gba_demuxer = {
    .p.name         = "vid2gba",
    .p.long_name    = NULL_IF_CONFIG_SMALL("vid2gba Game Boy Advance cartridge"),
    .p.extensions   = "gba",
    .p.priv_class   = &v2g_class,
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .priv_data_size = sizeof(V2GContext),
    .read_probe     = v2g_probe,
    .read_header    = v2g_read_header,
    .read_packet    = v2g_read_packet,
    .read_close     = v2g_read_close,
};
