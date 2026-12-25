#!/usr/bin/env bash
# Download the pinned upstream sources into third_party/ and build OpenSSL's libcrypto for the TV (32-bit ARM).
# Safe to re-run: finished steps are skipped.
set -euo pipefail
cd "$(dirname "$0")"

UXPLAY_COMMIT=026f9ba
PLIST_VER=2.9.0
PLIST_SHA=4319a1c0941d8f6613246d107943a153b54cc0cfc55ae40ab735a1fe253b915e
SSL_VER=3.5.10
SSL_SHA=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
API=28
NDK="${ANDROID_NDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.3.13750724}"

mkdir -p third_party/dl

fetch() { # url file sha256
  [ -f "third_party/dl/$2" ] || curl -fL --retry 3 -o "third_party/dl/$2" "$1"
  echo "$3  third_party/dl/$2" | shasum -a 256 -c -
}

if [ ! -d third_party/uxplay ]; then
  git clone -q https://github.com/FDH2/UxPlay third_party/uxplay
  git -C third_party/uxplay -c advice.detachedHead=false checkout -q "$UXPLAY_COMMIT"
fi

if [ ! -d third_party/libplist ]; then
  fetch "https://github.com/libimobiledevice/libplist/releases/download/$PLIST_VER/libplist-$PLIST_VER.tar.bz2" \
    "libplist-$PLIST_VER.tar.bz2" "$PLIST_SHA"
  mkdir third_party/libplist
  tar xjf "third_party/dl/libplist-$PLIST_VER.tar.bz2" --strip-components=1 -C third_party/libplist
fi

if [ ! -f third_party/openssl/lib/libcrypto.a ]; then
  fetch "https://github.com/openssl/openssl/releases/download/openssl-$SSL_VER/openssl-$SSL_VER.tar.gz" \
    "openssl-$SSL_VER.tar.gz" "$SSL_SHA"
  rm -rf third_party/openssl-src && mkdir third_party/openssl-src
  tar xzf "third_party/dl/openssl-$SSL_VER.tar.gz" --strip-components=1 -C third_party/openssl-src
  (
    cd third_party/openssl-src
    export ANDROID_NDK_ROOT="$NDK"
    PATH="$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin):$PATH"
    ./Configure android-arm -D__ANDROID_API__=$API no-shared no-tests no-docs no-apps no-legacy no-comp \
      no-engine no-tls no-dtls no-quic >/dev/null
    make -s -j"$(getconf _NPROCESSORS_ONLN)" build_generated libcrypto.a
  )
  mkdir -p third_party/openssl/lib
  cp third_party/openssl-src/libcrypto.a third_party/openssl/lib/
  cp -R third_party/openssl-src/include third_party/openssl/
fi
echo "third_party/ is ready"
