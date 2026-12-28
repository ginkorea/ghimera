#!/usr/bin/env bash
# Qualify a staged collector, its test-only fault link and the prior deployment.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(realpath "${1:?supply the qualification directory with one installed image}")
injected=$(realpath "${2:?supply ghn_fault_cli}")
previous=$(realpath "${3:?supply the prior executable}")
stage=$work/one
binary=$stage/bin/ghimera-native
unset PYTHONOPTIMIZE GHIMERA_STATE_PAGE_BYTES GHIMERA_RECEIPT_STORAGE GHIMERA_OUTBOX_STORAGE GHIMERA_JOURNAL_STORAGE GHIMERA_RESULT_STORAGE
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
second=${GHIMERA_SECOND_VOLUME:-/tmp}
if [[ -n ${GHIMERA_PREVIOUS_PACKAGE:-} ]]; then
    prior=$(realpath "$GHIMERA_PREVIOUS_PACKAGE")
    previous=$prior/bin/ghimera-native
else
    # Preserve the previous executable's own library search path. The
    # image verifier maps only its resolved dependencies into the sandbox.
    prior=$work/prior
    install -Dm755 "$previous" "$prior/bin/ghimera-native"
    (cd "$prior" && sha256sum bin/ghimera-native > SHA256SUMS)
fi
[[ $(stat -c %d "$work") != "$(stat -c %d "$second")" ]] || {
    echo "Set GHIMERA_SECOND_VOLUME to a writable test volume on a different filesystem" >&2
    exit 1
}
"$python" scripts/verify_native_image.py "$stage" "$prior" --first "$work" --second "$second" --archive absent \
    | tee "$work/native-image.log"
if [[ -n ${GHIMERA_PREVIOUS_PACKAGE:-} ]]; then
    "$python" native/tests/control_upgrade.py "$binary" "$previous" --isolated --verified-prefix \
        | tee "$work/portable-transfer.log"
fi
for check in layout upgrade outbox; do
    "$python" "native/tests/portable_$check.py" "$binary" "$previous" "$injected" \
        | tee "$work/portable-$check.log"
done
TMPDIR="$work" "$python" scripts/benchmark_reclamation.py "$binary" | tee "$work/reclamation.jsonl"
for check in publication recovery processing archive projections; do
    scripts/check-pressure-cuts.sh "$stage" "$injected" "$previous" "--$check" \
        | tee "$work/$check-cuts.log"
done
