/*
 * GBA Video (VX++) cartridge muxer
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
 * Replaces one movie of a retail GBA Video cartridge (the layout gbavx.c
 * reads) with a new one and writes the whole cartridge out.
 *
 * The player is not ours to write: it lives in the retail ROM, finds its
 * movies by absolute address, and knows how to draw the menu. So the cartridge
 * is an input, named with -base_rom, and the movie to replace with -resource,
 * numbered as the demuxer numbers them. The new movie starts at the old
 * one's address, keeps its picture size, and has to fit the room the old one
 * took (up to the next movie, or its own end). The header, chapter table and
 * seek table are rewritten to match; nothing else in the ROM is touched.
 *
 * A movie is a 0x38 byte header, the video bitstream (byte swapped 16 bit
 * words), the audio region (3124 byte codebook, then AFrames), a 0x200 byte
 * chapter table and the seek table, each 0x200 aligned. The video packets are
 * the gba_vx encoder's segments, laid end to end at the bit level; each seek
 * entry is {first frame, video bit, audio byte, 0}. Audio and video seek
 * together, so a segment is a multiple of 7 frames (128 AFrames of 128 samples
 * cover 7 frames at 16384 Hz) and opens with an intra AFrame.
 */

#include <limits.h>

#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavcodec/gba_vx.h"
#include "avformat.h"
#include "avio.h"
#include "mux.h"

#define VX_HEADER_SIZE          0x38
#define VX_ALIGN                0x200
#define VX_AUDIO_EXTRADATA_SIZE (3 * 64 * 8 * 2 + 8 * 2 + 8 * 4 + 4)
#define VX_FRAMES_PER_SECOND    7
#define AFRAMES_PER_7_FRAMES    128

typedef struct GBAVXMuxContext {
    const AVClass *class;
    char *base_rom;
    int resource;

    int video_idx, audio_idx;
    AVPacket **vq; int nvq, cvq;
    AVPacket **aq; int naq, caq;
    uint8_t *codebook;

    uint8_t *rom;
    int64_t rom_size;
    int64_t st_off;             /* where the movie to replace starts */
    int64_t capacity;           /* bytes it may take */
    uint8_t header[VX_HEADER_SIZE];
    uint32_t width, height, sample_rate;
} GBAVXMuxContext;

/* the demuxer's own test of a stream header (libavformat/gbavx.c) */
static int header_ok(const uint8_t *h, int64_t off, int64_t filesize)
{
    const uint32_t w = AV_RL32(h + 8), ht = AV_RL32(h + 12);
    const uint32_t frames = AV_RL32(h + 4), rate = AV_RL32(h + 0x18);
    const uint32_t audio = AV_RL32(h + 0x1c), chapter = AV_RL32(h + 0x20);
    const uint32_t seek = AV_RL32(h + 0x28), nseek = AV_RL32(h + 0x2c);

    return w >= 16 && w <= 240 && !(w % 16) &&
           ht >= 16 && ht <= 240 && !(ht % 16) &&
           frames > 0 && frames < (1 << 20) &&
           rate >= 4000 && rate <= 48000 &&
           nseek > 0 && nseek < (1 << 16) &&
           audio > VX_HEADER_SIZE &&
           (int64_t)audio + VX_AUDIO_EXTRADATA_SIZE <= chapter &&
           seek > audio && off + chapter <= filesize;
}

