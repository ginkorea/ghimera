#!/usr/bin/env bash
# Build ghimera-native for an arm64 board (aarch64, Debian 13 trixie) on an x86_64 box, without root and
# without containers: clang targets aarch64 against a sysroot made of the Debian arm64 packages the
# target itself carries, linked by binutils' aarch64 ld, with curl-impersonate's aarch64 release.
#
#   native/tools/build-aarch64.sh WORK_DIR [SOURCE_DIR]
#
# WORK_DIR receives: sysroot/, binutils/, curl-impersonate/, build/, lib/, and bundle/ (bin/ + lib/),
# which is what goes to the target machine. Tests can run under qemu-aarch64-static -L WORK_DIR/sysroot.
set -euo pipefail
source "$(dirname "$0")/extract-rpm.sh"
WORK=$(realpath -m "$1"); SRC=$(realpath "${2:-$(dirname "$0")/..}")
CI_VERSION=v2.3.2   # curl-impersonate (lexiforest), released 30 Oct 2026; chrome145 profile
DEBIAN=https://deb.debian.org/debian
PKGS="libc6 libc6-dev linux-libc-dev libstdc++-14-dev libgcc-14-dev libstdc++6 libgcc-s1 libasan8 libubsan1 libitm1
libatomic1 libhwasan0 liblsan0 libtsan2 libcc1-0 libgomp1 libxml2 libxml2-dev libsqlite3-0 libsqlite3-dev libpcre2-8-0
libpcre2-dev libpcre2-16-0 libpcre2-32-0 libpcre2-posix3 zlib1g zlib1g-dev libssl3t64 libssl-dev libicu76 libicu-dev
liblzma5 liblzma-dev libzstd1 libminizip1t64 libminizip-dev"
mkdir -p "$WORK"/{debs,sysroot,binutils,curl-impersonate}
cd "$WORK"
if [ ! -x binutils/usr/bin/aarch64-linux-gnu-ld ]; then
  dnf download --destdir . binutils-aarch64-linux-gnu >/dev/null
  (cd binutils && extract_build_rpm ../binutils-aarch64-linux-gnu-*.rpm)
fi
if [ ! -f sysroot/usr/lib/aarch64-linux-gnu/libminizip.so ]; then
  if [ -f sysroot/usr/lib/aarch64-linux-gnu/libxml2.so ]; then PKGS="libminizip1t64 libminizip-dev"; fi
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
# Link with the final relative library search path so the linker does not include the work directory in the build ID.
# Give executables in build/ the same ../lib layout as executables in bundle/bin/.
mkdir -p lib
ln -sfnT ../curl-impersonate/aarch64/libcurl-impersonate.so.4 lib/libcurl-impersonate.so.4
ln -sfnT ../sysroot/usr/lib/aarch64-linux-gnu/libminizip.so.1 lib/libminizip.so.1
export GHN_SYSROOT=$WORK/sysroot GHN_CROSS_BINUTILS=$WORK/binutils/usr/bin
cmake -S "$SRC" -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$SRC/cmake-aarch64-toolchain.cmake" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON '-DCMAKE_INSTALL_RPATH=$ORIGIN/../lib' \
  -DGHN_IMPERSONATE=ON -DGHN_IMPERSONATE_DIR="$WORK/curl-impersonate/aarch64" >/dev/null
cmake --build build
env -u LD_LIBRARY_PATH qemu-aarch64-static -L sysroot build/ghn_tests
package=$(mktemp -d "$WORK/.bundle.XXXXXX")
trap 'rm -rf -- "$package"' EXIT
mkdir "$package/lib"
cmake --install build --prefix "$package"
cp -L sysroot/usr/lib/aarch64-linux-gnu/libminizip.so.1 "$package/lib/"
cp -L curl-impersonate/aarch64/libcurl-impersonate.so.4 "$package/lib/"
"$GHN_CROSS_BINUTILS/aarch64-linux-gnu-strip" --strip-unneeded "$package/lib/libcurl-impersonate.so.4"
"$GHN_CROSS_BINUTILS/aarch64-linux-gnu-strip" "$package/bin/ghimera-native"

rpath=$(LC_ALL=C "$GHN_CROSS_BINUTILS/aarch64-linux-gnu-readelf" -d "$package/bin/ghimera-native" |
  sed -nE 's/.*\((RPATH|RUNPATH)\).*\[(.*)\]$/\2/p')
if [[ "$rpath" != '$ORIGIN/../lib' ]]; then
  echo "unexpected installed runtime library path: $rpath" >&2
  exit 1
fi
env -u LD_LIBRARY_PATH qemu-aarch64-static -L "$WORK/sysroot" "$package/bin/ghimera-native" version
(cd "$package" && sha256sum bin/ghimera-native lib/libcurl-impersonate.so.4 lib/libminizip.so.1 > SHA256SUMS)
rm -rf -- bundle
mv -- "$package" bundle
echo "bundle: $WORK/bundle"; cat bundle/SHA256SUMS
