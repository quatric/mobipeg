"use strict";
const $ = (s) => document.querySelector(s);
const $$ = (s) => [...document.querySelectorAll(s)];
let worker = null;
let tables = null;
let busy = false;
let blobUrls = [];
// The deploy's version, from this script's own URL (?v=...): the workers and
// what they load get it too, so a cached older copy is never mixed in.
const V = new URL(document.currentScript.src).search;
let playRun = false;    // the running decode is for the Play tab
let playQueued = false; // a file waits for the decoder to finish loading
let lastRun = "";       // the label of the last run, to know where outputs came from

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
  input.onchange = () => { show(); if (input.id === "play-in") playFile(); };
  z.ondragover = (e) => { e.preventDefault(); z.classList.add("over"); };
  z.ondragleave = () => z.classList.remove("over");
  z.ondrop = (e) => {
    e.preventDefault();
    z.classList.remove("over");
    if (e.dataTransfer.files.length) { input.files = e.dataTransfer.files; show(); if (input.id === "play-in") playFile(); }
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
    document.title = `${lead} ${t.text} | ${t.app}`;
  } else if (t.done && document.hidden) document.title = `${t.state === "ok" ? "✓" : "✗"} ${t.text} | ${t.app}`;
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
  const stereo = has(tables.STEREO_FORMATS, f) || (f.endsWith("3d") && f !== "flipnote3d");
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
  $("#play-run").disabled = busy; // with no file yet, it opens the file picker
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
function dedupeFiles(files) {
  const seen = new Set();
  return files.map((file, i) => {
    let name = file.name;
    if (seen.has(name)) name = `${i}_${name}`;
    seen.add(name);
    return { file, name };
  });
}
function encodeArgv(local, names = null) {
  const f1 = $("#enc-in").files[0] || { name: "input.mp4" };
  const in2 = $("#enc-in2").files[0];
  const p = (f, idx) => (local ? f.name : `/work/in/${names ? names[idx] : f.name}`);
  const a = [fmt(), $("#enc-audio").value, p(f1, 0)];
  if (in2 && !$(".stereo").hidden) a.push(p(in2, 1));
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
function ciaArgv(local, names = null) {
  let idx = 0;
  const p = (f) => (local ? f.name : `/work/in/${names ? names[idx++] : f.name}`);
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
let runSeq = 0;
async function run(argv, files, label) {
  const seq = ++runSeq;
  const targetWorker = worker;
  busy = true;
  refreshButtons();
  lastRun = label;
  status(`${label}…`, "busy");
  for (const u of blobUrls) URL.revokeObjectURL(u);
  blobUrls = [];
  $("#results").hidden = true;
  let payload;
  try {
    payload = await Promise.all(files.map(async (entry) => {
      const file = entry.file || entry;
      return { name: entry.name || file.name, buffer: await file.arrayBuffer() };
    }));
  } catch (e) {
    // The file was moved, changed or deleted after it was chosen, or is too big to read.
    if (seq !== runSeq) return;
    busy = false;
    playRun = false;
    refreshButtons();
    status("Could not read the input file; choose it again.", "fail");
    print(String(e), "err");
    return;
  }
  if (!busy || seq !== runSeq || worker !== targetWorker) return;
  targetWorker.postMessage({ type: "run", argv, files: payload }, payload.map((f) => f.buffer));
}
$("#enc-run").onclick = () => {
  const files = [$("#enc-in").files[0]];
  const in2 = $("#enc-in2").files[0];
  if (in2 && !$(".stereo").hidden) files.push(in2);
  const staged = dedupeFiles(files);
  run(encodeArgv(false, staged.map((s) => s.name)), staged, "Encoding");
};
$("#dec-run").onclick = () => run(decodeArgv(false), [$("#dec-in").files[0]], "Decoding");
$("#cia-run").onclick = () => {
  const staged = dedupeFiles(ciaFiles());
  run(ciaArgv(false, staged.map((s) => s.name)), staged, "Packaging");
};
$("#ins-run").onclick = () => run(["inspect", `/work/in/${$("#ins-in").files[0].name}`], [$("#ins-in").files[0]], "Inspecting");
document.addEventListener("click", (e) => {
  if (e.target.matches("[data-help]")) { e.preventDefault(); if (!busy && tables) run(["--help"], [], "Help"); }
});

const MIME = {
  mp4: "video/mp4", m4v: "video/mp4", wav: "audio/wav", m4a: "audio/mp4", mkv: "video/x-matroska", avi: "video/x-msvideo",
  webm: "video/webm", mov: "video/quicktime", mp3: "audio/mpeg", ogg: "audio/ogg", oga: "audio/ogg", opus: "audio/ogg",
  flac: "audio/flac", aac: "audio/aac",
};
const extOf = (name) => name.split(".").pop().toLowerCase();

// ── Play tab: what the browser plays itself starts at once; anything else
// goes through `encode.py decode` (MP4 / WAV) and plays when that is done.
let playUrl = null;
function resetPlayer() {
  const v = $("#play-video");
  v.pause();
  v.removeAttribute("src");
  v.load();
  if (playUrl) URL.revokeObjectURL(playUrl);
  playUrl = null;
  $("#player").hidden = true;
  $("#play-save").hidden = true;
}
function startPlayer(url, note) {
  const v = $("#play-video");
  v.onloadedmetadata = () => v.classList.toggle("audio", v.videoWidth === 0);
  v.src = url;
  $("#play-note").textContent = note;
  $("#player").hidden = false;
  v.play().catch(() => {}); // autoplay may be refused; the controls are there
}
// Resolves true once the browser has read the file's header, false if it can't.
function playsNatively(url, video) {
  return new Promise((resolve) => {
    const probe = document.createElement("video");
    const done = (ok) => { clearTimeout(timer); probe.onloadedmetadata = probe.onerror = null; probe.removeAttribute("src"); probe.load(); resolve(ok); };
    const timer = setTimeout(() => done(false), 8000);
    probe.preload = "metadata";
    // A video whose picture the browser can't decode often still loads, as sound only.
    probe.onloadedmetadata = () => done(video ? probe.videoWidth > 0 : probe.duration > 0);
    probe.onerror = () => done(false);
    probe.src = url;
  });
}
async function playFile() {
  const f = $("#play-in").files[0];
  if (!f || busy) return;
  resetPlayer();
  const type = f.type || MIME[extOf(f.name)] || "";
  if (type && $("#play-video").canPlayType(type)) {
    const url = URL.createObjectURL(f);
    if (await playsNatively(url, type.startsWith("video/"))) {
      playUrl = url;
      startPlayer(url, `${f.name}, played directly by your browser.`);
      status("Playing", "ok");
      return;
    }
    URL.revokeObjectURL(url);
  }
  if (!tables) {
    playQueued = true;
    status("Loading the decoder; the file plays as soon as it is ready…", "busy");
    return;
  }
  // decode writes MPEG-4 Part 2, which no browser plays; its --ffmpeg-args come
  // after its own -c:v, so H.264 in 4:2:0 replaces it for playback.
  const ff = ["-c:v", "libx264", "-preset", "ultrafast", "-crf", "20", "-pix_fmt", "yuv420p"];
  const secs = parseFloat($("#play-limit").value);
  if (secs > 0) ff.unshift("-t", String(secs));
  playRun = true;
  run(["decode", `/work/in/${f.name}`, "--eyes", $("#play-eyes").value, "--ffmpeg-args", ff.join(" ")], [f], "Decoding for playback");
}
$("#play-run").onclick = () => ($("#play-in").files[0] ? playFile() : $("#play-in").click());
// From the Decode tab: the same file, played through the Play tab's H.264 decode.
$("#preview-play").onclick = () => {
  const f = $("#dec-in").files[0];
  if (!f || busy) return;
  const dt = new DataTransfer();
  dt.items.add(f);
  $("#play-in").files = dt.files;
  $("#play-in").dispatchEvent(new Event("change"));
  $('.tabs [data-tab="play"]').click();
};
function showPlayOutputs(outputs, name) {
  const o = outputs.find((x) => ["mp4", "wav", "m4a"].includes(extOf(x.name)));
  if (!o) {
    showOutputs(outputs);
    $("#play-note").textContent = "Nothing playable came out of this file; see the console output.";
    $("#player").hidden = false;
    return false;
  }
  const ext = extOf(o.name);
  playUrl = URL.createObjectURL(new Blob([o.buffer], { type: MIME[ext] }));
  const save = $("#play-save");
  save.href = playUrl;
  save.download = o.name.split("/").pop();
  const n = o.buffer.byteLength;
  save.textContent = `Save as .${ext} (${n < 1048576 ? `${Math.ceil(n / 1024)} KiB` : `${(n / 1048576).toFixed(1)} MiB`})`;
  save.hidden = false;
  startPlayer(playUrl, `${name}, decoded in your browser.`);
  return true;
}
function showOutputs(outputs) {
  const list = $("#outputs");
  list.replaceChildren();
  const preview = $("#preview");
  preview.hidden = true;
  preview.removeAttribute("src");
  const note = (text, offerPlay) => {
    $("#preview-note span").textContent = text;
    $("#preview-play").hidden = !offerPlay;
    $("#preview-note").hidden = false;
  };
  $("#preview-note").hidden = true;
  const decoded = lastRun === "Decoding" && $("#dec-in").files[0];
  // A browser that can't decode the picture shows its own "no supported format and
  // MIME type" error, or plays the sound under a black box: hide it and say why.
  preview.onerror = preview.onloadedmetadata = () => {
    if (preview.hidden || (!preview.error && (preview.videoWidth > 0 || !/\.mp4$/i.test(preview.dataset.name || "")))) return;
    preview.hidden = true;
    preview.removeAttribute("src");
    note(`Your browser can't show ${preview.dataset.name}'s picture. Download it to play it in VLC or mpv.`, !!decoded);
  };
  for (const o of outputs) {
    const ext = o.name.split(".").pop().toLowerCase();
    const url = URL.createObjectURL(new Blob([o.buffer], { type: MIME[ext] || "application/octet-stream" }));
    blobUrls.push(url);
    const li = document.createElement("li");
    const a = document.createElement("a");
    a.href = url;
    a.download = o.name.split("/").pop();
    a.textContent = a.download;
    li.append(a, `, ${(o.buffer.byteLength / 1048576).toFixed(2)} MiB`);
    list.append(li);
    if (decoded && ext === "mp4") {
      // decode writes MPEG-4 Part 2 video, which browsers can't play.
      note("The .mp4 uses MPEG-4 Part 2 video, which browsers can't play: download it for VLC or mpv, or play it here.", true);
    } else if (preview.hidden && $("#preview-note").hidden && (ext === "mp4" || ext === "wav" || ext === "m4a")) {
      preview.dataset.name = a.download;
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
  worker = new Worker("worker.js" + V);
  tool = new Worker("tool.js" + V);
  // A worker that dies for a reason of its own (not a conversion error, which it reports itself) is worth knowing about.
  for (const [name, w] of [["worker", worker], ["tool", tool]])
    w.addEventListener("error", (e) => {
      const why = e.message ? `${e.message} (${e.filename}:${e.lineno})` : "its script did not load";
      try { window.Sentry?.captureMessage(`${name} failed: ${why}`, "error"); } catch {}
      // With no message, or before "ready", nothing else will ever report back.
      if (e.message && tables) return;
      runSeq++;
      busy = false;
      playRun = false;
      tables = null;
      refreshButtons();
      status("The converter could not load. Check your connection and reload the page.", "fail");
      print(`${name}: ${why}`, "err");
    });
  const chan = new MessageChannel();
  const ctrl = new SharedArrayBuffer(16), chunk = new SharedArrayBuffer(CHUNK);
  tool.postMessage({ type: "init", port: chan.port2, ctrl, chunk }, [chan.port2]);
  worker.postMessage({ type: "init", port: chan.port1, ctrl, chunk }, [chan.port1]);
  worker.onmessage = onMessage;
  tool.onmessage = onMessage;
}
$("#stop").onclick = () => {
  runSeq++;
  busy = false;
  playRun = false;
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
      if (playQueued) { playQueued = false; playFile(); }
      break;
    case "done":
      busy = false;
      refreshButtons();
      let playing = false;
      if (playRun) {
        playRun = false;
        if (data.code === 0) playing = showPlayOutputs(data.outputs, $("#play-in").files[0]?.name || "");
      } else showOutputs(data.outputs);
      status(data.code === 0 ? (playing ? "Playing" : "Finished") : `Failed (exit code ${data.code})`, data.code === 0 ? "ok" : "fail");
      break;
    case "fatal":
      status(`Could not start: ${data.text}`, "fail");
      print(data.text, "err");
      break;
  }
}
start();