static int find_movie(AVFormatContext *s)
{
    GBAVXMuxContext *c = s->priv_data;
    int64_t pos = 0;
    int idx = 0;

    while (pos + VX_HEADER_SIZE <= c->rom_size) {
        const uint8_t *h = c->rom + pos;

        if ((AV_RL32(h) != GBA_VX_MAGIC_VXPP && AV_RL32(h) != GBA_VX_MAGIC_VXGB) ||
            !header_ok(h, pos, c->rom_size)) {
            pos += 4;
            continue;
        }
        if (idx == c->resource) {
            const int64_t end = FFALIGN((int64_t)AV_RL32(h + 0x28) +
                                        16LL * AV_RL32(h + 0x2c), VX_ALIGN);
            if (AV_RL32(h) != GBA_VX_MAGIC_VXPP) {
                av_log(s, AV_LOG_ERROR, "movie %d is VXGB; only VX++ is written\n", idx);
                return AVERROR(EINVAL);
            }
            if (pos + end > c->rom_size)
                return AVERROR_INVALIDDATA;
            c->st_off   = pos;
            c->capacity = end;
            memcpy(c->header, h, VX_HEADER_SIZE);
            c->width       = AV_RL32(h + 8);
            c->height      = AV_RL32(h + 12);
            c->sample_rate = AV_RL32(h + 0x18);
            return 0;
        }
        idx++;
        pos += AV_RL32(h + 0x20);
    }
    av_log(s, AV_LOG_ERROR, "the cartridge has %d movie(s), no movie %d\n",
           idx, c->resource);
    return AVERROR(EINVAL);
}

static int load_rom(AVFormatContext *s)
{
    GBAVXMuxContext *c = s->priv_data;
    AVIOContext *in;
    int64_t size;
    int ret;

    if (!c->base_rom || !*c->base_rom) {
        av_log(s, AV_LOG_ERROR, "-base_rom is needed: the retail cartridge whose "
               "movie is replaced\n");
        return AVERROR(EINVAL);
    }
    if (c->resource < 0) {
        av_log(s, AV_LOG_ERROR, "-resource is needed: the number of the movie to "
               "replace (see `-v verbose` when playing the cartridge)\n");
        return AVERROR(EINVAL);
    }
    if ((ret = avio_open2(&in, c->base_rom, AVIO_FLAG_READ,
                          &s->interrupt_callback, NULL)) < 0)
        return ret;
    size = avio_size(in);
    if (size < 0x200 || size > (1 << 30)) {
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
    return find_movie(s);
}

static int gbavx_write_header(AVFormatContext *s)
{
    GBAVXMuxContext *c = s->priv_data;
    AVStream *vst = NULL;
    AVRational fps;
    int ret;

    c->video_idx = c->audio_idx = -1;
    for (unsigned i = 0; i < s->nb_streams; i++) {
        AVCodecParameters *p = s->streams[i]->codecpar;
        if (p->codec_id == AV_CODEC_ID_GBA_VX && c->video_idx < 0) {
            c->video_idx = i;
            vst = s->streams[i];
        } else if (p->codec_id == AV_CODEC_ID_VX_AUDIO && c->audio_idx < 0) {
            c->audio_idx = i;
        } else {
            av_log(s, AV_LOG_ERROR, "one gba_vx video and one vx_audio stream\n");
            return AVERROR(EINVAL);
        }
    }
    if (!vst || c->audio_idx < 0) {
        av_log(s, AV_LOG_ERROR, "a GBA Video movie has video and audio\n");
        return AVERROR(EINVAL);
    }
    if ((ret = load_rom(s)) < 0)
        return ret;

    if (vst->codecpar->width != c->width || vst->codecpar->height != c->height) {
        av_log(s, AV_LOG_ERROR, "movie %d is %ux%u, not %dx%d\n", c->resource,
               c->width, c->height, vst->codecpar->width, vst->codecpar->height);
        return AVERROR(EINVAL);
    }
    fps = av_guess_frame_rate(s, vst, NULL);
    if (fps.num != VX_FRAMES_PER_SECOND * fps.den) {
        av_log(s, AV_LOG_ERROR, "GBA Video runs at %d frames per second\n",
               VX_FRAMES_PER_SECOND);
        return AVERROR(EINVAL);
    }
    {
        AVCodecParameters *ap = s->streams[c->audio_idx]->codecpar;
        if (ap->ch_layout.nb_channels != 1 || ap->sample_rate != c->sample_rate) {
            av_log(s, AV_LOG_ERROR, "movie %d has mono audio at %u Hz\n",
                   c->resource, c->sample_rate);
            return AVERROR(EINVAL);
        }
    }
    return 0;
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

static int gbavx_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    GBAVXMuxContext *c = s->priv_data;

    if (pkt->stream_index == c->video_idx)
        return queue_push(&c->vq, &c->nvq, &c->cvq, pkt);
    if (pkt->stream_index == c->audio_idx) {
        size_t size;
        const uint8_t *sd = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &size);
        /* the trained codebook comes with the first packet */
        if (sd && size >= VX_AUDIO_EXTRADATA_SIZE && !c->codebook) {
            c->codebook = av_memdup(sd, VX_AUDIO_EXTRADATA_SIZE);
            if (!c->codebook)
                return AVERROR(ENOMEM);
        }
        return queue_push(&c->aq, &c->naq, &c->caq, pkt);
    }
    return 0;
}

