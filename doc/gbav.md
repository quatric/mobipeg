# GbaVideo cartridges (soaresden/GbaVideo)

[soaresden/GbaVideo](https://github.com/soaresden/GbaVideo) turns a video into a Game Boy Advance
ROM with its own format: a web page or a command line encoder writes a `GBAV` container after a
small player. The `gbav` demuxer and `gbav` decoder read it. Decode only. The repository has no
license, so nothing was taken from it: the layout was read from its sources and is described
below, and the code and tests here are separate work.

```
ffmpeg -i cart.gba out.mp4              # first video
ffmpeg -video 1 -i cart.gba out.mp4     # second video of a multi-video cartridge
```

## Container

The container follows the player on a 256 byte boundary (it is found by scanning; the player holds
the string too, so the version and the first video's `VID1` mark are checked). Little endian.

```
"GBAV"  u16 version (1)  u16 count  u32 offset[count]   (offsets from the container start)
```

## Video (`VID1`), 64 byte header, offsets from the start of the video

```
 0  "VID1"
 4  u16 width, u16 height     multiples of 4, at most 160x128
 8  u8 VBlanks per frame      9  u8 flags (bit 0: audio)
10  u16 audio samples per VBlank (176, 224 or 304)   12  u16 timer reload
14  u16 key interval (pictures)
16  u32 picture count         20  u32 key count
24  u32 picture table         28  u32 key table
32  u32 audio offset          36  u32 audio bytes
40  i16 pa, i16 pd, i32 bgx, i32 bgy   (the affine background that scales the picture)
52  u32 title banner offset (a sprite sheet of the title, not exposed)
```

Key table: per key picture u32 picture number, i16 predictor, u8 step index, u8 zero. Picture
table: u32 offset per picture.

## Pictures

A record: u16 flags (bit 0 a new codebook of 2x2 patterns for four-pattern blocks follows, bit 1 a
new codebook for single-pattern blocks), each as u16 count and count * 4 BGR555 words; then a
2 bit type per 4x4 block, four to a byte, low bits first, then the payload in block order:

| type | meaning | payload |
|------|---------|---------|
| 0 | same pixels as the previous picture | none |
| 1 | one 2x2 pattern enlarged to 4x4 | u8 index in the second codebook |
| 2 | four 2x2 patterns | four u8 indices, top left first, in the first codebook |
| 3 | one colour | u16 |

Codebooks stay until replaced. Two 160x128 pages alternate: a picture goes to the page the previous
one is not on. Key pictures replace both codebooks. The pictures are decoded at their own size
(`bgr555le`); the player scales them to the 240x160 screen, which shows up here only as a sample
aspect ratio when `pa` and `pd` differ.

## Audio

One IMA ADPCM stream of `pictures * vpf * spv` samples, low nibble first, from a zero state. The
file stores the decoder state at each key picture, so the demuxer emits one packet per key interval
with that state as the four byte header of the `vid2gba_audio` decoder (the same block layout,
`block_align` = 4 + half the samples); a short last interval is padded and trimmed with skip
samples. Time base is the VBlank (16777216 / 280896 Hz); frame rate is 59.7275 / vpf.

## What was checked

`test_gbav.py`: ROMs built from this layout against a Python model of the block codec and of the
ADPCM restart (key intervals, a short last one, three videos, maximum size, an affine aspect, files
with decoy marks), refused headers, truncated records, damaged files. No cartridge written by
GbaVideo has been decoded.
