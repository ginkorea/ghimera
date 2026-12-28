#!/usr/bin/env bash
# Local developer checks for the shared acquisition path. No build or network access.
set -euo pipefail
cd "$(dirname "$0")/.."
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
formatter=${CLANG_FORMAT:-clang-format}
git diff --check "${1:-HEAD}" --
modules=(
    scripts/qualify_guest.py scripts/qualify_arm64.py scripts/arm64_window.py native/tests/guest/arm64_{trial,sustained}.py
    scripts/benchmark.py native/tools/upgrade_spec.py
    scripts/package_python.py scripts/check_package_pair.py scripts/verify_native_image.py native/tests/guest_{trial,quota,units}.py
    scripts/{capabilities,evidence_pressure,inode_pressure,qualification_portable,qualification_report,recovery_trial,verify_install}.py
    scripts/{sustained,compare_sustained,verify_sustained_inventory,sustained_report,profile_sustained,profile_publication,profile_target,check_sustained_report}.py
    scripts/benchmark_{archive,archive_import,archive_turnover,arrivals,artifacts,audit,confirmation,contention,delegation,handoff,health,history,interleaved,metadata,readers,receipts,reclamation,retained,scheduled,service,storage,turnover,windows,writes}.py
    native/tests/qualification_window.py scripts/archive_pressure.py scripts/trial_cost.py scripts/handoff_{receiver,watch}.py native/tests/portable_*.py native/tests/archive_*.py native/tests/reader_{handoff,pages,conversion}.py
    src/ghimera/{continuation,journal,retained,result_archive}.py tests/test_retained.py
    native/tests/{artifact,resilience}_samples.py native/tests/relocated_{bundle,bursts,history}.py
    native/tests/control_{capacity,compaction,confirmation,disclosure,pressure,receivers,repack,resilience,storage,transfers,turnover,upgrade,versions}.py
    native/tests/control_{fixtures,discovery,depth,application,delegation}.py
    native/tests/control_{artifacts,originals,ranges,artifact_failures}.py
)
bash -n native/tools/build-test-guest.sh
bash -n native/tools/build-x86_64.sh
bash -n scripts/package-native.sh
bash -n scripts/check-pressure-cuts.sh
bash -n scripts/check-portable.sh
bash -n scripts/check-retention.sh
bash -n scripts/qualify.sh
bash -n scripts/verify.sh
bash -n scripts/check-native-analysis.sh
bash -n scripts/check-inode-pressure.sh
bash -n scripts/check-archive-pressure.sh
bash -n scripts/check-memory-arrivals.sh
sh -n native/tests/guest/init
"$python" native/tests/artifact_samples.py
"$python" native/tests/archive_samples.py
"$python" -m ruff check "${modules[@]}"
"$python" -m ruff format --check "${modules[@]}"
"$python" -m ruff check --select F,I native/tests/test_{control,records_python,service_command,golive_api,watch_command}.py
"$formatter" --dry-run --Werror native/src/{forum,forum_markup}.{cpp,hpp} native/src/{event_format,first_alert}.{cpp,hpp} native/src/{alerts_reader,first_alert_state}.cpp \
    native/src/{mtproto_channels,mtproto_config,mtproto_import}.{cpp,hpp} native/src/channel_reader.cpp \
    native/src/{atproto_stream,atproto_config,atproto_import}.{cpp,hpp} native/src/stream_reader.cpp native/src/{message_policy,messages_reader,bbs_article,numbered_board,forum_reader}.cpp \
    native/src/{delivery_plan,delivery_checkpoint,record_contract,reader_policy,item_evidence,coverage,site_discovery,page_frontier,recipe_policy,service_capabilities,watch_format,page_reader,page_collector,profile_reader,run_reports}.{cpp,hpp} \
    native/src/{discovery_links,discovery_frontier,extraction_review,api_page,dynamic}.{cpp,hpp} native/src/runner_discovery.cpp \
    native/src/gzip_stream.hpp native/src/{thread_comments,video_reader,video_comments}.cpp native/src/{api_config,video_config,video_channel,video_import}.{cpp,hpp} \
    native/src/{owner_post,owner_post_config,owner_post_import,owner_post_comments,spec_checks}.{cpp,hpp} native/src/owner_post_reader.cpp native/src/{reader_layout,state_handoff,compaction,retained,repack,outbox_codec}.{cpp,hpp} native/src/commit_group.cpp native/src/research_executor.cpp native/src/deployment.{cpp,hpp} native/src/publication_*.{cpp,hpp} native/tests/test_publication.cpp \
    native/src/qualification*.cpp native/src/qualification.hpp \
    native/src/{delegation,delegated_evidence,delegated_jobs}.{cpp,hpp} \
    native/src/{artifact_reader,artifact_policy,artifact_cache,recovery_archive,recovery_bundle,recovery_witness}.{cpp,hpp} native/src/transfer_prefix.hpp native/src/csv_rows.hpp \
    native/src/{artifact_store,bulk,published_media,structured,warc}.cpp native/tests/{storage_faults.cpp,write_profile.cpp,commit_trial.cpp,encoding_trial.cpp,parquet_trial.cpp,runner_fixture.hpp,test_artifacts.cpp}
"$python" scripts/capabilities.py >/dev/null
