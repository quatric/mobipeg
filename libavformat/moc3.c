/*
 * MOC2/MOC3 demuxer (fla2 / gvi3 / vid2)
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

#include "libavutil/display.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/opt.h"
#include "libavutil/avassert.h"
#include "libavutil/mem.h"
#include "demux.h"
#include "internal.h"

#include "avformat.h"
#include "mo.h"

typedef struct MOC3DemuxContext {
    const AVClass *class;       /* MUST be first: demuxer has a priv_class */
    int        is_vid2;         /* vid2: records of mocvid3 pictures */
    int        is_vid3;         /* vid3: the records of the Symbian ringtone clips */
    int        is_vxs1;         /* vxs1: the VX (GBA Video) frames of the Symbian players */
    int        is_wxs1;         /* wxs1: the clips of the Symbian, Windows Mobile and Palm OS players */
    int        mus_channels;    /* wxs1, vxs1: channels of the mus1 or mus2 audio, 0 if none is decoded */
    int        mus2;            /* and whether it is mus2 */
    int        audio_pending;   /* wxs1, vxs1: the audio of the record just read is next */
    int64_t    audio_pos;       /* where it starts (its size word) */
    int64_t    audio_end;       /* and where the record ends */
    int64_t   *key_audio;       /* the audio sample each indexed key frame starts at */
    int        nb_key_audio;
    int64_t    data_start;      /* offset where video data begins */
    int64_t    data_end;        /* vid2: where the chunks stop */
    int        current_frame;
    int        frame_count;
    int64_t    audio_pts;
    int        has_audio;
    int        audio_stream_index;
    int64_t    next_chunk_pos;
    AVStream  *ast;
    /* For fla2: frame offsets */
    int64_t   *frame_offsets;
    int        nb_frames;
    /* Experimental: emit the whole fla2 payload from payload offset 2 as one
     * pre-byteswapped packet.  Probing all 8 fla2 samples shows the video
     * bitstream starts at payload+2 in NATURAL byte order (unlike MOC5/MOFLEX,
     * which are stored 16-bit byteswapped); the decoder always bswap16s its
     * input, so we pre-swap here to cancel that out.  With this, every sample
     * parses as an I-frame with quantizer 48-51. */
    int        fla2_whole;
    int        width, height;
    int        fla2_as_video;
    int        is_fla;          /* fla2/fla3/gvi3: Em-Flash movie, not a video bitstream */
    uint32_t   fla_seed;
    int64_t    fla_size;
    int        fla_raw;
    int        fla_data;        /* emit the SWF file as data instead of video */
    int        fla_frames;      /* frames to render, 0 = auto */
    AVBufferRef *fla_swf;       /* the movie: SWF file, or the bare payload with fla_raw */
} MOC3DemuxContext;

/* Container layout, validated against a 70-file corpus — every MOC2/fla2,
 * MOC3/fla2 and MOC3/gvi3 sample satisfies it exactly:
 *
 *   0   magic      "MOC2" or "MOC3"
 *   4   hdr_size   LE32  (varies: 64 on MOC2, 240/284/288/292 on MOC3 — do not
 *                        assume a fixed value, the old code hardcoded 240/256)
 *   8   tag        "fla2" | "fla3" | "gvi3" | "vid2" | "vid3"
 *   12  LE32       small count (8/10/14)
 *   16  header region, hdr_size bytes; its last 8 bytes are
 *          payload_size LE32 @ hdr_size+8, then a licence-date-looking LE32
 *   16+hdr_size  payload
 *
 * giving 16 + hdr_size + payload_size == filesize. */
/* Content types the Symbian players dispatch on besides fla2/gvi3 (Em-Flash)
 * and vid2/vid3/vxs1/wxs1 (video): fvhd is a video codec, mus1/Mus1 and
 * mus2/Mus2 are music.  The music is decoded when it is the sound of a vid3, vxs1
 * or wxs1 clip (mocmus1, mocmus2); as a file of its own, and fvhd, they are only
 * ARM code in the players, see doc/mobiclip_symbian_players.md.  They are
 * recognised so that the reason for refusing them can be given. */
static int moc3_unsupported_tag(uint32_t tag)
{
    return tag == MKTAG('f', 'v', 'h', 'd') || tag == MKTAG('m', 'u', 's', '1') ||
           tag == MKTAG('M', 'u', 's', '1') || tag == MKTAG('m', 'u', 's', '2') ||
           tag == MKTAG('M', 'u', 's', '2');
}

static int moc3_probe(const AVProbeData *p)
{
    uint32_t magic, tag, hdr_size;

    if (p->buf_size < 16)
        return 0;

    magic = AV_RL32(p->buf);
    if (magic != MKTAG('M', 'O', 'C', '3') && magic != MKTAG('M', 'O', 'C', '2') &&
        magic != MKTAG('M', 'O', 'R', '3') && magic != MKTAG('M', 'O', 'A', '3'))
        return 0;

    tag = AV_RL32(p->buf + 8);
    /* The Pixter Multimedia firmware dispatches fla2/fla3 and vid2/vid3 to the
     * same parser, so the version digit does not change the layout. */
    if (tag != MKTAG('f', 'l', 'a', '2') && tag != MKTAG('f', 'l', 'a', '3') &&
        tag != MKTAG('v', 'i', 'd', '2') && tag != MKTAG('v', 'i', 'd', '3') &&
        tag != MKTAG('g', 'v', 'i', '3') && tag != MKTAG('w', 'x', 's', '1') &&
        tag != MKTAG('v', 'x', 's', '1') &&
        !moc3_unsupported_tag(tag))
        return 0;

    hdr_size = AV_RL32(p->buf + 4);
    if (hdr_size < 16 || hdr_size > (1 << 20))
        return 0;

    return AVPROBE_SCORE_MAX;
}

