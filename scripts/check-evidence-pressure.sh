#!/usr/bin/env bash
# Force write failures on disposable output or WAL volumes without starving the host.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
for fault in raw batch wal; do
    bwrap --unshare-all --die-with-parent --new-session --clearenv \
        --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
        --proc /proc --dev /dev --ro-bind "$stage" /stage \
        --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
        --size 33554432 --tmpfs /tmp --dir /tmp/site --size 1048576 --tmpfs /tmp/site/out \
        --size 16777216 --tmpfs /tmp/site/state --chdir /tmp --setenv PATH /usr/bin \
        /usr/bin/python3 -IB /scripts/evidence_pressure.py /stage/bin/ghimera-native "$fault"
done
