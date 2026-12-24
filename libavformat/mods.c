/*
 * MODS demuxer
 * Copyright (c) 2015-2016 Florian Nouwt
 * Copyright (c) 2017 Adib Surani
 * Copyright (c) 2020 Paul B Mahol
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

#include <stdlib.h>

#include "libavutil/intreadwrite.h"

#define SX_CODEBOOK_SIZE 0xC34

#include "libavutil/mem.h"
#include "libavcodec/avcodec.h"
#include "demux.h"

#include "avformat.h"
#include "internal.h"

/* Consumed video bytes, set by the mobiclip video decoder (mobiclip.c). The
 * demuxer runs its OWN private mobiclip decode of each frame to learn where the
 * SX audio tail begins, so the split is deterministic and independent of the
 * main transcode's (threaded, racy) stream decoders. */

#define SX_CODEBOOK_SIZE 0xC34

#define MODS_AUDIO_FLAG 0x2000
#define MODS_EMBED_SENTINEL 0x41454D4F  /* 'OMEA' -- see modsenc.c */

typedef struct MODSDemuxContext {
    int64_t frame_index;
    int64_t audio_pts;
    int has_audio;
    int audio_channels;
    int embedded_audio;     /* our in-frame [video][audio][u16 size] layout */
    int audio_codec_id;     /* cached for duration/block math */
    int audio_block;        /* bytes per encoded audio block (decoder wants 1/pkt) */
    int audio_tracks;       /* >1: the header's channels are N stereo tracks (one per language) */
    int audio_track_idx;    /* next track to emit for the block being drained */
    /* Audio region split off the current chunk, drained one block per packet. */
    uint8_t *aud_buf;
    int      aud_size;
    int      aud_off;
    int64_t  frame_data_end;  /* frames live in [first_frame, frame_data_end) */
    int64_t  kf_table_off;
    int      nb_video_frames;
    uint8_t *key_frames;      /* per-frame flag from the key-frame table */

    /* Retail DS .mods SX audio. The demuxer splits each frame into video/audio
     * using its own private mobiclip decoder (m->vdec), then emits the audio
     * blocks as a self-contained packet: [u32 audio_blocks][audio bytes]. */
    AVCodecContext *vdec;
    AVFrame        *vframe;
    AVPacket       *vpkt;
    int      has_sx_audio;    /* retail SX stream is present */
    int      sx_width, sx_height;
    int      sx_emit_blocks;  /* >0: aud_buf holds a pending SX audio packet */
    /* Last video-field length reported by the split decoder, for MODS_DBG. */
    int last_vfield;
    /* Bytes between the video and the audio of a key frame: an N3 file has a
     * 4-byte word there, an N2 file (the older TWL SDK output) nothing. */
    int key_word;
    /* PC/phone variant ("MODS" + frame count, no N2/N3 tag): a different
     * header, and each chunk is [u16 total size][u16 audio blocks][data]. */
    int pc;
} MODSDemuxContext;


/* The PC/phone files from the Mobiclip Windows tools: "MODS", u32 frame count,
 * u32 width, u32 height ... u32 frame rate at 0x18. The DS files have a
 * letter and a digit where the frame count's low bytes are. */
static int mods_probe_pc(const AVProbeData *p)
{
    uint32_t frames, w, h, fps;

    if (p->buf_size < 0x40 || memcmp(p->buf, "MODS", 4) ||
        (p->buf[4] == 'N' && (p->buf[5] == '2' || p->buf[5] == '3')))
        return 0;
    frames = AV_RL32(p->buf + 4);
    w      = AV_RL32(p->buf + 8);
    h      = AV_RL32(p->buf + 12);
    fps    = AV_RL32(p->buf + 0x18);
    if (!frames || frames > 10000000 || w < 16 || w > 8192 || h < 16 ||
        h > 8192 || !fps || fps > 240 || AV_RL32(p->buf + 0x1c) != 1)
        return 0;
    return AVPROBE_SCORE_MAX - 10;
}

static int mods_probe(const AVProbeData *p)
{
    if (!memcmp(p->buf, "MODS", 4) && mods_probe_pc(p))
        return mods_probe_pc(p);
    if (memcmp(p->buf, "MODSN3\x0a\x00", 8) && memcmp(p->buf, "MODSN2\x0a\x00", 8))
        return 0;
    if (AV_RB32(p->buf + 8) == 0)
        return 0;
    if (AV_RB32(p->buf + 12) == 0)
        return 0;
    if (AV_RB32(p->buf + 16) == 0)
        return 0;
    return AVPROBE_SCORE_MAX;
}

