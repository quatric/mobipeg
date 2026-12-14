/*
 * VMKFS Game Boy Advance video cartridge demuxer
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
 * Demuxer for the .gba ROMs of two homebrew video makers that share one file
 * system, "VMKFS01" (Falko-toolis/gba-video-maker and BigChat88/GBAVideoGenerator;
 * no code is taken from either, the layout was read from their sources).
 *
 * The player is followed, on a 256 byte boundary, by the file system: a 16 byte
 * header ("VMKFS01\0", version 1, entry count) and 64 byte entries. A video
 * entry holds, per frame, a 512 byte RGB555 palette and the 8 bit picture
 * (rows of width bytes, width a multiple of 4), either as is or as a GBA BIOS
 * LZ77 stream behind a table of u32 offsets; the audio block follows the
 * frames. Time is counted in VBlanks (59.7275 Hz): a frame lasts param1 of
 * them and the audio holds a fixed number of samples per VBlank, as signed
 * 8 bit PCM or, with flag 4, as independent IMA ADPCM blocks of one VBlank.
 *
 * Pictures are passed on as PAL8 rawvideo with the palette as side data.
 * Thumbnails, images and audio-only entries are not exposed.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "gbalz77.h"
#include "internal.h"

#define VMK_MAGIC        "VMKFS01\0"
#define VMK_HEADER       16
#define VMK_ENTRY        64
#define VMK_MAX_ENTRIES  256
#define VMK_TYPE_VIDEO   2
#define VMK_PAL_BYTES    512
#define VMK_DEF_W        120
#define VMK_DEF_H        80
#define VMK_DEF_SPV      304
#define VMK_MAX_SPV      608
#define VMK_FLAG_COMP    1
#define VMK_FLAG_ADPCM   4
#define VMK_CYCLES       280896          /* cycles per VBlank */
#define VMK_CLOCK        16777216        /* CPU clock */
#define VMK_SCAN_LIMIT   (1 << 20)       /* the file system follows the player */
#define VMK_MAX_FRAMES   (1 << 20)

typedef struct VMKContext {
    const AVClass *class;
    int      entry;                 /* option: which video */

    int64_t  base;                  /* file system start in the file */
    int64_t  data;                  /* entry data start in the file */
    int64_t  data_size;
    unsigned nframes, vpf, w, h, spv, flags, maxrec;
    int64_t  audio_start;           /* from the entry data start */
    unsigned audio_frames, audio_unit;
    uint32_t *offs;                 /* compressed: frame offsets */
    uint8_t  *buf;                  /* one frame */
    unsigned vi, ai;
    int      video_idx, audio_idx;
} VMKContext;

static int vmk_find(const uint8_t *d, int len, int64_t *base)
{
    for (int64_t off = 0x100; off + VMK_HEADER <= len; off += 256) {
        unsigned count;

        if (memcmp(d + off, VMK_MAGIC, 8) || AV_RL32(d + off + 8) != 1)
            continue;
        count = AV_RL32(d + off + 12);
        if (count < 1 || count > VMK_MAX_ENTRIES)
            continue;
        *base = off;
        return 0;
    }
    return -1;
}

static int vmk_probe(const AVProbeData *p)
{
    int64_t base;

    return vmk_find(p->buf, p->buf_size, &base) == 0 ? AVPROBE_SCORE_MAX : 0;
}

