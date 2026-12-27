#!/usr/bin/env bash
# A separate tmpfs keeps the largest equal-rate trials off the shared /tmp inode budget.
set -euo pipefail
stage=$(realpath "$1")
previous=$(realpath "$2")
profile=$3
pairs=${4:-1}
device=${5:-}
cd "$(dirname "$0")/.."
case "$profile" in
    short|memory|verification_memory|memory_equal) ;;
    *) echo "Select short, memory, verification_memory or memory_equal" >&2; exit 2 ;;
esac
bind=()
counters=()
if [[ -n "$device" ]]; then
    [[ "$device" =~ ^[a-zA-Z0-9_-]+$ ]] || exit 2
    stat="/sys/class/block/$device/stat"
    bind=(--ro-bind "$stat" "$stat")
    counters=(--block-device "$device")
fi
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --proc /proc --dev /dev --ro-bind "$stage" /stage --ro-bind "$previous" /previous \
    --ro-bind "$PWD/native/tests" /native/tests --ro-bind "$PWD/scripts" /scripts \
    "${bind[@]}" --size 4294967296 --tmpfs /tmp --chdir /tmp --setenv PATH /usr/bin \
    --setenv GHIMERA_OUTBOX_STORAGE "${GHIMERA_OUTBOX_STORAGE:-plain}" \
    --setenv LD_LIBRARY_PATH /stage/lib /usr/bin/python3 -B /scripts/benchmark_arrivals.py \
    /previous /stage/bin/ghimera-native --profile "$profile" --pairs "$pairs" "${counters[@]}"
