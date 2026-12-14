// Runs ffmpeg / ffprobe (mobipeg's own, built to WebAssembly with threads)
// for the Python worker.  Each call gets a fresh instance, since ffmpeg's
// main() is not meant to run twice in one process.  The Python worker is
// blocked in Atomics.wait meanwhile, so the result goes back through a
// shared buffer in chunks rather than as a message.
"use strict";
const factories = {};
const V = self.location.search; // the deploy's version (?v=...), see app.js
importScripts("ffmpeg_g.js" + V);
factories.ffmpeg = self.createMobipeg;
importScripts("ffprobe_g.js" + V);
factories.ffprobe = self.createMobipeg;
importScripts("VidInjector9002-CLI.js" + V); // Package CIA; single-threaded
factories["VidInjector9002-CLI"] = self.createMobipeg;
const modules = {
  ffmpeg: WebAssembly.compileStreaming(fetch("ffmpeg_g.wasm" + V)),
  ffprobe: WebAssembly.compileStreaming(fetch("ffprobe_g.wasm" + V)),
  "VidInjector9002-CLI": WebAssembly.compileStreaming(fetch("VidInjector9002-CLI.wasm" + V)),
};

const store = new Map(); // path -> Uint8Array, mirrors the Python side's /work and /tmp
const SHARED_DIRS = ["/work", "/tmp"];
let ctrl, chunk;

const log = (text, stream) => self.postMessage({ type: "log", text, stream });

function walk(FS, dir, out = []) {
  let names;
  try { names = FS.readdir(dir); } catch { return out; }
  for (const n of names) {
    if (n === "." || n === "..") continue;
    const p = `${dir}/${n}`;
    const st = FS.stat(p);
    if (FS.isDir(st.mode)) walk(FS, p, out); else if (FS.isFile(st.mode)) out.push(p);
  }
  return out;
}
const parent = (p) => p.slice(0, p.lastIndexOf("/")) || "/";

function sendResult(header, blobs) {
  const head = new TextEncoder().encode(JSON.stringify(header));
  const total = 4 + head.length + blobs.reduce((n, b) => n + b.length, 0);
  const all = new Uint8Array(total);
  new DataView(all.buffer).setUint32(0, head.length, true);
  all.set(head, 4);
  let o = 4 + head.length;
  for (const b of blobs) { all.set(b, o); o += b.length; }
  for (let off = 0; ; ) {
    const n = Math.min(chunk.length, total - off);
    chunk.set(all.subarray(off, off + n));
    off += n;
    Atomics.store(ctrl, 1, n);
    Atomics.store(ctrl, 2, total - off);
    Atomics.store(ctrl, 0, 1);
    Atomics.notify(ctrl, 0);
    Atomics.wait(ctrl, 0, 1); // until the Python side has taken this chunk
    if (off >= total) break;
  }
}

async function run(req) {
  const name = String(req.argv[0]).split("/").pop().replace(/\.exe$/, "");
  for (const p of req.removed) store.delete(p);
  for (const f of req.files) store.set(f.path, f.data);
  if (!factories[name]) {
    log(`${name}: not in the web build`, "err");
    return sendResult({ code: 127, files: [], removed: [], outLen: 0, errLen: 0 }, []);
  }
  const out = [], err = [];
  const line = { out: [], err: [] };
  const flush = (k, progress) => {
    if (!line[k].length) return;
    log(new TextDecoder().decode(new Uint8Array(line[k])), progress ? "progress" : k);
    line[k] = [];
  };
  const sink = (k, capture, arr) => (c) => {
    if (c === null) return;
    c &= 255;
    if (capture) arr.push(c);
    else if (c === 10 || c === 13) flush(k, c === 13); // ffmpeg ends progress lines with \r
    else line[k].push(c);
  };
  let stdinPos = 0;
  const stdin = req.stdin;
  let M;
  const code = await new Promise((resolve) => {
    const Module = {
      arguments: req.argv.slice(1).map(String),
      thisProgram: name,
      mainScriptUrlOrBlob: `${name}_g.js${V}`, // pthread workers (ffmpeg/ffprobe only)
      stdin: () => (stdin && stdinPos < stdin.length ? stdin[stdinPos++] : null),
      stdout: sink("out", req.capOut, out),
      stderr: sink("err", req.capErr, err),
      preRun: [(m) => {
        const mod = m || Module;
        const env = mod.ENV || Module.ENV;
        if (env && req.env) {
          for (const [k, v] of Object.entries(req.env)) env[k] = String(v);
        }
        const FS = mod.FS;
        for (const d of [...SHARED_DIRS, ...req.dirs]) FS.mkdirTree(d); // empty ones too, e.g. /work/out
        for (const [p, data] of store) {
          FS.mkdirTree(parent(p));
          FS.writeFile(p, data);
        }
        FS.mkdirTree(req.cwd);
        FS.chdir(req.cwd);
      }],
      onExit: (c) => resolve(c),
      onAbort: (what) => { err.push(...new TextEncoder().encode(`${name} aborted: ${what}\n`)); resolve(1); },
      instantiateWasm(imports, done) {
        modules[name].then((mod) => WebAssembly.instantiate(mod, imports).then((inst) => done(inst, mod)));
        return {};
      },
    };
    M = Module;
    Promise.resolve(factories[name](Module)).then((inst) => { M = inst || Module; }, (e) => {
      err.push(...new TextEncoder().encode(`${name}: ${e}\n`));
      resolve(1);
    });
  });
  flush("out"); flush("err");

  // Hand back whatever the run created, changed or deleted.
  const FS = M.FS;
  const files = [], blobs = [], seen = new Set();
  for (const d of SHARED_DIRS) {
    for (const p of walk(FS, d)) {
      seen.add(p);
      const node = FS.lookupPath(p).node;
      const old = store.get(p);
      const len = node.usedBytes;
      if (old && old.length === len) {
        let same = true;
        const cur = node.contents;
        for (let i = 0; i < len; i++) {
          if (old[i] !== cur[i]) { same = false; break; }
        }
        if (same) continue;
      }
      const data = node.contents ? node.contents.slice(0, len) : new Uint8Array(0);
      store.set(p, data);
      files.push({ path: p, size: data.length });
      blobs.push(data);
    }
  }
  const removed = [...store.keys()].filter((p) => !seen.has(p));
  for (const p of removed) store.delete(p);
  const header = { code, files, removed, outLen: out.length, errLen: err.length };
  sendResult(header, [new Uint8Array(out), new Uint8Array(err), ...blobs]);
}

self.onmessage = ({ data }) => {
  if (data.type === "init") {
    ctrl = new Int32Array(data.ctrl);
    chunk = new Uint8Array(data.chunk);
    data.port.onmessage = ({ data: req }) => run(req).catch((e) => {
      log(String(e && e.stack || e), "err");
      sendResult({ code: 1, files: [], removed: [], outLen: 0, errLen: 0 }, []);
    });
  }
};
