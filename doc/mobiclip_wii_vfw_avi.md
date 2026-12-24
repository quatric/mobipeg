# Wii MobiClip intermediate AVI (VXS2) and key frames

Nintendo's Wii SDK does not encode `.mo` files directly.  A Video for Windows codec (`mobiclip.dll`, "Mobiclip
for NINTENDO Wii", fourcc `VXS2`) is installed, a tool such as VirtualDub writes an AVI with it, and
`MoCoderAvi.exe` converts that AVI into the `.mo` the console reads.  The AVI muxer writes these AVIs and the AVI
demuxer reads them:

```bash
# VXS2 AVI for MoCoderAvi.exe (16-bit PCM, mono or stereo)
ffmpeg -i in.mp4 -vf scale=640:480 -c:v mobiclip -vtag VXS2 -c:a pcm_s16le -ar 32000 out.avi

# decode it, or move the video into a .mo without re-encoding
ffmpeg -i out.avi out.mp4
ffmpeg -i out.avi -c:v copy out.mo
```

## Format

The same layout as the [DS codecs' AVIs](mobiclip_ds_vfw_avi.md):

* **BITMAPINFOHEADER.**  40 bytes, `biCompression` `VXS2`, `biBitCount` 24, width and height multiples of 16.
* **Frames.**  Every `00dc` chunk is a 4-byte header followed by the bitstream.  `MoCoderAvi.exe` skips the 4
  bytes and stores the rest in the `.mo`.  The muxer writes the length in bits there, as the DS codecs do; that
  the Wii DLL writes the same value is assumed, not observed.
* **Key frames.**  `MoCoderAvi.exe` takes them from the AVI index and lists each one in the `.mo` seek index.

## Where key frames go

The codec's settings are "Detection threshold" (scene change, default 90: a key frame when more than that
percentage of the image has changed) and "Maximum Interval" (default 10 seconds).  For MO and MOFLEX tables
(`-mobiclip 1`) the encoder follows them:

* `-g` defaults to 10 seconds of frames, rounded down.  The samples shipped with the SDK show exactly that
  rounding: 149 frames at 29.97 fps for 5 s, 719 at 23.996 fps for 30 s.
* `-mobiclip_scenecut` (default 90, 0 returns to x264's detection) marks a macroblock as changed when predicting
  it from its neighbours is cheaper than the best motion compensated match in the previous frame.

The codec's own change test is inside the part of `mobiclip.dll` that its protector obfuscates, so this one was
fitted to the key frames of five `.mo` files made with the official tools.  Re-encoding those files puts key
frames on 244 of their 257 positions, with 31 extra; x264's scene cut detection finds 54.

## How it was found

The SDK's `MoCoderAvi.exe` and `mobiclip.dll` are packed and protected.  Their code was recovered for static
analysis and was not run: `MoCoderAvi.exe` sets the 4-byte skip when it opens the AVI, and `mobiclip.dll`
describes its output format as `VXS2`.  Nothing written here has been converted by the real `MoCoderAvi.exe`.

FATE: `fate-avi-vxs2`.

## Checked against the official decoders

The decoders in the SDK's `MoDump.exe` were run under emulation and compared with mobipeg's:

* **Video.**  All 8791 frames of five SDK samples, and encodes at a range of sizes and rate control settings,
  decode identically.
* **IMA ADPCM and FastAudio.**  Sample exact.  Both are integer codecs: IMA sums the shifted step terms, and
  FastAudio is a 16-bit saturating lattice filter with its own tables.  The FastAudio encoder runs that filter on
  each group it chooses, so it predicts what the console will produce.

## `.mo` chunk layout

Compared against files the SDK's converter wrote (stream copied through mobipeg):

* A chunk is the chunk size, the video size, the video and the audio, both four byte aligned, and the next chunk
  follows at once.  The chunk size is that length less 4, **plus 1 on a keyframe**.  The header's largest chunk
  value does not count the keyframe bit.
* The file ends with four zero bytes.
* mobipeg writes one audio track.  It can read multitrack files but refuses to write them.

## FastAudio: DS and Wii arithmetic

Both SDK libraries' decoders, run under emulation, use the same tables and filter.  They differ only when a signal
overdrives the filter: the Wii library saturates every step to 16 bits, the DS library keeps 32 bit state and clips
just the output.  `.mods` audio is decoded the DS way (the demuxer marks it with the codec tag `MODS`), everything
else the Wii way.  No 3DS decoder was available, so which one `.moflex` follows is unverified.
