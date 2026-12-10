#!/bin/sh
# Builds mobipeg's ffmpeg and ffprobe for old Macs: one Mach-O each with a PowerPC slice (Mac OS X 10.3 and
# later, G3 and up) and an i386 slice (10.4 and later). The regular macOS build needs 11.0.
#
# It runs in the powerpc-apple-darwin8 cross toolchain
#   ghcr.io/variantxyz/gcc-powerpc-apple-darwin8:build-gcc-14.2-MacOSXSDK10.4u
# (GCC 14 for PowerPC, cctools' ld64 for both CPUs, the 10.4u SDK), with clang for the i386 slice, nasm,
# pkg-config, git and curl added:
#   scripts/build-legacy-mac.sh        ffmpeg and ffprobe into build/legacy/out
# Built in: the codecs written in this tree and the Mobiclip-capable x264 fork (https://github.com/quatric/x264,
# needed for Mobiclip encoding); no other external libraries, no network and no ffplay.
set -e
cd "$(dirname "$0")/.."
TOP=$PWD
B=$TOP/build/legacy
OUT=$B/out
JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
T=powerpc-apple-darwin8
SDKS=${LEGACY_SDKS:-$B/sdk}
SDK=$SDKS/MacOSX10.4u.sdk
SDK103=$SDKS/MacOSX10.3.9.sdk
mkdir -p "$B" "$OUT" "$SDKS"

# ---- SDKs: the image's 10.4u SDK has its libraries cut down to PowerPC and a crt1.o rebuilt for today's
# linker; make a copy with the i386 slices back, and fetch the 10.3.9 SDK to check that the PowerPC build
# only uses what 10.3 has. ----
if [ ! -f "$SDK/.ready" ]; then
  rm -rf "$SDK"
  cp -a /usr/local/MacOSX10.4u.sdk "$SDK"
  (cd "$SDK/usr/lib" && for f in $(find . -name '*.universal'); do mv "$f" "${f%.universal}"; done)
  $T-lipo -thin i386 "$SDK/usr/lib/crt1.o" -output "$B/crt1-i386.o"
  $T-lipo -create "$B/crt1-i386.o" /usr/local/MacOSX10.4u.sdk/usr/lib/crt1.o -output "$SDK/usr/lib/crt1.o"
  touch "$SDK/.ready"
fi
if [ ! -d "$SDK103" ]; then
  curl -fsSL https://github.com/phracker/MacOSX-SDKs/releases/download/11.3/MacOSX10.3.9.sdk.tar.xz | tar -C "$SDKS" -xJ
fi

# the 10.4u assert.h predates C11's static_assert, which ffmpeg needs
mkdir -p "$B/ccinc"
printf '%s\n' '#include_next <assert.h>' '#if !defined(static_assert) && !defined(__cplusplus)' \
  '#define static_assert _Static_assert' '#endif' > "$B/ccinc/assert.h"

LD=$(command -v $T-ld)
cc_for() {
  case $1 in
  ppc)  echo "$T-gcc -isysroot $SDK -mmacosx-version-min=10.3 -static-libgcc -I$B/ccinc" ;;
  i386) echo "clang -target i386-apple-darwin8 -isysroot $SDK -mmacosx-version-min=10.4 -fuse-ld=$LD -Wno-unused-command-line-argument -I$B/ccinc" ;;
  esac
}
# runtime helpers the compiler calls: for PowerPC the few 10.3 lacks (scripts/legacy-ppc-runtime.c), for i386
# (64-bit division and the like) Apple's GCC 4.0 libgcc from the SDK, as clang has none this old
libs_for() {
  case $1 in
  ppc)  echo "$B/ppc-runtime.o" ;;
  i386) echo "$SDK/usr/lib/gcc/i686-apple-darwin9/4.0.1/libgcc.a" ;;
  esac
}
$T-gcc -isysroot "$SDK" -mmacosx-version-min=10.3 -O2 -c scripts/legacy-ppc-runtime.c -o "$B/ppc-runtime.o"

# ---- the PowerPC slice must only use what Mac OS X 10.3.9 has ----
check_103() {
  undef=$($T-nm -arch ppc -u "$1" | sed 's/^ *//' | sort -u)
  have=$B/have-103.txt
  if [ ! -f "$have" ]; then
    find "$SDK103/usr/lib" "$SDK103/System/Library/Frameworks" -type f \( -name '*.dylib' -o ! -name '*.*' \) |
      while read -r f; do $T-nm -arch ppc -gU "$f" 2>/dev/null; done | awk 'NF >= 3 {print $NF}' | sort -u > "$have"
  fi
  missing=$(echo "$undef" | comm -23 - "$have" | grep -v '^\.objc_class_name_' || true)
  for d in $($T-otool -arch ppc -L "$1" | sed -n 's/^[[:space:]]*\(\/[^ ]*\) (.*/\1/p'); do
    [ -e "$SDK103$d" ] || missing="$missing $d"
  done
  if [ -n "$(echo $missing)" ]; then
    echo "error: $1 (ppc) uses what Mac OS X 10.3.9 does not have:" $missing >&2
    exit 1
  fi
  if $T-otool -arch ppc -L "$1" | grep -q libgcc_s; then echo "error: $1 needs libgcc_s" >&2; exit 1; fi
}

