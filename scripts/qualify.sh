#!/usr/bin/env bash
# Local synthetic qualification only. No installation, publication or service manager changes.
set -euo pipefail
cd "$(dirname "$0")/.."
baseline=$(realpath "${1:?supply a previous build containing ghimera-native and ghn_tests}")
for name in $(compgen -e | grep -E '(^|_)(TOKEN|SECRET|PASSWORD|API_KEY)$' || true); do
    unset "$name"
done
umask 077
mkdir -p gate-work
work=$(mktemp -d "$PWD/gate-work/qualification.XXXXXXXX")
echo "Reports in $work"
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
export GHIMERA_NATIVE_BUILD=${GHIMERA_NATIVE_BUILD:-$PWD/gate-work/build}
build=$(realpath -m "$GHIMERA_NATIVE_BUILD")
[[ "$baseline" != "$build" && -x "$baseline/ghn_tests" && -x "$baseline/ghimera-native" ]]
git rev-parse HEAD > "$work/commit"
uname -sm > "$work/platform"
"$python" scripts/qualification_report.py "$work" --record-inputs "$baseline" > "$work/inputs.json"
scripts/check-collection.sh | tee "$work/quality.log"
scripts/verify.sh release 2>&1 | tee "$work/regression.log"
cp "$build/capabilities.json" "$work/"
cp "$build/Testing/Temporary/LastTest.log" "$work/integration.log"
cmake -S native -B "$work/core" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build "$work/core" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
scripts/package-native.sh "$work/core" "$work/one" | tee "$work/package-one.log"
(umask 022; scripts/package-native.sh "$work/core" "$work/two") | tee "$work/package-two.log"
cmp "$work/one.tar.gz" "$work/two.tar.gz"
"$python" scripts/check_package_pair.py "$work/one" "$work/two.tar.gz" --machine "$(uname -m)" > "$work/package-pair.json"
# A successful corpus test must leave no SQLite files or temporary directories.
bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind-try /lib64 /lib64 \
    --ro-bind "$PWD/native/tests/fixtures" "$PWD/native/tests/fixtures" \
    --ro-bind "$work/one" /package --ro-bind "$build/ghn_tests" /tests \
    --proc /proc --dev /dev --size 134217728 --tmpfs /tmp --chdir /tmp \
    --setenv PATH /usr/bin --setenv LD_LIBRARY_PATH /package/lib \
    /usr/bin/bash -euc '
        /tests a_store_made_in_python_gives_the_same_answers_here 2>&1
        entries=$(find /tmp -mindepth 1 -maxdepth 1 | wc -l)
        echo "Retained test scratch entries: $entries"
        test "$entries" -eq 0
    ' | tee "$work/scratch.log"
