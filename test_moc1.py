#!/usr/bin/env python3
"""MOC1 (encrypted early MobiClip) is recognised and refused with a reason.

Needs only an ffmpeg (FFMPEG, as for encode.py); skipped without a moc1 demuxer.
"""
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))


def has_moc1():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " moc1 " in out


def probe(data):
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "clip.mo")
        with open(path, "wb") as f:
            f.write(data)
        return subprocess.run([FFMPEG, "-hide_banner", "-i", path], capture_output=True,
                              text=True)


@unittest.skipUnless(has_moc1(), "needs an ffmpeg with the moc1 demuxer (FFMPEG)")
class Moc1(unittest.TestCase):
    def test_reported_as_encrypted(self):
        payload = bytes((i * 37 + 11) & 255 for i in range(600))
        r = probe(b"MOC1" + struct.pack("<I", len(payload)) + payload)
        self.assertIn("encrypted", r.stderr)
        self.assertNotIn("End of file", r.stderr)

    def test_other_mo_magics_are_not_taken(self):
        r = probe(b"MOC1" + struct.pack("<I", 4) + bytes(8))     # payload too small
        self.assertNotIn("encrypted", r.stderr)
        r = probe(b"MOC9" + struct.pack("<I", 600) + bytes(600))
        self.assertNotIn("encrypted", r.stderr)


if __name__ == "__main__":
    unittest.main()