static int mods_read_header(AVFormatContext *s)
{
    MODSDemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    AVRational fps;
    int64_t pos;
    uint32_t kf_count;

    AVStream *st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);

    {
        uint8_t magic[8];
        int64_t start = avio_tell(pb);

        if (avio_read(pb, magic, 8) != 8)
            return AVERROR_INVALIDDATA;
        avio_seek(pb, start, SEEK_SET);
        m->pc = !(magic[4] == 'N' && (magic[5] == '2' || magic[5] == '3'));
    }

    if (m->pc) {
        /* 0x04 frames, 0x08 width, 0x0C height, 0x18/0x1C frame rate
         * numerator/denominator; the rest is read with the audio below. */
        avio_skip(pb, 4);
        st->nb_frames            = avio_rl32(pb);
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id   = AV_CODEC_ID_MOBICLIP;
        st->codecpar->width      = avio_rl32(pb);
        st->codecpar->height     = avio_rl32(pb);
        m->nb_video_frames       = st->nb_frames;
        avio_skip(pb, 8);
        fps.num = avio_rl32(pb);
        fps.den = avio_rl32(pb);
        if (!fps.num || !fps.den)
            return AVERROR_INVALIDDATA;
        avpriv_set_pts_info(st, 64, fps.den, fps.num);
        m->key_word = 0;
    } else {
    avio_skip(pb, 5);   /* "MODS" + format id "N2" or "N3" + video codec u16 (=0x0A) */
    m->key_word = avio_r8(pb) == '2' ? 0 : 4;
    avio_skip(pb, 2);

    st->nb_frames            = avio_rl32(pb);  /* 0x08 */
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id   = AV_CODEC_ID_MOBICLIP;
    st->codecpar->width      = avio_rl32(pb);  /* 0x0C */
    st->codecpar->height     = avio_rl32(pb);  /* 0x10 */
    m->nb_video_frames       = st->nb_frames;

    fps.num = avio_rl32(pb);                    /* 0x14 */
    fps.den = 0x1000000;
    avpriv_set_pts_info(st, 64, fps.den, fps.num);
    }

    /* Header audio descriptor (layout from pleonex/PlayMobic Binary2Mods):
     *   0x18 u16 audio codec   0x1A u16 channels   0x1C u32 sample_rate
     *   0x20 u32 large-frame-idx (our muxer reuses this slot as an embed
     *        sentinel)          0x24 u32 audio-codec-info offset (also the
     *        end of the interleaved video+audio frame data)
     *   0x28 u32 key-frame table offset   0x2C u32 key-frame count
     * Audio codec ids: 1=FastAudio(codebook), 2=FastAudio(enhanced),
     *   3=IMA-ADPCM, 4=PCM16, 0=none. */
    {
        int acodec, ach, arate;
        uint32_t acodec_info_off;

        if (m->pc) {
            /* 0x20 sample rate, 0x24 channels, 0x28 audio codec, 0x2C largest
             * chunk, 0x38 key-frame table offset, 0x3C its entry count. The
             * frames end where that table starts. */
            arate  = avio_rl32(pb);
            ach    = avio_rl32(pb);
            acodec = avio_rl32(pb) ? 2 : 0;     /* in-frame FastAudio */
            avio_skip(pb, 4 + 8);
            m->kf_table_off = avio_rl32(pb);
            kf_count        = avio_rl32(pb);
            acodec_info_off = 0;
            m->frame_data_end = m->kf_table_off;
        } else {
        acodec          = avio_rl16(pb);           /* 0x18: u16 codec type */
        ach             = avio_rl16(pb);           /* 0x1A: u16 channel count */
        arate           = avio_rl32(pb);           /* 0x1C */
        avio_skip(pb, 4);                          /* 0x20 */
        acodec_info_off = avio_rl32(pb);           /* 0x24 */
        m->kf_table_off = avio_rl32(pb);           /* 0x28 */
        kf_count        = avio_rl32(pb);           /* 0x2C */
        }

        if (acodec > 1 && acodec != 0xFF)
            m->embedded_audio = 1;
        /* FastAudio with an even channel count > 2 is a multi-language file
         * (N stereo tracks side by side), split into N streams below. */
        if (m->embedded_audio && (ach < 0 || (ach > 2 && !(acodec == 2 && !(ach & 1))) || ach > 32)) {
            av_log(s, AV_LOG_ERROR, "MODS: unsupported channel count %d\n", ach);
            return AVERROR_INVALIDDATA;
        }

        /* Only use acodec_info_off as an end-of-frames guard when it's
         * plausibly AFTER the keyframe table (i.e. after the header area).
         * kf_table_off is unreliable for retail files where it points into
         * the header itself rather than past all frame data. */
        if (!m->pc)
            m->frame_data_end = (acodec_info_off > m->kf_table_off)
                              ? (int64_t)acodec_info_off : 0;

        if (m->embedded_audio && acodec != 0xFF) {
            /* Our own muxer's in-frame audio (see modsenc.c): one block per
             * packet, re-split in mods_read_packet. Codec ids here follow our
             * encoder's mapping, not the retail one. */
            AVStream *ast = avformat_new_stream(s, NULL);
            if (!ast)
                return AVERROR(ENOMEM);
            ast->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
            ast->codecpar->sample_rate = arate;
            ast->codecpar->ch_layout.nb_channels = ach ? ach : 2;
            switch (acodec) {
            case 2:  ast->codecpar->codec_id = AV_CODEC_ID_FASTAUDIO;
                     /* tells the decoder to use the DS arithmetic */
                     ast->codecpar->codec_tag = MKTAG('M','O','D','S');       break;
            case 3:  ast->codecpar->codec_id = AV_CODEC_ID_ADPCM_IMA_NDS;     break;
            case 4:  ast->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;         break;
            default: ast->codecpar->codec_id = AV_CODEC_ID_NONE;              break;
            }
            avpriv_set_pts_info(ast, 64, 1, arate ? arate : 32000);
            m->has_audio = 1;
            m->audio_channels = ast->codecpar->ch_layout.nb_channels;
            m->audio_codec_id = ast->codecpar->codec_id;
            if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS)
                m->audio_block = m->audio_channels * 128;   /* 256 samples/block, planar nibbles */
            else if (m->audio_codec_id == AV_CODEC_ID_FASTAUDIO) {
                m->audio_block = m->audio_channels * 40;     /* 256 samples/block */
            }
            else if (m->audio_codec_id == AV_CODEC_ID_PCM_S16LE)
                m->audio_block = m->audio_channels * 512;    /* 256 samples/block, s16 */
            else
                m->audio_block = 0;

            /* Multi-language files (e.g. the international DSi + Internet
             * video: five languages) store N stereo tracks side by side, so
             * the header reports N*2 channels. Each 256-sample block is laid
             * out per channel (40 bytes each), so track t owns bytes
             * [t*80, t*80+80). Expose one stereo stream per track instead of
             * a single N*2-channel stream that downstream encoders reject. */
            m->audio_tracks = 1;
            if (m->audio_codec_id == AV_CODEC_ID_FASTAUDIO &&
                m->audio_channels > 2 && !(m->audio_channels & 1)) {
                int ret;
                m->audio_tracks = m->audio_channels / 2;
                av_channel_layout_default(&ast->codecpar->ch_layout, 2);
                for (int t = 1; t < m->audio_tracks; t++) {
                    AVStream *nast = avformat_new_stream(s, NULL);
                    if (!nast)
                        return AVERROR(ENOMEM);
                    ret = avcodec_parameters_copy(nast->codecpar, ast->codecpar);
                    if (ret < 0)
                        return ret;
                    avpriv_set_pts_info(nast, 64, 1, arate ? arate : 32000);
                }
                for (int t = 0; t < m->audio_tracks; t++) {
                    char title[32];
                    snprintf(title, sizeof(title), "Audio track %d", t + 1);
                    av_dict_set(&s->streams[1 + t]->metadata, "title", title, 0);
                }
            }
        } else if (acodec == 1 && ach >= 1 && ach <= 2 && arate > 0 &&
                   acodec_info_off > 0 && (pb->seekable & AVIO_SEEKABLE_NORMAL)) {
            /* DS .mods FastAudio-codebook (SX) audio — the same codec as the
             * ActImagine VX audio codec (vx_audio; verified bit-exact
             * against Nintendo's SxCodec blob). The per-channel 3124-byte
             * codebooks live at the audio-codec-info offset; hand them to the
             * decoder as extradata with a w=h=0 prefix (packets carry no
             * leading video bitstream). The video/audio chunk split uses the
             * 4-byte suffix our muxer writes; retail files (VBR blocks, no
             * suffix) still decode video-only. */
            AVStream *ast = avformat_new_stream(s, NULL);
            int64_t cur;
            if (!ast)
                return AVERROR(ENOMEM);
            ast->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
            ast->codecpar->codec_id    = AV_CODEC_ID_VX_AUDIO;
            ast->codecpar->sample_rate = arate;
            ast->codecpar->ch_layout.nb_channels = ach;
            ast->codecpar->extradata = av_mallocz(16 + ach * SX_CODEBOOK_SIZE +
                                                  AV_INPUT_BUFFER_PADDING_SIZE);
            if (!ast->codecpar->extradata)
                return AVERROR(ENOMEM);
            ast->codecpar->extradata_size = 16 + ach * SX_CODEBOOK_SIZE;
            AV_WL32(ast->codecpar->extradata + 12, ach);   /* q/w/h stay 0 */
            cur = avio_tell(pb);
            avio_seek(pb, acodec_info_off, SEEK_SET);
            if (avio_read(pb, ast->codecpar->extradata + 16,
                          ach * SX_CODEBOOK_SIZE) != ach * SX_CODEBOOK_SIZE) {
                av_log(s, AV_LOG_WARNING, "MODS: SX codebook truncated; video only.\n");
                ast->codecpar->codec_id = AV_CODEC_ID_NONE;
            } else {
                avpriv_set_pts_info(ast, 64, 1, arate);
                m->has_sx_audio   = 1;
                m->has_audio      = 1;
                m->audio_channels = ach;
                m->audio_codec_id = AV_CODEC_ID_VX_AUDIO;
            }
            avio_seek(pb, cur, SEEK_SET);
        } else if (acodec != 0 && acodec != 0xFF) {
            av_log(s, AV_LOG_WARNING,
                   "MODS: retail in-frame audio (codec %d) not supported; "
                   "decoding video only.\n", acodec);
        }
    }

    /* No private decoder needed anymore, audio_start is computed via math. */
    /* Open a private mobiclip decoder used solely to find the video/audio split
     * for retail SX frames and stateful embedded audio (FastAudio/ADPCM). */
    int needs_vdec = m->has_sx_audio ||
                     (m->embedded_audio && m->has_audio &&
                      m->audio_codec_id != AV_CODEC_ID_PCM_S16LE);
    if (needs_vdec) {
        const AVCodec *vc = avcodec_find_decoder(AV_CODEC_ID_MOBICLIP);
        if (vc) {
            m->vdec = avcodec_alloc_context3(vc);
            m->vframe = av_frame_alloc();
            m->vpkt = av_packet_alloc();
            if (!m->vdec || !m->vframe || !m->vpkt) {
                av_log(s, AV_LOG_WARNING, "MODS: split decoder alloc failed\n");
                m->has_sx_audio = 0;
            } else {
                m->vdec->width  = s->streams[0]->codecpar->width;
                m->vdec->height = s->streams[0]->codecpar->height;
                m->vdec->thread_count = 1;
                if (avcodec_open2(m->vdec, vc, NULL) < 0) {
                    av_log(s, AV_LOG_WARNING, "MODS: split decoder open failed\n");
                    m->has_sx_audio = 0;
                }
            }
        }
    }

    /* Key-frame table: [u32 frame_number][u32 data_offset] pairs.  It is
     * the only record of which chunks are intra frames, so packet key flags
     * come from it.  The first entry's data offset is
     * where the first frame starts. */
    if (m->nb_video_frames > 0) {
        m->key_frames = av_mallocz(m->nb_video_frames);
        if (!m->key_frames)
            return AVERROR(ENOMEM);
    }
    avio_seek(pb, m->kf_table_off, SEEK_SET);
    pos = -1;
    for (uint32_t i = 0; i < kf_count && !avio_feof(pb); i++) {
        uint32_t frame = avio_rl32(pb);
        uint32_t off   = avio_rl32(pb);
        if (i == 0)
            pos = off;
        if (frame < (uint32_t)m->nb_video_frames)
            m->key_frames[frame] = 1;
    }
    if (pos < 0) {
        /* No table: nothing says which frames are intra, so flag them all
         * (the old behaviour) and read the first entry slot as before. */
        av_freep(&m->key_frames);
        avio_seek(pb, m->kf_table_off + 4, SEEK_SET);
        pos = avio_rl32(pb);
    }
    avio_seek(pb, pos, SEEK_SET);

    {
        int64_t header_end_pos = avio_tell(pb);
        uint32_t size_and_flags = avio_rl32(pb);
        uint32_t size = size_and_flags >> 14;
        if (size >= 4) {
            uint8_t peek[4] = {0};
            int read_bytes = avio_read(pb, peek, 4);
            if (read_bytes == 4) {
                int is_h264 = 0;
                if (peek[0] == 0 && peek[1] == 0) {
                    if (peek[2] == 1) {
                        is_h264 = 1;
                    } else if (peek[2] == 0 && peek[3] == 1) {
                        is_h264 = 1;
                    } else {
                        uint32_t nal_len = ((uint32_t)peek[0] << 24) |
                                           ((uint32_t)peek[1] << 16) |
                                           ((uint32_t)peek[2] << 8)  |
                                           peek[3];
                        if (nal_len + 4 == size) {
                            is_h264 = 1;
                        }
                    }
                }
                /* Our own encoder uses Annex-B start codes with Mobiclip VLC
                 * tables, NOT standard H.264. Retail Nintendo Channel .mods
                 * files actually contain real H.264. Distinguish by the embedded-
                 * audio sentinel: our files set m->embedded_audio, retail don't. */
                if (is_h264 && !m->embedded_audio) {
                    s->streams[0]->codecpar->codec_id = AV_CODEC_ID_H264;
                }
            }
        }
        avio_seek(pb, header_end_pos, SEEK_SET);
    }

    return 0;
}

