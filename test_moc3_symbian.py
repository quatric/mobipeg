#!/usr/bin/env python3
"""MOC3 clips of the Symbian players whose codecs only exist as ARM code (fvhd video,
mus1/mus2 music, and the mus types of MOA3 files). The demuxer names them and
refuses with a reason instead of handing garbage to the Mobiclip decoder. Files are built
in the test; only FFMPEG and FFPROBE are needed.
"""
import os
import struct
import subprocess
import tempfile
import unittest
HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))
def make(magic, tag, hdr_size=240, payload=b"\x01" * 64):
    head = struct.pack("<4sI4sI", magic, hdr_size, tag, 8) + bytes(hdr_size - 8)
    head += struct.pack("<II", len(payload), 0x1234)
    assert len(head) == 16 + hdr_size
    return head + payload
class SymbianTags(unittest.TestCase):
    def probe(self, data):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.mo")
            with open(p, "wb") as f:
                f.write(data)
            r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "format=format_name", p],
                               capture_output=True, text=True)
        return r.returncode, r.stderr + r.stdout
    def test_unimplemented_tags_are_named_and_refused(self):
        for magic, tag in ((b"MOC3", b"fvhd"),
                           (b"MOA3", b"mus1"), (b"MOA3", b"Mus2")):
            rc, out = self.probe(make(magic, tag))
            self.assertNotEqual(rc, 0, (magic, tag))
            self.assertIn("is recognised, but its codec is not implemented", out, (magic, tag))
            self.assertIn(tag.decode(), out)
    def test_mor3_magic_is_accepted_by_the_probe(self):
        # the probe finds the format: vid3 clips are decoded (test_mocvid3.py), a header
        # that is not a vid3 header gets a message from moc3 and not "invalid data"
        rc, out = self.probe(make(b"MOR3", b"vid3"))
        self.assertNotEqual(rc, 0)
        self.assertIn("invalid vid3 header", out)
    def test_wxs1_magic_is_accepted_by_the_probe(self):
        # wxs1 clips are decoded (test_mocwxs1.py); a header that is not a wxs1 header gets a
        # message from moc3
        rc, out = self.probe(make(b"MOC3", b"wxs1"))
        self.assertNotEqual(rc, 0)
        self.assertIn("invalid wxs1 header", out)
    def test_vxs1_magic_is_accepted_by_the_probe(self):
        # vxs1 clips are decoded (test_mocvxs1.py)
        rc, out = self.probe(make(b"MOC3", b"vxs1"))
        self.assertNotEqual(rc, 0)
        self.assertIn("invalid vxs1 header", out)

    def test_unknown_tag_is_still_not_moc3(self):
        rc, out = self.probe(make(b"MOC3", b"abcd"))
        self.assertNotIn("recognised", out)
    def test_flash_tags_unchanged(self):
        import test_moc3_gvi3 as g
        rc, out = self.probe(g.make_moc3(b"gvi3"))
        self.assertEqual(rc, 0, out)
if __name__ == "__main__":
    unittest.main()
