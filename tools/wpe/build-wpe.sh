#!/usr/bin/env bash
# Build a relocatable WPE WebKit SDK for THE WRLD OS on Ubuntu 24.04 x86_64.
# WPE WebKit 2.54.2, WPEPlatform headless + shared-memory rendering.
# No GTK, libwpe legacy API, Wayland/DRM, WebGL, AVIF/JXL or WebRTC. Video and
# audio stay enabled through GStreamer. Run as a normal user after installing
# tools/wpe/install-deps-ubuntu.sh (root or sudo).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WPE_VERSION=2.54.2
WPE_SHA256=f3284e19e47fcb5ac8c63c2e1c113dbd65b2423eb8a545f5b345707829004f56
PREFIX=${PREFIX:-$PWD/wpe-sdk}
OUT=${OUT:-$PWD/dist}
WORK=${WORK:-$PWD/work}
JOBS=${JOBS:-2}
export CCACHE_DIR=${CCACHE_DIR:-$PWD/.ccache}
ccache --max-size=4G >/dev/null
mkdir -p "$PREFIX" "$OUT" "$WORK"
TAR="$WORK/wpewebkit-$WPE_VERSION.tar.xz"
if [ ! -f "$TAR" ]; then
  curl --fail --location --retry 5 --retry-delay 5 -o "$TAR.part" "https://wpewebkit.org/releases/wpewebkit-$WPE_VERSION.tar.xz"
  mv "$TAR.part" "$TAR"
fi
echo "$WPE_SHA256  $TAR" | sha256sum -c -
SRC="$WORK/wpewebkit-$WPE_VERSION"
if [ ! -d "$SRC" ]; then
  tar -C "$WORK" -xf "$TAR"
  patch -d "$SRC" -p1 --forward <"$HERE/0001-webkit-exec-path-in-release-builds.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0002-cpu-shm-compositing.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0003-cpu-raster-filter-surfaces.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0004-cpu-raster-video.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0005-oss-audio-sink.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0006-raster-video-buffer-lifetime.patch"
  patch -d "$SRC" -p1 --forward <"$HERE/0007-cpu-before-gl-memory.patch"
fi
cmake -S "$SRC" -B "$SRC/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_INSTALL_LIBEXECDIR=lib/wpe \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DUSE_LD_LLD=ON \
  -DPORT=WPE \
  -DENABLE_WPE_PLATFORM=ON \
  -DENABLE_WPE_PLATFORM_HEADLESS=ON \
  -DENABLE_WPE_PLATFORM_DRM=OFF \
  -DENABLE_WPE_PLATFORM_WAYLAND=OFF \
  -DENABLE_WPE_LEGACY_API=OFF \
  -DENABLE_WPE_QT_API=OFF \
  -DENABLE_MINIBROWSER=OFF \
  -DENABLE_WEBDRIVER=OFF \
  -DENABLE_SPELLCHECK=OFF \
  -DENABLE_INTROSPECTION=OFF \
  -DENABLE_DOCUMENTATION=OFF \
  -DENABLE_JOURNALD_LOG=OFF \
  -DUSE_LIBBACKTRACE=OFF \
  -DUSE_SYSPROF_CAPTURE=OFF \
  -DUSE_ATK=OFF \
  -DUSE_GBM=OFF \
  -DENABLE_WEBGL=OFF \
  -DUSE_AVIF=OFF \
  -DUSE_JPEGXL=OFF \
  -DUSE_LCMS=OFF \
  -DUSE_GSTREAMER=ON \
  -DENABLE_VIDEO=ON \
  -DENABLE_WEB_AUDIO=ON \
  -DENABLE_MEDIA_SOURCE=ON \
  -DENABLE_MEDIA_STREAM=OFF \
  -DENABLE_WEB_RTC=OFF \
  -DUSE_GSTREAMER_WEBRTC=OFF \
  -DENABLE_ENCRYPTED_MEDIA=OFF \
  -DENABLE_SPEECH_SYNTHESIS=OFF \
  -DENABLE_GAMEPAD=OFF \
  -DENABLE_WEBXR=OFF \
  -DENABLE_BUBBLEWRAP_SANDBOX=OFF
