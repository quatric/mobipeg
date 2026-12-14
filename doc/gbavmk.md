# VMKFS cartridges (gba-video-maker, GBAVideoGenerator)

Two homebrew tools that turn videos into Game Boy Advance ROMs share one file system, `VMKFS01`:
[gba-video-maker](https://github.com/Falko-toolis/gba-video-maker) (a "DVD maker" with a menu) and
[GBAVideoGenerator](https://github.com/BigChat88/GBAVideoGenerator) (a desktop app). The `gbavmk` demuxer
reads their ROMs. Decode only. No code was taken from either: the layout was read from their
sources and is described below, and the demuxer and tests are separate work. Neither project has
a license FFmpeg could take code under (gba-video-maker's allows modified copies with credit),
which is why this is a re-implementation of the format and not a port.

```
ffmpeg -i cart.gba out.mp4              # first video
ffmpeg -entry 1 -i cart.gba out.mp4     # second video (images and audio entries are not counted)
```

## File system

The player is followed, on a 256 byte boundary, by the file system. (For the large layout, the
loader is at 0, a player image at `0x2000` and the file system at `0x42000`; it is found by
scanning, the demuxer looks at the first MiB.) Little endian; offsets are from the start of the
file system.

```
"VMKFS01\0"  u32 version (1)  u32 count (1..256)
entries, 64 bytes each:
  u32 type          0 image, 1 audio, 2 video
  char name[32]
  u32 offset        of the data, 4 aligned
  u32 size
  u32 param1        video: VBlanks per frame
  u32 param2        video: frame count
  u32 thumb_offset  96x64 RGB555 thumbnail
  u32 reserved1     video: width << 16 | height, 0 means 120x80
  u32 reserved2     audio samples per VBlank << 16 | flags (0 means 304)
```

Flags: bit 0 compressed pictures, bit 2 ADPCM audio (bit 0 alone is ADPCM for an audio-only entry
in gba-video-maker; its video audio is always PCM).

## Video entry

Time is counted in VBlanks of the GBA's 59.7275 Hz (16777216 / 280896): a frame lasts `param1` of
them. Frames:

- not compressed: `nframes` records of 512 bytes (256 BGR555 colours; entries 252 to 255 belong
  to the player's seek bar) and `width * height` palette indices, row after row;
- compressed: `nframes + 1` u32 offsets from the start of the entry, the last one being the start
  of the audio; each frame is the 512 byte palette and a GBA BIOS LZ77 stream (type `0x10`, size
  `width * height`) of the indices, padded to 4.

Audio follows the frames: mono, `spv` samples per VBlank (152, 228, 304, 456 or 608, about 9 to
36 kHz). PCM is signed 8 bit; ADPCM is one independent block per VBlank, `4 + spv / 2` bytes:
predictor (i16), step index, a pad byte and the nibbles, low nibble first. As in vid2gba the 4
byte header is the state before the first sample, so it is decoded by the `vid2gba_audio` decoder
(it takes the block size from `block_align`).

Pictures are passed on as `PAL8` raw video with the palette as side data, the audio as PCM or
ADPCM. Frame rate is `16777216 / (280896 * param1)`; the sample rate is `spv * 59.7275` rounded.

## What was checked

`test_gbavmk.py`: ROMs built from this layout (with image and audio entries in between), raw and
LZ77 pictures against a Python model, PCM and ADPCM audio, the defaults, the large layout, entry
selection, refused entries, damaged files. No cartridge written by either tool has been decoded.
