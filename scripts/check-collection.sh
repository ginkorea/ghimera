#!/usr/bin/env bash
# Local developer checks for the shared acquisition path. No build or network access.
set -euo pipefail
cd "$(dirname "$0")/.."
python=${GHIMERA_GATE_PYTHON:-$PWD/.venv/bin/python}
formatter=${CLANG_FORMAT:-clang-format}
git diff --check "${1:-HEAD}" --
modules=(scripts/capabilities.py scripts/benchmark_service.py native/tests/control_{fixtures,discovery}.py)
"$python" -m ruff check "${modules[@]}"
"$python" -m ruff format --check "${modules[@]}"
"$python" -m ruff check --select F native/tests/test_control.py
"$formatter" --dry-run --Werror native/src/{coverage,site_discovery,page_collector,profile_reader}.{cpp,hpp}
"$python" scripts/capabilities.py >/dev/null