static int mods_audio_duration(MODSDemuxContext *m, int size)
{
    int ch = m->audio_channels ? m->audio_channels : 1;
    if (m->audio_codec_id == AV_CODEC_ID_PCM_S16LE)
        return size / (ch * 2);
    if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS) {
        int hdr = (size % (128 * ch)) == 0 ? 0 : 4 + 4 * ch;
        return ((size - hdr) / (ch * 128)) * 256;
    }
    /* fastaudio: 256 samples per 40-byte/ch frame */
    return (size / (40 * ch)) * 256;
}

/* Decode one video chunk through the private mobiclip decoder to find where the
 * video bitstream ends and the SX audio tail begins.  Returns the byte offset
 * (== mobiclip_consumed_bytes), or -1 on failure.  Used for SX files that lack
 * our explicit 4-byte split suffix: older muxer output and retail DS .mods.
 * Frames must be fed in order (P-frames reference earlier ones), which the
 * linear demux read satisfies. */
static int mods_sx_video_split(MODSDemuxContext *m, const uint8_t *data, int size)
{
    AVDictionaryEntry *e;
    int consumed = -1, ret;

    if (!m->vdec || !m->vpkt || !m->vframe)
        return -1;
    av_packet_unref(m->vpkt);
    if (av_new_packet(m->vpkt, size) < 0)
        return -1;
    memcpy(m->vpkt->data, data, size);
    ret = avcodec_send_packet(m->vdec, m->vpkt);
    if (ret < 0)
        return -1;
    ret = avcodec_receive_frame(m->vdec, m->vframe);
    if (ret < 0)
        return -1;
    e = av_dict_get(m->vframe->metadata, "mobiclip_consumed_bytes", NULL, 0);
    if (e)
        consumed = atoi(e->value);
    av_frame_unref(m->vframe);
    return (consumed >= 0 && consumed <= size) ? consumed : -1;
}

