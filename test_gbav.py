#!/usr/bin/env python3
"""GbaVideo cartridges (soaresden/GbaVideo, "GBAV" container, "VID1" videos) are read.

The tool was not run and no cartridge written by it is available, so these tests build ROMs with the
layout in doc/gbav.md and compare ffmpeg's output with an independent Python model: the block
codec (skip, 2x2 pattern, four patterns, flat colour; codebooks that persist; two alternating
pages), the key-interval ADPCM restart, SAR from the affine parameters, video selection and damage.
Needs FFMPEG and FFPROBE; skipped without a gbav demuxer.
"""
import os
import random
import struct
import subprocess
import tempfile
import unittest

from test_vid2gba import Ima

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(HERE, "ffprobe"))
PW, PH = 160, 128


def has_demuxer():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " gbav " in out


class Model:
    """What the player does with a record, written from the format description."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.pages = [[0] * (PW * PH), [0] * (PW * PH)]
        self.cur = 0
        self.cb4 = [[0] * 4 for _ in range(256)]
        self.cb1 = [[0] * 4 for _ in range(256)]

    def picture(self, rec):
        flags = struct.unpack_from("<H", rec, 0)[0]
        p = 2
        for bit, cb in ((1, self.cb4), (2, self.cb1)):
            if flags & bit:
                n = struct.unpack_from("<H", rec, p)[0]
                p += 2
                for i in range(n):
                    cb[i] = list(struct.unpack_from("<4H", rec, p))
                    p += 8
        bw, bh = self.w // 4, self.h // 4
        nb = bw * bh
        types = rec[p:p + (nb + 3) // 4]
        pay = p + (nb + 3) // 4
        dst, ref = self.pages[self.cur ^ 1], self.pages[self.cur]
        for bi in range(nb):
            t = (types[bi // 4] >> (2 * (bi % 4))) & 3
            x0, y0 = (bi % bw) * 4, (bi // bw) * 4
            for y in range(4):
                for x in range(4):
                    o = (y0 + y) * PW + x0 + x
                    if t == 0:
                        dst[o] = ref[o]
                    elif t == 1:
                        dst[o] = self.cb1[rec[pay]][(y // 2) * 2 + x // 2]
                    elif t == 2:
                        q = (y // 2) * 2 + x // 2
                        dst[o] = self.cb4[rec[pay + q]][(y % 2) * 2 + x % 2]
                    else:
                        dst[o] = struct.unpack_from("<H", rec, pay)[0]
            pay += {0: 0, 1: 1, 2: 4, 3: 2}[t]
        self.cur ^= 1
        out = bytearray()
        for y in range(self.h):
            out += struct.pack("<%dH" % self.w, *dst[y * PW:y * PW + self.w])
        return bytes(out)


def record(rnd, w, h, key, ncb=None):
    """A random record: (bytes, flags)."""
    nb = (w // 4) * (h // 4)
    out = bytearray()
    flags = 3 if key else rnd.choice((0, 0, 1, 2, 3))
    out += struct.pack("<H", flags)
    n4 = n1 = 0
    for bit in (1, 2):
        if flags & bit:
            n = rnd.choice((1, 7, 40, 256)) if not key else rnd.choice((16, 256))
            if bit == 1:
                n4 = n
            else:
                n1 = n
            out += struct.pack("<H", n)
            for _ in range(n * 4):
                out += struct.pack("<H", rnd.randrange(32768))
    return out, flags


def finish_record(rnd, out, w, h, ncb4, ncb1):
    """Add the block types and payload, only referring to entries that exist."""
    nb = (w // 4) * (h // 4)
    types = [rnd.choice((0, 1, 2, 3)) for _ in range(nb)]
    tm = bytearray((nb + 3) // 4)
    for i, t in enumerate(types):
        tm[i // 4] |= t << (2 * (i % 4))
    out += tm
    for t in types:
        if t == 1:
            out.append(rnd.randrange(ncb1))
        elif t == 2:
            out += bytes(rnd.randrange(ncb4) for _ in range(4))
        elif t == 3:
            out += struct.pack("<H", rnd.randrange(32768))
    return bytes(out)


def video(rnd, w, h, vpf, nframes, ki, spv, pa=128, pd=128, audio=True, title=False):
    """A VID1 blob and what it has to decode to."""
    model = Model(w, h)
    recs, pics = [], []
    ncb4 = ncb1 = 0
    for f in range(nframes):
        key = f % ki == 0
        out, flags = record(rnd, w, h, key)
        if flags & 1:
            ncb4 = struct.unpack_from("<H", out, 2)[0]
        if flags & 2:
            off = 2 + (2 + 8 * ncb4 if flags & 1 else 0)
            ncb1 = struct.unpack_from("<H", out, off)[0]
        # a codebook of the other kind may not exist yet: make sure both do
        if ncb4 == 0 or ncb1 == 0:
            out = bytearray(struct.pack("<H", 3))
            for _ in range(2):
                out += struct.pack("<H", 8) + b"".join(struct.pack("<H", rnd.randrange(32768))
                                                       for _ in range(32))
            ncb4 = ncb1 = 8
        rec = finish_record(rnd, out, w, h, ncb4, ncb1)
        recs.append(rec)
        pics.append(model.picture(rec))
    nkeys = (nframes + ki - 1) // ki
    total = nframes * vpf * spv
    pcm, states, audio_bytes = [], [], b""
    if audio:
        raw = bytes(rnd.randrange(256) for _ in range((total + 4 * spv + 1) // 2))
        st = Ima()
        st.pred, st.index = 0, 0
        for i in range(total + 4 * spv):
            if i % (ki * vpf * spv) == 0 and i // (ki * vpf * spv) < nkeys:
                states.append((st.pred, st.index))
            pcm.append(st.decode((raw[i // 2] >> (4 * (i & 1))) & 15))
        audio_bytes = raw
        pcm = pcm[:total]
    hdr = 64
    ktab = hdr
    toff = ktab + 8 * nkeys
    ft = toff
    data_at = ft + 4 * nframes
    body = bytearray()
    offs = []
    for r in recs:
        offs.append(data_at + len(body))
        body += r
    aoff = 0
    if audio:
        while (data_at + len(body)) % 4:
            body.append(0)
        aoff = data_at + len(body)
        body += audio_bytes
    h_ = bytearray(b"VID1" + struct.pack("<HHBBHHH", w, h, vpf, 1 if audio else 0,
                                         spv if audio else 0, 0, ki))
    h_ += struct.pack("<II", nframes, nkeys)
    h_ += struct.pack("<IIII", ft, ktab, aoff, len(audio_bytes))
    h_ += struct.pack("<hhii", pa, pd, 0, 0)
    h_ += struct.pack("<III", 0, 0, 0)
    assert len(h_) == hdr
    keytab = b"".join(struct.pack("<IhBB", f * ki, *states[i], 0) if audio else
                      struct.pack("<IhBB", f * ki, 0, 0, 0) for i, f in enumerate(range(nkeys)))
    blob = bytes(h_) + keytab + b"".join(struct.pack("<I", o) for o in offs) + bytes(body)
    return dict(blob=blob, pics=pics, pcm=pcm, w=w, h=h, vpf=vpf, spv=spv, pa=pa, pd=pd,
                audio=audio, nframes=nframes)


def pad(b, n=256):
    return b + bytes((-len(b)) % n)


def container(videos):
    head = bytearray(b"GBAV" + struct.pack("<HH", 1, len(videos)))
    head += bytes(4 * len(videos))
    head = bytearray(pad(bytes(head)))
    out = bytearray(head)
    for i, v in enumerate(videos):
        struct.pack_into("<I", out, 8 + 4 * i, len(out))
        out += pad(v["blob"])
    return bytes(out)


def rom(videos, player=0x3000, decoy=True):
    p = bytearray(player)
    p[0xAC:0xB0] = b"GBAV"
    if decoy:
        p[0x400:0x408] = b"GBAV" + struct.pack("<HH", 0, 1)      # the player's own copy
        p[0x800:0x808] = b"GBAV" + struct.pack("<HH", 1, 1)      # a version that matches, no video
    return bytes(p) + container(videos)


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the gbav demuxer (FFMPEG)")
class Gbav(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        rnd = random.Random(33)
        cls.a = video(rnd, 24, 16, 4, 10, 4, 224)
        cls.b = video(rnd, 40, 24, 2, 5, 45, 304, pa=171, pd=256, audio=False)
        cls.c = video(rnd, 160, 128, 1, 3, 2, 176)
        cls.cart = rom([cls.a, cls.b, cls.c])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, data):
        p = os.path.join(self.tmp.name, "cart.gba")
        with open(p, "wb") as f:
            f.write(data)
        return p

    def ffmpeg(self, data, *pre, out):
        r = run([FFMPEG, "-nostdin", "-v", "error", *pre, "-i", self.path(data), *out, "-"])
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    def check_video(self, v, *pre):
        got = self.ffmpeg(self.cart, *pre,
                          out=("-map", "0:v", "-f", "rawvideo", "-pix_fmt", "bgr555le"))
        n = v["w"] * v["h"] * 2
        self.assertEqual(len(got), n * v["nframes"])
        for i, pic in enumerate(v["pics"]):
            self.assertEqual(got[i * n:(i + 1) * n], pic, "picture %d" % i)

    def check_audio(self, v, *pre):
        got = self.ffmpeg(self.cart, *pre, out=("-map", "0:a", "-f", "s16le"))
        n = len(got) // 2
        self.assertEqual(n, len(v["pcm"]))
        self.assertEqual(list(struct.unpack("<%dh" % n, got)), v["pcm"])

    def test_pictures(self):
        self.check_video(self.a)

    def test_audio_restarts_at_the_key_pictures(self):
        # 10 frames in intervals of 4: the last interval is half, padded and trimmed
        self.check_audio(self.a)

    def test_second_and_third_video(self):
        self.check_video(self.b, "-video", "1")
        self.check_video(self.c, "-video", "2")
        self.check_audio(self.c, "-video", "2")

    def test_stream_parameters(self):
        r = run([FFPROBE, "-v", "error", "-show_entries",
                 "stream=codec_name,width,height,avg_frame_rate,sample_rate,channels,"
                 "sample_aspect_ratio", "-of", "default=nw=1", self.path(self.cart)], text=True)
        for want in ("codec_name=gbav", "width=24", "height=16",
                     "avg_frame_rate=16777216/%d" % (280896 * 4),
                     "codec_name=vid2gba_audio", "sample_rate=%d" % round(224 * 16777216 / 280896),
                     "channels=1"):
            self.assertIn(want, r.stdout)

    def test_aspect_from_the_affine_parameters(self):
        r = run([FFPROBE, "-v", "error", "-select_streams", "v", "-show_entries",
                 "stream=sample_aspect_ratio", "-of", "default=nw=1:nk=1", "-video", "1",
                 self.path(self.cart)], text=True)
        self.assertEqual(r.stdout.strip(), "256:171")
        r = run([FFPROBE, "-v", "error", "-select_streams", "v", "-show_entries",
                 "stream=sample_aspect_ratio", "-of", "default=nw=1:nk=1", self.path(self.cart)],
                text=True)
        self.assertIn(r.stdout.strip(), ("N/A", "0:1", "1:1"))

    def test_video_without_audio_has_one_stream(self):
        r = run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_type", "-of", "csv=p=0",
                 "-video", "1", self.path(self.cart)], text=True)
        self.assertEqual(r.stdout.split(), ["video"])

    def test_found_without_naming_the_format(self):
        r = run([FFPROBE, "-v", "quiet", "-show_entries", "format=format_name", "-of",
                 "default=nw=1:nk=1", self.path(self.cart)], text=True)
        self.assertEqual(r.stdout.strip(), "gbav")

    def test_other_cartridges_are_left_alone(self):
        for data in (bytes(70000), rom([self.a], decoy=True)[:0x3000]):
            r = run([FFPROBE, "-v", "error", "-f", "gbav", "-i", self.path(data)])
            self.assertNotEqual(r.returncode, 0)

    def test_video_out_of_range(self):
        r = run([FFMPEG, "-nostdin", "-v", "error", "-video", "3", "-i", self.path(self.cart),
                 "-f", "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_bad_headers_are_refused(self):
        def poke(off, val, size=2):
            b = bytearray(self.cart)
            at = 0x3000 + 0x100 + off          # first video, after the 256 byte container head
            b[at:at + size] = val.to_bytes(size, "little")
            return bytes(b)
        for data in (poke(4, 22), poke(6, 0), poke(8, 0, 1), poke(16, 0, 4),
                     poke(24, 0x7FFFFFFF, 4)):
            r = run([FFMPEG, "-nostdin", "-v", "error", "-i", self.path(data), "-f", "null", "-"])
            self.assertNotEqual(r.returncode, 0)

    def test_unusable_audio_is_dropped(self):
        b = bytearray(self.cart)
        at = 0x3000 + 0x100 + 64 + 6                  # state index of the first key
        b[at] = 200                                   # not a step index
        r = run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_type", "-of", "csv=p=0",
                 self.path(bytes(b))], text=True)
        self.assertEqual(r.stdout.split(), ["video"])

    def test_damage_never_crashes(self):
        rnd = random.Random(8)
        for it in range(100):
            b = bytearray(self.cart)
            for _ in range(rnd.choice((1, 2, 4, 8, 16))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.5 else 0x3000 + rnd.randrange(600)
                b[pos] = rnd.randrange(256)
            if rnd.random() < 0.15:
                b = b[:rnd.randrange(0x3000, len(b))]
            for sel in ("0", "1", "2"):
                r = run([FFMPEG, "-nostdin", "-v", "error", "-video", sel, "-i",
                         self.path(bytes(b)), "-f", "null", "-"], timeout=30)
                self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)

    def test_short_records_are_errors_not_garbage(self):
        # every cut of the first record has to fail cleanly, none may decode
        v = self.a
        blob = bytearray(v["blob"])
        ft = struct.unpack_from("<I", blob, 24)[0]
        first = struct.unpack_from("<I", blob, ft)[0]
        second = struct.unpack_from("<I", blob, ft + 4)[0]
        for keep in (0, 1, 3, 9, (second - first) // 2):
            cut = bytearray(blob)
            struct.pack_into("<I", cut, ft + 4, first + keep)     # the second offset ends record 0
            data = rom([dict(v, blob=bytes(cut))])
            r = run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-i", self.path(data), "-map",
                     "0:v", "-f", "null", "-"])
            self.assertNotEqual(r.returncode, 0, "keep=%d" % keep)


if __name__ == "__main__":
    unittest.main()
