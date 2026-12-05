#!/bin/bash
# Online co-op's transport (runtime/hle/netplay.c: WebRTC data channels, and the WebSocket to the room service):
# libdatachannel with libjuice (ICE), usrsctp (SCTP) and plog, over Mbed TLS (DTLS, and TLS for wss://) - static
# libraries from pinned sources (SHA-256 checked) into <prefix>/lib and <prefix>/include, their license texts into
# <prefix>/licenses/netplay for the packages. Mbed TLS's headers go into <prefix>/include too (the Nextendo client's
# TLS and HTTPS, runtime/hle/nxtls.c, use it directly). Licenses: libdatachannel and libjuice MPL-2.0 (the package points at
# these sources), usrsctp BSD-3-Clause, plog MIT, Mbed TLS Apache-2.0.
#   tools/build_netdeps.sh windows            MSYS2 UCRT64 shell (clang, cmake, ninja) -> build/deps-win
#   tools/build_netdeps.sh linux <arch> <P>   tools/linux/build_deps.sh, inside the build container -> its deps
#   tools/build_netdeps.sh android            Android NDK (tools/android/env.sh), arm64-v8a -> build/android/netdeps
#                                             (its own folder: build/android/deps may be another port's, linked)
#   tools/build_netdeps.sh macos              on the Mac -> build/deps
# The sources are fetched once into build/netdeps-src. Skipped when <prefix>/lib/libdatachannel.a exists (then only
# Mbed TLS's headers are added, if the prefix has none yet).
set -euo pipefail
cd "$(dirname "$0")/.."
TARGET=${1:?windows, linux, android or macos}
SRC=$PWD/build/netdeps-src
mkdir -p "$SRC"
JOBS=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}

LDC=0.24.9
JUICE=9924b454794e00237192c799b7d07d9c7b00af2e  # (the commits libdatachannel v0.24.9 pins as submodules)
SCTP=6a768c4618ca2442cfda21064075f84ff94c1863
PLOG=94899e0b926ac1b0f4750bfbd495167b4a6ae9ef
MBED=3.6.8
fetch() {  # url sha256 file
    [ -f "$SRC/$3" ] || { curl -fsSL --proto '=https' -o "$SRC/$3.part" "$1" && mv "$SRC/$3.part" "$SRC/$3"; }
    if sha256sum --version 2>/dev/null | grep -q GNU; then echo "$2  $SRC/$3" | sha256sum -c --quiet; else echo "$2  $SRC/$3" | shasum -a 256 -c --quiet; fi  # (GNU; else macOS's shasum)
}
fetch https://github.com/paullouisageneau/libdatachannel/archive/refs/tags/v$LDC.tar.gz \
      8ac109b6b490942d9b4852885f6269fd4718332069acf8b5c0339d935fa7f0fe libdatachannel-$LDC.tar.gz
fetch https://github.com/paullouisageneau/libjuice/archive/$JUICE.tar.gz \
      fae77ffe265e7d0634d70b19fe4d1b19de7268a2f89b48691a49768095f00338 libjuice-${JUICE:0:7}.tar.gz
fetch https://github.com/paullouisageneau/usrsctp/archive/$SCTP.tar.gz \
      ffa7076ee8b93d10a7048af9a45be38bf45f3b05cecfa4334c087120898be1ed usrsctp-${SCTP:0:7}.tar.gz
fetch https://github.com/SergiusTheBest/plog/archive/$PLOG.tar.gz \
      92a08bce559b5f28aa88d3fd9071567414b9f43a83fe2a05a6dd14f1da536072 plog-${PLOG:0:7}.tar.gz
fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBED/mbedtls-$MBED.tar.bz2 \
      bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b mbedtls-$MBED.tar.bz2

# the toolchain: CMake arguments per target
CM=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
CMAKE=cmake
W() { echo "$1"; }
case "$TARGET" in
windows)
    P=$PWD/build/deps-win
    CM+=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++) ;;
linux)
    ARCH=${2:?arch}; P=${3:?prefix}
    [ "$ARCH" = aarch64 ] && [ -n "${SYSROOT:-}" ] && CM+=(-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER_TARGET=aarch64-linux-gnu
        -DCMAKE_CXX_COMPILER_TARGET=aarch64-linux-gnu -DCMAKE_SYSROOT="$SYSROOT") ;;
