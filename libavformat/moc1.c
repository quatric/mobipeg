/*
 * MOC1 recogniser (encrypted early MobiClip clips)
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
 * Recognises the MOC1 container the early Mobiclip phone tools wrote, so it is
 * reported for what it is instead of failing as a truncated file.
 *
 * Layout: "MOC1", u32le payload size (file size - 8), then the payload. The
 * payload is encrypted: the Mobiclip encoder of that time carries an author
 * key pair (MoCoder-PublicCert / MoCoder-PrivateKey) and licenses a clip per
 * zone and device, and the clips share a 128 byte block at the start of the
 * payload per author (consistent with a wrapped key). Without the key
 * material there is nothing to demux, so this only identifies the format.
 * See doc/mobiclip_moc1.md.
 */

#include "libavutil/intreadwrite.h"

#include "avformat.h"
#include "demux.h"

static int moc1_probe(const AVProbeData *p)
{
    if (p->buf_size < 8 || memcmp(p->buf, "MOC1", 4))
        return 0;
    /* The size field is the payload length, so it pins the whole file. */
    if (AV_RL32(p->buf + 4) < 128)
        return 0;
    return AVPROBE_SCORE_MAX;
}

static int moc1_read_header(AVFormatContext *s)
{
    av_log(s, AV_LOG_ERROR,
           "MOC1 is an encrypted, licensed MobiClip format; the clip's key "
           "is needed to read it\n");
    return AVERROR_PATCHWELCOME;
}

const FFInputFormat ff_moc1_demuxer = {
    .p.name         = "moc1",
    .p.long_name    = NULL_IF_CONFIG_SMALL("MobiClip MOC1 (encrypted)"),
    .p.extensions   = "mo",
    .read_probe     = moc1_probe,
    .read_header    = moc1_read_header,
};
