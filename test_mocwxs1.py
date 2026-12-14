#!/usr/bin/env python3
"""MobiClip wxs1 (the video of the Symbian demo clips and of the Windows Mobile and Palm OS
players): the mocwxs1 decoder, which is the mobiclip decoder with the P frame tables of the
phone players, and the wxs1 part of the moc3 demuxer.

The synthetic clips are one 16x16 key frame (a random bit string that happens to be a valid
key frame, found by search) followed by P frames in which every macroblock is a skip.  A skip
is the bits "1" and "1" with the tables of wxs1 and would be misread with the DS ones, so
the skip frames only decode to a copy of the key frame if the tables are the right ones.

The real clips are not in the repository.  Set WXS1_MOTOCROSS (the 01_*.bin of the Motocross
S60 package), WXS1_TREO700 (the autoplay.mo of the Windows Mobile package) and WXS1_TREO650
(the Mobiclip.mo of the Palm OS package) to check them against recorded md5s.  The first two
were also compared, frame by frame and bit for bit, with the pictures the players' own ARM
code makes (1197 and 2104 frames).  The Palm clip is 320 pixels wide and that code is built
for at most 256, so its md5 is the decoder's own output.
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

# a 16x16 key frame: key, moflex 0, table 0, quantizer 26, then bits that decode (62 bytes)
KEY16 = bytes.fromhex(
    "4b8dd2927c1442c30009a9257896c2f75fbcc5514505cd7dba3269df89e9ae8a"
    "31188d90ceb343bacda9af9cd816556c17fdcc5cce68714018b332c100b3")
# another one, so that a clip has two
KEY16B = bytes.fromhex(
    "798da844aa87245902615fff467bcfa4b07599dd8e3aa900259f70fa295ee7560f35d1931333af83"
    "56d167aed7cc04160febead182a91739fcfdf26c0071")
# a P frame, quantizer unchanged, one skip macroblock: bits 0, 1, 1, 1 in 16 bit words
SKIP16 = b"\x00\x70"


def make_file(w, h, pictures, rate=25 * 256, frames=None, audio=b"\xa5" * 60, flags=1):
    hdr_size = 240
    head = struct.pack("<4sI4sI", b"MOC3", hdr_size, b"wxs1", 8) + bytes(hdr_size - 16)
    body = struct.pack("<9I", w, h, rate, len(pictures) if frames is None else frames,
                       flags, 0, 0, 0x3273756d, 0x78)
    recs = b""
    prev = 0
    for i, pic in enumerate(pictures):
        rest = struct.pack("<I", len(pic)) + pic + audio
        recs += struct.pack("<IiiI", len(rest), -prev, 0, i) + rest
        prev = len(rest) + 16
    return head + body + recs + bytes(16)


def write(data):
    d = tempfile.TemporaryDirectory()
    p = os.path.join(d.name, "x.mo")
    with open(p, "wb") as f:
        f.write(data)
    return d, p


def decode(data):
    d, p = write(data)
    with d:
        return subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:v:0", "-fps_mode",
                               "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                              capture_output=True)


class Wxs1(unittest.TestCase):
    def test_skip_frames_repeat_the_key_frame(self):
        r = decode(make_file(16, 16, [KEY16, SKIP16, SKIP16, SKIP16]))
        self.assertEqual(r.returncode, 0, r.stderr)
        fs = 16 * 16 * 3
        self.assertEqual(len(r.stdout), 4 * fs)
        key = r.stdout[:fs]
        self.assertGreater(len(set(key)), 8)       # not a blank picture
        for i in range(1, 4):
            self.assertEqual(r.stdout[i * fs:(i + 1) * fs], key, i)

    def test_stream_properties(self):
        d, p = write(make_file(16, 16, [KEY16, SKIP16, SKIP16], rate=0x1800))
        with d:
            r = subprocess.run([FFPROBE, "-v", "error", "-count_frames", "-show_entries",
                                "stream=codec_name,width,height,r_frame_rate,nb_frames,nb_read_frames",
                                "-of", "default=nw=1", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        for line in ("codec_name=mocwxs1", "width=16", "height=16", "r_frame_rate=24/1",
                     "nb_frames=3", "nb_read_frames=3"):
            self.assertIn(line, r.stdout)

    def test_key_frames_are_flagged_by_their_first_bit(self):
        d, p = write(make_file(16, 16, [KEY16, SKIP16, SKIP16, KEY16B, SKIP16]))
        with d:
            r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "packet=flags,size",
                                "-of", "csv=p=0", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.split(), ["%d,K__" % len(KEY16), "2,___", "2,___",
                                            "%d,K__" % len(KEY16B), "2,___"])

    def test_seeking_goes_back_to_a_key_frame(self):
        data = make_file(16, 16, [KEY16, SKIP16, SKIP16, KEY16B, SKIP16, SKIP16])
        full = decode(data)
        self.assertEqual(full.returncode, 0, full.stderr)
        fs = 16 * 16 * 3
        self.assertEqual(len(full.stdout), 6 * fs)
        self.assertNotEqual(full.stdout[:fs], full.stdout[3 * fs:4 * fs])
        d, p = write(data)
        with d:
            for frame in (0, 1, 2, 3, 4, 5):
                r = subprocess.run([FFMPEG, "-v", "error", "-ss", "%f" % (frame / 25 + 0.001),
                                    "-i", p, "-map", "0:v:0", "-fps_mode", "passthrough",
                                    "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                                   capture_output=True)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout, full.stdout[frame * fs:], frame)

    def rotation(self, w, h):
        d, p = write(make_file(w, h, [KEY16]))
        with d:
            r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "stream_side_data=rotation",
                                "-of", "default=nw=1", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def test_portrait_clips_are_marked_as_turned_a_quarter(self):
        # the 176x208 clips of the phone players hold the film on its side; the pixels
        # are not touched, the display rotation says how to turn them upright
        self.assertEqual(self.rotation(16, 32), "rotation=90")
        self.assertEqual(self.rotation(16, 16), "")
        self.assertEqual(self.rotation(32, 16), "")

    def test_bad_header_is_refused(self):
        good = [KEY16]
        for kw in (dict(w=0, h=16), dict(w=17, h=16), dict(w=16, h=20), dict(w=4096, h=16),
                   dict(w=16, h=16, rate=0), dict(w=16, h=16, frames=0)):
            kw = dict(kw)
            w, h = kw.pop("w"), kw.pop("h")
            r = decode(make_file(w, h, good, **kw))
            self.assertNotEqual(r.returncode, 0, kw)
            self.assertIn(b"invalid wxs1 header", r.stderr)

    def test_wrong_record_chain_is_an_error_not_a_crash(self):
        data = bytearray(make_file(16, 16, [KEY16, SKIP16, SKIP16]))
        # the number of the second record
        second = 240 + 36 + 16 + 4 + len(KEY16) + 60
        struct.pack_into("<I", data, second + 12, 7)
        r = decode(bytes(data))
        self.assertGreaterEqual(r.returncode, 0)
        self.assertEqual(len(r.stdout), 16 * 16 * 3)    # the key frame came out

    def test_garbage_pictures_do_not_crash(self):
        rng = random.Random(5)
        for n in range(30):
            pics = [bytes(rng.getrandbits(8) for _ in range(rng.choice((2, 4, 20, 100, 400))))
                    for _ in range(4)]
            r = decode(make_file(32, 32, pics))
            self.assertGreaterEqual(r.returncode, 0, n)      # not killed by a signal

    def test_truncated_file_does_not_crash(self):
        data = make_file(16, 16, [KEY16, SKIP16, SKIP16])
        for cut in (250, 276, 292, 300, 330, len(data) - 40):
            r = decode(data[:cut])
            self.assertGreaterEqual(r.returncode, 0, cut)

    def test_real_clips(self):
        want = {
            "WXS1_MOTOCROSS": ((176, 208, 1197), "c5362dbc8e5fba74e200464f3ee14a51"),
            "WXS1_TREO700": ((240, 224, 2104), "85c00b1e57955b1035b97c7fbd00ca4e"),
            "WXS1_TREO650": ((320, 304, 2192), "8dd2da3a79ad29466d9836366e0515c2"),
        }
        ran = 0
        for var, ((w, h, n), md5) in want.items():
            p = os.environ.get(var)
            if not p or not os.path.exists(p):
                continue
            ran += 1
            r = subprocess.run([FFMPEG, "-v", "error", "-noautorotate", "-i", p, "-map", "0:v:0",
                                "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                               capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(r.stdout), w * h * 3 * n, var)
            self.assertEqual(hashlib.md5(r.stdout).hexdigest(), md5, var)
        if not ran:
            self.skipTest("WXS1_MOTOCROSS / WXS1_TREO700 / WXS1_TREO650 not set")


if __name__ == "__main__":
    unittest.main()