ninja -C "$SRC/build" -j"$JOBS"
cmake --install "$SRC/build"
# pkg-config files are as relocatable as the binaries: two levels up from
# lib/pkgconfig is whichever prefix the SDK was unpacked into.
for pc in "$PREFIX"/lib/pkgconfig/*.pc; do
  sed -i \
    -e '1s|^prefix=.*|prefix=${pcfiledir}/../..|' \
    -e 's|^libdir=.*|libdir=${prefix}/lib|' \
    -e 's|^moduledir=.*|moduledir=${libdir}/wpe-platform-2.0/modules|' "$pc"
done
helpers="$PREFIX/lib/wpe/wpe-webkit-2.0"
for so in "$PREFIX"/lib/*.so*; do
  [ -L "$so" ] && continue
  patchelf --set-rpath '$ORIGIN' "$so"
done
for exe in "$helpers"/WPE*Process; do patchelf --set-rpath '$ORIGIN/../..' "$exe"; done
bundle="$PREFIX/lib/wpe-webkit-2.0/injected-bundle/libWPEInjectedBundle.so"
[ ! -f "$bundle" ] || patchelf --set-rpath '$ORIGIN/../..' "$bundle"
# Prove that this SDK really produces pixels before publishing it.
gcc -O2 -Wall -o "$WORK/wpe-smoke" "$HERE/smoke.c" \
  $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --cflags --libs-only-other wpe-webkit-2.0 wpe-platform-headless-2.0) \
  "$PREFIX/lib/libWPEWebKit-2.0.so" \
  $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --libs-only-l wpe-webkit-2.0 wpe-platform-headless-2.0 | sed 's/-lWPEWebKit-2.0//') \
  -Wl,-rpath,"$PREFIX/lib"
# If the WebProcess fails, keep its core and show where the CPU-only path broke.
if [ "$(id -u)" -eq 0 ]; then
  echo /tmp/wrld-wpe-core >/proc/sys/kernel/core_pattern
else
  echo /tmp/wrld-wpe-core | sudo tee /proc/sys/kernel/core_pattern >/dev/null
fi
set +e
ulimit -c unlimited
WPE_PLATFORM=headless WEBKIT_DMABUF_RENDERER_FORCE_SHM=1 WEBKIT_SKIA_ENABLE_CPU_RENDERING=1 JSC_useJIT=false \
  WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1 WEBKIT_EXEC_PATH="$helpers" \
  G_MESSAGES_DEBUG=all WEBKIT_DEBUG=Compositing,Rendering \
  "$WORK/wpe-smoke"
smoke_status=$?
set -e
if [ "$smoke_status" -ne 0 ] && [ -f /tmp/wrld-wpe-core ]; then
  gdb -q -batch -ex 'thread apply all bt 12' "$helpers/WPEWebProcess" /tmp/wrld-wpe-core || true
fi
[ "$smoke_status" -eq 0 ]
# The view is gone, but its helpers can take a moment to exit. Do not strip an
# executable while the kernel still has it mapped (ETXTBSY).
for _ in {1..50}; do
  pgrep -f "$helpers/WPEWebProcess" >/dev/null || break
  sleep 0.1
done
pkill -TERM -f "$helpers/WPEWebProcess" 2>/dev/null || true
pkill -TERM -f "$helpers/WPENetworkProcess" 2>/dev/null || true
find "$PREFIX/lib" -type f \( -name '*.so*' -o -name 'WPE*Process' \) -exec strip --strip-unneeded {} +
# Keep the engine and bundled third-party license notices with the SDK.
mkdir -p "$PREFIX/share/doc/wpe-webkit"
(cd "$SRC" && find Source -type f \( -iname 'license*' -o -iname 'copying*' -o -iname 'copyright*' \) -print0 | tar --null -cf - --files-from=-) | tar -xf - -C "$PREFIX/share/doc/wpe-webkit"
cp "$HERE/LICENSE" "$PREFIX/share/doc/wpe-webkit/BUILD-RECIPE-LICENSE"
name="wpe-webkit-$WPE_VERSION-ubuntu24.04-x86_64-wrld"
{
  echo "wpewebkit=$WPE_VERSION"
  echo "source=https://wpewebkit.org/releases/wpewebkit-$WPE_VERSION.tar.xz"
  echo "source_sha256=$WPE_SHA256"
  echo "frontend=WPEPlatform headless, shared memory, native Cairo"
  echo "media=GStreamer video, audio and Media Source Extensions enabled"
  echo "legacy_api=off"
  echo "gtk=off"
  echo "wayland=off"
  echo "drm=off"
  echo "webgl=off"
  echo "avif=off"
  echo "jpegxl=off"
  echo
  echo "# host dependencies of libWPEWebKit-2.0.so"
  ldd "$PREFIX/lib/libWPEWebKit-2.0.so.1" | awk '/=> \//{print $1, $3}' | grep -v "$PREFIX" | sort || true
} >"$PREFIX/MANIFEST.txt"
tar -C "$PREFIX" -cJf "$OUT/$name.tar.xz" .
(cd "$OUT" && sha256sum "$name.tar.xz" >"$name.tar.xz.sha256")
cp "$PREFIX/MANIFEST.txt" "$OUT/$name.manifest.txt"
echo "Built $OUT/$name.tar.xz"
