#!/usr/bin/env python3
"""MobiClip vid3 (the Symbian ringtone clips, "MOR3" files): the mocvid3 decoder and the
vid3 part of the moc3 demuxer.

Every bit string is a valid vid3 block tree, so the tests feed the decoder random streams
and compare ffmpeg's pictures with the Python model below, which follows the description
at the top of libavcodec/mocvid3.c.  The model was checked against the ARM code of the
players on 192 real pictures (see doc/mobiclip_symbian_players.md).  The real clips are
not in the repository: set VID3_RINGTONE5 / VID3_RINGTONE6 to the 00_0002ca.bin of the
Jetski and Motocross ringtone packages to check them against recorded md5s.
"""
import hashlib
import os
import random
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))

STRIDE = 240
MARGIN = 16
M32 = 0xFFFFFFFF
MA = 0x7bdf7bdf
MB = 0x04200420


class Model:
    """the decoder, one picture at a time"""

    def __init__(self, w, h):
        self.w, self.h = w, h
        n = STRIDE * (h + 2 * MARGIN)
        self.bufs = [[0] * n, [0] * n]
        self.cur = 0

    # -- stream readers
    def bit(self):
        c = (self.sr >> 31) & 1
        self.sr = (self.sr << 1) & M32
        if self.sr == 0:
            w = struct.unpack_from("<I", self.bits, self.bp)[0]
            self.bp += 4
            self.sr = ((w << 1) | 1) & M32
            c = w >> 31
        return c

    def vec(self):
        b = self.vecs[self.vp]
        self.vp += 1
        return ((b >> 4) - 8) * STRIDE + (b & 15) - 8

    def pix(self):
        v = struct.unpack_from("<H", self.pixs, self.pp)[0]
        self.pp += 2
        return v

    # -- block modes
    def copy(self, dst, src, w, h):
        for y in range(h):
            for x in range(w):
                self.N[dst + y * STRIDE + x] = self.O[src + y * STRIDE + x]

    def copy_add(self, dst, w, h):
        src = dst + self.vec()
        dc = self.pix()
        dc2 = dc | dc << 16
        for y in range(h):
            for x in range(0, w, 2 if w > 1 else 1):
                s = src + y * STRIDE + x
                d = dst + y * STRIDE + x
                if w == 1:
                    self.N[d] = (self.O[s] + dc) & 0xffff
                else:
                    v = ((self.O[s] | self.O[s + 1] << 16) + dc2) & M32
                    self.N[d] = v & 0xffff
                    self.N[d + 1] = v >> 16

    def blend3(self, before, mid, after, col2, even):
        N = self.N
        ca, cb = col2 & MA, col2 & MB
        n = N[before]
        na, nb = n & MA, n & MB
        dm, dout = (nb, cb) if even else (cb, nb)
        x0 = dm | ((ca + na) & M32) >> 1
        t = x0 & MA
        N[mid] = x0 & 0xffff
        N[before] = (dout | ((t + na) & M32) >> 1) & 0xffff
        N[after] = (dout | ((t + ca) & M32) >> 1) & 0xffff

    def flat(self, dst, w, h):
        col = self.pix()
        N = self.N
        if w < 2 or h < 2:
            for y in range(h):
                for x in range(w):
                    N[dst + y * STRIDE + x] = col
            return
        for y in range(2, h):
            for x in range(2, w):
                N[dst + y * STRIDE + x] = col
        c2 = col | col << 16
        for x in range(w):
            self.blend3(dst - STRIDE + x, dst + x, dst + STRIDE + x, c2, x % 2 == 0)
        for y in range(h):
            q = dst + y * STRIDE
            self.blend3(q - 1, q, q + 1, c2, y % 2 == 0)

    def palette(self):
        c0, c1 = self.pix(), self.pix()
        p2 = p3 = 0
        for sh in (10, 5, 0):
            a, b = (c0 >> sh) & 31, (c1 >> sh) & 31
            p2 = p2 << 5 | (b + 2 * a + 1) // 3
            p3 = p3 << 5 | (a + 2 * b + 1) // 3
        pal = [c0, c1, p2, p3]
        sel = self.pix()
        sel |= self.pix() << 16
        return pal, sel

    def pal4(self, dst):
        pal, sel = self.palette()
        for y in range(4):
            for x in range(4):
                self.N[dst + y * STRIDE + x] = pal[(sel >> (2 * (4 * y + x))) & 3]

    def pal8(self, dst):
        pal, sel = self.palette()
        N = self.N
        k = 0
        for y in (1, 3, 5, 7):
            q = dst + y * STRIDE
            prev = N[q - 1] & MA
            for j in range(4):
                s = pal[(sel >> (2 * k)) & 3]
                k += 1
                m = s & MA
                N[q + 2 * j + 1] = s
                N[q + 2 * j] = (s & MB) | (prev + m) >> 1
                prev = m
        for j in range(4):
            q = dst + 2 * j
            w = [N[q + (7 - 2 * i) * STRIDE] | N[q + (7 - 2 * i) * STRIDE + 1] << 16
                 for i in range(5)]
            for i in range(4):
                v = (w[i] & MB) | ((w[i] & MA) + (w[i + 1] & MA)) >> 1
                N[q + (6 - 2 * i) * STRIDE] = v & 0xffff
                N[q + (6 - 2 * i) * STRIDE + 1] = v >> 16

    def block(self, dst, w, h):
        if not self.bit():
            self.copy(dst, dst + self.vec() if self.bit() else dst, w, h)
            return
        if w * h == 2:
            if not self.bit():
                self.copy_add(dst, w, h)
            elif not self.bit():
                self.flat(dst, w, h)
            else:
                a, b = self.pix(), self.pix()
                self.N[dst] = a
                self.N[dst + (1 if w == 2 else STRIDE)] = b
            return
        if not self.bit():
            side = self.bit() if w > 1 and h > 1 else int(w > 1)
            if side:
                self.block(dst, w // 2, h)
                self.block(dst + w // 2, w // 2, h)
            else:
                self.block(dst, w, h // 2)
                self.block(dst + h // 2 * STRIDE, w, h // 2)
            return
        if w in (4, 8) and h in (4, 8):
            if self.bit():
                self.copy_add(dst, w, h)
            elif self.bit():
                if (w, h) == (8, 8):
                    if self.bit():
                        self.pal8(dst)
                    else:
                        for o in (0, 4, 4 * STRIDE, 4 * STRIDE + 4):
                            self.pal4(dst + o)
                else:
                    self.pal4(dst)
                    if w == 8:
                        self.pal4(dst + 4)
                    elif h == 8:
                        self.pal4(dst + 4 * STRIDE)
            else:
                self.flat(dst, w, h)
        elif not self.bit():
            self.copy_add(dst, w, h)
        else:
            self.flat(dst, w, h)

    def decode(self, pkt, key):
        a, b = struct.unpack_from("<II", pkt)
        self.vecs, self.pixs, self.bits = pkt[8:8 + a], pkt[8 + a:8 + a + b], pkt[8 + a + b:]
        self.vp = self.pp = self.bp = 0
        self.sr = 0x80000000
        if key:
            self.bufs = [[0] * len(self.bufs[0]), [0] * len(self.bufs[0])]
        self.O = self.bufs[self.cur]
        self.N = self.bufs[self.cur ^ 1]
        base = MARGIN * STRIDE
        self.bit()
        # blocks address the buffers through offsets from pixel (0,0)
        self.O = _Shift(self.O, base)
        self.N = _Shift(self.N, base)
        for by in range(self.h // 8):
            for bx in range(self.w // 8):
                self.block(by * 8 * STRIDE + bx * 8, 8, 8)
        self.cur ^= 1
        out = bytearray()
        for y in range(self.h):
            for x in range(self.w):
                out += struct.pack("<H", self.N[y * STRIDE + x] & 0x7fff)
        return bytes(out)


class _Shift:
    """a list seen from pixel (0,0), margin included"""

    def __init__(self, lst, base):
        self.l, self.b = lst, base

    def __getitem__(self, i):
        return self.l[i + self.b]

    def __setitem__(self, i, v):
        self.l[i + self.b] = v


def random_packet(rng, w, h):
    nb = w * h // 64
    vecs = bytes(rng.getrandbits(8) for _ in range(nb * 40))
    pixs = bytes(rng.getrandbits(8) for _ in range(nb * 400))
    bits = bytes(rng.getrandbits(8) for _ in range(nb * 100))
    return struct.pack("<II", len(vecs), len(pixs)) + vecs + pixs + bits


def make_file(w, h, packets, rate=25 * 256, audio=b"\xa5" * 76):
    hdr_size = 240
    # the eight words of the vid3 header start at hdr_size, 16 bytes before the end of the
    # header region, and the first record follows them
    head = struct.pack("<4sI4sI", b"MOR3", hdr_size, b"vid3", 8) + bytes(hdr_size - 16)
    body = struct.pack("<8I", w, h, rate, 0, 0, 120, 96, 1)
    recs = b""
    for i, pkt in enumerate(packets):
        rest = struct.pack("<I", len(pkt)) + pkt + (audio[i] if isinstance(audio, list) else audio)
        recs += struct.pack("<IiiI", len(rest), 0, 0, i) + rest
    return head + body + recs + bytes(16)


def run_ffmpeg(data, extra=()):
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "x.mo")
        with open(p, "wb") as f:
            f.write(data)
        return subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:v:0", *extra,
                               "-f", "rawvideo", "-pix_fmt", "rgb555le", "-"],
                              capture_output=True)


class Vid3(unittest.TestCase):
    def test_random_streams_match_the_model(self):
        for seed, (w, h) in enumerate(((32, 24), (16, 16), (48, 8), (24, 40))):
            rng = random.Random(seed)
            packets = [random_packet(rng, w, h) for _ in range(5)]
            r = run_ffmpeg(make_file(w, h, packets))
            self.assertEqual(r.returncode, 0, r.stderr)
            m = Model(w, h)
            want = b"".join(m.decode(p, i == 0) for i, p in enumerate(packets))
            self.assertEqual(len(r.stdout), len(want), (w, h))
            self.assertEqual(r.stdout, want, (w, h, seed))

    def test_stream_properties(self):
        w, h = 32, 24
        rng = random.Random(7)
        data = make_file(w, h, [random_packet(rng, w, h) for _ in range(3)], rate=0x0c00)
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.mo")
            with open(p, "wb") as f:
                f.write(data)
            r = subprocess.run([FFPROBE, "-v", "error", "-count_frames", "-show_entries",
                                "stream=codec_name,width,height,pix_fmt,r_frame_rate,nb_read_frames",
                                "-of", "default=nw=1", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        for line in ("codec_name=mocvid3", "width=32", "height=24", "pix_fmt=rgb555le",
                     "r_frame_rate=12/1", "nb_read_frames=3"):
            self.assertIn(line, r.stdout)

    def test_bad_header_is_refused(self):
        for w, h in ((0, 24), (33, 24), (32, 20), (264, 8)):
            data = make_file(w, h, [random_packet(random.Random(1), 32, 24)])
            r = run_ffmpeg(data)
            self.assertNotEqual(r.returncode, 0, (w, h))
            self.assertIn(b"invalid vid3 header", r.stderr)

    def test_truncated_pictures_do_not_crash(self):
        rng = random.Random(3)
        w, h = 32, 24
        pkt = random_packet(rng, w, h)
        for cut in (0, 4, 8, 12, 200, 2000):
            r = run_ffmpeg(make_file(w, h, [pkt[:cut + 8], pkt]))
            self.assertGreaterEqual(r.returncode, 0, cut)   # not killed by a signal

    def test_real_ringtones(self):
        want = {"VID3_RINGTONE5": "2e585f9ac57a6d522a6bee7533f354f3",
                "VID3_RINGTONE6": "852602aaf9e6520f25fd8d21a55fbd61"}
        ran = 0
        for var, md5 in want.items():
            p = os.environ.get(var)
            if not p or not os.path.exists(p):
                continue
            ran += 1
            r = subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:v:0", "-f", "rawvideo",
                                "-pix_fmt", "rgb555le", "-"], capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(r.stdout), 176 * 160 * 2 * 96)
            self.assertEqual(hashlib.md5(r.stdout).hexdigest(), md5, var)
        if not ran:
            self.skipTest("VID3_RINGTONE5 / VID3_RINGTONE6 not set")

    def test_ringtone_audio_is_mus1_at_16000_hz(self):
        import test_mocmus1 as m1
        w, h = 32, 24
        rng = random.Random(5)
        packets = [random_packet(rng, w, h) for _ in range(3)]
        chunks = [m1.BLOCKS[0:3], m1.BLOCKS[3:5], m1.BLOCKS[5:8]]
        audio = [struct.pack("<I", 40 * len(c)) + b"".join(c) for c in chunks]
        data = make_file(w, h, packets, audio=audio)
        # the blocks decode as in a wxs1 clip
        want = m1.pcm(m1.make_file(chunks)).stdout
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.mo")
            with open(p, "wb") as f:
                f.write(data)
            r = subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:a:0", "-f", "s16le", "-"],
                               capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout, want)
            self.assertEqual(len(want), 8 * 256 * 2)
            r = subprocess.run([FFPROBE, "-v", "error", "-select_streams", "a", "-show_entries",
                                "stream=codec_name,sample_rate,channels:packet=pts,duration",
                                "-of", "csv=p=0", p], capture_output=True, text=True)
        self.assertEqual(sorted(r.stdout.split()), sorted(["mocmus1,16000,1", "0,768", "768,512", "1280,768"]))

    def test_real_ringtones_audio(self):
        want = {"VID3_RINGTONE5": "d683a0d9e4d949984ee3322336c4b4ec",
                "VID3_RINGTONE6": "52d7958ca6edc05ffdf23ac936ce797b"}
        ran = 0
        for var, md5 in want.items():
            p = os.environ.get(var)
            if not p or not os.path.exists(p):
                continue
            ran += 1
            r = subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:a:0", "-f", "s16le", "-"],
                               capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(r.stdout), 238 * 256 * 2)
            self.assertEqual(hashlib.md5(r.stdout).hexdigest(), md5, var)
        if not ran:
            self.skipTest("VID3_RINGTONE5 / VID3_RINGTONE6 not set")


if __name__ == "__main__":
    unittest.main()
