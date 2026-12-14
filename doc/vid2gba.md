# vid2gba cartridges

[vid2gba](https://github.com/BrandonKowalski/vid2gba) (MIT) turns videos into Game Boy Advance
ROMs: a small player plus a container, with an optional menu, splash and subtitles. The `.gba`
ROMs it writes are read by the `vid2gba` demuxer and the `vid2gba` / `vid2gba_audio` decoders.
Decode only: there is no encoder, and the container's menu, splash and subtitle images are
not exposed. The layout below is read from that project; the code here is separate.

```
ffmpeg -i cart.gba out.mp4                  # first video of the cart
ffmpeg -video 1 -i cart.gba out.mp4         # the second one on a multi-video cart
```

## Where the container is

The player holds `VGBAPTR\0` followed by a little-endian ROM address (`0x08000000` + offset). The
ROM header's game code is `VGBA`. The address points at the container, which starts with
`VID2GBA\0` and a version word (4 is the one read). A bare container file is read as well. The
player also keeps its own copy of the magic string next to the marker, so the address is
followed, and a magic found by scanning is not trusted.

## Container

Little endian; every offset is from the start of the container. The header is 160 bytes:

| offset | field |
|---|---|
| 0 | `VID2GBA\0` |
| 8 | version (4) |
| 16 | frames per second |
| 24 | frame count |
| 28 | width, height, x offset, y offset (u16 each) of the picture inside the 240x160 page |
| 36 | audio sample rate (13379) |
| 40 | audio samples |
| 44 | audio offset |
| 48 | offset of the frame table (one u32 offset per frame) |
| 60 | title, 32 bytes |
| 148 | number of videos |
| 152 | offset of the video table |

A video table entry is 64 bytes: frame count, frame table offset, audio offset, audio samples,
samples per frame, total samples (u32 each), width, height, x offset, y offset (u16 each),
a few display fields, the subtitle count and offset, and at 56 the frame rate. When the table is
there, the demuxer takes the video from it; the `video` option picks the entry.

## Video

A frame is one record, with no length stored; reading it tells where it ends:

```
u8  flags          bit 0 key, bit 1 starts a group of pictures (the palette follows)
u8  0
u16 codebook size  (at most 256)
[256 x u16]        RGB555 palette, only if bit 1 is set
[size x 4 bytes]   codebook: four palette indices, a 2x2 block (top row, then bottom row)
ops until every block of the picture is covered:
   op < 0x80       skip op + 1 blocks
   op >= 0x80      op - 0x7F blocks follow, one codebook index byte each
```

Blocks run left to right, top to bottom, over `width/2 x height/2`. They are drawn into one of
two 8 bit pages of 240x160, alternating frame by frame. A block that is skipped keeps what the
frame before the previous one drew there, so the decoder has to keep both pages. The first two
frames of every group update everything. A new palette applies from its record on. Output is the
cropped width x height picture as RGB24, widening each 5 bit channel by bit replication.

## Audio

Mono IMA ADPCM in blocks of 2048 samples: a 4 byte header (predictor as i16, step index, pad)
and 1024 bytes of nibbles, low nibble first. The header is the state before the first sample,
not a sample, which is why FFmpeg's `adpcm_ima_wav` (it emits the header) is not used. Blocks do
not depend on each other. The last block is trimmed to the stored sample count.

## What was checked

There is no cartridge written by the real tool on this machine, and it was not built or run.
The tests (`test_vid2gba.py`) build containers and ROMs from the layout above and compare with
an independent Python model of the decoder: every frame and sample, the page alternation, a
second video, a bare container, a hand-built record, damaged files, and the ADPCM step table
against FFmpeg's own. The repository's prebuilt player was only checked statically: marker at
`0x1818`, game code `VGBA`, empty address slot. Real cartridges have not been decoded.