/* Parse frame boundaries in the fla2 payload.
 *
 * WARNING: this heuristic is KNOWN WRONG and is kept only so the demuxer
 * produces something until the real framing is recovered.  It scans for
 * 0xd8 0x02 / 0xd9 0x02 believing those delimit frames; they do not.  Across
 * the corpus those byte pairs occur only 1-3 times per file (Christmas.mo has
 * exactly one in an 11.5 KB video), so this yields 1-3 "frames" for an entire
 * clip.  The 0xd8/0xd9 byte is simply what the first byte of a frame bitstream
 * encodes to (I-frame + flags + quantizer); the following 0x02 is incidental,
 * and the old player compares against no such constant anywhere.
 *
 * Real framing is still unknown — the leading hypothesis is
 * [variable-length size field][frame bitstream] per frame. */
static int moc3_parse_fla2_frames(AVFormatContext *s)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t payload_start = m->data_start;
    int64_t stream_size = avio_size(pb);
    int64_t payload_size;
    int64_t pos;
    int capacity = 32;
    int ret;

    if (stream_size < 0 || stream_size < payload_start)
        return AVERROR_INVALIDDATA;
    payload_size = stream_size - payload_start;
    if (payload_size <= 0 || payload_size > INT32_MAX)
        return AVERROR_INVALIDDATA;

    m->frame_offsets = av_malloc_array(capacity, sizeof(int64_t));
    if (!m->frame_offsets)
        return AVERROR(ENOMEM);

    /* Seek to payload start */
    ret = avio_seek(pb, payload_start, SEEK_SET);
    if (ret < 0)
        return ret;

    /* Read entire payload */
    uint8_t *payload = av_malloc(payload_size);
    if (!payload)
        return AVERROR(ENOMEM);

    ret = avio_read(pb, payload, payload_size);
    if (ret < payload_size) {
        av_free(payload);
        return ret < 0 ? ret : AVERROR_EOF;
    }

    /* Find frame boundaries */
    pos = 0;
    m->nb_frames = 0;

    while (pos < payload_size - 2) {
        /* Check for frame delimiter: 0xd8 0x02 or 0xd9 0x02 at pos+2 */
        if (pos + 3 < payload_size &&
            payload[pos + 2] == 0xd8 && payload[pos + 3] == 0x02) {
            /* Found frame start at pos */
            if (m->nb_frames >= capacity) {
                capacity *= 2;
                int64_t *new_offsets = av_realloc_array(m->frame_offsets, capacity, sizeof(int64_t));
                if (!new_offsets) {
                    av_free(payload);
                    return AVERROR(ENOMEM);
                }
                m->frame_offsets = new_offsets;
            }
            m->frame_offsets[m->nb_frames++] = payload_start + pos;
            /* Next frame starts at this delimiter */
            pos += 2;
        } else if (pos + 3 < payload_size &&
                   payload[pos + 2] == 0xd9 && payload[pos + 3] == 0x02) {
            if (m->nb_frames >= capacity) {
                capacity *= 2;
                int64_t *new_offsets = av_realloc_array(m->frame_offsets, capacity, sizeof(int64_t));
                if (!new_offsets) {
                    av_free(payload);
                    return AVERROR(ENOMEM);
                }
                m->frame_offsets = new_offsets;
            }
            m->frame_offsets[m->nb_frames++] = payload_start + pos;
            pos += 2;
        } else {
            pos++;
        }
    }

    /* If we found frames, add the end as a sentinel for the last frame's size */
    if (m->nb_frames > 0) {
        if (m->nb_frames >= capacity) {
            capacity++;
            int64_t *new_offsets = av_realloc_array(m->frame_offsets, capacity, sizeof(int64_t));
            if (!new_offsets) {
                av_free(payload);
                return AVERROR(ENOMEM);
            }
            m->frame_offsets = new_offsets;
        }
        m->frame_offsets[m->nb_frames++] = payload_start + payload_size;
    }

    av_free(payload);

    av_log(s, AV_LOG_DEBUG, "fla2: found %d frames\n", m->nb_frames - 1);
    return 0;
}

/* Em-Flash movie.  The Pixter Multimedia firmware XORs the payload with a
 * 32-bit Galois LFSR (polynomial 0xA3000000) seeded from the LE32 after the
 * payload size, one word at a time, little-endian.  The descrambled payload is
 * an SWF body: u16 frame count, then ordinary SWF tags.  The 16 bytes before
 * it carry the stage size in twips and the frame rate (8.8 fixed point), so a
 * plain SWF file can be rebuilt around it.
 * Returns the stage size, rate and frame count, and whether the movie has
 * scripts or buttons. */
