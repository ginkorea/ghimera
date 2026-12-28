#!/usr/bin/env bash
# Cross-check the lightweight x86-64 build from ARM64 Fedora. No system install.
# Usage: build-x86_64.sh EMPTY_WORK_DIRECTORY [FEDORA_45_RPM_CACHE]
set -euo pipefail
source "$(dirname "$0")/extract-rpm.sh"
src=$(realpath "$(dirname "$0")/..")
work=$(realpath -m "${1:?provide an empty build directory}")
cache=$(realpath -m "${2:-$work/packages}")
mkdir -p "$work"
mkdir "$work/tools" "$work/sysroot"
cd "$work"
if [[ ! -f "$cache/SHA256SUMS" ]]; then
    [[ $# -eq 1 ]] || { echo "supply the signed RPM sets and SHA256SUMS" >&2; exit 1; }
    mkdir -p "$cache"/{tools,devel}
    dnf --repo=fedora --releasever=45 download --destdir="$cache/tools" binutils-x86_64-linux-gnu qemu-user-static-x86
    dnf --repo=fedora --releasever=45 --forcearch=x86_64 --setopt=cachedir="$work/dnf" download \
        --destdir="$cache/devel" --arch=x86_64 \
        brotli-devel bzip2-libs cyrus-sasl-lib gcc glibc glibc-devel kernel-headers keyutils-libs \
        krb5-devel krb5-libs libbrotli libcap libcbor libcom_err libcurl libcurl-devel libevent \
        libfido2 libgcc libgcrypt libgpg-error libidn2 libidn2-devel libnghttp2 libnghttp2-devel \
        libnghttp3 libnghttp3-devel libpsl libpsl-devel libselinux libssh libssh-devel libstdc++ \
        libstdc++-devel libunistring libxcrypt libxml2 libxml2-devel libzstd libzstd-devel lz4-libs \
        minizip-ng-compat minizip-ng-compat-devel ngtcp2 ngtcp2-crypto-ossl ngtcp2-crypto-ossl-devel \
        ngtcp2-devel openldap openssl-devel openssl-libs pcre2 pcre2-devel sqlite-devel sqlite-libs \
        systemd-libs xz-libs zlib-ng-compat zlib-ng-compat-devel
    (cd "$cache" && sha256sum tools/*.rpm devel/*.rpm > SHA256SUMS)
fi
(cd "$cache" && sha256sum tools/*.rpm devel/*.rpm | cmp - SHA256SUMS)
extract_packages() (
    # Synthesized RPM parent directories must remain traversable inside the guest.
    umask 022
    cd "$1"
    shift
    for package; do
        rpmkeys --checksig "$package"
        extract_build_rpm "$package" -u
    done
)
extract_packages tools "$cache"/tools/*.rpm
extract_packages sysroot "$cache"/devel/*.rpm
# Mirror Fedora's merged /usr and supply the development linker name.
if [[ -d sysroot/lib64 && ! -L sysroot/lib64 ]]; then
    mv sysroot/lib64 gcc-runtime
    cp -an gcc-runtime/. sysroot/usr/lib64/
fi
[[ -L sysroot/lib64 ]] || ln -s usr/lib64 sysroot/lib64
[[ -e sysroot/usr/lib64/libstdc++.so ]] || ln -s libstdc++.so.6 sysroot/usr/lib64/libstdc++.so
export GHN_SYSROOT="$work/sysroot" GHN_CROSS_BINUTILS="$work/tools/usr/bin"
unset LD_LIBRARY_PATH
archive=()
if [[ -n ${GHIMERA_X86_ARROW:-} ]]; then
    # A target-only SDK, never the libraries found by the build host's loader.
    : "${GHIMERA_ARROW_NOTICES:?Set the notices directory for this Arrow build}"
    sdk=$(realpath -e "$GHIMERA_X86_ARROW")
    arrow=("$sdk"/libarrow.so.[0-9]*)
    parquet=("$sdk"/libparquet.so.[0-9]*)
    [[ ${#arrow[@]} == 1 && ${#parquet[@]} == 1 && -f ${arrow[0]} && -f ${parquet[0]} ]] || {
        echo "Provide one matching target library for each of Arrow and Parquet" >&2
        exit 1
    }
    archive=(-DGHN_PARQUET=ON -DGHN_ARROW_HEADERS="$sdk/include"
        -DGHN_ARROW_LIBRARY="${arrow[0]}" -DGHN_PARQUET_LIBRARY="${parquet[0]}")
fi
cmake -S "$src" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$src/cmake-x86_64-toolchain.cmake" "${archive[@]}"
cmake --build build --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
# A 48-bit ARM host can map memory above the x86-64 user-space limit.
# Keep emulated pointers canonical for allocators built for that target.
if [[ $(uname -m) == aarch64 && ! -v QEMU_GUEST_BASE ]] &&
   grep -Eq '^[89a-f][0-9a-f]{11}-' /proc/self/maps; then
    export QEMU_GUEST_BASE=0x800000000000
fi
emulate=("$GHN_CROSS_BINUTILS/qemu-x86_64-static" -L "$GHN_SYSROOT")
"${emulate[@]}" build/ghimera-native version
for group in all_candidate profile_catalog profile_trigger resource_reservations mission_archive_size waiting_schedulers \
    the_parts_a_layout a_table_s_tags a_map_of_the_text forum_growth_retains native_senders watch_alerts \
    publication_ exclusive_publication_ state_group_ artifact_ delegation_ profile_research_admission a_question_sent_to_the_service a_run_in_the_service \
    a_run_cut_off_with_the_service a_model_call_nobody_knows a_finished_run_goes_into_the_store \
    delivery_reconciliation a_delivery_has_the_python a_queued_result_survives a_copy_that_arrived \
    a_result_whose_copy_is_gone a_failed_delivery_waits removal_by_age private_storage_refuses; do
    "${emulate[@]}" build/ghn_tests "$group" 2>&1 | tee "$group.log"
    grep -Eq '^[1-9][0-9]* tests, 0 failures$' "$group.log"
done

# The Python driver stays on the host. Execute every service and maintenance
# process through the same emulator with the target sysroot.
"$src/../scripts/package-native.sh" "$work/build" "$work/package" --cross-x86-64
mkdir -p stage/bin
cp -r package/deploy stage/
printf '%s\n' '#!/bin/bash' 'set -eu' >stage/bin/ghimera-native
if [[ -v QEMU_GUEST_BASE ]]; then
    printf 'export QEMU_GUEST_BASE=%q\n' "$QEMU_GUEST_BASE" >>stage/bin/ghimera-native
fi
cat >>stage/bin/ghimera-native <<'LAUNCHER'
base=$(cd "${BASH_SOURCE[0]%/*}/../.." && pwd -P)
exec "$base/tools/usr/bin/qemu-x86_64-static" -L "$base/sysroot" "$base/package/bin/ghimera-native" "$@"
LAUNCHER
chmod 755 stage/bin/ghimera-native
(cd stage && find bin deploy -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS)
python3 "$src/../scripts/verify_install.py" "$work/stage"
PYTHONPATH="$src/tests" python3 -c 'import test_service_command as t
t.test_overdue_watch_waits_for_space_and_runs_once("stage/bin/ghimera-native")'
