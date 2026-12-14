# MobiClip HD (MOHD, "VX2")

The PC DirectShow decoder `mohd.ax` ("Mobiclip HD Video Decoder", Actimagine, class `CVX2DecoderFilter`,
built from `...\vx2\v2.2\DShow\Release\mobiclip-dshow.pdb`) plays AVI files whose video fourcc is `MOHD`
(or `mohd`, `VXS2`, `vxs2`).  MPlayer's `codecs.conf` lists it as `mohd`, and its sample directory has a 1280x720
clip (`V-codecs/MOHD/crap.avi`, 541 frames, MS ADPCM audio).  `mocvx2` decodes it.

## How it was found

The filter was decompiled in Ghidra (999 functions) and, because the decoder is mostly SSE code behind tables of
function pointers, also run: the PE image is mapped into an x86 emulator (Unicorn), the import-free decoder
core (`FUN_10031c60` sets up the context, `FUN_10031f00` decodes one frame) is called directly, and `malloc` and the
CPU level probe are the only things stubbed.  That gives the real decoder's pictures for any input, including
streams made up for the purpose.  The 540 decodable frames of `crap.avi` come out identical, bit for bit, from the
emulated DLL and from `mocvx2`.

The filter is not needed to decode, and nothing of it is in this repository.

## It is the DS bitstream with slices

The macroblock layer is the one of the Nintendo DS MobiClip decoder (`libavcodec/mobiclip.c`): the same
Exp-Golomb coded block patterns (the DLL's tables are `block8x8_coefficients_tab` and
`block4x4_coefficients_tab`, shifted by one bit), the same intra modes, the same 4x4 mode prediction, the same
run/level residual coding with its escapes, the same quantiser and IDCT, the same motion VLCs (the second set,
the one the DS decoder takes when the `moflex` bit is set) and the same half pel motion compensation.  What differs:

* **Frame prefix.**  Every AVI sample starts with a 32 bit little endian count, the number of bits of the frame
  that follows (16 bit little endian words, read most significant bit first, as on the DS).  The decoder
  starts after the 4 bytes and never looks at the count; the frames in the sample use exactly that many bits.
* **Header.**  As on the DS: a key frame is flagged by the top bit; a key frame carries two more flag bits and a 6 bit
  quantiser, a P frame a signed Exp-Golomb quantiser delta.  The two flag bits of a key frame are read and
  ignored except for the second one (the residual VLC set, the DS `dct_tab_idx`): the first one, which makes
  the DS decoder write YCbCr instead of YCgCo, is never read, so the picture is always YCbCr 4:2:0 with the
  chroma planes in the order of the DS `moflex` case.  P frames always use residual table 0.
* **Slices.**  Directly after the header comes the slice list: an Exp-Golomb count, then for every slice 16 bits
  with the number of macroblocks and 32 bits with the length of its data in bits (unused by the decoder, so they
  are only there for a splitter or a multi threaded decoder).  The sample has one slice of 3600 macroblocks in
  every frame.  Slices follow each other in raster order and change two things:
  * intra prediction: the first macroblock of a slice has nothing on its left, and the first row of macroblocks
    of a slice, plus one more macroblock for every slice but the first, has nothing above.  Only the DC
    predictors look at this (a block that has neither neighbour is filled with 128, one that has one of them takes
    the average of that edge); the other modes read the pixels whatever they are and are not meant to be used at
    an unavailable edge.
  * motion vectors: the neighbouring vectors used for the median prediction are zero at the start of a slice,
    as they are at the start of a frame.
* **Plane prediction** saturates instead of wrapping around, in the PC decoder.

## Checked against the DLL

* `crap.avi`: all 540 complete frames (7 key frames and 533 P frames) are identical to the output
  of the emulated DLL; the 541st frame is cut off (it announces 108929 bits, the file has 4754 bytes) and is refused.
* The same stream with its slice lists rewritten (random counts and positions, the payload bits left alone):
  the first 60 frames, with 4 different seeds, and every key frame of the sample are identical to the DLL,
  except where the picture is saturated: the DLL's C and SSE code paths then differ from each other in
  the 16 bit arithmetic of the plane predictor and no longer agree with anything.
* Random frames small enough to search (`test_mocvx2.py`) on which the decoder and both DLL paths agree.

## Protected files

A BITMAPINFOHEADER of 56 bytes instead of 40 marks the licensed variant: the 16 extra bytes follow the header and
every frame is run through a 16 byte block cipher before it is decoded, with a key that the filter gets from an online
"vodlock" authentication ("Content's fingerprint is invalid or it did expire").  Those files are not supported; `mocvx2` refuses
them.  `crap.avi` is not protected.
