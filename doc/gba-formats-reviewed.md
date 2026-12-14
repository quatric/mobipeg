# GBA video projects looked at and not added

Eleven GitHub projects were checked for formats the fork could read. Nine are covered (see
`doc/vid2gba.md`, `doc/iqueav.md`, `doc/gbavmk.md`, `doc/gbav.md`, `doc/m3gbm.md` and the VX++/FVMV/Hydrogen/ADS
readers that were already there); `ShrekGBAVideoRecomp` and `SoftwareGBAVideo` are not formats
(a static recompilation and a player). Two were read and deliberately not turned into code. A third, ReXtal's M3 Movie Player format, was added at the user's request (`doc/m3gbm.md`, including the licence caveat).

| Project | What it writes | Why it is not here |
|---|---|---|
| CompuMaxx/GBA-Video-Studio (GPL-3.0) | Nine loose files (`video_data.bin`, `frame_offsets.bin`, lookup tables, audio) and a generated C header; a build links them into a ROM | There is no container and no marker to find in a ROM: frame count, frame rate, codebook size, audio mode and rate are `#define`s compiled into the player. Reading it needs those files plus a header the user writes out, which does not fit an input file. GPL-3.0 also rules out copying code into LGPL libav files. |
| ArcheyChen/gba-video-auv-web-release (non-commercial, credit required, no licence file) | `.auv` (`AUV2`: META, PREV, KIDX, VDAT, AUDI sections; frames are a raw RGB555 picture or "index runs"; audio is signed 8 bit PCM, one or two channels) | The index-run frames are produced by a compiled wasm module and decoded by a prebuilt player ROM; the readable JavaScript only treats them as opaque. Decoding them would mean disassembling that module, and there is no `.auv` file here to check against. |

None of the projects' binaries (prebuilt players, converters, archives) were run or unpacked.
