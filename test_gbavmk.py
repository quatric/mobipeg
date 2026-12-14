#!/usr/bin/env python3
"""VMKFS cartridges (Falko-toolis/gba-video-maker, BigChat88/GBAVideoGenerator) are read.

None of those tools was run (and no cartridge they wrote is available), so these tests build ROMs
with the layout in doc/gbavmk.md and compare ffmpeg's output with a Python model: palettes, raw and
LZ77 pictures, PCM and ADPCM audio, default sizes, the large-ROM layout, entry selection.
Needs FFMPEG and FFPROBE; skipped without a gbavmk demuxer.
"""
import os
import random
import struct
import subprocess
import tempfile
import unittest

from test_iqueav import lz77_unpack, random_lz77
from test_vid2gba import Ima, expand

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(HERE, "ffprobe"))


def has_demuxer():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " gbavmk " in out


def adpcm_model(data, spv):
    out, block = [], 4 + spv // 2
    for i in range(0, len(data), block):
        blk = data[i:i + block]
        st = Ima()
        st.pred, st.index = struct.unpack("<hB", blk[:3])
        for j in range(spv):
            out.append(st.decode((blk[4 + j // 2] >> (4 * (j & 1))) & 15))
    return out


def video_entry(rnd, name, w, h, vpf, nframes, spv, compressed, adpcm, size_in_entry=True):
    """Entry data plus what a decoder must produce: RGB24 frames and the audio."""
    dw, dh = (w or 120), (h or 80)
    frames, shown = [], []
    for _ in range(nframes):
        pal = [rnd.randrange(32768) for _ in range(256)]
        if compressed:
            lz = random_lz77(rnd, dw * dh)
            px = lz77_unpack(lz)
            blob = struct.pack("<256H", *pal) + lz
            blob += bytes((-len(blob)) % 4)
        else:
            px = bytes(rnd.randrange(256) for _ in range(dw * dh))
            blob = struct.pack("<256H", *pal) + px
        frames.append(blob)
        shown.append(b"".join(expand(pal[v]) for v in px))
    dspv = spv or 304
    if adpcm:
        audio = b"".join(struct.pack("<hBB", rnd.randrange(-20000, 20000), rnd.randrange(60), 0) +
                         bytes(rnd.randrange(256) for _ in range(dspv // 2))
                         for _ in range(nframes * vpf))
        pcm = adpcm_model(audio, dspv)
    else:
        audio = bytes(rnd.randrange(256) for _ in range(nframes * vpf * dspv))
        pcm = [b - 256 if b > 127 else b for b in audio]
    if compressed:
        offs, pos = [], 4 * (nframes + 1)
        for f in frames:
            offs.append(pos)
            pos += len(f)
        offs.append(pos)
        data = struct.pack("<%dI" % (nframes + 1), *offs) + b"".join(frames) + audio
    else:
        data = b"".join(frames) + audio
    flags = (1 if compressed else 0) | (4 if adpcm else 0)
    return dict(type=2, name=name, vpf=vpf, nframes=nframes, w=w, h=h, spv=spv, flags=flags,
                data=data, shown=shown, pcm=pcm, dw=dw, dh=dh, dspv=dspv)


def other_entry(type_, name, data):
    return dict(type=type_, name=name, vpf=0, nframes=0, w=0, h=0, spv=0, flags=0, data=data)


def filesystem(entries):
    off = (16 + 64 * len(entries) + 3) & ~3
    fs = bytearray(b"VMKFS01\0" + struct.pack("<II", 1, len(entries)))
    body = bytearray()
    for e in entries:
        fs += struct.pack("<I32sIIIIIII", e["type"], e["name"].encode(), off + len(body),
                          len(e["data"]), e["vpf"], e["nframes"], 0,
                          (e["w"] << 16) | e["h"], (e["spv"] << 16) | e["flags"])
        body += e["data"] + bytes((-len(e["data"])) % 4)
    return bytes(fs) + bytes(off - len(fs)) + bytes(body)


def rom(entries, fs_at=0x7400):
    r = bytearray(fs_at)
    r[0xA0:0xAC] = b"VIDEO MAKER "
    r[0xAC:0xB0] = b"VMKA"
    return bytes(r) + filesystem(entries)


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the gbavmk demuxer (FFMPEG)")
class Gbavmk(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        rnd = random.Random(21)
        cls.a = video_entry(rnd, "Clip A", 24, 16, 2, 9, 152, False, False)
        cls.b = video_entry(rnd, "Clip B", 40, 24, 3, 7, 228, True, True)
        cls.d = video_entry(rnd, "Default", 0, 0, 1, 3, 0, False, False)
        cls.cart = rom([other_entry(0, "Pic", bytes(500)), cls.a, other_entry(1, "Song", bytes(900)),
                        cls.b, cls.d])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, data):
        p = os.path.join(self.tmp.name, "cart.gba")
        with open(p, "wb") as f:
            f.write(data)
        return p

    def ffmpeg(self, data, *pre, out=("-map", "0:v", "-f", "rawvideo", "-pix_fmt", "rgb24")):
        r = run([FFMPEG, "-nostdin", "-v", "error", *pre, "-i", self.path(data), *out, "-"])
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    def check_video(self, data, e, *pre):
        got = self.ffmpeg(data, *pre)
        n = e["dw"] * e["dh"] * 3
        self.assertEqual(len(got), n * len(e["shown"]))
        for i, f in enumerate(e["shown"]):
            self.assertEqual(got[i * n:(i + 1) * n], f, "frame %d" % i)

    def test_raw_pictures_and_pcm_audio(self):
        self.check_video(self.cart, self.a)
        got = self.ffmpeg(self.cart, out=("-map", "0:a", "-f", "s8"))
        self.assertEqual(list(struct.unpack("%db" % len(got), got)), self.a["pcm"])

    def test_lz77_pictures_and_adpcm_audio(self):
        self.check_video(self.cart, self.b, "-entry", "1")
        got = self.ffmpeg(self.cart, "-entry", "1", out=("-map", "0:a", "-f", "s16le"))
        n = len(got) // 2
        self.assertEqual(n, len(self.b["pcm"]))
        self.assertEqual(list(struct.unpack("<%dh" % n, got)), self.b["pcm"])

    def test_default_size_and_sample_rate(self):
        self.check_video(self.cart, self.d, "-entry", "2")      # 0 means 120x80 and 304 per VBlank
        r = run([FFPROBE, "-v", "error", "-show_entries", "stream=width,height,sample_rate",
                 "-of", "default=nw=1", "-entry", "2", self.path(self.cart)], text=True)
        for want in ("width=120", "height=80", "sample_rate=%d" % round(304 * 16777216 / 280896)):
            self.assertIn(want, r.stdout)

    def test_stream_parameters(self):
        r = run([FFPROBE, "-v", "error", "-show_entries",
                 "stream=codec_name,width,height,avg_frame_rate,sample_rate,channels:format_tags=title",
                 "-of", "default=nw=1", self.path(self.cart)], text=True)
        for want in ("codec_name=rawvideo", "width=24", "height=16", "avg_frame_rate=16777216/561792",
                     "codec_name=pcm_s8", "sample_rate=%d" % round(152 * 16777216 / 280896),
                     "channels=1", "TAG:title=Clip A"):
            self.assertIn(want, r.stdout)
        r = run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_name,avg_frame_rate",
                 "-of", "default=nw=1", "-entry", "1", self.path(self.cart)], text=True)
        self.assertIn("codec_name=vid2gba_audio", r.stdout)
        self.assertIn("avg_frame_rate=16777216/842688", r.stdout)

    def test_entry_out_of_range(self):
        r = run([FFMPEG, "-nostdin", "-v", "error", "-entry", "3", "-i", self.path(self.cart),
                 "-f", "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_found_without_naming_the_format(self):
        r = run([FFPROBE, "-v", "quiet", "-show_entries", "format=format_name", "-of",
                 "default=nw=1:nk=1", self.path(self.cart)], text=True)
        self.assertEqual(r.stdout.strip(), "gbavmk")

    def test_large_rom_layout(self):
        # the large-ROM layout: loader, player image, then the file system at 0x42000
        big = rom([self.a], fs_at=0x42000)
        self.check_video(big, self.a)

    def test_not_taken_without_the_magic_or_off_boundary(self):
        for data in (bytes(70000), rom([self.a])[:0x7400] + b"x" + rom([self.a])[0x7400:]):
            r = run([FFPROBE, "-v", "error", "-f", "gbavmk", "-i", self.path(data)])
            self.assertNotEqual(r.returncode, 0)

    def test_bad_entry_fields_are_refused(self):
        for fix in (lambda e: e.update(w=22),            # a width that is not a multiple of 4
                    lambda e: e.update(nframes=0),
                    lambda e: e.update(vpf=0)):
            e = dict(self.a)
            fix(e)
            r = run([FFMPEG, "-nostdin", "-v", "error", "-i", self.path(rom([e])), "-f", "null",
                     "-"])
            self.assertNotEqual(r.returncode, 0)

    def test_audio_that_does_not_fit_is_dropped(self):
        e = dict(self.a)
        e["data"] = e["data"][:9 * (512 + 24 * 16) + 100]      # shorter than one frame of audio
        r = run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_type", "-of", "csv=p=0",
                 self.path(rom([e]))], text=True)
        self.assertEqual(r.stdout.split(), ["video"])

    def test_damaged_picture_is_an_error(self):
        e = dict(self.b)
        e["data"] = bytearray(e["data"])
        first = struct.unpack_from("<I", e["data"], 0)[0]
        e["data"][first + 512 + 4] = 0xC0               # a match before anything was written
        e["data"][first + 512 + 5:first + 512 + 7] = struct.pack("<H", 0x0F | (0xFF << 8))
        e["data"] = bytes(e["data"])
        r = run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-i", self.path(rom([e])), "-map",
                 "0:v", "-f", "null", "-"])
        self.assertIn(b"Damaged picture 0", r.stderr)
        self.assertGreater(r.returncode, 0)

    def test_damage_never_crashes(self):
        rnd = random.Random(5)
        for it in range(100):
            b = bytearray(self.cart)
            for _ in range(rnd.choice((1, 2, 4, 8, 16))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.5 else 0x7400 + rnd.randrange(400)
                b[pos] = rnd.randrange(256)
            if rnd.random() < 0.15:
                b = b[:rnd.randrange(0x7400, len(b))]
            for entry in ("0", "1"):
                r = run([FFMPEG, "-nostdin", "-v", "error", "-entry", entry, "-i",
                         self.path(bytes(b)), "-f", "null", "-"], timeout=30)
                self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)


if __name__ == "__main__":
    unittest.main()