grep -qx '1 tests, 0 failures' "$work/scratch.log"
for unit in "$work"/one/deploy/*.service; do
    sed "s|/opt/ghimera/current|$work/one|" "$unit" > "$work/$(basename "$unit")"
done
systemd-analyze verify "$work"/*.service
"$python" native/tests/portable_examples.py "$work/one/bin/ghimera-native" --schemas | tee "$work/portable-examples.log"
"$python" scripts/verify_install.py "$work/one" | tee "$work/fresh.log"
scripts/check-storage-pressure.sh "$work/one" | tee "$work/storage.log"
scripts/check-recovery.sh "$work/one" | tee "$work/recovery.log"
"$python" native/tests/qualification_window.py "$work/one" | tee "$work/qualification-window.jsonl"
scripts/check-evidence-pressure.sh "$work/one" | tee "$work/evidence-pressure.log"
scripts/check-inode-pressure.sh "$work/one" | tee "$work/inode-pressure.log"
cmake --build "$build" --target ghn_fault_cli --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
scripts/check-pressure-cuts.sh "$work/one" "$build/ghn_fault_cli" "$baseline/ghimera-native" \
    | tee "$work/pressure-cuts.log"
binary=$work/one/bin/ghimera-native
"$python" native/tests/reader_conversion.py "$binary" "$baseline/ghimera-native" | tee "$work/reader-upgrade.log"
scripts/check-portable.sh "$work" "$build/ghn_fault_cli" "$baseline/ghimera-native"
run_qualification_trial() {
    local log=$1 script=$2
    shift 2
    "$python" "native/tests/control_$script.py" "$binary" "$@" | tee "$work/$log.log"
}
run_qualification_trial boundaries resilience "$build/ghn_fault_cli"
run_qualification_trial transfers transfers "$build/ghn_fault_cli"
run_qualification_trial confirmation confirmation
run_qualification_trial capacity capacity "$build/ghn_fault_cli"
run_qualification_trial triggers turnover "$baseline/ghimera-native"
"$python" scripts/benchmark_scheduled.py "$binary" --short | tee "$work/scheduled.jsonl"
run_qualification_trial compaction compaction "$build/ghn_fault_cli" "$baseline/ghimera-native"
run_qualification_trial versions versions "$build/ghn_fault_cli"
run_qualification_trial integrity storage "$build/ghn_fault_cli"
run_qualification_trial receiver receivers
run_qualification_trial disclosure disclosure "$baseline/ghimera-native"
run_qualification_trial rollover upgrade "$baseline/ghimera-native" --isolated
"$python" scripts/benchmark_delegation.py "$baseline/ghimera-native" "$binary" --upgrade \
    | tee "$work/watch-rollback.log"
trace=()
if [[ -n ${GHIMERA_QUALIFICATION_STRACE:-} ]]; then
    trace=(--strace "$GHIMERA_QUALIFICATION_STRACE")
fi
"$python" scripts/benchmark_delegation.py "$baseline/ghimera-native" "$work/one/bin/ghimera-native" \
    --count 20 --cycles 3 --relocate "${trace[@]}" | tee "$work/research-bursts.jsonl"
"$python" scripts/benchmark_artifacts.py "$work/one/bin/ghimera-native" --rows 12000 --interrupt --cursor \
    | tee "$work/large-import.log"
"$python" scripts/benchmark_artifacts.py "$binary" --compare-recovery "$baseline/ghimera-native" \
    --pairs 5 | tee "$work/restart.log"
"$python" scripts/benchmark_audit.py "$binary" | tee "$work/audit.log"
scripts/check-retention.sh "$work/one" --short | tee "$work/turnover.jsonl"
"$python" scripts/benchmark_history.py "$baseline/ghimera-native" --previous | tee "$work/history-previous.log"
"$python" scripts/benchmark_history.py "$work/one/bin/ghimera-native" | tee "$work/history-current.log"
"$python" scripts/benchmark_history.py "$binary" --forward --research --relocate "${trace[@]}" \
    | tee "$work/history-exhaustive.log"
"$python" scripts/verify_install.py "$work/one" --previous "$baseline/ghimera-native" | tee "$work/upgrade.log"
"$python" scripts/benchmark.py "$build/ghn_tests" --baseline "$baseline/ghn_tests" > "$work/latency.jsonl"
"$python" scripts/benchmark_service.py "$baseline/ghimera-native" "$work/one/bin/ghimera-native" \
    --count 72 --pairs 7 --monitor --limits --idle 1 --min-relative 0.8 > "$work/throughput.jsonl"
"$python" scripts/benchmark_arrivals.py "$baseline/ghimera-native" "$binary" > "$work/arrivals.jsonl"
"$python" scripts/benchmark_health.py "$binary" > "$work/health.jsonl"
TMPDIR="$work" "$python" scripts/benchmark_contention.py "$binary" > "$work/contention.jsonl"
"$python" scripts/sustained.py "$binary" --seconds 180 --restart 60 --with-faults \
    | tee "$work/mixed.jsonl"
"$python" scripts/check_sustained_report.py "$work/mixed.jsonl" "$binary" \
    --contention "$work/contention.jsonl" --portable "$work" | tee "$work/log-controls.log"
scripts/stress-native.sh "$work/one" burst | tee "$work/burst.jsonl"
scripts/stress-native.sh "$work/one" mixed | tee "$work/endurance.jsonl"
pdfium=$(sed -n 's/^GHN_TEST_PDFIUM:FILEPATH=//p' "$build/CMakeCache.txt")
cmake -S native -B "$work/san" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DGHN_SANITIZE=ON \
    -DGHN_TEST_PDFIUM:FILEPATH="$pdfium" \
    -DCMAKE_CXX_FLAGS_DEBUG="-O0 -g1" -DGHN_SEALED_TEST_BINARY="$build/ghn_tests"
mkdir "$work/compiler"
TMPDIR="$work/compiler" cmake --build "$work/san" --parallel "${GHIMERA_SANITIZER_JOBS:-1}"
# This test resumes Python-created journals. The corresponding stand-alone case
# has no work until the Python driver supplies GHN_PYTHON_RUNS.
ASAN_OPTIONS=detect_leaks=1 ctest --test-dir "$work/san" -R '^ghn_records_python$' \
    --no-tests=error --output-on-failure | tee "$work/san-records.log"
shards=${GHIMERA_SANITIZER_SHARDS:-1}
[[ "$shards" =~ ^[1-9][0-9]*$ && "$shards" -le 8 ]]
pids=()
for ((n = 0; n < shards; n++)); do
    ASAN_OPTIONS=detect_leaks=1 "$work/san/ghn_tests" --shard "$n" "$shards" > "$work/san-$n.log" 2>&1 &
    pids+=("$!")
done
failed=0
for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
cat "$work"/san-*.log > "$work/sanitizers.log"
[[ "$failed" == 0 ]]
grep -E '^[0-9]+ tests, 0 failures$' "$work/sanitizers.log"
if grep -F "skipped:" "$work/sanitizers.log"; then
    echo "Sanitizer run skipped required checks." >&2
    exit 1
fi
"$python" scripts/capabilities.py --test-log "$work/sanitizers.log" > "$work/sanitized.json"
if [[ ${GHIMERA_CLANG_CHECKS:-0} == 1 ]]; then
    scripts/check-native-analysis.sh "$work/tsan" | tee "$work/analysis.log"
fi
echo "All local checks passed for $(cat "$work/commit") on $(cat "$work/platform")" > "$work/result"
"$python" scripts/qualification_report.py "$work" > "$work/summary.json"
# Replay the stored software summary through the hardware attachment path.
"$python" scripts/qualification_report.py "$work" --sustained "$work/mixed.jsonl" >/dev/null
cat "$work/result"
if [[ ${GHIMERA_PHYSICAL_ENDURANCE:-0} == 1 ]]; then
    "$python" scripts/sustained.py "$binary" --with-faults | tee "$work/sustained.jsonl"
    "$python" scripts/qualification_report.py "$work" --sustained "$work/sustained.jsonl" \
        --physical --require-24h > "$work/hardware.json"
fi