/* append nbits MSB-first bits of src at bit position pos of dst (zeroed) */
static void bits_append(uint8_t *dst, int64_t pos, const uint8_t *src, int64_t nbits)
{
    const int sh = pos & 7;
    const int64_t nbytes = (nbits + 7) >> 3;

    dst += pos >> 3;
    for (int64_t i = 0; i < nbytes; i++) {
        int b = src[i];
        if (i == nbytes - 1 && (nbits & 7))
            b &= 0xFF << (8 - (nbits & 7));
        dst[i] |= b >> sh;
        if (sh)
            dst[i + 1] |= (b << (8 - sh)) & 0xFF;
    }
}

static int aframe_size(const uint8_t *p)
{
    static const uint8_t pulse_data_len[4] = { 8, 5, 4, 3 };
    return 4 + 2 * pulse_data_len[(AV_RL16(p + 2) >> 12) & 3];
}

static int gbavx_write_trailer(AVFormatContext *s)
{
    GBAVXMuxContext *c = s->priv_data;
    const int64_t room = c->capacity;
    int64_t total_bits = 0, vbytes, audio_off, audio_len = VX_AUDIO_EXTRADATA_SIZE;
    int64_t chapter_off, seek_off, end, frames = 0;
    int64_t aframes_needed;
    int *seg_frames = NULL;
    uint32_t (*seek)[4] = NULL;
    uint8_t *stream = NULL, *video = NULL;
    int ret = AVERROR(ENOMEM), a_used = 0;

    if (!c->nvq || !c->naq) {
        av_log(s, AV_LOG_ERROR, "no video or no audio was written\n");
        return AVERROR(EINVAL);
    }
    if (!c->codebook) {
        av_log(s, AV_LOG_ERROR, "the audio encoder gave no codebook\n");
        return AVERROR(EINVAL);
    }

    /* video: the segments' bits, end to end */
    seg_frames = av_calloc(c->nvq, sizeof(*seg_frames));
    seek       = av_calloc(c->nvq + 1, sizeof(*seek));
    if (!seg_frames || !seek)
        goto end;
    for (int i = 0; i < c->nvq; i++) {
        const uint8_t *d = c->vq[i]->data;
        if (c->vq[i]->size < GBA_VX_PACKET_HEADER_SIZE || AV_RL32(d) != GBA_VX_PACKET_MAGIC ||
            AV_RL32(d + 4) != 0) {
            ret = AVERROR_INVALIDDATA;
            goto end;
        }
        uint32_t sf = AV_RL32(d + 12);
        uint32_t nb = AV_RL32(d + 8);
        if (sf == 0 || sf > INT_MAX ||
            (int64_t)nb > (int64_t)(c->vq[i]->size - GBA_VX_PACKET_HEADER_SIZE) * 8) {
            ret = AVERROR_INVALIDDATA;
            goto end;
        }
        seg_frames[i] = (int)sf;
        if (i + 1 < c->nvq && seg_frames[i] % 7) {
            av_log(s, AV_LOG_ERROR, "segment %d is %d frames; all but the last "
                   "must be a multiple of 7 (-segment 196)\n", i, seg_frames[i]);
            ret = AVERROR(EINVAL);
            goto end;
        }
        total_bits += nb;
        frames     += seg_frames[i];
    }
    if (frames % 7) {
        av_log(s, AV_LOG_ERROR, "%"PRId64" frames: audio and video seek together, "
               "so the movie must be a multiple of 7 frames\n", frames);
        ret = AVERROR(EINVAL);
        goto end;
    }
    vbytes = (total_bits + 15) / 16 * 2;
    video  = av_mallocz(vbytes + 2);
    if (!video)
        goto end;
    {
        int64_t bit = 0, frame = 0;
        for (int i = 0; i < c->nvq; i++) {
            const uint8_t *d = c->vq[i]->data;
            const int64_t n = AV_RL32(d + 8);
            if (n > (int64_t)(c->vq[i]->size - GBA_VX_PACKET_HEADER_SIZE) * 8) {
                ret = AVERROR_INVALIDDATA;
                goto end;
            }
            seek[i][0] = frame;
            seek[i][1] = bit;
            bits_append(video, bit, d + GBA_VX_PACKET_HEADER_SIZE, n);
            bit   += n;
            frame += seg_frames[i];
        }
    }
    for (int64_t i = 0; i + 1 < vbytes; i += 2)
        FFSWAP(uint8_t, video[i], video[i + 1]);

    /* audio: exactly the AFrames that cover the frames */
    aframes_needed = frames / 7 * AFRAMES_PER_7_FRAMES;
    if (c->naq < aframes_needed) {
        av_log(s, AV_LOG_ERROR, "%d AFrames of audio, %"PRId64" needed for %"PRId64
               " frames; the audio is too short\n", c->naq, aframes_needed, frames);
        ret = AVERROR(EINVAL);
        goto end;
    }
    {
        int seg = 0;
        int64_t frame_at_seg = 0;
        for (int64_t a = 0; a < aframes_needed; a++) {
            AVPacket *p = c->aq[a];
            if (p->size < 4 || p->size != aframe_size(p->data)) {
                av_log(s, AV_LOG_ERROR, "audio packet %"PRId64" is not an AFrame\n", a);
                ret = AVERROR_INVALIDDATA;
                goto end;
            }
            while (seg < c->nvq && a == frame_at_seg / 7 * AFRAMES_PER_7_FRAMES) {
                if (((AV_RL16(p->data) >> 9) & 0x7f) != 0x7f) {
                    av_log(s, AV_LOG_ERROR, "the AFrame opening segment %d is not "
                           "intra; encode the audio with -intra_periods %d,...\n",
                           seg, (int)a);
                    ret = AVERROR(EINVAL);
                    goto end;
                }
                seek[seg][2] = audio_len;
                frame_at_seg += seg_frames[seg];
                seg++;
            }
            audio_len += p->size;
            a_used++;
        }
    }
    seek[c->nvq][0] = frames;       /* terminal entry */

    audio_off   = FFALIGN(VX_HEADER_SIZE + vbytes, VX_ALIGN);
    chapter_off = FFALIGN(audio_off + audio_len, VX_ALIGN);
    seek_off    = chapter_off + VX_ALIGN;
    end         = FFALIGN(seek_off + 16LL * (c->nvq + 1), VX_ALIGN);
    if (end > room) {
        av_log(s, AV_LOG_ERROR,
               "the movie needs %"PRId64" bytes (video %"PRId64", audio %"PRId64") "
               "but movie %d only has room for %"PRId64"; raise -quantizer or "
               "shorten it\n", end, vbytes, audio_len, c->resource, room);
        ret = AVERROR(ENOSPC);
        goto end;
    }

    stream = av_mallocz(end);
    if (!stream)
        goto end;
    memcpy(stream, c->header, VX_HEADER_SIZE);
    AV_WL32(stream + 0x04, frames);
    AV_WL32(stream + 0x1c, audio_off);
    AV_WL32(stream + 0x20, chapter_off);
    AV_WL32(stream + 0x24, 0);
    AV_WL32(stream + 0x28, seek_off);
    AV_WL32(stream + 0x2c, c->nvq + 1);
    AV_WL32(stream + 0x30, 0);
    memcpy(stream + VX_HEADER_SIZE, video, vbytes);
    memcpy(stream + audio_off, c->codebook, VX_AUDIO_EXTRADATA_SIZE);
    {
        int64_t pos = audio_off + VX_AUDIO_EXTRADATA_SIZE;
        for (int a = 0; a < a_used; a++) {
            memcpy(stream + pos, c->aq[a]->data, c->aq[a]->size);
            pos += c->aq[a]->size;
        }
    }
    AV_WL32(stream + chapter_off,     1);       /* one chapter, at frame 0 */
    AV_WL32(stream + chapter_off + 4, 0);
    for (int i = 0; i <= c->nvq; i++)
        for (int k = 0; k < 4; k++)
            AV_WL32(stream + seek_off + 16 * i + 4 * k, seek[i][k]);

    avio_write(s->pb, c->rom, c->st_off);
    avio_write(s->pb, stream, end);
    for (int64_t i = end; i < room; i += VX_ALIGN) {
        static const uint8_t zero[VX_ALIGN];
        avio_write(s->pb, zero, FFMIN(VX_ALIGN, room - i));
    }
    avio_write(s->pb, c->rom + c->st_off + room, c->rom_size - c->st_off - room);
    ret = 0;

    av_log(s, AV_LOG_INFO, "movie %d: %"PRId64" frames in %d segment(s), %"PRId64
           " of %"PRId64" bytes used (video %"PRId64", audio %"PRId64")\n",
           c->resource, frames, c->nvq, end, room, vbytes, audio_len);
end:
    av_free(seg_frames);
    av_free(seek);
    av_free(video);
    av_free(stream);
    return ret;
}

