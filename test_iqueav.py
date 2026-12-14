#!/usr/bin/env python3
"""The iQue AV Centre GBA ROM demuxer (layout from simontime/iquedec, BSD-3-Clause).

No iQue AV Centre ROM is available here, so these tests build ROMs with the layout iquedec
reads: a table of pointers to LZ77 pictures, a table of pointers to RGB555 palettes, and one
block of signed 8 bit audio. The expected pictures come from an independent Python LZ77 decoder
fed random token streams. Needs FFMPEG and FFPROBE; skipped without an iqueav demuxer.
"""
import os
import random
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(HERE, "ffprobe"))
BASE = 0x08000000
PIXELS = 240 * 160


def has_demuxer():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " iqueav " in out


def lz77_unpack(data):
    """GBA BIOS LZ77, the way iquedec's own decompress() does it (without running past the end)."""
    size = struct.unpack_from("<I", data)[0] >> 8
    out, p = bytearray(), 4
    while len(out) < size:
        flags = data[p]
        p += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> bit):
                tok = struct.unpack_from("<H", data, p)[0]
                p += 2
                dist = (((tok & 0x0F) << 8) | (tok >> 8)) + 1
                length = ((tok & 0xF0) >> 4) + 3
                for _ in range(min(length, size - len(out))):
                    out.append(out[-dist])
            else:
                out.append(data[p])
                p += 1
    return bytes(out)


def random_lz77(rnd, size=PIXELS):
    """A valid token stream for `size` bytes, with a mix of literals and matches."""
    out = bytearray(struct.pack("<I", 0x10 | (size << 8)))
    produced, flags, count, body = 0, 0, 0, bytearray()

    def flush():
        nonlocal flags, count, body
        if count:
            out.append(flags << (8 - count) & 255)
            out.extend(body)
        flags, count, body = 0, 0, bytearray()

    while produced < size:
        remaining = size - produced
        if produced >= 1 and remaining >= 3 and rnd.random() < 0.7:
            length = rnd.randrange(3, min(18, remaining) + 1)
            dist = rnd.randrange(1, min(4096, produced) + 1)
            tok = ((length - 3) << 4) | ((dist - 1) >> 8) | (((dist - 1) & 255) << 8)
            body += struct.pack("<H", tok)
            flags = flags << 1 | 1
            produced += length
        else:
            body.append(rnd.randrange(256))
            flags <<= 1
            produced += 1
        count += 1
        if count == 8:
            flush()
    flush()
    return bytes(out)


def rgb(c):
    return bytes(((c & 0x1F) << 3, ((c >> 5) & 0x1F) << 3, ((c >> 10) & 0x1F) << 3))


