#!/usr/bin/env python3
"""M3 Movie Player files (.gbm video, .gbs audio, GBFS ROMs) are read.

No file written by M3 Movie Converter and no ROM of the ReXtal player is available, so these
tests build files from the layout in doc/m3gbm.md and compare ffmpeg's output with a Python model.
The video model is written the way the player is (a running byte offset that every block type
advances in its own way), not the way the decoder is (recursion on x, y, w, h), so a mistake in
how the blocks nest shows up as a difference. The files are made by running that model with
random choices and recording them. Needs FFMPEG and FFPROBE; skipped without an m3gbm demuxer.
"""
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
W, H = 240, 160
ROW = W * 2
KEYS = {4: 0x0000, 5: 0xD6AC, 6: 0xD669}


def has_demuxer():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " m3gbm " in out


# ---------------------------------------------------------------- video model

class Frame:
    """The player's decoder state for one record, fed either by streams or by a random source."""

    def __init__(self, prev, rnd=None, flags=b"", pal=b"", pay=b""):
        self.rnd = rnd
        self.ref = list(prev)
        self.cur = list(prev)
        self.bits = []                 # written when generating
        self.pal = bytearray(pal)
        self.pay = bytearray(pay)
        self.bitpos = self.palpos = self.paypos = 0
        self.flags = flags
        self.off = 0                   # byte offset of the current block

    # decisions: read from the streams, or choose and record
    def bit(self):
        if self.rnd is None:
            w, p = divmod(self.bitpos, 32)
            self.bitpos += 1
            v = struct.unpack_from("<I", self.flags, 4 * w)[0]
            return (v >> (31 - p)) & 1
        b = self.rnd.randrange(2)
        self.bits.append(b)
        return b

    def bits2(self):
        hi = self.bit()
        return hi * 2 + self.bit()

    def colour(self):
        if self.rnd is None:
            v = struct.unpack_from("<H", self.pal, self.palpos)[0]
            self.palpos += 2
            return v
        v = self.rnd.randrange(65536)
        self.pal += struct.pack("<H", v)
        return v

    def code(self, rows, words_or_w):
        """A copy/delta source: a code byte whose offset keeps the whole block inside the picture."""
        if self.rnd is None:
            c = self.pay[self.paypos]
            self.paypos += 1
            return c
        for _ in range(200):
            c = self.rnd.randrange(256)
            if self.src_ok(c, rows, words_or_w):
                break
        else:
            raise RuntimeError("no usable code")
        self.pay.append(c)
        return c

    def delta_of(self, code):
        return ((code >> 4) - 8) * W + (code & 15) - 8

    def src_ok(self, code, rows, w):
        base = self.off // 2 + self.delta_of(code)
        return base >= 0 and base + (rows - 1) * W + w <= W * H

    # operations, on pixel indices
    def copy(self, code, rows, w):
        d = self.off // 2
        s = d + self.delta_of(code)
        for r in range(rows):
            for i in range(w):
                self.cur[d + r * W + i] = self.ref[s + r * W + i]

    def fill(self, col, rows, w):
        d = self.off // 2
        for r in range(rows):
            for i in range(w):
                self.cur[d + r * W + i] = col

    def delta(self, code, col, rows, w):
        d = self.off // 2
        s = d + self.delta_of(code)
        for r in range(rows):
            if w == 1:
                self.cur[d + r * W] = (self.ref[s + r * W] + col) & 0xFFFF
                continue
            for i in range(0, w, 2):
                v = self.ref[s + r * W + i] | (self.ref[s + r * W + i + 1] << 16)
                v = ((v & 0x7FFF7FFF) + (col | (col << 16))) & 0xFFFFFFFF
                self.cur[d + r * W + i] = v & 0xFFFF
                self.cur[d + r * W + i + 1] = v >> 16

    def leaf(self, w, h, op):
        """Operations 0, 1 and 3 of a block that is not halved (op 2 is the caller's)."""
        if op == 0:
            return
        if op == 1:
            self.copy(self.code(h, w), h, w)
            return
        if (w, h) in ((1, 2), (2, 1)):
            two = self.bit()
            c0 = self.colour()
            c1 = self.colour() if two else c0
            d = self.off // 2
            if h == 2:
                self.cur[d], self.cur[d + W] = c0, c1
            else:
                self.cur[d], self.cur[d + 1] = c0, c1
            return
        if self.bit() == 0:
            code = self.code(h, w)
            self.delta(code, self.colour(), h, w)
        else:
            self.fill(self.colour(), h, w)

    def blk(self, w, h):
        """The player's per-size decoders: ADV is what each one adds to the offset on its way out."""
        op = self.bits2()
        if (w, h) in ((1, 2), (2, 1)) and op == 2:
            code = self.code(h, w)
            self.delta(code, self.colour(), h, w)
        elif op != 2:
            self.leaf(w, h, op)
        else:
            self.split(w, h)
            return
        self.off += ADV[(w, h)]

    def split(self, w, h):
        a = lambda sw, sh: self.blk(sw, sh)
        pick = None
        if (w, h) in TWO_WAY:
            pick = self.bit()
        s = SPLIT[(w, h)]
        seq = s[0] if (pick in (None, 0)) else s[1]
        for step in seq:
            if isinstance(step, int):
                self.off += step
            else:
                a(*step)

    def picture(self):
        for by in range(20):
            for bx in range(30):
                self.off = by * 8 * ROW + bx * 16
                self.blk(8, 8)
        return self.cur


