"""Glue that lets the unmodified encode.py run in Pyodide.

* subprocess calls go to the WebAssembly ffmpeg/ffprobe (worker.js runTool),
  run synchronously one after another;
* threads run inline, since the browser build has a single thread;
* the GUI's format tables are read straight out of encode_gui.py, so the
  site lists exactly what the desktop GUI of the same commit does.
"""

import ast
import concurrent.futures
import importlib.util
import io
import json
import os
import shlex
import subprocess
import sys
import threading

import js
from pyodide.ffi import to_js

PIPE, DEVNULL, STDOUT = subprocess.PIPE, subprocess.DEVNULL, subprocess.STDOUT
os.environ.update(FFMPEG="/mobipeg/ffmpeg", FFPROBE="/mobipeg/ffprobe",
                  VIDINJECTOR="/mobipeg/VidInjector9002-CLI", OUTDIR="/work/out")
os.cpu_count = lambda: 1


def _tool(argv, data, cap_out, cap_err, cwd=None, env=None):
    src_env = os.environ if env is None else env
    mobi_env = {k: str(v) for k, v in src_env.items() if k.startswith("MOBI_")}
    r = js.runTool(to_js(argv), to_js(data) if data is not None else None, cap_out, cap_err,
                   os.path.abspath(cwd or os.getcwd()), json.dumps(mobi_env))
    out = r.stdout.to_bytes() if cap_out else None  # JS null is JsNull, not None
    err = r.stderr.to_bytes() if cap_err else None
    return int(r.code), out, err


def _stdin_bytes(src):
    if src is None or src == DEVNULL or src == PIPE:
        return None
    if isinstance(src, int):
        return os.read(src, 1 << 30)
    data = src.read() if hasattr(src, "read") else src
    return data.encode() if isinstance(data, str) else data


def _deliver(dest, data):
    """Write captured output to a file object the caller passed as stdout/stderr."""
    if data and dest not in (None, PIPE, DEVNULL) and hasattr(dest, "write"):
        try:
            dest.write(data)
        except TypeError:
            dest.write(data.decode(errors="replace"))


class Popen:
    def __init__(self, args, stdin=None, stdout=None, stderr=None, text=None,
                 universal_newlines=None, encoding=None, errors=None, shell=False, cwd=None, env=None, **_):
        self.args = args
        self.argv = [os.fspath(a) for a in (shlex.split(args) if isinstance(args, str) else args)]
        self.text = bool(text or universal_newlines or encoding)
        self._spec = (stdout, stderr)
        self.cwd = cwd
        self.env = env
        self.returncode, self.pid = None, 1
        self.stdout = self.stderr = None
        self.stdin = io.BytesIO() if stdin == PIPE else None
        if stdin != PIPE:
            self._run(_stdin_bytes(stdin))

    def _run(self, data):
        out_to, err_to = self._spec
        code, out, err = _tool(self.argv, data, out_to is not None, err_to is not None, self.cwd, self.env)
        if err_to == STDOUT:
            out, err = (out or b"") + (err or b""), None
        _deliver(out_to, out)
        _deliver(err_to, err)
        wrap = (lambda b: io.StringIO(b.decode(errors="replace"))) if self.text else io.BytesIO
        self.stdout = wrap(out or b"") if out_to == PIPE else None
        self.stderr = wrap(err or b"") if err_to == PIPE else None
        self.returncode = code

    def _ensure(self, extra=None):
        if self.returncode is None:
            data = self.stdin.getvalue() if self.stdin else b""
            if extra:
                data += extra.encode() if isinstance(extra, str) else extra
            self._run(data)

    def communicate(self, input=None, timeout=None):
        self._ensure(input)
        return (self.stdout.read() if self.stdout else None,
                self.stderr.read() if self.stderr else None)

    def wait(self, timeout=None):
        self._ensure()
        return self.returncode

    def poll(self):
        return self.wait()

    def kill(self):
        pass

    terminate = send_signal = lambda self, *a: None

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.wait()
        return False


def run(args, *, input=None, capture_output=False, check=False, timeout=None,
        stdin=None, stdout=None, stderr=None, **kw):
    if capture_output:
        stdout = stderr = PIPE
    with Popen(args, stdin=PIPE if input is not None else stdin,
               stdout=stdout, stderr=stderr, **kw) as p:
        out, err = p.communicate(input)
    cp = subprocess.CompletedProcess(args, p.returncode, out, err)
    if check:
        cp.check_returncode()
    return cp


def call(*a, **kw):
    return run(*a, **kw).returncode


def check_call(*a, **kw):
    return run(*a, check=True, **kw).returncode


def check_output(*a, **kw):
    kw.setdefault("stdout", PIPE)
    return run(*a, check=True, **kw).stdout


subprocess.Popen, subprocess.run = Popen, run
subprocess.call, subprocess.check_call, subprocess.check_output = call, check_call, check_output


class _InlineExecutor:
    def __init__(self, *a, **kw):
        pass

    def submit(self, fn, *a, **kw):
        f = concurrent.futures.Future()
        try:
            f.set_result(fn(*a, **kw))
        except BaseException as e:  # noqa: BLE001 - handed to the caller via the future
            f.set_exception(e)
        return f

    def map(self, fn, *its, **kw):
        return [fn(*a) for a in zip(*its)]

    def shutdown(self, *a, **kw):
        pass

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False


concurrent.futures.ThreadPoolExecutor = _InlineExecutor


def _thread_start(self):
    self._started.set()
    try:
        self.run()
    finally:
        self._is_stopped = True


threading.Thread.start = _thread_start
threading.Thread.join = lambda self, timeout=None: None
threading.Thread.is_alive = lambda self: False


GUI_TABLES = (
    "formats_map", "audio_options", "AUDIO_ONLY_FORMATS", "ENCODE_EXTENSIONS",
    "STEREO_FORMATS", "NO_AUDIO_FORMATS", "MOBI_SIZE_FORMATS",
)


def gui_tables():
    gui = importlib.util.find_spec("encode_gui").origin  # located, not imported (it needs tkinter)
    tree = ast.parse(open(gui, encoding="utf-8").read())
    found = {}
    for node in ast.walk(tree):
        if not isinstance(node, ast.Assign):
            continue
        for t in node.targets:
            name = getattr(t, "id", None) or getattr(t, "attr", None)
            if name in GUI_TABLES and name not in found:
                try:
                    v = ast.literal_eval(node.value)
                except ValueError:
                    continue
                found[name] = sorted(v) if isinstance(v, (set, frozenset)) else v
    return found


_ENCODE_ENV_KEYS = ("QUANT", "QP", "MOBI_QYX", "MOBI_SUBME", "MOBI_SKIP", "MOBI_INTRA_ONLY")


def encode_main(argv_json):
    argv = json.loads(argv_json)
    print("$ encode.py " + " ".join(shlex.quote(a) for a in argv), flush=True)
    saved_env = {k: os.environ.get(k) for k in _ENCODE_ENV_KEYS}
    sys.argv = ["/mobipeg/encode.py"] + argv
    sys.modules.pop("encode", None)
    try:
        import encode
        encode.main()
        code = 0
    except SystemExit as e:
        code = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
        if isinstance(e.code, str):
            print(e.code, file=sys.stderr)
    finally:
        for k, v in saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    sys.stdout.flush()
    sys.stderr.flush()
    return code
