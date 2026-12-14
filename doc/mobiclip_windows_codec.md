# The Windows MobiClip codec (aimo.dll)

Static notes on the codec Actimagine shipped with its Windows tools (found on the Wayback
Machine in `Mobiclip.msi`, `Mobiclip-Pro Edition` and `Mobiclip-2.72.msi`). Nothing was
run; it was read with a disassembler only.

## What it is

* `aimo.dll`, a 32 bit Video for Windows codec: one export, `DriverProc`, handler type
  `vidc`, FourCC `AIMO`, "Actimagine Mobiclip Video Codec", file version 1.0.0.1115.
* The same version string is in three builds that differ: linked 2003-12-01 (standard),
  2004-09-21 (v2.72) and 2005-02-11 (Pro).
* It is both halves of a codec for AVI files. Compress takes 24 bit RGB, needs a width that
  is a multiple of 8, warns when the width is over 240, writes chunk id `dc` and sets the key
  frame flag; decompress goes through the same codec object. It is what the VirtualDub
  parameters file in the installer (`Eiffel_VirtualDubParameters.vcf`) drives.

## What it does not give us

* No AVI using the AIMO FourCC is in the archive. The three AVIs there are Indeo sources.
* The codec is a large C++ object (954 functions, the biggest over 4 KB), so its bitstream
  was not reverse engineered here. The player and the other tools name the same formats
  the `moc3`/`mo` demuxers already read.

## What the tools' strings did show

Container tags in the tools: `fla2`, `gvi3`, `vid2`, `vid3`, `mus1`. `vid3` was already
handled. `gvi3` was not:

* All 27 distinct `gvi3` clips in the archive descramble with the same 32 bit LFSR as `fla2`
  (see `moc3_load_fla`) into a clean Flash tag stream (SetBackgroundColor, DefineShape,
  DefineEditText, DoAction, DefineSprite, and so on), ending within three bytes of the
  payload end. They are Flash Lite demo clips ("MovieClip.swapDepths", "SharedObject", a jog
  wheel game), 141x166 for most.
* The demuxer used to hand them to the `mobiclip` decoder as a raw bitstream, so seven of
  the 27 failed with decode errors and the rest silently produced nothing. They now go
  through the `emflash` path with `fla2`/`fla3`.
