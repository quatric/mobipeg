/*
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
 * MOFLEX muxer
 *
 * Retail-faithful 3DS MOFLEX writer.  The byte grammar is reverse-engineered
 * from retail moflex (e.g. ESJ_MD4 boss) by instrumenting the demuxer:
 *
 *   - The stream is a sequence of m->block_size-byte blocks (retail uses
 *     4096).  A block fills to exactly block_size bytes, then the trailing
 *     frame is split (endframe=0, no terminator) and continues in the next
 *     block.  A block that runs out of data ends early with a single 0x00
 *     terminator and is zero-padded out to the block_size boundary.
 *
 *   - Each block begins (after an optional 4C32 sync header) with one flags
 *     byte = counter<<2.  bit0=0 (fixed-size blocks, as retail uses), bit1=0.
 *     The 6-bit counter increments only on blocks that carry a sync header;
 *     intervening blocks reuse the same flags byte.  The official player
 *     checks this counter for continuity and stops at the first break.
 *
 *   - A 4C32 sync header (magic + checksum + LE-unused / BE ts(µs) + blocksize,
 *     followed by the full descriptor list) is written at a block start about
 *     once per second of media time.  ts is microseconds, base = 1.
 *
 *   - Chunks within a block are concatenated directly (no per-chunk flags
 *     byte): [EP header + payload][EP header + payload]...  Video (stream 0)
 *     and audio (stream 1) are interleaved by timestamp.
 *
 *   - The seek table is stream_index 2 (type=4 data descriptor) and lives at
 *     the FRONT of the file, with one 24-byte entry per sync point (~1/sec):
 *       16-byte header: LE32 n, LE32 total_frames, LE64 dur_us
 *       entry: LE64 frame_index, LE64 ts_us, LE64 file_offset(of a 4C32 block)
 *
 * The front table's entries reference absolute offsets of media sync blocks.
 * A fixed-capacity placeholder front is emitted first, then media is streamed
 * directly to the output file.  Once muxing is done, the actual table is
 * written over the placeholder without changing its size.  Unused entry space
 * is zero-filled; readers honor the entry count in the table header.
 *
 * The flags-counter continuity rule and the u64 width of the seek-table
 * duration field were cross-checked against brainphreak's independent
 * write-up in clownsec-moflex-encoder (docs/moflex-format.md), which also
 * confirms our sync checksum: what it describes as a CRC-16 with polynomial
 * 0x0001 and XOR-out 0xAAAA is exactly the 16-bit word fold below.
 *
 * Verified against a retail Nintendo Video moflex (233-entry seek table,
 * 168/168 resolvable sync blocks checksum-clean with the fold below):
 *   - Seek-table entry ts == the sync block's ts exactly; there is no -1.
 *     The TIMESTAMP BASE IS 1, not 0 (first sync ts=1, its entry frame=0
 *     ts=1), so elapsed time = ts - 1.  We write base 1 for the front sync
 *     but raw pts (base 0) for media syncs and entries -- self-consistent
 *     as retail is, but offset 1us from retail.
 *   - Retail duration confirmed u64 at blob+8 (216666666us, high word 0).
 *   - Caution when parsing retail: that file sets flags bit0=1 (variable
 *     packet size) and its sync blocks are NOT at multiples of the header's
 *     advertised size, so a fixed-stride walk finds only the first one.
 *     We write bit0=0 / fixed-size blocks.
 *
 * This file is part of FFmpeg.
 */

#include "avformat.h"
#include "libavutil/avstring.h"
#include "libavutil/bprint.h"
#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "mux.h"
#include "avio_internal.h"
#include "internal.h"
#include "mo.h"
#include "mo_audioenc.h"

/* Block size is carried in the 4C32 sync header as BE16(block_size - 1), so it is
 * per-file rather than a constant.  Every block (including the final one) is
 * zero-padded out to this boundary, matching retail's fixed-size framing;
 * -mo_block lets it be overridden (e.g. 2048 to match the 3DS SDK encoder's
 * output byte-for-byte) but defaults to the retail value. */
#define MOFLEX_BLOCK_DEFAULT 4096
#define SEEK_ENTRY_SZ  24
#define MAX_TR_AUDIO   7         /* the player holds Audio Track 2..8      */
#define SYNC_INTERVAL  1000000   /* µs between sync points (~1/sec)        */

typedef struct QEntry {
    uint8_t *data;
    int      size;
    int64_t  pts;       /* µs */
    int      si;        /* stream index (0 video, 1 audio) */
    int64_t  vframe;    /* video frame number, -1 for audio */
    int      eye;       /* 3D pairs: 0 left, 1 right; -1 otherwise */
    int64_t  seq;       /* arrival order: keeps a pair's L before R at their shared ts */
} QEntry;

typedef struct MOFLEXMuxContext {
    const AVClass *class;   /* MUST be first */
    int audio_codec;        /* -1=auto, 0=fastaudio, 1=adpcm, 2=pcm */
    int block_size;         /* block_size written to the 4C32 sync header */
    int vdesc_type;         /* video descriptor type: 3 = WithLayout, 1 = plain, 0 = by layout */
    int gop_size;           /* unused placeholder kept for option compat */
    int audio_stream_index;
    int video_stream_index;
    int aenc_inited;
    MobiAudioEnc aenc;

    /* Super MOFLEX (CSXTRA01 trailer) */
    int super_moflex;       /* 0=auto, 1=force */
    /* trailer audio: one AUD1 section per track, Audio Track 2..8 in the
     * player (brainphreak/moflex-studio) */
    struct {
        int stream_index;
        AVIOContext *pcm_dyn;
        AVIOContext *aud_dyn;
        int rate;
        int channels;
        char lang[5];
    } tr_aud[MAX_TR_AUDIO];
    int nb_tr_aud;

    struct {
        int stream_index;
        AVIOContext *dyn;
        int cue_index;
        int ass;        /* kept as ASS: the player tells SRT and ASS apart by content */
        char lang[5];
    } tr_subs[16];
    int nb_tr_subs;

    int art_stream_index;
    AVPacket *art_pkt;

    /* Multi-video (stereoscopic 3D) support.  MOFLEX can carry more than one
     * video chunk; the 3DS pairs two video streams (left/right eye) into a 3D
     * image.  The descriptors are written in order video(s) -> data -> audio,
     * and the EP stream_index of each chunk is its position in that list.  With
     * a second video the data and audio EP indices shift up by one. */
    int nb_video;               /* 1 or 2 */
    int video_in[2];            /* input stream indices of the video streams   */
    int64_t vframes[2];         /* per-video frame counter (drives pts)        */
    int data_ep;                /* EP stream index of the seek-table data desc */
    int audio_ep;               /* EP stream index of the audio descriptor     */
    int mo_layout;              /* ImageLayout byte for video 0 (Simple2D = 6) */
    int64_t qseq;               /* q_push arrival counter */
    int mo_layout2;             /* ImageLayout byte for video 1                */

    AVRational vfr;             /* video frame rate */

    /* Pending interleave queue (all frames buffered, sorted at trailer). */
    QEntry  *q;
    int      nq, qcap;

    int      total_frames;      /* video frames */
    int64_t  audio_samples;     /* cumulative audio sample-frames */
    int      audio_rate;

    /* --- media block-writer state (m->dyn is the output file) --- */
    AVIOContext *dyn;
    int64_t  media_base;        /* absolute output offset of the first media byte */
    int64_t  block_start;       /* absolute output offset of open block, or -1 */
    int      counter;           /* 6-bit flags counter */
    int64_t  next_sync_us;
    int64_t  cur_sync_ts;       /* ts (µs) of the most recent 4C32 sync block; per-frame
                                 * endframe timestamps are encoded relative to this */

    /* Recorded media sync points (one per 4C32 block), relative offsets. */
    int64_t *sp_frame, *sp_ts, *sp_off;
    int      n_sp, sp_cap;
} MOFLEXMuxContext;

