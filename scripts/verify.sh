#!/usr/bin/env bash
# Native development, integration and release checks from the same build.
set -euo pipefail
cd "$(dirname "$0")/.."
mode=${1:-fast}
case "$mode" in
    fast|native|release|bench) ;;
    *) echo 'Usage: scripts/verify.sh [fast|native|release|bench]' >&2; exit 2 ;;
esac

build=${GHIMERA_NATIVE_BUILD:-"$PWD/gate-work/build"}
python=${GHIMERA_GATE_PYTHON:-"$PWD/.venv/bin/python"}
if [[ ! -x "$python" ]]; then python=$(command -v python3); fi
for name in $(compgen -e | grep -E '(^|_)(TOKEN|SECRET|PASSWORD|API_KEY)$' || true); do
    unset "$name"
done
mkdir -p "$build"
"$python" scripts/capabilities.py > "$build/capabilities.json"
fixture_options=()
if [[ -n ${GHIMERA_TEST_PDFIUM:-} ]]; then
    fixture_options+=("-DGHN_TEST_PDFIUM:FILEPATH=$GHIMERA_TEST_PDFIUM")
fi
cmake -S native -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPython3_EXECUTABLE="$python" "${fixture_options[@]}"
if [[ "$mode" == release ]]; then
    pdfium=$(sed -n 's/^GHN_TEST_PDFIUM:FILEPATH=//p' "$build/CMakeCache.txt")
    if [[ $pdfium != /* || ! -f $pdfium || ! -r $pdfium ]]; then
        echo 'Set GHIMERA_TEST_PDFIUM to the absolute path of the PDFium test library.' >&2
        exit 1
    fi
fi
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"

"$build/ghimera-native" profiles check examples/harbour.toml > "$build/harbour-preview.json"
"$build/ghimera-native" profiles check examples/deep-harbour.toml > "$build/discovery-preview.json"
for example in application public-pages delegation artifacts; do
    "$build/ghimera-native" profiles check "examples/$example.toml" > "$build/$example-preview.json"
done
case "$mode" in
    fast)
        for group in delivery_reconciliation artifact_ delegation_ application_api depth_ layout_repair reader_matrix research_site_pacing try_discovery harbour_originals coverage_ shared_research_readers profile_catalog profile_trigger profile_research one_page_collector page_navigation ability_plans comments mapped_row revisit mixed_index kept_pages; do
            "$build/ghn_tests" "$group" 2>&1 | tee "$build/$group.log"
            grep -Eq '^[1-9][0-9]* tests, 0 failures' "$build/$group.log"
        done ;;
    bench)
        "$python" scripts/benchmark.py "$build/ghn_tests" ;;
    native|release)
        export CTEST_PARALLEL_LEVEL=${CTEST_PARALLEL_LEVEL:-3}
        ctest --test-dir "$build" --no-tests=error --output-on-failure
        "$python" native/tests/control_depth.py "$build/ghimera-native"
        "$python" native/tests/control_application.py "$build/ghimera-native"
        "$python" native/tests/control_delegation.py "$build/ghimera-native"
        "$python" native/tests/artifact_samples.py
        for case in artifacts originals artifact_failures ranges; do
            "$python" "native/tests/control_$case.py" "$build/ghimera-native"
        done
        "$python" scripts/benchmark_artifacts.py "$build/ghimera-native" --interrupt --cursor
        inventory=(--test-log "$build/Testing/Temporary/LastTest.log")
        if grep -qx 'GHN_TOKENIZERS:BOOL=ON' "$build/CMakeCache.txt"; then inventory+=(--tokenizers); fi
        if grep -qx 'GHN_ONNX:BOOL=ON' "$build/CMakeCache.txt"; then inventory+=(--onnx); fi
        "$python" scripts/capabilities.py "${inventory[@]}" > "$build/capabilities.json"
        if [[ "$mode" == release ]]; then
            if grep -F "skipped:" "$build/Testing/Temporary/LastTest.log"; then
                echo "Install the missing native test dependencies before release." >&2
                exit 1
            fi
            bash scripts/gate.sh
        fi ;;
esac
