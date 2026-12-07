"use strict";
const $ = (s) => document.querySelector(s);
const $$ = (s) => [...document.querySelectorAll(s)];
let worker = null;
let tables = null;
let busy = false;
let blobUrls = [];

// ── theme: auto → light → dark ─────────────────────────────────────────────
const THEMES = ["auto", "light", "dark"];
function setTheme(t) {
  document.documentElement.dataset.theme = t;
  localStorage.setItem("theme", t);
  $("#theme").title = `Theme: ${t}`;
  $("#theme").textContent = { auto: "◐", light: "☀", dark: "☾" }[t];
}
setTheme(document.documentElement.dataset.theme);
$("#theme").onclick = () => setTheme(THEMES[(THEMES.indexOf(document.documentElement.dataset.theme) + 1) % 3]);

// ── tabs ───────────────────────────────────────────────────────────────────
for (const b of $$(".tabs button")) {
  b.onclick = () => {
    for (const o of $$(".tabs button")) o.setAttribute("aria-selected", String(o === b));
    for (const p of $$(".panel")) p.hidden = p.dataset.panel !== b.dataset.tab;
  };
}

// ── file drop zones ────────────────────────────────────────────────────────
for (const z of $$(".drop")) {
  const input = z.querySelector("input");
  const label = z.querySelector("span");
  const hint = label.textContent;
  const show = () => {
    const f = input.files[0];
    z.classList.toggle("has", !!f);
    label.textContent = f ? `${f.name}  (${(f.size / 1048576).toFixed(1)} MiB)` : hint;
    refreshButtons();
  };
  input.onchange = show;
  z.ondragover = (e) => { e.preventDefault(); z.classList.add("over"); };
  z.ondragleave = () => z.classList.remove("over");
  z.ondrop = (e) => {
    e.preventDefault();
    z.classList.remove("over");
    if (e.dataTransfer.files.length) { input.files = e.dataTransfer.files; show(); }
  };
}

// ── console ────────────────────────────────────────────────────────────────
const con = $("#console");
let lastProgress = null;
function print(text, cls) {
  const atBottom = con.scrollHeight - con.scrollTop - con.clientHeight < 30;
  if (cls === "progress") {
    if (!lastProgress) { lastProgress = document.createElement("span"); lastProgress.className = "progress"; con.append(lastProgress); }
    lastProgress.textContent = text + "\n";
  } else {
    lastProgress = null;
    const s = document.createElement("span");
    if (cls) s.className = cls;
    s.textContent = text.endsWith("\n") ? text : text + "\n";
    con.append(s);
  }
  if (atBottom) con.scrollTop = con.scrollHeight;
}
$("#clear").onclick = () => { con.textContent = ""; lastProgress = null; };

function status(text, state = "") {
  $("#status").textContent = text;
  $(".status").className = `status ${state}`;
  $("#busy").hidden = state !== "busy";
  titleStatus(text, state);
}