/* ----------------------------------------------------------------
 * Variable-byte encoder (for descriptors)
 * ---------------------------------------------------------------- */
static void put_var(AVIOContext *pb, unsigned v)
{
    if (v < 0x80) {
        avio_w8(pb, v);
    } else if (v < 0x4000) {
        avio_w8(pb, 0x80 | (v >> 7));
        avio_w8(pb, v & 0x7F);
    } else if (v < 0x200000) {
        avio_w8(pb, 0x80 | (v >> 14));
        avio_w8(pb, 0x80 | ((v >> 7) & 0x7F));
        avio_w8(pb, v & 0x7F);
    } else {
        avio_w8(pb, 0x80 | (v >> 21));
        avio_w8(pb, 0x80 | ((v >> 14) & 0x7F));
        avio_w8(pb, 0x80 | ((v >> 7) & 0x7F));
        avio_w8(pb, v & 0x7F);
    }
}

/* ----------------------------------------------------------------
 * EP writer
 *
 * write_ep() writes the bit-packed EP header followed by the payload.
 * If data==NULL writes only the 0x00 terminator byte.
 *
 * Bit layout (MSB first):
 *   pop_length  : (nrbits-1) zero bits then 1 bit
 *   stream_index: nrbits bits
 *   endframe    : 1 bit
 *   if endframe : 1, 0, 0, 1, 28×0  (endframe extra fields)
 *   pkt_size-1  : 13 bits
 * ---------------------------------------------------------------- */
static int ep_nrbits(int stream_index)
{
    return (stream_index <= 1) ? 1 : (av_log2(stream_index) + 1);
}

/* Number of bytes the EP header occupies for a given stream/endframe. */
static int ep_header_bytes(int stream_index, int endframe)
{
    int nrbits = ep_nrbits(stream_index);
    int bits = (nrbits - 1) + 1 + nrbits + 1 + (endframe ? (1 + 1 + 1 + 1 + 28) : 0) + 13;
    return (bits + 7) / 8;
}

static void write_ep(AVIOContext *pb, int stream_index,
                     const uint8_t *data, int size, int endframe,
                     int frametype, int64_t rel_ts)
{
    if (!data) {
        avio_w8(pb, 0x00);
        return;
    }

    uint64_t val = 0;
    int bits = 0;
    int nrbits = ep_nrbits(stream_index);

    bits += nrbits - 1;
    val |= (uint64_t)1 << (63 - bits);
    bits++;

    val |= (uint64_t)stream_index << (64 - bits - nrbits);
    bits += nrbits;

    if (endframe)
        val |= (uint64_t)1 << (63 - bits);
    bits++;

    if (endframe) {
        /* FrameType: exp-Golomb-style — a 1 stop bit then `nrbits` value bits
         * (here nrbits=1, so one value bit). 0 = keyframe/intra, 1 = inter. */
        val |= (uint64_t)1 << (63 - bits); bits++;          /* FrameType stop bit */
        if (frametype) val |= (uint64_t)1 << (63 - bits);
        bits++;                                              /* FrameType value bit */
        bits++;                                              /* sign = 0 (rel_ts >= 0) */
        val |= (uint64_t)1 << (63 - bits); bits++;          /* v23-extension stop -> 28-bit field */
        /* 28-bit per-frame timestamp, RELATIVE to the current sync block's GTS,
         * in microseconds (the 3DS player paces playback on this; all-zero here
         * stalls it to ~1 FPS).  Fits in 28 bits within the 1s sync interval. */
        val |= (uint64_t)((uint32_t)rel_ts & 0x0FFFFFFFu) << (64 - bits - 28);
        bits += 28;
    }

    val |= (uint64_t)(size - 1) << (64 - bits - 13);
    bits += 13;

    int nbytes = (bits + 7) / 8;
    for (int i = 0; i < nbytes; i++) {
        avio_w8(pb, (uint8_t)(val >> 56));
        val <<= 8;
    }

    avio_write(pb, data, size);
}

/* ----------------------------------------------------------------
 * Sync header + descriptor list (written at file start and at every
 * re-sync block; retail repeats the full descriptor list each time).
 * ---------------------------------------------------------------- */
static void write_descriptors(AVFormatContext *s, AVIOContext *pb)
{
    MOFLEXMuxContext *m = s->priv_data;

    /* Video descriptor(s).  A 2D movie gets the plain type 1 descriptor (12
     * bytes), which is what retail 2D files such as WarioWare Gold's carry
     * and what other tools take for 2D: MoflexTool reads every type 3 stream
     * as a stereo pair.  A 3D movie gets type 3 (MoLiveStreamVideoWithLayout,
     * 13 bytes = the 12-byte video descriptor + 1 layout byte), as the retail
     * BOSS movies do.  An earlier note here had the 3DS player crawl (~1-3
     * FPS) and eventually crash on a type 1 descriptor; -mo_vdesc 3 writes a
     * 2D movie with the layout descriptor (Simple2D) again if a player needs
     * it.  The layout byte = (ImageLayout & 0xF) | (ImageRotation << 4).
     * ImageLayout:
     * 0/1 Interleave3D L/R-first, 2/3 TopToBottom3D, 4/5 SideBySide3D, 6 Simple2D.
     * 3DS stereoscopic 3D is a SINGLE video stream whose frames pack both eyes
     * per this layout (NOT two video chunks — the player renders only the first
     * chunk).  Set -mo_layout 4 with a side-by-side packed frame for L/R 3D. */
    if (!m->vdesc_type)
        m->vdesc_type = m->nb_video == 1 && (m->mo_layout & 15) == 6 ? 1 : 3;
    for (int v = 0; v < m->nb_video; v++) {
        AVStream *st = s->streams[m->video_in[v]];
        int layout = m->vdesc_type == 3;
        put_var(pb, m->vdesc_type);
        put_var(pb, layout ? 13 : 12);
        avio_w8(pb, v);                  /* EP stream index = order in list */
        avio_w8(pb, 0); /* 0 = MobiClip codec */
        avio_wb16(pb, m->vfr.num);   /* fps numerator */
        avio_wb16(pb, m->vfr.den);   /* fps denominator */
        avio_wb16(pb, st->codecpar->width);
        avio_wb16(pb, st->codecpar->height);
        avio_w8(pb, 1); /* PelRatioRate  */
        avio_w8(pb, 1); /* PelRatioScale */
        if (layout)
            avio_w8(pb, v == 0 ? m->mo_layout : m->mo_layout2); /* ImageLayout */
    }
    /* Data/seek-table descriptor — retail order: data before audio */
    put_var(pb, 4);
    put_var(pb, 2);
    avio_w8(pb, m->data_ep);
    avio_w8(pb, 0);
    /* Audio descriptor — retail order: audio after data */
    for (int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            put_var(pb, 2);
            put_var(pb, 6);
            avio_w8(pb, m->audio_ep); /* audio is last in retail order */
            int fc = m->audio_codec;
            if (fc < 0) {
                if      (st->codecpar->codec_id == AV_CODEC_ID_FASTAUDIO)         fc = 0;
                else if (st->codecpar->codec_id == AV_CODEC_ID_ADPCM_IMA_MOFLEX) fc = 1;
                else                                                                fc = 2;
            }
            avio_w8(pb, fc);
            avio_wb24(pb, st->codecpar->sample_rate - 1);
            avio_w8(pb, st->codecpar->ch_layout.nb_channels - 1);
        }
    }
    /* Descriptor-list terminator */
    put_var(pb, 0);
    put_var(pb, 0);
}

static void write_sync_header(AVFormatContext *s, AVIOContext *pb, int64_t ts_us)
{
    MOFLEXMuxContext *m = s->priv_data;
    uint64_t ts = (uint64_t)ts_us;
    uint32_t v19 = (uint32_t)(ts >> 32);
    uint16_t chk = (uint16_t)(((ts >> 16) & 0xFFFF) ^ (v19 >> 16) ^ 0xAAAAu
                              ^ (v19 & 0xFFFF) ^ (ts & 0xFFFF));
    avio_wb16(pb, 0x4C32);
    avio_wb16(pb, chk);
    avio_wb64(pb, ts);
    avio_wb16(pb, m->block_size - 1);
    write_descriptors(s, pb);
}

