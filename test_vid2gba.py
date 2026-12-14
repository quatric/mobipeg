#!/usr/bin/env python3
"""vid2gba cartridges (https://github.com/BrandonKowalski/vid2gba, MIT) are read.

There is no cartridge written by the real tool in this repository, so these tests build
containers and ROMs with a writer that follows the layout described in doc/vid2gba.md and
compare ffmpeg's output with a small independent model of the decoder. Needs FFMPEG and FFPROBE
(as for encode.py); skipped without a vid2gba demuxer. Set VID2GBA_PLAYER to the repository's
prebuilt player.gba to also check that an empty player is refused cleanly.
"""
import math
import os
import random
import re
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(HERE, "ffprobe"))
RATE = 13379


def has_demuxer():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " vid2gba " in out


# ---- the writer -----------------------------------------------------------------------------

def expand(c):
    f = lambda v: ((v << 3) | (v >> 2)) & 255
    return bytes((f(c & 31), f((c >> 5) & 31), f((c >> 10) & 31)))


def record(first, key, pal, cb, assigned):
    out = bytearray([(1 if key else 0) | (2 if first else 0), 0]) + struct.pack("<H", len(cb))
    if first:
        out += b"".join(struct.pack("<H", c) for c in pal)
    for e in cb:
        out += bytes(e)
    b = 0
    while b < len(assigned):
        lit = assigned[b] is not None
        n = 1
        while n < 128 and b + n < len(assigned) and (assigned[b + n] is not None) == lit:
            n += 1
        if lit:
            out.append(0x7F + n)
            out += bytes(assigned[b:b + n])
        else:
            out.append(n - 1)
        b += n
    while len(out) % 4:
        out.append(0)
    return bytes(out)


STEPS = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
    449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
    9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767]
INDEX = [-1, -1, -1, -1, 2, 4, 6, 8] * 2


class Ima:
    def __init__(self):
        self.pred, self.index = 0, 0

    def decode(self, nib):
        step = STEPS[self.index]
        diff = step >> 3
        if nib & 4:
            diff += step
        if nib & 2:
            diff += step >> 1
        if nib & 1:
            diff += step >> 2
        self.pred += -diff if nib & 8 else diff
        self.pred = max(-32768, min(32767, self.pred))
        self.index = max(0, min(88, self.index + INDEX[nib]))
        return self.pred

    def encode(self, sample):
        step = STEPS[self.index]
        diff, nib = sample - self.pred, 0
        if diff < 0:
            nib, diff = 8, -diff
        if diff >= step:
            nib |= 4
            diff -= step
        if diff >= step >> 1:
            nib |= 2
            diff -= step >> 1
        if diff >= step >> 2:
            nib |= 1
        self.decode(nib)
        return nib


