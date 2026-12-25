#!/usr/bin/env bash
# Check the admission, recovery, delivery and worker paths with Clang on Linux.
set -euo pipefail
cd "$(dirname "$0")/.."
for name in $(compgen -e | grep -E '(^|_)(TOKEN|SECRET|PASSWORD|API_KEY)$' || true); do
    unset "$name"
done
umask 077
build=${1:-"$PWD/gate-work/tsan"}
mkdir -p "$build"
for name in resources operations maintenance forum_growth worker delivery delivery_command; do
    clang++ -std=c++20 --analyze -Inative/src -Xanalyzer -analyzer-output=text \
        "native/src/$name.cpp" 2>&1 | tee "$build/analyze-$name.log"
    if grep -Eq 'warning:|error:' "$build/analyze-$name.log"; then exit 1; fi
done
cmake -S native -B "$build" -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS_DEBUG="-O1 -gline-tables-only -fsanitize=thread -fno-omit-frame-pointer" \
    -DCMAKE_C_FLAGS_DEBUG="-O1 -gline-tables-only -fsanitize=thread"
cmake --build "$build" --parallel "${GHIMERA_SANITIZER_JOBS:-1}" --target ghn_tests
export TSAN_OPTIONS=halt_on_error=1
for group in waiting_schedulers resource_reservations native_senders a_slow_delivery \
             a_worker_told_to_stop the_background_worker worker_waiting_calls helper_processes_run_side; do
    "$build/ghn_tests" "$group" 2>&1 | tee "$build/$group.log"
    grep -Eq '^[1-9][0-9]* tests, 0 failures$' "$build/$group.log"
done
