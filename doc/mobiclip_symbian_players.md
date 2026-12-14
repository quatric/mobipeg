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

`moc3` recognises these tags and `MOR3`/`MOA3`, decodes `vid3` (below) and refuses what it
cannot decode with a message that says so, instead of passing the payload to the Mobiclip
decoder as it once did for `vid3`.
## The `vid3` format (decoded)
`vid3` is read by the `moc3` demuxer and the `mocvid3` decoder (`libavcodec/mocvid3.c`, whose
header comment describes the bitstream). The file is the usual `MOR3` header (240 bytes of
header region, see `moc3.c`) followed by:
* eight `u32` at offset 0xf0: width, height, frame rate (8.8 fixed point, 0x1900 = 25 fps in
  both files), a word that is the file size minus 288 (where a signature-looking trailer
  starts), a word of unknown meaning (5632 and 8668), and three more words (120, 96 and 1)
  that the player stores but this decoder has no use for. Both ringtones are
  176x160, and not the 120x96 that the words at 0x104 suggest: the picture size is the first
  two words, and the player's object holds those two.
* 96 records from 0x110, each a 16 byte head (`u32` size of the rest, two equal negative
  `i32`, `u32` frame number), then a `u32` size that covers the picture, the picture
  (`u32` A, `u32` B and the streams, A + B + the bit words = that size minus 8), and 76 or 116
  bytes, alternating, of audio. The audio is probably the `mus1` codec of the player (its
  class tag is stored in the same object) and is not decoded: the bytes are high-entropy and
  carry about 19 kbit/s.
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

## What is left

* The decoders for `vxs1` and `wxs1` exist only as ARM code in `Mobiclip-s60` and the demo
  apps; the same method as for `vid3` would apply (the constructors are at 0x23474 and
  0x30468 in the 303 KB build). `vid2` is the same decoder class as `vid3` with a different
  header; the one `MOC2` sample in the corpus has not been checked against it.
* The audio of the ringtones (`mus1`, 76 and 116 bytes per picture) is not decoded.
* `.mopk` files are zip archives: `Folder.mopk` holds `Other.mo`, a header-only MOC5 clip (an RSA
  `pc` signature, a `TH` record, `cc` captions and `HE`, with no frames) that names a folder in
  the player, `WinMobilePlayer.mopk` holds the Windows Mobile player as two `.cab` files, and
  `playlist.mopk` only a title. The `.cab` players were not unpacked.
* A MOC5 clip can start with its `pc` signature instead of `TL`, as `Other.mo` does. The `mo`
  probe used to require `TL` first and so did not recognise it; it now accepts either.
