/*
 * M3 Movie Player GBM / GBS demuxer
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
 * Demuxer for the files of M3 Movie Converter 1.x:
 *  - .gbm video: 0x200 byte header ("GBAM", converter generation at 0x10),
 *    then records of u16 length and that many bytes, until a length of 0 or
 *    0xFFFF or the end of the file;
 *  - .gbs audio: 0x200 byte header ("GBAL", u32 size, "MUSI", u32, u32 mode
 *    at 0x10), then fixed size blocks;
 *  - a GBA ROM that carries them in a GBFS archive appended to the player
 *    (ArcheyChen/ReXtal_GBA_M3_video_decoder's layout: movie.gbm and
 *    movie.gbs).
 * The layout was read from that player's source (non-commercial copyleft);
 * this is a separate implementation.
 *
 * The video has no frame rate in any field this demuxer knows of; the player
 * runs it at 10 frames per second, which is the default of the framerate
 * option.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/avstring.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define M3_HEADER      0x200
#define GBFS_MAGIC     "PinEightGBFS\r\n\x1a\n"
#define GBFS_HEADER    32
#define GBFS_ENTRY     32
#define M3_SCAN_LIMIT  (1 << 20)
#define M3_KEY_EVERY   600       /* the player seeks to every 600th picture */

typedef struct M3Context {
    const AVClass *class;
    AVRational framerate;
    int      audio_rate;                /* option, 0 = by mode */

    int64_t  gbm_off, gbm_size;         /* video file inside the input */
    int64_t  gbs_off, gbs_size;
    int64_t  vpos;                      /* next video record, from gbm_off */
    int64_t  nframes;
    int      mode, block, hdr, channels, rate;
    int64_t  spb, nblocks;
    int64_t  vi, ai;
    int      video_idx, audio_idx;
} M3Context;

static int is_gbm(const uint8_t *d, int64_t len)
{
    return len >= M3_HEADER && !memcmp(d, "GBAM", 4);
}

static int is_gbs(const uint8_t *d, int64_t len)
{
    return len >= M3_HEADER && !memcmp(d, "GBAL", 4) && !memcmp(d + 8, "MUSI", 4) &&
           AV_RL32(d + 16) <= 4;
}

static int has_ext(const char *name, const char *ext)
{
    size_t n = av_strnlen(name, 24), e = strlen(ext);

    return n > e && !av_strncasecmp(name + n - e, ext, e) && name[n - e - 1] == '.';
}

/* finds the GBFS archive (on a 256 byte boundary, as the player does) and in
 * it the first video and audio file */
static int find_gbfs(const uint8_t *d, int len, int64_t *vo, int64_t *vs,
                     int64_t *ao, int64_t *as)
{
    *vo = *vs = *ao = *as = -1;
    for (int64_t base = 0; base + GBFS_HEADER <= len; base += 256) {
        unsigned total, dir, count;

        if (memcmp(d + base, GBFS_MAGIC, 16))
            continue;
        total = AV_RL32(d + base + 16);
        dir   = AV_RL16(d + base + 20);
        count = AV_RL16(d + base + 22);
        if (dir < GBFS_HEADER || count > 1024 || total < dir + count * GBFS_ENTRY)
            continue;
        for (unsigned i = 0; i < count; i++) {
            int64_t e = base + dir + (int64_t)i * GBFS_ENTRY;
            char name[25];
            unsigned elen, eoff;

            if (e + GBFS_ENTRY > len)
                break;
            memcpy(name, d + e, 24);
            name[24] = 0;
            elen = AV_RL32(d + e + 24);
            eoff = AV_RL32(d + e + 28);
            if ((int64_t)eoff + elen > total)
                continue;
            if (*vo < 0 && has_ext(name, "gbm")) {
                *vo = base + eoff;
                *vs = elen;
            } else if (*ao < 0 && has_ext(name, "gbs")) {
                *ao = base + eoff;
                *as = elen;
            }
        }
        if (*vo >= 0 || *ao >= 0)
            return 0;
    }
    return -1;
}

static int m3_probe(const AVProbeData *p)
{
    int64_t vo, vs, ao, as;

    if (is_gbm(p->buf, p->buf_size) && p->buf[0x10] >= 4 && p->buf[0x10] <= 6)
        return AVPROBE_SCORE_MAX;
    if (is_gbs(p->buf, p->buf_size))
        return AVPROBE_SCORE_MAX;
    if (find_gbfs(p->buf, p->buf_size, &vo, &vs, &ao, &as) == 0) {
        if ((vo >= 0 && vo + 4 <= p->buf_size && !memcmp(p->buf + vo, "GBAM", 4)) ||
            (ao >= 0 && ao + 4 <= p->buf_size && !memcmp(p->buf + ao, "GBAL", 4)))
            return AVPROBE_SCORE_MAX;
    }
    return 0;
}

