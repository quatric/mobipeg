/*
 * MobiClip encoder packet payload extraction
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
#include <string.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/defs.h"
#include "libavutil/dict.h"
#include "libavutil/frame.h"
#include "libavutil/error.h"
#include "libavutil/mem.h"
#include "mo.h"

/*
 * Extract the pure MobiClip bitstream payload from an x264 Annex-B packet.
 *
 * x264 with -mobiclip 1 outputs H.264 Annex-B format: start codes + NAL
 * header byte + payload.  I-frames include SPS/PPS/SEI NALs before the IDR
 * slice; P-frames are usually just one non-IDR slice NAL.
 *
 * The MobiClip decoder (mobiclip.c) calls bswap16_buf on the raw packet data
 * and then reads bits directly — it expects the RAW MobiClip bitstream with:
 *   - No start codes
 *   - No NAL header byte
 *   - No emulation-prevention 0x03 bytes
 *   - All slice payloads concatenated
 *
 * Returns 0 on success (*out_data / *out_size set); caller must av_free(*out_data).
 * Returns AVERROR_INVALIDDATA if no slice NAL found.
 */
int ff_extract_mobiclip_payload(const uint8_t *src, int src_size,
                                uint8_t **out_data, int *out_size)
{
    uint8_t *out = av_malloc(src_size + AV_INPUT_BUFFER_PADDING_SIZE);
    int out_len = 0;
    int i = 0;

    if (!out)
        return AVERROR(ENOMEM);

    while (i < src_size) {
        /* Find next Annex-B start code */
        int sc_pos = -1, sc_len = 0;
        for (int j = i; j + 2 < src_size; j++) {
            if (j + 3 < src_size &&
                src[j]==0 && src[j+1]==0 && src[j+2]==0 && src[j+3]==1) {
                sc_pos = j; sc_len = 4; break;
            }
            if (src[j]==0 && src[j+1]==0 && src[j+2]==1) {
                sc_pos = j; sc_len = 3; break;
            }
        }
        if (sc_pos < 0) break;

        int nal_hdr = sc_pos + sc_len;
        if (nal_hdr >= src_size) break;

        int nal_type = src[nal_hdr] & 0x1f;
        int payload_start = nal_hdr + 1; /* skip the NAL header byte */

        /* Find end of this NAL (next start code or EOF).
         * IMPORTANT: for slice NALs (type 1-5), x264 in mobiclip mode does NOT
         * add emulation-prevention bytes (0x000003), so the raw bitstream data
         * can naturally contain 0x000001 sequences that look like start codes.
         * Stopping at such a "false" start code truncates the frame and causes
         * decoder desync.  Since each x264 packet contains at most one slice NAL
         * (SPS/PPS always precede it), extend a slice NAL to the end of the
         * packet rather than searching for the next start code. */
        int nal_end;
        if (nal_type >= 1 && nal_type <= 5) {
            /* Slice NAL: use full remaining packet to avoid false start code hits */
            nal_end = src_size;
        } else {
            /* Non-slice NAL (SPS, PPS, SEI, etc.): scan for the next start code */
            nal_end = src_size;
            for (int j = payload_start; j + 2 < src_size; j++) {
                if ((j + 3 < src_size &&
                     src[j]==0 && src[j+1]==0 && src[j+2]==0 && src[j+3]==1) ||
                    (src[j]==0 && src[j+1]==0 && src[j+2]==1)) {
                    nal_end = j;
                    break;
                }
            }
        }

        /* Only copy slice NALs (types 1-5); skip SPS(7), PPS(8), SEI(6), etc. */
        if (nal_type >= 1 && nal_type <= 5) {
            int copy_len = nal_end - payload_start;
            memcpy(out + out_len, src + payload_start, copy_len);
            out_len += copy_len;
        }

        i = nal_end;
    }

    if (out_len == 0) {
        av_free(out);
        return AVERROR_INVALIDDATA;
    }

    memset(out + out_len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    *out_data = out;
    *out_size = out_len;
    return 0;
}

int ff_mobiclip_video_size(FFMobiClipSplitter *sp, int width, int height,
                           const uint8_t *data, int size)
{
    const AVDictionaryEntry *e;
    int consumed = -1, ret;

    if (sp->failed)
        return AVERROR(ENOSYS);
    if (!sp->dec) {
        const AVCodec *vc = avcodec_find_decoder(AV_CODEC_ID_MOBICLIP);
        sp->failed = 1;
        if (!vc)
            return AVERROR_DECODER_NOT_FOUND;
        sp->dec   = avcodec_alloc_context3(vc);
        sp->frame = av_frame_alloc();
        sp->pkt   = av_packet_alloc();
        if (!sp->dec || !sp->frame || !sp->pkt)
            return AVERROR(ENOMEM);
        sp->dec->width        = width;
        sp->dec->height       = height;
        sp->dec->thread_count = 1;
        if ((ret = avcodec_open2(sp->dec, vc, NULL)) < 0)
            return ret;
        sp->failed = 0;
    }
    av_packet_unref(sp->pkt);
    if ((ret = av_new_packet(sp->pkt, size)) < 0)
        return ret;
    memcpy(sp->pkt->data, data, size);
    if ((ret = avcodec_send_packet(sp->dec, sp->pkt)) < 0)
        return ret;
    if ((ret = avcodec_receive_frame(sp->dec, sp->frame)) < 0)
        return ret;
    e = av_dict_get(sp->frame->metadata, "mobiclip_consumed_bytes", NULL, 0);
    if (e)
        consumed = atoi(e->value);
    av_frame_unref(sp->frame);
    return consumed >= 0 && consumed <= size ? consumed : AVERROR_INVALIDDATA;
}

void ff_mobiclip_splitter_free(FFMobiClipSplitter *sp)
{
    avcodec_free_context(&sp->dec);
    av_frame_free(&sp->frame);
    av_packet_free(&sp->pkt);
}
