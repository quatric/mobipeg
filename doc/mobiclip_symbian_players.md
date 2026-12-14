# What the Symbian players and phone packages show

A pass over the Symbian installers in the Actimagine and Mobiclip archive on the Wayback
Machine (`.sis` packages for S60 and UIQ). Everything here was read statically: the
packages were unpacked by carving their zlib streams and the ARM code was disassembled,
never run.

## What is in them

* `MOC3` clips the earlier passes never saw: `BigHead-demo` (`gvi3`, an Em-Flash movie, read by
  `moc3`), `Jetski` and `Motocross` (`vxs1` and `wxs1`), and the two ringtones
  `Ringtone5_Jetski` / `Ringtone6_Motocross` (magic `MOR3`, type `vid3`).
* The players themselves as plain ARM E32 images (S60 v2 builds are not compressed): the
  95 KB `Mobiclip.app`, a 177 KB build, the 303 KB and 238 KB demo apps, and the 652 KB
  `MobiclipPlayer` for S60 v2. The later S60 v3 and UIQ 3 builds are deflate compressed E32
  images and were not unpacked.

## Container classes, from the ARM code

The player classifies a clip by its magic and the tag at offset 8 (`moc3_probe` has the same
test):

| magic | `MOC2`, `MOC3`, `MOR3` (ringtone video), `MOA3` (music) |
| --- | --- |
| Em-Flash | `fla2`, `gvi3` |
| video | `vid2`, `vid3`, `vxs1`, `wxs1`, `fvhd` |
| music | `mus1`, `Mus1`, `mus2`, `Mus2` |

Each video type has its own decoder class in the player (a different constructor for
`vid2`/`vid3`, for `vxs1` and for `wxs1`). No sample with an `fvhd` tag is in the archive.

`moc3` recognises these tags and `MOR3`/`MOA3`, decodes `vid3`, `vxs1` and `wxs1` (below) and refuses
what it cannot decode with a message that says so, instead of passing the payload to the Mobiclip
decoder as it once did for `vid3`.
## The `vid3` format (decoded)
`vid3` is read by the `moc3` demuxer and the `mocvid3` decoder (`libavcodec/mocvid3.c`, whose
header comment describes the bitstream). The file is the usual `MOR3` header (240 bytes of
header region, see `moc3.c`) followed by:
* eight `u32` at offset 0xf0: width, height, frame rate (8.8 fixed point, 0x1900 = 25 fps in
  both files), a word that is the file size minus 288 (where a signature-looking trailer
  starts), a word of unknown meaning (5632 and 8668), the size of the longest audio chunk (120) and two
  more words (96 and 1) that the player stores but this decoder has no use for. Both ringtones are
  176x160, and not the 120x96 that the words at 0x104 suggest: the picture size is the first
  two words, and the player's object holds those two.
* 96 records from 0x110, each a 16 byte head (`u32` size of the rest, two equal negative
  `i32`, `u32` frame number), then a `u32` size that covers the picture, the picture
  (`u32` A, `u32` B and the streams, A + B + the bit words = that size minus 8), and the audio:
  a `u32` length, 80 or 120 bytes alternating, and that many bytes of `mus1` blocks (2 or 3 of
  them, 40 bytes each, see "The mus1 audio"). The sample rate is in no header word: the 25
  pictures a second carry 238 blocks in 96 pictures, which is 16000 Hz (the word 120 above is
  the size of the longest audio chunk, as the last header word of the other clips is). Both
  ringtones decode, bit exact against the player's routine, to 60928 samples.
