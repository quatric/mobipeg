#!/usr/bin/env python3
"""MobiClip HD (MOHD, "VX2"): the mocvx2 decoder and the AVI fourcc.

The pictures were compared, frame by frame and bit for bit, with the ones the Windows filter
mohd.ax makes (run in an x86 emulator), see doc/mobiclip_mohd.md.  The synthetic streams are
small made up frames on which the decoder and both code paths of the filter agree.  The sample
of the MPlayer site (V-codecs/MOHD/crap.avi) is not in the repository: set MOHD_SAMPLE to it to
check all its frames and, with their slice lists rewritten, the slice handling.
"""
import hashlib
import json
import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FFMPEG = os.environ.get("FFMPEG", os.path.join(HERE, "ffmpeg"))
FFPROBE = os.environ.get("FFPROBE", os.path.join(os.path.dirname(FFMPEG), "ffprobe"))
SAMPLE = os.environ.get("MOHD_SAMPLE")

SYNTHETIC = {
    "A": (32, 32, "1fa45a4b32a642f9cfb7f980c6d24c22", [
        "f901000020f4400001004423542faddafeb122d4eb08472c43f618a89db8b27304fc8e60b4f13e11f8bf3e137c85d2c590ae10412143bd12bcbf15dd73f1f93bdda38002",
        "4f0100000024000824002268828e8663f543de10e8feadb48ffc31f6e4afa596ef14418c2e2f71bdedac4a373476",
        "5b0100000034000824009768d3fd5c08c640365121a2459d5ed9573cebb75be5d1891571a21f78d066b164d4a90c60da",
        "0201000000500020910021a70741e2e7ef2e10c4f3a2c0f62caaac104d8fd408f66c6a2e0000",
        "e9000000005000209100d8a4b99c3393f6c9242738b9c5d9a0ef3c7ec613aa6580f0",
        "d70000000050002091007aa0a058e423079733448711e0da3ea186276a91006e",
    ]),
    "B": (64, 32, "c82686fa4d2d48d34a4925786b345ea2", [
        "7a01000020f4800001004623c24fb4dff72c4bde3ba5bda8e3ec0d3fa7b808a6f4da0530766b85c5870a9db20a2466a740654002",
        "b7010000801100010900001a000309000e1a91b8d23b174a5af2a81d79221e54da69c775fe233dc0ad18308f9ccef13a95c5baf84068e3844a5b0032",
        "f5000000005000409100b1a65e9c9d7be859fba977a79fdefcc745320ed77588f94f0060",
        "000100000036000424000068000c2400bb68da2da9617de2b2dd0a90159ee375be10cbef",
        "bc00000000500040910027a70f2b9fe6afdfb3eb02c0255db30df0d8",
        "de00000000580010910000a000309100eaa5b715375863cb8f898fec981ec098",
    ]),
    "C": (48, 32, "52a69ce81c8991298bcab383b21f2d1d", [
        "fb01000010ea04000000d0480c000000d04808000000d14820183016fd7c4bf768bf2acbc4a67ee224858bc59ff15b68414458ed3f752f0072d00eab21f6328c33e14003",
        "16010000002280000900001a80010900001a000109005e1a641ba5e3b5ef248565daf0d972840004",
        "18010000002280000900001a80010900001a00010900791a63fc292c49fc37cf166be8e849c70079",
        "0d020000003280000900001a80010900001a00010900601a2f05d1bbb32aae6202b8631da0a6c5337ce5301c4def4e32f842531b7fa4980ba5576dbcf0478765a83aba982046",
        "71020000003280000900001a80010900001a000109007e1aec894e98a615dece19f783f6519f478030b3f9a8153b9c308a69ffce0286268e3d3d3b1151d7b61f5c570635702a6bd18d964e5444c8e6b406330080",
        "df010000004800022400006800062400006800042400a769323446c870f3b5bf07e43790e374fe2a29eb49020ae521917d5778be6303de4121b9892d1a5602b4",
    ]),
}

