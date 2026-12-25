"""Validate the inventory in NEXT-STEPS.md and export it as JSON."""

import argparse
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASELINE = {
    f"{group}{i}"
    for group, n in zip("ABCD", (51, 49, 45, 47), strict=True)
    for i in range(1, n + 1)
}


def files(folder, cell):
    names = [] if cell in {"-", "no test"} else cell.split(", ")
    for name in names:
        if Path(name).name != name or not (ROOT / folder / name).is_file():
            raise ValueError(f"missing {folder}/{name}")
    return names


def native_tests(cell):
    tests = []
    if cell != "no test":
        for entry in cell.split("; "):
            filename, case = entry.split(": ")
            files("native/tests", filename)
            text = (ROOT / "native/tests" / filename).read_text()
            name = case.strip("`")
            if not re.search(r"^TEST\(" + re.escape(name) + r"\)", text, re.M):
                raise ValueError(f"missing {entry}")
            tests.append({"file": filename, "case": name})
    return tests


def check_boundaries():
    # Operational policies must stay usable without individual acquisition engines.
    forbidden = {"runner", "control", "research", "browser", "worker", "pages", "profiles"}
    for name in ("resources", "operations", "maintenance"):
        for extension in ("cpp", "hpp"):
            source = ROOT / "native/src" / f"{name}.{extension}"
            imports = set(re.findall(r'^#include "([^"]+)\.hpp"', source.read_text(), re.M))
            if imports & forbidden:
                raise ValueError(f"{source.name} depends directly on {imports & forbidden}")


ONNX_CASES = {
    "B28": "onnx_layout_and_table_inference_survive_the_document_sandbox",
    "B29": "onnx_layout_and_table_inference_survive_the_document_sandbox",
    "B30": "onnx_rapidocr_detects_synthetic_ink_and_respects_pdf_text",
    "B31": "onnx_region_modes_select_tesseract_boxes",
    "C41": "onnx_ranker_checks_the_declared_pairs_and_replays_without_the_files",
    "C43": "onnx_ranker_checks_the_declared_pairs_and_replays_without_the_files",
}


def inventory():
    check_boundaries()
    rows = {}
    for line in (ROOT / "NEXT-STEPS.md").read_text().splitlines():
        if not re.match(r"^\| [A-Z]\d+ ", line):
            continue
        key, label, status, cpp, tests, py, pytest = map(str.strip, line.split("|")[1:-1])
        if key in rows or status not in {"C++", "Partly", "Python only", "Needs a library"}:
            raise ValueError(f"invalid or repeated capability {key}")
        if not label or py == "-" or pytest == "no test":
            raise ValueError(f"{key} needs a description, Python implementation and test")
        if (cpp == "-") != (tests == "no test") or (cpp == "-" and status != "Python only"):
            raise ValueError(f"{key} needs both native implementation and test references")
        rows[key] = {
            "description": label,
            "status": status,
            "native": files("native/src", cpp),
            "native_tests": native_tests(tests),
            "python": files("src/ghimera", py),
            "python_tests": files("tests", pytest),
        }
    for key, case in ONNX_CASES.items():
        source = "test_store" if key.startswith("C") else "test_page_inference"
        rows[key]["onnx_tests"] = native_tests(f"{source}.cpp: `{case}`")
    # A status downgrade must be reviewed separately from a documentation edit.
    expected = {
        "Python only": {"A15"},
        "Partly": {"C41", "D20"},
        "Needs a library": {"C42"},
    }
    for status, keys in expected.items():
        actual = {key for key, row in rows.items() if row["status"] == status}
        if actual != keys:
            raise ValueError(f"review native coverage changes for {status}: {keys ^ actual}")
    missing = BASELINE.difference(rows)
    if missing:
        raise ValueError(f"missing capabilities {sorted(missing)}")
    return rows


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test-log", type=Path, help="require a passing result per native case")
    parser.add_argument("--onnx", action="store_true", help="also require the optional CPU graphs")
    args = parser.parse_args()
    if args.onnx and not args.test_log:
        parser.error("--onnx requires --test-log")
    data = inventory()
    if args.test_log:
        seen = set(re.findall(r"^ok +([A-Za-z0-9_]+)$", args.test_log.read_text(), re.M))
        required = {test["case"] for row in data.values() for test in row["native_tests"]}
        if args.onnx:
            required.update(ONNX_CASES.values())
            required.add("onnx_checks_pins_and_shapes_and_uses_image_values")
            if "skipped:" in args.test_log.read_text():
                raise SystemExit("Install missing ONNX qualification dependencies")
        if required - seen:
            raise SystemExit(f"Missing passing native tests: {sorted(required - seen)}")
    print(json.dumps(data, ensure_ascii=False, indent=2))
