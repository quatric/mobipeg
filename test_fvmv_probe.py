#!/usr/bin/env python3
"""Probe test for the Nintendo Pokemon GBA FVMV demuxer.

The retail Pokemon cartridges hold two 16 MB FVMV movies, the first starting
in the first 128 KB.  Format probing only sees the first few MB of the file,
so the probe must accept a stream from its header alone and not insist that
the whole movie lies inside the probe buffer.

The ROM here is synthetic: a cartridge header with the maker byte the probe
checks, and one FVMV header whose movie runs 16 MB past the probe window.
Needs an ffmpeg with the fvmv demuxer (FFMPEG, as for encode.py); skipped
without one.
"""
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))

ROM_SIZE = 32 << 20
FVMV_AT = 0x1fbfc
MOVIE_SIZE = 16 << 20
FRAMES = 9936


def has_fvmv():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-demuxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " fvmv " in out


def make_rom(path, frames=FRAMES, width=240, height=160):
    rom = bytearray(ROM_SIZE)
    rom[0xa0:0xac] = b"POKEGBAVID01"
    rom[0xb2] = 0x96
    rom[FVMV_AT:FVMV_AT + 4] = b"FVMV"
    rom[FVMV_AT + 4:FVMV_AT + 24] = struct.pack("<5I", frames, width, height,
                                                 1704, MOVIE_SIZE)
    with open(path, "wb") as f:
        f.write(rom)


@unittest.skipUnless(has_fvmv(), "ffmpeg with the fvmv demuxer needed")
class FvmvProbe(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def info(self, **kw):
        path = os.path.join(self.tmp.name, "rom.gba")
        make_rom(path, **kw)
        p = subprocess.run([FFMPEG, "-nostdin", "-hide_banner", "-i", path],
                           capture_output=True, text=True)
        return p.stderr

    def test_movie_larger_than_the_probe_buffer_is_detected(self):
        err = self.info()
        self.assertIn("Input #0, fvmv", err)
        self.assertIn("240x160", err)

    def test_wrong_size_is_not_taken_for_fvmv(self):
        self.assertNotIn("Input #0, fvmv", self.info(width=256, height=192))


if __name__ == "__main__":
    unittest.main()
