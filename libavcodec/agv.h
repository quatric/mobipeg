/*
 * AGV1 (EZ-Flash GBA video player) shared definitions
 * Copyright (c) 2026 quatric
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

#ifndef AVCODEC_AGV_H
#define AVCODEC_AGV_H

#define AGV_WIDTH      240
#define AGV_HEIGHT     160
#define AGV_CELLS_W    (AGV_WIDTH / 4)
#define AGV_CELLS      (AGV_CELLS_W * (AGV_HEIGHT / 4))
#define AGV_MODE_BYTES (AGV_CELLS / 4)

#endif /* AVCODEC_AGV_H */
