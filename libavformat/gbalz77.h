/*
 * GBA BIOS LZ77 decompression for the cartridge demuxers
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

#ifndef AVFORMAT_GBALZ77_H
#define AVFORMAT_GBALZ77_H

#include <stdint.h>

#include "libavutil/common.h"
#include "libavutil/error.h"
#include "libavutil/intreadwrite.h"

/**
 * Decompress a GBA BIOS LZ77 stream (type byte, 24 bit size, then flag bytes
 * with literals and 2 byte back references) into exactly out_size bytes.
 * The size in the header has to be out_size.
 *
 * @return the number of input bytes used, or a negative error code
 */
static inline int ff_gba_lz77(const uint8_t *in, int in_size,
                              uint8_t *out, int out_size)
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

#endif /* AVFORMAT_GBALZ77_H */