* a record of size 0 and the trailer (an RSA-looking signature block).
The picture is RGB555 (red in the high bits), 16 bits per pixel, predicted from the previous
picture, coded as a quad tree of 8x8 blocks that split down to 2x1 and 1x2 pixels, with a
byte stream of motion vectors (dx, dy in -8..7), a stream of 16 bit colours and a stream of
mode bits; the modes are skip, motion copy, split, motion copy plus colour difference,
flat colour with feathered edges, 4x4 palette blocks (two colours, two interpolated ones, 2
bit selectors) and an 8x8 block of palette samples on a 4x4 grid that is interpolated, and
two raw pixels. The routines work on pairs of pixels in 32 bit registers, so carries and
dropped bits spill from one pixel into the next, and the decoder reproduces that.
How it was found, since the decoder only exists as ARM code in the players:
* the geometry first looked like 120x96 from the header, and a Mobiclip decode of the data
  failed at once (invalid quantiser): not the MOC5 bitstream;
* the ARM code of the frame decoder, its fifteen block routines (one per block size: 8x8,
  8x4, 4x8, 8x2, 2x8, 8x1, 1x8, 4x4, 4x2, 2x4, 4x1, 1x4, 2x2, 2x1, 1x2), the motion table
  and the palette table were read from the disassembly (Ghidra for the structure, rizin for
  the raw instructions);
* a small ARM interpreter was written to run that code on the pictures (as data: nothing from
  the packages was run natively). Picture sizes that made all three streams of every
  record end exactly where the record ends gave 176x160, which then agrees with the
  first header words and shows the Actimagine logo and the jet ski;
* a Python model of the codec was written block routine by block routine, each one tested
  against the ARM routine on thousands of random streams (pixels written, stream
  positions and bit register all equal), then on all 96 pictures of both clips;
* the C decoder gives the same 192 pictures bit for bit.
The interpreter and the model are not part of the repository; `test_mocvid3.py` carries a
compact model and compares random streams with ffmpeg's output, and checks the two real clips
by md5 when `VID3_RINGTONE5` and `VID3_RINGTONE6` point at their `00_0002ca.bin`.
## Reading the decoder with Ghidra

The ARM code of a plain S60 v2 build (`Motocross-s60.sis`, 303 KB) loads in a headless Ghidra
once it is wrapped in a minimal ELF: one executable segment at 0x10000000 holding the E32
image's code (from the code offset in its header, 0x7c, for `text size` bytes). Ghidra 12
needs Java 25 or newer. That finds about 1600 functions. The addresses below are those of this
build's ELF; a file offset is the address minus 0x10000000 plus 0x7c.

* The class for `vid2`/`vid3` has its vtable at 0x10047380. Its init method (0x10005670) reads
  the header words in order into the object: word 0, then width, height, the word at +0x14,
  the word at +0x18, the word at +0x20, then two more that `vid2` reads and `vid3` sets to zero.
  It allocates two frame buffers of `width * height * 2` bytes, so the picture is 16 bits per
  pixel and is double buffered. The decode method (0x10005914) swaps the buffers and calls the
  frame decoder through a pointer to 0x100381cc.
* That decoder (0x100381cc) walks the picture in blocks of 8 by 8 pixels (width and height
  shifted right by 3), one call of the block routine at 0x100346b4 per block, and steps 16
  bytes (eight 16 bit pixels) along a row. A neighbouring routine (0x100384cc) unpacks ten
  words of the stream into one block description of many 3 bit fields.
* So `vid3` is a block codec on 16 bit pixels with no DCT, as the FastVideo sheet says. The
  block routines and their tables are described above.
* `wxs1` is not only in the Symbian demos: the user's Windows Mobile package (`Treo700`,
  `autoplay.mo`, 1.8 MB) and the Palm OS package in `Treo650.rar` (`Mobiclip.mo`, 4 MB) are
  both `MOC3` clips of type `wxs1`. No file with the magic `MOC4` exists in the archive, the
  `mobicrap` folder, the SDK extract or anywhere else on the SSD that was scanned (about 780,000
  files, not the whole disk), and none of the players contain the string.

## The `wxs1` format (decoded)

`wxs1` is read by the `moc3` demuxer and the `mocwxs1` decoder, which is the `mobiclip`
decoder (`libavcodec/mobiclip.c`) with the tables of the phone players. Three clips are
known: `Motocross` (a Symbian demo, 176x208, 25 fps, 1197 frames), `autoplay.mo` of the
Windows Mobile package (240x224, 24 fps, 2104 frames) and `Mobiclip.mo` of the Palm OS package
(320x304, 25 fps, 2192 frames).