/* ----------------------------------------------------------------
 * Media block writer (writes into m->dyn)
 * ---------------------------------------------------------------- */
static int record_sync(MOFLEXMuxContext *m, int64_t frame, int64_t ts, int64_t off)
{
    if (m->n_sp >= m->sp_cap) {
        int ncap = m->sp_cap ? m->sp_cap * 2 : 256;
        /* Store each grown array as soon as it succeeds: av_realloc_array
         * has already released the old block, so freeing the new one on a
         * later failure would leave the context pointing at freed memory. */
        int64_t *nf, *nt, *no;
        if (!(nf = av_realloc_array(m->sp_frame, ncap, sizeof(int64_t))))
            return AVERROR(ENOMEM);
        m->sp_frame = nf;
        if (!(nt = av_realloc_array(m->sp_ts, ncap, sizeof(int64_t))))
            return AVERROR(ENOMEM);
        m->sp_ts = nt;
        if (!(no = av_realloc_array(m->sp_off, ncap, sizeof(int64_t))))
            return AVERROR(ENOMEM);
        m->sp_off = no;
        m->sp_cap = ncap;
    }
    m->sp_frame[m->n_sp] = frame;
    m->sp_ts   [m->n_sp] = ts;
    m->sp_off  [m->n_sp] = off;
    m->n_sp++;
    return 0;
}

/* Open a new block at the current dyn position, emitting a sync header +
 * incrementing the counter when a sync point is due. */
static int open_block(AVFormatContext *s, int64_t pts, int frame_start)
{
    MOFLEXMuxContext *m = s->priv_data;
    int64_t off = avio_tell(m->dyn);
    /* Only start a sync block at a frame boundary.  A sync block bumps the
     * 6-bit flags counter, and the reference demuxer (MoLiveDemux.ReadDataBlock)
     * calls ClearData() on every stream when that counter changes — which would
     * discard the already-accumulated first half of any frame that spans into
     * the sync block.  Deferring the sync to the next frame start (at most one
     * frame ~= 33ms late vs the 1s interval) keeps frames contiguous. */
    int do_sync = (off == 0) || (frame_start && pts >= m->next_sync_us);

    if (do_sync) {
        int64_t frame = m->vfr.num > 0
            ? pts * m->vfr.num / (1000000LL * m->vfr.den) : 0;
        int ret = record_sync(m, frame, pts, off - m->media_base);
        if (ret < 0)
            return ret;
        m->counter = (m->counter + 1) & 0x3F;
        write_sync_header(s, m->dyn, pts);
        m->cur_sync_ts = pts;   /* per-frame endframe ts are relative to this */
        if (off == m->media_base)
            m->next_sync_us = pts + SYNC_INTERVAL;
        else {
            m->next_sync_us += SYNC_INTERVAL;
            while (pts >= m->next_sync_us)
                m->next_sync_us += SYNC_INTERVAL;
        }
    }
    avio_w8(m->dyn, m->counter << 2);   /* flags byte; bit0=0 = fixed-size (retail) */
    m->block_start = off;
    return 0;
}

/* Emit one logical frame (one EP packet) as one or more chunks, splitting at
 * m->block_size-byte block boundaries with endframe=0 on partial chunks.
 *
 * final_ef controls the endframe bit on the truly last chunk. */

/* Write 0x00 terminator and zero-pad the open block to m->block_size bytes.
 * With fixed-size blocks (bit0=0) the demuxer seeks to pos+size after every
 * block, so the padding bytes are simply skipped. */
static void close_block_m(MOFLEXMuxContext *m)
{
    if (m->block_start < 0)
        return;
    avio_w8(m->dyn, 0x00);   /* EP terminator */
    int64_t boundary = m->block_start + m->block_size;
    while (avio_tell(m->dyn) < boundary)
        avio_w8(m->dyn, 0x00);
    m->block_start = -1;
}

/* 3D interleaved left/right in one video stream (ImageLayout 0/1) */
static int pair3d(const MOFLEXMuxContext *m)
{
    return m->nb_video == 1 && (m->mo_layout == 0 || m->mo_layout == 1);
}

static int emit_frame(AVFormatContext *s, int si, const uint8_t *data, int size,
                      int64_t pts, int final_ef, int sync_ok)
{
    MOFLEXMuxContext *m = s->priv_data;
    int off = 0;

    /* FrameType for the endframe header: for video (si 0), the MobiClip frame's
     * I/P flag is the MSB of byte[1] (decoder reads it via ReadU16LE bit 15) —
     * keyframe => FrameType 0, inter => 1. Non-video streams use 0. */
    int frametype = (si < m->nb_video && size > 1 && !(data[1] & 0x80)) ? 1 : 0;

    /* At this frame boundary, if a sync is due, close any block left open by
     * the previous (complete) frame so this frame begins a fresh sync block.
     * This guarantees no frame ever spans a sync-counter change. */
    /* 3D pairs: a sync point (where a seek lands) only ever starts on a LEFT eye picture, as the
     * official encoder does -- a seek landing on a right eye showed the two eyes a frame apart */
    if (m->block_start >= 0 && pts >= m->next_sync_us && sync_ok)
        close_block_m(m);

    while (off < size) {
        if (m->block_start < 0) {
            int ret = open_block(s, pts, off == 0 && sync_ok);
            if (ret < 0)
                return ret;
        }

        int64_t cur   = avio_tell(m->dyn);
        int64_t avail = m->block_start + m->block_size - cur;
        int remaining = size - off;
        int hdr1 = ep_header_bytes(si, final_ef);
        int hdr0 = ep_header_bytes(si, 0);

        if (hdr1 + remaining <= avail && remaining <= 8192) {
            /* Whole rest of the frame fits in this block. */
            write_ep(m->dyn, si, data + off, remaining, final_ef,
                     frametype, pts - m->cur_sync_ts);
            off = size;
            /* If this exactly fills the block, close it now. */
            if (avio_tell(m->dyn) >= m->block_start + m->block_size)
                m->block_start = -1;
            /* Otherwise the block stays open for subsequent frames. */
        } else if (avail > hdr0) {
            /* Split: write with endframe=0. */
            int payload = (int)FFMIN(avail - hdr0, 8192);
            int exactly_filled = (payload < remaining);
            if (!exactly_filled)
                payload = remaining - 1;
            if (payload > 0) {
                write_ep(m->dyn, si, data + off, payload, 0, frametype, 0);
                off += payload;
            }
            if (exactly_filled && payload > 0)
                m->block_start = -1;   /* block exactly full, no terminator */
            else
                close_block_m(m);      /* terminator + zero-pad to m->block_size */
        } else {
            /* Not enough room for even a minimal chunk. */
            close_block_m(m);
        }
    }
    return m->dyn->error;
}

/* ----------------------------------------------------------------
 * Header: stream resolution + audio encoder init.  No bytes are written
 * to s->pb here — the front and media are emitted in the trailer.
 * ---------------------------------------------------------------- */
