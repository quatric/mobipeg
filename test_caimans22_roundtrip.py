#!/usr/bin/env python3
"""Round-trip tests for the Caimans 2.2 GBA Video encoder and muxer.

A short clip is encoded with the caimans22 and caimans22_audio encoders and
written into a copy of the Caimans 2.2 sample cartridge in place of its movie
(the caimans22 muxer), then read back through the existing caimans22 demuxer
and decoder, which the hardware captures validated, and compared with the
source and with the encoder's own reconstruction.

Needs the Caimans 2.2 cartridge (CAIMANS22_ROM: the Bad Boys 2 trailer from the
publisher's demo page, SHA-256 7f6b2a01...39a1d) and an ffmpeg with the
encoders and muxer (FFMPEG, as for encode.py).  The tests are skipped without
them.
"""
import array
import math
import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
ROM = os.environ.get("CAIMANS22_ROM", "")
W, H = 240, 160
BAND = (28, 132)
FPS = 16
SECONDS = 3
FRAMES = FPS * SECONDS
MOVIE_FRAMES = 2359
VIDEO_OFFSET, AUDIO_OFFSET = 0x2710, 0x707720


def has_tools():
    if not ROM or not os.path.isfile(ROM):
        return False
    try:
        enc = subprocess.run([FFMPEG, "-hide_banner", "-encoders"],
                             capture_output=True, text=True).stdout
        mux = subprocess.run([FFMPEG, "-hide_banner", "-muxers"],
                             capture_output=True, text=True).stdout
    except OSError:
        return False
    return " caimans22 " in enc and " caimans22_audio " in enc and " caimans22 " in mux


def run(args, check=True):
    p = subprocess.run([FFMPEG, "-nostdin", "-y", "-hide_banner", "-loglevel",
                        "error"] + args, capture_output=True, text=True)
    if check and p.returncode:
        raise AssertionError("ffmpeg failed: " + p.stderr)
    return p


def read_file(path):
    with open(path, "rb") as f:
        return f.read()


def psnr(a, b):
    sse = sum((x - y) ** 2 for x, y in zip(a, b))
    return 99.0 if not sse else 10 * math.log10(255 * 255 * len(a) / sse)


VIDEO_SRC = (f"testsrc2=size={W}x{BAND[1] - BAND[0]}:rate={FPS}:duration={SECONDS},"
             f"pad={W}:{H}:0:{BAND[0]}:black")
SRC = ["-f", "lavfi", "-i", VIDEO_SRC,
       "-f", "lavfi", "-i",
       f"sine=frequency=440:sample_rate=10512:duration={SECONDS}"]