static int moc3_load_fla(AVFormatContext *s, int *w, int *h, int *rate, int *nframes,
                         int *interactive)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t r = m->fla_seed;
    uint8_t hdr[32], *payload, *swf;
    int size, nbits = 1, len, total, ret, pos;

    {
        int64_t avail = avio_size(pb) - m->data_start;
        if (avail < 2 || m->fla_size < 2 || m->fla_size > (1 << 28))
            return AVERROR_INVALIDDATA;
        size = FFMIN(m->fla_size, avail);
    }
    if ((ret = avio_seek(pb, m->data_start - 16, SEEK_SET)) < 0)
        return ret;
    *w    = (int16_t)avio_rl16(pb);
    *h    = (int16_t)avio_rl16(pb);
    *rate = avio_rl16(pb);
    if ((ret = avio_seek(pb, m->data_start, SEEK_SET)) < 0)
        return ret;
    payload = av_malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!payload)
        return AVERROR(ENOMEM);
    ret = avio_read(pb, payload, size);
    if (ret < size) {
        av_free(payload);
        return ret < 0 ? ret : AVERROR_INVALIDDATA;
    }
    memset(payload + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    for (int i = 0; i + 4 <= size; i += 4) {
        AV_WL32(payload + i, AV_RL32(payload + i) ^ r);
        r = (r & 1) ? 0xA3000000u ^ (r >> 1) : r >> 1;
    }

    *nframes = AV_RL16(payload);
    /* scripts or buttons make a movie interactive: its length is open ended */
    *interactive = 0;
    for (pos = 2; pos + 2 <= size;) {
        int code = AV_RL16(payload + pos) >> 6, l = AV_RL16(payload + pos) & 63;
        pos += 2;
        if (l == 63) {
            if (pos + 4 > size)
                break;
            l = AV_RL32(payload + pos);
            pos += 4;
        }
        if (!code || l < 0 || l > size - pos)
            break;
        if (code == 12 || code == 7 || code == 34)
            *interactive = 1;
        pos += l;
    }

    if (m->fla_raw) {
        m->fla_swf = av_buffer_create(payload, size + AV_INPUT_BUFFER_PADDING_SIZE,
                                      av_buffer_default_free, NULL, 0);
        if (!m->fla_swf) {
            av_free(payload);
            return AVERROR(ENOMEM);
        }
        m->fla_swf->size = size;
        return 0;
    }

    while (nbits < 16 && ((FFMAX(*w, *h) >> (nbits - 1)) != 0))
        nbits++;
    {   /* RECT: 5 bit nbits, then xmin xmax ymin ymax; xmin = ymin = 0 */
        int vals[5] = { nbits, 0, *w, 0, *h };

        memset(hdr, 0, sizeof(hdr));
        pos = 0;
        for (int i = 0; i < 5; i++) {
            int n = i ? nbits : 5;
            for (int b = n - 1; b >= 0; b--, pos++)
                hdr[pos >> 3] |= ((vals[i] >> b) & 1) << (7 - (pos & 7));
        }
        len = (pos + 7) / 8;
    }
    AV_WL16(hdr + len, *rate);
    AV_WL16(hdr + len + 2, AV_RL16(payload));
    len += 4;

    total = 8 + len + size - 2;
    m->fla_swf = av_buffer_alloc(total + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!m->fla_swf) {
        av_free(payload);
        return AVERROR(ENOMEM);
    }
    swf = m->fla_swf->data;
    memcpy(swf, "FWS\x05", 4);
    AV_WL32(swf + 4, total);
    memcpy(swf + 8, hdr, len);
    memcpy(swf + 8 + len, payload + 2, size - 2);
    memset(swf + total, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    m->fla_swf->size = total;
    av_free(payload);
    return 0;
}

/* the longest audio chunk of mus2 blocks looked into: the real ones have 12 to 20 blocks at most */
#define MOC3_MUS2_MAX_CHUNK 1024

/* the samples per channel of an audio chunk, 0 if it is not whole blocks (the chunks of
 * mus2 may end with two bytes of padding).  A stereo chunk has the blocks of the channels
 * in turn.  mus1: 40 bytes make 256 samples.  mus2: 10, 12, 14 or 20 bytes, by two bits
 * of the second word, make 128; buf is only looked at for those. */
static int moc3_mus_samples(const uint8_t *buf, uint32_t len, int mus2, int channels)
{
    static const uint8_t size[4] = { 20, 14, 12, 10 };
    uint32_t blocks = 0;

    if (!mus2) {
        blocks = len / 40;
        if (len % 40 || blocks % channels)
            return 0;
        return blocks / channels * 256;
    }
    if (len > MOC3_MUS2_MAX_CHUNK)
        return 0;
    while (len >= 4) {
        uint32_t n = size[(AV_RL16(buf + 2) >> 12) & 3];

        if (n > len)
            return 0;
        buf += n;
        len -= n;
        blocks++;
    }
    /* less than a header is left: the padding to a multiple of four bytes */
    return blocks % channels ? 0 : blocks / channels * 128;
}

/* the audio of the record whose picture was just returned: a 32 bit length and that many
 * bytes at audio_pos, up to audio_end.  Returns the size of the packet, or 0 if the record
 * has no usable audio, when nothing was read. */
static int moc3_read_audio_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t len;
    int samples = 0, ret;

    m->audio_pending = 0;
    if (avio_seek(pb, m->audio_pos, SEEK_SET) < 0)
        return AVERROR_EOF;
    len = avio_rl32(pb);
    if (avio_feof(pb) || m->audio_end - m->audio_pos < 4 || len > m->audio_end - m->audio_pos - 4)
        return 0;
    if ((ret = av_get_packet(pb, pkt, len)) < 0)
        return ret;
    if (ret == len)
        samples = moc3_mus_samples(pkt->data, len, m->mus2, m->mus_channels);
    if (!samples) {
        av_packet_unref(pkt);
        return 0;
    }
    pkt->stream_index = 1;
    pkt->pts = pkt->dts = m->audio_pts;
    pkt->duration = samples;
    pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pos = m->audio_pos;
    m->audio_pts += samples;
    return ret;
}

/*
 * vid3 files (the "MOR3" ringtone clips) have no payload size where the other
 * types keep it.  The header region ends with eight LE32 words instead:
 *
 *   0   width         (at most 240, a multiple of 8)
 *   4   height        (a multiple of 8)
 *   8   frame rate    8.8 fixed point
 *   12  the file size minus 288, where a signature-looking trailer starts
 *   16  a word of unknown meaning (5632 and 8668 in the files seen)
 *   20  the size of the largest audio chunk (120 in the files seen, 0 if there is no audio),
 *   24  and two more words (96 and 1 in the files seen)
 *
 * followed by one record per frame:
 *
 *   0   size       LE32, of the rest of the record
 *   4   two LE32, minus the offset of the first record (0 in the first)
 *   12  frame number
 *   16  size of the picture, LE32
 *   20  the picture: the two LE32 sizes that start a mocvid3 picture, then the rest of it
 *   ..  audio: a LE32 length (80 or 120) and that many bytes, 2 or 3 blocks of mus1
 *
 * and finally a record whose size is 0.
 */
