#!/usr/bin/env bash
# Builds the minimal LGPL FFmpeg that QuicRemote loads (Phase 5d B):
#   - viewer: the H.264 and HEVC decoders with D3D11 hardware decoding (d3d11va);
#   - host (x64 only): the vendor encoders NVENC, AMF and QSV, plus Media Foundation's.
# Nothing GPL or non-free goes in: no --enable-gpl, no --enable-nonfree. Shared libraries, so the
# DLLs can be replaced (LGPL), built with the static CRT like the rest of QuicRemote (no VC++
# redistributable on the PCs).
#
# Runs in MSYS2's bash inside an MSVC environment (vcvarsall first, then MSYS2_PATH_TYPE=inherit),
# as .github/workflows/ffmpeg.yml does. MSYS2's own link.exe must not shadow MSVC's.
#
#   qr/deps/ffmpeg/build.sh x64|arm64 OUT_DIR
#
# OUT_DIR gets bin/*.dll, lib/*.lib, include/, licenses/ and BUILD.txt (the source commits and the
# configure line: how this build was made, as the LGPL asks).
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=versions.env
. "$here/versions.env"

arch="${1:?x64 or arm64}"
mkdir -p "${2:?output directory}"
out="$(cd "$2" && pwd)"
# Always a /d/... path: a D:/ path in PKG_CONFIG_PATH would split at its colon.
work="$(cygpath -u "${WORK_DIR:-$PWD/.ffmpeg-work}")/$arch"
deps="$work/deps"
rm -rf "$work"
mkdir -p "$work/src" "$deps/include" "$deps/lib/pkgconfig"
# Native tools (cl, cmake, the .pc files they read) get D:/style paths; MSYS2 tools take either.
deps_w="$(cygpath -m "$deps")"
prefix="$work/install"
prefix_w="$(cygpath -m "$prefix")"

