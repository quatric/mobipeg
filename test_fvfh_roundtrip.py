#!/usr/bin/env python3
"""Round-trip tests for the FVDS (Metroid Prime Hunters: First Hunt) encoder.

Encode with the fvfh encoder and muxer, decode the file again with the fvfh
demuxer and decoder, and compare.  The exact test feeds frames in which every
4x4 block holds at most two colours, which the encoder's palettes can reproduce
exactly, so the decoded frames must equal the source bit for bit.

Needs an ffmpeg built with the fvfh encoder and muxer; point FFMPEG at it (the
same variable encode.py reads).  The tests are skipped without one.
"""
import array
import math
import os
import random
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
W, H = 256, 192


def has_fvfh():
    try:
        out = subprocess.run([FFMPEG, "-hide_banner", "-encoders"],
                             capture_output=True, text=True).stdout
        muxers = subprocess.run([FFMPEG, "-hide_banner", "-muxers"],
                                capture_output=True, text=True).stdout
    except OSError:
        return False
    return " fvfh " in out and " fvfh " in muxers


def read_file(path):
    with open(path, "rb") as f:
        return f.read()


def run(args):
    p = subprocess.run([FFMPEG, "-nostdin", "-y", "-hide_banner", "-loglevel",
                        "error"] + args, capture_output=True, text=True)
    if p.returncode:
        raise AssertionError(f"ffmpeg failed: {p.stderr}")