static int moflex_write_header(AVFormatContext *s)
{
    MOFLEXMuxContext *m = s->priv_data;
    int has_video = 0;

    for (int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            has_video = 1;
            if (st->codecpar->width > 1024 || st->codecpar->height > 768)
                av_log(s, AV_LOG_WARNING,
                       "MOFLEX video is %dx%d; 3DS top screen is 400×240.\n",
                       st->codecpar->width, st->codecpar->height);
        }
    }
    if (!has_video)
        return AVERROR(EINVAL);

    m->video_stream_index = -1;
    m->audio_stream_index = -1;
    m->nb_tr_aud = 0;
    m->art_stream_index = -1;
    m->nb_video = 0;
    m->nb_tr_subs = 0;

    for (int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        enum AVMediaType t = st->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_VIDEO) {
            if (st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
                m->art_stream_index = i;
                continue;
            }
            if (m->nb_video < 2)
                m->video_in[m->nb_video++] = i;
            else
                av_log(s, AV_LOG_WARNING,
                       "MOFLEX supports at most 2 video streams; ignoring stream %d.\n", i);
            if (m->video_stream_index < 0)
                m->video_stream_index = i;
        } else if (t == AVMEDIA_TYPE_AUDIO) {
            if (m->audio_stream_index < 0) {
                m->audio_stream_index = i;
            } else if (m->nb_tr_aud < MAX_TR_AUDIO) {
                m->tr_aud[m->nb_tr_aud++].stream_index = i;
            } else
                av_log(s, AV_LOG_WARNING,
                       "Super MOFLEX holds at most %d extra audio tracks; ignoring stream %d.\n",
                       MAX_TR_AUDIO, i);
        } else if (t == AVMEDIA_TYPE_SUBTITLE) {
            if (m->nb_tr_subs < 16) {
                m->tr_subs[m->nb_tr_subs].stream_index = i;
                AVDictionaryEntry *le = av_dict_get(st->metadata, "language", NULL, 0);
                if (le && le->value && le->value[0])
                    av_strlcpy(m->tr_subs[m->nb_tr_subs].lang, le->value, sizeof(m->tr_subs[m->nb_tr_subs].lang));
                else
                    strcpy(m->tr_subs[m->nb_tr_subs].lang, "und");
                if (avio_open_dyn_buf(&m->tr_subs[m->nb_tr_subs].dyn) < 0)
                    return AVERROR(ENOMEM);
                /* ASS/SSA goes in as ASS (script header + Dialogue lines), as
                 * brainphreak/moflex-studio writes it; anything else as SRT */
                if ((st->codecpar->codec_id == AV_CODEC_ID_ASS ||
                     st->codecpar->codec_id == AV_CODEC_ID_SSA) &&
                    st->codecpar->extradata_size > 0) {
                    m->tr_subs[m->nb_tr_subs].ass = 1;
                    avio_write(m->tr_subs[m->nb_tr_subs].dyn, st->codecpar->extradata,
                               st->codecpar->extradata_size);
                    if (st->codecpar->extradata[st->codecpar->extradata_size - 1] != '\n')
                        avio_w8(m->tr_subs[m->nb_tr_subs].dyn, '\n');
                }
                m->nb_tr_subs++;
            }
        }
    }

    if (m->video_stream_index < 0) {
        av_log(s, AV_LOG_ERROR, "MOFLEX needs a video stream that is not an attached picture.\n");
        return AVERROR(EINVAL);
    }

    for (int k = 0; k < m->nb_tr_aud; k++) {
        AVStream *ast = s->streams[m->tr_aud[k].stream_index];
        int ret;
        m->tr_aud[k].rate = ast->codecpar->sample_rate > 0 ? ast->codecpar->sample_rate : 44100;
        m->tr_aud[k].channels = ast->codecpar->ch_layout.nb_channels > 0 ? ast->codecpar->ch_layout.nb_channels : 2;
        AVDictionaryEntry *le = av_dict_get(ast->metadata, "language", NULL, 0);
        if (le && le->value && le->value[0])
            av_strlcpy(m->tr_aud[k].lang, le->value, sizeof(m->tr_aud[k].lang));
        else
            strcpy(m->tr_aud[k].lang, "und");

        ret = avio_open_dyn_buf(ast->codecpar->codec_id == AV_CODEC_ID_ADPCM_IMA_MOFLEX
                                ? &m->tr_aud[k].aud_dyn : &m->tr_aud[k].pcm_dyn);
        if (ret < 0)
            return ret;
    }

    if (m->nb_tr_aud > 0 || m->nb_tr_subs > 0 || m->art_stream_index >= 0)
        m->super_moflex = 1;

    /* EP stream indices follow descriptor order: video(s), data, audio. */
    m->data_ep  = m->nb_video;
    m->audio_ep = m->nb_video + 1;

    AVStream *vst = s->streams[m->video_stream_index];
    AVRational fr = vst->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = vst->r_frame_rate;
    if ((fr.num <= 0 || fr.den <= 0) &&
        vst->time_base.num > 0 && vst->time_base.den > 0)
        fr = av_inv_q(vst->time_base);
    if (fr.num <= 0 || fr.den <= 0) fr = (AVRational){30, 1};
    m->vfr = fr;

    if (m->audio_stream_index >= 0) {
        AVCodecParameters *apar = s->streams[m->audio_stream_index]->codecpar;
        /* The main audio track is always encoded here from interleaved s16
         * PCM; compressed input ("-c:a copy" of FastAudio/ADPCM) would be
         * misread as PCM and come out as noise, so refuse it. */
        if (apar->codec_id != AV_CODEC_ID_PCM_S16LE) {
            av_log(s, AV_LOG_ERROR,
                   "moflex: audio input must be pcm_s16le (the muxer encodes "
                   "it itself); got %s. Stream copy of compressed audio is "
                   "not supported -- decode it, or use -an.\n",
                   avcodec_get_name(apar->codec_id));
            return AVERROR(EINVAL);
        }
        if (m->audio_codec < 0)
            m->audio_codec = MOBI_AUDIO_ADPCM;
        int ret = mobi_aenc_init(&m->aenc, m->audio_codec,
                                 AV_CODEC_ID_ADPCM_IMA_MOFLEX,
                                 &apar->ch_layout, apar->sample_rate,
                                 /* fastaudio_ds_mods = */ 0);
        if (ret < 0) {
            av_log(s, AV_LOG_ERROR, "Failed to init MOFLEX audio encoder\n");
            return ret;
        }
        m->aenc_inited = 1;
        m->audio_rate  = apar->sample_rate;
        /* audio is placed by its sample count when the file is written out,
         * so a frame can wait for the samples after it */
        m->aenc.wait_lookahead = 1;
    }

    m->block_start  = -1;
    m->counter      = 2;            /* retail starts the front table at 2 */
    m->next_sync_us = 1 + SYNC_INTERVAL;  /* first sync at ts=1, next at 1+1s */

    if (!(s->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
        av_log(s, AV_LOG_ERROR,
               "MOFLEX needs a seekable output file to rewrite its seek table.\n");
        return AVERROR(EINVAL);
    }
    return 0;
}

/* ----------------------------------------------------------------
 * Packet write: buffer encoded video frames and (in-muxer) encoded audio
 * packets into the interleave queue with microsecond timestamps.
 * ---------------------------------------------------------------- */
static int q_push(MOFLEXMuxContext *m, int si, const uint8_t *data, int size,
                  int64_t pts, int eye)
{
    if (m->nq >= m->qcap) {
        int ncap = m->qcap ? m->qcap * 2 : 1024;
        QEntry *nq = av_realloc_array(m->q, ncap, sizeof(QEntry));
        if (!nq)
            return AVERROR(ENOMEM);
        m->q = nq; m->qcap = ncap;
    }
    uint8_t *copy = av_malloc(size);
    if (!copy)
        return AVERROR(ENOMEM);
    memcpy(copy, data, size);
    m->q[m->nq].data = copy;
    m->q[m->nq].size = size;
    m->q[m->nq].pts  = pts;
    m->q[m->nq].si   = si;
    m->q[m->nq].vframe = -1;
    m->q[m->nq].eye  = eye;
    m->q[m->nq].seq  = m->qseq++;
    m->nq++;
    return 0;
}

static int64_t audio_pkt_samples(MOFLEXMuxContext *m, int size)
{
    int ch = m->aenc.channels > 0 ? m->aenc.channels : 1;
    switch (m->aenc.target) {
    case MOBI_AUDIO_PCM:  return size / (ch * 2);
    /* moflex IMA-ADPCM: each ch*0x80-byte block decodes to 256 samples/channel
     * (128 data bytes = 256 4-bit nibbles). Returning 128 here ran the audio
     * clock at half speed, so blocks clumped 2x into oversized chunks (~12.5
     * blocks each) that overran the 3DS audio buffer and crashed playback. */
    case MOBI_AUDIO_ADPCM: { int blk = ch * 0x80; return blk ? (size / blk) * 256 : 0; }
    /* FastAudio: 40 bytes/channel per 256-sample frame. Derive from size so a
     * multi-frame packet doesn't run the audio clock slow (same clumping
     * hazard the ADPCM half-count caused). */
    default: { int blk = ch * 40; return blk ? (size / blk) * 256 : 256; }
    }
}

