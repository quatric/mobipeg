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

`moc3` now recognises these tags and `MOR3`/`MOA3`, and refuses what it cannot decode with a
message that says so, instead of passing the payload to the Mobiclip decoder as it did for
`vid3`.

## The `vid3` record layout (verified, not decoded)

Both ringtones (the first record plus 95 more each) follow the same layout from the end of
the 240 byte header region, found by checking that all 95 records of each file chain on to
the end of the file:

* `0x100`: a `u32` (5632 in one file, 8668 in the other; meaning not known), `u32` width (120),
  `u32` height (96), `u32` 1, `u32` size of the first record.
* Each record has a 28 byte head: `u32` record size, two equal negative `i32` (the offset
  back to the start of the stream, a seek hint), `u32` frame number, then three `u32` sizes.
  Record 0 has the same head at `0x110` with zeros for the middle fields.
* A record's size is its first sizes field plus 88 or 128 bytes, alternating, so there is a
  second small part per record that has not been identified (it may be the audio).

What was tested: feeding the first record's data to the Mobiclip decoder (as 120x96, 128x96
and others) fails at once with an invalid quantiser. So `vid3` is not the MOC5 bitstream the
decoder reads; it is the older codec of the Symbian players (Actimagine's brochure calls it
FastVideo: no DCT, a 25 KB decoder). Its decoder is ARM code and was not reverse engineered.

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
  block routine and its tables were not decoded.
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

* The decoders for `vid2`/`vid3`, `vxs1` and `wxs1` exist only as ARM code in
  `Mobiclip-s60` and the demo apps. Porting one means reading its decoder class (the
  constructors are at 0x5a08, 0x23474 and 0x30468 in the 303 KB build).
* `.mopk` files are zip archives: `Folder.mopk` holds `Other.mo`, a header-only MOC5 clip (an RSA
  `pc` signature, a `TH` record, `cc` captions and `HE`, with no frames) that names a folder in
  the player, `WinMobilePlayer.mopk` holds the Windows Mobile player as two `.cab` files, and
  `playlist.mopk` only a title. The `.cab` players were not unpacked.
* A MOC5 clip can start with its `pc` signature instead of `TL`, as `Other.mo` does. The `mo`
  probe used to require `TL` first and so did not recognise it; it now accepts either.
