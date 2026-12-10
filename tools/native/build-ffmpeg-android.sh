#!/usr/bin/env bash
# Build only the FFmpeg pieces needed for KOTOR's XMV/WMV2 movie decoder.
# Usage: tools/native/build-ffmpeg-android.sh "$NC_DEPS"
set -euo pipefail

DEPS="${1:?usage: build-ffmpeg-android.sh <native-deps-dir>}"
NDK="${ANDROID_NDK:?ANDROID_NDK must point to the Android NDK}"
HOST=linux-x86_64
TC="$NDK/toolchains/llvm/prebuilt/$HOST/bin"
SYSROOT="$NDK/toolchains/llvm/prebuilt/$HOST/sysroot"
API=28
SRC="$DEPS/ffmpeg"
PREFIX="$DEPS/ffmpeg-install"

mkdir -p "$DEPS"
if [ ! -d "$SRC/.git" ]; then
  git clone --depth 1 --branch n9.1 https://github.com/FFmpeg/FFmpeg.git "$SRC"
fi

export CC="$TC/aarch64-linux-android${API}-clang"
export CXX="$TC/aarch64-linux-android${API}-clang++"
export AR="$TC/llvm-ar"
export NM="$TC/llvm-nm"
export RANLIB="$TC/llvm-ranlib"
export STRIP="$TC/llvm-strip"

cd "$SRC"
./configure \
  --prefix="$PREFIX" \
  --target-os=android \
  --arch=aarch64 \
  --cpu=armv8-a \
  --enable-cross-compile \
  --sysroot="$SYSROOT" \
  --cc="$CC" \
  --cxx="$CXX" \
  --ar="$AR" \
  --nm="$NM" \
  --ranlib="$RANLIB" \
  --strip="$STRIP" \
  --enable-shared \
  --disable-static \
  --enable-pic \
  --enable-small \
  --disable-programs \
  --disable-doc \
  --disable-debug \
  --disable-network \
  --disable-autodetect \
  --disable-everything \
  --enable-demuxer=xmv \
  --enable-decoder=wmv2 \
  --disable-encoders \
  --disable-muxers \
  --disable-parsers \
  --disable-bsfs \
  --disable-protocols \
  --disable-indevs \
  --disable-outdevs \
  --disable-avdevice \
  --disable-avfilter \
  --disable-postproc \
  --extra-cflags="-fPIC" \
  --extra-ldflags="-Wl,-z,max-page-size=16384"

make -j2
make install

test -f "$PREFIX/include/libavformat/avformat.h"
test -f "$PREFIX/lib/libavformat.so"
test -f "$PREFIX/lib/libavcodec.so"
test -f "$PREFIX/lib/libavutil.so"
echo "Built FFmpeg 9.1 XMV demuxer + WMV2 decoder for arm64-v8a at $PREFIX"
