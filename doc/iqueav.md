# iQue AV Centre ROM

The video in the iQue AV Centre GBA ROM, read the way
[iquedec](https://github.com/simontime/iquedec) (BSD-3-Clause) reads it. The `iqueav` demuxer
passes pictures on as `PAL8` raw video with the palette as side data, and the audio as signed
8 bit PCM. Decode only.

```
ffmpeg -f iqueav -i ique_av_centre.gba out.mp4
```

The format has to be named: its tables lie far past what format detection looks at, and nothing
in a ROM header is known to identify it.

## Layout

All pointers are ROM addresses (`0x08000000` + offset), little endian.

- A table of N pointers to pictures, then N pointers to palettes. iquedec has them at
  `0xB0BFB8`, with N = 1606. The demuxer finds a table by structure instead: a run of at least
  16 aligned pointers, each to a word whose upper 24 bits are 38400, followed by as many
  pointers to 512 bytes inside the ROM.
- A picture is a GBA BIOS LZ77 stream (type byte, 24 bit size 240 x 160 = 38400) of 8 bit
  palette indices. A palette is 256 RGB555 entries, widened with a plain shift left by 3 as
  iquedec does.
- 15 frames per second (option `framerate`).
- Audio is one block of signed 8 bit mono samples at 9000 Hz. Where it lies is only known for
  the ROM iquedec was written for (offset `0xCE2C80`, length `0xEB6C0`, found automatically
  when the table is at `0xB0BFB8` with 1606 pictures). For anything else, give the block with
  `-audio_offset` and `-audio_size`.

## What was checked

No iQue AV Centre ROM is available here, so none has been decoded. `test_iqueav.py` builds ROMs
with this layout and compares every picture with a separate Python LZ77 decoder fed random token
streams, checks the audio with and without the options, the known layout (a 12 MB ROM with 1606
pictures), damaged pictures and random damage.
