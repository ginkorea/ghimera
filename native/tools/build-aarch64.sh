#!/usr/bin/env bash
# Build ghimera-native for the Pi (aarch64, Debian 13 trixie) on an x86_64 box, without root and
# without containers: clang targets aarch64 against a sysroot made of the Debian arm64 packages the
# Pi itself carries, linked by binutils' aarch64 ld, with curl-impersonate's aarch64 release.
#
#   native/tools/build-aarch64.sh WORK_DIR [SOURCE_DIR]
#
# WORK_DIR receives: sysroot/, binutils/, curl-impersonate/, build/, and bundle/ (bin/ + lib/),
# which is what goes to the Pi. Tests can run under qemu-aarch64-static -L WORK_DIR/sysroot.
set -euo pipefail
WORK=$(realpath -m "$1"); SRC=$(realpath "${2:-$(dirname "$0")/..}")
CI_VERSION=v2.3.2   # curl-impersonate (lexiforest), released 30 Oct 2026; chrome145 profile
DEBIAN=https://deb.debian.org/debian
PKGS="libc6 libc6-dev linux-libc-dev libstdc++-14-dev libgcc-14-dev libstdc++6 libgcc-s1 libasan8 libubsan1 libitm1
libatomic1 libhwasan0 liblsan0 libtsan2 libcc1-0 libgomp1 libxml2 libxml2-dev libsqlite3-0 libsqlite3-dev libpcre2-8-0
libpcre2-dev libpcre2-16-0 libpcre2-32-0 libpcre2-posix3 zlib1g zlib1g-dev libssl3t64 libssl-dev libicu76 libicu-dev
liblzma5 liblzma-dev libzstd1"
mkdir -p "$WORK"/{debs,sysroot,binutils,curl-impersonate}
cd "$WORK"
if [ ! -x binutils/usr/bin/aarch64-linux-gnu-ld ]; then
  dnf download --destdir . binutils-aarch64-linux-gnu >/dev/null
  (cd binutils && rpm2cpio ../binutils-aarch64-linux-gnu-*.rpm | cpio -idm 2>/dev/null)
fi
if [ ! -f sysroot/usr/lib/aarch64-linux-gnu/libxml2.so ]; then
  curl -sSfL -o Packages.xz "$DEBIAN/dists/trixie/main/binary-arm64/Packages.xz" && xz -dkf Packages.xz
  for p in $PKGS; do
    f=$(awk -v p="$p" '$1=="Package:"{cur=$2} $1=="Filename:" && cur==p {print $2; exit}' Packages)
    [ -n "$f" ] || { echo "no arm64 package $p" >&2; exit 1; }
    curl -sSfL -o "debs/$(basename "$f")" "$DEBIAN/$f"
    t=$(mktemp -d -p .); (cd "$t" && ar x "../debs/$(basename "$f")" && tar xf data.tar.* -C ../sysroot); rm -rf "$t"
  done
  ln -sfn usr/lib sysroot/lib
fi
if [ ! -f curl-impersonate/aarch64/libcurl-impersonate.so ]; then
  curl -sSfL -o ci.tar.gz "https://github.com/lexiforest/curl-impersonate/releases/download/$CI_VERSION/libcurl-impersonate-$CI_VERSION.aarch64-linux-gnu.tar.gz"
  mkdir -p curl-impersonate/aarch64 && tar xzf ci.tar.gz -C curl-impersonate/aarch64 && rm ci.tar.gz
fi
export GHN_SYSROOT=$WORK/sysroot GHN_CROSS_BINUTILS=$WORK/binutils/usr/bin
cmake -S "$SRC" -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$SRC/cmake-aarch64-toolchain.cmake" -DCMAKE_BUILD_TYPE=Release \
  -DGHN_IMPERSONATE=ON -DGHN_IMPERSONATE_DIR="$WORK/curl-impersonate/aarch64" >/dev/null
ninja -C build
qemu-aarch64-static -L sysroot -E LD_LIBRARY_PATH="$WORK/curl-impersonate/aarch64" build/ghn_tests
rm -rf bundle && mkdir -p bundle/bin bundle/lib
cp build/ghimera-native bundle/bin/
cp -L curl-impersonate/aarch64/libcurl-impersonate.so.4 bundle/lib/
"$WORK/binutils/usr/bin/aarch64-linux-gnu-strip" --strip-unneeded bundle/lib/libcurl-impersonate.so.4
"$WORK/binutils/usr/bin/aarch64-linux-gnu-strip" bundle/bin/ghimera-native
(cd bundle && sha256sum bin/ghimera-native lib/libcurl-impersonate.so.4 > SHA256SUMS)
echo "bundle: $WORK/bundle"; cat bundle/SHA256SUMS
