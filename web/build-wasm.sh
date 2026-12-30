#!/usr/bin/env bash
# Build mobipeg's ffmpeg + ffprobe (with the quatric x264 fork, which carries
# the Mobiclip encoder) to WebAssembly, and assemble the static site in
# web/dist.  Needs emsdk on PATH (emcc, emconfigure, emmake).
# ffmpeg's CLI needs threads, so this is a pthreads build: the page must be
# cross-origin isolated (web/site/coi.js arranges that on static hosting).
#   web/build-wasm.sh [build-dir]
set -euo pipefail

SRC="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-$SRC/web/build}"
DEPS="$BUILD/deps"
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
PYODIDE_VERSION="0.29.0"
mkdir -p "$BUILD" "$DEPS" "$BUILD/tmp"
export TMPDIR="$BUILD/tmp"

# ── x264 (quatric fork) ────────────────────────────────────────────────────
if [ ! -f "$DEPS/lib/libx264.a" ]; then
  rm -rf "$BUILD/x264"
  git clone --depth=1 https://github.com/quatric/x264.git "$BUILD/x264"
  (cd "$BUILD/x264" &&
    emconfigure ./configure --prefix="$DEPS" --host=i686-gnu \
      --enable-static --disable-cli --disable-asm --disable-thread \
      --disable-opencl --extra-cflags="-O3 -pthread" &&
    emmake make -j"$JOBS" && emmake make install)
fi

# ── ffmpeg / ffprobe ───────────────────────────────────────────────────────
mkdir -p "$BUILD/ffmpeg"
cd "$BUILD/ffmpeg"
if [ ! -f ffbuild/config.mak ]; then
  EM_PKG_CONFIG_PATH="$DEPS/lib/pkgconfig" PKG_CONFIG_PATH="$DEPS/lib/pkgconfig" emconfigure "$SRC/configure" \
    --target-os=none --arch=x86_32 --enable-cross-compile \
    --cc=emcc --cxx=em++ --objcc=emcc --dep-cc=emcc \
    --ar=emar --ranlib=emranlib --nm=emnm \
    --disable-asm --disable-inline-asm --disable-x86asm --disable-stripping \
    --disable-autodetect --enable-pthreads --disable-w32threads --disable-os2threads \
    --disable-network --disable-doc --disable-debug --disable-ffplay \
    --enable-gpl --enable-version3 --enable-libx264 \
    --pkg-config-flags="--static" \
    --extra-cflags="-O3 -pthread -I$DEPS/include" \
    --extra-ldflags="-L$DEPS/lib -O3 -pthread"
  # Program-only link flags (configure's own test links must stay plain), and
  # emit ffmpeg_g.js + ffmpeg_g.wasm rather than an extension-less file.
  sed -i.bak 's/^EXESUF=.*/EXESUF=.js/' ffbuild/config.mak
  echo "LDEXEFLAGS += -sMODULARIZE -sEXPORT_NAME=createMobipeg -sEXIT_RUNTIME=1 \
-sPROXY_TO_PTHREAD -sPTHREAD_POOL_SIZE=4 -sALLOW_MEMORY_GROWTH -sINITIAL_MEMORY=64MB \
-sMAXIMUM_MEMORY=2GB -sSTACK_SIZE=5MB -sENVIRONMENT=worker -sFORCE_FILESYSTEM \
-sEXPORTED_RUNTIME_METHODS=FS" \
    >> ffbuild/config.mak
fi
emmake make -j"$JOBS"

# ── VidInjector9002-CLI (Package CIA) ───────────────────────────────────────
VI="$SRC/third_party/VidInjector9000"
git -C "$SRC" submodule update --init third_party/VidInjector9000
git -C "$VI" submodule update --init VidInjector9002-CLI/extern/nnc VidInjector9002-CLI/extern/libdarc
# upstream's static_assert(false) in a template fails on newer clang (as in build.yml)
sed -i.bak 's/static_assert(false, "Invalid use of UTF16fileToUTF8str/static_assert(sizeof(T*) == 0, "Invalid use of UTF16fileToUTF8str/' \
  "$VI/VidInjector9002-CLI/include/fs.hpp" && rm "$VI/VidInjector9002-CLI/include/fs.hpp.bak"
