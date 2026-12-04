#!/usr/bin/env bash
# S-Vibe derleme betigi.  Kullanim:  ./build.sh [armeabi-v7a|arm64-v8a|all]
# NDK yolunu ANDROID_NDK_HOME ile ver (GitHub Actions'ta zaten hazir gelir).
set -euo pipefail
cd "$(dirname "$0")"

NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_NDK_LATEST_HOME:-${NDK:-}}}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  echo "HATA: NDK bulunamadi. ANDROID_NDK_HOME degiskenini NDK klasorune ayarla." >&2
  exit 1
fi
HOST="$(ls "$NDK/toolchains/llvm/prebuilt" | head -n1)"
BIN="$NDK/toolchains/llvm/prebuilt/$HOST/bin"
API=21
TARGET="${1:-armeabi-v7a}"

build() {
  local abi="$1" triple="$2"
  mkdir -p "out/$abi"
  echo ">> $abi derleniyor"
  "$BIN/${triple}${API}-clang" -shared -fPIC -O2 -std=gnu11 -Wall \
    -fvisibility=hidden -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,max-page-size=16384 -s \
    src/svibe.c -o "out/$abi/libplugin_svibe.so" \
    -llog -lEGL -lGLESv2 -ldl -lm
  ls -la "out/$abi/libplugin_svibe.so"
}

case "$TARGET" in
  armeabi-v7a) build armeabi-v7a armv7a-linux-androideabi ;;
  arm64-v8a)   build arm64-v8a  aarch64-linux-android ;;
  all)         build armeabi-v7a armv7a-linux-androideabi; build arm64-v8a aarch64-linux-android ;;
  *) echo "bilinmeyen hedef: $TARGET" >&2; exit 1 ;;
esac
echo "Bitti. Dosya: out/<abi>/libplugin_svibe.so"
