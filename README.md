# mobipeg

mobipeg is a fork of FFmpeg with the first open-source encoder for Mobiclip
video, the format of Wii, 3DS and DS games and channels. It also reads and
writes many other console and handheld audio and video formats.

**Try it in your browser:**
[mobipeg.quatricsoftware.com](https://mobipeg.quatricsoftware.com) runs this
repo's own `encode.py` and ffmpeg, compiled to WebAssembly from the latest
commit. Its Play tab plays any supported file right in the page. Files stay on
your computer.
The page reports script errors and failed workers to Sentry (`web/site/sentry.js`):
never your files, no personal data, nothing when your browser sends Do Not Track
or Global Privacy Control, and it is skipped by browsers too old for it.

## Formats

### Video formats

| Format | Container | Platform | Encode | Decode |
|--------|-----------|----------|--------|--------|
| AGV1 | `.agv` | Game Boy Advance (EZ-Flash GBA Video Studio player) | ✅ | ✅ |
| AGV1 GBA ROM | `.gba` | Game Boy Advance (any flashcart or emulator; gbavideo player built in) | ✅ | ✅ |
| Bink 1 (BIKi) | `.bik` | PC games (RAD Game Tools) | ✅ | ✅ |
| Bink 2 (KB2j) | `.bk2` | PC and console games (RAD Game Tools) | ✅ | ✅ |
| BPK1 | `.bpk`, `.bpk1`, `.apd` | Nintendo 3DS Swapdoodle / Swapnote | ✅ | ✅ |
| DPG | `.dpg` | Nintendo DS (MoonShell) | ✅ | ✅ |
| Factor 5 DivX | `.vid` | GameCube (Factor 5) | ✅ | ✅ |
| FastVideo DS | `.fv` | Nintendo DS | ✅ | ✅ |
| Flipnote Studio | `.ppm` | Nintendo DS / DSi | ✅ | ✅ |
| Flipnote Studio 3D | `.kwz` | Nintendo 3DS | ✅ (signed when given the key) | ✅ |
| FVDS (First Hunt) | `.fv` | Nintendo DS (Metroid Prime Hunters: First Hunt demo) | ✅ (`encode.py fvds`; muxer `-f fvfh`) | ✅ |
| GBA FVMV | `.gba` | Game Boy Advance (Pokémon) | - | ✅ (native, bit-exact; no Unicorn needed) |
| GBA GbaVideo carts | `.gba` | Game Boy Advance (ROMs of soaresden/GbaVideo) | - | ✅ (video and audio, `-video N`; see `doc/gbav.md`) |
| GBA Mobiclip v1 | `.gba` | Game Boy Advance (ActImagine, in retail games) | - | ✅ (found anywhere in a ROM; golden-tested against the retail ARM code, see `doc/gba_mobiclip_v1.md`) |
| GBA vid2gba | `.gba` | Game Boy Advance (ROMs written by [vid2gba](https://github.com/BrandonKowalski/vid2gba)) | - | ✅ (video and audio, `-video N` picks one of several; see `doc/vid2gba.md`) |
| GBA Video (ADS / Hydrogen) | `.mmstr` / `.gba` | Game Boy Advance (Majesco) | ✅ (`.mmstr` resources, video only) | ✅ |
| GBA Video (Caimans 2.2) | `.gba` | Game Boy Advance | ✅ (`encode.py caimans22`: replaces the movie of the sample cartridge you supply) | ✅ |
| GBA Video (CaimansPro) | `.gba` | Game Boy Advance | - | ✅ |
| GBA Video (VX++) | `.gba` | Game Boy Advance (ActImagine) | ✅ (`encode.py gba_vx`: replaces one movie of a retail cartridge you supply) | ✅ |
| GBA VMKFS carts | `.gba` | Game Boy Advance (ROMs of gba-video-maker and GBAVideoGenerator) | - | ✅ (video and audio, `-entry N`; see `doc/gbavmk.md`) |
| HVQM4 | `.h4m` | GameCube / Wii (Hudson Soft) | ✅ | ✅ |
| iQue AV Centre | `.gba` | Game Boy Advance (iQue AV Centre ROM) | - | ✅ (name the format: `-f iqueav`; see `doc/iqueav.md`) |
| M3 Movie Player | `.gbm` `.gbs` `.gba` | M3 Movie Converter 1.x files and ReXtal-style ROMs | - | ✅ (video and audio; see `doc/m3gbm.md`, which also covers the licence of its tables) |
| MIVF (M2Y1 / M2Y2) | `.mivf` | Nintendo 3DS homebrew | ✅ | ✅ |
| MO | `.mo` | Nintendo Wii (MOC5 is also used for the instruction movies of Brother embroidery/sewing machines, found in their `.upf` firmware updates) | ✅ | ✅ |
| MOC1 | `.mo` | Early Mobiclip phone clips | - | - (encrypted and licensed; recognised and refused with a reason, see `doc/mobiclip_moc1.md`) |
| MOC2 / MOC3 | `.mo` | Fisher-Price Pixter Multimedia (early MobiClip) | - | ✅ (and Em-Flash movies) |
| MOC3 `fvhd`, MOA3 | `.mo` | Symbian phone clips and music | - | - (recognised and refused with a reason, see `doc/mobiclip_symbian_players.md`) |
| MOC3 `vxs1` | `.mo` | Symbian phone clips (with the `mus1` audio) | `mocvxs1`, `mocmus1` | - |
| MOC3 `wxs1` | `.mo` | MobiClip clips of the Symbian, Windows Mobile and Palm OS players (with the `mus1` and `mus2` audio) | `mocwxs1`, `mocmus1`, `mocmus2` | - |
| MODS | `.mods` | Nintendo DS | ✅ | ✅ |
| MODS intermediate AVI | `.avi` | Nintendo DS: the `MODS` Video for Windows codec's AVI, the input of `AviToMobiclipDs.exe` (see `doc/mobiclip_ds_vfw_avi.md`) | ✅ (`-c:v mobiclip -mobiclip 2 -moflex 0`) | ✅ |
| MOFLEX 2D | `.moflex` | Nintendo 3DS | ✅ | ✅ |
| MOFLEX 3D | `.moflex` | Nintendo 3DS | ✅ | ✅ |
| MOHD (`VX2`) | `.avi` | MobiClip HD, the PC DirectShow codec (AVI fourcc `MOHD`; the licensed, enciphered variant is refused, see `doc/mobiclip_mohd.md`) | `mocvx2` | - |
| MOR3 `vid3` | `.mo` | Symbian phone ringtone clips (with the `mus1` audio at 16000 Hz) | `mocvid3`, `mocmus1` | - |
| Nintendo 3DS Camera (2D / 3D) | `.avi` | Nintendo 3DS | ✅ | ✅ |
| Nintendo Channel | `.3gp` | Wii | ✅ | ✅ |
| RVID | `.rvid` | RocketVideo (DS) | ✅ | ✅ |
| Super MOFLEX | `.moflex` | Nintendo 3DS | ✅ | ✅ |
| THP | `.thp` | GameCube / Wii | ✅ | ✅ |
| TiVo TyStream | `.ty` / `.ty+` / `.tmf` | TiVo (Series 1 to 3) | ✅ | ✅ |
| Topos player (2D / SBS 3D) | `.mkv` | Nintendo 3DS homebrew | ✅ | ✅ |
| VX | `.vx` | Nintendo DS | ✅ | ✅ |
| VXS1 intermediate AVI | `.avi` | Nintendo DS: the `VXS1` Video for Windows codec's AVI, the input of `AviToDs.exe` (see `doc/mobiclip_ds_vfw_avi.md`) | ✅ (`-c:v vx`) | ✅ |
| Wii Photo Channel | `.avi` | Wii | ✅ | ✅ |

### Audio formats

| Format | Container | Platform | Encode | Decode |
|--------|-----------|----------|--------|--------|
| AGA (gbavideo) | `.aga` | Game Boy Advance (EZ-Flash GBA audio player) | ✅ | ✅ |
| AST | `.ast` | GameCube / Wii | ✅ | ✅ |
| BCSTM | `.bcstm` | Nintendo 3DS | ✅ | ✅ |
| BCWAV | `.bcwav`, `.cwav` | Nintendo 3DS | ✅ | ✅ |
| BFSTM | `.bfstm` | Nintendo Wii U | ✅ | ✅ |
| BFWAV | `.bfwav`, `.fwav` | Nintendo Wii U / Switch | ✅ | ✅ |
| BNS | `.bns` | Nintendo Wii (banner sound) | ✅ | ✅ |
| BRSTM | `.brstm` | Nintendo Wii | ✅ | ✅ |
| BTSND | `.btsnd` | Nintendo Wii U (boot sound) | ✅ | ✅ |
| DSP-ADPCM | `.dsp` | GameCube / Wii / 3DS | ✅ | ✅ |
| HPS | `.hps` | GameCube (HAL Laboratory) | - | ✅ |
| MobiClip mus1 | `.mo` | Pixter Multimedia | - | ✅ |
| Nintendo 3DS Sound AAC | `.m4a` | Nintendo 3DS | ✅ | ✅ |
| NUS3BANK | `.nus3bank`, `.nus3audio` | Nintendo Wii U / 3DS | ✅ | ✅ |
| RWAV | `.brwav`, `.rwav` | Nintendo Wii | ✅ | ✅ |
| SADL | `.sadl` | Nintendo DS (Level-5) | - | ✅ |
| Wii Photo Channel AAC | `.m4a` | Wii | ✅ | ✅ |

The audio codecs each Mobiclip container carries:

| Audio Codec | MOFLEX (3DS) | MODS (DS) | MO (Wii) |
|-------------|:------------:|:---------:|:--------:|
| ADPCM | ✅ | ✅ | ✅ |
| Codebook (SX) | ➖ | ✅ | ➖ |
| FastAudio | ✅ | ✅ | ✅ |
| PCM | ✅ | ✅ | ✅ |
| Vorbis | ➖ | ➖ | ✅ |

A multi-language `.mods` (the international DSi + Internet video carries five stereo
languages as one ten-channel FastAudio stream) is exposed as one stereo audio stream per
language, so `ffprobe` accepts it and `-map 0:a:N` picks a language.

The `.mods` files the Mobiclip Windows tools wrote for PCs and phones (for example the
640x480 sample on the old mobiclip.com download page) have a different header and chunk
prefix, `[u16 size][u16 audio blocks]`, with the same MobiClip video and FastAudio inside.
They are read as well, video and audio. Playback only: there is no encoder for that variant.

Not handled: the early `MODSN1` movies (the first DS `MO` player). The mobiclip-rs crate documents
their video as the `N2`/`N3` codec with other inter block-type codes and a narrower clamp range, and
says decoding them as `N3` is wrong; no `N1` file was available here, so it could not be checked
and no guess was made. A sample would settle it.

The DSP-ADPCM encoder derives its predictor coefficients over the whole
stream, the same autocorrelation and Levinson refinement Nintendo's own
DSPADPCM tool uses, so these land around 80 dB SDR. AST's ADPCM is AFC, a
variant with a predictor table fixed by the format rather than derived, and
lands around 65 dB; AST can also be written as uncompressed PCM, as can
BRSTM, BFSTM and BCSTM. BTSND is always 48 kHz stereo big-endian PCM,
because its player on the console reads no format fields at all.

BNS files are usually LZ10-compressed, wrapped in an IMD5 header, or both.
Decoding unwraps whichever combination it finds; `-compress 1` writes the
compressed form.

RWAV, FWAV and CWAV are the same single-sample wave container across three
console generations (Wii `.brwav`, Wii U / Switch `.bfwav`, 3DS `.bcwav`)
and share one demuxer and one muxer here. All three carry DSP-ADPCM
(`adpcm_thp`, or `adpcm_thp_le` when the BOM says little-endian), planar
PCM16 or planar PCM8, and all three store their channels as separate blocks
referenced from the INFO chunk rather than interleaved. The byte order is
read from the `0xFEFF` / `0xFFFE` BOM at offset 4, not assumed from the
magic, so a little-endian `.brwav` and a big-endian `.bcwav` both decode.
These are the individual samples that RWAR / FWAR / CWAR wave archives and
the RBNK / BRSAR instrument banks reference; the sibling
[wiimms-szs-tools-plus](https://github.com/quatric/wiimms-szs-tools-plus)
unpacks those archives into the loose wave files this reads and writes.

```sh
ffmpeg -i input.wav -c:a adpcm_thp out.brwav
ffmpeg -i input.wav -c:a adpcm_thp out.bfwav
ffmpeg -i input.wav -c:a pcm_s16le_planar out.bcwav
ffmpeg -i sound.bcwav out.wav
```

`encode.py` and the GUI write them as `brwav`, `bfwav` and `bcwav` (`adpcm` or
`pcm`, with the PCM byte order each console generation expects):

```sh
python3 encode.py bcwav adpcm input.wav
python3 encode.py nus3bank pcm input.wav
```

NUS3BANK / NUS3AUDIO is written the same way (`nus3bank`, `adpcm` or `pcm`).

### Bit-exact encoders

Several encoders are written against a reference implementation and give
its output exactly for the same input, which is how they are tested:

| Output | Reference | What matches |
|--------|-----------|--------------|
| FastVideoDS `.fv` (video, `adpcm_ima_fvds` audio, container) | [FastVideoDSEncoder](https://github.com/Gericom/FastVideoDSEncoder) | the whole file |
| RVID `.rvid` | [Vid2RVID](https://github.com/RocketRobz/Vid2RVID) | the whole file |
| MOFLEX FastAudio | [MoflexTool](https://github.com/koori0831/MoflexTool) | every audio packet |
| MOFLEX IMA ADPCM | MoflexTool | every sample code |
| Flipnote Studio 3D `.kwz` layers | notes saved by Flipnote Studio 3D | the compressed data of a layer that stands alone or skips unchanged tiles in runs, for the same layer contents |
| AGV1 video | [GBA Video Studio](https://gbavideo.github.io) by Kestrel (`agv_batch_encode.py`) | every frame, at the same rate setting |
| AGV1 `.agv` container | GBA Video Studio | the header, frame table, audio padding and end marker |
| AGV1 `.gba` ROM | gbavideo's Universal .GBA Video ROM Encoder | the whole ROM, for the same frames and PCM |
| `.aga` | gbavideo's AGA studio (`aga_batch_encode.py`) | the whole file, for the same cover frame and PCM |

### GBA Video Studio (AGV1 and AGA)

AGV1 is the stream the EZ-Flash GBA Video Studio players of
[gbavideo.github.io](https://gbavideo.github.io), made by Kestrel
([@OkLynx](https://x.com/OkLynx)), play from an SD card:
240x160 video in 4x4 cells of one, two or four BGR555 colours, and signed
8-bit mono PCM. The encoder is a port of the Studio's and gives its frames
byte for byte. `-kbps` (or `-b:v`) is the Studio's rate setting, 150 by
default: it picks the cell thresholds and each frame's byte budget, and is
not a literal bit rate. `-skip_threshold`, `-solid_threshold` and
`-mode2_threshold` override the thresholds it picks; `-max_frame_bytes` caps
every frame.

```sh
python3 encode.py agv pcm input.mp4
ffmpeg -i input.mp4 -vf scale=240:160,fps=24 -c:v agv -g 24 -c:a pcm_s8 -ac 1 -ar 21024 out.agv
```

The same stream also goes into a `.gba` ROM that plays itself on any
flashcart or emulator (`agv_gba` muxer, picked by the `.gba` extension):
gbavideo's player stub, the stream at 0x10000, the file name as the
cartridge title. Keep it within 32 MiB; `encode.py gba_agv` halves the audio
rate past 20 minutes, as the web ROM encoder does.

`.aga` is gbavideo's audio format for the same player: 16384 Hz 8-bit PCM
with one cover picture (at most 9600 bytes, so encode it with
`-max_frame_bytes 9600`; without one the cover is black) under the player's
visualizers, which run at `-aga_fps` (15).

```sh
python3 encode.py gba_agv pcm input.mp4
ffmpeg -i input.mp4 -vf scale=240:160,fps=24 -c:v agv -g 24 -c:a pcm_s8 -ac 1 -ar 21024 out.gba
python3 encode.py aga pcm song.flac
ffmpeg -i song.flac -i cover.png -map 0:a -map 1:v -vf scale=240:160 -c:v agv -max_frame_bytes 9600 -c:a pcm_s8 -ac 1 -ar 16384 out.aga
```

### More format notes

A Super MOFLEX holds up to seven extra audio tracks (`--audio2` is
repeatable, `--lang2 jpn,com` labels them) and keeps `.ass`/`.ssa`
subtitles as ASS, which newer players render, as
[Moflex Studio](https://github.com/brainphreak/moflex-studio) writes them.

Both Flipnote formats are written as well as read. `.ppm` notes are 256x192,
1-bit and signed with the DSi application's key. `.kwz` notes are 320x240 in
the six Flipnote colours spread over three layers, with ordered dithering, a
JPEG thumbnail and the BGM in the format's 2/4-bit ADPCM. Flipnote Studio 3D
only opens notes carrying its own RSA-2048 signature, and that key is not
part of mobipeg: pass it with `--flipnote-key` (`-kwz_key` on the `ffmpeg`
command line) to get a signed note, or leave it out for an unsigned one that
mobipeg and other readers still play.

```sh
python3 encode.py flipnote pcm input.mp4
python3 encode.py flipnote3d pcm input.mp4 --flipnote-key kwz_key.der
```

MOC2 and MOC3 are the two MobiClip container generations that predate the
`.mo` layout the `mo` demuxer reads, and use the same `.mo` extension. The
`moc3` demuxer covers the `fla2`, `fla3`, `gvi3`, `vid2`, `vid3`, `vxs1` and `wxs1` payload
tags; `vid2` and `vid3` (the `MOR3` ringtones) are decoded by
`mocvid3`, `vxs1` by `mocvxs1` and `wxs1` by `mocwxs1` (`doc/mobiclip_symbian_players.md`), while `fla2`, `fla3` and
`gvi3` are Em-Flash movies (below). It is decode-only (new files are written
in the `mo` layout), and `vid2` and `vid3` can only be rewound, not sought. Its header size is not fixed (64 bytes on MOC2,
240/284/288/292 on MOC3), so it is read from the header rather than assumed.

MobiClip HD (`MOHD`, internally VX2) is the DS bitstream with slices and a length in front of every frame; it is
the video of the AVI files of the Windows DirectShow codec `mohd.ax` and is decoded by `mocvx2`
(`doc/mobiclip_mohd.md`).

The `fla2` / `fla3` / `gvi3` payloads are Em-Flash (Flash 3-5) movies, rendered by the
`emflash` decoder: shapes, text, buttons, sprites, masks and ActionScript 1;
`-autoclick 2` presses on-screen buttons so games get past their menus,
`-fla_frames N` sets the length, `-video_width`/`-video_height` render at any
size; `-fla_data 1 -c copy -f data out.swf` writes the movie as an SWF file,
`-fla_raw 1` the bare payload.

FVDS encoding (`encode.py fvds`, the `fvfh` encoder and muxer) writes 8x8 block
pictures of copied blocks, motion-vector copies and four-colour 4x4 palettes, plus
mono FastAudio at 32768 Hz. It uses only block types whose effect stays inside
the block, so the encoder's reconstruction is the decoder's; `test_fvfh_roundtrip.py`
checks that two-colour-per-4x4 content decodes bit for bit. The frame-header
distances are written as byte distances between headers, unchecked against a file
the retail player accepts. `.fv` also names the FastVideoDS muxer, so the muxer
must be asked for with `-f fvfh`.
GBA Video (VX++) encoding (`encode.py gba_vx vx clip.mp4 --rom cart.gba --resource N`, the
`gba_vx` encoder and muxer) cannot make a cartridge from nothing: the player is the retail
ROM's, which finds its movies by address. It rewrites one movie of a cartridge you own
in place (same address and picture size, header, seek and chapter tables rebuilt, the rest
of the ROM untouched), so the clip has to fit that movie's room: `encode.py` raises the
quantizer until it does, and lists the movies and their room when `--resource` is left out.
Video is 7 fps and audio 16384 Hz mono, so the clip is cut to a multiple of 7 frames.
`test_gba_vx_roundtrip.py` decodes the patched cartridge back through the demuxer and
decoder and checks, bit for bit, that the picture is the encoder's own reconstruction.
The encoder is plain next to the retail one (flat 8x8 intra blocks, whole-macroblock
motion), so at the same size it needs a coarser quantizer; short clips in a roomy movie
look best. A cartridge patched this way has been played in mGBA: the retail player's own
frame buffers in RAM were byte-identical to a reference decode of the new stream, and the
screen followed it at about 7 fps. Nothing has been run on real hardware.
Caimans 2.2 encoding (`encode.py caimans22 adpcm clip.mp4 --rom caimans_badboys2.gba`, the
`caimans22` and `caimans22_audio` encoders and the `caimans22` muxer) works the same way: the
player and both stream addresses are the cartridge's, so the movie of the publisher's Bad Boys 2
sample ROM is replaced in place. The cartridge keeps its 2359-frame, 147 s length: a shorter clip
is followed by empty records that hold its last picture and by silence, a longer one is cut.
Pictures are 240x104 at 16 fps with 10512 Hz mono audio. The encoder is a vector quantiser
(k-means codebooks on key pictures, sparse cache updates and skipped tiles on the rest, chosen on
distortion plus `-lambda` times bits) and keeps the decoder's own frame buffer, so the decoder shows
exactly what it computed. `test_caimans22_roundtrip.py` checks that, the audio, the untouched
rest of the ROM and the refusal of other cartridges. Unlike the other GBA encoders this one has
been run on a player: `tools/gba_video/mgba_vram_match.py` plays the patched cartridge in mGBA and
finds each VRAM picture it dumps among the decoder's frames (they matched exactly, through key and
delta pictures and the held tail).
GBA video projects that were read but not turned into code, and why, are listed in `doc/gba-formats-reviewed.md`.
Decode-only inputs (the FVMV, GBA Mobiclip v1, vid2gba, VMKFS, GbaVideo, M3 Movie Player, iQue AV Centre and CaimansPro GBA Video cartridge families, the VX++ read-back above,
MOC2 / MOC3 and HPS, SADL and mus1 audio) can be transcoded
into any of the encodable formats above, or previewed with
`encode.py decode <file>`. Series-3 TiVo
TyStreams (and MFS VideoClip resources) are handled through an internal
port of the `s3tots` tool, which losslessly rewraps them to MPEG-2 TS
before FFmpeg reads them.

TiVo `.ty` encoding (the `ty` muxer, `mpeg2video` + `mp2`/`ac3`) is ported from
the
["tyffmpeg"](https://repo.mariocube.com/TiVo%20Restore%20Images/_Tools/tyffmpeg.zip)
encoding library and targets the common Series 2 (Stand-Alone) container layout;
it requires `--enable-gpl` and does not write `.ty+`'s trailing XML metadata
block or Series 1/3-specific PES framing.

HVQM4 encoding (the `hvqm4` codec + muxer) is a from-scratch implementation:
per-block DC prediction, greedy nest-basis matching pursuit for the AC/texture
residual (in place of the original's VQ codebook), literal-block escape, and
P-pictures with per-8x8 integer-pixel motion search plus intra fallback. It is
built directly against the bundled decoder rather than any original Hudson Soft
encoder. Half-pixel search, predictive AOT residuals, and B-pictures are not
implemented yet. Set FFmpeg's `-g` option to control the I-picture interval (`-g
1` produces an all-intra stream).

### Encoding ADS-era GBA Video

The `ads_gba` encoder and `mmstr` muxer write the in-house codec Majesco used
before the GCC-era carts moved to ActImagine VX. Frames are all-intra and carry
no prediction at all: a frame is nothing but 8-bit indices into a 256-entry
codebook, which is built by k-means over every block in a chunk.

```sh
ffmpeg -i input.mp4 -s 240x160 -pix_fmt rgb24 -c:v ads_gba movie.mmstr
```

The bundled front ends expose both compressor generations directly:

```sh
python3 encode.py gba_ads none input.mp4       # LZMA / Dragon Ball GT lineage
python3 encode.py gba_hydrogen none input.mp4  # Inflate / Hydrogen lineage
```

They also appear as separate GBA Video choices in the GUI. Both outputs are
`.mmstr` resources for insertion into a compatible cartridge image; they are
not bootable `.gba` ROMs.

`-chunk_frames` sets how many frames share one codebook, trading size against
sharpness: 30 frames of `testsrc2` span 37.9 KB at `1` and 10.9 KB at `32`,
for about 31 dB either way, because what actually compresses here is
consecutive frames reusing the same entries. `-mode` picks the block geometry:
the even modes keep one chroma sample for a whole block, the odd ones one per
block row. Mode 5 is refused rather than encoded, because it declares two
chroma samples for a three-row block and the decoder reads the third off the
end of the entry into its neighbour, a ROM quirk the decoder reproduces
faithfully and that nothing can sensibly target. Modes 2, 3 and 4 have
three-pixel-tall blocks, so they need a height divisible by three and cannot
cover the GBA's 160 lines.

Blobs go through one of two compressors, picked with `-compression`:

* `0` (default): the LZMA the ADS-era / Dragon Ball GT lineage runs
  (`adslzmaenc.c`), stock LZMA with `lc=0, lp=0, pb=2` and no end marker, the
  exact inverse of the bundled decoder. Every probability-coded decision
  mirrors the decoder's bit-read one for one, which is what lets two
  independently-run range coders track one adaptive model without either side
  ever transmitting it. The match finder is a plain greedy hash-chain search
  with repeated-distance and short-rep preference, not a multi-pass optimal
  parse; that costs ratio, not correctness.
* `1`: the Hydrogen-era compressor (`majescoenc.c`) that Dora the Explorer and
  the rest of that lineage use instead: DEFLATE-shaped, but bits run most
  significant first out of little-endian halfwords, a block header is a bare
  2-bit type with no BFINAL, and the uncompressed size in each blob's prefix is
  the only thing that ends the stream. Stored, fixed-Huffman and
  dynamic-Huffman encodings are all built and the cheapest kept, which bounds
  the incompressible case.

Both write the same 8-byte `[uint32 uncompressed_size][uint32 params]` prefix,
and reading a bare `.mmstr` infers which compressor was used from the first
blob rather than needing to be told.

One caveat: this writes `.mmstr` resource files, not cartridges; nothing here
rebuilds a ROM. Audio is decode-only, since the cart's ADPCM has no encoder
yet.

### Wii Photo Channel and Nintendo Channel

`wii_photo` writes an ordinary Motion-JPEG AVI for the Wii Photo Channel. It
defaults to 640x480 (the Channel accepts up to 848x480), with 32 kHz PCM audio
when audio is selected. Nintendo only guarantees the video component, so use
`none` if playback of an AVI's sound track is unreliable on a particular Wii.

```sh
python3 encode.py wii_photo pcm input.mp4
```

`wii_photo_m4a` writes AAC-LC M4A for Photo Channel 1.1. `3ds_sound` writes
the same broadly compatible 44.1 kHz / 128 kb/s stereo AAC-LC profile; it is
within Nintendo 3DS Sound's 16-320 kb/s and 32-48 kHz limits.

```sh
python3 encode.py wii_photo_m4a aac input.wav
python3 encode.py 3ds_sound aac input.wav
```

`nintendo_channel` reproduces the delivery profile found in the UK Nintendo
Channel 2009 archive: `3gp6`, H.264 constrained-baseline level 2.1 at 378x284
and 25 fps, and stereo AAC-LC at 32 kHz. It requires the same `--enable-libx264`
build configuration as MobiClip video encoding.

```sh
python3 encode.py nintendo_channel aac input.mp4
```

`3ds_camera` writes a 2D-compatible Camera AVI: 480x240, 20 fps, Motion JPEG,
and 16 kHz mono IMA ADPCM. `3ds_camera3d` takes left and right input files and
writes the Camera's native two-track stereoscopic MJPEG layout (left eye first).
Copy either file to a DCIM camera folder and name it in the Camera's
`HNI_####.AVI` style.

```sh
python3 encode.py 3ds_camera adpcm input.mp4
python3 encode.py 3ds_camera3d adpcm left.mp4 right.mp4
```

### Topos 3DS video player

[Topos](https://github.com/mockmodular/topos_3ds-video-player) is a 3DS
homebrew player for Matroska files. It plays 800x240 side-by-side frames as 3D
and 400x240 frames as 2D. Four presets follow the player author's encoding
settings:

| `fmt` | Video | Audio (default) | For |
|---|---|---|---|
| `topos` | H.264 High@3.1, 400x240 | AAC 128k | New 3DS, decoded in hardware |
| `topos3d` | H.264 High@3.1, 800x240 SBS | AAC 128k | New 3DS, decoded in hardware |
| `topos_mpeg2` | MPEG-2 Main, 2 Mbit/s CBR, 400x240 | MP2 96k | Old 3DS, software decode |
| `topos3d_mpeg2` | MPEG-2 Main, 2 Mbit/s CBR, 800x240 SBS | MP2 96k | Old 3DS (the player's author reports 3D does not keep up there yet) |

Each eye is centre-cropped to the screen's 5:3 shape by its display aspect, so
nothing is stretched, then scaled with a spline kernel into BT.709. The frame
rate stays the source's unless `--fps` is given. The 3D presets take a left and
a right input file, or a single packed stereoscopic source like `moflex3d`;
half-resolution side-by-side (1920x1080 holding two 960x1080 eyes) and
top-bottom sources are recognised by their shape and get their aspect back
before cropping. `--quantizer` sets the H.264 CRF (default 14) and
`--bitrate` replaces the rate on either codec. Audio is 48 kHz stereo `aac`,
`mp2` or `none`.

The player (1.12.3.4 and later) has a `track` setting that picks one of up to
four audio tracks. `--audio2 FILE` adds tracks 1 to 3 (repeat it, one file per
track; `--lang` and `--lang2 jpn,fra` label them), and the GUI takes the files
in the "Audio tracks" box, separated by `;`. Extra tracks turn the parallel
video chunking off, so the video encodes in one piece.

```sh
python3 encode.py topos aac input.mp4
python3 encode.py topos3d aac left.mp4 right.mp4
python3 encode.py topos3d aac movie_sbs.mkv --stereo sbs
python3 encode.py topos3d_mpeg2 mp2 movie_sbs.mkv --stereo sbs
python3 encode.py topos aac movie.mkv --audio2 commentary.wav --audio2 dub.wav --lang eng --lang2 com,fra
```

### MIVF 3DS movie player

[MIVF](https://github.com/Oldhimaster1/MIVF) is a 3DS homebrew movie player
with its own container and codecs. `mivf` writes its files natively:

* M2Y1 video at 400x240, keeping the source frame rate. The encoder
  (`-c:v m2y1`) is a port of the project's own native encoder and writes the
  same bytes. `--quantizer` sets its QP (default 34, 1-51). `--m2y2` range-codes
  the frames as M2Y2, which gives the same pictures in a file about 25-30%
  smaller.
* Sound as `ia4m` (mono IMA ADPCM, the default) or `pc16` (16-bit PCM,
  stereo), or `none`. Each frame carries exactly rate / fps samples, so the
  rate is picked to divide evenly: 44.1 kHz for 25 and 30 fps, 48 kHz for
  24000/1001, and 30 kHz for 29.97 fps (`--audio-rate` picks another one
  that fits).
* A seek index at the end of the file, which the player reads instead of
  scanning.

Pictures are centre-cropped to the screen's 5:3 shape and scaled into
BT.601, which is the matrix the player converts with. The video is encoded
in parallel chunks of whole 240-frame keyframe intervals, one per CPU core,
so the file is byte-for-byte the one a single encoder would write. A
3-minute clip took 6.2 s on 10 cores, against 21.6 s in one piece.

```sh
python3 encode.py mivf ia4m input.mp4
python3 encode.py mivf pc16 input.mp4 --m2y2 --quantizer 30
```

`decode` reads `.mivf` files, including M2Y2 video.

### Bink 1 movies

`bink` writes Bink 1 movies (revision `BIKi`), the RAD Game Tools format many
PC games play their cutscenes in. The encoders
and the muxer started as a port of LibBink's `binkenc`, and the files decode
the same in FFmpeg's Bink decoder and in LibBink, pixel for pixel and sample
for sample. They have not been tried in RAD's own player.

* Video (`-c:v binkvideo`) keeps the source size and frame rate. Each 8x8
  block is coded as whichever of skip, motion copy, fill, two-colour pattern,
  intra DCT, motion-compensated inter DCT or raw costs least for the picture
  it gives (rate-distortion choice, motion search up to 15 pixels).
  `--bink-quality 0-10` sets the quality (default 3); `--quantizer 1-15` sets
  Bink's DCT quantiser directly (lower is finer). A keyframe every 120 frames.
* Audio (`-c:a binkaudio_dct`) is Bink DCT audio, mono by default (`bink`),
  since LibBink plays mono only; `bink_stereo` writes stereo, which FFmpeg
  decodes. The source rate is kept up to 48 kHz. `--bink-audio-quality
  0-10` (default 6) sets how finely each band is quantised: 6 is about
  140 kbit/s for mono 44.1 kHz.

The encoder is fast (a 400x240 60 fps clip encodes at about 350 frames a
second), so it is not split into chunks.

```sh
python3 encode.py bink bink input.mp4
python3 encode.py bink none input.mp4 --scale 640x480 --bink-quality 6
```

The FFmpeg side is plain `ffmpeg -i in.mp4 -c:v binkvideo -c:a binkaudio_dct
-ac 1 out.bik`; `-quality:v`, `-quant`, `-lambda` and `-motion_range` tune the
video, `-quality:a` the audio. `decode` reads `.bik` files.

### Bink 2 movies

`bink2` writes Bink 2 movies (revision `KB2j`). The video encoder is
[bink2enc](https://github.com/SBerda/bink2enc) by Simon Berda, ported from
Rust into FFmpeg as `-c:v bink2video`. Its picture reconstruction was then
changed to follow RAD's own decoder exactly (transform, motion compensation,
DC smoothing and deblocking), so the files decode pixel for pixel the same in
RAD's `bink2w32.dll` as in FFmpeg. bink2enc is AGPL-3.0, so the encoder needs
an FFmpeg built with `--enable-gpl --enable-version3` (see
[Building](#building)), and binaries that include it are AGPL-licensed.

* Video keeps the source size and frame rate, converted to full-range YUV.
  32x32 macroblocks are coded as intra, skip, motion (one or four half-pel
  vectors) or motion plus residual, whichever costs least for the picture it
  gives. `--quantizer 1-36` sets the quantiser (default 12, lower is finer;
  `--hq` uses 6). `--bitrate` turns on rate control instead, which moves the
  quantiser between 6 and 30 to meet the target. A keyframe every 125 frames,
  and another at each scene cut. An input frame identical to the one before
  is coded as a skipped frame.
* Audio is the same Bink DCT audio as `bink`, mono by default.

The Bink 2 decoder (`bink2video`, revisions `KB2a` to `KB2n`) started as a
port of the one in [NihAV](https://nihav.org) by Kostya Shishkov and was then
matched against RAD's `bink2w32.dll` under Wine: `KB2n` files from RAD's
current Bink 2 encoder decode the same as in RAD's player, and so do sample
files of the older `KB2f`, `KB2g` and `KB2i` revisions. Their frames leave
out flag 0x40000, under which RAD's decoder also smooths the edges inside
each inter residual, clamps motion vectors more tightly near the picture
edge, and takes picture DCs from whole decoded macroblocks; FFmpeg does the
same. The old bitstream of `KB2f` and earlier (frames without 0x2000) is
deblocked too, and draws its DC-only intra blocks with RAD's float kernel.
Pictures under 128 lines are one slice in every revision, as RAD decodes
them. The one difference left is in the
part of the last macroblock row or column past the picture rounded up to 16
pixels, which RAD's decoder never stores and reads back from uninitialised
memory; FFmpeg takes it as zero, and the encoder never codes an intra
macroblock there in an inter frame, so its own files are not affected. The
decoder needs the same `--enable-gpl --enable-version3` build, and `decode`
reads `.bk2` files. The slices are encoded in parallel: a 1280x720 clip
encodes at about 100 frames a second.

```sh
python3 encode.py bink2 bink input.mp4
python3 encode.py bink2 none input.mp4 --bitrate 4M
```

The FFmpeg side is `ffmpeg -i in.mp4 -c:v bink2video -c:a binkaudio_dct -ac 1
out.bk2`. `-quant` (or `-q:v`) sets the quantiser and `-b:v` or `-rate` (KiB/s)
the rate control target. `-qmin_b2`/`-qmax_b2` bound it, and `-g` sets the
keyframe interval. `-lambda`, `-deadzone`, `-search`, `-mv4`, `-rowflag` and
`-flags_b2` (whose low 2 bits pick 2, 3, 4 or 8 slices; fewer when the
picture has too few macroblock rows for them) are bink2enc's own tuning
switches.

### Splitting stereoscopic MOFLEX video

The MOFLEX demuxer exports the `VideoWithLayout` descriptor as standard
stereoscopic side data. Nintendo 3DS layout 0/1 video stores the left and right
eyes as alternating decoded frames, so both eyes must be decoded before they
are separated. This example duplicates the audio into two ordinary MP4 files:

```sh
ffmpeg -i input.moflex \
  -filter_complex "[0:v]split=2[vl][vr];[vl]stereo3d=al:ml,sidedata=delete:type=STEREO3D[left];[vr]stereo3d=al:mr,sidedata=delete:type=STEREO3D[right]" \
  -map "[left]"  -map 0:a? -c:v h264_videotoolbox -c:a aac left.mp4 \
  -map "[right]" -map 0:a? -c:v h264_videotoolbox -c:a aac right.mp4
```

For layout 1 (right-first), exchange `al` for `ar`. Layouts 2/3 and 4/5 are
top/bottom and side-by-side respectively and can be separated with the
corresponding `stereo3d` input mode.

`encode.py decode` does this automatically: it reads the layout from the side
data and writes `name_left.mp4` / `name_right.mp4`, or just one eye with
`--eyes left|right`, or the untouched stream with `--eyes packed`.

## Using mobipeg

### Playback

`encode.py play <file>` opens any supported input in a window without writing
anything to disk, which is the quickest way to check a file:

```sh
python3 encode.py play movie.mods                   # DS clip, in a window
python3 encode.py play movie.moflex                 # 3D: both eyes side by side
python3 encode.py play movie.moflex --eyes left     # 3D: one eye, full window
```

Playback uses the bundled `ffplay`, which links the same decoders as `ffmpeg`,
so nothing is written to disk and no external player is involved. `ffplay` is
only built when the tree is configured with SDL2 (`--enable-sdl2`, the default
when SDL2 is installed); without it, `play` says so rather than falling back to
a system player that cannot read these formats.

### Encoding from a link (GUI)

The GUI's **Input File or URL** field also takes a web link (YouTube and [every
other site yt-dlp
supports](https://github.com/yt-dlp/yt-dlp/blob/master/supportedsites.md)).
Press Encode and mobipeg downloads the video with
[yt-dlp](https://github.com/yt-dlp/yt-dlp), then encodes the downloaded file
with the current settings:

* The first time, it offers to download yt-dlp from its GitHub releases (the
  file is checked against the release's SHA-256 list) into mobipeg's settings
  folder (`~/Library/Application Support/mobipeg/bin` on macOS,
  `%APPDATA%\mobipeg\bin` on Windows, `~/.config/mobipeg/bin` on Linux).
* Before every download it runs `yt-dlp -U`, so sites that changed keep
  working; if that check cannot reach the network the installed copy is used.
* The video is saved to the Output Dir (or your Downloads folder) as
  `Title [id].ext`, and the field switches to that file, so it can be
  re-encoded later without downloading again.
* Links work in the Queue tab too (**Add link...**, or **Add to queue** with a
  link in the input field): each one is downloaded when its turn comes, then
  encoded with the settings it was queued with.

Only download videos you have the right to use. Some YouTube videos need a
JavaScript runtime such as [Deno](https://deno.com) installed for yt-dlp to
reach every format; see yt-dlp's documentation.

### Updates (GUI)

At startup the GUI asks GitHub whether a newer mobipeg release is out. If one
is, it offers to update: the release archive for your platform is downloaded,
checked against `SHA256SUMS.txt`, unpacked next to the installed copy and
swapped in, then mobipeg restarts. A failed download or unpack leaves the
installed copy untouched. When running from source it offers the release page
instead. No network simply means no notice; set `MOBIPEG_NO_UPDATE_CHECK=1` to
turn the check off.

## Tools

* [ffmpeg](https://ffmpeg.org/ffmpeg.html) is a command line toolbox to
  manipulate, convert and stream multimedia content.
* [ffplay](https://ffmpeg.org/ffplay.html) is a minimalistic multimedia player.
* [ffprobe](https://ffmpeg.org/ffprobe.html) is a simple analysis tool to
  inspect multimedia content.
* Additional small tools such as `aviocat`, `ismindex` and `qt-faststart`.

## Building

Mobiclip **video encoding** (`-c:v mobiclip`, and therefore every `.mo` /
`.moflex` / `.mods` output) is implemented as a fork of x264, so it is only
compiled in when FFmpeg is configured with `--enable-libx264`. Configure
without it and the `mobiclip` encoder is simply absent. Decoding and the
non-Mobiclip formats still work, which makes the omission easy to miss.

The fork is required; stock x264 does not implement the Mobiclip bitstream:

```sh
git clone https://github.com/quatric/x264 && cd x264
./configure --prefix="$PWD/../x264-install" --enable-static --enable-pic --disable-cli
make -j && make install
cd .. && PKG_CONFIG_PATH="$PWD/x264-install/lib/pkgconfig" \
  ./configure --enable-gpl --enable-libx264 && make -j
```

Confirm with `ffmpeg -encoders | grep mobiclip`.

### Legacy Mac build

`scripts/build-legacy-mac.sh` builds `ffmpeg` and `ffprobe` for old Macs: one binary with a PowerPC slice
(Mac OS X 10.3 and later, G3 and up) and an i386 slice (10.4 and later), where the regular macOS build needs 11.0.
It runs in the `powerpc-apple-darwin8` cross toolchain
(`ghcr.io/variantxyz/gcc-powerpc-apple-darwin8:build-gcc-14.2-MacOSXSDK10.4u`, with clang, nasm and pkg-config
added), as the release workflow does, builds in the x264 fork, and checks that the PowerPC slice only uses what
Mac OS X 10.3.9 has. The release carries it as `mobipeg-macos-legacy-ppc-i386.tar.gz`.

The Bink 2 encoder (`bink2video`) is AGPL-3.0, so it is only built when
`--enable-version3` is added to the configure line as well.  The release
builds are configured with it, so their binaries are GPLv3.

## Documentation

For full technical documentation of the MobiClip formats (video/audio codecs,
container layouts, and platform requirements across the DS/3DS/Wii), see [The
Mobiclip
Formats](https://gist.github.com/quatric/3e2f0caa5c22a9a8b24d9cf1ffdfe860).

The offline documentation is available in the **doc/** directory.

The online documentation is available in the main [website](https://ffmpeg.org)
and in the [wiki](https://trac.ffmpeg.org).

### Examples

Coding examples are available in the **doc/examples** directory.

## License

The FFmpeg codebase is mainly LGPL-licensed with optional components licensed
under GPL. Please refer to the LICENSE file for detailed information.

The Bink 2 encoder (`libavcodec/bink2enc.c`) is ported from bink2enc and is
licensed under the GNU Affero General Public License, version 3 or later.

Copyright (c) 2026 quatric

## Contributing

mobipeg is a fork of FFmpeg. Bug reports and pull requests for mobipeg go to
this repository. Changes to FFmpeg itself belong upstream, on
[Forgejo](https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls) or the [ffmpeg-devel
mailing list](https://lists.ffmpeg.org/mailman3/lists/ffmpeg-devel.ffmpeg.org/);
see the [FFmpeg developer documentation](https://ffmpeg.org/developer.html).

## Contact

* Email: [quatricsoftware@gmail.com](mailto:quatricsoftware@gmail.com)
* Discord: [discord.gg/GDsUqK498S](https://discord.gg/GDsUqK498S)

---

More open-source projects from [quatric software](https://quatricsoftware.com/).