for arch in ppc i386; do
  BLD=$B/ffmpeg-$arch
  rm -rf "$BLD"; mkdir -p "$BLD"
  printf '#!/bin/sh\nexec %s "$@"\n' "$(cc_for $arch)" > "$BLD/legacy-cc"
  case $arch in
  ppc)  CXXCMD=$(echo "$(cc_for ppc)" | sed "s/^$T-gcc/$T-g++/") ;;
  i386) CXXCMD=$(echo "$(cc_for i386)" | sed 's/^clang/clang++/') ;;
  esac
  printf '#!/bin/sh\nexec %s "$@"\n' "$CXXCMD" > "$BLD/legacy-cxx"
  chmod +x "$BLD/legacy-cc" "$BLD/legacy-cxx"
  case $arch in
  ppc)  min=10.3; XHOST=powerpc-apple-darwin; XEXTRA=--disable-asm; FARCH="--arch=ppc --cpu=g3 --enable-altivec --enable-runtime-cpudetect" ;;
  i386) min=10.4; XHOST=i686-apple-darwin; XEXTRA=; FARCH="--arch=x86_32 --cpu=pentium-m --disable-inline-asm" ;;
  esac
  # the Mobiclip x264 fork, static, with its own assembly where this CPU has some
  X=$B/x264-$arch
  if [ ! -d "$B/x264-src" ]; then git clone -q --depth 1 https://github.com/quatric/x264.git "$B/x264-src"; fi
  rm -rf "$X" "$BLD/x264-prefix"; mkdir -p "$X"
  (cd "$B/x264-src" && tar cf - --exclude=.git .) | (cd "$X" && tar xf -)
  (cd "$X" && env CC="$BLD/legacy-cc" AR=$T-ar RANLIB=$T-ranlib STRIP=$T-strip ./configure --host=$XHOST \
      --prefix="$BLD/x264-prefix" --enable-static --disable-cli --disable-opencl --disable-lavf --disable-swscale \
      --disable-ffms --disable-gpac --disable-lsmash --bit-depth=8 --chroma-format=420 $XEXTRA \
      --extra-cflags=-mmacosx-version-min=$min --extra-ldflags=-mmacosx-version-min=$min 2>&1 | tail -40 &&
    test -f config.mak &&
    make -j"$JOBS" > make.log 2>&1 && make install-lib-static > install.log 2>&1) ||
    { ls -la "$X" | head -20; cat "$X/config.log" 2>&1 | tail -n 40; tail -n 40 "$X/make.log" 2>&1; exit 1; }
  LIBS=$(libs_for $arch)
  # PowerPC calls reach +/-16 MB and the text is bigger. crt1.o calls main directly and the linker cannot put an
  # island there, so main is a small stub right after crt1 that calls the real one (fftools' main, renamed);
  # -fno-reorder-functions keeps GCC from moving main into __text_startup, after all the other code
  LDORDER=; MAINSTUB=0
  if [ $arch = ppc ]; then
    printf 'int legacy_real_main(int, char **);\nint main(int argc, char **argv) { return legacy_real_main(argc, argv); }\n' > "$BLD/main-stub.c"
    $T-gcc -isysroot "$SDK" -mmacosx-version-min=10.3 -O1 -fno-reorder-functions -c "$BLD/main-stub.c" -o "$BLD/main-stub.o"
    MAINSTUB=1
  fi
  echo "== $arch: ffmpeg"
  (cd "$BLD" && export PKG_CONFIG_PATH=$BLD/x264-prefix/lib/pkgconfig PKG_CONFIG_LIBDIR=$BLD/x264-prefix/lib/pkgconfig &&
    "$TOP/configure" --target-os=darwin $FARCH --enable-cross-compile --cc="$BLD/legacy-cc" --cxx="$BLD/legacy-cxx" \
      --ar=$T-ar --ranlib=$T-ranlib --nm=$T-nm --strip=$T-strip \
      --disable-autodetect --disable-doc --disable-debug --disable-network --disable-ffplay \
      --disable-avdevice --enable-static --disable-shared --enable-gpl --enable-version3 --enable-libx264 \
      --pkg-config=pkg-config --pkg-config-flags=--static \
      --extra-cflags="-mmacosx-version-min=$min -I$BLD/x264-prefix/include" \
      --extra-ldflags="-mmacosx-version-min=$min -L$BLD/x264-prefix/lib -Wl,-dead_strip_dylibs $LDORDER" \
      --extra-libs="$LIBS" > configure.log 2>&1 ||
      { tail -40 configure.log; tail -60 ffbuild/config.log; exit 1; }
    if [ $MAINSTUB = 1 ]; then
      printf '%s\n' 'fftools/ffmpeg.o fftools/ffprobe.o: CFLAGS += -Dmain=legacy_real_main -Wno-error=missing-prototypes' \
        "LDFLAGS := $BLD/main-stub.o \$(LDFLAGS)" >> ffbuild/config.mak
    fi
    make -k -j"$JOBS" ffmpeg ffprobe > make.log 2>&1 ||
      { grep -n -B3 -A12 -E "rror|ld: |Undefined" make.log | head -120; tail -15 make.log; exit 1; })
done

for p in ffmpeg ffprobe; do
  $T-lipo -create "$B/ffmpeg-ppc/$p" "$B/ffmpeg-i386/$p" -output "$OUT/$p"
  check_103 "$OUT/$p"
done
echo "built $OUT/ffmpeg and $OUT/ffprobe"
