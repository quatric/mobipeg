/*
 * ActImagine Mobiclip GBA v1 demuxer
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
 *
 * Ported from the "mobiclip" Rust crate by JidouGhost-TL (MIT OR Apache-2.0).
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
 * The Mobiclip streams of GBA games, found anywhere in a ROM (or on their own).
 *
 * A stream is a 32 byte little endian header: width, height, frame rate as an
 * IEEE float, video frame count, audio frame count, audio channels, audio
 * sample rate and audio codec. Then the video: a u32 size of the frame type
 * table and the table (one byte per frame, 0 intra, 1 inter, 2 inter plus block
 * filter), a u32 size of the size table and a u32 size of the data, the size
 * table (a u16 largest frame, then a u16 per frame) and the frames. Then, when
 * there is audio, the same again with a type table that is skipped.
 *
 * Streams are found by trying a header at every fourth byte; the best checked
 * header is a size relation (the frame sizes add up to the data size and
 * everything lies inside the file), which random data does not satisfy.
 * See doc/gba_mobiclip_v1.md.
 */

#include <math.h>

#include "libavutil/intfloat.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "avformat.h"
#include "demux.h"
#include "internal.h"

#define GM_HEADER_SIZE 32

/* the frame types and audio codecs of the container (libavcodec/gbamobi.h) */
#define GM_FRAME_I      0
#define GM_AUDIO_PCM16  0
#define GM_AUDIO_ADPCM2 2

typedef struct GMStream {
    int64_t off, total;          /* in the file, and the size of the stream */
    uint32_t width, height, nvf, naf, channels, rate, codec;
    double fps;
    int64_t types, vsizes, vdata, asizes, adata;     /* offsets in the stream */
} GMStream;

typedef struct GMContext {
    const AVClass *class;
    const char *resource;
    GMStream st;
    uint8_t *buf;                /* the stream */
    int video_idx, audio_idx;
    uint32_t vi, ai;
    int64_t vpos, apos, audio_samples;
} GMContext;

static int sum_sizes(const uint8_t *tab, uint32_t count, int64_t *sum)
{
    int64_t t = 0;

    for (uint32_t i = 0; i < count; i++)
        t += AV_RL16(tab + 2 * i);
    *sum = t;
    return 0;
}

/**
 * Check a header at off. With probe set only what can be told from the first
 * bytes is checked (the buffer may end inside the stream).
 * @return 1 for a stream
 */
static int gm_parse(GMStream *st, const uint8_t *d, int64_t size, int64_t off,
                    int probe)
{
    const uint8_t *h = d + off;
    int64_t rest = size - off, pos, vts, vst, vds, ats, ast, ads, sum;
    float fps;

    if (off < 0 || rest < GM_HEADER_SIZE)
        return 0;
    st->off      = off;
    st->width    = AV_RL32(h);
    st->height   = AV_RL32(h + 4);
    fps          = av_int2float(AV_RL32(h + 8));
    st->nvf      = AV_RL32(h + 12);
    st->naf      = AV_RL32(h + 16);
    st->channels = AV_RL32(h + 20);
    st->rate     = AV_RL32(h + 24);
    st->codec    = AV_RL32(h + 28);
    st->fps      = fps;

    if (st->width < 64 || st->width > 288 || st->width % 8 ||
        st->height < 48 || st->height > 160 || st->height % 8)
        return 0;
    if (!(fps >= 5.0f && fps <= 60.0f))
        return 0;
    if (st->nvf < 2 || st->nvf > 200000 || st->naf > 200000 || st->channels > 2 ||
        st->codec > 16)
        return 0;
    if (st->channels ? (st->rate < 4000 || st->rate > 48000) : st->rate)
        return 0;

    pos = GM_HEADER_SIZE;
    if (pos + 4 > rest)
        return 0;
    vts = AV_RL32(h + pos);
    pos += 4;
    if (vts < st->nvf || pos + vts > rest)
        return 0;
    st->types = pos;
    for (uint32_t i = 0; i < st->nvf; i++)
        if (h[pos + i] > 2)
            return 0;
    if (h[pos] != GM_FRAME_I)       /* a stream starts with an intra frame */
        return 0;
    pos += vts;

    if (pos + 8 > rest)
        return 0;
    vst = AV_RL32(h + pos);
    vds = AV_RL32(h + pos + 4);
    pos += 8;
    if (vst < 2 + 2 * (int64_t)st->nvf)
        return 0;
    if (probe)
        return 1;
    if (pos + vst > rest)
        return 0;
    st->vsizes = pos + 2;
    pos += vst;
    st->vdata = pos;
    if (pos + vds > rest)
        return 0;
    sum_sizes(h + st->vsizes, st->nvf, &sum);
    if (sum != vds)
        return 0;
    pos += vds;

    st->asizes = st->adata = 0;
    if (st->channels) {
        if (pos + 4 > rest)
            return 0;
        ats = AV_RL32(h + pos);
        pos += 4 + ats;
        if (pos + 8 > rest)
            return 0;
        ast = AV_RL32(h + pos);
        ads = AV_RL32(h + pos + 4);
        pos += 8;
        if (ast < 2 + 2 * (int64_t)st->naf || pos + ast > rest)
            return 0;
        st->asizes = pos + 2;
        pos += ast;
        st->adata = pos;
        if (pos + ads > rest)
            return 0;
        sum_sizes(h + st->asizes, st->naf, &sum);
        if (sum != ads)
            return 0;
        pos += ads;
    }
    st->total = pos;
    return 1;
}