/* Walk the nb_afr SX AFrames at p (one per channel per 128-sample period, the
 * first nch of them intra, as at a key frame) and return the bytes they take,
 * or -1 if they are not there: an AFrame is two 16-bit header words, the
 * second giving how many words of pulse data follow. */
static int mods_sx_walk_key_aframes(const uint8_t *p, int len, int nb_afr, int nch)
{
    static const uint8_t pulse_words[4] = { 8, 5, 4, 3 };
    int off = 0;

    for (int i = 0; i < nb_afr; i++) {
        int w1, w2;
        if (off + 4 > len)
            return -1;
        w1 = AV_RL16(p + off);
        w2 = AV_RL16(p + off + 2);
        if (i < nch && (w1 >> 9) != 0x7f)   /* prev_frame_offset 0x7f: intra */
            return -1;
        off += 4 + 2 * pulse_words[(w2 >> 12) & 3];
        if (off > len)
            return -1;
    }
    return off;
}

/* Emit the next audio block buffered from the current chunk, if any. */
static int mods_emit_audio_block(MODSDemuxContext *m, AVPacket *pkt)
{
    int remaining = m->aud_size - m->aud_off;
    int blk;
    if (remaining <= 0)
        return AVERROR(EAGAIN);
    if (m->audio_tracks > 1) {
        /* One stereo FastAudio block (256 samples) per track, per video-
         * chunk block; all tracks share a timeline. */
        const int tb = 2 * 40;
        int t = m->audio_track_idx;
        if (remaining < m->audio_block) {
            m->aud_off = m->aud_size; /* discard trailing partial block */
            m->audio_track_idx = 0;
            return AVERROR(EAGAIN);
        }
        if (av_new_packet(pkt, tb) < 0)
            return AVERROR(ENOMEM);
        memcpy(pkt->data, m->aud_buf + m->aud_off + t * tb, tb);
        pkt->stream_index = 1 + t;
        pkt->pts = pkt->dts = m->audio_pts;
        pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->duration = 256;
        if (++m->audio_track_idx == m->audio_tracks) {
            m->audio_track_idx = 0;
            m->aud_off += m->audio_block;
            m->audio_pts += 256;
        }
        return 0;
    }
    if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS)
        blk = remaining;
    else if (m->audio_block > 0) {
        /* For stateful codecs (FastAudio), the encoder may append a kf_word
         * (4 zero bytes) after the real audio data.  Skip trailing partial
         * blocks so we never feed a sub-block-sized packet to the decoder. */
        if (remaining < m->audio_block) {
            m->aud_off = m->aud_size; /* discard trailing partial block */
            return AVERROR(EAGAIN);
        }
        blk = m->audio_block;
    } else
        blk = remaining;
    if (av_new_packet(pkt, blk) < 0)
        return AVERROR(ENOMEM);
    memcpy(pkt->data, m->aud_buf + m->aud_off, blk);
    /* PCM data in the file is per-channel planar blocks (ch0 512B, ch1 512B,
     * ...).  Deinterleave to the interleaved format FFmpeg's PCM decoder
     * expects.  Mono needs no conversion. */
    if (m->audio_codec_id == AV_CODEC_ID_PCM_S16LE && m->audio_channels > 1) {
        int ch = m->audio_channels;
        int nsamp_per_ch = blk / (ch * (int)sizeof(int16_t));
        int16_t *data = (int16_t *)pkt->data;
        int16_t *tmp = av_malloc(blk);
        if (tmp) {
            memcpy(tmp, data, blk);
            for (int s = 0; s < nsamp_per_ch; s++)
                for (int c = 0; c < ch; c++)
                    data[s * ch + c] = tmp[c * nsamp_per_ch + s];
            av_free(tmp);
        }
    }
    m->aud_off += blk;
    pkt->stream_index = 1;
    pkt->pts = pkt->dts = m->audio_pts;
    pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->duration = mods_audio_duration(m, blk);
    m->audio_pts += pkt->duration;
    return 0;
}

