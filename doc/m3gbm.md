# M3 Movie Player files (`.gbm`, `.gbs`)

M3 Movie Converter 1.x writes a video file (`.gbm`) and an audio file (`.gbs`) for the movie player
of the M3 flash cartridges. [ReXtal](https://github.com/ArcheyChen/ReXtal_GBA_M3_video_decoder)
is a third-party player for them; its packager appends both files to a ROM in a GBFS archive. The
`m3gbm` demuxer and the `m3gbm` and `m3gbs` decoders read all three: a `.gbm`, a `.gbs`, or such a ROM.
Decode only.

```
ffmpeg -i movie.gbm out.mp4
ffmpeg -i movie.gbs out.wav
ffmpeg -i cart.gba out.mp4              # movie.gbm and movie.gbs of the archive, together
ffmpeg -framerate 15 -i movie.gbm ...   # the files do not state a rate; the player uses 10
```

## Provenance and licence

The layout was read from ReXtal's source, which is published under a custom "Copyleft +
Non-Commercial" licence and asks that reprints or modifications credit
<https://github.com/ArcheyChen/ReXtal_GBA_M3_video_decoder>. The demuxer and decoders here are
separate code, but the two ADPCM delta tables in `libavcodec/m3gbs_data.h` are copied from that
source (they are the values its authors took from the vendor's decoder, and differ from the textbook
IMA ones). Anyone redistributing this tree should check that against the licence; the files can be
removed together with `m3gbm.c`, `m3gbs.c` and the demuxer without affecting anything else.

## GBM video

`"GBAM"` and the converter generation (6, 5 or 4) at offset 0x10 in a 0x200 byte header, then records
of `u16 length` and that many bytes, until a length of 0 or 0xFFFF. Pictures are 240x160 RGB555
(`bgr555le` here), 10 per second, every picture depends on the one before.

A record is `u16 flag_bytes ^ key`, `u16 palette_bytes`, the bit stream, the colours (u16 each), and
the codes (a byte each) to the end. The key is 0xD669 (generation 6), 0xD6AC (5) or 0 (4). The bit
stream is read as little endian 32 bit words, most significant bit first.

The picture is 30x20 blocks of 8x8. Each block reads two bits:

| bits | meaning |
|------|---------|
| 00 | unchanged |
| 01 | copy: one code byte |
| 10 | halve it (see below) |
| 11 | one more bit: 0 add a colour difference to a copy (a code byte, a colour), 1 fill with a colour |

A code byte is a distance from the block in the previous picture: `(code >> 4) - 8` rows and
`(code & 15) - 8` columns, as one linear pixel offset (it may wrap across a row end; a block that
would read outside the picture is an error here). Halving: sizes 8x8, 8x4, 4x8, 2x8, 4x4, 8x2, 2x4,
4x2 and 2x2 read one bit, 0 for a top and bottom half and 1 for a left and right one (so 8x8 gives 8x4
or 4x8, 8x4 gives 8x2 or 4x4, 4x8 gives 4x4 or 2x8, 2x8 gives 2x4 or 1x8, 4x4 gives 4x2 or 2x4, 8x2 gives
8x1 or 4x2, 2x4 gives 2x2 or 1x4, 4x2 gives 4x1 or 2x2, 2x2 gives 2x1 or 1x2); 1x8, 1x4 into top and
bottom, and 8x1, 4x1 into left and right, read no bit. 1x2 and 2x1 blocks are not halved: code 10 is
the colour-difference copy and 11 reads a bit (0 one colour, 1 two colours, top and bottom or left and
right).

The colour difference is added to two pixels at once, as a 32 bit word with bit 15 of both cleared,
so a carry out of the left pixel is added to the right one; single column blocks add to one pixel
and wrap at 16 bits. The files depend on this being done exactly this way.

## GBS audio

`"GBAL"`, a u32 size, `"MUSI"`, a u32, and the mode (0 to 4) at 0x10 in a 0x200 byte header, then
fixed size blocks. A block starts with a u16 predictor and a u16 step index per channel and is
decoded on its own.

| mode | what | block | rate |
|------|------|-------|------|
| 0 | stereo 4 bit IMA, left in the low nibble | 0x400 | 22050 |
| 1 | mono 3 bit, 8 codes in 3 bytes (big endian 24 bit number, first code in the low bits) | 0x400 | 44100 |
| 2 | mono 4 bit IMA, low nibble first | 0x200 | 22050 |
| 3 | mono 2 bit, 4 codes a byte from the low bits | 0x200 | 22050 |
| 4 | as 3 | 0x100 | 11025 |

Modes 0 and 2 store the predictor plus 0x8000; the others keep an unsigned 16 bit predictor that is
centred on output. The player keeps the top 8 bits of each sample; the decoder gives all 16. Rates
come from the player's source; the mode 1 value is a guess (its comments disagree between 11025 and
44100; the code says 44100), and the `audio_rate` option sets it. A last partial block is ignored.

## What was checked

`test_m3gbm.py`: files and GBFS ROMs built from this description, using a Python model of the video
decoder written the way the player is (a running byte offset that each block size advances its own
way) against a decoder that recurses on position and size, all five audio modes, the three
generations, options, terminators, truncated files, refused records and damaged files. No file from
M3 Movie Converter has been decoded, and the 10 frames per second and the audio rates are as the
player assumes them.
