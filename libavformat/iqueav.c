/*
 * iQue AV Centre GBA ROM demuxer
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
 * Demuxer for the video in the iQue AV Centre GBA ROM. The layout comes from
 * simontime/iquedec (BSD-3-Clause): a table of ROM pointers to frames, then a
 * table of pointers to their palettes. A frame is a GBA BIOS LZ77 stream (type
 * byte, 24 bit size) of 240x160 palette indices; a palette is 256 RGB555
 * entries. The movie is 15 frames per second with 8 bit signed mono audio at
 * 9 kHz stored as one block in the ROM.
 *
 * Frames are decompressed here and passed on as PAL8 rawvideo with the
 * palette as side data, audio as PCM_S8.
 *
 * The table is found by its structure, since it lies far beyond what a probe
 * sees: select the demuxer with -f iqueav. The audio block's place is only
 * known for the ROM iquedec was written for (1606 frames, table at 0xB0BFB8),
 * elsewhere it is given with the audio_offset and audio_size options.
 */

#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define IQ_ROM_BASE   0x08000000u
#define IQ_W          240
#define IQ_H          160
#define IQ_PIXELS     (IQ_W * IQ_H)
#define IQ_MAX_ROM    (1 << 26)
#define IQ_MIN_FRAMES 16
#define IQ_MAX_FRAMES (1 << 16)
#define IQ_RATE       9000
#define IQ_MAX_LZ     (IQ_PIXELS + IQ_PIXELS / 8 + 64)

/* the ROM iquedec was written for */
#define IQ_KNOWN_TABLE   0xB0BFB8
#define IQ_KNOWN_FRAMES  1606
#define IQ_KNOWN_AUDIO   0xCE2C80
#define IQ_KNOWN_ALENGTH 0xEB6C0

typedef struct IQContext {
    const AVClass *class;
    int64_t  audio_offset, audio_size;
    int      framerate;

    uint8_t *rom;
    int64_t  size;
    int64_t  table;
    unsigned nframes;
    unsigned vi, ai, chunk, nchunks;
    int      video_idx, audio_idx;
} IQContext;

static int iq_lz77_ptr_ok(const uint8_t *rom, int64_t size, uint32_t p)
{
    int64_t off;

    if (p < IQ_ROM_BASE || (p & 3))
        return 0;
    off = p - IQ_ROM_BASE;
    if (off + 4 > size)
        return 0;
    return AV_RL32(rom + off) >> 8 == IQ_PIXELS;
}

static int iq_palette_ptr_ok(int64_t size, uint32_t p)
{
    return p >= IQ_ROM_BASE && !(p & 1) && p - IQ_ROM_BASE + 512 <= size;
}

/* A run of pointers to LZ77 pictures followed by as many palette pointers. */
static int iq_find_table(const uint8_t *rom, int64_t size, int64_t *table,
                         unsigned *count)
{
    for (int64_t t = 0; t + 8 <= size; t += 4) {
        unsigned n = 0, ok = 1;

        while (n < IQ_MAX_FRAMES && t + 4 * (int64_t)(n + 1) <= size &&
               iq_lz77_ptr_ok(rom, size, AV_RL32(rom + t + 4 * n)))
            n++;
        if (n < IQ_MIN_FRAMES) {
            t += 4 * (int64_t)n;
            continue;
        }
        if (t + 8 * (int64_t)n <= size) {
            for (unsigned i = 0; i < n && ok; i++)
                ok = iq_palette_ptr_ok(size, AV_RL32(rom + t + 4 * (n + i)));
            if (ok) {
                *table = t;
                *count = n;
                return 0;
            }
        }
        t += 4 * (int64_t)n;
    }
    return -1;
}

