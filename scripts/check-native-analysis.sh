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
# Configure first so analysis and the test binary see the same compatibility data.
cmake -S native -B "$build" -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS_DEBUG="-O1 -gline-tables-only -fsanitize=thread -fno-omit-frame-pointer" \
    -DCMAKE_C_FLAGS_DEBUG="-O1 -gline-tables-only -fsanitize=thread"
read -ra xml_flags <<< "$(pkg-config --cflags libxml-2.0)"
targets=(resources operations maintenance recovery_bundle recovery_archive recovery_witness run_reports forum_growth worker \
            delivery delivery_command state research_service research_command research_check \
            triggers delegated_jobs delegated_evidence artifact_store artifact_reader artifact_policy \
            bulk warc published_media control runner commit_group compaction deployment \
            retained repack outbox_codec sink util url json rx research_executor
            ai_client first_alert forum names spec
            reader recipe_policy page_reader page_frontier forum_reader record_contract reader_policy
            item_evidence record_shapes reader_layout watch_format owner_post_reader owner_post
            owner_post_config video_reader stream_reader channel_reader comments
            native/src/publication_*.cpp native/src/qualification*.cpp)
jobs=${GHIMERA_SANITIZER_JOBS:-1}
[[ "$jobs" =~ ^[1-9][0-9]*$ ]]
pending=()
failed=0
wait_for_analysis() {
    for pid in "${pending[@]}"; do wait "$pid" || failed=1; done
    pending=()
}
for name in "${targets[@]}"; do
    name=${name##*/}
    name=${name%.cpp}
    (
        log="$build/analyze-$name.log"
        clang++ -std=c++20 --analyze -Inative/src -isystem native/third_party -I"$build" "${xml_flags[@]}" \
            -Xanalyzer -analyzer-output=text "native/src/$name.cpp" 2>&1 | tee "$log"
        if grep -Eq 'warning:|error:' "$log"; then exit 1; fi
    ) &
    pending+=("$!")
    if ((${#pending[@]} == jobs)); then wait_for_analysis; fi
done
wait_for_analysis
[[ $failed == 0 ]]
cmake --build "$build" --parallel "$jobs" --target ghn_tests
export TSAN_OPTIONS=halt_on_error=1
for group in artifact_ delivery_reconciliation delegation_ publication_ state_group_ \
             exclusive_publication_ a_run_log_pins_its_encoding a_run_in_the_service_pauses \
             profile_research_admission profile_trigger waiting_schedulers resource_reservations mission_archive_size native_senders a_slow_delivery \
             a_worker_told_to_stop the_background_worker worker_waiting_calls helper_processes_run_side; do
    "$build/ghn_tests" "$group" 2>&1 | tee "$build/$group.log"
    grep -Eq '^[1-9][0-9]* tests, 0 failures$' "$build/$group.log"
done
