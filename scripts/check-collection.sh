#!/usr/bin/env bash
# Local developer checks for the shared acquisition path. No build or network access.
set -euo pipefail
cd "$(dirname "$0")/.."
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
formatter=${CLANG_FORMAT:-clang-format}
git diff --check "${1:-HEAD}" --
modules=(scripts/capabilities.py scripts/benchmark_service.py scripts/benchmark_delegation.py native/tests/control_{fixtures,discovery,depth,application,delegation}.py)
"$python" -m ruff check "${modules[@]}"
"$python" -m ruff format --check "${modules[@]}"
"$python" -m ruff check --select F,I native/tests/test_{control,service_command,golive_api,watch_command}.py
"$formatter" --dry-run --Werror native/src/{coverage,site_discovery,page_collector,profile_reader,run_reports}.{cpp,hpp} \
    native/src/{discovery_links,discovery_frontier,extraction_review,api_page,dynamic}.{cpp,hpp} native/src/runner_discovery.cpp \
    native/src/{delegation,delegated_evidence,delegated_jobs}.{cpp,hpp}
"$python" scripts/capabilities.py >/dev/null
