#!/usr/bin/env bash
# Long and short controls use private loopback, names, state and scratch storage.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
shift
volume=(--size 6442450944 --tmpfs /tmp)
if [[ ${1:-} == --scratch-root ]]; then
    root=$(realpath -e -- "${2:?supply an existing private directory}")
    scratch=$(mktemp -d -- "$root/retention.XXXXXXXX")
    trap 'rmdir -- "$scratch"' EXIT
    volume=(--bind "$scratch" /tmp --setenv GHIMERA_TRIAL_SCRATCH /tmp)
    shift 2
fi
cd "$(dirname "$0")/.."
program=benchmark_turnover.py
if [[ ${1:-} == --concurrent ]]; then
    program=benchmark_interleaved.py
    shift
fi
bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    --ro-bind "$PWD/native/tests/fixtures/retention.hosts" /etc/hosts \
    "${volume[@]}" --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/python3 -B "/scripts/$program" /stage/bin/ghimera-native "$@"
