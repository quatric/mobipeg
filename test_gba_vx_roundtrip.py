#!/usr/bin/env python3
"""Round-trip tests for the GBA Video (VX++) encoder and muxer.

A short clip is encoded with the gba_vx encoder and written into a copy of a
retail cartridge in place of one of its movies (the gba_vx muxer), then read
back through the existing gbavx demuxer and decoder, which the hardware
captures validated, and compared with the source.

Needs a retail VX++ cartridge (GBA_VX_ROM, by default the Shrek + Shark Tale
one the project documents) and an ffmpeg with the gba_vx encoder and muxer
(FFMPEG, as for encode.py).  The tests are skipped without them.
"""
import array
import math
import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
ROM = os.environ.get("GBA_VX_ROM", "")
RESOURCE = int(os.environ.get("GBA_VX_RESOURCE", "2"))
W, H = 240, 160
FRAMES = 28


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
    return " gba_vx " in enc and " gba_vx " in mux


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


SRC = ["-f", "lavfi", "-i",
       f"testsrc2=size={W}x{H}:rate=7:duration={FRAMES // 7}",
       "-f", "lavfi", "-i",
       f"sine=frequency=440:sample_rate=16384:duration={FRAMES // 7}"]


@unittest.skipUnless(has_tools(), "ffmpeg with gba_vx and a VX++ cartridge (GBA_VX_ROM) needed")
class GbaVxRoundTrip(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def path(self, name):
        return os.path.join(self.tmp.name, name)

    def encode(self, out, *vopts, rom_opt=True, audio_opts=()):
        enc = ["-c:v", "gba_vx", "-r", "7", "-pix_fmt", "rgb24"]
        if rom_opt:
            enc += ["-rom", ROM]
        run(SRC + ["-map", "0:v", "-map", "1:a"] + enc + list(vopts) +
            ["-c:a", "vx_audio", "-ac", "1", "-ar", "16384"] + list(audio_opts) +
            ["-f", "gba_vx", "-base_rom", ROM, "-resource", str(RESOURCE), out])

    def decode_rgb(self, rom, *pre):
        raw = self.path("dec.rgb")
        run(list(pre) + ["-resource", str(RESOURCE), "-i", rom, "-map", "0:v:0",
                         "-f", "rawvideo", "-pix_fmt", "rgb24", raw])
        return array.array("B", read_file(raw))

    def source_rgb(self):
        raw = self.path("src.rgb")
        run(SRC[:4] + ["-f", "rawvideo", "-pix_fmt", "rgb24", raw])
        return array.array("B", read_file(raw))

    def frame_psnrs(self, dec, src):
        n = W * H * 3
        return [psnr(dec[i * n:(i + 1) * n], src[i * n:(i + 1) * n])
                for i in range(len(src) // n)]

    def test_round_trip_quality_and_no_drift(self):
        out = self.path("patched.gba")
        self.encode(out, "-quantizer", "24")
        dec, src = self.decode_rgb(out), self.source_rgb()
        self.assertEqual(len(dec), len(src))
        ps = self.frame_psnrs(dec, src)
        self.assertGreater(min(ps), 24, f"per frame PSNR {ps}")
        # closed loop: a P frame is no worse than the first frames by much
        self.assertGreater(ps[-1], ps[0] - 4, f"drift: {ps}")

    def test_only_the_movie_changes(self):
        out = self.path("patched.gba")
        self.encode(out, "-quantizer", "24")
        a, b = read_file(ROM), read_file(out)
        self.assertEqual(len(a), len(b))
        diff = [i for i in range(0, len(a), 4096) if a[i:i + 4096] != b[i:i + 4096]]
        self.assertTrue(diff)
        # every changed 4 KiB block lies inside one movie's room
        first, last = diff[0], diff[-1] + 4096
        self.assertLess(last - first, 8 << 20)
        run(["-resource", str(RESOURCE), "-i", out, "-map", "0:a:0", "-f", "null", "-"])

    def test_cartridge_audio_decodes_without_errors(self):
        """Retail cartridges (Shrek 2 Rev 5 and Rev 6) end the audio region in
        240 to 480 zero bytes. The demuxer once handed them to the decoder as
        AFrames, which rejected the last packet."""
        p = run(["-resource", str(RESOURCE), "-i", ROM, "-map", "0:a:0",
                 "-f", "null", "-"])
        self.assertEqual(p.stderr, "")

    def test_cartridge_video_decodes_without_errors(self):
        """A VX++ seek segment can change quantizer between frames (Shark Tale
        Rev 6 does, twice): the marker after the frame is then a quantizer, not
        a lone 1 bit. Reading it as one bit dropped the rest of the segment,
        about 560 frames."""
        p = run(["-resource", str(RESOURCE), "-i", ROM, "-map", "0:v:0",
                 "-f", "null", "-"])
        self.assertEqual(p.stderr, "")

    def test_segments_and_seeking(self):
        out = self.path("seg.gba")
        self.encode(out, "-quantizer", "24", "-segment", "7",
                    audio_opts=["-intra_periods", "128,256,384"])
        full = self.decode_rgb(out)
        n = W * H * 3
        self.assertEqual(len(full), FRAMES * n)
        # input seeking to the third segment gives the same frames as playing on
        tail = self.decode_rgb(out, "-ss", "2")
        self.assertEqual(tail.tobytes(), full[14 * n:].tobytes())

    def test_escape_only_without_codebook(self):
        out = self.path("esc.gba")
        self.encode(out, "-quantizer", "24", rom_opt=False)
        dec, src = self.decode_rgb(out), self.source_rgb()
        self.assertGreater(min(self.frame_psnrs(dec, src)), 24)

    def test_codebook_makes_it_smaller(self):
        sizes = []
        for extra in (["-rom", ROM], []):
            p = run(SRC[:4] + ["-an", "-c:v", "gba_vx", "-r", "7", "-pix_fmt", "rgb24",
                               "-quantizer", "24"] + extra + ["-f", "framecrc", "-"])
            sizes.append(sum(int(line.split(",")[4]) for line in p.stdout.splitlines()
                             if line and not line.startswith("#")))
        self.assertLess(sizes[0], sizes[1] * 0.8, f"coded {sizes[0]}, escapes {sizes[1]}")

    def test_decoder_matches_the_encoders_reconstruction(self):
        """Bit exact: what the encoder thinks the decoder shows is what it shows."""
        self.check_reconstruction("20")

    def test_high_quantizer_matches_the_encoders_reconstruction(self):
        """Quantizers from 31 up are eleven-bit exp-Golomb codes in the segment
        header, which retail movies use (32..37); the decoder once truncated
        them and so decoded every such stream at the wrong step size."""
        self.check_reconstruction("36")

    def check_reconstruction(self, quantizer):
        recon = self.path("recon%s.yuv" % quantizer)
        out = self.path("exact%s.gba" % quantizer)
        self.encode(out, "-quantizer", quantizer, "-segment", "14", "-recon", recon,
                    audio_opts=["-intra_periods", "256"])
        dec = self.decode_rgb(out)
        yuv = read_file(recon)
        ysz, csz = W * H, W * H // 4
        self.assertEqual(len(yuv), FRAMES * (ysz + 2 * csz))
        clip = lambda v: 0 if v < 0 else 255 if v > 255 else v
        want = bytearray()
        for f in range(FRAMES):
            base = f * (ysz + 2 * csz)
            for y in range(H):
                for x in range(W):
                    luma = yuv[base + y * W + x]
                    ci = (y >> 1) * (W // 2) + (x >> 1)
                    u = yuv[base + ysz + ci] - 128
                    v = yuv[base + ysz + csz + ci] - 128
                    want += bytes((clip(luma + 2 * v), clip(luma - (u >> 1) - v),
                                   clip(luma + 2 * u)))
        self.assertEqual(dec.tobytes(), bytes(want))

    def test_wrong_size_is_refused(self):
        out = self.path("bad.gba")
        p = run(SRC + ["-vf", "scale=224:160", "-c:v", "gba_vx", "-r", "7",
                       "-c:a", "vx_audio", "-ac", "1", "-ar", "16384",
                       "-f", "gba_vx", "-base_rom", ROM, "-resource", str(RESOURCE),
                       out], check=False)
        self.assertNotEqual(p.returncode, 0)


if __name__ == "__main__":
    unittest.main()