static void gbavx_deinit(AVFormatContext *s)
{
    GBAVXMuxContext *c = s->priv_data;

    for (int i = 0; i < c->nvq; i++)
        av_packet_free(&c->vq[i]);
    for (int i = 0; i < c->naq; i++)
        av_packet_free(&c->aq[i]);
    av_freep(&c->vq);
    av_freep(&c->aq);
    av_freep(&c->codebook);
    av_freep(&c->rom);
}

#define OFFSET(x) offsetof(GBAVXMuxContext, x)
#define ENC AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "base_rom", "retail GBA Video cartridge whose movie is replaced",
      OFFSET(base_rom), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, ENC },
    { "resource", "number of the movie to replace, as the demuxer's -resource counts them",
      OFFSET(resource), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 255, ENC },
    { NULL },
};

static const AVClass gbavx_muxer_class = {
    .class_name = "gba_vx muxer",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFOutputFormat ff_gba_vx_muxer = {
    .p.name         = "gba_vx",
    .p.long_name    = NULL_IF_CONFIG_SMALL("GBA Video (VX++) cartridge, one movie replaced"),
    .p.audio_codec  = AV_CODEC_ID_VX_AUDIO,
    .p.video_codec  = AV_CODEC_ID_GBA_VX,
    .p.priv_class   = &gbavx_muxer_class,
    .priv_data_size = sizeof(GBAVXMuxContext),
    .write_header   = gbavx_write_header,
    .write_packet   = gbavx_write_packet,
    .write_trailer  = gbavx_write_trailer,
    .deinit         = gbavx_deinit,
    .p.flags        = AVFMT_NOTIMESTAMPS,
};
