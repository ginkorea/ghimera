#!/usr/bin/env bash
# Accelerated replay in a private 4 GiB scratch filesystem. Run on a development host.
set -euo pipefail
stage=$(realpath "${1:?supply staged native package}")
cd "$(dirname "$0")/.."
case "${2:-burst}" in
    burst) profile=(--seconds 300 --pause 0 --restart 60 --min-missions 60000) ;;
    mixed) profile=(--seconds "${GHIMERA_ENDURANCE_SECONDS:-3600}" --mixed --restart 300) ;;
    *) echo 'Choose burst or mixed' >&2; exit 2 ;;
esac
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    --size 4294967296 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    /usr/bin/python3 -B /scripts/endurance.py /stage/bin/ghimera-native \
    "${profile[@]}"