Container (`moc3_read_wxs1_header` in `libavformat/moc3.c` has the layout): nine `u32` at
offset `hdr_size` (width, height, rate in 8.8 fixed point, frame count, then flags, a trailer
position, an unknown word, the audio tag `mus1`/`Mus1`/`mus2` and the size of the longest
audio chunk), then one record per
frame laid out like the `vid3` ones: `size`, two words that are only links between records,
the frame number, the size of the picture, the picture, and the audio of the frame (a 32 bit
length and that many bytes, 60 to 600 of them; see "The mus1 audio"). The picture is a MobiClip bitstream: 16 bit little endian words
read most significant bit first, as in the DS clips. Key frames are not only the first
record: the three clips have 11, 35 and 50 of them, at the scene cuts. The first bit of a
picture says, and the demuxer reads the records once when it opens a file it can seek in,
to index them, so that seeking goes back to the key frame before the time asked for.

Codec: the key frames are the DS bitstream unchanged (intra prediction, the same
transforms and the same two coefficient tables, chosen by the same header bit). The P frames
differ in one thing, the VLCs that code the macroblock partition and the motion reference:
they are the second of the two sets in `mobiclip.c` (the one the DS decoder uses when the
`moflex` bit of the key frame header is set). The header bit itself is never read by the
ARM code. The planes are YCgCo with the DS order of the chroma planes, so the decoder output is
RGB24 like the `.mods` one. With the DS tables a skip macroblock (`11`, then `1` for no
residual) is misread, which is what `test_mocwxs1.py` uses to pin the tables.

How it was found (all static, the ARM code was only ever run as data in an emulator):
* The clip type is dispatched at 0x1001e46c in the Motocross app (S60 v2, 303 KB), the `wxs1`
  factory is 0x100303ec and its class has a vtable at 0x10047344; its decode method
  (0x10030114) keeps the current picture and five references in a ring of six buffers and
  calls the frame decoder through a stub at 0x1003b8c0.
* That is a block of hand written ARM code (0x1003b8c0 to 0x10047344: tables, then code).
  Its first word branches to the frame decoder at 0x1003cfe0, its second is the stride of its
  buffers, 256. The decoder returns the number of bytes it used (the picture size, or two
  less when the picture ends in a padding word), which every frame of all three clips agrees
  with.
* The block was run in the Unicorn emulator on every picture of the three clips. For the two
  clips of at most 256 pixels the pictures of the emulated code were compared with the
  decoder's output pixel by pixel: 1197 and 2104 frames, Y and both chroma planes, no
  difference. The Palm clip is 320 wide and the code is built for a stride of 256, so it was
  not compared; its 2192 pictures decode without an error to a clean picture and use every byte.
* The first thing that looked wrong, P frames that failed after a few macroblocks, was the
  table set; the emulated code's 6 bit lookup for the macroblock type has the code lengths
  of the second set.

## Orientation of the 176x208 clips

The decoded pictures of `Motocross` (`wxs1`) and `Jetski` (`vxs1`), 176x208, are on their
side: the text and the logo burnt into the film read from the bottom up. The ringtones cut from
the same films (`vid3`, 176x160) and the clips for landscape screens (`Treo700`, `Treo650`)
are upright, so these two were made turned a quarter turn anticlockwise, presumably to
fill a portrait screen. The pixels are exactly the ones the player's code makes (checked above),
so the demuxer leaves them alone and gives every `wxs1` and `vxs1` clip that is taller than wide a
display rotation of a quarter turn clockwise; `ffmpeg` and other players that read it show the clip
upright, and `-noautorotate` gives the stored pixels. Whether the Symbian player itself turns the
picture, or expects the phone to be held sideways, was not found in its code; the rule is
by shape, from these two clips.

## The `vxs1` format (decoded)