def adpcm_encode(samples):
    st, out = Ima(), bytearray()
    for i in range(0, len(samples), 2048):
        out += struct.pack("<hBB", st.pred, st.index, 0)
        data = bytearray(1024)
        for j, s in enumerate(samples[i:i + 2048]):
            nib = st.encode(s)
            data[j // 2] |= nib if j % 2 == 0 else nib << 4
        out += data
    return bytes(out)


def adpcm_model(data, n):
    out = []
    for i in range(0, len(data), 1028):
        blk = data[i:i + 1028]
        st = Ima()
        st.pred, st.index = struct.unpack("<hB", blk[:3])
        for j in range(2048):
            if len(out) == n:
                return out
            out.append(st.decode((blk[4 + j // 2] >> (4 * (j & 1))) & 15))
    return out


class Model:
    """What the cart's player does with the records."""

    def __init__(self, w, h, x, y):
        self.w, self.h, self.x, self.y = w, h, x, y
        self.pages = [bytearray(240 * 160), bytearray(240 * 160)]
        self.pal = [0] * 256
        self.n = 0

    def decode(self, rec):
        page = self.pages[self.n % 2]
        cb_len = struct.unpack_from("<H", rec, 2)[0]
        p = 4
        if rec[0] & 2:
            self.pal = list(struct.unpack_from("<256H", rec, p))
            p += 512
        cb = rec[p:p + cb_len * 4]
        p += cb_len * 4
        bw, total, b = self.w // 2, (self.w // 2) * (self.h // 2), 0
        while b < total:
            op = rec[p]
            p += 1
            if op < 0x80:
                b += op + 1
                continue
            for _ in range(op - 0x7F):
                e = cb[rec[p] * 4:][:4]
                p += 1
                x, y = self.x + (b % bw) * 2, self.y + (b // bw) * 2
                page[y * 240 + x], page[y * 240 + x + 1] = e[0], e[1]
                page[(y + 1) * 240 + x], page[(y + 1) * 240 + x + 1] = e[2], e[3]
                b += 1
        self.n += 1

    def rgb(self):
        page = self.pages[(self.n + 1) % 2]
        out = bytearray()
        for yy in range(self.h):
            for xx in range(self.w):
                out += expand(self.pal[page[(self.y + yy) * 240 + self.x + xx]])
        return bytes(out)


def make_video(rnd, w, h, x, y, fps, gops, gop_len, audio_samples=0, audio=None):
    """Random records in GOPs of gop_len frames: two key frames, then partial updates."""
    blocks = (w // 2) * (h // 2)
    recs, model, shown = [], Model(w, h, x, y), []
    for _ in range(gops):
        pal = [0] + [rnd.randrange(32768) for _ in range(255)]
        for i in range(gop_len):
            key = i < 2
            cb = [[rnd.randrange(1, 256) for _ in range(4)] for _ in range(rnd.randrange(2, 9))]
            assigned = [rnd.randrange(len(cb)) if key or rnd.random() < 0.3 else None
                        for _ in range(blocks)]
            rec = record(i == 0, key, pal, cb, assigned)
            recs.append(rec)
            model.decode(rec)
            shown.append(model.rgb())
    if audio is None:
        audio = adpcm_encode([int(8000 * math.sin(i * 0.05)) for i in range(audio_samples)])
    return dict(w=w, h=h, x=x, y=y, fps=fps, recs=recs, shown=shown,
                audio=audio, audio_samples=audio_samples)


def container(videos, title="TEST CART"):
    out = bytearray(160)

    def align():
        while len(out) % 4:
            out.append(0)

    placed = []
    for v in videos:
        align()
        audio_off = len(out)
        out += v["audio"]
        align()
        table = len(out)
        out += bytes(4 * len(v["recs"]))
        for i, r in enumerate(v["recs"]):
            align()
            struct.pack_into("<I", out, table + 4 * i, len(out))
            out += r
        align()
        placed.append((table, audio_off))
    align()
    videos_off = len(out)
    for v, (table, audio_off) in zip(videos, placed):
        spf = (RATE << 16) // v["fps"]
        out += struct.pack("<6I", len(v["recs"]), table, audio_off, v["audio_samples"], spf, 0)
        out += struct.pack("<4HI", v["w"], v["h"], v["x"], v["y"], 0)
        out += struct.pack("<HHii", 256, 0, 0, 0) + struct.pack("<II", 0, 0)
        out += struct.pack("<II", v["fps"], 0)
    v0, (table0, audio0) = videos[0], placed[0]
    hdr = bytearray(b"VID2GBA\0")
    hdr += struct.pack("<5I", 4, 0, v0["fps"], 1, len(v0["recs"]))
    hdr += struct.pack("<4H", v0["w"], v0["h"], v0["x"], v0["y"])
    hdr += struct.pack("<6I", RATE, v0["audio_samples"], audio0, table0, 0, 0)
    hdr += title.encode().ljust(32, b"\0")
    hdr += bytes(160 - len(hdr))
    struct.pack_into("<I", hdr, 148, len(videos))
    struct.pack_into("<I", hdr, 152, videos_off)
    out[:160] = hdr
    return bytes(out)


def rom(cont, marker_at=0x1818):
    r = bytearray(0x2000)
    r[0xA0:0xAC] = b"VID2GBA     "
    r[0xAC:0xB0] = b"VGBA"
    r[marker_at:marker_at + 8] = b"VGBAPTR\0"
    r[marker_at + 12:marker_at + 20] = b"VID2GBA\0"      # the player's own copy of the magic
    struct.pack_into("<I", r, marker_at + 8, 0x08000000 + len(r))
    return bytes(r) + cont


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the vid2gba demuxer (FFMPEG)")
class Vid2Gba(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        rnd = random.Random(7)
        cls.v0 = make_video(rnd, 16, 8, 4, 2, 15, 2, 6, audio_samples=5000)
        cls.v1 = make_video(rnd, 24, 12, 10, 6, 10, 1, 5, audio_samples=2048)
        cls.single = rom(container([cls.v0]))
        cls.multi = rom(container([cls.v0, cls.v1]))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, name, data):
        p = os.path.join(self.tmp.name, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def decode(self, data, *extra, fmt=("-map", "0:v", "-f", "rawvideo", "-pix_fmt", "rgb24")):
        r = run([FFMPEG, "-nostdin", "-v", "error", *extra, "-i", self.path("in.gba", data),
                 *fmt, "-"])
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    def test_every_frame_matches_the_model(self):
        got = self.decode(self.single)
        want = b"".join(self.v0["shown"])
        self.assertEqual(len(got), len(want))
        for i, f in enumerate(self.v0["shown"]):
            n = len(f)
            self.assertEqual(got[i * n:(i + 1) * n], f, "frame %d" % i)

    def test_frames_that_keep_blocks_depend_on_two_frames_back(self):
        # the point of the two alternating pages: a frame that skips a block shows what the
        # frame before the previous one drew there, not the previous frame
        v = self.v0
        self.assertNotEqual(v["shown"][2], v["shown"][3])
        self.assertEqual(len(v["shown"]), 12)

    def test_stream_parameters(self):
        r = run([FFPROBE, "-v", "error", "-show_entries",
                 "stream=codec_name,width,height,r_frame_rate,sample_rate,channels,nb_frames:"
                 "format_tags=title", "-of", "default=nw=1", self.path("p.gba", self.single)],
                text=True)
        out = r.stdout
        for want in ("codec_name=vid2gba", "width=16", "height=8", "r_frame_rate=15/1",
                     "codec_name=vid2gba_audio", "sample_rate=13379", "channels=1",
                     "TAG:title=TEST CART"):
            self.assertIn(want, out)

    def test_audio_matches_the_model_and_is_trimmed(self):
        got = self.decode(self.single, fmt=("-map", "0:a", "-f", "s16le"))
        want = adpcm_model(self.v0["audio"], 5000)
        self.assertEqual(len(got), 2 * 5000)
        self.assertEqual(list(struct.unpack("<5000h", got)), want)

    def test_audio_is_the_coded_sine(self):
        got = struct.unpack("<5000h", self.decode(self.single, fmt=("-map", "0:a", "-f", "s16le")))
        src = [int(8000 * math.sin(i * 0.05)) for i in range(5000)]
        err = sum((a - b) ** 2 for a, b in zip(got, src)) / 5000
        snr = 10 * math.log10(sum(s * s for s in src) / 5000 / max(err, 1e-9))
        self.assertGreater(snr, 25)

    def test_second_video_of_a_cart(self):
        got = self.decode(self.multi, "-video", "1")
        self.assertEqual(got, b"".join(self.v1["shown"]))
        r = run([FFMPEG, "-nostdin", "-v", "error", "-video", "2", "-i",
                 self.path("m.gba", self.multi), "-f", "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_bare_container_is_read(self):
        got = self.decode(container([self.v0]))
        self.assertEqual(got, b"".join(self.v0["shown"]))

    def test_player_magic_alone_is_not_enough(self):
        # the player holds its own copy of "VID2GBA\0"; with an empty slot that is no cart
        r = run([FFMPEG, "-nostdin", "-v", "error", "-i",
                 self.path("e.gba", rom(b"")[:0x2000]), "-f", "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_other_roms_are_not_taken(self):
        rnd = random.Random(3)
        junk = bytes(rnd.randrange(256) for _ in range(40000))
        r = run([FFPROBE, "-v", "error", "-f", "vid2gba", "-i", self.path("j.gba", junk)])
        self.assertNotEqual(r.returncode, 0)
        r = run([FFPROBE, "-v", "quiet", "-show_entries", "format=format_name", "-of",
                 "default=nw=1:nk=1", self.path("s.gba", self.single)], text=True)
        self.assertEqual(r.stdout.strip(), "vid2gba")

    def test_unsupported_version_is_refused(self):
        c = bytearray(container([self.v0]))
        struct.pack_into("<I", c, 8, 5)
        r = run([FFMPEG, "-nostdin", "-v", "error", "-i", self.path("v.gba", rom(bytes(c))),
                 "-f", "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_hand_built_record(self):
        # one 4x2 picture inside the 240x160 page, one 2x2 block twice: white | red
        pal = [0] * 256
        pal[1], pal[2] = 0x7FFF, 0x001F
        rec = record(True, True, pal, [[1, 2, 1, 2]], [0, 0])
        v = dict(w=4, h=2, x=2, y=1, fps=10, recs=[rec], audio=b"", audio_samples=0)
        got = self.decode(rom(container([v])))
        self.assertEqual(got, (b"\xff\xff\xff" + b"\xff\x00\x00") * 2 * 2)

    def test_damage_never_crashes(self):
        rnd = random.Random(11)
        base = self.multi
        for it in range(100):
            b = bytearray(base)
            for _ in range(rnd.choice((1, 2, 4, 8))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.5 else 0x2000 + rnd.randrange(300)
                b[pos] = rnd.randrange(256)
            if rnd.random() < 0.2:
                b = b[:rnd.randrange(0x1900, len(b))]
            r = run([FFMPEG, "-nostdin", "-v", "error", "-i", self.path("d.gba", bytes(b)),
                     "-f", "null", "-"], timeout=30)
            self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)

    def test_step_table_is_the_ima_one(self):
        src = os.path.join(HERE, "libavcodec", "adpcm_data.c")
        mine = os.path.join(HERE, "libavcodec", "vid2gba.c")
        if not (os.path.exists(src) and os.path.exists(mine)):
            self.skipTest("needs the source tree")

        def table(path, name):
            with open(path) as f:
                s = f.read()
            m = re.search(name + r"\[89\]\s*=\s*\{(.*?)\}", s, re.S)
            return [int(x) for x in re.findall(r"-?\d+", m.group(1))]

        std = table(src, "ff_adpcm_step_table")
        self.assertEqual(STEPS, std)
        self.assertEqual(table(mine, "v2g_steps"), std)

    @unittest.skipUnless(os.environ.get("VID2GBA_PLAYER"), "set VID2GBA_PLAYER to the player.gba")
    def test_prebuilt_player_without_a_container_is_refused(self):
        r = run([FFMPEG, "-nostdin", "-v", "error", "-i", os.environ["VID2GBA_PLAYER"], "-f",
                 "null", "-"])
        self.assertGreater(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
