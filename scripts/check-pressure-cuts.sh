#!/usr/bin/env bash
# The test-only link holds the entire private mount through SIGKILL.
set -euo pipefail
stage=$(realpath "$1")
injected=$(realpath "$2")
previous=$(realpath "$3")
cd "$(dirname "$0")/.."
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$injected" /injected --ro-bind "$previous" /previous \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/examples" /examples \
    --ro-bind "$PWD/scripts" /scripts --ro-bind /etc/hosts /etc/hosts \
    --size 1048576 --tmpfs /pressure-proof --size 268435456 --tmpfs /trials \
    --symlink /trials /tmp --chdir /trials --setenv TMPDIR /trials \
    --setenv PATH /usr/bin --setenv LD_LIBRARY_PATH /stage/lib \
    --setenv GHN_FAULT_PRESSURE 1 /usr/bin/python3 -B /native/tests/control_pressure.py "${@:4}"