/* GBA BIOS LZ77: returns the number of input bytes used, or a negative error. */
static int iq_lz77(const uint8_t *in, int in_size, uint8_t *out, int out_size)
{
    int ip = 4, op = 0;

    if (in_size < 4 || (int)(AV_RL32(in) >> 8) != out_size)
        return AVERROR_INVALIDDATA;
    while (op < out_size) {
        int flags;

        if (ip >= in_size)
            return AVERROR_INVALIDDATA;
        flags = in[ip++];
        for (int mask = 0x80; mask && op < out_size; mask >>= 1) {
            if (flags & mask) {
                int token, dist, len;

                if (in_size - ip < 2)
                    return AVERROR_INVALIDDATA;
                token = AV_RL16(in + ip);
                ip   += 2;
                dist  = (((token & 0x0f) << 8) | (token >> 8)) + 1;
                len   = ((token & 0xf0) >> 4) + 3;
                if (dist > op)
                    return AVERROR_INVALIDDATA;
                len = FFMIN(len, out_size - op);
                while (len--) {
                    out[op] = out[op - dist];
                    op++;
                }
            } else {
                if (ip >= in_size)
                    return AVERROR_INVALIDDATA;
                out[op++] = in[ip++];
            }
        }
    }
    return ip;
}

static int iq_read_header(AVFormatContext *s)
{
    IQContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb);
    AVStream *vst, *ast;

    if (size < 0x1000 || size > IQ_MAX_ROM)
        return AVERROR_INVALIDDATA;
    if (m->framerate < 1)
        return AVERROR(EINVAL);
    m->rom = av_malloc(size);
    if (!m->rom)
        return AVERROR(ENOMEM);
    m->size = size;
    avio_seek(pb, 0, SEEK_SET);
    if (avio_read(pb, m->rom, size) != size)
        return AVERROR_INVALIDDATA;
    if (iq_find_table(m->rom, size, &m->table, &m->nframes) < 0) {
        av_log(s, AV_LOG_ERROR, "No table of LZ77 pictures and palettes found\n");
        return AVERROR_INVALIDDATA;
    }
    av_log(s, AV_LOG_VERBOSE, "%u frames, table at 0x%"PRIx64"\n", m->nframes, m->table);

    vst = avformat_new_stream(s, NULL);
    if (!vst)
        return AVERROR(ENOMEM);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_RAWVIDEO;
    vst->codecpar->format     = AV_PIX_FMT_PAL8;
    vst->codecpar->width      = IQ_W;
    vst->codecpar->height     = IQ_H;
    vst->codecpar->bits_per_coded_sample = 8;
    avpriv_set_pts_info(vst, 64, 1, m->framerate);
    vst->avg_frame_rate = (AVRational){ m->framerate, 1 };
    vst->duration       = m->nframes;
    m->video_idx        = vst->index;
    m->audio_idx        = -1;

    if (m->audio_offset < 0 && m->table == IQ_KNOWN_TABLE && m->nframes == IQ_KNOWN_FRAMES) {
        m->audio_offset = IQ_KNOWN_AUDIO;
        if (m->audio_size < 0)
            m->audio_size = IQ_KNOWN_ALENGTH;
    }
    if (m->audio_offset >= 0 && m->audio_size > 0 &&
        m->audio_offset + m->audio_size <= size) {
        ast = avformat_new_stream(s, NULL);
        if (!ast)
            return AVERROR(ENOMEM);
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = AV_CODEC_ID_PCM_S8;
        ast->codecpar->sample_rate = IQ_RATE;
        av_channel_layout_default(&ast->codecpar->ch_layout, 1);
        ast->codecpar->bits_per_coded_sample = 8;
        avpriv_set_pts_info(ast, 64, 1, IQ_RATE);
        ast->duration = m->audio_size;
        m->audio_idx  = ast->index;
        m->chunk      = FFMAX(IQ_RATE / m->framerate, 1);
        m->nchunks    = (m->audio_size + m->chunk - 1) / m->chunk;
    } else if (m->audio_offset >= 0) {
        av_log(s, AV_LOG_WARNING, "Audio block lies outside the ROM, no audio\n");
    }
    return 0;
}