// ── page title: shows a run's progress, so it can be followed from another tab ──
const title = { base: document.title, app: "mobipeg", state: "", text: "", pct: null, dur: 0, t0: 0, timer: 0, done: false };
function showTitle() {
  const t = title;
  if (t.state === "busy") {
    const s = Math.floor((performance.now() - t.t0) / 1000);
    const lead = t.pct != null ? `${t.pct}%` : `⏳ ${Math.floor(s / 60)}:${String(s % 60).padStart(2, "0")}`;
    document.title = `${lead} ${t.text} — ${t.app}`;
  } else if (t.done && document.hidden) document.title = `${t.state === "ok" ? "✓" : "✗"} ${t.text} — ${t.app}`;
  else document.title = t.base;
}
function titleStatus(text, state) {
  const t = title;
  if (state === "busy" && t.state !== "busy") { t.t0 = performance.now(); clearInterval(t.timer); t.timer = setInterval(showTitle, 1000); }
  if (state === "busy" && text !== t.text) { t.pct = null; t.dur = 0; }
  if (state !== "busy") { clearInterval(t.timer); t.done = t.state === "busy"; }
  t.state = state;
  t.text = text;
  showTitle();
}
// ffmpeg's "Duration:" then "time=" lines, or a line starting with a percentage (wit).
function titleLog(line) {
  const t = title;
  if (t.state !== "busy") return;
  const hms = (m) => +m[1] * 3600 + +m[2] * 60 + +m[3];
  let m = line.match(/Duration: (\d+):(\d\d):(\d\d(?:\.\d+)?)/);
  if (m) t.dur = hms(m);
  else if ((m = line.match(/time=(\d+):(\d\d):(\d\d(?:\.\d+)?)/)) && t.dur) t.pct = Math.min(99, Math.floor((hms(m) / t.dur) * 100));
  else if ((m = line.match(/^\s*(\d{1,3})(?:\.\d+)?%/))) t.pct = Math.min(99, +m[1]);
  else return;
  showTitle();
}
document.addEventListener("visibilitychange", () => { if (!document.hidden) { title.done = false; showTitle(); } });

// ── format / audio pickers, straight from encode_gui.py's tables ───────────
const fmt = () => tables.formats_map[$("#enc-fmt").value];
const has = (list, v) => (list || []).includes(v);
function onFormat() {
  const f = fmt();
  const audio = tables.audio_options[f] || ["none"];
  $("#enc-audio").replaceChildren(...audio.map((a) => new Option(a, a)));
  const stereo = has(tables.STEREO_FORMATS, f) || f.endsWith("3d");
  for (const el of $$(".stereo")) el.hidden = !stereo;
  for (const el of $$(".video-only")) el.hidden = has(tables.AUDIO_ONLY_FORMATS, f);
  for (const el of $$(".mobi")) el.hidden = !has(tables.MOBI_SIZE_FORMATS, f);
}
$("#enc-fmt").onchange = onFormat;

function refreshButtons() {
  $("#stop").hidden = !busy;
  $("#enc-run").disabled = busy || !tables || !$("#enc-in").files[0];
  $("#dec-run").disabled = busy || !tables || !$("#dec-in").files[0];
  $("#ins-run").disabled = busy || !tables || !$("#ins-in").files[0];
  $("#cia-run").disabled = busy || !tables || !$("#cia-in").files[0];
}

