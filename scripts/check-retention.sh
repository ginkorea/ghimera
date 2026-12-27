#!/usr/bin/env bash
# Long and short controls use private loopback, names, state and scratch storage.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
program=benchmark_turnover.py
if [[ ${2:-} == --concurrent ]]; then
    program=benchmark_interleaved.py
    shift
fi
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    --ro-bind "$PWD/native/tests/fixtures/retention.hosts" /etc/hosts \
    --size 6442450944 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/python3 -B "/scripts/$program" /stage/bin/ghimera-native "${@:2}"