static int moc3_read_vid3_header(AVFormatContext *s, AVStream *vst, uint32_t hdr_size)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t w, h, rate, audio;

    if (avio_seek(pb, hdr_size, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    w    = avio_rl32(pb);
    h    = avio_rl32(pb);
    rate = avio_rl32(pb);
    if (avio_feof(pb) || !w || w > 240 || (w & 7) || !h || h > 2048 || (h & 7) ||
        !rate || rate > 255 << 8) {
        av_log(s, AV_LOG_ERROR, "invalid vid3 header (%ux%u, rate %u/256)\n", w, h, rate);
        return AVERROR_INVALIDDATA;
    }
    avio_skip(pb, 8);
    audio = avio_rl32(pb);
    if (avio_feof(pb))
        return AVERROR_INVALIDDATA;

    m->is_vid3        = 1;
    m->data_start     = hdr_size + 32;
    m->next_chunk_pos = m->data_start;
    vst->codecpar->codec_id = AV_CODEC_ID_MOCVID3;
    vst->codecpar->width    = w;
    vst->codecpar->height   = h;
    avpriv_set_pts_info(vst, 64, 256, rate);
    if (audio) {
        /* the sound is mus1 cut to 16000 Hz: 2 or 3 blocks of 256 samples to a picture of 25
         * a second, which no header word says */
        AVStream *ast = avformat_new_stream(s, NULL);

        if (!ast)
            return AVERROR(ENOMEM);
        m->mus_channels = 1;
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = AV_CODEC_ID_MOCMUS1;
        ast->codecpar->sample_rate = 16000;
        av_channel_layout_default(&ast->codecpar->ch_layout, 1);
        avpriv_set_pts_info(ast, 64, 1, 16000);
        ast->start_time = 0;
    }
    return 0;
}

static int moc3_read_vid3_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t pos = m->next_chunk_pos;
    uint32_t size, frame, cs;
    int ret;

    if (m->audio_pending && (ret = moc3_read_audio_packet(s, pkt)) != 0)
        return ret;
    if (avio_seek(pb, pos, SEEK_SET) < 0)
        return AVERROR_EOF;
    size = avio_rl32(pb);
    avio_skip(pb, 8);
    frame = avio_rl32(pb);
    cs    = avio_rl32(pb);
    if (avio_feof(pb) || !size)
        return AVERROR_EOF;
    if (size < 12 || cs < 8 || cs > size - 4 || frame != m->current_frame)
        return AVERROR_INVALIDDATA;

    ret = av_get_packet(pb, pkt, cs);
    if (ret < 0)
        return ret;
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = m->current_frame;
    pkt->duration = 1;
    if (!m->current_frame)
        pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pos = pos;
    m->current_frame++;
    m->next_chunk_pos = pos + 16 + (int64_t)size;
    if (m->mus_channels) {
        m->audio_pending = 1;
        m->audio_pos     = pos + 20 + cs;
        m->audio_end     = m->next_chunk_pos;
    }
    return ret;
}

/*
 * vid2 clips (MOC3 files with the tag "vid2") hold the same codec as vid3, mocvid3, in
 * another layout.  The header region ends with LE32 words:
 *
 *   0   width         (at most 240, a multiple of 8)
 *   4   height        (a multiple of 8)
 *   8   a word of unknown meaning (545 in the file seen; the clip has 372 pictures)
 *   12  the file size minus 280, where a signature-looking trailer starts
 *   16  a word of unknown meaning (9960)
 *   20  a word of unknown meaning (1536); there is sound if it is not 0
 *
 * followed by one record per picture, the first one starting with word 6:
 *
 *   0   size        LE32, of the record less 12
 *   4   minus the offset of this record from the first one, LE32 (0 in the first)
 *   8   LE32, the size of the record plus 12 in most of them (not used)
 *   12  size of the picture, LE32
 *   16  the picture: a mocvid3 picture (the two LE32 sizes, then the streams)
 *   ..  sound: a LE32 length (80 or 120, alternately) and that many bytes, 2 or 3 blocks
 *       of mus1 at 16000 Hz, which make the 25 pictures a second
 *
 * Every record ends with the sound, and the next one follows directly.  The records stop
 * before the trailer.
 */
static int moc3_read_vid2_header(AVFormatContext *s, AVStream *vst, uint32_t hdr_size)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t w, h, end, audio;

    if (avio_seek(pb, hdr_size, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    w = avio_rl32(pb);
    h = avio_rl32(pb);
    avio_skip(pb, 4);
    end = avio_rl32(pb);
    avio_skip(pb, 4);
    audio = avio_rl32(pb);
    if (avio_feof(pb) || !w || w > 240 || (w & 7) || !h || h > 2048 || (h & 7)) {
        av_log(s, AV_LOG_ERROR, "invalid vid2 header (%ux%u)\n", w, h);
        return AVERROR_INVALIDDATA;
    }

    m->data_start     = hdr_size + 24;
    m->next_chunk_pos = m->data_start;
    m->data_end       = (int64_t)end + 280;
    vst->codecpar->codec_id = AV_CODEC_ID_MOCVID3;
    vst->codecpar->width    = w;
    vst->codecpar->height   = h;
    avpriv_set_pts_info(vst, 64, 1, 25);
    if (h > w) {
        /* a landscape film turned a quarter turn anticlockwise, as in the wxs1 clips for the
         * portrait screens: the pixels are what the player makes, so say how to turn them back */
        AVPacketSideData *sd = av_packet_side_data_new(&vst->codecpar->coded_side_data,
                                                       &vst->codecpar->nb_coded_side_data,
                                                       AV_PKT_DATA_DISPLAYMATRIX,
                                                       9 * sizeof(int32_t), 0);
        if (!sd)
            return AVERROR(ENOMEM);
        av_display_rotation_set((int32_t *)sd->data, -90);
    }
    if (audio) {
        AVStream *ast = avformat_new_stream(s, NULL);

        if (!ast)
            return AVERROR(ENOMEM);
        m->mus_channels = 1;
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = AV_CODEC_ID_MOCMUS1;
        ast->codecpar->sample_rate = 16000;
        av_channel_layout_default(&ast->codecpar->ch_layout, 1);
        avpriv_set_pts_info(ast, 64, 1, 16000);
        ast->start_time = 0;
    }
    return 0;
}

static int moc3_read_vid2_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t pos = m->next_chunk_pos;
    uint32_t size, cs;
    int ret;

    if (m->audio_pending && (ret = moc3_read_audio_packet(s, pkt)) != 0)
        return ret;
    if (pos + 16 > m->data_end || avio_seek(pb, pos, SEEK_SET) < 0)
        return AVERROR_EOF;
    size = avio_rl32(pb);
    avio_skip(pb, 8);
    cs   = avio_rl32(pb);
    if (avio_feof(pb) || size < 16 || size > m->data_end - pos - 12)
        return AVERROR_EOF;             /* the trailer */
    if (cs < 8 || cs > size - 4)
        return AVERROR_INVALIDDATA;

    ret = av_get_packet(pb, pkt, cs);
    if (ret < 0)
        return ret;
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = m->current_frame;
    pkt->duration = 1;
    if (!m->current_frame)
        pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pos = pos;
    m->current_frame++;
    m->next_chunk_pos = pos + 12 + (int64_t)size;
    if (m->mus_channels) {
        m->audio_pending = 1;
        m->audio_pos     = pos + 16 + cs;
        m->audio_end     = m->next_chunk_pos;
    }
    return ret;
}

