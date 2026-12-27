#!/usr/bin/env bash
# Everything writable, including the intentionally exhausted volume, is disposable.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/examples" /examples \
    --ro-bind "$PWD/scripts" /scripts --ro-bind /etc/hosts /etc/hosts \
    --size 268435456 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/python3 -IB /scripts/recovery_trial.py /stage/bin/ghimera-native "${@:2}"