TWO_WAY = {(8, 8), (8, 4), (4, 8), (2, 8), (4, 4), (8, 2), (2, 4), (4, 2), (2, 2)}
ADV = {(8, 4): 0x780, (4, 8): 8, (2, 8): 4, (1, 8): 2, (4, 4): 8, (8, 2): 0x3C0, (2, 4): 4,
       (4, 2): 8, (8, 1): 0x1E0, (1, 4): 2, (2, 2): 4, (4, 1): 8, (1, 2): 2, (2, 1): 4, (8, 8): 0}
SPLIT = {
    (8, 8): ([(8, 4), (8, 4)], [(4, 8), (4, 8)]),
    (8, 4): ([(8, 2), (8, 2)], [(4, 4), (4, 4), 0x770]),
    (4, 8): ([(4, 4), 0x778, (4, 4), -0x780], [(2, 8), (2, 8)]),
    (2, 8): ([(2, 4), 0x77C, (2, 4), -0x780], [(1, 8), (1, 8)]),
    (1, 8): ([(1, 4), 0x77E, (1, 4), -0x780], None),
    (4, 4): ([(4, 2), 0x3B8, (4, 2), -0x3C0], [(2, 4), (2, 4)]),
    (8, 2): ([(8, 1), (8, 1)], [(4, 2), (4, 2), 0x3B0]),
    (2, 4): ([(2, 2), 0x3BC, (2, 2), -0x3C0], [(1, 4), (1, 4)]),
    (4, 2): ([(4, 1), 0x1D8, (4, 1), -0x1E0], [(2, 2), (2, 2)]),
    (8, 1): ([(4, 1), (4, 1), 0x1D0], None),
    (1, 4): ([(1, 2), 0x3BE, (1, 2), -0x3C0], None),
    (2, 2): ([(2, 1), 0x1DC, (2, 1), -0x1E0], [(1, 2), (1, 2)]),
    (4, 1): ([(2, 1), (2, 1)], None),
}


def make_record(rnd, prev, version):
    f = Frame(prev, rnd=rnd)
    pic = f.picture()
    nbits = len(f.bits)
    words = []
    for i in range(0, nbits, 32):
        chunk = f.bits[i:i + 32] + [0] * (32 - len(f.bits[i:i + 32]))
        v = 0
        for b in chunk:
            v = (v << 1) | b
        words.append(v)
    fl = b"".join(struct.pack("<I", v) for v in words)
    body = struct.pack("<HH", len(fl) ^ KEYS[version], len(f.pal)) + fl + bytes(f.pal) + bytes(f.pay)
    return struct.pack("<H", len(body)) + body, list(pic)


def pack_pixels(pic):
    return struct.pack("<%dH" % len(pic), *pic)


