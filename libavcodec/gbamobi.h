/*
 * ActImagine Mobiclip GBA v1 codec core (BGR555 video, 2-bit ADPCM / PCM audio)
 * Copyright (c) 2026 quatric - quatricsoftware@gmail.com
 *
 * Ported from the "mobiclip" Rust crate by JidouGhost-TL (MIT OR Apache-2.0),
 * whose decoders are tested byte for byte against the retail ARM routines.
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

#ifndef AVCODEC_GBAMOBI_H
#define AVCODEC_GBAMOBI_H

#include <stdint.h>

/* Frame types of the container's type table. */
#define GBAMOBI_FRAME_I      0   /* intra */
#define GBAMOBI_FRAME_P      1   /* inter */
#define GBAMOBI_FRAME_P_DEBLOCK 2 /* inter, then the 8x8 block edge filter */

/* Audio codec ids of the container header. */
#define GBAMOBI_AUDIO_PCM16  0
#define GBAMOBI_AUDIO_ADPCM2 2

/* Pixels are BGR555 in a uint16_t (red in the low five bits), as on the GBA.
 * Video functions return 0, or a negative value for damaged data. */

/** Intra frame: width and height must be multiples of 16. */
int ff_gbamobi_iframe(const uint8_t *frame, int size, uint16_t *fb,
                      int width, int height);

/** Inter frame against prev: width and height must be multiples of 8. */
int ff_gbamobi_pframe(const uint8_t *frame, int size, const uint16_t *prev,
                      uint16_t *dst, int width, int height);

/** The 50/50 filter across the 8x8 block edges (width must be even). */
void ff_gbamobi_deblock(uint16_t *fb, int width, int height);

/**
 * Decode one audio frame (u32 byte count of the 16 bit PCM it stands for,
 * then the payload) into signed 8 bit samples, channels interleaved.
 * @return the number of values written to out, or a negative value
 */
int ff_gbamobi_audio_frame(int channels, int codec, const uint8_t *frame,
                           int size, int8_t *out, int out_cap);

/** Samples per channel the frame decodes to, or a negative value. */
int ff_gbamobi_audio_samples(int channels, int codec, const uint8_t *frame,
                             int size);

#endif /* AVCODEC_GBAMOBI_H */