static int vmk_read_header(AVFormatContext *s)
{
    VMKContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb), avail;
    uint8_t *head, ent[VMK_ENTRY], name[33];
    unsigned count, want = m->entry, seen = 0, res;
    int found = 0, len, ret;
    int64_t fbytes;
    AVStream *vst, *ast;

    if (size < 0x200)
        return AVERROR_INVALIDDATA;
    avail = FFMIN(size, VMK_SCAN_LIMIT);
    head  = av_malloc(avail);
    if (!head)
        return AVERROR(ENOMEM);
    avio_seek(pb, 0, SEEK_SET);
    len = avio_read(pb, head, avail);
    ret = len > 0 ? vmk_find(head, len, &m->base) : -1;
    av_free(head);
    if (ret < 0)
        return AVERROR_INVALIDDATA;

    avio_seek(pb, m->base + 12, SEEK_SET);
    count = avio_rl32(pb);
    for (unsigned i = 0; i < count && !found; i++) {
        if (avio_seek(pb, m->base + VMK_HEADER + (int64_t)i * VMK_ENTRY, SEEK_SET) < 0 ||
            avio_read(pb, ent, sizeof(ent)) != sizeof(ent))
            return AVERROR_INVALIDDATA;
        if (AV_RL32(ent) != VMK_TYPE_VIDEO)
            continue;
        if (seen++ != want)
            continue;
        found = 1;
    }
    if (!found) {
        av_log(s, AV_LOG_ERROR, "No video entry %u (%u in the file system)\n", want, seen);
        return AVERROR(EINVAL);
    }

    memcpy(name, ent + 4, 32);
    name[32] = 0;
    m->data      = m->base + AV_RL32(ent + 36);
    m->data_size = AV_RL32(ent + 40);
    m->vpf       = AV_RL32(ent + 44);
    m->nframes   = AV_RL32(ent + 48);
    res          = AV_RL32(ent + 56);
    m->w         = res >> 16;
    m->h         = res & 0xFFFF;
    m->spv       = AV_RL32(ent + 60) >> 16;
    m->flags     = AV_RL32(ent + 60) & 0xFFFF;
    if (!m->w || !m->h) {
        m->w = VMK_DEF_W;
        m->h = VMK_DEF_H;
    }
    if (!m->spv || m->spv > VMK_MAX_SPV)
        m->spv = VMK_DEF_SPV;

    if (!m->nframes || m->nframes > VMK_MAX_FRAMES || m->vpf < 1 || m->vpf > 3600 ||
        m->w & 3 || m->w > 240 || m->h > 160 ||
        m->data & 3 || m->data_size < 0 || m->data + m->data_size > size)
        return AVERROR_INVALIDDATA;

    fbytes = VMK_PAL_BYTES + (int64_t)m->w * m->h;
    if (m->flags & VMK_FLAG_COMP) {
        int64_t table = 4 * ((int64_t)m->nframes + 1);

        if (table > m->data_size)
            return AVERROR_INVALIDDATA;
        m->offs = av_malloc_array(m->nframes + 1, sizeof(*m->offs));
        if (!m->offs)
            return AVERROR(ENOMEM);
        avio_seek(pb, m->data, SEEK_SET);
        for (unsigned i = 0; i <= m->nframes; i++) {
            m->offs[i] = avio_rl32(pb);
            if (avio_feof(pb) || m->offs[i] > m->data_size ||
                (i && m->offs[i] < m->offs[i - 1]))
                return AVERROR_INVALIDDATA;
        }
        m->audio_start = m->offs[m->nframes];
    } else {
        m->audio_start = (int64_t)m->nframes * fbytes;
        if (m->audio_start > m->data_size)
            return AVERROR_INVALIDDATA;
    }
    m->maxrec = VMK_PAL_BYTES + m->w * m->h + m->w * m->h / 8 + 64;
    m->buf    = av_malloc(m->maxrec);
    if (!m->buf)
        return AVERROR(ENOMEM);

    vst = avformat_new_stream(s, NULL);
    if (!vst)
        return AVERROR(ENOMEM);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_RAWVIDEO;
    vst->codecpar->format     = AV_PIX_FMT_PAL8;
    vst->codecpar->width      = m->w;
    vst->codecpar->height     = m->h;
    vst->codecpar->bits_per_coded_sample = 8;
    avpriv_set_pts_info(vst, 64, (int64_t)VMK_CYCLES * m->vpf, VMK_CLOCK);
    vst->avg_frame_rate = (AVRational){ VMK_CLOCK, VMK_CYCLES * m->vpf };
    vst->duration       = m->nframes;
    m->video_idx        = vst->index;
    m->audio_idx        = -1;

    /* the audio has to cover at least one frame */
    m->audio_unit = (m->flags & VMK_FLAG_ADPCM) ? m->vpf * (4 + m->spv / 2)
                                                : m->vpf * m->spv;
    m->audio_frames = FFMIN((int64_t)m->nframes,
                            (m->data_size - m->audio_start) / m->audio_unit);
    if (m->audio_frames) {
        ast = avformat_new_stream(s, NULL);
        if (!ast)
            return AVERROR(ENOMEM);
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->sample_rate = av_rescale((int64_t)m->spv, VMK_CLOCK, VMK_CYCLES);
        av_channel_layout_default(&ast->codecpar->ch_layout, 1);
        if (m->flags & VMK_FLAG_ADPCM) {
            ast->codecpar->codec_id    = AV_CODEC_ID_VID2GBA_AUDIO;
            ast->codecpar->block_align = 4 + m->spv / 2;
        } else {
            ast->codecpar->codec_id = AV_CODEC_ID_PCM_S8;
            ast->codecpar->bits_per_coded_sample = 8;
        }
        avpriv_set_pts_info(ast, 64, 1, ast->codecpar->sample_rate);
        ast->duration = (int64_t)m->audio_frames * m->vpf * m->spv;
        m->audio_idx  = ast->index;
    }
    if (name[0])
        av_dict_set(&s->metadata, "title", name, 0);
    return 0;
}

