# ActImagine Mobiclip GBA v1

The first Mobiclip codec, in full-motion video of retail Game Boy Advance games (the
`mobiclip` crate counts 35 games and 188 streams). Read by the `gbamobi` demuxer and the
`gbamobi` / `gbamobi_audio` decoders; decode only.

Ported from the `mobiclip` Rust crate by JidouGhost-TL (https://github.com/JidouGhost-TL/mobiclip-rs,
MIT OR Apache-2.0), whose decoders are tested byte for byte against the retail ARM routines. This
is not the FVMV codec of the Pokemon cartridges (`fvmv`), which has its own container.

## Container

A stream is found anywhere in a ROM, 4 byte aligned. 32 byte little endian header: width
(64..288, a multiple of 8), height (48..160, a multiple of 8), frame rate (an IEEE float, 5..60),
video frames, audio frames, audio channels (0..2), audio sample rate, audio codec.

Then `u32` size of the frame type table and the table (one byte per frame: 0 intra, 1 inter,
2 inter plus block edge filter), `u32` size of the size table, `u32` size of the data, the size
table (`u16` largest frame, then a `u16` per frame) and the frames. With audio, the same again
with a type table that is skipped, for the audio frames.

The demuxer takes a header at every fourth byte when the whole stream hangs together: the frame
sizes add up to the data size and it all lies inside the file, and the first frame is intra.
Random data does not do that. `-resource N` picks the Nth stream; the default is the one with
the most frames.

## Video

BGR555 (red in the low five bits), at the cartridge's size.

* **Intra**: 16x16 blocks of 8 bytes: two colours and sixteen 2 bit indices into a palette of
  the two colours and the thirds between them, one sample per 4x4 pixels. The gaps are then
  filled by the GBA's BGR555 averaging, along the rows first and then down the columns two
  pixels at a time as the ARM code does it.
* **Inter**: `u16` length of the block decisions, `u16` length of the pixels, then those, then the
  motion bytes (two nibbles, each minus 8). Every 8x8 block is decided from a bit stream: skip
  (copy), copy from a motion offset, split in two (rows or columns), motion plus a 16 bit delta
  added to every pixel, or fill. The 2x1 and 1x2 leaves can also carry two literal pixels.
  Source coordinates are clamped into the picture.
* **Type 2** is an inter frame followed by a 50/50 filter across the 8x8 block edges (the pixel
  right of and the row below each edge).

## Audio

Each frame: `u32` number of bytes of 16 bit PCM it stands for, then the payload. Codec 0 is PCM16
reduced to 8 bits, codec 2 is a 2 bit ADPCM with an IMA step table (sixteen samples from one
word, low bits first; the half-step and one-and-a-half-step deltas are cut to 16 bits, which
matters at the top of the table). Stereo has a full channel after the other, each with its own
4 byte state (`i16` predictor, `u16` step index). Other codec ids (1 is a CELP codec) are not
decoded and the stream is read without audio. Output is 8 bit, as on the hardware.

## Testing

`tools/gba_video/gbamobi_golden` holds the crate's golden vectors, made by running the retail
ARM routines on synthetic inputs. `test_gbamobi.py` compiles `libavcodec/gbamobi.c` on its own and
checks the intra frame, the block filter, ten inter cases (every decision kind, the clamped
motion, the filtered type) and six audio cases against them. Stereo and PCM are checked against
an independent model in the test, and the demuxer and decoders through `ffmpeg` on built streams.

## Not verified

* No retail v1 ROM was available here, so no real stream has been decoded; the evidence is the
  golden vectors.
* The goldens each use their own reference frame, so a long chain is not covered. After a type 2
  frame the filtered picture is taken as the next reference; that is the natural reading but is not
  checked against the player.
* Seeking is not implemented (frames are read in order).