def gbm_file(rnd, nframes, version, terminator=b"\x00\x00"):
    out = bytearray(0x200)
    out[0:4] = b"GBAM"
    out[0x10] = version
    prev = [0] * (W * H)
    shown = []
    for _ in range(nframes):
        rec, prev = make_record(rnd, prev, version)
        out += rec
        shown.append(pack_pixels(prev))
    return bytes(out) + terminator, shown


# ---------------------------------------------------------------- audio model

def tables():
    src = open(os.path.join(HERE, "libavcodec", "m3gbs_data.h")).read()
    def arr(name):
        body = re.search(name + r"\[[^\]]*\]\s*=\s*\{(.*?)\};", src, re.S).group(1)
        return [int(x) for x in re.findall(r"-?\d+", body)]
    return arr("m3gbs_step"), arr("m3gbs_diff4"), arr("m3gbs_delta2")


STEP, DIFF4, DELTA2 = tables()
IDX4 = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]
IDX3 = [-1, -1, 2, 6, -1, -1, 2, 6]
MODES = {0: (0x400, 8, 2, 22050), 1: (0x400, 4, 1, 44100), 2: (0x200, 4, 1, 22050),
         3: (0x200, 4, 1, 22050), 4: (0x100, 4, 1, 11025)}


def clip(v, lo, hi):
    return max(lo, min(hi, v))


def ima4(st, code):
    st[0] = clip(st[0] + DIFF4[st[1] * 16 + code], -32768, 32767)
    st[1] = clip(st[1] + IDX4[code], 0, 88)
    return st[0]


def ad3(st, code):
    step = STEP[st[1]]
    d = step >> 2
    if code & 2:
        d += step
    if code & 1:
        d += step >> 1
    st[0] = clip(st[0] + (-d if code & 4 else d), 0, 65535)
    st[1] = clip(st[1] + IDX3[code], 0, 88)
    return st[0] - 0x8000


def ad2(st, code):
    st[0] = clip(st[0] + DELTA2[min(code + st[1], 352)], 0, 65535)
    st[1] = min(st[1] + 4, 352) if code & 1 else max(st[1] - 4, 0)
    return st[0] - 0x8000


def gbs_block(rnd, mode):
    size, hdr, ch, _ = MODES[mode]
    top = 352 if mode in (3, 4) else 88
    pred = rnd.randrange(65536)
    idx = rnd.randrange(top + 1) if mode not in (3, 4) else rnd.randrange(89) * 4
    head = struct.pack("<HH", pred, idx)
    if mode == 0:
        head += struct.pack("<HH", rnd.randrange(65536), rnd.randrange(89))
    data = bytes(rnd.randrange(256) for _ in range(size - hdr))
    blk = head + data
    out = []
    if mode == 0:
        l = [struct.unpack_from("<H", blk, 0)[0] - 0x8000, struct.unpack_from("<H", blk, 2)[0]]
        r = [struct.unpack_from("<H", blk, 4)[0] - 0x8000, struct.unpack_from("<H", blk, 6)[0]]
        for b in data:
            out += [ima4(l, b & 15), ima4(r, b >> 4)]
    elif mode == 2:
        st = [pred - 0x8000, idx]
        for b in data:
            out += [ima4(st, b & 15), ima4(st, b >> 4)]
    elif mode == 1:
        st = [pred, idx]
        for i in range(0, len(data) - len(data) % 3, 3):
            v = data[i] << 16 | data[i + 1] << 8 | data[i + 2]
            out += [ad3(st, (v >> (3 * k)) & 7) for k in range(8)]
    else:
        st = [pred, idx]
        for b in data:
            out += [ad2(st, (b >> (2 * k)) & 3) for k in range(4)]
    return blk, out


def gbs_file(rnd, mode, nblocks, tail=0):
    out = bytearray(0x200)
    out[0:4] = b"GBAL"
    out[8:12] = b"MUSI"
    out[16:20] = struct.pack("<I", mode)
    pcm = []
    for _ in range(nblocks):
        blk, s = gbs_block(rnd, mode)
        out += blk
        pcm += s
    out += bytes(rnd.randrange(256) for _ in range(tail))
    struct.pack_into("<I", out, 4, len(out))
    return bytes(out), pcm


