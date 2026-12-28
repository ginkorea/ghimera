#!/usr/bin/env bash
# Stage one locally built Linux package. No privileged installation here.
set -euo pipefail
build=$(realpath "${1:?supply build directory and new staging path}")
target=$(realpath -m "${2:?supply new staging path}")
cd "$(dirname "$0")/.."
# Cross-check the packaged x86-64 binary using its own signed toolchain.
# Neither the emulator nor a host launcher goes into the archive.
runner=()
lookup=(ldd)
sysroot=
if [[ $# == 3 && $3 == --cross-x86-64 ]]; then
    tools=$(dirname "$build")
    sysroot="$tools/sysroot"
    runner=("$tools/tools/usr/bin/qemu-x86_64-static" -L "$sysroot")
    lookup=("${runner[@]}" "$sysroot/usr/lib64/ld-linux-x86-64.so.2" --list)
    unset LD_LIBRARY_PATH LD_PRELOAD
elif [[ $# != 2 ]]; then
    echo "Usage: scripts/package-native.sh BUILD STAGE [--cross-x86-64]" >&2
    exit 2
fi
case "$(uname -m)" in aarch64|x86_64) ;; *) echo 'Use a supported Linux build host' >&2; exit 1 ;; esac
if [[ -e "$target" || -e "$target.tar.gz" ]]; then echo "Staging path already in use" >&2; exit 1; fi
mkdir -m 755 "$target"
cmake --install "$build" --prefix "$target"
# CMake creates bin under the caller's umask. An unprivileged service must
# still be able to traverse the administrator-owned installation.
install -d -m 0755 "$target/lib" "$target/deploy"
chmod 0755 "$target/bin"
install -d -m 0755 "$target/deploy/schemas"
install -m 0644 docs/schemas/{archive-1,publication-1,publication-config-1,publication-rows-1,research-evidence-1}.json "$target/deploy/schemas/"
install -m 644 native/deploy/{ghimera.service,ghimera@.service,ghimera-publisher@.service,publication.json,service.toml,server.toml,decisions.toml} "$target/deploy/"
install -m 644 LICENSE "$target/deploy/"
install -m 644 examples/qualification-window.json "$target/deploy/"
# Bundle the matching Arrow runtime only with its redistributable notices.
# Otherwise, as for SQLite and Zstandard, use the OS libraries.
archive=${GHIMERA_ARROW_NOTICES:-}
if [[ -n "$archive" ]]; then
    install -d -m 755 "$target/deploy/arrow"
    install -m 644 "$archive"/{LICENSE,NOTICE}.txt "$target/deploy/arrow/"
fi
"${lookup[@]}" "$build/ghimera-native" | awk '$1 ~ /^lib(minizip|curl-impersonate|arrow|parquet)\.so\./ {print $1,$3}' |
while read -r soname library; do
    if [[ $soname == libarrow.* || $soname == libparquet.* ]]; then
        [[ -n "$archive" ]] || continue
        if [[ -n "$sysroot" && -f "$sysroot$library" ]]; then
            library="$sysroot$library"
        fi
    elif [[ -n "$sysroot" ]]; then
        case "$library" in
            /lib64/*|/usr/lib64/*) library="$sysroot$library" ;;
            *) echo "Unexpected target library location for $soname" >&2; exit 1 ;;
        esac
    fi
    install -m 644 "$library" "$target/lib/$soname"
done
if [[ -n "$archive" ]]; then
    for name in arrow parquet; do
        compgen -G "$target/lib/lib$name.so.*" >/dev/null || {
            echo "No dynamic lib$name in this build" >&2
            exit 1
        }
    done
fi
(
    cd "$target"
    env -u LD_LIBRARY_PATH -u LD_PRELOAD PATH=/nonexistent "${runner[@]}" ./bin/ghimera-native version
    export LC_ALL=C
    find bin lib deploy -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
    chmod 0644 SHA256SUMS
    sha256sum --check SHA256SUMS
    tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@${SOURCE_DATE_EPOCH:-0}" -cf - bin lib deploy SHA256SUMS | gzip -n > "$target.tar.gz"
)
sha256sum "$target.tar.gz"