static int gm_probe(const AVProbeData *p)
{
    GMStream st;
    int best = 0;

    for (int64_t off = 0; off + GM_HEADER_SIZE <= p->buf_size; off += 4) {
        if (gm_parse(&st, p->buf, p->buf_size, off, 0))
            return AVPROBE_SCORE_MAX - 10;
        if (!best && gm_parse(&st, p->buf, p->buf_size, off, 1))
            best = AVPROBE_SCORE_EXTENSION + 10;
    }
    return best;
}

/* samples per channel in an audio frame: u32 byte count of the 16 bit PCM it
 * stands for, then the payload (the decoder checks the payload is all there) */
static int gm_audio_samples(const GMStream *st, const uint8_t *frame, int size)
{
    int64_t n;

    if (size < 4)
        return 0;
    n = AV_RL32(frame);
    if (st->channels == 2)
        n >>= 1;
    return FFMIN(st->codec == GM_AUDIO_ADPCM2 ? n / 32 * 16 : n / 2, size * 4);
}

static int gm_audio_ok(const GMStream *st)
{
    return st->channels && st->naf &&
           (st->codec == GM_AUDIO_PCM16 || st->codec == GM_AUDIO_ADPCM2);
}

static int gm_read_header(AVFormatContext *s)
{
    GMContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb);
    GMStream best = { 0 }, st;
    uint8_t *rom;
    int want = m->resource ? atoi(m->resource) : -1, found = 0, ret = AVERROR_INVALIDDATA;
    AVStream *vst, *ast;
    AVRational fr;

    if (size <= 0 || size > (1 << 27))
        return AVERROR_INVALIDDATA;
    rom = av_malloc(size);
    if (!rom)
        return AVERROR(ENOMEM);
    if (avio_seek(pb, 0, SEEK_SET) < 0 || avio_read(pb, rom, size) != size)
        goto fail;

    for (int64_t off = 0; off + GM_HEADER_SIZE <= size; off += 4) {
        if (!gm_parse(&st, rom, size, off, 0))
            continue;
        av_log(s, AV_LOG_VERBOSE, "[%d] stream at 0x%"PRIx64", %ux%u, %u frames, %.3f fps\n",
               found, off, st.width, st.height, st.nvf, st.fps);
        if ((want >= 0 && found == want) || (want < 0 && st.nvf > best.nvf))
            best = st;
        found++;
        off += (st.total + 3 & ~3LL) - 4;
    }
    if (!best.nvf)
        goto fail;

    m->buf = av_memdup(rom + best.off, best.total);
    if (!m->buf) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    m->st = best;
    m->vpos = best.vdata;
    m->apos = best.adata;

    vst = avformat_new_stream(s, NULL);
    if (!vst) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    fr = av_d2q(best.fps, 100000);
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_GBAMOBI;
    vst->codecpar->width      = best.width;
    vst->codecpar->height     = best.height;
    avpriv_set_pts_info(vst, 64, fr.den, fr.num);
    vst->avg_frame_rate = fr;
    vst->duration       = best.nvf;
    m->video_idx        = vst->index;

    m->audio_idx = -1;
    if (gm_audio_ok(&best)) {
        ast = avformat_new_stream(s, NULL);
        if (!ast) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = AV_CODEC_ID_GBAMOBI_AUDIO;
        ast->codecpar->sample_rate = best.rate;
        av_channel_layout_default(&ast->codecpar->ch_layout, best.channels);
        if (ff_alloc_extradata(ast->codecpar, 4) < 0) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }
        AV_WL32(ast->codecpar->extradata, best.codec);
        avpriv_set_pts_info(ast, 64, 1, best.rate);
        m->audio_idx = ast->index;
    } else if (best.channels) {
        av_log(s, AV_LOG_WARNING, "Audio codec %u is not supported, no audio\n", best.codec);
    }
    ret = 0;