`vxs1` is read by the `moc3` demuxer and the `mocvxs1` decoder. The one clip in the
archive is the Jetski demo (176x208, 25 fps, 1014 frames).

The container is the `wxs1` one with a tenth word in the header, the quantizer index (28), at
offset 28 where `wxs1` has the audio tag; the tag moves to 32 and the records start 40 bytes
after the header region instead of 36. Nothing in a picture says it is a key frame, so the
demuxer flags the first one only and a seek goes back to the start.

The pictures are the frames of the GBA Video `VXGB` codec, the one `gba_vx` reads
(`ff_vx_decode_gba_vframe` in `libavcodec/vx.c`): 16x16 macroblocks, intra prediction or
inter prediction from the last three pictures, CAVLC residuals with 4x4 transforms. Only the
container differs: a frame is a packet of its own, a bitstream of 16 bit little endian words
read most significant bit first, with no alignment between frames. The player's decoder is the
ARM code at 0x10023f08 (constructor 0x1002306c; a ring of four buffers with a pitch of 256, the
two chroma planes interleaved byte by byte). It scales the residuals with a table at 0x1003b330
(the H.264 dequantisation scales 10, 13, 16 ... times 2 to the quantizer divided by 6), which
`ff_vx_calc_qtab` expands in the same way. The colours are the VX ones (`Y + 2v`,
`Y - u/2 - v`, `Y + 2u`), and the clip looks right: a jet ski on a blue sea.

Checked the same way as `wxs1`: the ARM code was run in the Unicorn emulator on every picture
and the pictures (luma and both chroma planes) and the RGB output of the real `ffmpeg` agree
for all 1014 frames, no difference.

Two defects of `vx.c` that this clip's fuzzing found, in code the GBA decoders share and that
only a damaged stream reaches, are fixed: a run length longer than the zeros left (an
index below the first run table), and the 4x4 bookkeeping of a block at the right or bottom
edge, which wrote one cell beyond its table.

## Licensing, confirmed

The 652 KB S60 v2 player has the strings of an online licence check
(`get_keys.php?imei=%x&cid=%x&vsn=%x`, `KeyParams`, "Wrong unlock key", "This video is licensed
to a different owner", "The activation period for this video has expired"). So the phone-era
clips (MOC1 and later) are decrypted with per device keys fetched from Actimagine's server,
which agrees with `doc/mobiclip_moc1.md`. Those keys are not in the archive.

## The PDFs

The 94 distinct PDFs are datasheets and press releases. The only technical statements are the
FastVideo sheet (no DCT, wavelets or fractals, a 25 KB decoder, 30 fps at 240x160 on a 17 MHz
ARM) and the Moore's law whitepaper; neither gives a bitstream.

## The mus1 audio

The Jetski clip (`vxs1`) is tagged `mus1`, mono, and Motocross (`wxs1`) `Mus1`, stereo; the
capital letter makes the player create two `mus1` decoders and feed them the blocks of one chunk in
turn, left, right, left, and so on. It is a 44100 Hz speech-style codec (CELP-like: a lattice
filter driven by sparse pulses), 40 bytes for 256 samples, about 6.9 blocks per picture (the
chunks are 7 or 6 blocks, 280 or 240 bytes, per channel). Every bit pattern is a valid block.
`libavcodec/mocmus1.c` decodes it as the `mocmus1` codec and the `moc3` demuxer makes the
audio stream; the comment at the top of the decoder describes the fields. The decoder is bit
exact against the player's own ARM routine (`FUN_10038c04` of the Symbian player, run under an
emulator) on all the blocks of both clips, 6983 and 16498 of them, including the filter
state running from block to block. The tables (`libavcodec/mocmus1_data.h`) are the
player's, read from its image.

The ringtones (`vid3`) carry the same codec mono at 16000 Hz, 2 or 3 blocks to a picture.

The demuxer needs the sizes to add up: the audio of a record is its 32 bit length and that many
bytes, which must be a whole number of blocks (of block pairs for `Mus1`), else the record has no
audio. Audio timestamps count samples; seeking goes to the key frame and the audio starts at the
sample the records before it add up to (found by the same pass that indexes the key frames).