def two_colour_frames(count, seed=7):
    """Frames of 4x4 blocks with at most two colours each; a tenth of the
    blocks change from one frame to the next, the rest stay put."""
    rnd = random.Random(seed)
    palette = [rnd.randrange(0x8000) for _ in range(12)]
    bw, bh = W // 4, H // 4

    def new_block():
        a, b = rnd.sample(palette, 2)
        mask = rnd.randrange(1 << 16)
        return [b if mask >> k & 1 else a for k in range(16)]

    blocks = [new_block() for _ in range(bw * bh)]
    frames = []
    for _ in range(count):
        frame = array.array("H", bytes(W * H * 2))
        for n, blk in enumerate(blocks):
            bx, by = (n % bw) * 4, (n // bw) * 4
            for k in range(16):
                frame[(by + k // 4) * W + bx + k % 4] = blk[k]
        frames.append(frame)
        for n in range(len(blocks)):
            if rnd.random() < 0.1:
                blocks[n] = new_block()
    return frames


@unittest.skipUnless(has_fvfh(), "ffmpeg with the fvfh encoder and muxer not found")
class FvfhRoundTrip(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def path(self, name):
        return os.path.join(self.tmp.name, name)

    def decode_raw(self, fv):
        raw = self.path("dec.raw")
        run(["-f", "fvfh", "-i", fv, "-map", "0:v:0", "-f", "rawvideo",
             "-pix_fmt", "bgr555le", raw])
        with open(raw, "rb") as f:
            data = array.array("H")
            data.frombytes(f.read())
        return data

    def test_exact(self):
        frames = two_colour_frames(12)
        src = self.path("src.raw")
        with open(src, "wb") as f:
            for fr in frames:
                f.write(fr.tobytes())
        fv = self.path("out.fv")
        run(["-f", "rawvideo", "-pix_fmt", "bgr555le", "-s", f"{W}x{H}",
             "-r", "30", "-i", src, "-c:v", "fvfh", "-thresh", "0",
             "-f", "fvfh", fv])
        dec = self.decode_raw(fv)
        self.assertEqual(len(dec), len(frames) * W * H)
        for n, fr in enumerate(frames):
            got = dec[n * W * H:(n + 1) * W * H]
            self.assertEqual(got.tobytes(), fr.tobytes(), f"frame {n} differs")

    def test_container_fields(self):
        frames = two_colour_frames(5, seed=3)
        src = self.path("src.raw")
        with open(src, "wb") as f:
            for fr in frames:
                f.write(fr.tobytes())
        fv = self.path("out.fv")
        run(["-f", "rawvideo", "-pix_fmt", "bgr555le", "-s", f"{W}x{H}",
             "-r", "30", "-i", src, "-c:v", "fvfh", "-thresh", "0",
             "-f", "fvfh", fv])
        data = read_file(fv)
        magic, count, w, h, rate, srate, total, largest, zero = \
            struct.unpack_from("<4s8I", data, 0)
        self.assertEqual(magic, b"FVDS")
        self.assertEqual((count, w, h), (5, W, H))
        self.assertEqual(rate, 30 * 65536)
        self.assertEqual(total, len(data) - 36 - 16)
        # walk the frames: sizes add up, the walk ends on a zero size header
        pos, seen, big = 36, 0, 0
        while True:
            size, prev, nxt, index = struct.unpack_from("<4I", data, pos)
            if size == 0:
                break
            self.assertEqual(index, seen)
            vsize, = struct.unpack_from("<I", data, pos + 16)
            self.assertLessEqual(vsize + 8, size)
            self.assertEqual(vsize % 4, 0)      # streams stay word aligned
            big = max(big, size)
            pos += 16 + size
            seen += 1
        self.assertEqual(seen, 5)
        self.assertEqual(largest, big)
        self.assertEqual(pos + 16, len(data))

    def test_natural_video_and_audio(self):
        fv = self.path("nat.fv")
        run(["-f", "lavfi", "-i", "testsrc2=size=256x192:rate=30:duration=2",
             "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=32768:duration=2",
             "-map", "0:v", "-map", "1:a", "-c:v", "fvfh", "-c:a", "fastaudio",
             "-ac", "1", "-ar", "32768", "-f", "fvfh", fv])
        ref = self.path("ref.raw")
        run(["-f", "lavfi", "-i", "testsrc2=size=256x192:rate=30:duration=2",
             "-f", "rawvideo", "-pix_fmt", "bgr555le", ref])
        dec = self.decode_raw(fv)
        r = array.array("H")
        r.frombytes(read_file(ref))
        self.assertEqual(len(dec), len(r))
        sse = 0
        for a, b in zip(dec, r):
            for sh in (10, 5, 0):
                d = ((a >> sh) & 31) - ((b >> sh) & 31)
                sse += d * d
        mse = sse / (len(r) * 3)
        psnr = 10 * math.log10(31 * 31 / mse) if mse else 99
        self.assertGreater(psnr, 28, f"PSNR {psnr:.1f} dB")

        # audio: duration right, and a 440 Hz tone comes back as one
        pcm = self.path("a.raw")
        run(["-f", "fvfh", "-i", fv, "-map", "0:a:0", "-f", "f32le",
             "-ac", "1", "-ar", "32768", pcm])
        a = array.array("f")
        a.frombytes(read_file(pcm))
        self.assertGreater(len(a), 32768 * 1.8)
        seg = a[8192:8192 + 8192]

        def power(freq):
            re = sum(v * math.cos(2 * math.pi * freq * (8192 + i) / 32768)
                     for i, v in enumerate(seg))
            im = sum(v * math.sin(2 * math.pi * freq * (8192 + i) / 32768)
                     for i, v in enumerate(seg))
            return re * re + im * im

        self.assertGreater(power(440), 50 * power(700),
                           "the 440 Hz tone did not survive")

    def test_deterministic(self):
        frames = two_colour_frames(4, seed=11)
        src = self.path("src.raw")
        with open(src, "wb") as f:
            for fr in frames:
                f.write(fr.tobytes())
        outs = []
        for n in range(2):
            fv = self.path(f"d{n}.fv")
            run(["-f", "rawvideo", "-pix_fmt", "bgr555le", "-s", f"{W}x{H}",
                 "-r", "30", "-i", src, "-c:v", "fvfh", "-f", "fvfh", fv])
            outs.append(read_file(fv))
        self.assertEqual(outs[0], outs[1])


if __name__ == "__main__":
    unittest.main()
