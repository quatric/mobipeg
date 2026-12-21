"""Self-check for web/site/shim.py outside the browser: fakes the Pyodide
bridge so encode.py's ffmpeg calls run a native build, then encodes and
decodes a short clip through the shim.

    MOBIPEG_BIN=/path/to/native/build python3 web/test_shim.py
"""

import json
import os
import subprocess
import sys
import tempfile
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("MOBIPEG_BIN", ROOT)
REAL_POPEN = subprocess.Popen


class _Bytes:
    def __init__(self, b):
        self.b = b

    def to_bytes(self):
        return self.b


def run_tool(argv, data, cap_out, cap_err, cwd=None, env=None):
    argv = [os.path.join(BIN, os.path.basename(argv[0]))] + list(argv[1:])
    p = REAL_POPEN(argv, stdin=subprocess.PIPE, cwd=cwd,
                   env={**os.environ, **json.loads(env or "{}")},
                   stdout=subprocess.PIPE if cap_out else None,
                   stderr=subprocess.PIPE if cap_err else None)
    out, err = p.communicate(data or b"")
    return types.SimpleNamespace(code=p.returncode, stdout=_Bytes(out), stderr=_Bytes(err))


sys.modules["js"] = types.SimpleNamespace(runTool=run_tool)
ffi = types.ModuleType("pyodide.ffi")
ffi.to_js = lambda x: x
sys.modules["pyodide"] = types.ModuleType("pyodide")
sys.modules["pyodide.ffi"] = ffi
sys.path[:0] = [os.path.join(ROOT, "web", "site"), ROOT]

import shim  # noqa: E402

if not os.path.isfile(os.path.join(BIN, "ffmpeg")):
    sys.exit(f"skip: no native ffmpeg in {BIN} (set MOBIPEG_BIN)")

tables = shim.gui_tables()
assert tables["formats_map"]["Wii Mobiclip .mo"] == "mo"
assert "adpcm" in tables["audio_options"]["mo"]

with tempfile.TemporaryDirectory() as tmp:
    src = os.path.join(tmp, "in.mp4")
    REAL_POPEN([os.path.join(BIN, "ffmpeg"), "-v", "error", "-f", "lavfi", "-i",
                "testsrc=size=320x240:rate=30:duration=2", "-f", "lavfi", "-i",
                "sine=duration=2", "-shortest", src]).wait()
    out = os.path.join(tmp, "out")
    os.environ["OUTDIR"] = out  # the shim points it at the browser's /work/out
    # Default --jobs, so the chunked path runs through the inline thread shim.
    assert shim.encode_main(json.dumps(["mo", "adpcm", src, "--outdir", out])) == 0
    mo = [f for f in os.listdir(out) if f.endswith(".mo")]
    assert mo, os.listdir(out)
    assert shim.encode_main(json.dumps(["decode", os.path.join(out, mo[0])])) == 0
    assert any(f.endswith(".mp4") for f in os.listdir(out))
print("shim OK")
