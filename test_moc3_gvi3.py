#!/usr/bin/env python3
"""MOC3 gvi3 clips are Em-Flash movies, like fla2/fla3, and decode through emflash.

They used to be handed to the mobiclip decoder as a raw bitstream. The files here are
built in the test (a one-frame movie with a background colour), so only an ffmpeg
(FFMPEG, as for encode.py) is needed.
"""
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))

BG = (0x99, 0x99, 0x66)


def scramble(body, seed):
    """The 32-bit Galois LFSR (polynomial 0xA3000000) the payload is XORed with."""
    out = bytearray(body)
    r = seed
    for i in range(0, len(out) - 3, 4):
        struct.pack_into("<I", out, i, struct.unpack_from("<I", out, i)[0] ^ r)
        r = (0xA3000000 ^ (r >> 1)) if r & 1 else r >> 1
    return bytes(out)


def make_moc3(tag, hdr_size=240, size_px=(141, 166), seed=0x18788628):
    # SWF body: frame count, SetBackgroundColor, ShowFrame, End, padded to 4 bytes
    body = struct.pack("<H", 1) + struct.pack("<H", (9 << 6) | 3) + bytes(BG)
    body += struct.pack("<H", 1 << 6) + struct.pack("<H", 0)
    body += bytes(-len(body) % 4)
    stage = struct.pack("<hhH", size_px[0] * 20, size_px[1] * 20, 12 << 8)   # twips, rate 8.8
    head = struct.pack("<4sI4sI", b"MOC3", hdr_size, tag, 8)                 # 16 byte prologue
    head += bytes(hdr_size - 16) + stage                                      # licence blob, stage
    head += bytes(hdr_size + 8 - len(head))
    head += struct.pack("<II", len(body), seed)                               # size, LFSR seed
    assert len(head) == 16 + hdr_size
    return head + scramble(body, seed)


def run(args):
    return subprocess.run(args, capture_output=True)


def has_demuxer():
    try:
        out = run([FFMPEG, "-hide_banner", "-demuxers"]).stdout.decode()
    except OSError:
        return False
    return " moc3 " in out


@unittest.skipUnless(has_demuxer(), "needs an ffmpeg with the moc3 demuxer (FFMPEG)")
class Gvi3(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def write(self, tag, **kw):
        path = os.path.join(self.tmp.name, tag.decode() + ".mo")
        with open(path, "wb") as f:
            f.write(make_moc3(tag, **kw))
        return path

    def stream(self, path):
        out = run([FFPROBE, "-v", "error", "-select_streams", "v:0", "-show_entries",
                   "stream=codec_name,width,height", "-of", "csv=p=0", path]).stdout.decode()
        return out.strip()

    def first_pixel(self, path):
        r = run([FFMPEG, "-nostdin", "-v", "error", "-i", path, "-map", "0:v:0", "-frames:v", "1",
                 "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
        self.assertEqual(r.returncode, 0, r.stderr.decode())
        return tuple(r.stdout[:3])

    def test_gvi3_is_emflash_not_mobiclip(self):
        self.assertEqual(self.stream(self.write(b"gvi3")), "emflash,141,166")

    def test_gvi3_renders_like_fla2(self):
        g = self.write(b"gvi3")
        f = self.write(b"fla2")
        self.assertEqual(self.stream(g), self.stream(f))
        self.assertEqual(self.first_pixel(g), BG)
        self.assertEqual(self.first_pixel(g), self.first_pixel(f))

    def test_header_size_is_read_not_assumed(self):
        # gvi3 files in the wild have 284..308 byte header regions
        for hdr in (284, 296, 308):
            self.assertEqual(self.stream(self.write(b"gvi3", hdr_size=hdr)), "emflash,141,166")


if __name__ == "__main__":
    unittest.main()