static int iq_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    IQContext *m = s->priv_data;
    int audio, ret;

    audio = m->audio_idx >= 0 && m->ai < m->nchunks &&
            (m->vi >= m->nframes ||
             (int64_t)m->ai * m->chunk * m->framerate <= (int64_t)m->vi * IQ_RATE);
    if (!audio && m->vi >= m->nframes)
        return AVERROR_EOF;

    if (audio) {
        int64_t off  = m->audio_offset + (int64_t)m->ai * m->chunk;
        int     size = FFMIN(m->chunk, m->audio_size - (int64_t)m->ai * m->chunk);

        if ((ret = av_new_packet(pkt, size)) < 0)
            return ret;
        memcpy(pkt->data, m->rom + off, size);
        pkt->stream_index = m->audio_idx;
        pkt->pts = pkt->dts = (int64_t)m->ai * m->chunk;
        pkt->duration = size;
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = off;
        m->ai++;
        return 0;
    }

    {
        uint32_t fp = AV_RL32(m->rom + m->table + 4 * (int64_t)m->vi);
        uint32_t pp = AV_RL32(m->rom + m->table + 4 * (int64_t)(m->nframes + m->vi));
        int64_t  fo = (int64_t)fp - IQ_ROM_BASE, po = (int64_t)pp - IQ_ROM_BASE;
        uint8_t *pal;

        if (fo < 0 || fo + 4 > m->size || po < 0 || po + 512 > m->size)
            return AVERROR_INVALIDDATA;
        if ((ret = av_new_packet(pkt, IQ_PIXELS)) < 0)
            return ret;
        ret = iq_lz77(m->rom + fo, FFMIN(IQ_MAX_LZ, m->size - fo), pkt->data, IQ_PIXELS);
        if (ret < 0) {
            av_log(s, AV_LOG_ERROR, "Damaged picture %u\n", m->vi);
            return ret;
        }
        pal = av_packet_new_side_data(pkt, AV_PKT_DATA_PALETTE, AVPALETTE_SIZE);
        if (!pal)
            return AVERROR(ENOMEM);
        for (int i = 0; i < 256; i++) {
            unsigned c = AV_RL16(m->rom + po + 2 * i);

            /* the same 5 to 8 bit widening as iquedec: a plain shift */
            AV_WL32(pal + 4 * i, 0xFFU << 24 | (c & 0x1f) << 19 | (c & 0x3e0) << 6 |
                                 (c & 0x7c00) >> 7);
        }
        pkt->stream_index = m->video_idx;
        pkt->pts = pkt->dts = m->vi;
        pkt->duration = 1;
        pkt->flags   |= AV_PKT_FLAG_KEY;
        pkt->pos      = fo;
        m->vi++;
    }
    return 0;
}

static int iq_read_close(AVFormatContext *s)
{
    IQContext *m = s->priv_data;

    av_freep(&m->rom);
    return 0;
}

#define OFFSET(x) offsetof(IQContext, x)
static const AVOption iq_options[] = {
    { "audio_offset", "ROM offset of the 8 bit signed mono audio (default: known ROM only)",
      OFFSET(audio_offset), AV_OPT_TYPE_INT64, { .i64 = -1 }, -1, IQ_MAX_ROM,
      AV_OPT_FLAG_DECODING_PARAM },
    { "audio_size", "length of the audio in bytes",
      OFFSET(audio_size), AV_OPT_TYPE_INT64, { .i64 = -1 }, -1, IQ_MAX_ROM,
      AV_OPT_FLAG_DECODING_PARAM },
    { "framerate", "frames per second",
      OFFSET(framerate), AV_OPT_TYPE_INT, { .i64 = 15 }, 1, 1000,
      AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass iq_class = {
    .class_name = "iQue AV Centre demuxer",
    .item_name  = av_default_item_name,
    .option     = iq_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_iqueav_demuxer = {
    .p.name         = "iqueav",
    .p.long_name    = NULL_IF_CONFIG_SMALL("iQue AV Centre GBA ROM"),
    .p.priv_class   = &iq_class,
    .priv_data_size = sizeof(IQContext),
    .read_header    = iq_read_header,
    .read_packet    = iq_read_packet,
    .read_close     = iq_read_close,
};