def build_rom(rnd, nframes, table_at, distinct=None, audio=None, audio_at=0, total=None):
    """A ROM image. `distinct` pictures are made and shared round robin by all the table entries;
    their data follows the two pointer tables."""
    distinct = distinct or nframes
    cursor = (table_at + 8 * nframes + 3) & ~3
    need = cursor + distinct * 44000 + 1024
    rom = bytearray(max(total or 0, need, audio_at + len(audio or b"")))
    pics = []
    for _ in range(distinct):
        lz = random_lz77(rnd)
        pal = [rnd.randrange(32768) for _ in range(256)]
        rom[cursor:cursor + len(lz)] = lz
        lz_at = cursor
        cursor = (cursor + len(lz) + 3) & ~3
        rom[cursor:cursor + 512] = struct.pack("<256H", *pal)
        pal_at = cursor
        cursor += 512
        pics.append((lz_at, pal_at, lz77_unpack(lz), pal))
    for i in range(nframes):
        lz_at, pal_at, _, _ = pics[i % distinct]
        struct.pack_into("<I", rom, table_at + 4 * i, BASE + lz_at)
        struct.pack_into("<I", rom, table_at + 4 * (nframes + i), BASE + pal_at)
    if audio:
        rom[audio_at:audio_at + len(audio)] = audio
    expected = []
    for i in range(nframes):
        px, pal = pics[i % distinct][2], pics[i % distinct][3]
        expected.append(b"".join(rgb(pal[v]) for v in px))
    return bytes(rom), expected


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the iqueav demuxer (FFMPEG)")
class IqueAv(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, data):
        p = os.path.join(self.tmp.name, "rom.gba")
        with open(p, "wb") as f:
            f.write(data)
        return p

    def ffmpeg(self, data, *pre, out=("-map", "0:v", "-f", "rawvideo", "-pix_fmt", "rgb24")):
        r = run([FFMPEG, "-nostdin", "-v", "error", "-f", "iqueav", *pre, "-i", self.path(data),
                 *out, "-"])
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout

    def test_pictures_match_the_model(self):
        rnd = random.Random(1)
        rom, want = build_rom(rnd, 24, 0x1000, distinct=6)
        got = self.ffmpeg(rom)
        self.assertEqual(len(got), len(want) * PIXELS * 3)
        for i, f in enumerate(want):
            self.assertEqual(got[i * len(f):(i + 1) * len(f)], f, "frame %d" % i)

    def test_audio_with_options(self):
        rnd = random.Random(2)
        audio = bytes(rnd.randrange(256) for _ in range(9000 * 3 + 123))
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=3, audio=audio, audio_at=0x300000,
                           total=0x400000)
        got = self.ffmpeg(rom, "-audio_offset", str(0x300000), "-audio_size", str(len(audio)),
                          out=("-map", "0:a", "-f", "s8"))
        self.assertEqual(got, audio)       # signed bytes in the ROM, signed bytes out

    def test_known_rom_layout_finds_its_audio(self):
        rnd = random.Random(3)
        audio = bytes(rnd.randrange(256) for _ in range(0xEB6C0))
        rom, _ = build_rom(rnd, 1606, 0xB0BFB8, distinct=3, audio=audio, audio_at=0xCE2C80,
                           total=0xCE2C80 + 0xEB6C0)
        got = self.ffmpeg(rom, out=("-map", "0:a", "-f", "s8"))
        self.assertEqual(got, audio)
        r = run([FFPROBE, "-v", "error", "-f", "iqueav", "-count_packets", "-select_streams",
                 "v", "-show_entries", "stream=nb_read_packets,width,height,pix_fmt,r_frame_rate",
                 "-of", "default=nw=1", self.path(rom)], text=True)
        for want in ("nb_read_packets=1606", "width=240", "height=160", "pix_fmt=pal8",
                     "r_frame_rate=15/1"):
            self.assertIn(want, r.stdout)

    def test_unknown_layout_has_no_audio_without_options(self):
        rnd = random.Random(4)
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=2, audio=b"\x01" * 5000, audio_at=0x300000,
                           total=0x400000)
        r = run([FFPROBE, "-v", "error", "-f", "iqueav", "-show_entries", "stream=codec_type",
                 "-of", "csv=p=0", self.path(rom)], text=True)
        self.assertEqual(r.stdout.split(), ["video"])

    def test_frame_rate_option(self):
        rnd = random.Random(5)
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=2)
        r = run([FFPROBE, "-v", "error", "-f", "iqueav", "-framerate", "10", "-show_entries",
                 "stream=r_frame_rate", "-of", "csv=p=0", self.path(rom)], text=True)
        self.assertEqual(r.stdout.strip(), "10/1")

    def test_short_runs_and_random_data_are_not_a_table(self):
        rnd = random.Random(6)
        rom, _ = build_rom(rnd, 8, 0x1000, distinct=2)      # fewer than 16 pictures
        r = run([FFMPEG, "-nostdin", "-v", "error", "-f", "iqueav", "-i", self.path(rom), "-f",
                 "null", "-"])
        self.assertNotEqual(r.returncode, 0)
        junk = bytes(rnd.randrange(256) for _ in range(200000))
        r = run([FFMPEG, "-nostdin", "-v", "error", "-f", "iqueav", "-i", self.path(junk), "-f",
                 "null", "-"])
        self.assertNotEqual(r.returncode, 0)

    def test_not_claimed_without_the_format_flag(self):
        rnd = random.Random(7)
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=2)
        r = run([FFPROBE, "-v", "quiet", "-show_entries", "format=format_name", "-of",
                 "default=nw=1:nk=1", self.path(rom)], text=True)
        self.assertNotEqual(r.stdout.strip(), "iqueav")

    def test_damaged_picture_is_an_error_not_a_crash(self):
        rnd = random.Random(8)
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=1)
        lz_at = struct.unpack_from("<I", rom, 0x1000)[0] - BASE
        b = bytearray(rom)
        # a match that reaches back before the start of the picture
        b[lz_at + 4] = 0xC0
        b[lz_at + 5:lz_at + 7] = struct.pack("<H", 0x0F | (0xFF << 8))
        # ffmpeg itself only logs a demuxing error and stops; -xerror makes it the exit status
        r = run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-f", "iqueav", "-i",
                 self.path(bytes(b)), "-f", "null", "-"])
        self.assertIn(b"Damaged picture 0", r.stderr)
        self.assertGreater(r.returncode, 0)

    def test_damage_never_crashes(self):
        rnd = random.Random(9)
        rom, _ = build_rom(rnd, 20, 0x1000, distinct=3)
        for it in range(80):
            b = bytearray(rom)
            for _ in range(rnd.choice((1, 4, 16, 64))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.5 else rnd.randrange(0x1000, 0x1100)
                b[pos] = rnd.randrange(256)
            r = run([FFMPEG, "-nostdin", "-v", "error", "-f", "iqueav", "-i", self.path(bytes(b)),
                     "-f", "null", "-"], timeout=30)
            self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)


if __name__ == "__main__":
    unittest.main()