/*
 * wxs1 clips hold the MobiClip video of the Symbian, Windows Mobile and Palm OS
 * players.  The header region ends like the vid3 one, with nine LE32 words:
 *
 *   0   width         (a multiple of 16)
 *   4   height        (a multiple of 16)
 *   8   frame rate    8.8 fixed point
 *   12  number of frames
 *   16  flags (1, or 0x8501 in the Symbian clips)
 *   20  the file size minus 292 or so, where a trailer starts
 *   24  a word of unknown meaning
 *   28  the tag of the audio: "mus1" or "Mus1" (stereo), 44100 Hz, or "mus2" or "Mus2", 16000 Hz
 *   32  the size of the longest audio chunk
 *
 * followed by one record per frame, laid out like the vid3 ones:
 *
 *   0   size       LE32, of the rest of the record
 *   4   two LE32, minus the size of the record before and a distance that falls
 *       by that size from record to record (the first one has 0 and the distance)
 *   12  frame number
 *   16  size of the picture, LE32
 *   20  the picture, a MobiClip bitstream, then the audio
 *
 * and finally a record whose size is 0.  The pictures are the bitstream of the
 * mobiclip decoder (see mocwxs1 in libavcodec/mobiclip.c for the differences).
 * The key frames are not only the first one: the clips have them every few seconds, and
 * the header reads the records once to index them for seeking.
 */
/*
 * vxs1 clips are laid out the same way with one more word in the header, the
 * quantizer index of the video (28 in the one known clip), at offset 28 where the
 * audio tag of wxs1 is; the tag moves to 32 and the records start at 40.  The
 * pictures are the frames of the GBA Video codec (see mocvxs1).  Nothing in a
 * picture says whether it is a key frame, so only the first is flagged and a seek
 * goes back to the start.
 */

static int moc3_read_wxs1_header(AVFormatContext *s, AVStream *vst, uint32_t hdr_size,
                                 int vxs1)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t w, h, rate, frames, tag;

    if (avio_seek(pb, hdr_size, SEEK_SET) < 0)
        return AVERROR_INVALIDDATA;
    w      = avio_rl32(pb);
    h      = avio_rl32(pb);
    rate   = avio_rl32(pb);
    frames = avio_rl32(pb);
    if (avio_feof(pb) || !w || w > 2048 || (w & 15) || !h || h > 2048 || (h & 15) ||
        !rate || rate > 255 << 8 || !frames || frames > (1 << 24)) {
        av_log(s, AV_LOG_ERROR, "invalid %cxs1 header (%ux%u, rate %u/256, %u frames)\n",
               vxs1 ? 'v' : 'w', w, h, rate, frames);
        return AVERROR_INVALIDDATA;
    }

    m->is_wxs1        = !vxs1;
    m->is_vxs1        = vxs1;
    m->mus_channels   = 0;
    m->audio_pending  = 0;
    m->audio_pts      = 0;
    m->frame_count    = frames;
    m->data_start     = hdr_size + (vxs1 ? 40 : 36);
    m->next_chunk_pos = m->data_start;
    vst->codecpar->codec_id = vxs1 ? AV_CODEC_ID_MOCVXS1 : AV_CODEC_ID_MOCWXS1;
    if (vxs1) {
        uint32_t quant;
        int ret;

        avio_skip(pb, 12);
        quant = avio_rl32(pb);
        if (avio_feof(pb) || !quant || quant > 255) {
            av_log(s, AV_LOG_ERROR, "invalid vxs1 quantizer %u\n", quant);
            return AVERROR_INVALIDDATA;
        }
        if ((ret = ff_alloc_extradata(vst->codecpar, 4)) < 0)
            return ret;
        AV_WL32(vst->codecpar->extradata, quant);
    } else {
        avio_skip(pb, 12);
    }
    tag = avio_rl32(pb);
    if (avio_feof(pb))
        return AVERROR_INVALIDDATA;
    if (tag == MKTAG('m', 'u', 's', '1') || tag == MKTAG('M', 'u', 's', '1') ||
        tag == MKTAG('m', 'u', 's', '2') || tag == MKTAG('M', 'u', 's', '2')) {
        AVStream *ast = avformat_new_stream(s, NULL);

        if (!ast)
            return AVERROR(ENOMEM);
        m->mus2         = (tag & 0xFF000000) == 0x32000000;
        m->mus_channels = (tag & 0xFF) == 'M' ? 2 : 1;
        ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        ast->codecpar->codec_id    = m->mus2 ? AV_CODEC_ID_MOCMUS2 : AV_CODEC_ID_MOCMUS1;
        ast->codecpar->sample_rate = m->mus2 ? 16000 : 44100;
        av_channel_layout_default(&ast->codecpar->ch_layout, m->mus_channels);
        avpriv_set_pts_info(ast, 64, 1, ast->codecpar->sample_rate);
        ast->start_time = 0;
    }
    vst->codecpar->width    = w;
    vst->codecpar->height   = h;
    vst->nb_frames          = frames;
    avpriv_set_pts_info(vst, 64, 256, rate);
    vst->duration           = frames;

    /* The clips made for the portrait screens (176x208) hold a landscape film turned a
     * quarter turn anticlockwise: text and the logo burnt into the picture read from the
     * bottom up, where the ringtones cut from the same films (vid3, 176x160) and the
     * clips for landscape screens are upright.  The pixels are what the player's code
     * makes, so say how to turn them back and leave them alone. */
    if (h > w) {
        AVPacketSideData *sd = av_packet_side_data_new(&vst->codecpar->coded_side_data,
                                                       &vst->codecpar->nb_coded_side_data,
                                                       AV_PKT_DATA_DISPLAYMATRIX,
                                                       9 * sizeof(int32_t), 0);
        if (!sd)
            return AVERROR(ENOMEM);
        av_display_rotation_set((int32_t *)sd->data, -90);
    }

    /* The records are not indexed, so walk them once to find the key frames:
     * the first bit of a picture says (the 16 bit words are little endian). */
    if (vxs1) {
        int64_t zero = 0;

        av_add_index_entry(vst, m->data_start, 0, 0, 0, AVINDEX_KEYFRAME);
        if (!av_dynarray2_add((void **)&m->key_audio, &m->nb_key_audio, sizeof(zero),
                              (const uint8_t *)&zero))
            return AVERROR(ENOMEM);
    } else if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
        int64_t pos = m->data_start, samples = 0;

        for (uint32_t i = 0; i < frames; i++) {
            uint32_t size, frame, cs;
            uint8_t first[2];

            if (avio_seek(pb, pos, SEEK_SET) < 0)
                break;
            size = avio_rl32(pb);
            avio_skip(pb, 8);
            frame = avio_rl32(pb);
            cs    = avio_rl32(pb);
            if (avio_read(pb, first, 2) != 2 || size < 4 || frame != i || cs < 2 || cs > size - 4)
                break;
            if (first[1] & 0x80) {
                if (av_add_index_entry(vst, pos, i, 0, 0, AVINDEX_KEYFRAME) < 0 ||
                    !av_dynarray2_add((void **)&m->key_audio, &m->nb_key_audio, sizeof(samples),
                                      (const uint8_t *)&samples))
                    return AVERROR(ENOMEM);
            }
            if (m->mus_channels && size - 4 - cs >= 4) {
                uint8_t chunk[MOC3_MUS2_MAX_CHUNK];
                uint32_t len;

                if (avio_seek(pb, pos + 20 + cs, SEEK_SET) < 0)
                    break;
                len = avio_rl32(pb);
                if (len <= size - 8 - cs) {
                    if (m->mus2) {
                        if (len > sizeof(chunk) || avio_read(pb, chunk, len) != len)
                            len = 0;
                    }
                    samples += moc3_mus_samples(chunk, len, m->mus2, m->mus_channels);
                }
            }
            pos += 16 + (int64_t)size;
        }
        if (avio_seek(pb, m->data_start, SEEK_SET) < 0)
            return AVERROR_INVALIDDATA;
    }
    return 0;
}