static int drain_audio(AVFormatContext *s)
{
    MOFLEXMuxContext *m = s->priv_data;
    for (;;) {
        AVPacket apkt = {0};
        int ret = mobi_aenc_recv(&m->aenc, &apkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return 0;
        if (ret < 0)
            return ret;
        int64_t pts = m->audio_rate
            ? 1 + m->audio_samples * 1000000LL / m->audio_rate : 1;
        ret = q_push(m, m->audio_ep, apkt.data, apkt.size, pts, -1); /* audio is last in retail descriptor order */
        m->audio_samples += audio_pkt_samples(m, apkt.size);
        av_packet_unref(&apkt);
        if (ret < 0)
            return ret;
    }
}

static int moflex_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    MOFLEXMuxContext *m = s->priv_data;
    AVStream *st = s->streams[pkt->stream_index];

    for (int k = 0; k < m->nb_tr_aud; k++) {
        if (pkt->stream_index != m->tr_aud[k].stream_index)
            continue;
        if (m->tr_aud[k].aud_dyn)
            avio_write(m->tr_aud[k].aud_dyn, pkt->data, pkt->size);
        else if (m->tr_aud[k].pcm_dyn)
            avio_write(m->tr_aud[k].pcm_dyn, pkt->data, pkt->size);
        return 0;
    }

    if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        for (int k = 0; k < m->nb_tr_subs; k++) {
            if (m->tr_subs[k].stream_index == pkt->stream_index && m->tr_subs[k].dyn && pkt->size > 0) {
                int64_t start_ms = pkt->pts != AV_NOPTS_VALUE
                                   ? av_rescale_q(pkt->pts, st->time_base, (AVRational){1, 1000})
                                   : 0;
                int64_t end_ms   = start_ms + (pkt->duration > 0 ? av_rescale_q(pkt->duration, st->time_base, (AVRational){1, 1000}) : 3000);
                if (start_ms < 0) start_ms = 0;
                if (end_ms < start_ms) end_ms = start_ms;
                if (m->tr_subs[k].ass) {
                    /* packet: ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text */
                    const char *p = memchr(pkt->data, ',', pkt->size), *layer_end;
                    int64_t cs0 = FFMAX(start_ms, 0) / 10, cs1 = FFMAX(end_ms, 0) / 10;
                    if (!p)
                        break;
                    p++;
                    layer_end = memchr(p, ',', pkt->data + pkt->size - (const uint8_t *)p);
                    if (!layer_end)
                        break;
                    avio_printf(m->tr_subs[k].dyn, "Dialogue: %.*s,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d",
                                (int)(layer_end - p), p,
                                (int)(cs0 / 360000), (int)(cs0 / 6000 % 60), (int)(cs0 / 100 % 60), (int)(cs0 % 100),
                                (int)(cs1 / 360000), (int)(cs1 / 6000 % 60), (int)(cs1 / 100 % 60), (int)(cs1 % 100));
                    avio_write(m->tr_subs[k].dyn, layer_end,
                               pkt->data + pkt->size - (const uint8_t *)layer_end);
                    avio_w8(m->tr_subs[k].dyn, '\n');
                    break;
                }
                int h1 = (int)(start_ms / 3600000); int m1 = (int)((start_ms % 3600000) / 60000); int s1 = (int)((start_ms % 60000) / 1000); int ms1 = (int)(start_ms % 1000);
                int h2 = (int)(end_ms / 3600000); int m2 = (int)((end_ms % 3600000) / 60000); int s2 = (int)((end_ms % 60000) / 1000); int ms2 = (int)(end_ms % 1000);
                avio_printf(m->tr_subs[k].dyn, "%d\r\n%02d:%02d:%02d,%03d --> %02d:%02d:%02d,%03d\r\n",
                            ++m->tr_subs[k].cue_index, h1, m1, s1, ms1, h2, m2, s2, ms2);
                avio_write(m->tr_subs[k].dyn, pkt->data, pkt->size);
                avio_printf(m->tr_subs[k].dyn, "\r\n\r\n");
                break;
            }
        }
        return 0;
    }

    if (pkt->stream_index == m->art_stream_index) {
        if (!m->art_pkt)
            m->art_pkt = av_packet_clone(pkt);
        return 0;
    }

    if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        int nb = pkt->size / (m->aenc.channels * (int)sizeof(int16_t));
        if (nb <= 0)
            return 0;
        int ret = mobi_aenc_send_pcm(&m->aenc, (const int16_t *)pkt->data, nb);
        if (ret < 0)
            return ret;
        return drain_audio(s);
    }

    /* Video: strip Annex-B framing to get raw MobiClip payload. */
    uint8_t *stripped = NULL;
    int stripped_size = 0;
    if (ff_has_annexb_startcode(pkt->data, pkt->size)) {
        int ret = ff_extract_mobiclip_payload(pkt->data, pkt->size,
                                              &stripped, &stripped_size);
        if (ret < 0)
            return ret;
    }
    const uint8_t *vdata = stripped ? stripped : pkt->data;
    int            vsize = stripped ? stripped_size : pkt->size;

    /* Which video (0 = first/left, 1 = second/right eye)?  The EP stream index
     * is that ordinal; each video has its own frame counter driving pts so the
     * two eyes share a common timeline. */
    int v = (m->nb_video > 1 && pkt->stream_index == m->video_in[1]) ? 1 : 0;
    int64_t pts = 1 + m->vframes[v] * 1000000LL * m->vfr.den / m->vfr.num;
    int eye = -1;
    if (pair3d(m)) {
        /* 3D interleaved (L,R,L,R at twice the pair rate): a pair shares its left
         * eye's timestamp, as the official encoder writes it -- players pair the
         * eyes by it (brainphreak/clownsec-moflex-encoder) */
        int64_t n = m->vframes[v];
        eye = (int)(n & 1);
        pts = 1 + (n - eye) * 1000000LL * m->vfr.den / m->vfr.num;
    }
    int ret = q_push(m, v, vdata, vsize, pts, eye);
    if (ret >= 0)
        m->q[m->nq - 1].vframe = m->vframes[v];
    m->vframes[v]++;
    if (v == 0)
        m->total_frames++;   /* duration / seek table track the primary video */
    av_free(stripped);
    return ret;
}

/* ----------------------------------------------------------------
 * Trailer: flush audio, interleave, reserve the front, stream media blocks
 * directly to the output, then rewrite the front through a 64-bit seek.
 * ---------------------------------------------------------------- */
static int q_cmp(const void *a, const void *b)
{
    const QEntry *x = a, *y = b;
    if (x->pts != y->pts) return x->pts < y->pts ? -1 : 1;
    if (x->si != y->si) return x->si - y->si;   /* video (0), data (1), audio (2) at equal ts */
    return x->seq < y->seq ? -1 : x->seq > y->seq;   /* a 3D pair: left before right */
}

    /* Real front emitter, used both to measure the front size and to write it. */
