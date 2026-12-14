# GBA video projects looked at and not added

Eleven GitHub projects were checked for formats the fork could read. Eight are covered (see
`doc/vid2gba.md`, `doc/iqueav.md`, `doc/gbavmk.md`, `doc/gbav.md` and the VX++/FVMV/Hydrogen/ADS
readers that were already there); `ShrekGBAVideoRecomp` and `SoftwareGBAVideo` are not formats
(a static recompilation and a player). Three were read and deliberately not turned into code.

| Project | What it writes | Why it is not here |
|---|---|---|
| CompuMaxx/GBA-Video-Studio (GPL-3.0) | Nine loose files (`video_data.bin`, `frame_offsets.bin`, lookup tables, audio) and a generated C header; a build links them into a ROM | There is no container and no marker to find in a ROM: frame count, frame rate, codebook size, audio mode and rate are `#define`s compiled into the player. Reading it needs those files plus a header the user writes out, which does not fit an input file. GPL-3.0 also rules out copying code into LGPL libav files. |
| ArcheyChen/gba-video-auv-web-release (non-commercial, credit required, no licence file) | `.auv` (`AUV2`: META, PREV, KIDX, VDAT, AUDI sections; frames are a raw RGB555 picture or "index runs"; audio is signed 8 bit PCM, one or two channels) | The index-run frames are produced by a compiled wasm module and decoded by a prebuilt player ROM; the readable JavaScript only treats them as opaque. Decoding them would mean disassembling that module, and there is no `.auv` file here to check against. |
| ArcheyChen/ReXtal_GBA_M3_video_decoder (custom Copyleft + Non-Commercial) | `.gbm` video and `.gbs` audio of M3 Movie Converter 1.x (0x200 byte header, three generations with different XOR keys) | A real vendor format, but the only description is this licence-restricted player source; derivatives must carry the same non-commercial licence, which the rest of this tree cannot. No `.gbm` or `.gbs` file is available to test against. |

None of the projects' binaries (prebuilt players, converters, archives) were run or unpacked.