static int moc3_read_wxs1_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t pos = m->next_chunk_pos;
    uint32_t size, frame, cs;
    int ret;

    if (m->audio_pending) {
        if ((ret = moc3_read_audio_packet(s, pkt)) != 0)
            return ret;
        pos = m->next_chunk_pos;
    }

    if (m->current_frame >= m->frame_count || avio_seek(pb, pos, SEEK_SET) < 0)
        return AVERROR_EOF;
    size = avio_rl32(pb);
    avio_skip(pb, 8);
    frame = avio_rl32(pb);
    cs    = avio_rl32(pb);
    if (avio_feof(pb) || !size)
        return AVERROR_EOF;
    if (size < 4 || !cs || cs > size - 4 || frame != m->current_frame)
        return AVERROR_INVALIDDATA;

    ret = av_get_packet(pb, pkt, cs);
    if (ret < 0)
        return ret;
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = m->current_frame;
    pkt->duration = 1;
    /* the first bit of the picture, the 16 bit words are little endian */
    if (m->is_vxs1 ? !m->current_frame : pkt->size >= 2 && (pkt->data[1] & 0x80))
        pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pos = pos;
    m->current_frame++;
    m->next_chunk_pos = pos + 16 + (int64_t)size;
    if (m->mus_channels) {
        m->audio_pending = 1;
        m->audio_pos     = pos + 20 + cs;
        m->audio_end     = m->next_chunk_pos;
    }
    return ret;
}

