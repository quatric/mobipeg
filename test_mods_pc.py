#!/usr/bin/env python3
"""Tests for the PC/phone variant of the .mods container.

The Mobiclip Windows tools wrote ``MODS`` files whose header differs from the
DS ones (no ``N2``/``N3`` tag; frame count, size and rate at other offsets) and
whose chunks are ``[u16le total size][u16be audio blocks][data]``. The
bitstreams inside are the same.

The first test fabricates such a file with arbitrary payloads, so it needs
nothing but an ffmpeg (FFMPEG, as for encode.py). The second reads a real file
(MODS_PC_SAMPLE, e.g. the 640x480 N95 sample of the Mobiclip site) and is
skipped without one.
"""
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
SAMPLE = os.environ.get("MODS_PC_SAMPLE", "")


def have_ffmpeg():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-muxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " mods " in out


def framecrc(path, *opts):
    r = subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-i", path, *opts,
                        "-f", "framecrc", "-"], capture_output=True, text=True)
    return [l for l in r.stdout.splitlines() if l and not l.startswith("#")], r.stderr


def make_pc(frames, size, fps, keys, audio=None):
    """A PC .mods with the given payloads; `keys` are the intra frame numbers."""
    out = bytearray(0x40)
    w, h = size
    struct.pack_into("<4s3I", out, 0, b"MODS", len(frames), w, h)
    struct.pack_into("<2I", out, 0x18, fps, 1)
    body, table = bytearray(), []
    for i, c in enumerate(frames):
        if i in keys:
            table.append((i, 0x40 + len(body)))
        body += struct.pack("<H", len(c) + 4) + struct.pack(">H", 0) + c
    struct.pack_into("<2I", out, 0x38, 0x40 + len(body), len(table))
    return bytes(out) + bytes(body) + b"".join(struct.pack("<2I", f, o) for f, o in table)


@unittest.skipUnless(have_ffmpeg(), "needs an ffmpeg with the mods muxer (FFMPEG)")
class ModsPC(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def path(self, name):
        return os.path.join(self.tmp.name, name)

    def test_pc_layout_chunks_and_keys(self):
        import random
        rnd = random.Random(7)
        sizes = [rnd.randrange(20, 400) for _ in range(30)]
        frames = [bytes(rnd.randrange(256) for _ in range(n)) for n in sizes]
        keys = {0, 10, 20}
        pc = self.path("pc.mods")
        with open(pc, "wb") as f:
            f.write(make_pc(frames, (96, 64), 24, keys))

        probe = subprocess.run([FFMPEG, "-hide_banner", "-i", pc], capture_output=True,
                               text=True).stderr
        self.assertIn("Input #0, mods", probe)
        self.assertIn("96x64", probe)
        self.assertIn("24 tbn", probe)

        r = subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-i", pc, "-map", "0:v",
                            "-c", "copy", "-f", "framecrc", "-"],
                           capture_output=True, text=True)
        lines = [l for l in r.stdout.splitlines() if l and not l.startswith("#")]
        self.assertEqual([int(l.split(",")[4]) for l in lines], sizes)
        self.assertEqual([int(l.split(",")[1]) for l in lines], list(range(30)))
        flags = subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-i", pc, "-map", "0:v",
                                "-c", "copy", "-f", "null", "-"],
                               capture_output=True, text=True)
        self.assertEqual(flags.returncode, 0, flags.stderr)

    def test_ds_header_is_still_not_taken_for_pc(self):
        """A DS header (MODSN3) must keep going down the DS path."""
        hdr = bytearray(0x40)
        hdr[0:8] = b"MODSN3\x0a\x00"
        struct.pack_into("<3I", hdr, 8, 4, 256, 192)
        r = subprocess.run([FFMPEG, "-hide_banner", "-i", "-"], input=bytes(hdr) + bytes(64),
                           capture_output=True)
        self.assertNotIn(b"96x64", r.stderr)

    @unittest.skipUnless(SAMPLE and os.path.isfile(SAMPLE),
                         "set MODS_PC_SAMPLE to a PC .mods file")
    def test_real_sample_video_and_audio(self):
        lines, err = framecrc(SAMPLE)
        self.assertEqual(err.strip(), "")
        video = [l for l in lines if l.startswith("0,")]
        audio = [l for l in lines if l.startswith("1,")]
        self.assertEqual(len(video), 969)
        samples = sum(int(l.split(",")[3]) for l in audio)
        # 969 frames at 24 fps is 40.375 s; the audio covers it to the block.
        self.assertAlmostEqual(samples / 22050.0, 969 / 24.0, delta=0.05)


if __name__ == "__main__":
    unittest.main()
