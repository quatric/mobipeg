# Golden vectors for the GBA Mobiclip v1 codec

From the `mobiclip` Rust crate by JidouGhost-TL (https://github.com/JidouGhost-TL/mobiclip-rs,
`tests/golden`, commit 98e5d8e), under MIT OR Apache-2.0 (see the licence files here).

Per the crate's `manifest.json`: the real ARM7TDMI decoder routines of retail Mobiclip v1 ROMs
were run in Unicorn on clean-room synthetic inputs and the outputs captured byte for byte; no
retail audio or video data is used.

Kept here: every input, the reference frame (`prev_reference.bin`), the audio outputs (64 to 128
bytes) and the manifest, whose sha256 of each 76800 byte frame output stands in for the output
itself. `test_gbamobi.py` runs them against `libavcodec/gbamobi.c`.