static int moc3_read_header(AVFormatContext *s)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t magic, tag;
    uint32_t hdr_size;
    int64_t video_data_start;
    int ret;

    /* Video stream */
    AVStream *vst = avformat_new_stream(s, NULL);
    if (!vst)
        return AVERROR(ENOMEM);

    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id   = AV_CODEC_ID_MOBICLIP;

    /* Read magic (MOC2, MOC3, MOR3 and MOA3 share this container) */
    magic = avio_rl32(pb); /* "MOC2" / "MOC3" / "MOR3" / "MOA3" */
    hdr_size = avio_rl32(pb);
    tag = avio_rl32(pb);
    if (hdr_size < 16 || hdr_size > (1 << 20))
        return AVERROR_INVALIDDATA;
    if (moc3_unsupported_tag(tag)) {
        av_log(s, AV_LOG_ERROR,
               "MobiClip %c%c%c%c clip of type '%c%c%c%c' is recognised, but its codec is not "
               "implemented (it only exists as ARM code in the Symbian players)\n",
               (char)magic, (char)(magic >> 8), (char)(magic >> 16), (char)(magic >> 24),
               (char)tag, (char)(tag >> 8), (char)(tag >> 16), (char)(tag >> 24));
        return AVERROR_PATCHWELCOME;
    }

    m->is_vid2 = tag == MKTAG('v', 'i', 'd', '2');
    /* gvi3 is the same scrambled SWF body as fla2/fla3 (every sample descrambles
     * to a clean tag stream), not a video bitstream. */
    m->is_fla  = (tag == MKTAG('f', 'l', 'a', '2') || tag == MKTAG('f', 'l', 'a', '3') ||
                  tag == MKTAG('g', 'v', 'i', '3')) &&
                 !m->fla2_as_video;
    m->current_frame = 0;
    m->frame_count = 0;
    m->has_audio = 0;
    m->audio_stream_index = -1;
    m->next_chunk_pos = 0;
    m->frame_offsets = NULL;
    m->nb_frames = 0;

    if (tag == MKTAG('v', 'i', 'd', '3'))
        return moc3_read_vid3_header(s, vst, hdr_size);
    if (m->is_vid2)
        return moc3_read_vid2_header(s, vst, hdr_size);
    if (tag == MKTAG('w', 'x', 's', '1') || tag == MKTAG('v', 'x', 's', '1'))
        return moc3_read_wxs1_header(s, vst, hdr_size, tag == MKTAG('v', 'x', 's', '1'));

    /* field1 (8/10/14), then the hdr_size-byte header region.  Most of that
     * region is a constant licence blob (byte-identical across files); only its
     * final 8 bytes are per-file: payload_size LE32 then a date-looking LE32.
     * hdr_size is NOT fixed (64 on MOC2, 240/284/288/292 on MOC3), so seek by
     * hdr_size rather than by hardcoded region sizes. */
    avio_skip(pb, 4);

    /* Resolution/fps have not been located in the header yet; the values below
     * are placeholders (they match the a/ sample set). */
    vst->codecpar->width  = m->width  > 0 ? m->width  : 400;
    vst->codecpar->height = m->height > 0 ? m->height : 240;
    avpriv_set_pts_info(vst, 64, 1, 25); /* default 25fps */

    /* Skip padding to align to header size */
    int64_t cur = avio_tell(pb);
    /* Fixed prologue is 16 bytes — magic(4) + hdr_size(4) + tag(4) + LE32(4) —
     * followed by hdr_size bytes of header region.  For fla2 hdr_size is 240,
     * so the payload starts at 0x100 (the payload-size LE32 sits at 0xf8, the
     * last 8 bytes of the header region). */
    video_data_start = 16 + hdr_size;
    if (cur < video_data_start)
        avio_skip(pb, video_data_start - cur);

    m->data_start = video_data_start;

    {   /* Validate the container identity: 16 + hdr_size + payload_size == filesize.
         * Holds for every MOC2/fla2, MOC3/fla2 and MOC3/gvi3 sample in the corpus. */
        int64_t fsize = avio_size(pb);
        int64_t save  = avio_tell(pb);
        if (fsize > 0 && avio_seek(pb, 8 + (int64_t)hdr_size, SEEK_SET) >= 0) {
            uint32_t payload_size = avio_rl32(pb);
            m->fla_size = payload_size;
            m->fla_seed = avio_rl32(pb);
            if ((int64_t)video_data_start + payload_size != fsize)
                av_log(s, AV_LOG_WARNING,
                       "moc3: size mismatch — 16+%u+%u = %"PRId64" but file is %"PRId64"\n",
                       hdr_size, payload_size,
                       (int64_t)video_data_start + payload_size, fsize);
            avio_seek(pb, save, SEEK_SET);
        }
    }

    if (m->is_fla) {
        int w, h, rate, interactive, nframes;

        ret = moc3_load_fla(s, &w, &h, &rate, &nframes, &interactive);
        if (ret < 0)
            return ret;
        if (m->fla_raw || m->fla_data) {
            vst->codecpar->codec_type = AVMEDIA_TYPE_DATA;
            vst->codecpar->codec_id   = AV_CODEC_ID_BIN_DATA;
            vst->codecpar->width      = 0;
            vst->codecpar->height     = 0;
            m->nb_frames = 1;
            return 0;
        }
        if (w <= 0 || h <= 0)
            return AVERROR_INVALIDDATA;
        if (rate <= 0)
            rate = 12 << 8;
        /* a movie that waits for input gets 30 seconds unless told otherwise */
        nframes = m->fla_frames ? m->fla_frames :
                  interactive ? (int)(30LL * rate / 256) : FFMAX(nframes, 1);
        /* the movie travels as extradata, packets only say which frame to show */
        ret = ff_alloc_extradata(vst->codecpar, m->fla_swf->size);
        if (ret < 0)
            return ret;
        memcpy(vst->codecpar->extradata, m->fla_swf->data, m->fla_swf->size);
        av_buffer_unref(&m->fla_swf);
        vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vst->codecpar->codec_id   = AV_CODEC_ID_EMFLASH;
        vst->codecpar->width      = m->width  > 0 ? m->width  : (w + 10) / 20;
        vst->codecpar->height     = m->height > 0 ? m->height : (h + 10) / 20;
        avpriv_set_pts_info(vst, 64, 256, rate);
        vst->nb_frames = nframes;
        vst->duration  = nframes;
        m->nb_frames   = nframes;
        return 0;
    }

    /* fla2: raw bitstream, parse frame boundaries */
    ret = moc3_parse_fla2_frames(s);
    if (ret < 0)
        return ret;

    return 0;
}

static int moc3_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOC3DemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int ret;

    if (m->is_vid3)
        return moc3_read_vid3_packet(s, pkt);
    if (m->is_wxs1 || m->is_vxs1)
        return moc3_read_wxs1_packet(s, pkt);

    if (m->is_vid2)
        return moc3_read_vid2_packet(s, pkt);

    if (m->is_fla) {
        if (m->current_frame >= m->nb_frames)
            return AVERROR_EOF;
        if (m->fla_swf) {               /* fla_data / fla_raw: the file itself */
            pkt->buf = av_buffer_ref(m->fla_swf);
            if (!pkt->buf)
                return AVERROR(ENOMEM);
            pkt->data = m->fla_swf->data;
            pkt->size = m->fla_swf->size;
        } else {                        /* rendering: the frame number */
            ret = av_new_packet(pkt, 4);
            if (ret < 0)
                return ret;
            AV_WL32(pkt->data, m->current_frame);
        }
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = m->current_frame;
        pkt->duration = 1;
        pkt->flags |= AV_PKT_FLAG_KEY;
        m->current_frame++;
        return 0;
    } else {
        /* fla2: raw bitstream with frame boundaries */
        if (m->fla2_whole) {
            int64_t end;
            int size, ret2;
            if (m->current_frame)
                return AVERROR_EOF;
            avio_seek(pb, 0, SEEK_END);
            end = avio_tell(pb);
            size = (int)(end - (m->data_start + 2));
            if (size <= 0)
                return AVERROR_EOF;
            avio_seek(pb, m->data_start + 2, SEEK_SET);
            ret2 = av_get_packet(pb, pkt, size);
            if (ret2 < 0)
                return ret2;
            /* pre-swap so the decoder's unconditional bswap16 restores natural order */
            for (int i = 0; i + 1 < pkt->size; i += 2)
                FFSWAP(uint8_t, pkt->data[i], pkt->data[i + 1]);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = 0;
            pkt->duration = 1;
            pkt->flags |= AV_PKT_FLAG_KEY;
            m->current_frame++;
            return ret2;
        }
        if (m->current_frame >= m->nb_frames - 1)
            return AVERROR_EOF;

        int64_t frame_start = m->frame_offsets[m->current_frame];
        int64_t frame_end   = m->frame_offsets[m->current_frame + 1];
        int frame_size = (int)(frame_end - frame_start);

        ret = avio_seek(pb, frame_start, SEEK_SET);
        if (ret < 0)
            return ret;

        ret = av_get_packet(pb, pkt, frame_size);
        if (ret < 0)
            return ret;

        pkt->stream_index = 0;
        pkt->pts = m->current_frame;
        pkt->dts = m->current_frame;
        pkt->duration = 1;

        /* Keyframe detection: after bswap16, first bit of frame is I-frame flag.
         * In raw bytes, this is bit 7 of byte 1. */
        if (pkt->size >= 2 && (pkt->data[1] & 0x80))
            pkt->flags |= AV_PKT_FLAG_KEY;

        m->current_frame++;
        return ret;
    }
}

