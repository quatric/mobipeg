#!/usr/bin/env python3
"""MobiClip mus2 audio (the sound of the Windows Mobile and Palm OS clips): the mocmus2
decoder and the audio stream of the moc3 demuxer for wxs1 clips tagged "mus2".

A block is 10, 12, 14 or 20 bytes for 128 samples at 16000 Hz.  Almost every bit string is a
block, so the synthetic clips are made of random ones with the fields that choose what the
decoder does (the pitch lag, the pulse layout) set; the md5 of the sound they decode to is the
decoder's own.  The real clips are not in the repository: set WXS1_TREO700 and WXS1_TREO650 to
check their whole sound against md5s of the sound the player's own ARM code makes, which were
compared sample by sample.
"""
import hashlib
import os
import random
import struct
import subprocess
import tempfile
import unittest

from test_mocmus1 import make_file, pcm, probe, FFMPEG

SIZE = {0: 20, 1: 14, 2: 12, 3: 10}
MD5_SYNTH = "355a1e4af3d61ffc8d22b3e836710e3e"


def block(rng, lag, layout):
    """a block with the lag and the layout, the rest random"""
    b = bytearray(rng.getrandbits(8) for _ in range(SIZE[layout]))
    hw1 = (lag << 9) | rng.getrandbits(9)
    hw2 = (rng.getrandbits(2) << 14) | (layout << 12) | rng.getrandbits(12)
    struct.pack_into("<HH", b, 0, hw1, hw2)
    return bytes(b)


def stream(seed, n, intra_every=0):
    """n blocks, the first (and every intra_every-th) one starting the stream over"""
    rng = random.Random(seed)
    out = []
    for i in range(n):
        if i == 0 or (intra_every and i % intra_every == 0):
            lag = 127
        else:
            lag = rng.choice((126, rng.randrange(0, 126), rng.randrange(0, 126)))
        out.append(block(rng, lag, rng.randrange(4)))
    return out


def chunked(blocks, sizes, pad=True):
    """the blocks cut into chunks of the given block counts, each padded to a multiple of 4"""
    out, i = [], 0
    for n in sizes:
        c = b"".join(blocks[i:i + n])
        i += n
        out.append(c + (b"\0\0" if pad and len(c) % 4 else b""))
    return out