SLICES_SEED2 = [[232,116,28,317,786,1536,408,55,122],[1920,160,160,80,320,160,480,160,160],[148,3452],[1905,1695],[960,320,2320],[960,2640],[2090,1510],[745,1549,469,837],[1699,1565,336],[661,789,33,9,334,605,804,284,81],[2930,96,574],[1024,120,864,1592],[2112,1150,144,194],[1437,452,1711],[1871,123,971,635],[3337,263],[3591,9],[3167,433],[1243,2357],[2066,13,42,182,1102,195],[1920,720,880,80],[309,2904,148,239],[3600],[2960,640],[201,728,190,1305,372,804],[3600],[1120,2480],[3600],[160,240,80,160,2880,80],[3600],[3600],[3332,268],[8,745,827,563,690,767],[18,131,472,395,394,1111,51,470,558],[1382,2218],[1838,1762],[188,894,1949,569],[383,246,295,1013,610,160,109,74,710],[3600],[523,1087,385,114,14,273,804,384,16],[74,988,11,324,323,763,193,190,734],[240,3360],[2400,1200],[400,80,880,960,720,560],[2557,1043],[1052,422,1433,693],[2156,1444],[146,3454],[456,3144],[3600],[3600],[101,330,460,58,911,43,230,610,857],[861,10,686,1248,311,484],[320,2720,560],[560,2880,160],[80,406,701,313,2,464,161,374,1099],[3520,80],[415,16,3169],[65,181,1437,167,905,421,151,54,219],[853,1559,1188]]

KEY_SLICES = [[60, [1570, 605, 628, 184, 613], "a889fe3649ab11361f01a775c3cd60e5"], [144, [3200, 400], "c4755763db95668a732b373db25758ed"], [257, [1891, 815, 894], "a012b04d7eb78b40a078975df1dc340b"], [352, [1760, 1200, 640], "459f0a808bf88e9845e25e75bf0e0797"], [419, [2720, 880], "0c48ab7d0cf533e4e2c945cbdaf85fd8"]]


def chunk(tag, data):
    return tag + struct.pack("<I", len(data)) + data + (b"\0" if len(data) & 1 else b"")


def avi(frames, w, h, extra=b"", tag=b"MOHD"):
    """a video only AVI; extra follows the 40 byte BITMAPINFOHEADER (the protected variant has 16)"""
    def lst(kind, data):
        return b"LIST" + struct.pack("<I", len(data) + 4) + kind + data

    avih = struct.pack("<IIIIIIIIII4I", 33333, 0, 0, 0x10, len(frames), 0, 1, 0, w, h, 0, 0, 0, 0)
    strh = (b"vids" + tag + struct.pack("<IHHIIIIIIII", 0, 0, 0, 0, 1001, 30000, 0, len(frames), 0,
                                         0xffffffff, 0) + struct.pack("<hhhh", 0, 0, w, h))
    strf = struct.pack("<IiiHHIIiiII", 40 + len(extra), w, h, 1, 24, struct.unpack("<I", tag)[0],
                       w * h * 3, 0, 0, 0, 0) + extra
    hdrl = lst(b"hdrl", chunk(b"avih", avih) + lst(b"strl", chunk(b"strh", strh) + chunk(b"strf", strf)))
    movi, idx, off = b"", b"", 4
    for f in frames:
        c = chunk(b"00dc", f)
        idx += b"00dc" + struct.pack("<III", 0x10, off, len(f))
        off += len(c)
        movi += c
    body = b"AVI " + hdrl + lst(b"movi", movi) + chunk(b"idx1", idx)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def decode(data, extra_args=()):
    """(md5 of the YUV 4:2:0 pictures, number of bytes of pictures, stderr)"""
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "x.avi")
        with open(p, "wb") as f:
            f.write(data)
        r = subprocess.run([FFMPEG, "-v", "error", "-i", p, "-an", "-fps_mode", "passthrough", "-c:v", "rawvideo", "-pix_fmt",
                            "yuv420p", *extra_args, "-f", "rawvideo", "-"], capture_output=True)
    return hashlib.md5(r.stdout).hexdigest(), len(r.stdout), r.stderr.decode(errors="replace")


# the bit twiddling of the sample's slice lists: the header, a new list, the payload as it was
def to_bits(frame):
    return "".join(format(b, "08b") for b in b"".join(
        frame[i + 1:i + 2] + frame[i:i + 1] for i in range(0, len(frame) & ~1, 2)))


def from_bits(bits):
    bits += "0" * (-len(bits) % 16)
    raw = bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8))
    return b"".join(raw[i + 1:i + 2] + raw[i:i + 1] for i in range(0, len(raw), 2))


def ue(v):
    v += 1
    return "0" * (v.bit_length() - 1) + format(v, "b")