fail:
    av_free(rom);
    return ret;
}

static int gm_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    GMContext *m = s->priv_data;
    const GMStream *st = &m->st;
    int audio, size, ret;

    /* whichever stream is behind in time goes next */
    audio = m->audio_idx >= 0 && m->ai < st->naf &&
            (m->vi >= st->nvf ||
             m->audio_samples * st->fps <= (double)m->vi * st->rate);
    if (!audio && m->vi >= st->nvf)
        return AVERROR_EOF;

    if (audio) {
        int samples;

        size = AV_RL16(m->buf + st->asizes + 2 * m->ai);
        if ((ret = av_new_packet(pkt, size)) < 0)
            return ret;
        memcpy(pkt->data, m->buf + m->apos, size);
        samples = gm_audio_samples(st, pkt->data, size);
        pkt->stream_index = m->audio_idx;
        pkt->pts = pkt->dts = m->audio_samples;
        pkt->duration = FFMAX(samples, 0);
        pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->pos = st->off + m->apos;
        m->audio_samples += pkt->duration;
        m->apos += size;
        m->ai++;
        return 0;
    }

    size = AV_RL16(m->buf + st->vsizes + 2 * m->vi);
    if ((ret = av_new_packet(pkt, size + 1)) < 0)
        return ret;
    pkt->data[0] = m->buf[st->types + m->vi];
    memcpy(pkt->data + 1, m->buf + m->vpos, size);
    pkt->stream_index = m->video_idx;
    pkt->pts = pkt->dts = m->vi;
    pkt->duration = 1;
    if (pkt->data[0] == GM_FRAME_I)
        pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pos = st->off + m->vpos;
    m->vpos += size;
    m->vi++;
    return 0;
}

static int gm_read_close(AVFormatContext *s)
{
    GMContext *m = s->priv_data;

    av_freep(&m->buf);
    return 0;
}

#define OFFSET(x) offsetof(GMContext, x)
static const AVOption gm_options[] = {
    { "resource", "index of the stream to demux, default the longest",
      OFFSET(resource), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0,
      AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass gm_class = {
    .class_name = "GBA Mobiclip v1 demuxer",
    .item_name  = av_default_item_name,
    .option     = gm_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_gbamobi_demuxer = {
    .p.name         = "gbamobi",
    .p.long_name    = NULL_IF_CONFIG_SMALL("ActImagine Mobiclip GBA v1"),
    .p.extensions   = "gba",
    .p.priv_class   = &gm_class,
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .priv_data_size = sizeof(GMContext),
    .read_probe     = gm_probe,
    .read_header    = gm_read_header,
    .read_packet    = gm_read_packet,
    .read_close     = gm_read_close,
};