android)
    . tools/android/env.sh
    API=${API:-29}; P=$A/netdeps
    CMAKE=${CMAKE_ANDROID:-$( (ls -d "$SDK"/cmake/*/bin/cmake "$SDK"/cmake/*/bin/cmake.exe 2>/dev/null || true) | sort -V | tail -1)}
    CMAKE=${CMAKE:-cmake}
    W() { cygpath -m "$1" 2>/dev/null || echo "$1"; }  # (the SDK's cmake is a native program: Windows paths there)
    NINJA=$( (ls "$(dirname "$CMAKE")"/ninja "$(dirname "$CMAKE")"/ninja.exe 2>/dev/null || true) | head -1)
    CM+=(-DCMAKE_TOOLCHAIN_FILE="$(W "$NDK/build/cmake/android.toolchain.cmake")" -DANDROID_ABI=arm64-v8a
         -DANDROID_PLATFORM=android-$API -DANDROID_STL=c++_shared ${NINJA:+-DCMAKE_MAKE_PROGRAM="$(W "$NINJA")"}) ;;
macos)
    P=$PWD/build/deps
    CM+=(-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=${MACOS_MIN:-15.0}) ;;
*) echo "unknown target $TARGET"; exit 1 ;;
esac
unpack() {  # (no bzip2 in the Linux build container: Python's bz2 then)
    mkdir -p "$2"
    if [[ "$1" == *.bz2 ]] && ! command -v bzip2 >/dev/null; then
        python3 -c 'import bz2, shutil, sys; shutil.copyfileobj(bz2.open(sys.argv[1]), sys.stdout.buffer)' "$SRC/$1" |
            tar -x -C "$2" --strip-components 1
    else tar -xf "$SRC/$1" -C "$2" --strip-components 1; fi
}
# Mbed TLS's configuration: DTLS-SRTP on (libdatachannel's DTLS transport sets its profiles even without media), in the
# header itself so the library and everything including it agree
mbed_config() {
    perl -pi -e 's|^//#define MBEDTLS_SSL_DTLS_SRTP$|#define MBEDTLS_SSL_DTLS_SRTP|' "$1/include/mbedtls/mbedtls_config.h"
    grep -q '^#define MBEDTLS_SSL_DTLS_SRTP$' "$1/include/mbedtls/mbedtls_config.h"
}
mbed_headers() {  # <unpacked Mbed TLS, configured>: its headers into the prefix
    rm -rf "$P/include/mbedtls" "$P/include/psa" && mkdir -p "$P/include"
    cp -r "$1/include/mbedtls" "$1/include/psa" "$P/include/"
}
if [ -f "$P/lib/libdatachannel.a" ]; then
    if [ ! -f "$P/include/mbedtls/ssl.h" ]; then
        H=$P/netdeps-headers
        rm -rf "$H" && unpack mbedtls-$MBED.tar.bz2 "$H" && mbed_config "$H" && mbed_headers "$H" && rm -rf "$H"
        echo "netdeps $TARGET: Mbed TLS headers added ($P/include)"
    fi
    echo "netdeps $TARGET: built ($P)"; exit 0
fi
B=$P/netdeps-build
rm -rf "$B" && mkdir -p "$B" "$P/lib" "$P/include" "$P/licenses/netplay"

# Mbed TLS: static, no programs or tests; configured by mbed_config
unpack mbedtls-$MBED.tar.bz2 "$B/mbedtls"
mbed_config "$B/mbedtls"
"$CMAKE" -S "$(W "$B/mbedtls")" -B "$(W "$B/mbedtls/out")" "${CM[@]}" -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DMBEDTLS_FATAL_WARNINGS=OFF \
    -DCMAKE_INSTALL_PREFIX="$(W "$B/mbedtls-inst")"
"$CMAKE" --build "$(W "$B/mbedtls/out")" -j "$JOBS"
"$CMAKE" --install "$(W "$B/mbedtls/out")"

# libdatachannel: data channels and WebSocket only (no media), its submodules from the pinned archives
unpack libdatachannel-$LDC.tar.gz "$B/ldc"
for d in libjuice:libjuice-${JUICE:0:7} usrsctp:usrsctp-${SCTP:0:7} plog:plog-${PLOG:0:7}; do
    rm -rf "$B/ldc/deps/${d%%:*}"; unpack "${d#*:}.tar.gz" "$B/ldc/deps/${d%%:*}"