command -v cl >/dev/null || { echo "cl.exe is not on PATH: run this inside an MSVC environment" >&2; exit 1; }
case "$(command -v link)" in
  /usr/bin/*) echo "MSYS2's link.exe shadows MSVC's: rename /usr/bin/link.exe" >&2; exit 1 ;;
esac

# fetch URL COMMIT DIR [SPARSE-PATTERN...]: one commit, shallow, checked.
fetch() {
  local url="$1" commit="$2" dir="$3"
  shift 3
  git init -q "$dir"
  git -C "$dir" remote add origin "$url"
  if [ "$#" -gt 0 ]; then
    git -C "$dir" config core.sparseCheckout true
    printf '%s\n' "$@" > "$dir/.git/info/sparse-checkout"
    git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$commit"
  else
    git -C "$dir" fetch -q --depth 1 origin "$commit"
  fi
  git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
  if [ "$(git -C "$dir" rev-parse HEAD)" != "$commit" ]; then
    echo "$url: checked out $(git -C "$dir" rev-parse HEAD), expected $commit" >&2
    exit 1
  fi
}

mkdir -p "$out/licenses"

if [ "$arch" = x64 ]; then
  echo "== nv-codec-headers $NVCODEC_TAG"
  fetch https://github.com/FFmpeg/nv-codec-headers "$NVCODEC_COMMIT" "$work/src/nv-codec-headers"
  make -s -C "$work/src/nv-codec-headers" PREFIX="$deps_w" install
  head -n 30 "$work/src/nv-codec-headers/include/ffnvcodec/nvEncodeAPI.h" > "$out/licenses/nv-codec-headers.txt"

  echo "== AMF headers $AMF_TAG"
  fetch https://github.com/GPUOpen-LibrariesAndSDKs/AMF "$AMF_COMMIT" "$work/src/amf" \
    '/amf/public/include/' '/LICENSE.txt'
  mkdir -p "$deps/include/AMF"
  cp -r "$work/src/amf/amf/public/include/." "$deps/include/AMF/"
  cp "$work/src/amf/LICENSE.txt" "$out/licenses/AMF.txt"

  echo "== libvpl $LIBVPL_TAG"
  fetch https://github.com/intel/libvpl "$LIBVPL_COMMIT" "$work/src/libvpl"
  cmake -S "$(cygpath -m "$work/src/libvpl")" -B "$(cygpath -m "$work/build-vpl")" -G "NMake Makefiles" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps_w" \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF -DINSTALL_EXAMPLE_CODE=OFF \
    -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
  cmake --build "$(cygpath -m "$work/build-vpl")"
  cmake --install "$(cygpath -m "$work/build-vpl")"
  # The static dispatcher reads the registry and formats GUIDs; its vpl.pc doesn't say so.
  sed -i 's/^Libs: \(.*\)$/Libs: \1 -ladvapi32 -lole32/' "$deps/lib/pkgconfig/vpl.pc"
  grep '^Libs:' "$deps/lib/pkgconfig/vpl.pc"
  cp "$work/src/libvpl/LICENSE" "$out/licenses/libvpl.txt"
fi

echo "== FFmpeg $FFMPEG_TAG"
fetch https://github.com/FFmpeg/FFmpeg "$FFMPEG_COMMIT" "$work/src/ffmpeg"
# QuicRemote's own changes, each a small patch in patches/ (applied in name order; the release's
# source archive carries them applied, plus the patch files).
patches=("$here"/patches/*.patch)
for p in "${patches[@]}"; do
  [ -e "$p" ] || continue
  echo "   patch $(basename "$p")"
  git -C "$work/src/ffmpeg" apply --whitespace=nowarn "$p"
done

args=(
  --toolchain=msvc --prefix="$prefix_w"
  --enable-shared --disable-static --disable-debug
  --disable-programs --disable-doc --disable-network
  --disable-autodetect --disable-everything
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample --disable-swscale
  --enable-d3d11va
  --enable-decoder=h264,hevc --enable-parser=h264,hevc
  --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2
  --pkg-config-flags=--static
  --extra-cflags="-MT -I$deps_w/include"
  --extra-ldflags="-LIBPATH:$deps_w/lib"
)
case "$arch" in
  x64)
    args+=(
      --arch=x86_64 --target-os=win64
      --enable-mediafoundation --enable-ffnvcodec --enable-nvenc --enable-amf --enable-libvpl
      --enable-encoder=h264_nvenc,hevc_nvenc,h264_amf,hevc_amf,h264_qsv,hevc_qsv,h264_mf,hevc_mf
    )
    ;;
  arm64)
    # Decoding only, for the viewer. No assembly yet: decoding runs on the GPU.
    args+=(--arch=aarch64 --target-os=win32 --enable-cross-compile --disable-asm)
    ;;
  *) echo "unknown arch $arch" >&2; exit 1 ;;
esac

mkdir -p "$work/build-ffmpeg"
cd "$work/build-ffmpeg"
export PKG_CONFIG_PATH="$deps/lib/pkgconfig"
if ! "$work/src/ffmpeg/configure" "${args[@]}"; then
  tail -n 60 ffbuild/config.log >&2
  exit 1
fi
make -j"$(nproc)"
make install

cp -r "$prefix/bin" "$prefix/lib" "$prefix/include" "$out/"
rm -rf "$out/lib/pkgconfig"
cp "$work/src/ffmpeg/COPYING.LGPLv2.1" "$out/licenses/FFmpeg-COPYING.LGPLv2.1.txt"
cp "$work/src/ffmpeg/LICENSE.md" "$out/licenses/FFmpeg-LICENSE.md"

{
  echo "QuicRemote FFmpeg build ffmpeg-$FFMPEG_TAG-qr$QR_FFMPEG_REV ($arch)"
  echo "Built by qr/deps/ffmpeg/build.sh in https://github.com/Slickspacestech/quicremote"
  echo
  echo "FFmpeg            $FFMPEG_TAG  $FFMPEG_COMMIT  https://github.com/FFmpeg/FFmpeg"
  if [ "$arch" = x64 ]; then
    echo "nv-codec-headers  $NVCODEC_TAG  $NVCODEC_COMMIT"
    echo "AMF headers       $AMF_TAG  $AMF_COMMIT"
    echo "libvpl            $LIBVPL_TAG  $LIBVPL_COMMIT (static)"
  fi
  for p in "${patches[@]}"; do
    [ -e "$p" ] && echo "patch             $(basename "$p")  $(sha256sum "$p" | cut -d' ' -f1)"
  done
  echo
  echo "configure: ${args[*]}"
  echo
  grep -E '^#define (CONFIG_[A-Z0-9_]*(DECODER|ENCODER|HWACCEL|PARSER)) 1' config_components.h || true
} > "$out/BUILD.txt"

echo "== done: $out"
ls -la "$out/bin"
