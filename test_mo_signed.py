#!/usr/bin/env python3
"""A MOC5 clip can start with its 'pc' signature record instead of 'TL' (the archive's
Folder.mopk carries one). The probe used to demand 'TL' first, so such a clip was not
recognised at all. Built in the test; only FFPROBE is needed.
"""
import os
import struct
import subprocess
import tempfile
import unittest
HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))
def rec(marker, *words):
    return marker + struct.pack("<H", len(words)) + b"".join(struct.pack("<I", w) for w in words)
def moc5(first_signature):
    body = b""
    if first_signature:
        body += rec(b"pc", *range(40))
    body += rec(b"TL", 24 * 256, 1, 0) + rec(b"V2", 128, 96) + rec(b"ZZ", 0, 0, 0, 0) + rec(b"HE")
    frame = bytes(16)
    chunk = struct.pack("<II", 8 + len(frame), len(frame)) + frame
    return b"MOC5" + struct.pack("<I", len(body)) + body + chunk
class SignedHeader(unittest.TestCase):
    def probe(self, data):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.bin")
            with open(p, "wb") as f:
                f.write(data)
            r = subprocess.run([FFPROBE, "-v", "error", "-show_entries",
                                "stream=codec_name,width,height:format=format_name",
                                "-of", "default=nw=1", p], capture_output=True, text=True)
        return r.stdout
    def test_signature_first_is_recognised(self):
        out = self.probe(moc5(True))
        self.assertIn("format_name=mobiclip_mo", out)
        self.assertIn("width=128", out)
        self.assertIn("height=96", out)
    def test_unsigned_still_recognised(self):
        self.assertIn("format_name=mobiclip_mo", self.probe(moc5(False)))
if __name__ == "__main__":
    unittest.main()
