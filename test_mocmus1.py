#!/usr/bin/env python3
"""MobiClip mus1 audio (the sound of the Symbian clips Jetski and Motocross): the mocmus1
decoder and the audio stream of the moc3 demuxer for wxs1 and vxs1 clips.

A block of 40 bytes is 256 samples and every bit string is a valid block, so the synthetic
clips use random blocks; the md5 of the sound they decode to is the decoder's own.  The
real clips are not in the repository: set VXS1_JETSKI (mono "mus1") and WXS1_MOTOCROSS
(stereo "Mus1") to check their whole sound against md5s of the sound the players' own ARM
code makes, which were compared sample by sample.
"""
import hashlib
import os
import random
import struct
import subprocess
import tempfile
import unittest

from test_mocwxs1 import KEY16, SKIP16

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))

RNG = random.Random(11)
BLOCKS = [bytes(RNG.getrandbits(8) for _ in range(40)) for _ in range(8)]
MD5_ALL = "3656835d086d22a71daa8de663f30f17"


def make_file(chunks, tag=b"mus1", pictures=None, rate=25 * 256):
    """a wxs1 clip with one audio chunk (a list of blocks, or raw bytes) per record"""
    pictures = pictures or [KEY16] + [SKIP16] * (len(chunks) - 1)
    hdr_size = 240
    head = struct.pack("<4sI4sI", b"MOC3", hdr_size, b"wxs1", 8) + bytes(hdr_size - 16)
    body = struct.pack("<9I", 16, 16, rate, len(pictures), 1, 0, 0,
                       struct.unpack("<I", tag)[0], 0x78)
    recs = b""
    prev = 0
    for i, pic in enumerate(pictures):
        c = chunks[i]
        audio = b"".join(c) if isinstance(c, list) else c
        rest = struct.pack("<I", len(pic)) + pic + struct.pack("<I", len(audio)) + audio
        recs += struct.pack("<IiiI", len(rest), -prev, 0, i) + rest
        prev = len(rest) + 16
    return head + body + recs + bytes(16)


def write(data):
    d = tempfile.TemporaryDirectory()
    p = os.path.join(d.name, "x.mo")
    with open(p, "wb") as f:
        f.write(data)
    return d, p


def pcm(data, *extra):
    d, p = write(data)
    with d:
        return subprocess.run([FFMPEG, "-v", "error", *extra, "-i", p, "-map", "0:a:0",
                               "-f", "s16le", "-"], capture_output=True)


def probe(data, entries, args=()):
    d, p = write(data)
    with d:
        return subprocess.run([FFPROBE, "-v", "error", *args, "-show_entries", entries,
                               "-of", "csv=p=0", p], capture_output=True, text=True)