// POSIX-ish word split for the free-text option boxes.
function shellSplit(s) {
  const out = [];
  let cur = null, q = null;
  for (let i = 0; i < s.length; i++) {
    const c = s[i];
    if (q) { if (c === q) q = null; else if (c === "\\" && q === '"' && i + 1 < s.length) cur += s[++i]; else cur += c; }
    else if (c === "'" || c === '"') { q = c; cur ??= ""; }
    else if (/\s/.test(c)) { if (cur !== null) out.push(cur); cur = null; }
    else if (c === "\\" && i + 1 < s.length) cur = (cur ?? "") + s[++i];
    else cur = (cur ?? "") + c;
  }
  if (cur !== null) out.push(cur);
  return out;
}
const quote = (a) => (/^[\w@%+=:,./-]+$/.test(a) ? a : `'${a.replace(/'/g, `'\\''`)}'`);

// Build encode.py's argv; `local` gives the version to paste into a terminal.
function encodeArgv(local) {
  const p = (f) => (local ? f.name : `/work/in/${f.name}`);
  const a = [fmt(), $("#enc-audio").value, p($("#enc-in").files[0] || { name: "input.mp4" })];
  const in2 = $("#enc-in2").files[0];
  if (in2 && !$(".stereo").hidden) a.push(p(in2));
  const opt = (flag, v, skip = "") => { v = String(v).trim(); if (v && v !== skip) a.push(flag, v); };
  if (!has(tables.AUDIO_ONLY_FORMATS, fmt())) {
    opt("--scale", $("#enc-scale").value);
    opt("--fps", $("#enc-fps").value);
    opt("--keyframes", $("#enc-keyframes").value, "0");
  }
  opt("--audio-rate", $("#enc-arate").value, "0");
  if (has(tables.MOBI_SIZE_FORMATS, fmt())) {
    opt("--qp", $("#enc-qp").value, "0");
    opt("--bitrate", $("#enc-bitrate").value);
    if ($("#enc-2pass").checked) a.push("--multipass", "2");
  }
  opt("--ffmpeg-args", $("#enc-ffargs").value);
  const extra = shellSplit($("#enc-extra").value);
  a.push(...extra);
  // One thread in the browser: encode in one piece rather than in chunks.
  if (!local && !extra.some((x) => x.startsWith("--jobs"))) a.push("--jobs", "1");
  a.push("--outdir", local ? "out/" : "/work/out");
  return a;
}
function decodeArgv(local) {
  const f = $("#dec-in").files[0] || { name: "input.mo" };
  const a = ["decode", local ? f.name : `/work/in/${f.name}`];
  if ($("#dec-eyes").value) a.push("--eyes", $("#dec-eyes").value);
  if ($("#dec-ffargs").value.trim()) a.push("--ffmpeg-args", $("#dec-ffargs").value.trim());
  return a;
}
function ciaArgv(local) {
  const p = (f) => (local ? f.name : `/work/in/${f.name}`);
  const f = $("#cia-in").files[0] || { name: "movie.moflex" };
  const a = ["cia", p(f)];
  const opt = (flag, v) => { v = v.trim(); if (v) a.push(flag, v); };
  opt("--cia-title", $("#cia-title").value);
  opt("--cia-long-title", $("#cia-long").value);
  opt("--cia-publisher", $("#cia-pub").value);
  if ($("#cia-icon").files[0]) a.push("--cia-icon", p($("#cia-icon").files[0]));
  if ($("#cia-banner").files[0]) a.push("--cia-banner", p($("#cia-banner").files[0]));
  a.push(...shellSplit($("#cia-extra").value));
  const stem = f.name.replace(/\.[^.]*$/, "");
  a.push("-o", local ? `${stem}.cia` : `/work/out/${stem}.cia`);
  return a;
}
const ciaFiles = () => ["#cia-in", "#cia-icon", "#cia-banner"].map((s) => $(s).files[0]).filter(Boolean);

const copy = (argv) => {
  const cmd = "python3 encode.py " + argv.map(quote).join(" ");
  navigator.clipboard.writeText(cmd).then(() => status("Command copied", "ok"), () => print(cmd, "cmd"));
};
$("#enc-copy").onclick = () => tables && copy(encodeArgv(true));
$("#dec-copy").onclick = () => tables && copy(decodeArgv(true));
$("#cia-copy").onclick = () => tables && copy(ciaArgv(true));

// ── running ────────────────────────────────────────────────────────────────
async function run(argv, files, label) {
  busy = true;
  refreshButtons();
  status(`${label}…`, "busy");
  for (const u of blobUrls) URL.revokeObjectURL(u);
  blobUrls = [];
  $("#results").hidden = true;
  const payload = await Promise.all(files.map(async (f) => ({ name: f.name, buffer: await f.arrayBuffer() })));
  worker.postMessage({ type: "run", argv, files: payload }, payload.map((f) => f.buffer));
}
$("#enc-run").onclick = () => {
  const files = [$("#enc-in").files[0]];
  const in2 = $("#enc-in2").files[0];
  if (in2 && !$(".stereo").hidden) files.push(in2);
  run(encodeArgv(false), files, "Encoding");
};
$("#dec-run").onclick = () => run(decodeArgv(false), [$("#dec-in").files[0]], "Decoding");
$("#cia-run").onclick = () => run(ciaArgv(false), ciaFiles(), "Packaging");
$("#ins-run").onclick = () => run(["inspect", `/work/in/${$("#ins-in").files[0].name}`], [$("#ins-in").files[0]], "Inspecting");
document.addEventListener("click", (e) => {
  if (e.target.matches("[data-help]")) { e.preventDefault(); if (!busy && tables) run(["--help"], [], "Help"); }
});

const MIME = { mp4: "video/mp4", wav: "audio/wav", m4a: "audio/mp4", mkv: "video/x-matroska", avi: "video/x-msvideo" };
function showOutputs(outputs) {
  const list = $("#outputs");
  list.replaceChildren();
  const preview = $("#preview");
  preview.hidden = true;
  preview.removeAttribute("src");
  for (const o of outputs) {
    const ext = o.name.split(".").pop().toLowerCase();
    const url = URL.createObjectURL(new Blob([o.buffer], { type: MIME[ext] || "application/octet-stream" }));
    blobUrls.push(url);
    const li = document.createElement("li");
    const a = document.createElement("a");
    a.href = url;
    a.download = o.name.split("/").pop();
    a.textContent = a.download;
    li.append(a, ` — ${(o.buffer.byteLength / 1048576).toFixed(2)} MiB`);
    list.append(li);
    if (preview.hidden && (ext === "mp4" || ext === "wav" || ext === "m4a")) {
      preview.src = url;
      preview.hidden = false;
    }
  }
  $("#results").hidden = outputs.length === 0;
}

// encode.py runs in worker.js; ffmpeg/ffprobe in tool.js.  worker.js blocks
// on a shared buffer while a tool runs, so the page must be cross-origin
// isolated (coi.js).
const CHUNK = 16 << 20;
let tool = null;
function start() {
  if (!self.crossOriginIsolated) {
    // coi.js reloads the page once its service worker is in charge; give it a moment.
    if ("serviceWorker" in navigator && !sessionStorage.getItem("coi-reloaded") && !start.waited) {
      start.waited = true;
      status("Preparing…", "busy");
      setTimeout(start, 5000);
      return;
    }
    status("This browser could not enable the isolation WebAssembly threads need. Reload, or try a current Chrome, Edge, Firefox or Safari.", "fail");
    return;
  }
  worker?.terminate();
  tool?.terminate();
  worker = new Worker("worker.js");
  tool = new Worker("tool.js");
  const chan = new MessageChannel();
  const ctrl = new SharedArrayBuffer(16), chunk = new SharedArrayBuffer(CHUNK);
  tool.postMessage({ type: "init", port: chan.port2, ctrl, chunk }, [chan.port2]);
  worker.postMessage({ type: "init", port: chan.port1, ctrl, chunk }, [chan.port1]);
  worker.onmessage = onMessage;
  tool.onmessage = onMessage;
}
$("#stop").onclick = () => {
  busy = false;
  tables = null;
  refreshButtons();
  print("Stopped.", "err");
  start();
};

function onMessage({ data }) {
  switch (data.type) {
    case "status": status(data.text, "busy"); break;
    case "log": titleLog(data.text); print(data.text, data.stream === "err" ? "err" : data.stream === "progress" ? "progress" : data.text.startsWith("$ ") ? "cmd" : ""); break;
    case "ready":
      tables = data.tables;
      if (!$("#enc-fmt").options.length) {
        $("#enc-fmt").replaceChildren(...Object.keys(tables.formats_map).map((k) => new Option(k, k)));
        onFormat();
      }
      if (data.version) $("#version").textContent = data.version;
      status("Ready", "ok");
      refreshButtons();
      break;
    case "done":
      busy = false;
      refreshButtons();
      showOutputs(data.outputs);
      status(data.code === 0 ? "Finished" : `Failed (exit code ${data.code})`, data.code === 0 ? "ok" : "fail");
      break;
    case "fatal":
      status(`Could not start: ${data.text}`, "fail");
      print(data.text, "err");
      break;
  }
}
start();
