# Caimans GBA Video — handoff

State as of 2026-08-11. This is the next non-retail GBA video family to
reverse after the five Game Boy Advance Video lineages. It is a separate
commercial codec, not an ADS, Hydrogen, VX, or FVMV variant.

**Caimans Pro is now ported and complete in this tree** --
`libavformat/caimanspro.c` plus `libavcodec/caimansprodec.c` decode all 1,068
pictures of the Pooh HQ ROM byte-identically to the hardware-validated Python
reference, and the demuxer also exposes the flat ADPCM audio at 7884 Hz,
bit-exact against `caimans_adpcm.py` (see "FFmpeg Caimans Pro integration
(completed)" below). Caimans 2.2 video is still unported.

## Repository state

- Repository: `/Volumes/SSD/dlz/Folders/mobipeg`
- Branch: `master`
- Current commit: `c1b360dcb14` (`Revert "avformat/moflex: default mo_block to 2048"`)
- The GBA Video GUI listing was committed earlier as `d78a14d24ac` and is an
  ancestor of the current branch.
- The 32 KiB IWRAM dump the Ghidra analysis is based on now lives at
  `build_caimans/caimans_iwram2.bin` (it was previously only in a session
  scratchpad). Load it as raw binary, `ARM:LE:32:v4t`, image base
  `0x03000000`.
- Preserve unrelated dirty files: `checkasm_config_generated.h`,
  `checkasm_header_config_generated.h`, `mobipeg-gui.spec`, and the untracked
  `tools/mobiclip/` material.

## Reference ROMs

Inputs are intentionally untracked in `build_caimans/`; re-fetch them from the
publisher rather than committing them.

| generation | sample | local ROM | SHA-256 | publisher archive |
|---|---|---|---|---|
| Caimans 2.2 | Bad Boys 2 trailer | `build_caimans/roms/caimans_badboys2.gba` | `7f6b2a01cb0ba2328ef01bfb067b9b75c021f7db081cc450cae69c0966a39a1d` | `https://www.caimans.net/gbavideo/caimans_badboys2_hi.zip` |
| Caimans Pro | Pooh's Heffalump Movie trailer | `build_caimans/roms/caimans_pro_pooh_hq.gba` | `e81ed048fe1c07e9dd00cf9d0814808dea5386b2861fdbb3ae728fbc551679f4` | `https://www.caimans.net/gbavideo/caimans_pro_pooh_hq.zip` |

The archives were downloaded directly from the publisher's demo pages:

- `https://www.caimans.net/gbavideo/demos2.shtml` (version 2.2)
- `https://www.caimans.net/gbavideo/demos.shtml` (Pro)
- `https://www.caimans.net/gbavideo/tech.shtml` (publisher's technical claims)

## What is established

- The two samples are distinct player/data generations. Do not build a shared
  parser merely because both are Caimans.
- Version 2.2's ROM has no ordinary title string in the GBA header; Pro uses
  the title `CAIMANSH` at ROM `0xA0`.
- Both boot from Thumb code at ROM `0x08000100`.
- In the Pro sample, after startup the IWRAM trampoline at `0x03000000` is ARM
  `LDR r0,[pc]; BX r0` and transfers to `0x08000219` (Thumb). This gives a
  stable debugger waypoint and confirms that the player is not one of the
  existing cartridge decoder images.
- Tracing forward from `0x08000218` (Thumb: `push {lr}; ldr r3,[pc,#12];
  bl ...; bx r3; pop {r0}; bx r0`), control immediately leaves ROM and runs
  from IWRAM: `0x03006630`→`0x03004a98`→`0x03004ad4` in the first ~60
  instructions. The player's hot code is already resident in IWRAM
  (`0x03004a00`–`0x03006690`+ observed so far) by the time the ROM's own
  Thumb entry point runs, so it was copied there by the cartridge header /
  BIOS-adjacent boot stub, not decompressed on demand. Reproduced with
  `mGBA -g`, breaking first at `0x03000000` (ARM, ordinary breakpoint) then
  at `0x08000218` (Thumb, kind=2 breakpoint over the RSP `Z0` packet — the
  kind byte matters, an ARM-mode breakpoint will not fire on a Thumb
  address), then single-stepping with `s`.
### The IWRAM player is a verbatim uncompressed copy of a ROM region

The resident IWRAM image is **not** decompressed or relocated — it is a
straight `memcpy` from ROM. Established by dumping live IWRAM and searching
the ROM for the dumped bytes; every probe landed at a constant delta.

```
IWRAM 0x03000000  <->  ROM file offset 0x4F6C  (ROM address 0x08004F6C)
rom_file_offset = (iwram_addr - 0x03000000) + 0x4F6C
```

One contiguous 28024-byte run covers the whole live code region:

| IWRAM | ROM address |
|---|---|
| `0x030002d8`–`0x03007050` | `0x08005244`–`0x0800bfbc` |

This means **the player can be analysed statically from the ROM alone** — no
emulator needed to recover code. For correct branch targets, import the IWRAM
dump (or that ROM slice) at base `0x03000000` as `ARM:LE:32:v4t`.

### Audio is IMA ADPCM with a modified index table (Pro sample)

The routine at IWRAM `0x03004a98` is the audio decoder, recovered via Ghidra.
Its prologue clamps a value to `[0, 0x58]` (0–88) and indexes a 16-bit table —
the IMA ADPCM step-index idiom. Confirmed by reading the tables directly:

| item | IWRAM address | finding |
|---|---|---|
| step table | `0x030004d8` | 89 × `int16`, **byte-identical to FFmpeg's `ff_adpcm_step_table`** |
| index-adjust table | `0x0300058a` | 16 × `int8` = `{-1,-1,-1,-1,2,4,7,12}` (×2) |
| codec state | `0x03007050` | 2 × `int32`, loaded via `ldmia r8,{r12,lr}` = predictor, step index |

The index table lands exactly where the step table ends
(`0x030004d8 + 89*2 == 0x0300058a`), confirming the layout.

Decompiling the routine gives the complete sample kernel. Signature is
`(byte *src, int8 *dst, u16 nsamples)`. Per sample: clamp step index to
`[0, 88]`, look up `step`, take a nibble, then

```c
diff = step >> 3;
if (mag & 1) diff += step >> 2;
if (mag & 2) diff += step >> 1;
if (mag & 4) diff += step;
if (mag == 7) diff += step >> 1;   /* deviation (1) */
if (nibble & 8) diff = -diff;
predictor = clamp(predictor + diff, -0x8000, 0x7fff);
step_index += index_table[mag];    /* deviation (2) */
*dst++ = predictor >> 8;           /* signed 8-bit output */
```

**Two deviations from standard IMA, both required for bit-exactness:**

1. The extra `diff += step >> 1` when the low three magnitude bits are all
   set (`mag == 7`). Standard IMA has no such term.
2. The index-adjust table is `{-1,-1,-1,-1,2,4,7,12}`, not FFmpeg's
   canonical `ff_adpcm_index_table` `{-1,-1,-1,-1,2,4,6,8}`. A grep of
   `libavcodec/` found no existing FFmpeg IMA variant using `2,4,7,12`.

Consequently an `ADPCM_IMA_*` decoder **cannot** be reused as-is; Caimans
needs its own kernel. The 89-entry step table *can* be reused verbatim.

Other notes: the magnitude index is `nibble & 7`, so only the low 8 entries
of the 16-entry index table are ever reached. Output is signed **8-bit** PCM
(only the predictor's high byte is stored), matching GBA DMA audio. Nibble
order is low-then-high, keyed on the parity of the remaining-sample
countdown — which implies `nsamples` is always even, since an odd count
would make the first sample read a stale byte latch.

`tools/gba_video/caimans_adpcm.py` is a direct transcription of this kernel.

So the publisher's "proprietary compressed audio" claim is, for the Pro
sample, IMA ADPCM with one extra reconstruction term and one altered table.
Note this was established for **Pro only** — the 2.2 sample has not been
checked and must not be assumed to match.

Still unverified: block/packet framing, channel count, and how the codec
state is initialised per stream. Until those are known the kernel above
cannot be pointed at a raw file, so it is **not yet validated against real
audio** — only against the disassembly it was transcribed from.

### Pro video is an H.263 derivative (strong evidence, not yet decoded)

`FUN_03005a00` (IWRAM `0x03005a00`, the largest routine at ~3.3 KB) is the
picture-header parser. It drives three bitreader callbacks held in the
literal pool, all of which match functions Ghidra independently discovered:

| literal | value | role |
|---|---|---|
| `DAT_030065e0` | `0x03003ec4` | `get_bits(n)` (called with 0x16, 0x10, 0xc) |
| `DAT_030065e4` | `0x03003e3c` | `get_bits(n)` (called with 8, 4, 3, 2) |
| `DAT_030065e8` | `0x03003f68` | `get_bit()` — no args, returns 0/1 |
| `DAT_030065ec` | `0x030070b4` | frame-size table |
| `DAT_030065dc` | `0x03000024` | bit-position / state struct |

Two independent things identify this as H.263-derived:

**1. The frame-size table** at `0x030070b4` is indexed by a 3-bit code, with
code 7 escaping to explicit 12-bit width and height — H.263's `source_format`
field exactly. Its contents:

| code | size | |
|---:|---|---|
| 0 | 160x120 | custom |
| 1 | 128x96 | **SQCIF** (H.263) |
| 2 | 176x144 | **QCIF** (H.263) |
| 3 | 352x288 | **CIF** (H.263) |
| 4 | 704x576 | **4CIF** (H.263) |
| 5 | 240x180 | custom |
| 6 | 320x240 | custom (QVGA) |
| 7 | escape | explicit 12-bit w/h |

Codes 1–4 are bit-for-bit H.263's standard source formats in their standard
slots. Caimans replaced H.263's 16CIF and reserved slots (5, 6) with sizes
that suit the GBA's 240x160 screen.

**2. The picture start code.** The routine opens with a 22-bit read — H.263's
PSC width — and rejects anything outside `{0x20,0x30,0x40,0x50,0x60,0x70}`.
`0x20` is the standard 22-bit H.263 PSC. When the value is *not* `0x20`, the
parser first descrambles the next 32 bytes in place:

```c
for (i = 0; i < 4; i++)
    buf[i] = rot16(buf[i]) ^ buf[7 - i];   /* rot16 = swap halves */
```

i.e. the non-`0x20` start codes select Caimans' proprietary obfuscation
layer over an otherwise H.263-shaped header.

### Macroblock layer: the MV VLC is bit-for-bit H.263

`FUN_03005848` (IWRAM `0x03005848`) is the motion-vector decoder, and it
confirms the H.263 relationship below the header.

Structure: a 2-iteration loop (MV x then y) that reads one VLC per
component, applies **median-of-three prediction** from neighbouring MVs, and
sign-extends the result with `(v << 26) >> 26` — a **6-bit** wrap to
`[-32, +31]`, exactly H.263's half-pel MV range and wraparound rule.

The VLC uses a two-tier flattened lookup (magnitude and length byte tables,
selected on whether the peeked window is below `0x6000000`):

| literal | value | role |
|---|---|---|
| `DAT_030059fc` / `DAT_030059f8` | `0x03001c20` / `0x03001bc0` | magnitude / length, 12-bit index |
| `DAT_030059f4` / `DAT_030059f0` | `0x03001cc0` / `0x03001c80` | magnitude / length, 7-bit index |
| `DAT_030059ec` | `0x03000024` | bitreader state |

Reconstructing the codeword for every magnitude from those tables and
diffing against `ff_mvtab` in `libavcodec/h263data.c` gives an **exact match
on all 33 entries** — same codewords, same prefix lengths, in the same
magnitude order. Magnitude 0 is handled by a short-circuit (`if the peeked
window's MSB is set: value 0, consume 1 bit`), which is `ff_mvtab[0] =
{code 1, 1 bit}`. The stored length includes the trailing sign bit, so the
VLC prefix is `length - 1`, matching FFmpeg's `put_bits(len + 1,
(code << 1) | sign)` on the encoder side.

### But the texture layer is *not* H.263 — Pro is a hybrid

Following the coefficient path revised the picture, so don't read the above
as "Pro is H.263".

`FUN_03004cd4` is the block/texture layer, and it does not look like H.263's
8x8 DCT + CBP at all. It dispatches through three function pointers selected
by a **block size of 4 or 8** (`DAT_03005844`, `DAT_03005820`,
`DAT_030057e0`), passing `(dst, count, value, stride)` with stride `0xf0`
= 240 — the GBA screen width. Alongside it, it maintains a coded/dirty block
map at **4x4 granularity** with a 0x40 (64-entry) row stride.

Two checks confirm the absence of a DCT:

- **No 8x8 integer IDCT exists in the player.** The classic W1–W7 constant
  set (2841, 2676, 2408, 1609, 1108, 565) appears **zero** times in the
  32 KiB IWRAM image. (These constants do appear in the raw ROM, but only at
  chance frequency — any given 16-bit value occurs ~26 times by accident in
  1.7 MB, and the observed counts are 15–47, so those are noise, not code.)
- The block dispatch is size-4/size-8 with a 4x4 coded-block map, which is
  the shape described by the independent notes ("recursive 8x8/8x4/4x4/4x2
  blocks with motion compensation") — and is *not* H.263, which has only
  16x16 and 8x8.

**Revised conclusion.** Pro is a hybrid: H.263's picture header and motion
vector syntax (the latter bit-exact) bolted onto a proprietary,
non-DCT texture layer, all behind an obfuscation layer on the non-`0x20`
start codes. So FFmpeg's H.263 machinery can be reused for **header and MV
parsing only** — `ff_mvtab` and the median-prediction/wraparound logic carry
over directly — while the texture layer needs a decoder written from
scratch. An earlier revision of this document said the port should reuse
`ituh263dec.c` wholesale; that was premature and is wrong.

### The three block callbacks are flat fills (one of several leaf codings)

Note these three callbacks are only the *flat-fill* leaf path. The richer
leaf coding — a sum of codebook patterns — is inline in `FUN_03004cd4` and is
described under "Leaf modes 1–6" below.

### The three block callbacks (detail)

All three resolve to real functions and all three do the same thing at
different sizes: replicate an 8-bit value across a word
(`v |= v<<8; v |= v<<16`) and store it over a rectangle, with the `count`
argument selecting full or half height.

| callback | function | width | heights | shapes |
|---|---|---:|---|---|
| `DAT_03005844` | `FUN_03004438` | 4 px | 2 or 4 | 4x2, 4x4 |
| `DAT_03005820` | `FUN_03004468` | 8 px | 4 or 8 | 8x4, 8x8 |
| `DAT_030057e0` | `FUN_030044c4` | 16 px | 8 or 16 | 16x8, 16x16 |

So the texture layer is a **recursive subdivision into solid-colour blocks**:
16x16 → 16x8 → 8x8 → 8x4 → 4x4 → 4x2, each leaf painted a single 8-bit
value. That extends the independent notes' "8x8/8x4/4x4/4x2" description
upward with a 16x16/16x8 tier they did not mention. It also explains the
absence of any IDCT: there are no transform coefficients to invert, only
block values.

Combined with the 4x4-granularity coded-block map and the `0xf0` (240)
stride, the natural reading is that these write directly into a **GBA Mode 4
framebuffer** (240x160, 8bpp paletted) — consistent with the publisher's
"runtime dithering" claim, since 8bpp indexed output from higher-precision
internal colour is exactly what needs dithering. Treat the Mode 4
identification as inference, though: it follows from the stride and pixel
size, and has not been confirmed against an actual `DISPCNT` write.

### Motion compensation is H.263-style bilinear half-pel

The inter path is a separate family from the fills, and it is textbook
H.263. All of it operates SWAR-style on 4 packed 8-bit pixels per word.

| function | operation | width | notes |
|---|---|---:|---|
| `FUN_0300429c` | full-pel copy | 16 px | unrolled; separate aligned / unaligned paths on `ptr & 3` |
| `FUN_03004568` | horizontal half-pel | 8 px | 8 rows |
| `FUN_03004608` | vertical half-pel | 4 px | 4 rows |
| `FUN_03004718` | diagonal half-pel | 4 px | row count in `param_4` |

The two-tap cases use the rounding-average idiom

```c
avg = (a | b) - (((a ^ b) & 0xfefefefe) >> 1);   /* = (a + b + 1) >> 1 */
```

with the `0xfefefefe` mask preventing cross-byte borrow. The horizontal
variant forms its second operand as `(byte)src[1] << 24 | src[0] >> 8`, i.e.
the source shifted one pixel right.

The diagonal case computes the 4-tap `(a + b + c + d + 2) / 4` by splitting
each word into its low two bits (`& 0x03030303`) and high six bits
(`& 0xfcfcfcfc) >> 2`), summing the parts separately and recombining — the
standard trick for averaging four packed bytes without overflow. The
`+ 0x02020202` is the per-byte rounding term.

Rounding-up averages and `(a+b+c+d+2)/4` are precisely H.263's half-pel
interpolation. So **prediction is H.263 through and through** — header, MV
coding, and now interpolation — and only the texture layer is proprietary.

### The subdivision is an alternating binary split tree

`FUN_03004cd4`'s outer loop is the subdivision walker, and it is a **bintree**
(alternating horizontal/vertical binary splits), not a quadtree. A level
counter starts at 5 and counts down; each node reads **one split-flag bit**
via `DAT_030057c0` → `FUN_03003f68` (the 1-bit reader). On a split, the two
children are placed at `offset` and `offset + delta`, where

```c
shift = (level >> 1) + 1;
delta = (level & 1) ? (stride << shift)   /* vertical: split top/bottom */
                    : (1 << shift);       /* horizontal: split left/right */
```

Node offsets live in the array at `DAT_030057bc` (`0x030000d0`). Working the
levels down gives exactly the six fill shapes, and the two per-level size
tables at `DAT_030057c8` (`0x030000b4`, height) and `DAT_030057cc`
(`0x030000bc`, width) confirm it independently:

| level | split | width | height | leaf shape |
|---:|---|---:|---:|---|
| 5 | vertical, dy=8 | — | — | 16x16 (root) |
| 4 | horizontal, dx=8 | 16 | 8 | 16x8 |
| 3 | vertical, dy=4 | 8 | 8 | 8x8 |
| 2 | horizontal, dx=4 | 8 | 4 | 8x4 |
| 1 | vertical, dy=2 | 4 | 4 | 4x4 |
| 0 | — | 4 | 2 | 4x2 |

The width column selects which fill callback runs (4/8/16), and the height
column is passed as the callback's `count`. So a 16x16 macroblock is
recursively bisected, alternating axis each level, down to a minimum of 4x2.

### Leaf coding: a mode VLC, then a value VLC

`FUN_03004cd4`'s fifth argument set is `(base, stride, intra, x, y)`. **`param_3`
is the intra flag**: `!= 0` means write absolute pixels, `== 0` means add a
residual on top of whatever prediction is already in the buffer. Confirmed at
the three call sites in `FUN_03005a00` — `0x03005cfc` passes `r2 = 1` with no
motion compensation ahead of it, while `0x03006038` and `0x030062c8` pass
`r2 = 0` immediately after the MC copy loops.

Each leaf reads two VLCs. **Both VLCs come in an intra and an inter variant**,
and the earlier revision of this document had the two labelled backwards.

**1. Mode** — a per-level pair of parallel value/length byte tables indexed by
a peek of the bitstream.

| path | peek | per-level stride | value table | length table |
|---|---:|---:|---|---|
| intra (`param_3 != 0`) | 7 bits | `0x80` | `DAT_030057d0` = `0x030015c0` | `DAT_030057d4` = `0x030012c0` |
| inter (`param_3 == 0`) | 6 bits | `0x40` | `DAT_030057e4` = `0x03001a40` | `DAT_030057e8` = `0x030018c0` |

The four tables are one contiguous block, `0x030012c0 .. 0x03001bc0`, in
length/value pairs — which independently confirms both strides. Symbols are
`0..6` plus `-1`. All twelve tables reconstruct to clean prefix-free codes:

```
intra  lv0  0=1     2=010   1=011   6=0001  4=0010  3=0011  5=00000   -1=00001
       lv1  0=11    6=001   4=010   3=011   2=100   1=101   5=0000    -1=0001
       lv2  0=1     4=010   1=011   6=0001  5=0010  3=0011  2=00000   -1=00001
       lv3  0=1     1=01    6=0001  4=0010  3=0011  5=00001 2=000000  -1=000001
       lv4  0=1     1=01    6=001   5=00001 3=00010 2=00011 4=000000  -1=000001
       lv5  0=1     1=01    2=001   3=0001  6=00001 4=000001 5=0000000 -1=0000001
inter  lv0  -1=11   4=001   3=010   2=011   1=100   0=101   6=0000    5=0001
       lv1  (same as lv0)
       lv2  -1=1    1=010   0=011   4=0001  3=0010  2=0011  6=00000   5=00001
       lv3  (same as lv2)
       lv4  (same as lv2)
       lv5  -1=1    0=01    1=001   4=00001 3=00010 2=00011 6=000000  5=000001
```

**2. Value** — a second, deeply tiered VLC giving the block's DC term. The
inter path uses the six-tier set (`DAT_030057f0`/`f4`, `DAT_03005810`/`14`,
`DAT_03005824`/`28`, `DAT_03005834`/`38`, `DAT_0300583c`, `DAT_03005840`) and
reads its values as **signed** (`char`/`short`) — a residual DC. The intra path
uses `DAT_030057d8`/`dc` plus `DAT_03005818`/`1c`, `DAT_0300582c`/`30`,
`DAT_0300580c`, and reads them as **unsigned** bytes — an absolute 0..255
level. Neither set has been inverted to codewords yet (next-work item 2).

Mode `-1` **skips the value VLC entirely**: intra fills the leaf with 0, inter
leaves the prediction untouched (a skipped block). Mode `0` on the intra path
is the flat fill with the decoded value. When the stride is `0xf0` the fill
paths also mark the 4x4-granularity coded-block map at `DAT_030057ec`
(`0x03007060`, row stride `0x40`) — a dirty-block map, so untouched regions can
be skipped downstream.

### Leaf modes 1–6: additive codebook layers, not motion compensation

The earlier guess that modes `1..6` were the motion-compensated block types was
**wrong**. The mode symbol is a *count*: mode `N` means the leaf is the sum of
**N codebook patterns** plus a DC. (Mode `0` on the inter path falls into the
same code with `N = 0`, i.e. DC-only residual.) There is no MV and no
interpolation call anywhere in this path — motion compensation happens in the
caller, before `FUN_03004cd4` is invoked with `param_3 = 0`.

Setup, at `0x030050a0`:

```c
base = ((int32_t *)(intra ? 0x03001d20 : 0x03002640))[level];  /* codebook for this level */
*(uint32_t *)0x03000020 = base;          /* running pointer, DAT_03005800 */
bits = read_bits(N * 4);                 /* DAT_03005804 = FUN_03003ec4   */
for (i = 0; i < N; i++)                  /* index array at 0x030000c4     */
    idx[i] = (int16_t)(((bits >> (4*(N-1-i))) & 0xf) + i*16) << (level + 1);
dc = value - 0x80 * N;
```

So each layer `i` spends exactly **4 bits** selecting one of 16 patterns, and
layer `i` draws from pattern slots `16*i .. 16*i+15` — six disjoint banks of
16, 96 patterns per level.

Then, per 4-pixel word of the leaf, walking the block linearly:

```c
acc = dc replicated into two 16-bit lanes;      /* 0x0000ffff | 0xffff0000 */
if (!intra) acc += the four existing pixels, split even/odd bytes;
for (i = 0; i < N; i++)
    acc += (*(uint32_t *)(running + idx[i]*4)) ^ 0x80808080;   /* SWAR, 2 lanes */
clamp each lane to 0..255;                      /* the 0x7f007f00 saturate trick */
store; running += 4;
```

`running` advances one word per output word and is **never reset per row**, so
a pattern's `idx*4` byte offset is a whole-block stride, not a pixel offset.
That makes the pattern stride `(nib + 16i) << (level+1)` words — and
`1 << (level+1)` words is exactly one leaf's worth of pixels at every level
(level 0: 2 words = 4x2; level 1: 4 = 4x4; level 2: 8 = 8x4; level 3: 16 =
8x8). **Each codebook entry is one full block-sized pattern of signed 8-bit
samples**, stored two's-complement and converted to offset-128 by the
`^ 0x80808080`; the `- 0x80*N` in `dc` cancels the resulting `+128` per layer
exactly, so the net reconstruction is simply

```
out = clamp(pred + value + sum of the N pattern samples)
```

with `pred = 0` on the intra path.

Three independent facts confirm the 96-entry layout. The level-1 and level-0
intra codebooks are `0x03001d30` and `0x03002330`, `0x600` apart — 96 x 16
bytes for a 4x4 block. The inter level-1 and level-2 codebooks are `0x03003250`
and `0x03002650`, `0xc00` apart — 96 x 32 bytes for 8x4. And the level-0 intra
codebook at `0x03002330` runs to `0x03002630`, 96 x 8 bytes for 4x2, where the
hexdump shows the data stop and zero padding begin.

### The codebooks are a zero-mean multi-stage VQ

`tools/gba_video/caimans_codebooks.py` extracts all eight codebooks (four
intra, four inter) from the IWRAM dump and the ROM, and self-checks the layout
claims above. Running it confirms each of them:

```
intra level 0  0x03002330 + 0x0300  (iwram)     inter level 0  0x03003850 + 0x0300  (iwram)
intra level 1  0x03001d30 + 0x0600  (iwram)     inter level 1  0x03003250 + 0x0600  (iwram)
intra level 2  0x08001d6c + 0x0c00  (rom)       inter level 2  0x03002650 + 0x0c00  (iwram)
intra level 3  0x0800056c + 0x1800  (rom)       inter level 3  0x0800296c + 0x1800  (rom)
```

The three ROM codebooks **tile one contiguous run with no gap or overlap**,
`0x0800056c .. 0x0800416c` (intra level 3, then intra level 2, then inter
level 3), and the data visibly changes character at `0x0800416c`. Since the
sizes were derived independently — 96 patterns times the leaf's own pixel
count — three books tiling exactly is a strong check on both the pattern count
and the one-pattern-per-leaf claim. The level-0 intra codebook likewise ends
exactly where zero padding begins in the IWRAM image.

Two properties of the extracted data confirm the reconstruction formula:

- **Every layer is zero-mean.** Averaged over all 16 patterns, each layer's DC
  is 0.00 ± 0.06 at every level, on both paths. The codebooks carry no DC at
  all — it is entirely the job of the separate value VLC, exactly as
  `out = pred + value + Σ patterns` requires.
- **Amplitude falls monotonically with layer**, e.g. intra level 1 goes
  20.90 → 6.93 → 4.39 → 3.54 → 2.87 → 2.42 mean |sample| across layers 0–5.
  So this is **successive-refinement (multi-stage) VQ**: layer 0 is the coarse
  approximation and each further layer is a smaller correction. Mode `N` is
  simply how many refinement stages the encoder decided to spend, which is why
  the mode VLC's cheapest codes are the low-`N` ones.

Amplitude also falls with block size (intra level 0 averages 11.93, level 3
averages 1.75), which is what a texture codebook should do — larger leaves are
only chosen for flatter regions.

**Only levels 0–3 use this path.** Both pointer tables are exactly four words
long: `0x03001d20` holds `{0x03002330, 0x03001d30, 0x08001d6c, 0x0800056c}` and
`0x03002640` holds `{0x03003850, 0x03003250, 0x03002650, 0x0800296c}`, with
codebook data starting immediately after (at `0x03001d30` and `0x03002650`,
which are the tables' own level-1/level-2 entries). The level-2 and level-3
codebooks live in **ROM** at `0x08xxxxxx` rather than IWRAM, so they are absent
from the IWRAM dump and must be read out of the cartridge image. Levels 4 and 5
(the 16-wide leaves) never reach the codebook path at all — they are flat fill
or split only.

Also still open: **anything about the 2.2 sample**, which may be a different
codec generation entirely. No frame has been decoded end to end.

- The publisher describes version 2.x as 24-bit internal colour with runtime
  dithering and proprietary compressed audio. It describes Pro as its
  low-bitrate successor. Independent format notes describe the older family
  as 4x4-codebook YUV and Pro as recursive 8x8/8x4/4x4/4x2 blocks with motion
  compensation. Treat the latter as a hypothesis to verify against the ARM
  routines, not as a decoder specification.

### The leaf value VLCs are complete prefix codes

`tools/gba_video/caimans_valuevlc.py` transcribes both ladders and inverts
them to codewords by driving each decoder over every candidate prefix and
keeping the prefixes it consumes whole -- the same emulate-then-invert method
that cracked the MV table.

| path | codewords | value range | code lengths | Kraft sum |
|---|---:|---|---:|---:|
| inter (signed residual DC) | 512 | -256 .. +255 | 1..22 | **1.000000** |
| intra (unsigned level) | 256 | 0 .. 255 | 4..20 | **1.000000** |

Both are prefix-free with a **Kraft sum of exactly 1.0**, which is the real
check on the transcription: a misread comparison bound or a table offset that
was one entry out would essentially never yield a complete code. The intra
table is a permutation of 0..255, each level exactly once.

The inter code lengths grow monotonically with `|value|` -- 1 bit for 0, 3 and
4 bits for +/-1, 5 bits for +/-2..3, up to 22 bits past +/-100 -- which is what
a trained residual-DC code should look like:

```
1        ->  0        00110    -> +3       001000   -> -5
011      -> +1        00111    -> +2       001001   -> -4
0101     -> -1        01000    -> -2       001010   -> +5
                      01001    -> -3       001011   -> +4
```

**One anomaly, flagged rather than explained.** `-128` has no codeword: the
two codes that should be the `+/-128` pair both decode to `+128`, so the value
table covers -256..+255 with -128 missing and +128 duplicated. Everything
around it is orderly, so this is most likely a quirk of the shipped table
(an encoder that never emits -128), but a one-entry transcription error cannot
be ruled out until a real bitstream is decoded. Do not "fix" it by assumption.

### The bit reader and its per-picture reset

`FUN_03003ec4` (n bits), `FUN_03003e3c` (n bits, halfword path) and
`FUN_03003f68` (1 bit) all share the two-word state at `DAT_03003fa4` =
`0x03000024`: `{const uint8_t *base; uint32_t bitpos}`. Reads are MSB-first,
assembled by byte-swapping a little-endian load, with aligned and unaligned
paths that differ only in how they gather the bytes.

`FUN_03005a00`'s prologue is where a picture is bound to the stream:

```c
FUN_03005a00(hdr_out, data, limit)   /* r0, r1, r2 */
    bitstate->bitpos = 0;
    bitstate->base   = data;
    first = get_bits(0x16);          /* the 22-bit start code, checked == 0x20 */
```

So **the bit position is zeroed per picture** and each frame's bitstream
begins byte-aligned at `data`. The caller passes `limit = 0x4e20` (20000), a
fixed maximum frame size. This is the seam between the container and the
bitstream: find who produces `data` and the packet framing follows.

### The container: an index table at ROM 0xc4b0 over data at 0xc768

The player's top-level frame routine is at IWRAM `0x03006af0` (Ghidra will not
auto-create it; `disassemble_at` works). It takes a pointer to a descriptor
struct in `r0` and scatters its fields into globals at `0x03007058`+, then
sets `WAITCNT` (`0x04000204`) to `0x4317` and runs the frame loop that calls
`FUN_03005a00` at `0x03006f98`. Nothing in IWRAM references `0x03006af0`, so
the descriptor is built by the ROM's own Thumb code -- not yet traced.

The stream tables were instead found by structure, directly in the ROM:

| ROM file offset | contents |
|---|---|
| `0xc4b0` | table A: 87 x `uint32`, strictly increasing `0x10 .. 0x138a00`, terminated by a zero word |
| `0xc610` | table B: 86 x `uint32`, strictly increasing `60 .. 1146` |
| `0xc768` | video data base (16 zero bytes, then the first picture at `0xc778`) |

**Table A holds byte offsets relative to `0xc768`, confirmed decisively.** A
picture starts with a 22-bit start code of `0x20`, which constrains the first
three bytes to `00 00 8x`-`00 00 bx`. Sweeping candidate bases and testing all
87 entries against that pattern gives **87/87 hits at base `0xc768`, and 0
hits at every other base tried**. Only about 3280 positions in the whole
1.7 MB ROM have that byte shape, so 87 independent hits is not chance. The
base also lands exactly where table B ends, so the two tables and the data are
contiguous.

Table A is a **seek/chapter index, not a frame index**: its last entry
(`0x145168` absolute) is followed by another 379 KiB of ROM that begins
`00 00 81 b0 17 0f 00 80` -- the same `17 0f 00 80` field that follows the
first picture's start code at `0xc778`, so the stream plainly continues past
it. Table B's 86 values (60, 81, 100, 111, 141, ... 1146) are one per interval
of table A and look like frame or time indices, but the implied bytes-per-frame
swings from 14 to 8472, so **do not treat that reading as established**.

### A reference block-layer decoder

`tools/gba_video/caimans_blocks.py` puts the recovered pieces together: the
MSB-first bit reader, the subdivision walker, both mode VLCs, both value VLCs
and the codebook accumulation, reading every table out of the IWRAM image
rather than hardcoding it. It decodes one macroblock given a bit position and
a prediction buffer.

It is **not** a frame decoder: the picture header, the motion vectors and the
motion compensation are not implemented, and no real bitstream has been run
through it. Its self-tests are structural, but two of them are worth having:

- With every split flag set, the walker produces exactly 32 4x2 leaves that
  tile the 16x16 macroblock **once each, with no overlap and no gap**.
- 200 random split patterns each tile the macroblock exactly. A wrong `delta`,
  a wrong axis parity or wrong level bookkeeping shows up here immediately.

It also re-derives the ladder from the IWRAM size tables (4x2, 4x4, 8x4, 8x8,
16x8) and checks that the `(nib + 16i) << (level+1)` pattern stride equals the
leaf size at every level on both paths.

One observation from the walker: a root that never splits yields a single
level-5 leaf, and level 5's entry in the size tables is 0x0, so it draws
nothing. That makes "no split at the root" a natural **skipped macroblock**.
It is consistent with the code but has not been confirmed against a stream.

### The picture header, decoded and hand-checked

`tools/gba_video/caimans_frame.py` implements `FUN_03005a00`'s header parse.
The first picture in the ROM (`0xc778`) reads as **240x128, intra, a 75-bit
header**, and all 87 index entries parse identically. The bits were checked by
hand rather than trusted:

```
00000000000000001000000000000000 00010111 00001111 00000000 10000000 ...
|--------- 22 bits = 0x20 ------|
                       TR = 0 --||ptype = 0 (intra)
                                  |--5--||fmt=7 (escape)
                                          |-- 12 bits = 240 --||-- 12 = 128 --|
```

The frame-size table at `0x030070b4` is 8 x `{uint16 w, uint16 h}` and does
hold H.263's formats in H.263's own slots (1 = SQCIF 128x96, 2 = QCIF 176x144,
3 = CIF 352x288, 4 = 4CIF 704x576), with custom entries at 0, 5, 6 and 7 as the
`0xffff` escape. This sample uses the escape, not a table slot.

The non-`0x20` descramble is 8 words at `data + 4`, of which the first four are
rewritten in place: `w[i] = rot16(w[i]) ^ w[7 - i]` for `i` in 0..3.

Buffer geometry, straight from the routine's setup: luma is the frame size
padded to a multiple of 16; chroma is **quarter resolution on both axes**
(`((dim + 3) >> 2)` padded to 16), and there are two chroma planes. For 240x128
that gives Y 240x128, U and V 64x32. The plane loop runs three times, and an
intra picture's macroblock loop calls the block layer directly with
`param_3 = 1` and **no per-macroblock header at all** -- the MB-type VLC and
motion vectors exist only on the inter path.

### Intra decoding is validated pixel-exact against the real player

`tools/gba_video/caimans_frame.py` decodes an intra picture end to end, and it
is **byte-identical to the hardware's own output**:

```
python: 240x128, 136 macroblocks, 17402 bits
hardware: picture at 0x0800c778, framebuffer at 0x02002000
  plane Y 240x128   30720 bytes  IDENTICAL
  plane U  64x32     2048 bytes  IDENTICAL
  plane V  64x32     2048 bytes  IDENTICAL
```

All **87 indexed pictures** decode without error, and the first one renders as
the MPAA green-band card that opens the trailer. Two tools do the checking, and
both should be re-run after any change to the block layer:

- `caimans_trace_blocks.py` breaks on `FUN_03004cd4` in mGBA and compares the
  bit-reader position at every macroblock against the Python decoder. It
  reports **no disagreement over 136 macroblocks**, which validates the parse
  independently of the reconstruction.
- `caimans_validate_frame.py` runs the player to the end of the first picture,
  reads its framebuffer out of EWRAM and compares all three planes byte for
  byte. This is the same bar the other five lineages had to clear.

Three bugs had to be fixed to get there, and the first is the interesting one.

**1. The leaf decode is inline in the subdivision walk.** The original decodes
each leaf *at the moment the walker reaches it*, so a leaf's mode/value/pattern
bits sit in the bitstream between the split flags either side of it. Collecting
the leaf shapes first and decoding them afterwards reads exactly the same bits
in a different order, and desynchronises at the first macroblock that has both
a split and a leaf. This is why `BlockDecoder.walk` takes a callback, and why
`subdivide` is now documented as shape-only, for the structural tests.

The failure this produced was maximally misleading: the desync surfaced as a
leaf at level 4 or 5 decoding to mode >= 1, which needs a codebook that does
not exist -- so it looked like a missing table rather than a bit-order bug. The
earlier conclusion that levels 4 and 5 never take the codebook path was
**correct all along**; the ROM sweep that found no level-4/5 codebook was
finding nothing because there is nothing to find.

**2. The fill callbacks take a selector, not a row count.** Each is fully
unrolled and compares its count against half its width to choose half or full
height: `FUN_03004438` does `cmp r1,#2`, `FUN_03004468` `cmp r1,#4`,
`FUN_030044c4` `cmp r1,#8`. So the level-5 entry of `(width 0, height 0)` --
which is genuinely `(0, 0)` in the live tables, not an artefact of the dump --
means the 16-pixel callback painting a **full 16x16**. An un-split root is
therefore a solid 16x16 fill, not a skipped macroblock as previously written
here. The real ladder is 4x2, 4x4, 8x4, 8x8, 16x8, 16x16.

The codebook path does *not* go through those callbacks: it loops
`height[level]` rows of `width[level]/4` words using the raw table values,
which equal the true leaf size at levels 0-4 and are zero at level 5 -- so a
level-5 codebook leaf would draw nothing, which is exactly why level 5 needs no
codebook entry.

**3. The chroma plane offsets are fixed constants**, `0x9600` and `0xa200`
(`param_1[0xc]` and `param_1[0xd]`, literals in the routine), sized for a full
240x160 luma plane. They are *not* derived from the picture's dimensions, so
for this 240x128 sample the U plane starts well past the end of the luma data.

### Audio: framing recovered, kernel validated bit-exact

The audio handler is the interrupt routine at IWRAM `0x03006630`. It stops
DMA1, decodes one block into whichever of two 64-byte ping-pong buffers is
next, and restarts the FIFO transfer:

```c
DMA1CNT = 0;
dst = toggle ? 0x03000070 : 0x0300002c;      /* two 64-byte buffers */
DMA1SAD = dst;
decode(src = *(uint8_t **)0x03007080, dst, 0x40);   /* 64 samples */
toggle = 1 - toggle;
IF |= IF;                                     /* acknowledge */
*(uint8_t **)0x03007080 += 0x20;              /* 32 bytes consumed */
DMA1CNT = 0xb6400000;   /* enable | IRQ | FIFO start | 32-bit | repeat | dest fixed */
```

**32 bytes in, 64 samples out** is exactly 4 bits per sample, and the codec
state at `0x03007050` is never reset between calls. So the stream is **flat
ADPCM with no block headers, no packets and no per-block re-initialisation** --
which is why looking for a block structure earlier found nothing. It is
**mono**: one decode call, one FIFO.

| property | value |
|---|---|
| stream base | ROM `0x081473e1` (file offset `0x1473e1`) |
| length | 379584 bytes to the end of ROM |
| block | 32 bytes -> 64 samples, decoded on each FIFO interrupt |
| sample rate | 24564 Hz (TM0 reload `0xfd55`: 16777216 / 683) |
| channels | 1 |
| output | signed 8-bit PCM |
| state | `{int32 predictor, int32 step_index}` at `0x03007050`, persists across blocks |

`tools/gba_video/caimans_trace_audio.py` breaks either side of the decode call
in mGBA and replays each captured block through `caimans_adpcm`, comparing both
the 64 PCM bytes and the resulting codec state. Deep into the stream, where the
signal is loud:

```
300 audio calls, source pointer 0x0815ddc1 .. 0x08160321, deltas [32]
nibble magnitudes exercised: {0: 5058, 1: 4473, 2: 3641, 3: 2557,
                              4: 1518, 5: 874, 6: 752, 7: 327}
PCM mismatches:   0
state mismatches: 0
```

The magnitude histogram is the part that matters. The kernel's two deviations
from standard IMA only fire at high magnitudes -- the extra `diff += step >> 1`
needs `mag == 7`, and the altered index table entries `{2,4,7,12}` need
`mag >= 4`. A capture from the start of the trailer validates cleanly but is
**worthless**, because the opening is near-silent and only reaches magnitude 2;
`--skip-frames` exists to get past it. With 327 magnitude-7 samples in the run
above, both deviations are exercised and both are bit-exact.

### The ROM is two contiguous regions

The audio base settles the layout of the whole cartridge:

| region | range | contents |
|---|---|---|
| player | `0x004f6c .. 0x00bfbc` | the IWRAM image, copied verbatim |
| tables | `0x00c4b0 .. 0x00c768` | index table A, then table B |
| video | `0x00c768 .. 0x1473e1` | 1.23 MB of pictures |
| audio | `0x1473e1 .. 0x1a3ea1` | 379 KiB of flat ADPCM |

This corrects an earlier note here. The 379 KiB "tail" past table A's last
entry is *not* all more video -- it is the last stretch of video followed by
the whole audio stream. Counting picture-start-shaped byte triples gives 1202
in the video region (one per ~1073 bytes) against 2012 in the audio region
(one per ~189), so that pattern is only meaningful on the video side; the
audio's high count is an artefact of how many zero bytes quiet ADPCM contains.

1202 candidate picture starts against table B's final value of **1146** is a
good match once chance hits are allowed for, which is the first real support
for reading table B as a picture count.

**Open, and deliberately not asserted:** the frame rate does not quite close.
Skipping 220 pictures advances the audio pointer by 92640 bytes = 7.54 s,
implying about 29 pictures/second, but 1146 pictures at that rate is 39 s
against only 30.9 s of audio. Either some pictures are decoded without being
displayed, `FUN_03005a00` is entered more than once per displayed frame, or the
stream does not play straight through. Worth settling before writing a demuxer
that has to produce timestamps.

### Inter pictures: macroblock types, MVs, and MC implemented and parsed bit-exact

`tools/gba_video/caimans_inter.py` implements `FUN_03005a00`'s inter branch:
the macroblock-type VLC, `FUN_03005848`'s MV reader (`caimans_mvvlc.py`), and
the four half-pel interpolations, wired to the existing block layer for the
residual. `tools/gba_video/caimans_frame.py:decode_picture` now decodes a
sequence of pictures of either type, carrying width/height and a reference
framebuffer forward exactly as the original does (an inter header carries no
size of its own).

**Macroblock types** -- a 3-bit peek into `0x03001d00` (stride 4: `int16`
value, `int8` length at +2) gives a complete prefix code: `'1'`->type 0,
`'01'`->type 1, `'001'`->type 2, `'000'`->type 3.

| type | meaning |
|---:|---|
| 0 | copy the co-located 16x16 block from the reference frame; no motion, no residual |
| 1 | one 16x16 motion vector (median-of-three predicted), then a residual through the block layer (`intra=False`) |
| 2 | four independent 8x8 motion vectors, then one residual call over the full 16x16 |
| 3 | an intra macroblock inside an inter picture -- no motion, block layer runs `intra=True` |

Types 0 and 3 have no MV, and the original clears both the running "left" MV
register and this macroblock's slot in the "top row" MV cache to zero when it
sees them, so a neighbouring predicted macroblock treats a copy/intra
neighbour as zero motion rather than "no data".

**Motion vectors** are half-pel: integer displacement is `mv >> 1`
(arithmetic), the fractional flag is `mv & 1`. `caimans_mvvlc.py` reconstructs
the per-component VLC the same way the leaf value VLC was cracked --
emulate-then-invert -- and gets 65 codewords covering -32..+32 (33 magnitudes
x 2 signs, minus one for zero's own single-bit code), Kraft sum 0.999512. The
~0.0005 gap is a codeword the encoder apparently never emits, the same shape
as the leaf value VLC's missing -128 -- not chased further.

**Half-pel interpolation** reduces to per-pixel scalar arithmetic once the
SIMD packing is stripped out (verified against the ARM disassembly of all
four routines): full copy, `(a+b+1)>>1` horizontal/vertical, and
`(a+b+c+d+2)>>2` diagonal.

**A bug found and fixed while validating this:** `decode_leaf`'s "does this
level have a codebook" check was unconditional, but it should only apply when
`mode > 0` -- mode 0 never indexes the codebook array regardless of level
(the loop over layers is simply empty), and this was masked on the intra path
by the mode-0 fill shortcut. Inter macroblocks route mode 0 through the
generic codebook-sum code (with zero layers), which reaches levels 4-5 and
was raising `Desync` for a case that isn't actually invalid.

**Validated against real hardware, two ways:**

- **Bit consumption**, across 99 consecutive pictures (5 intra, 94 inter),
  captured by breaking on `FUN_03005a00` in mGBA and recording the bitstream
  position at each picture boundary: **99/99 exact matches**. This validates
  the entire parsing skeleton -- mb-type VLC, MV VLC (both magnitude ladders,
  both components, for both 1-MV and 4-MV macroblocks), and the residual VLC
  -- independent of whether the reconstructed *pixels* are right, since VLC
  codeword length depends only on the bits, never on which predictor was
  used.
- **Pixels**, for the first ~6 pictures of the sequence (one intra keyframe
  plus 5 inter pictures, heavily type-0/type-1 dominated): **byte-identical**
  across all three planes, confirmed by reading the player's own framebuffer
  out of EWRAM at `0x02002000` mid-decode.

**Open, and not resolved this session: a second intra keyframe (picture index
60, ROM `0xd8bc`) decodes with the exact right bit count (1195, matching
hardware) but produces pixels that do not match hardware's framebuffer,
despite the *entire* macroblock-type and block-layer parsing pipeline being
independently proven correct by the 99-picture bit-position match.** This
was chased at the individual-instruction level:

- The first macroblock's mode decode was checked against hardware directly by
  breaking at the ARM instruction that loads the mode byte -- **hardware
  computes mode -1 (skip/fill-zero), identical to the Python decoder.**
- The resulting fill callback call was checked directly -- **hardware calls
  it with fill value 0, identical to the Python decoder** -- and reading
  EWRAM immediately after the callback returns confirms **pixel (0,0) is
  genuinely 0 right after this fill**, matching Python.
- But by the time the *next* picture's decode reads this buffer as its
  reference, pixel (0,0) reads back as **80**, not 0. Something writes to it
  in between that has not been identified.

Two follow-up traces attempting to catch that write gave **inconsistent
results between runs** (one showed the value still 0 after 60 single-stepped
instructions; a separate run showed it already 80 by the second macroblock).
Given the mGBA GDB-stub pitfalls already on record below, this inconsistency
is more likely a tooling reliability limit at single-instruction granularity
than genuine hardware non-determinism, but that has not been confirmed
either. **Do not trust single-instruction-level mGBA traces across separate
script invocations without first ruling out stub flakiness at that
granularity** -- the picture-boundary and macroblock-boundary traces used
everywhere else in this document are coarser and were not observed to have
this problem.

Practical implication: intra-picture pixel correctness is only established
for the *very first* picture of a ROM (where the reference buffer is
irrelevant, since nothing has ever written to it). Later intra keyframes are
unverified and, per the above, at least one is actively wrong. Inter-picture
pixel correctness is established only for the short, low-motion opening
stretch. **Do not claim general pixel-exactness for this decoder** until this
is resolved.

### Two real bugs found and fixed in the inter MV predictor

Picking this back up, the type-2 (four-MV) predictor wiring documented
earlier turned out to be guesswork from the decompile alone, and it was
wrong. It was replaced with the literal addressing pattern recovered by
capturing `FUN_03005848`'s three input addresses and their live values
against real hardware across many consecutive calls (not inferred, captured).
That surfaced two separate bugs:

**1. The median-of-3 formula was simply wrong.** The "obvious" implementation
(`_median3` as originally written) does not compute a median at all for
several input orderings -- `_median3(5, 3, 0)` returned `0` instead of `3`.
It was replaced with a literal transcription of `FUN_03005848`'s comparison
chain:

```python
def _median3(left, top, topright):
    b1 = topright <= top
    if left < top: b1 = not b1
    if b1: return top
    b2 = top < topright
    if left < topright: b2 = not b2
    if b2: return topright
    return left
```

This alone was responsible for the vast majority of the pixel error --
every type-1 and type-2 macroblock's predicted MV was wrong whenever the
three neighbours weren't trivially equal.

**2. The type-2 (four-MV) predictor wiring.** Captured directly from
hardware (break on `FUN_03005848`, log `arr`, the three pointers it derefs,
and their live values, for many consecutive macroblocks):

```
mv_a: reads [CARRY, top(c), top(c+2)]         writes ROLL
mv_b: reads [ROLL,  top(c+1), top(c+2)]        writes CARRY
mv_c: reads [ROLL,  CARRY,   top(c-1)]         writes top(c)
mv_d: reads [ROLL,  CARRY,   top(c) (fresh)]   writes top(c+1)
```

where `c = x/8` is the 8-pixel column of the macroblock's left edge, `CARRY`
is a single persistent (x,y) pair shared with type 1 and carried macroblock
to macroblock (hardware's fixed low address in the MV array), `ROLL` is a
type-2-only scratch pair alive for one macroblock's four sub-block reads
only, and `top(n)` is the per-8px-column cache carried row to row. Argument
*positions* don't carry compass-direction meaning -- what matters is which
three addresses feed which call, and this is that pattern verbatim. `MVCache`
and `InterDecoder._decode_four_mv` in `tools/gba_video/caimans_inter.py` now
implement exactly this.

Confirmed against later, non-trivial macroblocks too (not just the first): a
second hardware capture at macroblocks 50+ pictures deep into the sequence
reproduces the identical predictor-input pattern, so this isn't fitted to the
first few examples.

### Where pixel accuracy stands now

The picture-63 case that exposed both bugs went from **~11,000 wrong bytes
across all three planes to 25**, out of 30720+2048+2048 -- a small,
localized remainder now, not a systemic wiring error. The 25 remaining
mismatches are small in magnitude (mostly off by 1-4, a few larger) and
column-clustered within specific type-2 sub-blocks (one 8-pixel-wide
sub-block's *single column*, not the whole sub-block) rather than spread
across the frame -- a shape that doesn't fit a wiring bug and hasn't been
run down further this session.

**Aggregate across all 21 captured checkpoints (pictures 6-99): 96.88%** of
compared bytes now match (22,842 wrong out of 731,136), up from a much worse
baseline before these fixes. But this aggregate is not uniform: pictures 60-63
are at or near 100%, while some later checkpoints (65+) still show
3,000-8,000 wrong bytes per plane. Given picture 63's own error is now tiny,
the more likely explanation is a **second, separate bug** that these two
fixes didn't touch, rather than simple drift from picture 63's own residual
error compounding through the reference chain -- but this has not been
confirmed either way.

### Caimans 2.2 (Bad Boys 2 trailer): audio codec confirmed identical to Pro

Started this generation cold: no title string in the GBA header (confirmed),
Thumb-only entry (`b 0x080000e0` -> standard devkitARM-style crt0: IRQ/system
stack setup, mode switch to Thumb at `0x08000101`, then three
`memcpy`/`memset`-style section copies driven from a literal pool at
`0x080001b4`). Unlike Pro, **the hot code stays mostly in ROM**: the only
`.iwram`-style copy in the crt0 table is 432 bytes, ROM `0x08001f8c` ->
IWRAM `0x03000000` -- nowhere near Pro's ~28 KB resident image. This ROM's
code should be analysed largely from ROM directly, not by importing an IWRAM
dump.

**The audio codec is the exact same kernel as Pro, not just structurally
similar.** Found by searching the ROM for Pro's own `ff_adpcm_step_table`
bytes -- it's present verbatim at ROM `0x08001ed8` -- then following the one
cross-reference to it, which lands on a function (`0x0800022c`, Thumb) whose
decompile is the identical algorithm: same magnitude ladder (`mag>>3`,
`+step>>2` / `+step>>1` / `+step` bit tests, the same extra `+step>>1` when
`mag==7`), the same index-adjust table `{-1,-1,-1,-1,2,4,7,12}` (confirmed by
reading the literal bytes directly, not assumed), and the same
`[-32768,32767]` predictor clamp. `caimans_adpcm.py` needed **no changes** --
it decodes 2.2's audio bit-exact as-is.

Framing differs from Pro only in block size: **32 samples (16 bytes) per
call**, not Pro's 64/32, output alternating between two fixed IWRAM buffers
(`0x03002908` / `0x030001d0`) via the same DMA1/FIFO scheme (same `0xb640`
`DMA1CNT_H` value, confirmed against this ROM's own literal pool). Validated
with a live hardware capture: 60 consecutive calls, reading the true call
arguments via breakpoints at the callee entry and at the caller's own return
address (not inside the callee -- an early attempt broke mid-function and
produced nonsense all-zero readings) -- **0 PCM mismatches, 0 state
mismatches** against `caimans_adpcm.decode()`. The audio bitstream itself
starts at ROM `0x00707720` (found live, not yet cross-checked against a
container/index structure). This first capture only exercised near-silent
audio, the same trap documented for Pro -- a deeper capture exercising real
signal (particularly nibble magnitude 7, the deviation term) was attempted
but not completed this session; the code-identity argument (literally the
same decompiled function, same tables) is strong evidence on its own, but a
loud-audio hardware capture is the next thing to actually run before
treating this as fully proven the way Pro's audio is.

**Video is unstarted.** The publisher's own tech notes (see "What is
established" above) describe 2.x as 4x4-codebook YUV, which would make it a
genuinely different codec from Pro's recursive/bintree scheme, not a
parameter variant -- don't assume `caimans_blocks.py` transfers. A literal
search for the VRAM base address `0x06000000` found 175 hits in the ROM,
too many to be a useful lead by itself (most are surely coincidental 4-byte
matches inside unrelated code/data). The next step is the same one that
cracked Pro's video layer: find the picture-decode entry point by tracing
forward from the main loop (the init function at `0x08000e09`, called via
`0x08001a6c` from the crt0 tail, is the first plausible candidate -- it
touches what looks like `DISPCNT` at `0x04000000`) rather than pattern-matching
constants.

### Caimans 2.2: the container and the shape of the video codec

Picking back up: the video stream location and record framing are now
known, and the texture-block format has a first concrete read on it. None
of this is validated against hardware yet (no mGBA capture of video, unlike
the audio work above) -- it is a static-analysis reading of the decompile,
one level less certain than everything with a hardware check mark.

**The stream cursors live in a small state block.** `crt0` copies 7 words
from ROM `0x0800213c` to IWRAM `0x0300502c` (see the crt0 table earlier in
this doc). Reading those words directly:

| word | IWRAM addr | ROM init value | role |
|---:|---|---|---|
| 0 | `0x0300502c` | `0x08707720` | audio stream cursor -- confirmed: this is the exact address the live audio capture above found as the *first* audio call's `src` |
| 4 | `0x03005044` | `0x08002710` | video stream cursor |
| 6 | `0x03005048`? | -- | (struct is 7 words, `0x0300502c..0x03005048`) |

Words 4-5 (`0x03005030`/`0x03005034`) start at zero and are almost certainly
codebook-table pointers set up dynamically from inside the video stream
itself (see below) -- `FUN_08000418`'s pixel-reconstruction code reads
through them.

**Video records.** The function at `0x08000e09` (the app's init/main
routine -- see the crt0 tail) contains a record loop reading from the video
cursor: each record is at least 12 bytes, with a 24-bit big-endian length at
offset+1..+3 and a type byte at offset+11 (`0x11` selects one dispatch path,
anything else the other). Both paths call `FUN_08000418(state, record_ptr,
length, table, 240, 104, 16, ...)` -- `240` is almost certainly the screen
width in pixels; the non-`0x11` path additionally calls
`FUN_08001a78(..., 0x68, ...)` afterward, a second processing step not yet
identified (a blit/composite step is the obvious guess).

**`FUN_08000418` is a tagged sub-chunk parser**, not a single monolithic
per-frame decoder: it reads a 16-bit tag + 16-bit length from the record
body and dispatches per tag. Two tag values seen so far: `0x2300` and
`0x3000`.

**The pixel format is packed RGB555, not an 8bpp palette like Pro.** Every
reconstructed pixel is built as
`table[i+dr] | table[i+dg]<<10 | table[i+db]<<5` -- a 5-5-5 packed
value, meaning **2.2 very likely renders in GBA Mode 3** (direct 16bpp
framebuffer), a completely different display mode from Pro's palette-indexed
Mode 4. Do not assume the two share a framebuffer layout.

**The texture block format looks like real YCoCg, table-driven.** Six bytes
per block: four 8-bit indices (`idx0..idx3`, one per sub-position) and two
*signed* 8-bit deltas (`d1`, `d2`), shared across the whole block. Per index,
three lookups build one packed pixel:

```c
dr =  2*(int8_t)d2;
dg =  2*(int8_t)d1;
db = -(int8_t)d2 - (((int8_t)d1 + 1) >> 1);
pixel = table[idx+dr] | table[idx+dg]<<10 | table[idx+db]<<5;
```

`dr`, `dg`, `db` are **exactly** the classic YCoCg-R inverse-transform
constants (`2*Co`, `2*Cg`, `-Co-((Cg+1)>>1)`, up to a relabelling) --
`d1`/`d2` are very plausibly a shared chroma pair for the block, and `table`
is a per-something (frame? codebook slot?) lookup indexed by `luma_index +
chroma_offset`, replacing runtime YCoCg->RGB555 math with a precomputed LUT.
This lines up with the publisher's own description of 2.x as "4x4-codebook
YUV" far better than a coincidence would. Two structurally-identical branches
of `FUN_08000418` use different table-pointer pairs (`0x03005030`/`34` in
one, an equivalent pair in the other) -- almost certainly a two-tap
horizontal or vertical duplication (each 8-bit index expands to 2 output
pixels in the snippet actually read), which is what a "4x4" block built from
4 indices would need to reach 16 output pixels.

**None of this has been checked against real pixels or even a single decoded
frame.** No hardware capture of the video path has been done yet (audio
was captured and validated; video was not, this session ran out of time
before getting there). Treat the pixel-reconstruction formula above as a
strong, concrete hypothesis worth testing next, not an established fact the
way everything with a "validated against hardware" mark in this document is.

### Caimans 2.2: the core pixel formula is now hardware-validated

Continuing from the container/format hypothesis above: **the display mode
guess was confirmed live** (`DISPCNT = 0x403`, mode 3, BG2 enabled -- direct
16bpp framebuffer, exactly as predicted from the packed-RGB555 pixel
construction seen in the decompile). A VRAM dump taken a few sub-chunks into
the very first frame renders as a clean, correct MPAA-style green
approval card with `www.caimans.net/gbavideo` watermark text -- proof the
container/record framing understanding is on the right track, since mGBA's
own (correct) decode produces exactly what the earlier structural reading
predicted.

**The per-pixel reconstruction formula is now proven bit-exact against real
hardware**, not just plausible from the decompile. Correction to the earlier
revision of this doc: the three RGB channels of one output pixel are **not**
built from three different table taps -- one whole pixel comes entirely from
one table, using all three lookups against *that* table. The two-table split
is instead **per output pixel of a pair**: each 6-byte source record (4
index bytes + 2 signed delta bytes) produces **two** adjacent output pixels,
one from each of two persistent table pointers (`0x03005030` = table A,
`0x03005034` = table B, both IWRAM, set up per-keyframe -- values seen this
session: `0x03004ea8` and `0x03002768`).

```c
int8_t d1 = ..., d2 = ...;      // the record's two shared delta bytes
int dr =  2*d2;
int dg = -d2 - ((d1 + 1) >> 1);
int db =  2*d1;
uint16_t pixel_from(uint8_t *table, uint8_t idx) {
    return table[idx+dr] | table[idx+dg]<<5 | table[idx+db]<<10;   // R | G<<5 | B<<10
}
// for each of the 4 index bytes idx0..idx3 in the record:
//   even output pixel = pixel_from(table_A, idxN)
//   odd  output pixel = pixel_from(table_B, idxN)
```

(The bit positions were mis-stated in the previous revision of this section
-- confirmed correct by disassembly of the actual `strh`/shift instructions,
not just the decompile's variable names, which don't reflect field order.)

**Validated two ways, live, in the same capture**: broke at the instruction
writing the first pixel of a cache cell (`0x0800072a`), captured that cell's
base address, then broke again on the *next* cell to guarantee the previous
one had fully finished writing, and read back both the raw source bytes the
cell stored (indices `{0x75,0x75,0x75,0x75}`, deltas `{0xe3,0xc5}` = signed
`{-29,-59}`) and the two pixels it produced (`0x2300`, `0x1f00`). Both table
dumps were captured at the same instant. Feeding the recovered formula the
exact same bytes in Python reproduces **`0x2300` and `0x1f00` exactly** --
this is a real hardware check, the same bar as everything else validated in
this document, not a plausibility argument.

This 6-bytes-in-4-cells-out (8-out-with-the-two-table-tap) shape plus the
byte-for-byte YCoCg-R-shaped delta arithmetic is what "4x4-codebook YUV"
almost certainly refers to.

**What is still open, and is the actual blocker to a full frame:** the cells
this sub-chunk writes go into an **intermediate cache** in IWRAM (this
capture's cell was at `0x03000230`), not directly into VRAM -- consecutive
cells are `0x24` = 36 bytes apart (16 bytes of pixel pairs + 6 bytes of the
original source data stored back, presumably for reuse/skip detection on a
later frame, + padding). How this linear cache array maps onto the 240x160
screen grid, and what later step (`FUN_08001a78`, called only on the
non-keyframe record path, or a different sub-chunk tag) blits it to the
actual VRAM destination the top-level record handler passed in (`0x06003480`
was seen as a destination for later records) has **not** been traced yet.
That mapping is the one piece separating this from a working frame decoder.

Sub-chunk tags identified inside `FUN_08000418` so far: `0x2200` (the one
decoded above -- driven through a helper `FUN_08001a80(len,6)` that just
computes `len/6`, i.e. a record count), `0x2300`, `0x3000`. Only `0x2200`'s
body has been read in this detail; the other two are unexamined.

### Caimans 2.2: the tag-0x3100 raster pass decodes PIXEL-EXACT

Resolved. `caimans22_frame.decode_raster_3100` now reproduces hardware's
framebuffer **byte for byte** on record 1 and on records 2, 3, 5 and 8 --
`0 differing bytes` out of 76800 in every case, measured by
`caimans_trace_video22.py`.

**This overturns the previous section's conclusion.** An earlier blit-set
diff reported only 2 of 57 cells overlapping and concluded the scan model was
"structurally wrong", with a leading hypothesis that cells were 2 rows tall
rather than 4. Both the conclusion and the hypothesis were **wrong**. The
decompile's reading -- 4-row cells, raster order, `row += 4` -- was correct
all along. Two harness bugs produced the misleading evidence:

**Bug 1 (the big one): the decoder was fed the wrong sub-chunk.** A record is
a chain of sub-chunks, each `{uint16 tag, uint16 total_len}` followed by
`total_len - 4` data bytes. For record 1 the chain is:

```
0x080039f4  tag=0x2100  len=588   <- codebook build
0x08003c40  tag=0x2300  len=36    <- codebook build
0x08003c64  tag=0x3100  len=318   <- the raster pass  (314 data bytes)
```

The harness was passing the raster decoder a pointer to the **first**
sub-chunk (the 0x2100 codebook data) together with the **record-wide**
remaining count (942) instead of the raster chunk's own 314. So it parsed
codebook bytes as raster bytes and then ran ~3x past the end, inventing
hundreds of bogus cells -- which is exactly the "402 cells vs hardware's 57"
and the irregular column order that looked like a broken scan. The fix is to
walk the sub-chunk chain and hand the decoder only the raster chunk's data
and its own length.

**Bug 2: the cell caches were sampled too early.** They were read at the
record header, before this record's 0x2100/0x2300 codebook sub-chunks had
run, so the decode used the *previous* record's colours. They must be sampled
after those chunks execute -- the harness now samples at the first blit,
where the caches are final and nothing has been drawn yet.

With both fixed, everything lines up exactly:

| check | result |
|---|---|
| blit sequence (kind + destination), record 1 | **57/57 identical** |
| cell indices passed to each blit | **57/57 identical** |
| final framebuffer, records 1/2/3/5/8 | **0 differing bytes each** |

**Both blit primitives are independently confirmed**, not just confirmed in
aggregate:

- `blit_simple` (IWRAM `0x03000114`): rows 0/2 verbatim, rows 1/3 with pixel
  pairs swapped (`ror #16`).
- `blit_complex` (IWRAM `0x0300015c`): `row0 = {A[0],A[3],B[0],B[3]}`,
  `row1 = {A[5],A[6],B[5],B[6]}`. Verified on a *discriminating* case (A != B,
  non-uniform pixels) for both the top-half and bottom-half calls. The
  previously-flagged worry that `FUN_08001a7c` might be a different routine
  is settled: **both halves call the same routine** at `0x0300015c`, the
  second simply at the `row + 2` destination.

A separate control run replaying hardware's own captured cell bytes through
these two primitives also reproduced the framebuffer with 0 differing bytes,
which isolates the primitives from the bitstream parsing.

**Methodological note worth keeping.** Two intermediate measurements during
this work (9.21% and 0.74% mismatch) were *harness artifacts*, not decoder
error, and both looked like plausible "almost there" residuals. The 0.74% one
in particular survived several rounds of hunting for a pixel-formula bug that
did not exist. What settled it was building one single-session comparison of
four buffers -- seed, decoder output, replay-from-captured-cells, and hardware
final -- rather than comparing artifacts produced by separate mGBA runs. When
a residual resists explanation, suspect the measurement before the decoder.

### Caimans 2.2: what remains

The complete observed 2.2 video stream now decodes from cold ROM. Implemented:

1. **Codebooks.** `decode_codebook_chunk` implements
   all four cache-building tags. `0x2000`/`0x2200` are dense six-byte streams;
   `0x2100`/`0x2300` use little-endian 32-bit, MSB-first update masks. The
   0x20xx pair targets the complex cache and materialises only taps 0/3/5/6;
   the 0x22xx pair targets the simple cache and materialises all eight pixels.
   Cache comparisons are byte-exact for the record-0 dense chunks and for
   sparse records 1, 2, 3, 5 and 8. `build_color_tables` also reproduces
   `FUN_08000324`: two 512-byte signed-index tables covering -128..383, with
   quantisation thresholds 2 and 5 respectively. Both tables compare with
   **0 differing bytes** against live IWRAM. No live cache or colour-table
   input is needed now.
2. **All observed raster variants.** `0x3000/0x8000` use one selector bit per
   cell with no skips; `0x3100/0x8100` are skip-capable; `0x3200/0x8200` are
   unmasked simple-index streams. The sample contains 232 `0x3000`, 2105
   `0x3100`, and 22 `0x3200` chunks (the 0x8xxx aliases are implemented but
   do not occur in this ROM).
3. **Cold record driver.** `caimans22_decode.py` walks records from ROM offset
   `0x2710`, applies persistent codebook updates, and maintains the Mode 3
   framebuffer. It decodes all **2359 video records** before stopping cleanly
   at the audio stream at ROM offset `0x707720`.
4. **Hardware validation.** Cold output differs by 0 bytes after records
   0, 1, 2, 3, 5, 8, 26, 86 and 87. This covers the initial keyframe, delta
   frames, the `0x3200` simple-only path, and a later keyframe/staging-copy
   transition. Record 0 itself is now pixel-exact, overturning the previous
   “not validated” status.

### Caimans 2.2: timing and synchronized audio are resolved

The player sets up two independent cascaded timer pairs:

- **Audio:** Timer 0's reload is computed as
  `-(16777216 / 0x2910)`, where `0x2910 = 10512` is passed as a literal to
  the divider. This clocks the direct-sound FIFO at **10512 Hz**. Timer 1 is
  cascaded with reload `0xffe0`, so it interrupts after 32 Timer-0 overflows,
  exactly matching each decoder call's 32 output samples.
- **Video:** Timer 2 uses reload `0xf000` and prescaler setting 2 = /256.
  It therefore overflows at `16777216 / 256 / 4096 = 16 Hz`. Timer 3 is
  cascaded from Timer 2, and the main loop waits for its count before decoding
  direct records. The video rate is therefore exactly **16 fps**, not an
  estimate from total duration.

The four-record lead visible in `while (timer3 < record_index - 4)` is decode
prebuffering, not a different presentation rate. Live cross-checks agree with
the timer math: at record 16 Timer 3 is 12 and the audio cursor is 3936 bytes
past its base; at record 64 they are 60 and 19696 bytes; at record 256 they
are 252 and 82768 bytes. These are the expected 16-byte-block-rounded audio
positions at 10512 Hz and 16 fps.

Audio framing is completely flat:

| property | value |
|---|---|
| ROM offset | `0x707720` |
| channels | mono |
| coding | Caimans modified IMA ADPCM |
| block | 16 encoded bytes -> 32 signed 8-bit PCM samples |
| initial state | predictor 0, step index 0 |
| state lifetime | carried continuously across the stream |
| sample rate | 10512 Hz |

`caimans22_audio.py` decodes this stream and writes an 8-bit mono WAV. Since
`10512 / 16 = 657` exactly, synchronization needs no fractional accumulator:
every video frame spans exactly **657 audio samples**. The 2359-frame stream
is 147.4375 seconds and therefore uses 1,549,863 samples. The ROM tail contains
4,377 additional decoded samples (0.41638 s); the synchronized extractor trims
those trailing samples rather than treating ROM EOF as the presentation end.

The kernel itself was already validated live with 0 PCM/state mismatches; the
framing/timing work above turns that kernel into a complete synchronized audio
decoder. The only large remaining task is packaging the proven prototype as
an FFmpeg demuxer/decoder.

## Useful commands

```sh
# Fetch and unpack the two baseline samples.
mkdir -p build_caimans/roms
curl -L --fail -o build_caimans/caimans_badboys2_hi.zip \
  https://www.caimans.net/gbavideo/caimans_badboys2_hi.zip
curl -L --fail -o build_caimans/caimans_pro_pooh_hq.zip \
  https://www.caimans.net/gbavideo/caimans_pro_pooh_hq.zip
unzip -jo build_caimans/caimans_badboys2_hi.zip -d build_caimans/roms
unzip -jo build_caimans/caimans_pro_pooh_hq.zip -d build_caimans/roms

# Start mGBA paused with its GDB remote stub.
/Applications/mGBA.app/Contents/MacOS/mGBA -g \
  build_caimans/roms/caimans_pro_pooh_hq.gba
```

`tools/gba_video/gdbrsp.py` is the small client already used for the VX work.
Set an execution breakpoint at `0x03000000`, continue from reset, and dump
registers/IWRAM after the breakpoint. mGBA reported PC `0x03000000` and CPSR
`0x20000092` at that waypoint.

## Tooling pitfalls hit this session (read before repeating this work)

- **mGBA's GDB stub resets the core on every new client connection.** Each
  fresh `RSP()` socket connect causes mGBA to reboot the ROM from power-on
  and re-run to whatever breakpoints are still installed (breakpoints
  persist server-side across disconnects; register/PC state does not — a
  reconnect is not a resume). Do all stepping/dumping for one investigation
  inside a single unbroken connection/script; a second script attaching
  later starts over from reset, not where the first one left off. This
  invalidated one exploratory script this session (an EWRAM dump taken from
  what was assumed to be a stepped-forward state turned out to be captured
  at the very first `0x08000218` breakpoint instead).
- **`Z2`/write watchpoints are accepted (`OK`) but never fire** on this
  mGBA build (0.10.5). Tested with a 2-byte watch and later a full
  96 KiB VRAM-range watch, each left running 40–90s of wall time against a
  ROM that must touch VRAM well within that window; neither ever stopped.
  Don't rely on watchpoints here — use execution breakpoints (`Z0`, which do
  work, confirmed repeatedly) or single-stepping instead.
- **The resident IWRAM code is ARM, not Thumb — decode it as ARM.** An
  earlier revision of this document blamed a garbage disassembly on
  capstone accepting Thumb-2 encodings the ARM7TDMI lacks. That diagnosis
  was **wrong** and has been removed. The real cause was simply decoding ARM
  code in Thumb mode: the ROM entry at `0x08000219` is Thumb (odd `BX`
  target), but the IWRAM player it transfers to is ARM. Decoded as ARM,
  `0x03004a98` is an unambiguous ARM function prologue
  (`stmdb sp!,{r4-r10,lr}`) and the whole region reads cleanly. Capstone
  itself was never the problem.
- **No `DISPCNT`/DMA/VRAM/palette base address appears as a raw 32-bit
  literal anywhere in the 1.7 MB Pro ROM or the full 32 KiB IWRAM.** A
  4-byte-aligned word scan for the standard MMIO constants came back empty
  in both. Three apparent `0x04000000` hits in a 256 KiB EWRAM dump did not
  hold up — the surrounding bytes are a smoothly incrementing 16-bit ramp,
  so the match is almost certainly coincidental (three zero bytes followed
  by a table entry that happens to equal `0x04`), not a real reference.
  Don't treat that as a lead. Hardware register access here is reached
  through literal-pool pointers loaded via PC-relative `ldr` (the idiom
  used throughout this player — see the audio decoder below), not via
  inline immediates, so a plain constant scan will not find it.

## Recommended next work

The **live frontier is the Caimans 2.2 video residual** (see "the 0x3100
skip-capable raster pass" above): the decoder produces a real image but
7073/76800 VRAM bytes (9.21%) still differ from hardware, and the diagnostic
that would localise them -- a blit-call-sequence diff against hardware's true
order -- was cut off by the session rate limit before it produced any output.
That is the single highest-value next action; everything below it is either
Pro-side cleanup or downstream of 2.2 reaching pixel-exactness.

Work statically in Ghidra from here -- the ROM<->IWRAM mapping above means no
emulator is needed to read code. When something needs settling against the
real player, capture *values*, not just bit positions, the way the MV
predictor bug was found: bit-position matching alone did not catch either of
the two bugs above, since VLC codeword length never depends on predictor
values.

1. **Re-derive the 2.2 raster loop from a hardware measurement, NOT the
   decompile.** The blit-sequence diff (see the "0x3100 skip-capable raster
   pass" section) has already established that `decode_raster_3100`'s walk
   is structurally wrong -- hardware and mine share only 2/57 cells on the
   same record, hardware emits only complex blits (never simple) in a
   compact 30-row band, and hardware's cell-top rows are 2 rows apart in
   places, which mine's `row += 4` step cannot produce. The next capture
   that would actually resolve it: on every blit hit, also read the
   bitstream byte cursor and the mask-word bit position (the raster loop's
   bit-reader state lives somewhere in IWRAM -- find it by watching what
   `FUN_08000418` at `0x080004d6` writes on the way into the loop), so the
   true per-cell byte consumption and mask-bit consumption are *measured*.
   Then rewrite `decode_raster_3100` from that measurement.
   `tools/gba_video/caimans_diff_blits.py` is the harness to extend.
2. **Find the second Pro pixel bug** (see "Where pixel accuracy stands now").
   Start from a checkpoint that's still bad (e.g. picture 65 or 68) and
   bisect the same way picture 63 was localized: find the first mismatching
   picture, then the first mismatching macroblock and its type, then compare
   its actual reads (MV predictors, or block-layer mode/value) against a
   targeted hardware capture. The `mv-call skip count` technique used here
   (count calls needed to reach a specific macroblock in Python, then use
   that exact count of `FUN_03005848` breakpoint hits in GDB) is much faster
   than tagging every call with its macroblock coordinates.
3. **Chase the remaining 25-mismatch shape in Pro picture 63** if time allows
   -- the fact that it's a single *column* within an 8x8 sub-block rather than
   the whole sub-block suggests an off-by-one somewhere specific (a half-pel
   edge condition, or a residual leaf boundary), not a wholesale wiring
   error, and might be a quick, separate fix once found.
4. **Finish the Caimans container** (Pro-side, still partly open): how a
   picture's length is known, and whether anything indexes the audio.
   Tracing the ROM Thumb code that builds the descriptor struct passed to
   `0x03006af0` would settle it. (2.2's container -- the 7-word cursor
   struct at `0x0300502c`, 24-bit record length, tagged sub-chunks -- is
   already worked out; see the 2.2 sections above.)
5. **2.2 loud-audio capture** (the one remaining 2.2 gap before that kernel
   is fully proven): the audio kernel is byte-identical to Pro's and validated
   0-mismatch, but only on near-silent audio -- the loud/magnitude-7 case was
   never captured. Same `--skip-frames` trick Pro needed.
6. **Then** the FFmpeg port, following the integration plan below -- only
   after both Pro and 2.2 reach pixel-exactness. 2.2 is *closer than it's
   ever been* (9.21% delta, real image) but is **not** there yet.
7. Keep version 2.2 and Pro as separate targets -- they are genuinely
   different codecs (Pro: recursive bintree + H.263-style MC, 8bpp; 2.2:
   4x4 codebook + YCoCg-R delta, RGB555 Mode 3). Pro intra is pixel-exact;
   2.2 video is at the 9.21% delta described above.

## FFmpeg Caimans Pro integration (completed)

`ff_caimanspro_demuxer` + `ff_caimanspro_decoder` decode the Pooh HQ ROM end
to end:

```sh
ffmpeg -i build_caimans/roms/caimans_pro_pooh_hq.gba -fps_mode passthrough out.mp4
# 1068 frames, 240x128, yuv410p
```

Every one of those 1,068 pictures is byte-identical to `caimans_frame.py` /
`caimans_inter.py`, which are themselves validated 0-mismatch against mGBA.
Both intra and inter pictures are covered.

What the port needed beyond the earlier syntax skeleton:

- **Two tables the ROM does not contain.** The resident image the demuxer
  slices out of the ROM (`0x4f6c`, `0x7050` bytes) carries every VLC and
  codebook table, but the player *builds* the leaf-geometry pair at
  `0x030000b4`/`0x030000bc` and loads the source-format table at
  `0x030070b4` separately. Both are now static const tables in the decoder;
  the earlier code read them out of the ROM window and got garbage.
- **The inter value VLC had one tier's value and length tables swapped**
  (`0x03000940` vs `0x030008a0`, the `v >> 14` tier). This is what desynced
  every non-trivial inter picture.
- **Mode 0 on the inter path is not a skip**: it still adds the DC term to
  the prediction. Only levels 4 and 5 make it a no-op, and only because
  their raw leaf sizes are zero.
- **The unaligned 8-byte motion-copy typo** (`{0,1,2,3,4,5,5,7}`) keys off
  the *row's* alignment, not the alignment of the byte being copied.
- **MV cache clearing** for macroblock types 0 and 3 cleared only the x
  component of each `top` slot.
- One picture per packet is wrong: a chunk holds many pictures with no
  length field, so the decoder is a `FF_CODEC_CAP_SUBFRAME` codec that
  reports what it consumed.

### The picture advance rule (recovered statically)

A picture's successor starts at

    4 * ceil((bits_consumed + 24) / 32)

bytes past its own start. That is a 32-bit-word bit reader that keeps at
least 24 bits -- one maximum-length codeword -- buffered, so a picture leaves
the stream past every word it touched plus that lookahead. Fitted over every
picture boundary in the ROM's unobfuscated chunks (109 samples, exact; the
constant is only ambiguous between 24 and 25), and it lands each chunk
exactly on its seek-table end.

This replaces the earlier "0 or 4 bytes of padding" observation with a closed
form, and removes the need for the emulator-captured pointer list.

### Container notes

- The seek table at `0xc4b0` (87 x uint32, relative to `0xc768`) delimits
  86 *chunks*, not pictures; the table at `0xc610` is the cumulative picture
  *number* at each chunk start, not a picture count -- some pictures are held
  for several frame times, so 86 chunks yield 1,065 pictures across 1,146
  frame times. The chunks are pure video: the walk above consumes every one
  of them exactly to its end byte.
- The seek table's last entry is **not** the end of the stream. Three more
  pictures follow it (`0x145168`, `0x14626c`, `0x146e40`), ending exactly at
  the terminal record at `0x147354` that hardware also refuses. The demuxer
  therefore hands the rest of the ROM over as a final packet and lets the
  decoder walk it; decoding stops on the terminal record, which costs one
  "Decoding error" line at EOF and yields the full 1,068.
- PTS comes from the `0xc610` table (chunk granularity) with the
  `0x1555 * 256 / 16777216` time base. Nothing recovered so far says which
  pictures inside a chunk are held for extra frame times, so the decoder
  numbers a chunk's pictures densely from the chunk's timestamp and resyncs
  at the next chunk. That reproduces the player's 95.7 s duration.

### Pro audio (settled, and the rate correction)

The flat ADPCM stream starts at ROM `0x1473e1` -- immediately after the video's
terminal record -- and runs 379,584 bytes to the end of the ROM. Mono, no
headers, codec state never reset, output is the predictor's high byte.
`AV_CODEC_ID_CAIMANS22_AUDIO` decodes it unchanged: the Pro and 2.2 kernels
are byte-identical, so only the rate differs. FFmpeg's output is
sample-for-sample identical to `caimans_adpcm.py` over all 759,168 samples.

**The sample rate is 7884.03 Hz = 16777216 / 2128, not the 24564 Hz an
earlier note recorded.** Two independent measurements agree:

- TM0's reload is `0xf7b0`, i.e. a period of 2128 cycles at prescaler 1.
  Recovered without any literal in the ROM by sampling the *live* TM0 counter
  at 2,500 breakpoint hits and taking the minimum (63408 = `0xf7b0`); the
  observed maximum, 65534, confirms the wrap.
- The audio cursor at IWRAM `0x03007080` advances 377,088 bytes over 1,148
  presentation ticks, i.e. 328.47 bytes/tick x 2 samples x 12.0007 Hz =
  7883.9 Hz.

That closes the contradiction the earlier note flagged: at 7884 Hz the audio
the player consumes in one pass (377,344 bytes = 754,688 samples = 95.72 s)
matches the video's 1,150 ticks at 12.0007 Hz = 95.83 s. The last 2,240 bytes
of the stream are never reached in a pass; the demuxer emits them anyway, so
its audio stream is 96.29 s against 95.74 s of video.

The full-pass capture also independently reconfirms the video side: 1,069
calls to `FUN_03005a00`, the last being the terminal record at `0x147354`,
i.e. exactly the 1,068 pictures this demuxer produces.

Audio and video are two separate flat runs with no interleaving of their own,
so the demuxer interleaves them by comparing the next packet of each in a
common `1/16777216 s` unit, emitting audio in 512-byte (1024-sample) packets.

### Still open on the Pro side

- The demuxer's table offsets -- including the audio base -- are constants
  validated by its probe against the one available Pro sample; a second Pro
  ROM would show whether they are a format or a build artifact.
- Nothing recovered indexes the audio, so a seek would desync it (the ADPCM
  state is stream-global). The demuxer exposes no seeking.

## Scope boundary

The current FFmpeg tree supports all five known retail GBA Video lineages:
ADS, Hydrogen (including its LZMA prototype revision), VXGB, VX++, and FVMV.
Caimans and METEO/Avi2GBA are separate aftermarket/commercial GBA video
families and should not be folded into the retail GBA Video demuxers.

## Integration plan (once the bitstream is understood)

Follow the FVMV precedent (`libavformat/fvmv.c` + `libavcodec/fvmvdec.c`),
not the shared `libavformat/gbavideo.c` used by the five retail lineages —
the scope boundary above rules out folding Caimans into that file.

1. **RE stage** (`tools/gba_video/`, Python, no FFmpeg changes): a
   `caimans_dis.py`/`caimans_sim.py` pair that locates stream tables and
   reproduces frame decode against mGBA-captured reference framebuffers,
   mirroring `vx_dis.py`/`vx_sim.py` and `vx_reconstruct.py`'s validate-then-
   port structure. Land only after byte-exact match against real hardware
   output, same bar as the other lineages.
2. **Doc**: keep `doc/caimans_handoff.md` growing into the permanent format
   used by `doc/gba_video_fvmv.md` — magic/probe bytes, stream header
   layout, record layout, retail sample inventory table.
3. **Demuxer** (`libavformat/caimans.c`): probe function scanning for
   whatever fixed byte(s) plays the role of `p->buf[0xb2] != 0x96` in
   `fvmv_probe`, `read_header` parsing the stream table into an `AVStream`,
   `read_packet` slicing one record per call. Register in
   `libavformat/allformats.c` + `libavformat/Makefile`.
4. **Decoder** (`libavcodec/caimansdec.c`): the two generations are now more
   than hypotheses — Pro intra is pixel-exact (recursive bintree + H.263-style
   MC, 8bpp), and 2.2 is a real working decode at 9.21% delta (4x4 codebook +
   YCoCg-R delta, RGB555 Mode 3). They are genuinely different codecs, so
   expect two decoders or one decoder gated on a version field, not one shared
   code path. Register in `libavcodec/allcodecs.c` + `libavcodec/Makefile`.
5. **GUI listing**: add the family to the encoder GUI's supported-decoder
   list, same as `d78a14d24a` did for the other five.

Do not start step 3 until step 1 has validated frame output against captured
hardware reference frames — every prior lineage in this repo was ported only
after a Python reference decoder matched real output exactly. Pro intra has
cleared that bar; 2.2 has not (9.21% delta, residual unlocalised — see the
"0x3100 skip-capable raster pass" section and next-work item 1).

## FFmpeg Caimans 2.2 integration (completed)

The stale integration plan above has now been superseded for Caimans 2.2.
The cold-ROM Python decoder matches hardware framebuffer captures byte for
byte, and the native FFmpeg implementation is registered as the `caimans22`
demuxer/video decoder plus the `caimans22_audio` decoder.

The demuxer exposes 2359 BGR555LE frames (the GBA's own order: red in the low
five bits; they were labelled RGB555LE until the first colour picture came out with
red and blue swapped) at exactly 16 fps and synchronized
mono unsigned 8-bit audio at 10512 Hz (657 samples per frame). It trims the
flat encoded audio tail to 1,549,863 samples, exactly the video duration.
Native FFmpeg output was compared against the independent Python decoder at
frames 0, 1, 2, 3, 5, 8, 26, 86, 87, and 2358; every raw-frame MD5 matched.
The MD5 of the entire decoded, synchronized audio stream also matched
(`e71ca19cb56bef8155fcdf8db10a5c9b`).

## Caimans 2.2 encoder (completed)
`libavcodec/caimans22enc.c` (video and audio) and `libavformat/caimans22enc.c` (the
cartridge muxer) write a clip into the sample cartridge in place of its movie. The
design, in short: the player and its two stream addresses (0x2710 video, 0x707720
audio) are the ROM's, so the 2359 records keep their count and their place; the clip's
records come first, empty delta records (294 bytes, nothing redrawn) hold the last
picture for the rest, and the bytes left over are zero padding at the end of every
record's last chunk (the retail records already pad a chunk to an even length). The
video is vector quantisation chosen on distortion + lambda * bits against the decoder's
own frame buffer; the audio is the player's IMA ADPCM with a nearest-sample search.
Checked on the real player: `tools/gba_video/mgba_vram_match.py` plays a patched
cartridge in mGBA and its VRAM matched the decoder's frames exactly (frames 97, 192,
314, 465 of an 85 s clip, and the held last picture at 95 s and 105 s). That check
also showed the demuxer's pixel format was mislabelled: the words are the GBA's
BGR555 (red in the low five bits), not RGB555, so decoded colours had red and blue
swapped until this was fixed.

## Pro container capture utility

`tools/gba_video/caimans_pro_index.py` captures the arguments of the Pro
player's picture-entry routine (`0x03005a00`) from mGBA. At each call, `r1`
is the authoritative ROM pointer to the picture and `r3` is the player's
picture counter; adjacent captured `r1` values define exact packet boundaries
without heuristically scanning for start-code-shaped bytes.

A reproducible 100-call capture starts at `0x00c778` and ends at `0x017ddc`.
It also establishes a timing caveat that blocks native Pro demuxing for now:
the calls are not numbered contiguously (`r3` reaches 125 by the 100th call).
Thus the player can advance its presentation counter between picture decode
calls. Do not map one decode call to one timestamp or derive a frame rate from
this counter until the top-level scheduling loop is recovered.

`--skip-calls` permits captures in short, reproducible chunks, avoiding long
mGBA GDB-stub runs. Concatenating the first two 100-call captures and using
the next captured pointer as each packet end was checked through 199 bounded
packets: every Python picture decode completed without an overread. This
includes the scheduling discontinuity after call 60 (`r3` changes from 60 to
80), so it is evidence for the packet boundaries, not merely the easy opening
sequence. The final packet of a partial capture is intentionally not treated
as bounded until the following chunk supplies its endpoint.

`tools/gba_video/caimans_pro_validate.py` validates a contiguous sequence at
a stable boundary: on entry to picture N+1, descriptor word `+0x28` points to
the completed output of picture N. Its first 99-picture run replaces the old
ad-hoc framebuffer checkpoints with reproducible results: calls 0–62 are
pixel-exact; call 63 has 25 luma-only differences; call 64 has 35 luma-only
differences; calls 65–80 expose the known larger luma divergence; and later
keyframes reset the error to small isolated regions. The first 25-byte error
is four type-2 luma macroblocks, not a frame-edge condition, ruling out the
simple high/low motion-vector clamp hypothesis.

The validator was extended one level deeper for the first affected block:
breaking at `FUN_03004cd4` before its residual decode and reading the pending
16x16 destination shows four mismatches already present in the player's
motion-compensated prediction. The residual bitstream is therefore not the
cause of that first four-pixel subset. The affected pixels lie in the
lower-left 8x8 vector of the type-2 macroblock at `(128,32)`; the remaining
question is which reference-buffer state the player selects for that vector,
not an image-edge clamp or a residual-VLC length error.

**Resolved (picture 63/64).** `FUN_030041b8`, the player's unaligned 8x8
copy primitive, contains a literal byte-load typo: its second packed word
loads source byte `+5` twice and never loads `+6`. Thus an unaligned copy
writes `{0,1,2,3,4,5,5,7}`. `mc_full` now emulates this hardware behavior for
unaligned 8x8 copies only; 16x16 and aligned copies remain ordinary copies.
This removes every mismatch through call 64 (65 consecutive decoded pictures
are pixel-exact). The next independent divergence starts at call 65.

**Resolved (call 65).** A type-2 macroblock on the top row has no valid
top-neighbour row. For its second vector, the player aliases all three median
predictor pointers to the first vector's ROLL slot. `InterDecoder` now uses
that special case only when `y == 0`; ordinary rows retain the independently
captured top-cache wiring. This extends the byte-exact contiguous run through
call 86. The next mismatch is a V-plane-only 8x8 horizontal-half-pel region
at call 87; treating the horizontal primitive's observed floor-arithmetic as
a global rule regresses earlier frames, so that path needs a more targeted
capture before changing decoder behavior.

**Resolved (calls 87–122).** The top-row alias rule applies to the first
type-2 vector too, not only its second vector: both use LEFT for all three
median inputs. The same alias applies to top-row type-1 vectors. With those
two narrow cases, calls 0–122 validate byte-for-byte. The next independent
failure is call 123 (`ROM 0x01e958`): 49 luma bytes, followed by a larger
propagating luma divergence. Use it as the next first-mismatch target.

**Resolved (call 123 and beyond).** LEFT is not carried between macroblock
rows: the player clears it before `x == 0` on every row, while retaining the
top-row cache. This was confirmed from the call-123 luma macroblock `(0,32)`:
hardware's live predictor inputs were `{0, (8,-2), 0}` and produced MV
`(6,6)`, whereas the old cross-row carry produced `(6,4)`. Resetting LEFT at
each row makes the first 149 player-delimited pictures byte-exact.

**Full-stream result (Pooh HQ).** The independent reference decoder now
validates all **1,068** consecutive player-delimited pictures byte-for-byte
against mGBA in one cold-ROM run:

```
PYTHONPATH=tools/gba_video python3 tools/gba_video/caimans_pro_validate.py --calls 1150
# end of picture stream at call 1069 (counter 1, ROM 0xc778)
# checked 1068 pictures; 0 mismatched
```

The call after picture 1,068 re-enters `FUN_03005a00` at the original stream
pointer and counter 1, proving that this is the player's loop boundary rather
than a malformed final packet. `caimans_pro_validate.py` explicitly detects
that non-increasing pointer as end-of-stream, so it no longer attempts to
decode a zero-length pseudo-packet. Video reconstruction is therefore ready
for a native port; the remaining integration blocker is the player's
presentation schedule/audio association, not video correctness.

The pointer immediately after those pictures, `0x147354`, is an explicit
**terminal sentinel**, not a 1,069th picture. Its bytes superficially begin
with `00 00 81`, but a GDB trace at `FUN_03005a00` shows that the call returns
to `0x03006f9c` with **zero** changed bytes in the selected 44,544-byte output
buffer. It is followed by the flat audio at `0x1473e1`. The validator records
the sentinel and requires it before accepting the subsequent loop pointer;
it deliberately does not pass the sentinel to the bitstream decoder.

### Pro presentation timeline (Pooh HQ, recovered)

The player configures Timer 2 with reload `0xeaab` (period `0x1555`) and
prescaler `/256`, then cascades Timer 3 from it. The presentation counter is
Timer 3's count: its exact frequency is `16777216 / (256 * 0x1555)` Hz
(about 12.001 Hz). A complete call capture contains 1,068 picture calls with
counter values spanning 0 through 1,149, then the `0x147354` sentinel and a
loop to the first picture. Missing counter values are intentional display
ticks with no decode call. Therefore a native demuxer must retain each
picture's captured counter as its PTS (with time base `0x1555 * 256 / 16777216`),
not renumber the packets densely. A 1,150-call capture includes the first 81
calls of the next loop; those are the apparent repeated pointers, not
in-cycle decoder replays.

The packet boundary is also recoverable without mGBA: across all 1,068
validated pictures, the reference decoder's final bit position lands at the
end of coded data, followed only by 0 or 4 bytes of padding before the next
player pointer. This is the native demuxer route: use the ROM seek table for
coarse input packets, let the decoder consume exactly one picture at a time,
and advance over the observed padding. Do not bake the emulator-captured
pointer list into an FFmpeg demuxer.

At the sentinel, the live Pro audio cursor is `0x081a35e1`: it has consumed
377,344 of 379,584 encoded bytes, leaving exactly 2,240 bytes (4,480 decoded
samples). This proves the tail is live audio, but its relationship to the
video counter is not yet a native-demuxer contract: the audio service runs
independently and must be traced through its wrap/stop behavior before its
presentation duration is asserted.