class Mus1(unittest.TestCase):
    def test_synthetic_clip_decodes_to_known_sound(self):
        r = pcm(make_file([BLOCKS[0:3], BLOCKS[3:4], BLOCKS[4:8]]))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 8 * 256 * 2)
        self.assertEqual(hashlib.md5(r.stdout).hexdigest(), MD5_ALL)

    def test_stream_properties(self):
        r = probe(make_file([BLOCKS[0:2]], b"mus1"), "stream=codec_name,sample_rate,channels")
        self.assertIn("mocmus1,44100,1", r.stdout)
        r = probe(make_file([BLOCKS[0:2]], b"Mus1"), "stream=codec_name,sample_rate,channels")
        self.assertIn("mocmus1,44100,2", r.stdout)

    def test_mus2_is_not_given_a_stream(self):
        r = probe(make_file([BLOCKS[0:2]], b"mus2"), "stream=codec_type")
        self.assertEqual(r.stdout.split(), ["video"])

    def test_state_runs_on_between_packets(self):
        one = pcm(make_file([BLOCKS[0:4]], pictures=[KEY16]))
        two = pcm(make_file([BLOCKS[0:1], BLOCKS[1:4]]))
        self.assertEqual(one.returncode, 0, one.stderr)
        self.assertEqual(one.stdout, two.stdout)
        self.assertEqual(len(one.stdout), 4 * 256 * 2)

    def test_stereo_blocks_alternate_between_the_channels(self):
        left = pcm(make_file([[BLOCKS[0], BLOCKS[2]]], b"mus1")).stdout
        right = pcm(make_file([[BLOCKS[1], BLOCKS[3]]], b"mus1")).stdout
        both = pcm(make_file([[BLOCKS[0], BLOCKS[1], BLOCKS[2], BLOCKS[3]]], b"Mus1")).stdout
        self.assertEqual(len(both), 2 * len(left))
        for i in range(len(left) // 2):
            self.assertEqual(both[4 * i:4 * i + 2], left[2 * i:2 * i + 2], i)
            self.assertEqual(both[4 * i + 2:4 * i + 4], right[2 * i:2 * i + 2], i)

    def test_audio_timestamps_follow_the_samples(self):
        r = probe(make_file([BLOCKS[0:3], BLOCKS[3:4], BLOCKS[4:6]]),
                  "packet=stream_index,pts,duration", ("-select_streams", "a"))
        self.assertEqual(r.stdout.split(), ["1,0,768", "1,768,256", "1,1024,512"])

    def test_wrong_sized_chunks_give_no_sound_but_do_not_hurt(self):
        # not a whole number of blocks, a stereo chunk with an odd number, a size past the record
        data = make_file([BLOCKS[0] + b"\1", [BLOCKS[0]], BLOCKS[1:3]], b"Mus1")
        r = pcm(data)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 256 * 2 * 2)       # only the third chunk
        bad = bytearray(make_file([BLOCKS[0:2], BLOCKS[2:4]]))
        first = 240 + 36 + 16 + 4 + len(KEY16)
        struct.pack_into("<I", bad, first, 1 << 30)
        r = pcm(bytes(bad))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 2 * 256 * 2)

    def test_seeking_starts_the_sound_at_the_key_frame(self):
        # seven blocks (1792 samples) are a little more than a picture of 25 per second
        chunks = [[BLOCKS[(7 * i + j) % 8] for j in range(7)] for i in range(4)]
        data = make_file(chunks, pictures=[KEY16, SKIP16, KEY16, SKIP16])
        full = pcm(data).stdout
        self.assertEqual(len(full), 28 * 256 * 2)
        # the key frame is the third record, which starts at sample 3584 (0.0813 s)
        got = pcm(data, "-ss", "0.0812").stdout
        self.assertEqual(len(got), 14 * 256 * 2)

    def test_truncated_and_garbage_files_do_not_crash(self):
        data = make_file([BLOCKS[0:4], BLOCKS[4:8]])
        for cut in (260, 300, 330, 380, len(data) - 30):
            self.assertGreaterEqual(pcm(data[:cut]).returncode, 0, cut)
        rng = random.Random(3)
        for n in range(20):
            junk = bytes(rng.getrandbits(8) for _ in range(rng.choice((0, 40, 80, 120, 400))))
            self.assertGreaterEqual(pcm(make_file([junk, junk])).returncode, 0, n)

    def test_real_clips(self):
        want = (("VXS1_JETSKI", 1, 3575296, "6080e29f08bb231866d85a0c82008d26"),
                ("WXS1_MOTOCROSS", 2, 8446976, "d25ceea84738919691aee2288bc22b02"))
        ran = 0
        for var, _, size, md5 in want:
            p = os.environ.get(var)
            if not p or not os.path.exists(p):
                continue
            ran += 1
            r = subprocess.run([FFMPEG, "-v", "error", "-i", p, "-map", "0:a:0", "-f", "s16le",
                                "-"], capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(r.stdout), size, var)
            self.assertEqual(hashlib.md5(r.stdout).hexdigest(), md5, var)
        if not ran:
            self.skipTest("VXS1_JETSKI / WXS1_MOTOCROSS not set")


if __name__ == "__main__":
    unittest.main()