done
# One change: on Windows libdatachannel turns a wss:// socket's certificate check off (its OpenSSL build can't read
# the system's roots there); over Mbed TLS with the roots handed in (runtime/hle/netrelay.cpp) the check works, so
# it stays on.
perl -0pi -e 's/#ifdef _WIN32\n(\s*if \(std::exchange\(verify, false\)\))/#if defined(_WIN32) && !USE_MBEDTLS  \/\/ (3DWorldRecomp: Mbed TLS checks with the roots given)\n$1/' \
    "$B/ldc/src/impl/websocket.cpp"
[ "$(grep -c 'defined(_WIN32) && !USE_MBEDTLS' "$B/ldc/src/impl/websocket.cpp")" = 1 ]
CROSS=()  # (a cross toolchain finds packages only under its roots: Mbed TLS's install is one too)
[ "$TARGET" = android ] || [ -n "${SYSROOT:-}" ] && CROSS=(-DCMAKE_FIND_ROOT_PATH="$(W "$B/mbedtls-inst")")
"$CMAKE" -S "$(W "$B/ldc")" -B "$(W "$B/ldc/out")" "${CM[@]}" ${CROSS[@]+"${CROSS[@]}"} -DUSE_MBEDTLS=ON -DNO_MEDIA=ON \
    -DNO_EXAMPLES=ON -DNO_TESTS=ON -DBUILD_SHARED_LIBS=OFF -DCMAKE_PREFIX_PATH="$(W "$B/mbedtls-inst")" \
    -DMbedTLS_ROOT="$(W "$B/mbedtls-inst")"
"$CMAKE" --build "$(W "$B/ldc/out")" -j "$JOBS" --target datachannel-static

# into the prefix: the libraries under fixed names, the C API header, the licenses
cp "$B/mbedtls-inst/lib/libmbedtls.a" "$B/mbedtls-inst/lib/libmbedx509.a" "$B/mbedtls-inst/lib/libmbedcrypto.a" "$P/lib/"
mbed_headers "$B/mbedtls"
cp "$(find "$B/ldc/out" -name 'libjuice*.a' | head -1)" "$P/lib/libjuice.a"
cp "$(find "$B/ldc/out" -name 'libusrsctp*.a' | head -1)" "$P/lib/libusrsctp.a"
rm -rf "$P/include/rtc" && cp -r "$B/ldc/include/rtc" "$P/include/rtc"  # (the C++ API: netrelay.cpp)
[ -f "$P/include/rtc/version.h" ] || cp "$(find "$B/ldc/out" -name version.h | head -1)" "$P/include/rtc/"
L=$P/licenses/netplay
cp "$B/ldc/LICENSE" "$L/libdatachannel-LICENSE.txt"
cp "$B/ldc/deps/libjuice/LICENSE" "$L/libjuice-LICENSE.txt"
cp "$B/ldc/deps/usrsctp/LICENSE.md" "$L/usrsctp-LICENSE.md"
cp "$B/ldc/deps/plog/LICENSE" "$L/plog-LICENSE.txt"
cp "$B/mbedtls/LICENSE" "$L/mbedtls-LICENSE.txt"
cat > "$L/SOURCES.txt" <<EOF
Online co-op links these libraries statically, built from these sources:
  libdatachannel $LDC (MPL-2.0)  https://github.com/paullouisageneau/libdatachannel/archive/refs/tags/v$LDC.tar.gz
  libjuice (MPL-2.0)             https://github.com/paullouisageneau/libjuice/archive/$JUICE.tar.gz
  usrsctp (BSD-3-Clause)         https://github.com/paullouisageneau/usrsctp/archive/$SCTP.tar.gz
  plog (MIT)                     https://github.com/SergiusTheBest/plog/archive/$PLOG.tar.gz
  Mbed TLS $MBED (Apache-2.0)    https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBED/mbedtls-$MBED.tar.bz2
The build: tools/build_netdeps.sh in the port's repository. Changed there: libdatachannel's src/impl/websocket.cpp
keeps the certificate check on Windows (Mbed TLS checks it with the system's roots); Mbed TLS's config turns on
MBEDTLS_SSL_DTLS_SRTP.
EOF
cp "$(find "$B/ldc/out" -maxdepth 2 -name 'libdatachannel*.a' | head -1)" "$P/lib/libdatachannel.a"
rm -rf "$B"
echo "netdeps $TARGET: $(ls "$P/lib" | grep -E 'datachannel|juice|usrsctp|mbed' | tr '\n' ' ')"
