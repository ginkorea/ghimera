#!/usr/bin/env bash
# Real inode and block limits on disposable filesystems in an isolated namespace.
set -euo pipefail
stage=$(realpath "${1:?supply a staged archive-enabled native package}")
cd "$(dirname "$0")/.."
bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    --size 268435456 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    --setenv GHN_ARCHIVE_PRESSURE 1 --setenv LD_LIBRARY_PATH /stage/lib \
    /usr/bin/unshare --user --map-root-user --mount --propagation private /usr/bin/bash -euc '
        umask 077
        for dir in /tmp/turnover/node/out /tmp/turnover/recipient; do
            mkdir -p "$dir"
            mount -t tmpfs -o mode=0700,size=64M,nr_inodes=1024,nosuid,nodev,noexec tmpfs "$dir"
        done
        # Only the harness can remount its private volumes. It drops all capabilities for every collector.
        exec /usr/bin/python3 -IB /scripts/archive_pressure.py /stage/bin/ghimera-native "$@"
    ' trial "${@:2}"