static int m3_read_header(AVFormatContext *s)
{
    M3Context *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb);
    uint8_t h[M3_HEADER];
    AVStream *vst, *ast;

    if (size < M3_HEADER)
        return AVERROR_INVALIDDATA;
    avio_seek(pb, 0, SEEK_SET);
    if (avio_read(pb, h, M3_HEADER) != M3_HEADER)
        return AVERROR_INVALIDDATA;

    m->gbm_off = m->gbs_off = -1;
    if (is_gbm(h, M3_HEADER)) {
        m->gbm_off = 0;
        m->gbm_size = size;
    } else if (is_gbs(h, M3_HEADER)) {
        m->gbs_off = 0;
        m->gbs_size = size;
    } else {
        int64_t avail = FFMIN(size, M3_SCAN_LIMIT), vo, vs, ao, as;
        uint8_t *head = av_malloc(avail);
        int len, ret;

        if (!head)
            return AVERROR(ENOMEM);
        avio_seek(pb, 0, SEEK_SET);
        len = avio_read(pb, head, avail);
        ret = len > 0 ? find_gbfs(head, len, &vo, &vs, &ao, &as) : -1;
        av_free(head);
        if (ret < 0)
            return AVERROR_INVALIDDATA;
        if (vo >= 0 && vs >= M3_HEADER && vo + vs <= size) {
            m->gbm_off = vo;
            m->gbm_size = vs;
        }
        if (ao >= 0 && as >= M3_HEADER && ao + as <= size) {
            m->gbs_off = ao;
            m->gbs_size = as;
        }
    }

    m->video_idx = m->audio_idx = -1;
    if (m->gbm_off >= 0) {
        int64_t pos = M3_HEADER;
        uint8_t ver;

        avio_seek(pb, m->gbm_off, SEEK_SET);
        if (avio_read(pb, h, M3_HEADER) != M3_HEADER || memcmp(h, "GBAM", 4))
            return AVERROR_INVALIDDATA;
        ver = h[0x10];
        /* count the records */
        while (pos + 2 <= m->gbm_size) {
            unsigned len;

            if (avio_seek(pb, m->gbm_off + pos, SEEK_SET) < 0)
                break;
            len = avio_rl16(pb);
            if (len == 0 || len == 0xFFFF || pos + 2 + len > m->gbm_size)
                break;
            pos += 2 + len;
            m->nframes++;
        }
        if (!m->nframes)
            return AVERROR_INVALIDDATA;
        vst = avformat_new_stream(s, NULL);
        if (!vst)
            return AVERROR(ENOMEM);
        vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vst->codecpar->codec_id   = AV_CODEC_ID_M3GBM;
        vst->codecpar->width      = 240;
        vst->codecpar->height     = 160;
        vst->codecpar->format     = AV_PIX_FMT_BGR555LE;
        if (ff_alloc_extradata(vst->codecpar, 1) < 0)
            return AVERROR(ENOMEM);
        vst->codecpar->extradata[0] = ver;
        avpriv_set_pts_info(vst, 64, m->framerate.den, m->framerate.num);
        vst->avg_frame_rate = m->framerate;
        vst->duration       = m->nframes;
        m->video_idx        = vst->index;
        m->vpos             = M3_HEADER;
    }

    if (m->gbs_off >= 0) {
        avio_seek(pb, m->gbs_off, SEEK_SET);
        if (avio_read(pb, h, M3_HEADER) != M3_HEADER || !is_gbs(h, M3_HEADER))
            return AVERROR_INVALIDDATA;
        m->mode = AV_RL32(h + 16);
        switch (m->mode) {
        case 0:  m->block = 0x400; m->hdr = 8; m->channels = 2; m->rate = 22050; break;
        case 1:  m->block = 0x400; m->hdr = 4; m->channels = 1; m->rate = 44100; break;
        case 2:  m->block = 0x200; m->hdr = 4; m->channels = 1; m->rate = 22050; break;
        case 3:  m->block = 0x200; m->hdr = 4; m->channels = 1; m->rate = 22050; break;
        default: m->block = 0x100; m->hdr = 4; m->channels = 1; m->rate = 11025; break;
        }
        if (m->audio_rate)
            m->rate = m->audio_rate;
        switch (m->mode) {
        case 0:  m->spb = m->block - m->hdr; break;
        case 1:  m->spb = (m->block - m->hdr) / 3 * 8; break;
        case 2:  m->spb = (m->block - m->hdr) * 2; break;
        default: m->spb = (m->block - m->hdr) * 4; break;
        }
        m->nblocks = (m->gbs_size - M3_HEADER) / m->block;
        if (m->nblocks > 0) {
            ast = avformat_new_stream(s, NULL);
            if (!ast)
                return AVERROR(ENOMEM);
            ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
            ast->codecpar->codec_id    = AV_CODEC_ID_M3GBS;
            ast->codecpar->sample_rate = m->rate;
            ast->codecpar->block_align = m->block;
            av_channel_layout_default(&ast->codecpar->ch_layout, m->channels);
            if (ff_alloc_extradata(ast->codecpar, 1) < 0)
                return AVERROR(ENOMEM);
            ast->codecpar->extradata[0] = m->mode;
            avpriv_set_pts_info(ast, 64, 1, m->rate);
            ast->duration = m->nblocks * m->spb;
            m->audio_idx  = ast->index;
        }
    }
    if (m->video_idx < 0 && m->audio_idx < 0)
        return AVERROR_INVALIDDATA;
    return 0;
}