class Mus2(unittest.TestCase):
    def test_synthetic_clip_decodes_to_known_sound(self):
        blocks = stream(5, 24, intra_every=11)
        r = pcm(make_file(chunked(blocks, [5, 6, 5, 4, 4]), b"mus2"))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 24 * 128 * 2)
        self.assertEqual(hashlib.md5(r.stdout).hexdigest(), MD5_SYNTH)

    def test_every_layout_and_pitch_lag_is_used(self):
        # one stream per layout: the clip decodes, and different layouts give different sound
        outs = set()
        for layout in range(4):
            rng = random.Random(layout)
            blocks = [block(rng, 127, layout)] + [block(rng, rng.randrange(126), layout)
                                                  for _ in range(5)]
            r = pcm(make_file(chunked(blocks, [3, 3]), b"mus2"))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(len(r.stdout), 6 * 128 * 2)
            outs.add(r.stdout)
        self.assertEqual(len(outs), 4)

    def test_stream_properties(self):
        blocks = stream(1, 2)
        r = probe(make_file([b"".join(blocks)], b"mus2"), "stream=codec_name,sample_rate,channels")
        self.assertIn("mocmus2,16000,1", r.stdout)
        r = probe(make_file([b"".join(blocks)], b"Mus2"), "stream=codec_name,sample_rate,channels")
        self.assertIn("mocmus2,16000,2", r.stdout)

    def test_audio_timestamps_follow_the_samples(self):
        blocks = stream(2, 14)
        r = probe(make_file(chunked(blocks, [5, 6, 3])),
                  "packet=stream_index,pts,duration", ("-select_streams", "a"))
        self.assertEqual(r.stdout.split(), [])    # that file is tagged mus1: no mus2 audio
        r = probe(make_file(chunked(blocks, [5, 6, 3]), b"mus2"),
                  "packet=stream_index,pts,duration", ("-select_streams", "a"))
        self.assertEqual(r.stdout.split(), ["1,0,640", "1,640,768", "1,1408,384"])

    def test_padding_is_not_sound_but_a_truncated_block_spoils_the_chunk(self):
        blocks = stream(3, 6)
        padded = pcm(make_file(chunked(blocks, [3, 3], pad=True), b"mus2"))
        bare = pcm(make_file(chunked(blocks, [3, 3], pad=False), b"mus2"))
        self.assertEqual(padded.stdout, bare.stdout)
        self.assertEqual(len(padded.stdout), 6 * 128 * 2)
        # a chunk that ends inside a block has no audio, the others are not hurt
        cut = chunked(blocks, [3, 3], pad=False)
        cut[0] = cut[0][:-3]
        r = pcm(make_file(cut, b"mus2"))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(r.stdout), 3 * 128 * 2)

    def test_state_runs_on_between_packets(self):
        blocks = stream(4, 12, intra_every=7)
        one = pcm(make_file([b"".join(blocks)], b"mus2"))
        many = pcm(make_file(chunked(blocks, [1, 4, 2, 5], pad=False), b"mus2"))
        self.assertEqual(one.returncode, 0, one.stderr)
        self.assertEqual(one.stdout, many.stdout)
        self.assertEqual(len(one.stdout), 12 * 128 * 2)

    def test_stereo_blocks_alternate_between_the_channels(self):
        left, right = stream(6, 5), stream(7, 5)
        l = pcm(make_file([b"".join(left)], b"mus2")).stdout
        r = pcm(make_file([b"".join(right)], b"mus2")).stdout
        both = b"".join(x for pair in zip(left, right) for x in pair)
        s = pcm(make_file([both], b"Mus2")).stdout
        self.assertEqual(len(s), 2 * len(l))
        for i in range(len(l) // 2):
            self.assertEqual(s[4 * i:4 * i + 2], l[2 * i:2 * i + 2], i)
            self.assertEqual(s[4 * i + 2:4 * i + 4], r[2 * i:2 * i + 2], i)

    def test_seeking_starts_the_sound_at_the_key_frame(self):
        from test_mocwxs1 import KEY16, SKIP16
        blocks = stream(8, 20)
        data = make_file(chunked(blocks, [5, 5, 5, 5]), b"mus2",
                         pictures=[KEY16, SKIP16, KEY16, SKIP16])
        self.assertEqual(len(pcm(data).stdout), 20 * 128 * 2)
        # the third record is the key frame; 10 blocks (1280 samples = 0.08 s) come before it
        got = pcm(data, "-ss", "0.0799").stdout
        self.assertEqual(len(got), 10 * 128 * 2)

    def test_truncated_and_garbage_files_do_not_crash(self):
        data = make_file(chunked(stream(9, 10), [5, 5]), b"mus2")
        for cut in (260, 300, 330, 380, len(data) - 30):
            self.assertGreaterEqual(pcm(data[:cut]).returncode, 0, cut)
        rng = random.Random(3)
        for n in range(30):
            junk = bytes(rng.getrandbits(8) for _ in range(rng.choice((0, 3, 10, 40, 120, 400))))
            self.assertGreaterEqual(pcm(make_file([junk, junk], b"mus2")).returncode, 0, n)

    def test_real_clips(self):
        want = (("WXS1_TREO700", 2805504, "20b764f3c0ba5721b491c9f7c2e96dc3"),
                ("WXS1_TREO650", 2805760, "d83dd5127f537ddf288f9ad663fd85bf"))
        ran = 0
        for var, size, md5 in want:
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
            self.skipTest("WXS1_TREO700 / WXS1_TREO650 not set")


if __name__ == "__main__":
    unittest.main()