@unittest.skipUnless(has_tools(), "ffmpeg with the caimans22 encoders and the Caimans 2.2 cartridge (CAIMANS22_ROM) needed")
class Caimans22RoundTrip(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def path(self, name):
        return os.path.join(self.tmp.name, name)

    def encode(self, out, *vopts, src=SRC, rom=None):
        run(src + ["-map", "0:v", "-map", "1:a", "-pix_fmt", "rgb24",
                   "-c:v", "caimans22", "-r", str(FPS)] + list(vopts) +
            ["-c:a", "caimans22_audio", "-ac", "1", "-ar", "10512",
             "-f", "caimans22", "-base_rom", rom or ROM, out])

    def decode_raw(self, rom, pix_fmt, frames=FRAMES):
        raw = self.path("dec.raw")
        run(["-i", rom, "-map", "0:v:0", "-frames:v", str(frames),
             "-f", "rawvideo", "-pix_fmt", pix_fmt, raw])
        return read_file(raw)

    def source_rgb(self):
        raw = self.path("src.rgb")
        run(SRC[:4] + ["-f", "rawvideo", "-pix_fmt", "rgb24", raw])
        return array.array("B", read_file(raw))

    def test_decoder_matches_the_encoders_reconstruction(self):
        out, recon = self.path("patched.gba"), self.path("recon.bgr555")
        self.encode(out, "-recon", recon, "-keyint", "20")
        self.assertEqual(self.decode_raw(out, "bgr555le"), read_file(recon))

    def test_quality(self):
        out = self.path("patched.gba")
        self.encode(out, "-lambda", "30")
        dec = array.array("B", self.decode_raw(out, "rgb24"))
        src = self.source_rgb()
        n = W * H * 3
        self.assertEqual(len(dec), len(src))
        ps = [psnr(dec[i * n:(i + 1) * n], src[i * n:(i + 1) * n])
              for i in range(FRAMES)]
        self.assertGreater(min(ps), 24, f"per frame PSNR {ps}")

    def test_cheaper_with_bigger_lambda(self):
        sizes = []
        for lam in ("10", "400"):
            out = self.path(f"l{lam}.gba")
            p = run(SRC + ["-map", "0:v", "-pix_fmt", "rgb24", "-c:v", "caimans22",
                           "-r", str(FPS), "-lambda", lam, "-f", "framecrc", "-"])
            sizes.append(sum(int(line.split(",")[4])
                             for line in p.stdout.splitlines()
                             if line and not line.startswith("#")))
        self.assertLess(sizes[1], sizes[0] * 0.8, sizes)

    def test_movie_keeps_its_length_and_the_rest_of_the_rom(self):
        out = self.path("patched.gba")
        self.encode(out)
        a, b = read_file(ROM), read_file(out)
        self.assertEqual(len(a), len(b))
        self.assertEqual(a[:VIDEO_OFFSET], b[:VIDEO_OFFSET])
        self.assertNotEqual(a[VIDEO_OFFSET:AUDIO_OFFSET], b[VIDEO_OFFSET:AUDIO_OFFSET])
        # the old movie is gone: every frame after the clip repeats its last one
        p = run(["-i", out, "-map", "0:v:0", "-f", "framemd5", "-"])
        md5 = [ln.split(",")[-1].strip() for ln in p.stdout.splitlines()
               if ln and not ln.startswith("#")]
        self.assertEqual(len(md5), MOVIE_FRAMES)
        self.assertEqual(set(md5[FRAMES - 1:]), {md5[FRAMES - 1]})
        self.assertGreater(len(set(md5[:FRAMES])), FRAMES // 2)

    def test_audio_round_trip(self):
        out = self.path("patched.gba")
        self.encode(out)
        raw = self.path("dec.u8")
        run(["-i", out, "-map", "0:a:0", "-t", str(SECONDS), "-f", "u8", raw])
        a = [v - 128 for v in read_file(raw)]
        rate = 10512
        seg = a[rate // 2:rate // 2 + 4096]

        def power(freq):
            re = sum(v * math.cos(2 * math.pi * freq * i / rate) for i, v in enumerate(seg))
            im = sum(v * math.sin(2 * math.pi * freq * i / rate) for i, v in enumerate(seg))
            return re * re + im * im

        self.assertGreater(power(440), 50 * power(900), "the 440 Hz tone did not survive")

    def test_wrong_size_is_refused(self):
        out = self.path("patched.gba")
        p = subprocess.run(
            [FFMPEG, "-nostdin", "-y", "-hide_banner", "-loglevel", "error",
             "-f", "lavfi", "-i", "testsrc2=size=320x160:rate=16:duration=1",
             "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=10512:duration=1",
             "-map", "0:v", "-map", "1:a", "-pix_fmt", "rgb24", "-c:v", "caimans22",
             "-c:a", "caimans22_audio", "-ac", "1", "-ar", "10512",
             "-f", "caimans22", "-base_rom", ROM, out],
            capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)

    def test_other_cartridges_are_refused(self):
        out = self.path("patched.gba")
        fake = self.path("fake.gba")
        with open(fake, "wb") as f:
            f.write(b"\0" * (AUDIO_OFFSET + 4096))
        p = subprocess.run(
            [FFMPEG, "-nostdin", "-y", "-hide_banner", "-loglevel", "error"] + SRC +
            ["-map", "0:v", "-map", "1:a", "-pix_fmt", "rgb24", "-c:v", "caimans22",
             "-r", str(FPS), "-c:a", "caimans22_audio", "-ac", "1", "-ar", "10512",
             "-f", "caimans22", "-base_rom", fake, out],
            capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("not a Caimans 2.2 cartridge", p.stderr)


if __name__ == "__main__":
    unittest.main()