static int emit_front(AVFormatContext *s, AVIOContext *pb, const uint8_t *blob,
                      int blob_size)
{
    /* Mirror of emit_frame() for a single stream-2 frame (seek table), starting at pos 0,
     * with the first block carrying the sync header + descriptors. */
    MOFLEXMuxContext *m = s->priv_data;
    int counter = 2;
    int64_t block_start = -1;
    int off = 0;
    int si = m->data_ep;   /* seek table lives in the DATA descriptor stream */

    while (off < blob_size) {
        if (block_start < 0) {
            int64_t bs = avio_tell(pb);   /* block starts at the sync header */
            if (bs == 0)
                write_sync_header(s, pb, 1);
            avio_w8(pb, counter << 2);   /* bit0=0 = fixed-size (retail) */
            block_start = bs;
        }
        int64_t cur   = avio_tell(pb);
        int64_t avail = block_start + m->block_size - cur;
        int remaining = blob_size - off;
        int hdr1 = ep_header_bytes(si, 1);
        int hdr0 = ep_header_bytes(si, 0);

        if (hdr1 + remaining <= avail) {
            write_ep(pb, si, blob + off, remaining, 1, 0, 0);
            off = blob_size;
            if (avio_tell(pb) >= block_start + m->block_size)
                block_start = -1;
        } else if (avail > hdr0) {
            int payload = (int)(avail - hdr0);
            int exactly_filled = (payload < remaining);
            if (!exactly_filled)
                payload = remaining - 1;
            if (payload > 0) {
                write_ep(pb, si, blob + off, payload, 0, 0, 0);
                off += payload;
            }
            if (exactly_filled && payload > 0) {
                block_start = -1;
            } else {
                avio_w8(pb, 0x00);
                while (avio_tell(pb) < block_start + m->block_size) avio_w8(pb, 0x00);
                block_start = -1;
            }
        } else {
            avio_w8(pb, 0x00);
            while (avio_tell(pb) < block_start + m->block_size) avio_w8(pb, 0x00);
            block_start = -1;
        }
    }
    /* Terminate and pad the final block. */
    if (block_start >= 0) {
        avio_w8(pb, 0x00);
        while (avio_tell(pb) < block_start + m->block_size) avio_w8(pb, 0x00);
    }
    return pb->error;
}

static const int ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};
static const int ima_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static inline uint8_t ima_encode_nibble(int *pred, int *step_idx, int sample)
{
    int diff = sample - *pred;
    int step = ima_step_table[*step_idx];
    int nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }
    int vpdiff = step >> 3;
    if (diff >= step) {
        nibble |= 4;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 2;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 1;
        vpdiff += step;
    }
    if (nibble & 8)
        *pred -= vpdiff;
    else
        *pred += vpdiff;
    *pred = av_clip_int16(*pred);
    *step_idx += ima_index_table[nibble];
    *step_idx = av_clip(*step_idx, 0, 88);
    return (uint8_t)(nibble & 0xF);
}