static int vmk_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    VMKContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int ret;

    if (m->audio_idx >= 0 && m->ai < m->audio_frames && m->ai < m->vi) {
        int64_t off = m->data + m->audio_start + (int64_t)m->ai * m->audio_unit;
        int64_t spf = (int64_t)m->vpf * m->spv;

        if (avio_seek(pb, off, SEEK_SET) < 0)
            return AVERROR_EOF;
        if ((ret = av_get_packet(pb, pkt, m->audio_unit)) != (int)m->audio_unit)
            return ret < 0 ? ret : AVERROR_INVALIDDATA;
        pkt->stream_index = m->audio_idx;
        pkt->pts = pkt->dts = m->ai * spf;
        pkt->duration = spf;
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = off;
        m->ai++;
        return 0;
    }
    if (m->vi >= m->nframes)
        return AVERROR_EOF;

    {
        const unsigned w = m->w, h = m->h;
        int64_t fo, fend;
        int n;
        uint8_t *pal;

        if (m->flags & VMK_FLAG_COMP) {
            fo   = m->offs[m->vi];
            fend = m->offs[m->vi + 1];
            if (fend - fo < VMK_PAL_BYTES + 4)
                return AVERROR_INVALIDDATA;
        } else {
            fo   = (int64_t)m->vi * (VMK_PAL_BYTES + w * h);
            fend = fo + VMK_PAL_BYTES + w * h;
        }
        if (avio_seek(pb, m->data + fo, SEEK_SET) < 0)
            return AVERROR_INVALIDDATA;
        n = FFMIN(fend - fo, m->maxrec);
        if (avio_read(pb, m->buf, n) != n)
            return AVERROR_INVALIDDATA;

        if ((ret = av_new_packet(pkt, w * h)) < 0)
            return ret;
        if (m->flags & VMK_FLAG_COMP) {
            ret = ff_gba_lz77(m->buf + VMK_PAL_BYTES, n - VMK_PAL_BYTES, pkt->data, w * h);
            if (ret < 0) {
                av_log(s, AV_LOG_ERROR, "Damaged picture %u\n", m->vi);
                return ret;
            }
        } else {
            memcpy(pkt->data, m->buf + VMK_PAL_BYTES, w * h);
        }
        pal = av_packet_new_side_data(pkt, AV_PKT_DATA_PALETTE, AVPALETTE_SIZE);
        if (!pal)
            return AVERROR(ENOMEM);
        for (int i = 0; i < 256; i++) {
            unsigned c = AV_RL16(m->buf + 2 * i), v[3];

            for (int k = 0; k < 3; k++) {
                unsigned x = (c >> (5 * k)) & 31;
                v[k] = (x << 3) | (x >> 2);
            }
            AV_WL32(pal + 4 * i, 0xFFU << 24 | v[0] << 16 | v[1] << 8 | v[2]);
        }
        pkt->stream_index = m->video_idx;
        pkt->pts = pkt->dts = m->vi;
        pkt->duration = 1;
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = m->data + fo;
        m->vi++;
    }
    return 0;
}

static int vmk_read_close(AVFormatContext *s)
{
    VMKContext *m = s->priv_data;

    av_freep(&m->offs);
    av_freep(&m->buf);
    return 0;
}

#define OFFSET(x) offsetof(VMKContext, x)
static const AVOption vmk_options[] = {
    { "entry", "index of the video to demux (audio, image entries are not counted)",
      OFFSET(entry), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 255, AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass vmk_class = {
    .class_name = "VMKFS cartridge demuxer",
    .item_name  = av_default_item_name,
    .option     = vmk_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_gbavmk_demuxer = {
    .p.name         = "gbavmk",
    .p.long_name    = NULL_IF_CONFIG_SMALL("VMKFS Game Boy Advance video cartridge"),
    .p.extensions   = "gba",
    .p.priv_class   = &vmk_class,
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .priv_data_size = sizeof(VMKContext),
    .read_probe     = vmk_probe,
    .read_header    = vmk_read_header,
    .read_packet    = vmk_read_packet,
    .read_close     = vmk_read_close,
};