static int mods_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    MODSDemuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    unsigned word, size, flags;
    int64_t pos;
    int ret;

    /* Drain audio blocks split from the previous chunk before reading more.
     * (SX has its own single-packet emit path below and its own use of aud_buf.) */
    if (!m->has_sx_audio && mods_emit_audio_block(m, pkt) == 0)
        return 0;

    /* Retail SX audio: emit the audio packet split from the previous frame.
     * Layout: [u32 audio_blocks][audio bytes] (audio starts at offset 4). */
    if (m->sx_emit_blocks > 0) {
        ret = av_new_packet(pkt, m->aud_size);
        if (ret < 0) {
            m->sx_emit_blocks = 0;
            return ret;
        }
        memcpy(pkt->data, m->aud_buf, m->aud_size);
        pkt->stream_index = 1;
        pkt->pts = pkt->dts = m->audio_pts;
        pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->duration = m->sx_emit_blocks * 128;  /* 128 samples per SX block */
        m->audio_pts += pkt->duration;
        m->sx_emit_blocks = 0;
        return 0;
    }

    if (avio_feof(pb))
        return AVERROR_EOF;

    /* Stop at the end of the interleaved frame-data region. Past it lies the
     * audio-codec-info / key-frame tables, which are not chunk-framed - reading
     * them as chunks yields a bogus packet (this is what made retail files emit
     * a corrupt "audio" packet and abort the whole transcode). */
    if (m->frame_data_end > 0 && avio_tell(pb) >= m->frame_data_end)
        return AVERROR_EOF;
    if (m->nb_video_frames > 0 && m->frame_index >= m->nb_video_frames)
        return AVERROR_EOF;

    pos = avio_tell(pb);
    if (m->pc) {
        /* [u16le total size, itself and the next u16 included][u16be audio blocks] */
        unsigned total = avio_rl16(pb);

        flags = avio_rb16(pb);        /* audio blocks, big endian */
        if (total < 4 || avio_feof(pb))
            return AVERROR_INVALIDDATA;
        size = total - 4;
    } else {
        word = avio_rl32(pb);
        size = word >> 14;
        flags = word & 0x3FFF;
    }
    ret = av_get_packet(pb, pkt, size);
    if (ret < 0)
        return ret;
    size = ret;     /* short read at EOF: only ret bytes are valid */
    pkt->pos = pos;

    if (m->has_audio && (flags & MODS_AUDIO_FLAG)) {
        /* Legacy separate audio chunk (older muxer output). */
        pkt->stream_index = 1;
        pkt->pts = pkt->dts = m->audio_pts;
        pkt->flags |= AV_PKT_FLAG_KEY;
        pkt->duration = mods_audio_duration(m, size);
        m->audio_pts += pkt->duration;
        return ret;
    }

    /* Embedded-audio chunk. Buffer the audio region (drained one block per
     * packet on subsequent calls) and shrink the video packet. */
    if (m->embedded_audio && m->has_audio && size >= 4) {
        int audio_blocks = (int)(flags & 0x3FFF);
        int64_t audio_size64 = (int64_t)audio_blocks * m->audio_block;
        if (audio_size64 > INT_MAX)
            return AVERROR_INVALIDDATA;
        int audio_size  = (int)audio_size64;
        int audio_start = (int)size - audio_size;

        if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS ||
            m->audio_codec_id == AV_CODEC_ID_FASTAUDIO) {
            /* Find the video/audio split by decoding the video through the
             * private mobiclip decoder (mods_sx_video_split -> exact vfield).
             * The audio size then follows deterministically from the block
             * count in the chunk word, so this is preferred for BOTH our own
             * output and retail DS files. We do NOT trust the [pad][0][asize]
             * suffix as a primary source: retail files carry no suffix, and a
             * retail chunk's last 4 bytes occasionally look like a valid one
             * (bogus audio_size, e.g. 293 -> ADPCM step_index blowup). The
             * suffix and the RBSP-stop-bit heuristic are last resorts for when
             * the private decoder is unavailable. */
            int is_key = (size >= 2 && (pkt->data[1] & 0x80));
            int vfield = mods_sx_video_split(m, pkt->data, size);
            m->last_vfield = vfield;
            if (vfield >= 0 && vfield <= (int)size) {
                if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS) {
                    /* On keyframes a 4-byte re-prime word precedes the audio,
                     * and the first block of each channel carries a 4-byte IMA
                     * init header (all part of the packet the decoder consumes;
                     * headers are interleaved per block, ffmpeg's adpcm_ima_nds
                     * layout). */
                    audio_start = vfield;
                    audio_size  = audio_blocks * m->audio_channels * 128;
                    if (is_key && audio_blocks > 0)
                        audio_size += m->key_word + 4 * m->audio_channels;

                    /* Where the audio starts, in order of how much the
                     * chunk actually tells us.
                     *
                     * 1. Our own muxer appends [pad][0x00][asize u16le].  When
                     *    that asize agrees with the block count in the chunk
                     *    word the suffix is real and gives the split exactly.
                     *    (Retail chunks carry no suffix -- across every chunk
                     *    of the DSi menu movie the trailing u16 reads 0, so the
                     *    agreement test never fires on one by accident.)
                     *
                     * 2. Otherwise the video decoder's field length, which is
                     *    exact except that it can land one 16-bit word late:
                     *    when the field ends exactly on a word boundary the
                     *    decoder's final bit position slips a bit or two into
                     *    the encoder's zero-fill and the round-up to whole
                     *    words then adds 2 bytes.  On a keyframe the IMA
                     *    re-prime header settles it -- step_index has to be
                     *    0..88 for every channel -- so the 2-byte step back is
                     *    taken only when the header proves it is needed.
                     *
                     * Nothing is guessed beyond that.  Older code forced a
                     * 4-byte tail pad instead, which is a property of one
                     * particular retail file: DS system videos leave 0 or 2
                     * bytes, so the forced pad shifted every chunk's audio and
                     * made the re-prime header on *every* keyframe decode as a
                     * wild step_index, aborting the packet. */
                    if (audio_size > 0 && audio_size <= (int)size) {
                        int stored_asize = (size >= 4) ? (int)AV_RL16(pkt->data + size - 2) : 0;
                        int spad         = (size >= 4) ? pkt->data[size - 4] : 0;
                        int have_suffix  = size >= 4 && spad <= 3 &&
                                           pkt->data[size - 3] == 0 &&
                                           stored_asize == audio_size &&
                                           (int)size - 4 - spad - stored_asize >= 0;

                        if (have_suffix) {
                            audio_start = (int)size - 4 - spad - stored_asize;
                        } else {
                            audio_start = vfield;
                            if (audio_start + audio_size > (int)size)
                                audio_start = (int)size - audio_size;

                            if (is_key && audio_blocks > 0 && audio_start >= 2) {
                                /* [4-byte re-prime word][hdr ch0][128B ch0]
                                 * [hdr ch1][128B ch1]...; hdr is u16 step_index
                                 * then u16 predictor. */
                                int ok = 1;
                                for (int c = 0; c < m->audio_channels; c++) {
                                    int off = audio_start + m->key_word + c * 132;
                                    if (off + 2 > (int)size ||
                                        AV_RL16(pkt->data + off) > 88u) {
                                        ok = 0;
                                        break;
                                    }
                                }
                                if (!ok)
                                    audio_start -= 2;
                            }
                        }
                    }
                } else { /* FASTAUDIO: the keyframe word precedes the blocks */
                    int kf_word = (is_key && audio_blocks > 0) ? m->key_word : 0;
                    audio_start = vfield + kf_word;
                    audio_size  = audio_blocks * m->audio_channels * 40;
                }
            } else {
                int stored_asize = (size >= 4) ? (int)AV_RL16(pkt->data + size - 2) : 0;
                int spad = (size >= 4) ? pkt->data[size - 4] : 0;
                if (stored_asize > 0 && stored_asize <= size && spad <= 3 && size >= 4) {
                    /* Our muxer's explicit split suffix: [pad][0x00][asize u16le]. */
                    audio_size  = stored_asize;
                    audio_start = size - 4 - spad - stored_asize;
                    if (m->audio_codec_id == AV_CODEC_ID_FASTAUDIO && audio_size >= 4 && is_key) {
                        audio_start += m->key_word;   /* skip the keyframe word */
                        audio_size  -= m->key_word;
                    }
                } else if (m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS) {
                    audio_size = audio_blocks * m->audio_channels * 128;
                    if (is_key && audio_blocks > 0)
                        audio_size += m->key_word + 4 * m->audio_channels;
                    audio_start = (int)size - audio_size;
                } else {
                    /* FastAudio heuristic fallback: kf_word is 4 bytes before
                     * the blocks. */
                    int kf_word = (is_key && audio_blocks > 0) ? m->key_word : 0;
                    audio_size = audio_blocks * m->audio_channels * 40;
                    int S = (int)size - audio_size - kf_word;
                    int e = S, mb_bits = 0;
                    while (e > 0 && pkt->data[e - 1] == 0) e--;
                    if (e > 0) {
                        int lb = pkt->data[e - 1], k = 0;
                        while (!((lb >> k) & 1)) k++;
                        mb_bits = (e - 1) * 8 + (7 - k);
                    }
                    audio_start = ((mb_bits + 15) / 16) * 2 + kf_word;
                }
            }
        } else if (m->audio_codec_id == AV_CODEC_ID_PCM_S16LE) {
            /* Encoder writes a 4-byte suffix: [pad][0x00][asize_u16le].
             * Use it when present to find the video/audio split. */
            int stored_asize = (size >= 4) ? (int)AV_RL16(pkt->data + size - 2) : 0;
            int spad = (size >= 4) ? pkt->data[size - 4] : 0;
            if (stored_asize > 0 && stored_asize <= (int)size && spad <= 3 && size >= 4) {
                audio_size  = stored_asize;
                audio_start = size - 4 - spad - stored_asize;
            } else {
                audio_size  = audio_blocks * (m->audio_channels * 512);
                audio_start = (int)size - audio_size;
            }
        } else {
            audio_size = 0;
            audio_start = size;
        }

        /* MODS_DBG=1 prints how each chunk was split.  The audio/video split
         * is the one thing in this demuxer that cannot be read straight out of
         * the container, so being able to see it is worth ten lines. */
        if (getenv("MODS_DBG")) {
            int stored = (size >= 4) ? (int)AV_RL16(pkt->data + size - 2) : -1;
            int spad   = (size >= 4) ? pkt->data[size - 4] : -1;
            int zpad   = (size >= 4) ? pkt->data[size - 3] : -1;
            av_log(s, AV_LOG_INFO,
                   "MODS_DBG f=%"PRId64" size=%u blocks=%d key=%d vf=%d start=%d asz=%d pad=%d "
                   "suffix[pad=%d z=%d asz=%d]\n",
                   m->frame_index, size, (int)(flags & 0x3FFF),
                   (size >= 2 && (pkt->data[1] & 0x80)) ? 1 : 0, m->last_vfield,
                   audio_start, audio_size, (int)size - audio_start - audio_size,
                   spad, zpad, stored);
        }

        if (audio_start >= 0 && audio_size >= 0 && audio_start + audio_size <= (int)size) {
            if (audio_size > 0) {
                /* the ADPCM decoder takes a key packet with the N3 keyframe
                 * word in front; give it an empty one where the file has none */
                const int fill = m->audio_codec_id == AV_CODEC_ID_ADPCM_IMA_NDS &&
                                 size >= 2 && (pkt->data[1] & 0x80) ? 4 - m->key_word : 0;
                uint8_t *nb = av_realloc(m->aud_buf, fill + audio_size);
                if (nb) {
                    m->aud_buf = nb;
                    memset(m->aud_buf, 0, fill);
                    memcpy(m->aud_buf + fill, pkt->data + audio_start, audio_size);
                    m->aud_size = fill + audio_size;
                    m->aud_off  = 0;
                }
            }
            pkt->size = audio_start;   /* drop audio + suffix from the video pkt */
        }
    }

    /* SX audio: split the audio tail from this frame and buffer it to emit as
     * the next packet (the full chunk is still emitted as the video packet
     * below; the mobiclip video decoder stops after the video bits). The low
     * 14 bits of the chunk word hold the number of 128-sample PERIODS this
     * frame carries (retail semantics: count == periods, verified — see
     * modsenc.c); each period is one AFrame per channel, so there are
     * periods*channels AFrames. The video/audio boundary comes from the 4-byte
     * [pad][0][asize u16] suffix our muxer writes. */
    if (m->has_sx_audio) {
        int periods   = (int)(word & 0x3FFF);
        int total_afr = periods * m->audio_channels;
        if (total_afr > 0 && size >= 4) {
            int is_kf = (size >= 2 && (pkt->data[1] & 0x80));
            int stored_asize = (int)AV_RL16(pkt->data + size - 2);
            int spad         = pkt->data[size - 4];
            int vfield = -1, audio_start = -1, audio_size = -1;

            if (stored_asize > 0 && spad <= 3 && stored_asize + spad + 4 <= (int)size) {
                /* Our muxer's explicit split suffix: [pad][0x00][asize u16le].
                 * asize includes the 4-byte keyframe reset word on keyframes. */
                vfield      = (int)size - 4 - spad - stored_asize;
                audio_start = vfield;
                audio_size  = stored_asize;
                if (is_kf && audio_size >= 4) {   /* skip the keyframe word */
                    audio_start += 4;
                    audio_size  -= 4;
                }
            } else {
                /* No suffix (older muxer output / retail DS .mods): decode the
                 * video through the private mobiclip decoder to find the split. */
                vfield = mods_sx_video_split(m, pkt->data, size);
                if (vfield >= 0 && vfield <= (int)size) {
                    audio_start = vfield;
                    /* Retail N3 key frames carry a 4-byte SX re-prime word
                     * (real, non-zero data) before the intra AFrames; N2 files
                     * have none, and neither do the N3 files of the SDK's
                     * AviToMobiclipDs.exe 1.0.0.5. Skip what the container
                     * version says unless the AFrames are not there and are
                     * found without that skip (or with the other one). */
                    if (is_kf) {
                        int skip = m->key_word, alt = m->key_word ? 0 : 4;
                        const uint8_t *a = pkt->data + audio_start;
                        int left = (int)size - audio_start;
                        if ((left < skip ||
                             mods_sx_walk_key_aframes(a + skip, left - skip, total_afr,
                                                      m->audio_channels) < 0) &&
                            left >= alt &&
                            mods_sx_walk_key_aframes(a + alt, left - alt, total_afr,
                                                     m->audio_channels) >= 0)
                            skip = alt;
                        if (audio_start + skip <= (int)size)
                            audio_start += skip;
                    }
                    audio_size = (int)size - audio_start;
                }
            }

            if (vfield >= 0 && audio_start >= 0 && audio_size > 0 &&
                audio_start + audio_size <= (int)size) {
                uint8_t *nb = av_realloc(m->aud_buf, 4 + audio_size);
                if (nb) {
                    m->aud_buf = nb;
                    AV_WL32(m->aud_buf, (uint32_t)total_afr);
                    memcpy(m->aud_buf + 4, pkt->data + audio_start, audio_size);
                    m->aud_size = 4 + audio_size;
                    m->sx_emit_blocks = periods;
                }
                pkt->size = vfield; /* video only */
            }
        }
    }

    pkt->stream_index = 0;
    pkt->pts = m->frame_index;
    pkt->dts = m->frame_index;
    pkt->duration = 1;
    if (!m->key_frames || m->frame_index >= m->nb_video_frames ||
        m->key_frames[m->frame_index])
        pkt->flags |= AV_PKT_FLAG_KEY;
    m->frame_index++;

    return ret;
}

static int mods_read_close(AVFormatContext *s)
{
    MODSDemuxContext *m = s->priv_data;
    av_freep(&m->aud_buf);
    av_freep(&m->key_frames);
    avcodec_free_context(&m->vdec);
    av_frame_free(&m->vframe);
    av_packet_free(&m->vpkt);
    return 0;
}

const FFInputFormat ff_mods_demuxer = {
    .p.name           = "mods",
    .p.long_name      = NULL_IF_CONFIG_SMALL("Mobiclip MODS"),
    .priv_data_size = sizeof(MODSDemuxContext),
    .read_probe     = mods_probe,
    .read_header    = mods_read_header,
    .read_packet    = mods_read_packet,
    .read_close     = mods_read_close,
    .p.extensions     = "mods",
    .p.flags          = AVFMT_GENERIC_INDEX,
};