def new_slices(frame, counts):
    """frame (with its length prefix) with its slice list replaced by counts"""
    bits = to_bits(frame[4:])
    pos = 1
    if bits[0] == "1":          # key frame: two flags and a 6 bit quantiser
        pos += 8
    else:                       # P frame: signed Exp-Golomb quantiser delta
        z = 0
        while bits[pos + z] == "0":
            z += 1
        pos += 2 * z + 1
    hdr = bits[:pos]
    z = 0
    while bits[pos + z] == "0":
        z += 1
    n = int(bits[pos + z:pos + 2 * z + 1], 2) - 1
    pos += 2 * z + 1 + 48 * n
    new = hdr + ue(len(counts)) + "".join(format(c, "016b") + format(0x5a5a5, "032b") for c in counts) + bits[pos:]
    return struct.pack("<I", len(new)) + from_bits(new)


def frames_of(path):
    with open(path, "rb") as f:
        d = f.read()
    i, out = d.index(b"movi") + 4, []
    while i < len(d) - 8:
        tag, size = d[i:i + 4], struct.unpack_from("<I", d, i + 4)[0]
        if tag == b"LIST":
            i += 12
            continue
        if tag == b"idx1":
            break
        if tag == b"00dc":
            out.append(d[i + 8:i + 8 + size])
        i += 8 + size + (size & 1)
    return out


class Synthetic(unittest.TestCase):
    def test_streams(self):
        for name, (w, h, md5, frames) in SYNTHETIC.items():
            data = avi([bytes.fromhex(f) for f in frames], w, h)
            got, size, err = decode(data)
            self.assertEqual(err, "", name)
            self.assertEqual(size, len(frames) * w * h * 3 // 2, name)
            self.assertEqual(got, md5, name)

    def test_probe(self):
        w, h, _, frames = SYNTHETIC["A"]
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.avi")
            with open(p, "wb") as f:
                f.write(avi([bytes.fromhex(x) for x in frames], w, h))
            out = subprocess.run([FFPROBE, "-v", "error", "-show_entries",
                                  "stream=codec_name,width,height,pix_fmt,nb_frames", "-of", "json", p],
                                 capture_output=True, check=True).stdout
        s = json.loads(out)["streams"][0]
        self.assertEqual((s["codec_name"], s["width"], s["height"], s["pix_fmt"]),
                         ("mocvx2", 32, 32, "yuv420p"))

    def test_other_fourccs(self):
        w, h, md5, frames = SYNTHETIC["A"]
        for tag in (b"mohd", b"VXS2", b"vxs2"):
            self.assertEqual(decode(avi([bytes.fromhex(f) for f in frames], w, h, tag=tag))[0], md5, tag)

    def test_truncated_frame_is_refused(self):
        w, h, _, frames = SYNTHETIC["A"]
        fr = [bytes.fromhex(f) for f in frames]
        got, size, err = decode(avi(fr[:2] + [fr[2][:-4]] + fr[3:], w, h))
        self.assertIn("truncated frame", err)
        self.assertEqual(size, 5 * w * h * 3 // 2)

    def test_protected_content_is_refused(self):
        w, h, _, frames = SYNTHETIC["A"]
        got, size, err = decode(avi([bytes.fromhex(f) for f in frames], w, h, extra=bytes(range(16))))
        self.assertEqual(size, 0)
        self.assertIn("protected", err)


@unittest.skipUnless(SAMPLE and os.path.exists(SAMPLE), "set MOHD_SAMPLE to crap.avi")
class Sample(unittest.TestCase):
    def test_all_frames(self):
        with open(SAMPLE, "rb") as f:
            got, size, err = decode(f.read())
        self.assertEqual(size, 540 * 1280 * 720 * 3 // 2)       # the 541st frame is cut off
        self.assertIn("truncated frame", err)
        self.assertEqual(got, "432778ebb5dfadc11e32ba3f60c947d3")

    def test_slices_in_p_frames(self):
        fr = frames_of(SAMPLE)[:60]
        data = avi([new_slices(f, c) for f, c in zip(fr, SLICES_SEED2)], 1280, 720)
        got, size, err = decode(data)
        self.assertEqual((err, size), ("", 60 * 1280 * 720 * 3 // 2))
        self.assertEqual(got, "9aac0bae4f21fb47b6f82fb31b96c997")

    def test_slices_in_key_frames(self):
        fr = frames_of(SAMPLE)
        for key, counts, md5 in KEY_SLICES:
            got, size, err = decode(avi([new_slices(fr[key], counts)], 1280, 720))
            self.assertEqual((err, got), ("", md5), (key, counts))


if __name__ == "__main__":
    unittest.main()