static int moc3_read_seek(AVFormatContext *s, int stream_index, int64_t timestamp, int flags)
{
    MOC3DemuxContext *m = s->priv_data;

    if (m->is_wxs1 || m->is_vxs1) {
        /* back to the key frame at or before the timestamp, from the index made in
         * the header; the first frame is always one */
        AVStream *st = s->streams[0];
        const AVIndexEntry *e = NULL;
        int idx;

        if (stream_index > 0 && stream_index < s->nb_streams)
            timestamp = av_rescale_q(timestamp, s->streams[stream_index]->time_base, st->time_base);
        idx = av_index_search_timestamp(st, timestamp, flags | AVSEEK_FLAG_BACKWARD);

        if (idx >= 0)
            e = avformat_index_get_entry(st, idx);
        m->audio_pending = 0;
        if (e) {
            m->current_frame  = e->timestamp;
            m->next_chunk_pos = e->pos;
            m->audio_pts      = idx < m->nb_key_audio ? m->key_audio[idx] : 0;
        } else if (timestamp <= 0 || !avformat_index_get_entries_count(st)) {
            m->current_frame  = 0;
            m->next_chunk_pos = m->data_start;
            m->audio_pts      = 0;
        } else {
            return AVERROR(EINVAL);
        }
        return 0;
    }
    if (m->is_vid3 || m->is_vid2) {
        /* the records are not indexed: only a rewind is possible */
        if (timestamp > 0)
            return AVERROR(ENOSYS);
        m->current_frame  = 0;
        m->next_chunk_pos = m->data_start;
        m->audio_pending  = 0;
        m->audio_pts      = 0;
        return 0;
    }
    if (m->is_fla) {
        /* the decoder replays the movie up to the frame a packet names */
        m->current_frame = av_clip64(timestamp, 0, FFMAX(m->nb_frames - 1, 0));
        return 0;
    } else {
        /* fla2: seek to frame */
        int frame = (int)timestamp;
        if (frame < 0 || frame >= m->nb_frames - 1)
            return AVERROR(EINVAL);

        int64_t frame_start = m->frame_offsets[frame];
        int64_t ret = avio_seek(s->pb, frame_start, SEEK_SET);
        if (ret < 0)
            return ret;

        m->current_frame = frame;
        return 0;
    }
}

static int moc3_read_close(AVFormatContext *s)
{
    MOC3DemuxContext *m = s->priv_data;
    av_free(m->frame_offsets);
    av_freep(&m->key_audio);
    av_buffer_unref(&m->fla_swf);
    return 0;
}

#define OFFSET(x) offsetof(MOC3DemuxContext, x)
static const AVOption moc3_options[] = {
    { "fla2_whole", "emit whole fla2 payload from offset 2 as one pre-swapped packet (experimental)",
      OFFSET(fla2_whole), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, AV_OPT_FLAG_DECODING_PARAM },
    { "fla2_as_video", "treat fla2/fla3 as a MobiClip video bitstream (legacy; they are Em-Flash movies)",
      OFFSET(fla2_as_video), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, AV_OPT_FLAG_DECODING_PARAM },
    { "fla_data", "emit fla2/fla3 movies as a complete SWF file on a data stream instead of rendering them",
      OFFSET(fla_data), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, AV_OPT_FLAG_DECODING_PARAM },
    { "fla_raw", "emit the descrambled fla2/fla3 payload as is on a data stream",
      OFFSET(fla_raw), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, AV_OPT_FLAG_DECODING_PARAM },
    { "fla_frames", "number of fla2/fla3 frames to render (0 = the movie length, 30 s if it is interactive)",
      OFFSET(fla_frames), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, AV_OPT_FLAG_DECODING_PARAM },
    { "video_width",  "override the picture width (fla2/fla3: render size)",
      OFFSET(width),  AV_OPT_TYPE_INT, {.i64 = 0}, 0, 4096, AV_OPT_FLAG_DECODING_PARAM },
    { "video_height", "override the picture height (fla2/fla3: render size)",
      OFFSET(height), AV_OPT_TYPE_INT, {.i64 = 0}, 0, 4096, AV_OPT_FLAG_DECODING_PARAM },
    { NULL },
};

static const AVClass moc3_demuxer_class = {
    .class_name = "moc3",
    .item_name  = av_default_item_name,
    .option     = moc3_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_moc3_demuxer = {
    .p.name           = "moc3",
    .p.long_name      = "MobiClip MOC2/MOC3 (fla2/gvi3/vid2)",
    .read_probe       = moc3_probe,
    .read_header      = moc3_read_header,
    .read_packet      = moc3_read_packet,
    .read_seek        = moc3_read_seek,
    .read_close       = moc3_read_close,
    .priv_data_size   = sizeof(MOC3DemuxContext),
    .p.extensions     = "mo",
    .p.flags          = AVFMT_GENERIC_INDEX,
    .p.priv_class     = &moc3_demuxer_class,
};