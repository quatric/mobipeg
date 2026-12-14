#!/usr/bin/env python3
"""MobiClip vxs1 (the Jetski clip of the Symbian demos): the mocvxs1 decoder, which runs the
GBA Video "VXGB" frame decoder on the 16 bit little endian words of each record, and the vxs1
part of the moc3 demuxer.

The synthetic clips are 16x16 pictures made of random byte strings that the decoder accepts
(found by search); the md5 of the picture they decode to is the decoder's own.  The real clip
is not in the repository: set VXS1_JETSKI to the 01_*.bin of the Jetski S60 package to check
all its 1014 frames against the md5 of the output, which was compared, frame by frame and bit
for bit, with the pictures the player's own ARM code makes.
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

# 16x16 pictures at quantizer 28, as the bit strings the decoder reads
PICTURES = [bytes.fromhex(h) for h in (
    "4d4c0358be98accd1dde759c",
    "08ac7aa1becc4b0ee85c97031889afa7",
    "1a32302520909d483c261c8661056630e0d6b52372ae0aad",
    "1d8c4a1469675cbaf26f29f2",
)]
MD5_SYNTHETIC = "afb09b8ba1b33a60c8b72d22070cef70"


def words(bits):
    """the bit string as the 16 bit little endian words of a record"""
    return b"".join(bits[i + 1:i + 2] + bits[i:i + 1] for i in range(0, len(bits), 2))


def make_file(w, h, pictures, rate=25 * 256, frames=None, quant=28, audio=b"\xa5" * 60):
    hdr_size = 240
    head = struct.pack("<4sI4sI", b"MOC3", hdr_size, b"vxs1", 8) + bytes(hdr_size - 16)
    body = struct.pack("<10I", w, h, rate, len(pictures) if frames is None else frames,
                       0x501, 0, 0, quant, 0x3173756d, 0x118)
    recs = b""
    prev = 0
    for i, pic in enumerate(pictures):
        rest = struct.pack("<I", len(pic)) + words(pic) + audio
        recs += struct.pack("<IiiI", len(rest), -prev, 0, i) + rest
        prev = len(rest) + 16
    return head + body + recs + bytes(16)


def write(data):
    d = tempfile.TemporaryDirectory()
    p = os.path.join(d.name, "x.mo")
    with open(p, "wb") as f:
        f.write(data)
    return d, p


def decode(data, *extra):
    d, p = write(data)
    with d:
        return subprocess.run([FFMPEG, "-v", "error", *extra, "-i", p, "-map", "0:v:0",
                               "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24",
                               "-"], capture_output=True)


class Vxs1(unittest.TestCase):
    def test_synthetic_clip_decodes_to_known_pictures(self):
        r = decode(make_file(16, 16, PICTURES))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 4 * 16 * 16 * 3)
        self.assertEqual(hashlib.md5(r.stdout).hexdigest(), MD5_SYNTHETIC)

    def test_the_quantizer_is_the_one_of_the_header(self):
        a = decode(make_file(16, 16, PICTURES, quant=28))
        b = decode(make_file(16, 16, PICTURES, quant=30))
        self.assertEqual(b.returncode, 0, b.stderr)
        self.assertNotEqual(a.stdout, b.stdout)

    def test_stream_properties(self):
        d, p = write(make_file(16, 16, PICTURES, rate=0x1800))
        with d:
            r = subprocess.run([FFPROBE, "-v", "error", "-count_frames", "-show_entries",
                                "stream=codec_name,width,height,r_frame_rate,nb_frames,nb_read_frames",
                                "-of", "default=nw=1", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        for line in ("codec_name=mocvxs1", "width=16", "height=16", "r_frame_rate=24/1",
                     "nb_frames=4", "nb_read_frames=4"):
            self.assertIn(line, r.stdout)

    def test_only_the_first_packet_is_a_key_frame(self):
        d, p = write(make_file(16, 16, PICTURES))
        with d:
            r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "packet=flags,size",
                                "-of", "csv=p=0", p], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.split(), ["12,K__", "16,___", "24,___", "12,___"])

    def test_seeking_restarts_at_the_first_frame(self):
        data = make_file(16, 16, PICTURES)
        full = decode(data)
        fs = 16 * 16 * 3
        for frame in range(4):
            r = decode(data, "-ss", "%f" % (frame / 25 + 0.001))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout, full.stdout[frame * fs:], frame)

    def rotation(self, w, h):
        d, p = write(make_file(w, h, PICTURES))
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
        for kw, text in ((dict(w=0, h=16), b"invalid vxs1 header"),
                         (dict(w=17, h=16), b"invalid vxs1 header"),
                         (dict(w=16, h=20), b"invalid vxs1 header"),
                         (dict(w=16, h=16, rate=0), b"invalid vxs1 header"),
                         (dict(w=16, h=16, frames=0), b"invalid vxs1 header"),
                         (dict(w=16, h=16, quant=0), b"invalid vxs1 quantizer"),
                         (dict(w=16, h=16, quant=256), b"invalid vxs1 quantizer"),
                         (dict(w=272, h=16), None),     # wider than the 256 pitch of the codec
                         (dict(w=16, h=272), None),
                         (dict(w=16, h=16, quant=250), None)):    # no such quantizer
            kw = dict(kw)
            w, h = kw.pop("w"), kw.pop("h")
            r = decode(make_file(w, h, PICTURES, **kw))
            self.assertNotEqual(r.returncode, 0, (w, h, kw))
            if text:
                self.assertIn(text, r.stderr)

    def test_wrong_record_number_is_an_error_not_a_crash(self):
        data = bytearray(make_file(16, 16, PICTURES))
        second = 240 + 40 + 16 + 4 + len(PICTURES[0]) + 60
        struct.pack_into("<I", data, second + 12, 7)
        r = decode(bytes(data))
        self.assertGreaterEqual(r.returncode, 0)
        self.assertEqual(len(r.stdout), 16 * 16 * 3)    # the first picture came out

    def test_garbage_pictures_do_not_crash(self):
        rng = random.Random(5)
        for n in range(30):
            pics = [bytes(rng.getrandbits(8) for _ in range(rng.choice((2, 4, 20, 100, 400))))
                    for _ in range(4)]
            r = decode(make_file(32, 32, pics))
            self.assertGreaterEqual(r.returncode, 0, n)      # not killed by a signal

    def test_truncated_file_does_not_crash(self):
        data = make_file(16, 16, PICTURES)
        for cut in (250, 276, 292, 300, 330, len(data) - 40):
            r = decode(data[:cut])
            self.assertGreaterEqual(r.returncode, 0, cut)

    def test_real_clip(self):
        p = os.environ.get("VXS1_JETSKI")
        if not p or not os.path.exists(p):
            self.skipTest("VXS1_JETSKI not set")
        r = subprocess.run([FFMPEG, "-v", "error", "-noautorotate", "-i", p, "-map", "0:v:0",
                            "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                           capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 176 * 208 * 3 * 1014)
        self.assertEqual(hashlib.md5(r.stdout).hexdigest(), "49c2c98867361f9e2e1488bfa921899e")


if __name__ == "__main__":
    unittest.main()
