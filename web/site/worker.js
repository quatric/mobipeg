// Runs the real encode.py (from the same commit as the site) in Pyodide.
// encode.py shells out to ffmpeg/ffprobe; shim.py routes those calls to
// runTool() below, which hands them to tool.js and blocks until it's done.
"use strict";
const V = self.location.search; // the deploy's version (?v=...), see app.js
importScripts("pyodide/pyodide.js");

const post = (type, data, transfer = []) => self.postMessage({ type, ...data }, transfer);
const log = (text, stream = "out") => post("log", { text, stream });
const SHARED_DIRS = ["/work", "/tmp"];

let pyodide, toolPort, ctrl, chunk;
const sent = new Map(); // path -> { contents, size } as last given to tool.js

function walk(FS, dir, out = [], dirs = null) {
  let names;
  try { names = FS.readdir(dir); } catch { return out; }
  for (const n of names) {
    if (n === "." || n === "..") continue;
    const p = `${dir}/${n}`;
    const st = FS.stat(p);
    if (FS.isDir(st.mode)) { dirs?.push(p); walk(FS, p, out, dirs); } else if (FS.isFile(st.mode)) out.push(p);
  }
  return out;
}

function receive() {
  const parts = [];
  let total = 0;
  for (;;) {
    Atomics.wait(ctrl, 0, 0);
    const n = Atomics.load(ctrl, 1), rest = Atomics.load(ctrl, 2);
    parts.push(chunk.slice(0, n));
    total += n;
    Atomics.store(ctrl, 0, 0);
    Atomics.notify(ctrl, 0);
    if (rest === 0) break;
  }
  const all = new Uint8Array(total);
  let o = 0;
  for (const p of parts) { all.set(p, o); o += p.length; }
  return all;
}

function hashBytes(buf, len) {
  let h1 = 0x811c9dc5, h2 = 0x9e3779b9;
  if (!buf) return "0:0";
  for (let i = 0; i < len; i++) {
    const b = buf[i];
    h1 = Math.imul(h1 ^ b, 0x01000193) >>> 0;
    h2 = Math.imul(h2 + b + (i & 255), 0x85ebca6b) >>> 0;
  }
  return `${h1}:${h2}`;
}

// Synchronous, called from Python.  Returns { code, stdout, stderr } with the
// captured streams as Uint8Array (or null when not captured).
function runTool(argv, stdinBytes, capOut, capErr, cwd, envJson) {
  const FS = pyodide.FS;
  const files = [], transfer = [], present = new Set(), dirs = [];
  for (const d of SHARED_DIRS) {
    for (const p of walk(FS, d, [], dirs)) {
      present.add(p);
      const node = FS.lookupPath(p).node;
      const last = sent.get(p);
      const hash = hashBytes(node.contents, node.usedBytes);
      if (last && last.size === node.usedBytes && last.hash === hash) continue;
      const data = node.contents ? node.contents.slice(0, node.usedBytes) : new Uint8Array(0);
      files.push({ path: p, data });
      transfer.push(data.buffer);
      sent.set(p, { size: node.usedBytes, hash });
    }
  }
  const removed = [...sent.keys()].filter((p) => !present.has(p));
  for (const p of removed) sent.delete(p);
  const stdin = stdinBytes ? new Uint8Array(stdinBytes) : null;
  const env = envJson ? JSON.parse(envJson) : null;
  toolPort.postMessage(
    { argv: [...argv].map(String), stdin, files, removed, dirs, capOut: !!capOut, capErr: !!capErr, cwd: cwd || FS.cwd(), env },
    transfer
  );

  const all = receive();
  const headLen = new DataView(all.buffer).getUint32(0, true);
  const header = JSON.parse(new TextDecoder().decode(all.subarray(4, 4 + headLen)));
  let o = 4 + headLen;
  const take = (n) => { const b = all.subarray(o, o + n); o += n; return b; };
  const out = take(header.outLen), err = take(header.errLen);
  for (const f of header.files) {
    const data = take(f.size);
    try { FS.mkdirTree(f.path.slice(0, f.path.lastIndexOf("/")) || "/"); } catch {}
    FS.writeFile(f.path, data);
    const node = FS.lookupPath(f.path).node;
    sent.set(f.path, { size: node.usedBytes, hash: hashBytes(node.contents, node.usedBytes) }); // tool.js already has it
  }
  for (const p of header.removed) {
    try { FS.unlink(p); } catch {}
    sent.delete(p);
  }
  return { code: header.code, stdout: capOut ? out : null, stderr: capErr ? err : null };
}
self.runTool = runTool;

async function init() {
  post("status", { text: "Loading Python…" });
  pyodide = await loadPyodide({ indexURL: "pyodide/" });
  pyodide.setStdout({ batched: (t) => log(t, "out") });
  pyodide.setStderr({ batched: (t) => log(t, "err") });
  post("status", { text: "Loading mobipeg…" });
  const files = await Promise.all(["py/encode.py", "py/mobipeg_tools.py", "py/encode_gui.py", "shim.py"].map(async (f) => {
    const r = await fetch(f + V);
    if (!r.ok) throw new Error(`${f}: HTTP ${r.status}`);
    return [f.split("/").pop(), await r.text()];
  }));
  for (const d of ["/mobipeg", "/work/in", "/work/out"]) pyodide.FS.mkdirTree(d);
  for (const [f, src] of files) pyodide.FS.writeFile(`/mobipeg/${f}`, src);
  for (const b of ["ffmpeg", "ffprobe", "VidInjector9002-CLI"]) pyodide.FS.writeFile(`/mobipeg/${b}`, "", { mode: 0o755 });
  const tables = pyodide.runPython(`
import sys, json
sys.path.insert(0, "/mobipeg")
import shim
json.dumps(shim.gui_tables())
`);
  const ver = await fetch("version.txt" + V).then((r) => (r.ok ? r.text() : "")).catch(() => "");
  post("ready", { tables: JSON.parse(tables), version: ver.trim() });
}

self.onmessage = ({ data }) => {
  if (data.type === "init") {
    toolPort = data.port;
    ctrl = new Int32Array(data.ctrl);
    chunk = new Uint8Array(data.chunk);
    init().catch((e) => post("fatal", { text: String((e && e.message) || e) }));
  } else if (data.type === "run") {
    try {
      for (const p of walk(pyodide.FS, "/work")) pyodide.FS.unlink(p);
      for (const f of data.files) pyodide.FS.writeFile(`/work/in/${f.name}`, new Uint8Array(f.buffer));
      pyodide.FS.chdir("/work/out");
      pyodide.globals.set("_argv", JSON.stringify(data.argv));
      const code = pyodide.runPython("import shim; shim.encode_main(_argv)");
      // Everything the run wrote under /work (decode writes next to its input).
      const inputs = new Set(data.files.map((f) => `/work/in/${f.name}`));
      const outputs = walk(pyodide.FS, "/work").filter((p) => !inputs.has(p)).map((p) => {
        const bytes = pyodide.FS.readFile(p);
        return { name: p.split("/").pop(), buffer: bytes.buffer };
      });
      post("done", { code, outputs }, outputs.map((o) => o.buffer));
    } catch (e) {
      log(String((e && e.message) || e), "err");
      post("done", { code: 1, outputs: [] });
    }
  }
};
