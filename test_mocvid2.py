#!/usr/bin/env python3
"""MobiClip vid2 (MOC3 files with the tag "vid2"): the vid2 part of the moc3 demuxer.

The picture codec is the one of the vid3 ringtones (mocvid3, see test_mocvid3.py), so the
files here are built from pictures that need no model: a block tree of copies of an
all-zero previous picture.  The real clip (MexicoSmall.mo of the Mobiclip site, 168x208,
372 pictures and its mus1 sound) is not in the repository: set MOC3_VID2 to it to check
the pictures and the sound against recorded md5s.
"""
import hashlib
import json
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))
SAMPLE = os.environ.get("MOC3_VID2")


def make_vid2(w, h, n, audio=0):
    """n pictures of copies of the first (all zero) one, no sound unless audio is set"""
    blocks = (w // 8) * (h // 8)
    stream = b"\0" * (4 * ((2 * blocks + 1 + 31) // 32))     # first bit unused, 00 = copy
    pic = struct.pack("<II", 0, 0) + stream
    snd = (struct.pack("<I", 80) + bytes(80)) if audio else b""
    size = 4 + len(pic) + len(snd)                            # record length less 12
    records, off = b"", 0
    for i in range(n):
        rec = struct.pack("<iiII", size, -off, size + 12, len(pic)) + pic + snd
        assert len(rec) == size + 12
        records += rec
        off += size + 12
    head = b"MOC3" + struct.pack("<I", 240) + b"vid2" + struct.pack("<I", 8) + bytes(224)
    end = 0xf0 + 24 + len(records)
    words = struct.pack("<6I", w, h, 545, end - 280, 9960, 1536 if audio else 0)
    return head + words + records + bytes(16)


def run(data, *args):
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "x.mo")
        with open(p, "wb") as f:
            f.write(data)
        return subprocess.run([FFMPEG, "-v", "error", "-i", p, *args], capture_output=True)


def probe(data):
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "x.mo")
        with open(p, "wb") as f:
            f.write(data)
        r = subprocess.run([FFPROBE, "-v", "error", "-show_entries",
                            "stream=codec_name,width,height,r_frame_rate,sample_rate:stream_side_data=rotation",
                            "-of", "json", p], capture_output=True)
    return json.loads(r.stdout or b"{}").get("streams", [])


class Vid2(unittest.TestCase):
    def test_pictures(self):
        r = run(make_vid2(16, 8, 5), "-map", "0:v:0", "-f", "rawvideo", "-")
        self.assertEqual(r.stderr, b"")
        self.assertEqual(r.stdout, bytes(16 * 8 * 2 * 5))

    def test_probe(self):
        st = probe(make_vid2(16, 8, 3))
        self.assertEqual(len(st), 1)
        self.assertEqual((st[0]["codec_name"], st[0]["width"], st[0]["height"], st[0]["r_frame_rate"]),
                         ("mocvid3", 16, 8, "25/1"))
        self.assertNotIn("side_data_list", st[0])

    def test_portrait_picture_is_turned_back(self):
        st = probe(make_vid2(8, 16, 3))
        self.assertEqual(st[0]["side_data_list"][0]["rotation"], 90)

    def test_sound(self):
        st = probe(make_vid2(16, 8, 4, audio=1))
        self.assertEqual([s["codec_name"] for s in st], ["mocvid3", "mocmus1"])
        self.assertEqual(st[1]["sample_rate"], "16000")
        r = run(make_vid2(16, 8, 4, audio=1), "-map", "0:a:0", "-f", "s16le", "-")
        self.assertEqual(r.stderr, b"")
        self.assertEqual(len(r.stdout), 4 * 2 * 256 * 2)       # 80 bytes are two blocks

    def test_trailer_is_not_a_picture(self):
        # the bytes after the last record look like a record head but end beyond the trailer
        data = bytearray(make_vid2(16, 8, 3))
        data[-16:] = struct.pack("<iiII", 40, 0, 52, 12)
        r = run(bytes(data), "-map", "0:v:0", "-f", "rawvideo", "-")
        self.assertEqual(len(r.stdout), 16 * 8 * 2 * 3)

    def test_bad_headers_are_refused(self):
        for w, h in ((0, 8), (13, 8), (16, 12), (248, 8), (16, 0)):
            r = run(make_vid2(w, h, 2), "-f", "null", "-")
            self.assertNotEqual(r.returncode, 0, (w, h))

    def test_truncated_and_damaged_files_do_not_crash(self):
        data = make_vid2(16, 8, 6, audio=1)
        for cut in range(0, len(data), 7):
            self.assertGreaterEqual(run(data[:cut], "-f", "null", "-").returncode, 0, cut)
        for i in range(0xf0, len(data), 5):
            bad = bytearray(data)
            bad[i] ^= 0xa5
            self.assertGreaterEqual(run(bytes(bad), "-f", "null", "-").returncode, 0, i)


@unittest.skipUnless(SAMPLE and os.path.exists(SAMPLE), "set MOC3_VID2 to MexicoSmall.mo")
class Sample(unittest.TestCase):
    def test_pictures_and_sound(self):
        with open(SAMPLE, "rb") as f:
            data = f.read()
        self.assertEqual(hashlib.md5(data).hexdigest(), "afff5eda16cda89696a95c730e001b24")
        r = run(data, "-map", "0:v:0", "-f", "md5", "-")
        self.assertEqual(r.stdout.decode().strip(), "MD5=5d6c887126a14fa5217a7bdb34fc1d1c")
        r = run(data, "-map", "0:a:0", "-f", "s16le", "-")
        self.assertEqual(len(r.stdout), 476160)
        self.assertEqual(hashlib.md5(r.stdout).hexdigest(), "2a855d1e195dd2247669b60156624bab")
        st = probe(data)
        self.assertEqual((st[0]["width"], st[0]["height"]), (168, 208))

    def test_372_pictures(self):
        r = subprocess.run([FFPROBE, "-v", "error", "-count_packets", "-select_streams", "v",
                            "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0", SAMPLE],
                           capture_output=True)
        self.assertEqual(r.stdout.decode().strip(), "372")


if __name__ == "__main__":
    unittest.main()