## The mus2 audio

The Windows Mobile (`autoplay.mo`) and Palm OS (`Mobiclip.mo`) clips are tagged `mus2`. It is a
CELP style speech codec (linear prediction, a pitch copy and sparse pulses) at 16000 Hz,
mono, 128 samples to a block, and blocks of 10, 12, 14 or 20 bytes, so it is the smaller of the
two audio codecs (about 88 bytes per picture of 24 or 25 per second, 5 or 6 blocks, 28 to 36
kbit/s). The chunk of a record is whole blocks and, when the blocks add up to 2 mod 4 bytes,
two bytes of padding. `libavcodec/mocmus2.c` decodes it as `mocmus2`; the comment at the top
describes the fields, the tables (`mocmus2_data.h`) are the player's.

The decoder is bit exact against the player's routine (`FUN_10022d54`, the block decoder, run
under an emulator) on all the 10959 and 10960 blocks of the two clips and on synthetic streams
that use every pulse layout, every kind of pitch lag and restarts of the stream in the middle,
so the state (the excitation history, the reflection coefficients, the gain and the two
filters it moves between) runs from block to block as in the player. `Mus2` would be two of
them for stereo with the blocks alternating, as `Mus1` is; no clip has it, so that is the
player's code read and not seen.

## The `vid2` format (decoded)

`vid2` is read by the `moc3` demuxer and decoded by `mocvid3`: it is the same picture codec as
`vid3`, in another record layout. The only sample in the archive is `MexicoSmall.mo` (three
byte-identical copies, `m/MoFiles/`, `downloads/clip_15/` and the `mobicrap` folder): 168x208,
372 pictures, 14.88 s, with `mus1` sound at 16000 Hz.

After the 240 byte header region come LE32 words: width, height, a word that is 545 (not the
number of pictures), the file size less 280 (where the 280 byte signature-looking trailer
starts), 9960 and 1536 (unknown; the sound is present when the second is not 0). The records
begin at offset 0xf0 + 24, each one with a 16 byte head:

| offset | field |
| --- | --- |
| 0 | size of the record less 12 |
| 4 | minus the offset of the record from the first, LE32 (0 in the first) |
| 8 | the size of the record (the first word plus 12) in most of them; not used |
| 12 | size of the picture |
| 16 | the picture, a `mocvid3` picture |
| .. | the sound: a LE32 length, 120 and 80 alternately (3 and 2 blocks of `mus1`), and the blocks |

and the next record follows directly. That makes 25 pictures a second, 640 samples at 16000 Hz
each. The records stop at the offset of word 3, where the trailer starts.

How it was found: a first reading of the file as chunks (size, picture size, picture, sound)
walked 211 chunks and was wrong in a way that was easy to miss: the pictures decoded, but from
the sixth on they were corrupt, because the "sound" of some chunks was followed by several
kilobytes that were more records. The last eight bytes of every record are the first two words
of the next, which is what gave the layout away. The pictures of the right reading are clean
(checked by eye; there is no player to compare with in the archive), and `mocvid3` itself was
checked against the ARM code on `vid3`. The picture is a landscape film turned a quarter turn,
as in the `wxs1` clips for portrait screens, so it carries the same rotation.

## What is left

* `fvhd` and `MOA3` have no sample in the archive (see "The `vid2` format" for what the one
  `vid2` file is), so nothing can be checked against them.
* `.mopk` files are zip archives: `Folder.mopk` holds `Other.mo`, a header-only MOC5 clip (an RSA
  `pc` signature, a `TH` record, `cc` captions and `HE`, with no frames) that names a folder in
  the player, `WinMobilePlayer.mopk` holds the Windows Mobile player as two `.cab` files, and
  `playlist.mopk` only a title. The `.cab` players were not unpacked.
* A MOC5 clip can start with its `pc` signature instead of `TL`, as `Other.mo` does. The `mo`
  probe used to require `TL` first and so did not recognise it; it now accepts either.