static int moflex_write_trailer(AVFormatContext *s)
{
    MOFLEXMuxContext *m = s->priv_data;
    AVIOContext *pb = s->pb;
    int ret = 0;
    uint8_t *blob = NULL;
    int64_t front_size = 0, media_end = 0;

    /* 1. Flush the in-muxer audio encoder. */
    if (m->aenc_inited) {
        mobi_aenc_flush(&m->aenc);
        ret = drain_audio(s);
        if (ret < 0)
            goto end;
    }

    /* 2. Interleave by timestamp and emit media blocks into m->dyn.
     *    Consecutive audio (si=2) entries form one combined EP chunk per run:
     *    shared header (ch*4 bytes from block[0]) + nibbles from all blocks
     *    concatenated (ch*128 bytes each).  This matches the retail format where
     *    one audio chunk per video frame carries ~6 ADPCM subframes at 48kHz/30fps. */
    if (m->nq > 0)
        qsort(m->q, m->nq, sizeof(QEntry), q_cmp);
    /* Frame-interleaved 3D (one video stream, ImageLayout 0/1) stores the two
     * eyes of a picture as consecutive frames, so cutting audio per frame gives
     * ~16 ms chunks at 60 fps and the 3DS player stutters on the audio.  Move
     * each second-eye frame back over the audio run in front of it so the audio
     * of the whole pair is one run, i.e. one ~33 ms chunk like a 30 fps 2D file.
     * Video order and all timestamps are unchanged.  Done in place: the run is
     * shifted up one slot and the frame dropped in ahead of it. */
    if (m->nb_video == 1 && (m->mo_layout == 0 || m->mo_layout == 1)) {
        for (int i = 1; i < m->nq; i++) {
            if (m->q[i].si != 0 || m->q[i].vframe < 0 || !(m->q[i].vframe & 1))
                continue;
            int j = i;
            while (j > 0 && m->q[j - 1].si == m->audio_ep)
                j--;
            if (j < i) {
                QEntry e = m->q[i];
                memmove(&m->q[j + 1], &m->q[j], (i - j) * sizeof(QEntry));
                m->q[j] = e;
            }
        }
    }
    /* Reserve enough index space before writing media.  The first sync is
     * unconditional; later syncs are at least one interval apart on average.
     * One extra entry covers a sync delayed to the next frame boundary. */
    int64_t min_pts = INT64_MAX, max_pts = INT64_MIN;
    for (int i = 0; i < m->nq; i++) {
        min_pts = FFMIN(min_pts, m->q[i].pts);
        max_pts = FFMAX(max_pts, m->q[i].pts);
    }
    int64_t max_sp = 1;
    if (m->nq > 0) {
        max_sp = 2 + (max_pts - min_pts) / SYNC_INTERVAL;
        max_sp = FFMIN(max_sp, (int64_t)m->nq);
    }
    if (max_sp > (INT_MAX - 16) / SEEK_ENTRY_SZ) {
        ret = AVERROR(ERANGE);
        goto end;
    }
    int blob_size = 16 + (int)max_sp * SEEK_ENTRY_SZ;
    blob = av_mallocz(blob_size);
    if (!blob) { ret = AVERROR(ENOMEM); goto end; }

    AVRational fr = m->vfr;
    int64_t dur_us = m->vfr.num > 0
        ? (int64_t)m->total_frames * 1000000LL * fr.den / fr.num : 0;
    AV_WL32(blob + 0, max_sp);
    AV_WL32(blob + 4, m->total_frames);
    AV_WL64(blob + 8, (uint64_t)dur_us);

    ret = emit_front(s, pb, blob, blob_size);
    if (ret < 0) goto end;
    front_size = avio_tell(pb);
    if (front_size < 0) { ret = front_size; goto end; }
    m->media_base = front_size;
    m->dyn = pb;

    for (int i = 0; i < m->nq; ) {
        if (m->q[i].si == m->audio_ep) {
            /* Collect consecutive audio blocks for this video-frame window. */
            int j = i + 1;
            while (j < m->nq && m->q[j].si == m->audio_ep)
                j++;
            int n_blks = j - i;
            int ch       = m->aenc.channels > 0 ? m->aenc.channels : 1;

            uint8_t *combined;
            int combined_sz;
            if (m->aenc.target == MOBI_AUDIO_ADPCM) {
                /* IMA-ADPCM block = [ch*4 header][ch*128 nibbles]; share one
                 * header per chunk and concatenate the nibble payloads. */
                int hdr_sz    = ch * 4;
                int nibble_sz = ch * 128;
                combined_sz = hdr_sz + n_blks * nibble_sz;
                combined = av_malloc(combined_sz);
                if (!combined) { ret = AVERROR(ENOMEM); goto end; }
                memcpy(combined, m->q[i].data, hdr_sz);
                for (int k = 0; k < n_blks; k++)
                    memcpy(combined + hdr_sz + k * nibble_sz,
                           m->q[i + k].data + hdr_sz, nibble_sz);
            } else {
                /* PCM (raw int16) / FastAudio (40 B/ch frames): no per-block
                 * header — just concatenate the raw packet bytes. */
                combined_sz = 0;
                for (int k = 0; k < n_blks; k++)
                    combined_sz += m->q[i + k].size;
                combined = av_malloc(combined_sz);
                if (!combined) { ret = AVERROR(ENOMEM); goto end; }
                int off = 0;
                for (int k = 0; k < n_blks; k++) {
                    memcpy(combined + off, m->q[i + k].data, m->q[i + k].size);
                    off += m->q[i + k].size;
                }
            }

            ret = emit_frame(s, m->audio_ep, combined, combined_sz, m->q[i].pts, 1, !pair3d(m));
            av_free(combined);
            if (ret < 0) goto end;
            i = j;
        } else {
            ret = emit_frame(s, m->q[i].si, m->q[i].data, m->q[i].size,
                             m->q[i].pts, 1, !pair3d(m) || m->q[i].eye == 0);
            if (ret < 0) goto end;
            i++;
        }
    }
    if (m->block_start >= 0)
        close_block_m(m);
    m->dyn = NULL;
    if (pb->error) { ret = pb->error; goto end; }
    media_end = avio_tell(pb);
    if (media_end < 0) { ret = media_end; goto end; }

    /* 3. Fill the real table in the reserved blob.  Any unused entries remain
     *    zero, and the front's byte size is unchanged. */
    int n = m->n_sp;
    if (n > max_sp) { ret = AVERROR_BUG; goto end; }
    AV_WL32(blob + 0, n);

    /* Fill entries: file_offset = front_size + relative media sync offset. */
    for (int i = 0; i < n; i++) {
        uint8_t *e = blob + 16 + i * SEEK_ENTRY_SZ;
        AV_WL64(e + 0,  (uint64_t)m->sp_frame[i]);
        AV_WL64(e + 8,  (uint64_t)m->sp_ts[i]);
        AV_WL64(e + 16, (uint64_t)(front_size + m->sp_off[i]));
    }

    av_log(s, AV_LOG_VERBOSE,
           "MOFLEX: %d sync points / %d frames / dur=%"PRId64"us / front=%"PRId64" media=%"PRId64"\n",
           n, m->total_frames, dur_us, front_size, media_end - front_size);

    /* 4. Replace the placeholder front, then return to the media tail. */
    int64_t seek_ret = avio_seek(pb, 0, SEEK_SET);
    if (seek_ret < 0) { ret = seek_ret; goto end; }
    ret = emit_front(s, pb, blob, blob_size);
    if (ret < 0) goto end;
    if (avio_tell(pb) != front_size) { ret = AVERROR_BUG; goto end; }
    seek_ret = avio_seek(pb, media_end, SEEK_SET);
    if (seek_ret < 0) { ret = seek_ret; goto end; }
    if (pb->error) { ret = pb->error; goto end; }

    if (m->super_moflex) {
        int64_t payload_off = avio_tell(pb);

        /* 1. NFO0: Library metadata */
        AVDictionaryEntry *title = av_dict_get(s->metadata, "title", NULL, 0);
        AVDictionaryEntry *date = av_dict_get(s->metadata, "date", NULL, 0);
        if (!date) date = av_dict_get(s->metadata, "year", NULL, 0);
        AVDictionaryEntry *genre = av_dict_get(s->metadata, "genre", NULL, 0);
        if (!genre) genre = av_dict_get(s->metadata, "genres", NULL, 0);
        AVDictionaryEntry *desc = av_dict_get(s->metadata, "comment", NULL, 0);
        if (!desc) desc = av_dict_get(s->metadata, "desc", NULL, 0);
        AVDictionaryEntry *showdesc = av_dict_get(s->metadata, "description", NULL, 0);
        if (!showdesc) showdesc = av_dict_get(s->metadata, "showdesc", NULL, 0);
        AVDictionaryEntry *category = av_dict_get(s->metadata, "category", NULL, 0);

        AVBPrint nfo;
        av_bprint_init(&nfo, 0, AV_BPRINT_SIZE_UNLIMITED);
        if (title) av_bprintf(&nfo, "title=%s\n", title->value);
        if (date)  av_bprintf(&nfo, "year=%s\n", date->value);
        if (category) av_bprintf(&nfo, "category=%s\n", category->value);
        if (genre) av_bprintf(&nfo, "genres=%s\n", genre->value);
        if (desc)  av_bprintf(&nfo, "desc=%s\n", desc->value);
        if (showdesc) av_bprintf(&nfo, "showdesc=%s\n", showdesc->value);

        if (nfo.len > 0) {
            avio_write(pb, "NFO0", 4);
            avio_wl32(pb, nfo.len);
            avio_write(pb, nfo.str, nfo.len);
        }
        av_bprint_finalize(&nfo, NULL);

        /* 2. ART5: Poster artwork (132x188 RGB565LE) */
        if (m->art_pkt && m->art_pkt->size >= 132 * 188 * 2) {
            avio_write(pb, "ART5", 4);
            avio_wl32(pb, 4 + 132 * 188 * 2);
            avio_wl16(pb, 132);
            avio_wl16(pb, 188);
            avio_write(pb, m->art_pkt->data, 132 * 188 * 2);
        }

        /* 3. LNG0: Primary in-band audio language */
        if (m->audio_stream_index >= 0) {
            AVDictionaryEntry *in_lang = av_dict_get(s->streams[m->audio_stream_index]->metadata, "language", NULL, 0);
            if (in_lang && in_lang->value && in_lang->value[0]) {
                char l4[4] = {0};
                for (int k = 0; k < 3 && in_lang->value[k]; k++) {
                    char c = in_lang->value[k];
                    if (c >= 'a' && c <= 'z') c += 'A' - 'a';
                    l4[k] = c;
                }
                avio_write(pb, "LNG0", 4);
                avio_wl32(pb, 4);
                avio_write(pb, l4, 4);
            }
        }

        /* 4. SUB1: Subtitle tracks */
        for (int k = 0; k < m->nb_tr_subs; k++) {
            if (m->tr_subs[k].dyn) {
                uint8_t *srt_buf = NULL;
                int srt_len = avio_close_dyn_buf(m->tr_subs[k].dyn, &srt_buf);
                m->tr_subs[k].dyn = NULL;
                if (srt_len > 0) {
                    char l4[4] = {0};
                    for (int j = 0; j < 3 && m->tr_subs[k].lang[j]; j++) {
                        char c = m->tr_subs[k].lang[j];
                        if (c >= 'a' && c <= 'z') c += 'A' - 'a';
                        l4[j] = c;
                    }
                    avio_write(pb, "SUB1", 4);
                    avio_wl32(pb, 4 + srt_len);
                    avio_write(pb, l4, 4);
                    avio_write(pb, srt_buf, srt_len);
                }
                av_free(srt_buf);
            }
        }

        /* 5. AUD1: trailer audio, one section per track */
        for (int t = 0; t < m->nb_tr_aud; t++) {
            uint8_t *aud_bytes = NULL;
            int aud_len = 0;

            if (m->tr_aud[t].aud_dyn) {
                aud_len = avio_close_dyn_buf(m->tr_aud[t].aud_dyn, &aud_bytes);
                m->tr_aud[t].aud_dyn = NULL;
            } else if (m->tr_aud[t].pcm_dyn) {
                uint8_t *pcm_raw = NULL;
                int pcm_len = avio_close_dyn_buf(m->tr_aud[t].pcm_dyn, &pcm_raw);
                m->tr_aud[t].pcm_dyn = NULL;
                if (pcm_len > 0) {
                    int channels = m->tr_aud[t].channels > 0 ? m->tr_aud[t].channels : 2;
                    if (channels > 2) channels = 2;
                    int16_t *pcm = (int16_t *)pcm_raw;
                    int total_samples = pcm_len / (channels * (int)sizeof(int16_t));
                    AVIOContext *aud_pb = NULL;
                    if (avio_open_dyn_buf(&aud_pb) >= 0) {
                        int step_idx[2] = {0, 0};
                        int pred[2] = {0, 0};
                        int pos = 0;
                        while (pos < total_samples) {
                            int n = total_samples - pos;
                            if (n > 1024) n = 1024;
                            n -= n % 256;
                            if (n <= 0) break;
                            for (int c = 0; c < channels; c++) {
                                avio_wl16(aud_pb, (uint16_t)step_idx[c]);
                                avio_wl16(aud_pb, (uint16_t)(int16_t)pred[c]);
                            }
                            for (int sf = 0; sf < n / 256; sf++) {
                                int base = pos + sf * 256;
                                for (int c = 0; c < channels; c++) {
                                    for (int k = 0; k < 256; k += 2) {
                                        int s_lo = (base + k < total_samples) ? pcm[(base + k) * channels + c] : 0;
                                        int s_hi = (base + k + 1 < total_samples) ? pcm[(base + k + 1) * channels + c] : 0;
                                        uint8_t lo = ima_encode_nibble(&pred[c], &step_idx[c], s_lo);
                                        uint8_t hi = ima_encode_nibble(&pred[c], &step_idx[c], s_hi);
                                        avio_w8(aud_pb, lo | (hi << 4));
                                    }
                                }
                            }
                            pos += n;
                        }
                        aud_len = avio_close_dyn_buf(aud_pb, &aud_bytes);
                    }
                }
                av_free(pcm_raw);
            }

            if (aud_len > 0 && aud_bytes) {
                char l4[4] = {0};
                for (int j = 0; j < 3 && m->tr_aud[t].lang[j]; j++) {
                    char c = m->tr_aud[t].lang[j];
                    if (c >= 'a' && c <= 'z') c += 'A' - 'a';
                    l4[j] = c;
                }
                avio_write(pb, "AUD1", 4);
                avio_wl32(pb, 12 + aud_len);
                avio_wl32(pb, m->tr_aud[t].rate > 0 ? m->tr_aud[t].rate : 44100);
                avio_wl16(pb, m->tr_aud[t].channels > 0 ? m->tr_aud[t].channels : 2);
                avio_wl16(pb, 1024);
                avio_write(pb, l4, 4);
                avio_write(pb, aud_bytes, aud_len);
                av_free(aud_bytes);
            }
        }

        /* 6. Footer */
        avio_wl64(pb, (uint64_t)payload_off);
        avio_write(pb, "CSXTRA01", 8);
    }

    ret = 0;

end:
    m->dyn = NULL;  /* never close s->pb as a dynamic buffer */
    av_free(blob);
    return ret;
}