static int m3_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    M3Context *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int take_audio = 0, ret;

    if (m->audio_idx >= 0 && m->ai < m->nblocks) {
        if (m->video_idx < 0 || m->vi >= m->nframes)
            take_audio = 1;
        else
            take_audio = av_compare_ts(m->ai * m->spb, s->streams[m->audio_idx]->time_base,
                                       m->vi, s->streams[m->video_idx]->time_base) <= 0;
    }
    if (take_audio) {
        int64_t off = m->gbs_off + M3_HEADER + m->ai * m->block;

        if (avio_seek(pb, off, SEEK_SET) < 0)
            return AVERROR_EOF;
        if ((ret = av_get_packet(pb, pkt, m->block)) != m->block)
            return ret < 0 ? ret : AVERROR_INVALIDDATA;
        pkt->stream_index = m->audio_idx;
        pkt->pts = pkt->dts = m->ai * m->spb;
        pkt->duration = m->spb;
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = off;
        m->ai++;
        return 0;
    }
    if (m->video_idx >= 0 && m->vi < m->nframes) {
        unsigned len;

        if (avio_seek(pb, m->gbm_off + m->vpos, SEEK_SET) < 0)
            return AVERROR_EOF;
        len = avio_rl16(pb);
        if (len == 0 || len == 0xFFFF || m->vpos + 2 + len > m->gbm_size)
            return AVERROR_INVALIDDATA;
        if ((ret = av_get_packet(pb, pkt, len)) != (int)len)
            return ret < 0 ? ret : AVERROR_INVALIDDATA;
        pkt->stream_index = m->video_idx;
        pkt->pts = pkt->dts = m->vi;
        pkt->duration = 1;
        pkt->pos      = m->gbm_off + m->vpos;
        if (m->vi % M3_KEY_EVERY == 0)
            pkt->flags |= AV_PKT_FLAG_KEY;
        m->vpos += 2 + len;
        m->vi++;
        return 0;
    }
    return AVERROR_EOF;
}

#define OFFSET(x) offsetof(M3Context, x)
static const AVOption m3_options[] = {
    { "framerate", "frame rate of the video (the player runs it at 10)", OFFSET(framerate),
      AV_OPT_TYPE_VIDEO_RATE, { .str = "10" }, 1, 1000, AV_OPT_FLAG_DECODING_PARAM },
    { "audio_rate", "sample rate of the audio, 0 for the one of its mode", OFFSET(audio_rate),
      AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 192000, AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass m3_class = {
    .class_name = "M3 Movie Player demuxer",
    .item_name  = av_default_item_name,
    .option     = m3_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_m3gbm_demuxer = {
    .p.name         = "m3gbm",
    .p.long_name    = NULL_IF_CONFIG_SMALL("M3 Movie Player GBM video / GBS audio"),
    .p.extensions   = "gbm,gbs",
    .p.priv_class   = &m3_class,
    .priv_data_size = sizeof(M3Context),
    .read_probe     = m3_probe,
    .read_header    = m3_read_header,
    .read_packet    = m3_read_packet,
};
