#!/usr/bin/env python3
"""ActImagine Mobiclip GBA v1: golden vectors, and the demuxer and decoders through ffmpeg.

Golden vectors (tools/gba_video/gbamobi_golden, from the mobiclip Rust crate) are the real ARM
routines of retail v1 ROMs run on synthetic inputs. They are run against libavcodec/gbamobi.c
compiled on its own, so a C compiler is needed (CC, default cc); the stream tests need an ffmpeg
with the gbamobi demuxer (FFMPEG, as for encode.py).
"""
import hashlib
import json
import os
import random
import shutil
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
GOLD = os.path.join(HERE, "tools", "gba_video", "gbamobi_golden")
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))
CC = os.environ.get("CC", "cc")
W, H = 240, 160

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "gbamobi.h"
static uint8_t *rd(const char *p, long *n) {
    FILE *f = fopen(p, "rb"); uint8_t *b; if (!f) exit(3);
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(*n + 8); if (fread(b, 1, *n, f) != (size_t)*n) exit(3); fclose(f); return b;
}
int main(int c, char **v) {
    long n, m; int w, h, ret = 0;
    if (!strcmp(v[1], "iframe")) {
        uint8_t *in = rd(v[2], &n); w = atoi(v[3]); h = atoi(v[4]);
        uint16_t *fb = calloc(w * h, 2);
        ret = ff_gbamobi_iframe(in, n, fb, w, h); fwrite(fb, 2, w * h, stdout);
    } else if (!strcmp(v[1], "pframe")) {
        uint8_t *in = rd(v[3], &n); uint8_t *pv = rd(v[4], &m); w = atoi(v[5]); h = atoi(v[6]);
        uint16_t *dst = malloc(w * h * 2); memset(dst, 0x7f, w * h * 2);
        ret = ff_gbamobi_pframe(in, n, (uint16_t *)pv, dst, w, h);
        if (ret >= 0 && atoi(v[2]) == 2) ff_gbamobi_deblock(dst, w, h);
        fwrite(dst, 2, w * h, stdout);
    } else if (!strcmp(v[1], "deblock")) {
        uint8_t *in = rd(v[2], &n); w = atoi(v[3]); h = atoi(v[4]);
        ff_gbamobi_deblock((uint16_t *)in, w, h); fwrite(in, 2, w * h, stdout);
    } else if (!strcmp(v[1], "audio")) {
        uint8_t *in = rd(v[4], &n); int8_t *out = malloc(n * 4 + 64);
        ret = ff_gbamobi_audio_frame(atoi(v[2]), atoi(v[3]), in, n, out, n * 4 + 64);
        if (ret >= 0) fwrite(out, 1, ret, stdout);
    }
    return ret < 0 ? 1 : 0;
}
"""


def sha(b):
    return hashlib.sha256(b).hexdigest()


def gold(name):
    with open(os.path.join(GOLD, name), "rb") as f:
        return f.read()


def manifest():
    with open(os.path.join(GOLD, "manifest.json")) as f:
        return json.load(f)["files"]


# ---- an independent model of the audio, written from the codec's description ----------------

STEPS = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60,
         66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
         408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
         1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
         7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22358, 24633,
         27086, 29794, 32767]


def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v & 0x8000 else v


def s32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v & 0x80000000 else v


def adpcm_channel(payload, words):
    pred = struct.unpack_from("<h", payload, 0)[0]
    step = struct.unpack_from("<H", payload, 2)[0]
    out = []
    for i in range(words):
        w = struct.unpack_from("<I", payload, 4 + 4 * i)[0]
        for _ in range(16):
            code, w = w & 3, w >> 2
            half = STEPS[step] // 2
            delta = s16([half, STEPS[step] + half, -half, -(STEPS[step] + half)][code])
            pred = s32(pred + delta)
            out.append((pred >> 8) & 255)
            step = min(step + 1, 88) if code & 1 else max(step - 1, 0)
    return out


def audio_model(channels, codec, frame):
    n = struct.unpack_from("<I", frame)[0]
    payload = frame[4:]
    half = len(payload) // 2
    if channels == 1:
        if codec == 2:
            return adpcm_channel(payload, n // 32)
        return [(struct.unpack_from("<h", payload, 2 * i)[0] >> 8) & 255 for i in range(n // 2)]
    n //= 2
    if codec == 2:
        l = adpcm_channel(payload, n // 32)
        r = adpcm_channel(payload[half:], n // 32)
    else:
        l = [(struct.unpack_from("<h", payload, 2 * i)[0] >> 8) & 255 for i in range(n // 2)]
        r = [(struct.unpack_from("<h", payload[half:], 2 * i)[0] >> 8) & 255 for i in range(n // 2)]
    return [v for pair in zip(l, r) for v in pair]


# ---- a stream ------------------------------------------------------------------------------

def make_stream(frames, w=W, h=H, fps=12.0, audio=None):
    """frames: [(type, bytes)]; audio: (channels, rate, codec, [bytes]) or None."""
    nvf = len(frames)
    ch, rate, codec, aframes = audio if audio else (0, 0, 0, [])
    out = struct.pack("<IIfIIIII", w, h, fps, nvf, len(aframes), ch, rate, codec)
    out += struct.pack("<I", nvf) + bytes(t for t, _ in frames)
    sizes = struct.pack("<H", max(len(f) for _, f in frames))
    sizes += b"".join(struct.pack("<H", len(f)) for _, f in frames)
    data = b"".join(f for _, f in frames)
    out += struct.pack("<II", len(sizes), len(data)) + sizes + data
    if ch:
        sizes = struct.pack("<H", max(len(f) for f in aframes))
        sizes += b"".join(struct.pack("<H", len(f)) for f in aframes)
        data = b"".join(aframes)
        out += struct.pack("<I", len(aframes)) + bytes(len(aframes))       # type table, skipped
        out += struct.pack("<II", len(sizes), len(data)) + sizes + data
    return out


def run(args, **kw):
    return subprocess.run(args, capture_output=True, **kw)


class Golden(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which(CC)
        if not cc:
            raise unittest.SkipTest("no C compiler (CC)")
        cls.tmp = tempfile.TemporaryDirectory()
        src = os.path.join(cls.tmp.name, "h.c")
        with open(src, "w") as f:
            f.write(HARNESS)
        cls.exe = os.path.join(cls.tmp.name, "h")
        r = run([cc, "-O1", "-Wall", "-I", os.path.join(HERE, "libavcodec"), src,
                 os.path.join(HERE, "libavcodec", "gbamobi.c"), "-o", cls.exe])
        if r.returncode:
            raise RuntimeError(r.stderr.decode())
        cls.man = manifest()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def harness(self, *args):
        r = run([self.exe] + [str(a) for a in args])
        self.assertEqual(r.returncode, 0, r.stderr.decode())
        return r.stdout

    def path(self, name):
        return os.path.join(GOLD, name)

    def check_frame(self, out, name):
        self.assertEqual(len(out), W * H * 2)
        self.assertEqual(sha(out), self.man[name]["sha256"], name)

    def test_iframe(self):
        self.check_frame(self.harness("iframe", self.path("iframe_in.bin"), W, H), "iframe_out.bin")

    def test_deblock(self):
        self.check_frame(self.harness("deblock", self.path("deblock_in.bin"), W, H),
                         "deblock_out.bin")

    def test_pframes(self):
        cases = ["pframe_skip", "pframe_mv", "pframe_mvres", "pframe_solid", "pframe_hsplit",
                 "pframe_vsplit", "pframe_leaf_literal", "pframe_leaf_solid", "pframe_leaf_mvres",
                 "type2_mvres"]
        for c in cases:
            with self.subTest(c):
                typ = 2 if c.startswith("type2") else 1
                out = self.harness("pframe", typ, self.path(c + "_in.bin"),
                                   self.path("prev_reference.bin"), W, H)
                self.check_frame(out, c + "_out.bin")

    def test_audio(self):
        for c in ("zero", "maxcode", "wrap88", "wrap85", "min84", "ramp44"):
            with self.subTest(c):
                payload = gold("audio_%s_in.bin" % c)
                frame = struct.pack("<I", (len(payload) - 4) // 4 * 32) + payload
                path = os.path.join(self.tmp.name, "a.bin")
                with open(path, "wb") as f:
                    f.write(frame)
                self.assertEqual(self.harness("audio", 1, 2, path), gold("audio_%s_out.bin" % c))

    def test_damaged_input_is_refused(self):
        rnd = random.Random(7)
        path = os.path.join(self.tmp.name, "junk.bin")
        for n in (0, 3, 5, 40, 300):
            with open(path, "wb") as f:
                f.write(bytes(rnd.randrange(256) for _ in range(n)))
            for mode in (("iframe", path, W, H), ("pframe", 1, path, self.path("prev_reference.bin"),
                                                  W, H)):
                r = run([self.exe] + [str(a) for a in mode])
                self.assertIn(r.returncode, (0, 1))          # an error, never a crash
                self.assertGreaterEqual(r.returncode, 0)


def have_ffmpeg():
    try:
        out = run([FFMPEG, "-hide_banner", "-demuxers"]).stdout.decode()
    except OSError:
        return False
    return " gbamobi " in out


@unittest.skipUnless(have_ffmpeg(), "needs an ffmpeg with the gbamobi demuxer (FFMPEG)")
class Streams(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.man = manifest()
        self.iframe = gold("iframe_in.bin")

    def write(self, name, data):
        path = os.path.join(self.tmp.name, name)
        with open(path, "wb") as f:
            f.write(data)
        return path

    def decode(self, path, *extra):
        return run([FFMPEG, "-nostdin", "-v", "error", "-i", path] + list(extra))

    def video(self, path):
        r = self.decode(path, "-map", "0:v:0", "-pix_fmt", "bgr555le", "-f", "rawvideo", "-")
        self.assertEqual(r.returncode, 0, r.stderr.decode())
        return r.stdout

    def audio(self, path):
        r = self.decode(path, "-map", "0:a:0", "-f", "u8", "-")
        self.assertEqual(r.returncode, 0, r.stderr.decode())
        return r.stdout

    def test_chain_and_geometry(self):
        s = make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin")),
                         (1, gold("pframe_skip_in.bin"))])
        path = self.write("c.gba", s)
        info = run([FFPROBE, "-v", "error", "-select_streams", "v:0", "-show_entries",
                    "stream=codec_name,width,height,avg_frame_rate", "-of", "csv=p=0", path])
        self.assertEqual(info.stdout.decode().strip(), "gbamobi,240,160,12/1")
        raw = self.video(path)
        fr = W * H * 2
        self.assertEqual(len(raw), 3 * fr)
        self.assertEqual(sha(raw[:fr]), self.man["iframe_out.bin"]["sha256"])
        self.assertEqual(raw[fr:2 * fr], raw[:fr])          # skip frames copy the reference
        self.assertEqual(raw[2 * fr:], raw[:fr])

    def test_stream_must_start_with_an_intra_frame(self):
        s = bytearray(make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin"))]))
        s[32 + 4] = 1                       # first entry of the frame type table
        r = self.decode(self.write("nok.gba", bytes(s)), "-map", "0:v:0", "-f", "null", "-")
        self.assertNotEqual(r.returncode, 0)
        self.assertGreaterEqual(r.returncode, 0)             # refused, not a crash

    def test_adpcm_goldens_through_the_demuxer_and_decoder(self):
        for c in ("zero", "maxcode", "wrap88", "wrap85", "min84", "ramp44"):
            with self.subTest(c):
                payload = gold("audio_%s_in.bin" % c)
                frame = struct.pack("<I", (len(payload) - 4) // 4 * 32) + payload
                s = make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin"))],
                                audio=(1, 8000, 2, [frame]))
                got = self.audio(self.write("a.gba", s))
                self.assertEqual(got, bytes(b ^ 0x80 for b in gold("audio_%s_out.bin" % c)))

    def test_stereo_and_pcm_against_the_model(self):
        rnd = random.Random(3)
        for ch, codec in ((2, 2), (1, 0), (2, 0)):
            with self.subTest(channels=ch, codec=codec):
                frames = []
                for _ in range(3):
                    if codec == 2:
                        words = 6
                        chan = lambda: struct.pack("<hH", rnd.randrange(-20000, 20000),
                                                   rnd.randrange(0, 89)) + bytes(
                            rnd.randrange(256) for _ in range(4 * words))
                        payload = chan() + (chan() if ch == 2 else b"")
                        n = words * 32 * ch
                    else:
                        count = 40
                        chan = lambda: bytes(rnd.randrange(256) for _ in range(2 * count))
                        payload = chan() + (chan() if ch == 2 else b"")
                        n = count * 2 * ch
                    frames.append(struct.pack("<I", n) + payload)
                s = make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin"))],
                                audio=(ch, 11025, codec, frames))
                want = bytes(v ^ 0x80 for f in frames for v in audio_model(ch, codec, f))
                self.assertEqual(self.audio(self.write("s.gba", s)), want)

    def test_found_inside_a_rom_without_naming_the_format(self):
        rnd = random.Random(11)
        s = make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin"))])
        pad = lambda n: bytes(rnd.randrange(256) for _ in range(n))
        path = self.write("rom.gba", pad(0x2000) + s + pad(0x800))
        r = run([FFPROBE, "-v", "error", "-show_entries", "format=format_name", "-of", "csv=p=0",
                 path])
        self.assertEqual(r.stdout.decode().strip(), "gbamobi")
        self.assertEqual(len(self.video(path)), 2 * W * H * 2)

    def test_random_data_is_not_taken(self):
        rnd = random.Random(5)
        path = self.write("r.gba", bytes(rnd.randrange(256) for _ in range(1 << 18)))
        r = run([FFPROBE, "-v", "error", "-show_entries", "format=format_name", "-of", "csv=p=0",
                 path])
        self.assertNotIn("gbamobi", r.stdout.decode())

    def test_damaged_frame_does_not_crash(self):
        rnd = random.Random(2)
        junk = bytes(rnd.randrange(256) for _ in range(120))
        s = make_stream([(0, self.iframe), (1, junk), (2, junk)])
        r = self.decode(self.write("d.gba", s), "-map", "0:v:0", "-f", "null", "-")
        self.assertGreaterEqual(r.returncode, 0)
        self.assertIn(b"Damaged frame", r.stderr)

    def test_mutated_streams_never_crash(self):
        """Random damage anywhere, half of it in the headers and tables: refused or decoded,
        never a signal or a hang. (ffmpeg exits with the low byte of its error code, so only a
        negative status, a signal, counts.)"""
        adpcm = gold("audio_ramp44_in.bin")
        base = make_stream([(0, self.iframe), (1, gold("pframe_mvres_in.bin")),
                            (2, gold("type2_mvres_in.bin")), (1, gold("pframe_skip_in.bin")),
                            (0, self.iframe)],
                           audio=(2, 22050, 2, [struct.pack("<I", 64) + adpcm[:36] * 2,
                                                struct.pack("<I", 128) + adpcm]))
        rnd = random.Random(1)
        path = os.path.join(self.tmp.name, "m.gba")
        for it in range(120):
            b = bytearray(base)
            for _ in range(rnd.choice((1, 2, 4, 8, 16))):
                pos = rnd.randrange(len(b)) if rnd.random() < 0.6 else rnd.randrange(0, 120)
                b[pos] = rnd.randrange(256)
            if rnd.random() < 0.15:
                b = b[:rnd.randrange(1, len(b))]
            with open(path, "wb") as f:
                f.write(bytes(b))
            r = run([FFMPEG, "-nostdin", "-v", "error", "-f", "gbamobi", "-i", path, "-f", "null",
                     "-"], timeout=30)
            self.assertGreaterEqual(r.returncode, 0, "signal on iteration %d" % it)

    def test_unsupported_audio_codec_leaves_the_video(self):
        s = make_stream([(0, self.iframe), (1, gold("pframe_skip_in.bin"))],
                        audio=(1, 8000, 1, [bytes(64)]))
        path = self.write("u.gba", s)
        streams = run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_type", "-of",
                       "csv=p=0", path]).stdout.decode().split()
        self.assertEqual(streams, ["video"])


if __name__ == "__main__":
    unittest.main()
