# Nintendo DS MobiClip intermediate AVI (VXS1, MODS)

ActImagine's Nintendo DS SDKs do not encode `.vx` or `.mods` files directly.  A Video for Windows codec is
installed, a tool such as VirtualDub writes an AVI with it, and a command line converter turns that AVI into the
file the DS reads:

| SDK | VfW codec | fourcc | Converter | Output |
|-----|-----------|--------|-----------|--------|
| libVX (2005) | `vxs1.dll`, "Actimagine Vx Video Codec For Nintendo DS" | `VXS1` | `AviToDs.exe` 1.4.0.0 | `.vx` |
| Mobiclip DS (2008) | `mobiclipds.dll`, "Actimagine Mobiclip For Nintendo DS" | `MODS` (`vidc.MODS`) | `AviToMobiclipDs.exe` 1.0.0.5 | `.mods` |

The AVI muxer writes these AVIs and the AVI demuxer reads them, so both can be encoded and decoded:

```bash
# VXS1 AVI for AviToDs.exe (16-bit PCM audio is the only audio the converter takes)
ffmpeg -i in.mp4 -vf scale=256:192 -c:v vx -c:a pcm_s16le -ar 32000 out.avi

# MODS AVI for AviToMobiclipDs.exe
ffmpeg -i in.mp4 -vf scale=256:192 -c:v mobiclip -mobiclip 2 -moflex 0 -c:a pcm_s16le -ar 32000 out.avi

# Decode either one, or move the video between the AVI and the DS file without re-encoding
ffmpeg -i out.avi out.mp4
ffmpeg -i movie.vx -c copy movie.avi
```

## Format

The stream format is the same for both codecs; only the bitstream inside differs (`vx` for `VXS1`, the DS
`mobiclip` bitstream for `MODS`).

* **BITMAPINFOHEADER.**  `biCompression` is the fourcc, `biBitCount` is 24 and the width and height are multiples
  of 16.  For `VXS1`, `biSize` is 44: the 40-byte header is followed by the 32-bit global quantiser, which is the
  `extradata` of the `vx` stream.  The DLL derives it from its quality setting as `(int)((100 - quality) * 0.14) + 24`
  (24 to 38; 31 by default).  The muxer writes the encoder's extradata there and patches it in the trailer if the
  encoder's rate control settled on a different quantiser.
* **Frames.**  Every `00dc` chunk is a 32-bit little-endian count of the bits in the frame, followed by the
  bitstream in 16-bit words (`ceil(bits / 16) * 2` bytes), exactly as it goes into the DS file.  The muxer
  writes the padded length in bits, which both the DLL and the converters accept; the demuxer drops the 4 bytes.
  The key frame flag in the index marks intra frames (for `MODS` it is taken from the frame's first bit, so
  scene-cut intra frames that x264 does not flag as IDR are marked too).

## How it was found

`vxs1.dll`, `AviToDs.exe` and `AviToMobiclipDs.exe` are plain MSVC binaries, not packed or protected, and were
decompiled with Ghidra:

* `vxs1.dll` `DriverProc` (`0x10003260`): `ICM_COMPRESS_GET_FORMAT` (`FUN_10001eb0`) builds the 44-byte output
  header and stores the quantiser after it; `ICM_COMPRESS` (`FUN_10003150`) sets `biSizeImage` to
  `((bits + 15) >> 4) * 2 + 4`, and `FUN_100023e0` writes the bit count followed by the bitstream words;
  `ICM_DECOMPRESS` (`FUN_10002130` -> `FUN_1000b530`) reads the bit count and starts decoding at byte 4.
* `AviToDs.exe` (`FUN_00409210`) accepts the case variants of `VXS1` as the stream handler, writes the `VXDS`
  header and requires 16-bit PCM audio; the frame loop (`FUN_00408530`) copies each video chunk minus its first
  4 bytes into the `.vx` frame record.
* `AviToMobiclipDs.exe` (`FUN_0040b630`) compares the stream handler with `mods` (case-insensitive), writes the
  `MODSN3` header and copies the frames the same way (`FUN_0040a0f0`, `FUN_0040aae0`).

`mobiclipds.dll` is wrapped by StarForce (encrypted `.sforce3` sections, activated by
`mobiclipds_protect.exe`, itself UPX-packed) and was not run or read; the `MODS` layout above comes from
`AviToMobiclipDs.exe`, which treats it exactly like `VXS1`.

## Checked against the real tools

Under Wine, with a small test program calling the codec's `DriverProc` directly:

* `vxs1.dll` encoded a 25-frame clip to an AVI; ffmpeg decodes it identically, byte for byte, to the DLL's own
  decompressor.
* A `VXS1` AVI written by ffmpeg decodes in `vxs1.dll` identically to ffmpeg's decoder.
* `AviToDs.exe` converts both the DLL's AVI and ffmpeg's; `AviToMobiclipDs.exe` converts ffmpeg's `MODS` AVIs
  (mono and stereo audio).  The video of every converted `.vx` and `.mods` decodes to the same frames as
  the AVI it came from.
* Stream copy between `.vx`/`.mods` and the AVI keeps every video frame.

Wine's `AVIStreamRead` returns nothing when asked for `AVISTREAMREAD_CONVENIENT` (-1) samples, which is how both
converters read the audio track, so under Wine they crash on any AVI that has audio (including one written by
`avifil32` itself).  That is a Wine limitation, not one of these files; the tests above used a copy of each
converter importing a shim that answers that call the way Windows does.

A `.vx` record holds the video bitstream and then its audio frames, with no length for the video part (the player
finds the audio where the video decoder stops), and the `vx` demuxer hands the whole record to the video decoder.
Video copied from a `.vx` that has audio therefore keeps those audio frames at the end of each AVI chunk: it still
decodes, but `AviToDs.exe` would carry them into the new file.  For an AVI to convert, encode the video from the
source instead.  `.mods` is not affected: its demuxer splits the video from the audio.

FATE: `fate-avi-vxs1`, `fate-avi-mods`.