if [ ! -f "$DEPS/lib/libmbedcrypto.a" ]; then
  rm -rf "$BUILD/mbedtls"
  git clone --depth=1 --branch v3.6.2 https://github.com/Mbed-TLS/mbedtls.git "$BUILD/mbedtls"
  git -C "$BUILD/mbedtls" submodule update --init framework
  emcmake cmake -B "$BUILD/mbedtls/build" -S "$BUILD/mbedtls" -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DMBEDTLS_FATAL_WARNINGS=OFF \
    -DCMAKE_INSTALL_PREFIX="$DEPS"
  cmake --build "$BUILD/mbedtls/build" -j"$JOBS"
  cmake --install "$BUILD/mbedtls/build"
fi
emcmake cmake -B "$BUILD/vidinjector" -S "$VI/VidInjector9002-CLI" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$DEPS" -DCMAKE_FIND_ROOT_PATH="$DEPS" \
  -DCMAKE_EXE_LINKER_FLAGS="-sMODULARIZE -sEXPORT_NAME=createMobipeg -sEXIT_RUNTIME=1 \
-sALLOW_MEMORY_GROWTH -sSTACK_SIZE=8MB -sENVIRONMENT=worker -sFORCE_FILESYSTEM -sEXPORTED_RUNTIME_METHODS=FS"
cmake --build "$BUILD/vidinjector" -j"$JOBS"

# ── site ───────────────────────────────────────────────────────────────────
DIST="$SRC/web/dist"
rm -rf "$DIST"
mkdir -p "$DIST/py"
cp "$SRC"/web/site/* "$DIST/"
# a page per format in README.md, for people searching for one; writes sitemap.xml
python3 "$SRC/web/formats.py" "$DIST"
cp ffmpeg_g.js ffmpeg_g.wasm ffprobe_g.js ffprobe_g.wasm "$DIST/"
cp "$BUILD/vidinjector/VidInjector9002-CLI.js" "$BUILD/vidinjector/VidInjector9002-CLI.wasm" "$DIST/"
# Both tools run from tool.js, so their pthread workers must load their own
# script, not the worker's URL; emscripten's loader only looks at the latter.
for t in ffmpeg ffprobe; do
  grep -q '_scriptName=self.location.href' "$DIST/${t}_g.js"
  sed -i.bak 's/_scriptName=self.location.href/_scriptName=Module["mainScriptUrlOrBlob"]||self.location.href/' "$DIST/${t}_g.js"
  rm "$DIST/${t}_g.js.bak"
done
cp "$SRC/encode.py" "$SRC/mobipeg_tools.py" "$SRC/encode_gui.py" "$DIST/py/"
cp "$SRC/logo.png" "$DIST/"
cp "$SRC/logo.ico" "$DIST/favicon.ico"  # the Mobiclip "m", as in the GUI
# Pyodide is served from the same origin: cross-origin isolation blocks CDN scripts.
if [ ! -f "$BUILD/pyodide-$PYODIDE_VERSION/pyodide.js" ]; then
  mkdir -p "$BUILD/pyodide-$PYODIDE_VERSION"
  curl -fsSL "https://github.com/pyodide/pyodide/releases/download/$PYODIDE_VERSION/pyodide-core-$PYODIDE_VERSION.tar.bz2" |
    tar -xj -C "$BUILD/pyodide-$PYODIDE_VERSION" --strip-components=1
fi
mkdir -p "$DIST/pyodide"
cp "$BUILD/pyodide-$PYODIDE_VERSION"/{pyodide.js,pyodide.asm.js,pyodide.asm.wasm,python_stdlib.zip,pyodide-lock.json} "$DIST/pyodide/"
git -C "$SRC" rev-parse --short HEAD > "$DIST/version.txt" 2>/dev/null || true
# Scripts are cached for hours (the page for minutes), so each deploy gets its
# own script URLs; app.js passes the same ?v= on to the workers and their files.
V=$(cat "$DIST/version.txt" 2>/dev/null || date +%s)
sed -i.bak "s#src=\"app.js\"#src=\"app.js?v=$V\"#; s#href=\"style.css\"#href=\"style.css?v=$V\"#" "$DIST/index.html"
rm "$DIST/index.html.bak"
grep -q "app.js?v=$V" "$DIST/index.html"
echo "site in $DIST"
