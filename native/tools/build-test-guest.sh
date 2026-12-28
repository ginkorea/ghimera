#!/usr/bin/env bash
# Fedora ARM64 host. Build the offline x86-64 qualification image as a regular user.
# Usage: build-test-guest.sh NEW_WORK CROSS_BUILD HOST_BINARY PREVIOUS_BINARY [RPM_CACHE]
set -euo pipefail
source "$(dirname "$0")/extract-rpm.sh"
umask 077
[[ $EUID -ne 0 && $# -ge 4 && $# -le 5 ]] || { echo "See usage in $0" >&2; exit 2; }
src=$(realpath "$(dirname "$0")/../..")
work=$(realpath -m "$1")
cross=$(realpath -e "$2")
host=$(realpath -e "$3")
previous=$(realpath -e "$4")
cache=$(realpath -m "${5:-$work/rpms}")
mkdir "$work"
cd "$work"
if [[ $# == 4 ]]; then
    mkdir -p "$cache"/{host,guest}
    dnf --repo=fedora --releasever=45 download --destdir="$cache/host" qemu-system-x86-core seabios-bin
    dnf --repo=fedora --releasever=45 --forcearch=x86_64 --setopt=cachedir="$work/dnf" download \
        --destdir="$cache/guest" kernel-core busybox coreutils systemd systemd-shared systemd-sysusers \
        python3 python3-libs libffi gdbm-libs libuuid libmount libblkid kmod-libs libcap-ng libseccomp \
        audit-libs libacl libattr libbpf dbus-libs libsepol ncurses-libs readline quota e2fsprogs-libs \
        expat mpdecimal libtirpc
    (cd "$cache" && sha256sum host/*.rpm guest/*.rpm >SHA256SUMS)
fi
(cd "$cache" && sha256sum host/*.rpm guest/*.rpm | cmp - SHA256SUMS)
cp "$cache/SHA256SUMS" packages.sha256
extract() (
    mkdir "$1"
    cd "$1"
    shift
    for rpm; do
        rpmkeys --checksig "$rpm"
        files=()
        [[ $rpm != */coreutils-*.rpm ]] || files=(./usr/bin/sha256sum)
        extract_build_rpm "$rpm" -u "${files[@]}"
    done
)
umask 022
extract tools "$cache"/host/*.rpm
extract packages "$cache"/guest/*.rpm

mkdir -p root/{dev,proc,sys,etc,run,tmp,var/tmp,var/lib,var/log,root,mnt,home,usr,opt/ghimera/current/bin,etc/ghimera/specs,native/tests}
cp -a --reflink=auto packages/usr/{bin,lib,lib64,share} root/usr/
cp -a --reflink=auto packages/lib64/. root/usr/lib64/
cp -a --reflink=auto "$cross/sysroot/usr/lib64/." root/usr/lib64/
# Old cross-builds could inherit a private umask on the loader's parent.
# Only the disposable system library directory needs system permissions.
chmod 0755 root/usr/lib64
cp "$cross/sysroot/usr/bin/ldconfig" root/usr/bin/
(cd "$src" && git ls-files -z native/tests scripts examples | tar -cf - --null -T -) | tar -xf - -C root
install -m 755 "$src/native/tests/guest/init" root/init
if [[ -d "$cross/package" ]]; then
    (cd "$cross/package" && sha256sum --check SHA256SUMS)
    cp -a "$cross/package/." root/opt/ghimera/current/
else
    # Older cross-builds predate the installed target package.
    cp -a "$cross/stage/deploy" root/opt/ghimera/current/
    cp "$cross/build/ghimera-native" root/opt/ghimera/current/bin/
    (cd root/opt/ghimera/current && find bin deploy -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum >SHA256SUMS)
fi
cp root/opt/ghimera/current/deploy/{decisions,service}.toml root/etc/ghimera/
mkdir -p root/etc/systemd/system
cp root/opt/ghimera/current/deploy/*.service root/etc/systemd/system/
(cd root/opt/ghimera/current && sha256sum --check SHA256SUMS)
(
    cd root
    ln -s usr/lib lib
    ln -s usr/lib64 lib64
    ln -s usr/bin bin
    ln -s usr/bin sbin
    ln -s bin usr/sbin
    ln -s busybox usr/bin/sh
    ln -s /usr/bin/busybox usr/bin/bash
    ln -s /proc/self/mounts etc/mtab
    ln -s opt/ghimera/current stage
    printf '%s\n' 'root:x:0:0:root:/root:/bin/sh' 'ghimera:x:741:741:Ghimera:/var/lib/ghimera:/bin/false' \
        'ghimera-edge:x:742:742:Instance:/var/lib/ghimera-edge:/bin/false' \
        'nobody:x:65534:65534:Nobody:/:/bin/false' >etc/passwd
    printf '%s\n' 'root:x:0:' 'ghimera:x:741:' 'ghimera-edge:x:742:' 'nobody:x:65534:' >etc/group
    printf '%s\n' '127.0.0.1 localhost localhost.localdomain test-host' '::1 localhost localhost.localdomain' >etc/hosts
    printf '%s\n' 'passwd: files' 'group: files' 'hosts: files' >etc/nsswitch.conf
    echo 'test-host' >etc/hostname
    echo 'ID=fedora' >etc/os-release
    : >etc/fstab
    : >etc/machine-id
    chmod 1777 tmp var/tmp
    chmod 700 root
)
(
    cd root/etc/systemd/system
    for name in basic sysinit network-online; do
        printf '[Unit]\nDescription=Test %s\nDefaultDependencies=no\n' "$name" >"$name.target"
    done
    cat >ghimera-trial.target <<'TARGET'
[Unit]
Description=Offline rehearsal
DefaultDependencies=no
Wants=ghimera-trial.service
TARGET
    cat >ghimera-trial.service <<'SERVICE'
[Unit]
Description=Check native deployment in the synthetic machine
ConditionKernelCommandLine=testmode=systemd
DefaultDependencies=no
Wants=ghimera.service
After=ghimera.service
SuccessAction=poweroff-force
FailureAction=poweroff-force
[Service]
Type=oneshot
StandardOutput=tty
StandardError=tty
TTYPath=/dev/console
ExecStart=/usr/bin/python3 -uB /native/tests/guest_trial.py systemd
TimeoutStartSec=380
SERVICE
)
umask 077
python3 "$src/native/tests/control_upgrade.py" "$host" "$previous" --guest "$work/root/transfer" >transfer.log
blocks=196608
proofs=()
if [[ ${GHIMERA_TRANSFER_HISTORY:-0} == 1 ]]; then
    python3 "$src/scripts/benchmark_history.py" "$host" --forward --research --relocate \
        --export-relocation "$work/root/history" >history-export.log
    proofs=(history-export.log root/history/*/review.json)
    blocks=393216
fi
unshare --user --map-root-user mkfs.ext4 -q -O quota -b 4096 -m 0 -d root guest.ext4 "$blocks"
git -C "$src" rev-parse HEAD >revision
sha256sum revision transfer.log guest.ext4 packages.sha256 packages/lib/modules/*/vmlinuz root/init \
    root/opt/ghimera/current/bin/ghimera-native root/opt/ghimera/current/deploy/ghimera.service \
    root/native/tests/fixtures/resilience-guest.json root/transfer/review.json tools/usr/bin/qemu-system-x86_64 \
    tools/usr/share/seabios/bios-256k.bin root/native/tests/fixtures/resilience-guest-transfer.json \
    root/native/tests/fixtures/resilience-guest-quota.json root/native/tests/guest_quota.py \
    root/native/tests/fixtures/portable-units.json root/native/tests/guest_units.py \
    root/opt/ghimera/current/deploy/*@.service root/opt/ghimera/current/SHA256SUMS \
    "${proofs[@]}" >SHA256SUMS
echo "Boot with python3 scripts/qualify_guest.py $work"