static void moflex_deinit(AVFormatContext *s)
{
    MOFLEXMuxContext *m = s->priv_data;
    if (m->aenc_inited)
        mobi_aenc_close(&m->aenc);
    for (int i = 0; i < m->nq; i++)
        av_free(m->q[i].data);
    av_freep(&m->q);
    av_freep(&m->sp_frame);
    av_freep(&m->sp_ts);
    av_freep(&m->sp_off);
    if (m->dyn) {
        uint8_t *b;
        avio_close_dyn_buf(m->dyn, &b);
        av_free(b);
        m->dyn = NULL;
    }
    for (int k = 0; k < m->nb_tr_aud; k++) {
        uint8_t *b;
        if (m->tr_aud[k].pcm_dyn) {
            avio_close_dyn_buf(m->tr_aud[k].pcm_dyn, &b);
            av_free(b);
            m->tr_aud[k].pcm_dyn = NULL;
        }
        if (m->tr_aud[k].aud_dyn) {
            avio_close_dyn_buf(m->tr_aud[k].aud_dyn, &b);
            av_free(b);
            m->tr_aud[k].aud_dyn = NULL;
        }
    }
    for (int k = 0; k < m->nb_tr_subs; k++) {
        if (m->tr_subs[k].dyn) {
            uint8_t *b;
            avio_close_dyn_buf(m->tr_subs[k].dyn, &b);
            av_free(b);
            m->tr_subs[k].dyn = NULL;
        }
    }
    if (m->art_pkt)
        av_packet_free(&m->art_pkt);
}

/* ----------------------------------------------------------------
 * Muxer registration
 * ---------------------------------------------------------------- */
#include "libavutil/opt.h"
#define OFFSET(x) offsetof(MOFLEXMuxContext, x)
#define ENC AV_OPT_FLAG_ENCODING_PARAM

static const AVOption moflex_options[] = {
    { "mo_audio",   "MobiClip audio codec",      OFFSET(audio_codec), AV_OPT_TYPE_INT,
      {.i64 = -1}, -1, 2, ENC, "mo_audio" },
    { "fastaudio",  "FastAudio", 0, AV_OPT_TYPE_CONST, {.i64 = 0}, 0, 0, ENC, "mo_audio" },
    { "adpcm",      "ADPCM",     0, AV_OPT_TYPE_CONST, {.i64 = 1}, 0, 0, ENC, "mo_audio" },
    { "pcm",        "PCM",       0, AV_OPT_TYPE_CONST, {.i64 = 2}, 0, 0, ENC, "mo_audio" },
    /* VideoWithLayout ImageLayout (low nibble): 0=Interleave3DLeftFirst,
     * 1=Interleave3DRightFirst, 2=TopToBottom3DLeftFirst, 3=TopToBottom3DRightFirst,
     * 4=SideBySide3DLeftFirst, 5=SideBySide3DRightFirst, 6=Simple2D. 3DS 3D uses a
     * single video stream whose frames pack both eyes per this layout. */
    { "mo_layout",  "video 0 ImageLayout: 0-1 interleave3D,2-3 topbottom3D,4-5 sidebyside3D,6 simple2D",
      OFFSET(mo_layout), AV_OPT_TYPE_INT, {.i64 = 6}, 0, 255, ENC },
    { "mo_layout2", "video 1 ImageLayout (only used with a 2nd video stream)", OFFSET(mo_layout2),
      AV_OPT_TYPE_INT, {.i64 = 6}, 0, 255, ENC },
    /* Written to the 4C32 sync header as BE16(block_size-1); every block is
     * zero-padded out to this size.  Retail 3DS = 4096 (default); the 3DS SDK
     * encoder emits 2048-byte blocks instead. */
    { "mo_block",   "fixed block size in bytes, zero-padded (4096 = retail, 2048 = 3DS SDK)", OFFSET(block_size),
      AV_OPT_TYPE_INT, {.i64 = MOFLEX_BLOCK_DEFAULT}, 512, 65536, ENC },
    /* 1 = plain video descriptor (retail 2D movies, the 3DS SDK encoder),
     * 3 = MoLiveStreamVideoWithLayout (retail 3D movies), 0 = 1 for a 2D
     * movie and 3 for a 3D one. */
    { "mo_vdesc",   "video descriptor type (0 = plain for 2D and with layout for 3D, 1 = plain, 3 = with layout)", OFFSET(vdesc_type),
      AV_OPT_TYPE_INT, {.i64 = 0}, 0, 3, ENC },
    { "super_moflex", "Enable Super MOFLEX trailer with extra audio, subtitles and metadata (0=auto, 1=force)", OFFSET(super_moflex), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, ENC },
    { "smoflex",      "Alias for -super_moflex", OFFSET(super_moflex), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, ENC },
    { "gop_size",   "(ignored) keyframe interval", OFFSET(gop_size), AV_OPT_TYPE_INT,
      {.i64 = 0}, 0, INT_MAX, ENC },
    { "keyint",     "(ignored) keyframe interval", OFFSET(gop_size), AV_OPT_TYPE_INT,
      {.i64 = 0}, 0, INT_MAX, ENC },
    { NULL },
};

static const AVClass moflex_muxer_class = {
    .class_name = "moflex",
    .item_name  = av_default_item_name,
    .option     = moflex_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFOutputFormat ff_moflex_muxer = {
    .p.name         = "moflex",
    .p.long_name    = NULL_IF_CONFIG_SMALL("MobiClip MOFLEX"),
    .p.extensions   = "moflex",
    .priv_data_size = sizeof(MOFLEXMuxContext),
    .p.audio_codec  = AV_CODEC_ID_PCM_S16LE,
    .p.video_codec  = AV_CODEC_ID_MOBICLIP,
    .p.subtitle_codec = AV_CODEC_ID_SUBRIP,
    .write_header   = moflex_write_header,
    .write_packet   = moflex_write_packet,
    .write_trailer  = moflex_write_trailer,
    .deinit         = moflex_deinit,
    .p.flags        = AVFMT_NOTIMESTAMPS,
    .p.priv_class   = &moflex_muxer_class,
};
