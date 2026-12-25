#!/usr/bin/env bash
# The only writable storage for this test is an isolated set of small tmpfs mounts.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests \
    --ro-bind "$PWD/scripts/verify_install.py" /scripts/verify_install.py \
    --size 33554432 --tmpfs /tmp --size 4194304 --tmpfs /scratch \
    --size 1048576 --tmpfs /snapshots --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/python3 -IB /scripts/verify_install.py /stage --pressure
