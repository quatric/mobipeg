#!/usr/bin/env python3
"""Play a GBA Video cartridge in mGBA and check what it puts on screen.

Runs `mGBA -g ROM` (the GDB stub), lets the cartridge play in real time,
interrupts it at the given moments, reads the Mode 3 frame buffer out of VRAM
and looks for exactly that picture among the frames our own decoder makes of
the same cartridge.  A match means the retail player decoded the stream to
what libavcodec says it should be.

    FFMPEG=./ffmpeg tools/gba_video/mgba_vram_match.py cart.gba 6,12,20

Only for cartridges that start playing on their own (Caimans 2.2 does; the
menu driven ones need a button press).  mGBA is started here and killed here.
"""
import hashlib
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gdbrsp import RSP  # noqa: E402

FFMPEG = os.environ.get("FFMPEG", "ffmpeg")
MGBA = os.environ.get("MGBA", "/Applications/mGBA.app/Contents/MacOS/mGBA")


def main():
    rom, times = sys.argv[1], [float(x) for x in sys.argv[2].split(",")]
    out = subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-i", rom, "-map", "0:v:0",
                          "-f", "framemd5", "-"], capture_output=True, text=True).stdout
    md5s = {}
    for line in out.splitlines():
        if line and not line.startswith("#"):
            f = [x.strip() for x in line.split(",")]
            md5s.setdefault(f[-1], int(f[2]))
    proc = subprocess.Popen([MGBA, "-g", rom], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        time.sleep(3)
        rsp = RSP(timeout=30)
        t0 = time.time()
        for t in times:
            rsp.send("c")
            time.sleep(max(0, t - (time.time() - t0)))
            rsp.s.sendall(b"\x03")
            rsp.recv()
            elapsed = time.time() - t0
            h = hashlib.md5(rsp.mem(0x06000000, 240 * 160 * 2)).hexdigest()
            print("t=%.1fs  vram %s  %s" % (
                elapsed, h, "= decoder frame %d" % md5s[h] if h in md5s else "no exact match"))
    finally:
        proc.kill()


if __name__ == "__main__":
    main()