# ---------------------------------------------------------------- GBFS

def gbfs(files):
    n = len(files)
    dir_off = 32
    data_at = (dir_off + 32 * n + 3) & ~3
    body = bytearray()
    ents = bytearray()
    for name, data in files:
        off = data_at + len(body)
        ents += name.encode().ljust(24, b"\0") + struct.pack("<II", len(data), off)
        body += data + bytes((-len(data)) % 4)
    total = data_at + len(body)
    head = b"PinEightGBFS\r\n\x1a\n" + struct.pack("<IHH", total, dir_off, n) + bytes(8)
    return head + bytes(ents) + bytes(data_at - len(head) - len(ents)) + bytes(body)


def rom(files, player=0x4100):
    return bytes(player) + gbfs(files)


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the m3gbm demuxer (FFMPEG)")
class M3(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        rnd = random.Random(77)
        cls.gbm = {v: gbm_file(rnd, 6, v) for v in (4, 5, 6)}
        cls.gbs = {m: gbs_file(rnd, m, 3) for m in range(5)}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, data, name="in.bin"):
        p = os.path.join(self.tmp.name, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def ffmpeg(self, data, *pre, out, name="in.bin"):
        r = run([FFMPEG, "-nostdin", "-v", "error", *pre, "-i", self.path(data, name), *out, "-"])
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    VIDEO = ("-map", "0:v", "-f", "rawvideo", "-pix_fmt", "bgr555le")

    def check_video(self, data, shown, *pre, name="in.bin"):
        got = self.ffmpeg(data, *pre, out=self.VIDEO, name=name)
        n = W * H * 2
        self.assertEqual(len(got), n * len(shown))
        for i, pic in enumerate(shown):
            self.assertEqual(got[i * n:(i + 1) * n], pic, "picture %d" % i)

    def check_audio(self, data, pcm, name="in.bin"):
        got = self.ffmpeg(data, out=("-map", "0:a", "-f", "s16le"), name=name)
        n = len(got) // 2
        self.assertEqual(n, len(pcm))
        self.assertEqual(list(struct.unpack("<%dh" % n, got)), pcm)

    def test_pictures_of_each_generation(self):
        for v, (data, shown) in self.gbm.items():
            self.check_video(data, shown)

    def test_audio_of_each_mode(self):
        for m, (data, pcm) in self.gbs.items():
            self.check_audio(data, pcm)

    def test_rom_with_both_files(self):
        data, shown = self.gbm[5]
        sdata, pcm = self.gbs[2]
        cart = rom([("other.txt", b"x" * 100), ("movie.gbm", data), ("movie.gbs", sdata)])
        self.check_video(cart, shown, name="cart.gba")
        self.check_audio(cart, pcm, name="cart.gba")

    def test_rom_with_one_file(self):
        data, shown = self.gbm[6]
        self.check_video(rom([("movie.GBM", data)]), shown, name="c.gba")

    def test_stream_parameters(self):
        data, _ = self.gbm[6]
        sdata, _ = self.gbs[0]
        cart = self.path(rom([("movie.gbm", data), ("movie.gbs", sdata)]), "c.gba")
        r = run([FFPROBE, "-v", "error", "-show_entries",
                 "stream=codec_name,width,height,avg_frame_rate,sample_rate,channels:format=format_name",
                 "-of", "default=nw=1", cart], text=True)
        for want in ("codec_name=m3gbm", "width=240", "height=160", "avg_frame_rate=10/1",
                     "codec_name=m3gbs", "sample_rate=22050", "channels=2", "format_name=m3gbm"):
            self.assertIn(want, r.stdout)

    def test_mode_sample_rates(self):
        for m, (data, _) in self.gbs.items():
            r = run([FFPROBE, "-v", "error", "-show_entries", "stream=sample_rate,channels",
                     "-of", "default=nw=1", self.path(data)], text=True)
            self.assertIn("sample_rate=%d" % MODES[m][3], r.stdout)
            self.assertIn("channels=%d" % MODES[m][2], r.stdout)

    def test_options(self):
        data, shown = self.gbm[6]
        r = run([FFPROBE, "-v", "error", "-framerate", "15", "-show_entries", "stream=avg_frame_rate",
                 "-of", "default=nw=1:nk=1", self.path(data)], text=True)
        self.assertEqual(r.stdout.strip(), "15/1")
        sdata, _ = self.gbs[1]
        r = run([FFPROBE, "-v", "error", "-audio_rate", "11025", "-show_entries", "stream=sample_rate",
                 "-of", "default=nw=1:nk=1", self.path(sdata)], text=True)
        self.assertEqual(r.stdout.strip(), "11025")

    def test_video_ends_at_a_terminator_or_the_end(self):
        rnd = random.Random(3)
        for term in (b"\x00\x00", b"\xff\xff", b""):
            data, shown = gbm_file(rnd, 3, 6, terminator=term)
            self.check_video(data, shown)

    def test_last_partial_audio_block_is_ignored(self):
        data, pcm = gbs_file(random.Random(4), 2, 2, tail=100)
        self.check_audio(data, pcm)

    def test_truncated_record_stops_the_video(self):
        data, shown = self.gbm[6]
        self.check_video(data[:len(data) - 60], shown[:-1])

    def test_not_taken_without_the_marks(self):
        junk = bytes(0x6000)
        bad = [junk, rom([("a.txt", b"hello")]), rom([("movie.gbm", b"GBAX" + bytes(0x300))])]
        for d in bad:
            r = run([FFPROBE, "-v", "error", "-f", "m3gbm", "-i", self.path(d)])
            self.assertNotEqual(r.returncode, 0)

    def test_bad_streams_are_errors(self):
        data, _ = self.gbm[6]
        for name, patch in (("flag stream longer than the record",
                             lambda b: b.__setitem__(slice(0x202 + 2, 0x202 + 4), b"\xff\x7f")),
                            ("palette longer than the record",
                             lambda b: b.__setitem__(slice(0x202 + 4, 0x202 + 6), b"\xff\x7f"))):
            b = bytearray(data)
            patch(b)
            r = run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-i", self.path(bytes(b)), "-f",
                     "null", "-"])
            self.assertNotEqual(r.returncode, 0, name)

    def test_copy_from_outside_the_picture_is_an_error(self):
        # a record of one block that copies from 8 rows above the top row
        flags = struct.pack(">I", 0b01 << 30)          # 8x8: op 1, copy with a code
        body = struct.pack("<HH", len(flags) ^ KEYS[4], 0) + flags + bytes([0x00])
        data = bytearray(0x200) + struct.pack("<H", len(body)) + body + b"\0\0"
        data[0:4] = b"GBAM"
        data[0x10] = 4
        r = run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-i", self.path(bytes(data)), "-f",
                 "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_damage_never_crashes(self):
        rnd = random.Random(12)
        data, _ = self.gbm[5]
        sdata, _ = self.gbs[3]
        cart = rom([("movie.gbm", data), ("movie.gbs", sdata)])
        for it in range(120):
            b = bytearray(cart)
            for _ in range(rnd.choice((1, 2, 4, 8, 16))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.7 else 0x4100 + rnd.randrange(0x400)
                b[pos] = rnd.randrange(256)
            if rnd.random() < 0.15:
                b = b[:rnd.randrange(0x4100, len(b))]
            r = run([FFMPEG, "-nostdin", "-v", "error", "-i", self.path(bytes(b), "d.gba"), "-f",
                     "null", "-"], timeout=60)
            self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)

    def test_tables_have_the_shape_the_decoder_relies_on(self):
        self.assertEqual((len(STEP), len(DIFF4), len(DELTA2)), (89, 1424, 353))
        for i in range(89):
            for n in range(8):
                self.assertEqual(DIFF4[i * 16 + 8 + n], -DIFF4[i * 16 + n])
        self.assertEqual(DELTA2[-1], 0)


if __name__ == "__main__":
    unittest.main()
