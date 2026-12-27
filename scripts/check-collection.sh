#!/usr/bin/env bash
# Local developer checks for the shared acquisition path. No build or network access.
set -euo pipefail
cd "$(dirname "$0")/.."
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
formatter=${CLANG_FORMAT:-clang-format}
git diff --check "${1:-HEAD}" --
modules=(scripts/{evidence_pressure,recovery_trial,sustained,sustained_report,profile_sustained,check_sustained_report,benchmark_audit,benchmark_history}.py scripts/capabilities.py scripts/benchmark_service.py scripts/benchmark_delegation.py scripts/benchmark_artifacts.py native/tests/{artifact,resilience}_samples.py native/tests/relocated_bundle.py native/tests/control_{capacity,disclosure,receivers,resilience,storage,transfers,upgrade,versions,fixtures,discovery,depth,application,delegation,artifacts,originals,ranges,artifact_failures}.py)
"$python" -m ruff check "${modules[@]}"
"$python" -m ruff format --check "${modules[@]}"
"$python" -m ruff check --select F,I native/tests/test_{control,service_command,golive_api,watch_command}.py
"$formatter" --dry-run --Werror native/src/{coverage,site_discovery,page_collector,profile_reader,run_reports}.{cpp,hpp} \
    native/src/{discovery_links,discovery_frontier,extraction_review,api_page,dynamic}.{cpp,hpp} native/src/runner_discovery.cpp \
    native/src/{delegation,delegated_evidence,delegated_jobs}.{cpp,hpp} \
    native/src/{artifact_reader,artifact_policy,recovery_bundle}.{cpp,hpp} native/src/transfer_prefix.hpp native/src/csv_rows.hpp \
    native/src/{artifact_store,bulk,published_media,structured,warc}.cpp native/tests/{storage_faults.cpp,runner_fixture.hpp,test_artifacts.cpp}
"$python" scripts/capabilities.py >/dev/null
