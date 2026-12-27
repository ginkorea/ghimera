#!/usr/bin/env bash
# Limit inodes on private tmpfs volumes. Drop namespace capabilities before the test.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    --size 33554432 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/unshare --user --map-root-user --mount --propagation private /usr/bin/bash -euc '
        mkdir -p /tmp/site/out /tmp/copies
        mount -t tmpfs -o mode=0700,size=8M,nr_inodes=64,nosuid,nodev,noexec tmpfs /tmp/site/out
        mount -t tmpfs -o mode=0700,size=16M,nr_inodes=192,nosuid,nodev,noexec tmpfs /tmp/copies
        exec setpriv --no-new-privs --bounding-set=-all --inh-caps=-all --ambient-caps=-all -- \
            /usr/bin/python3 -IB /scripts/inode_pressure.py /stage/bin/ghimera-native
    '
