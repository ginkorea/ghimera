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


def check_reader_sources(project=ROOT):
    labels = ROOT / "native/compatibility"
    records = json.loads((labels / "records.json").read_bytes())
    providers = {
        records[key]
        for key in ("stream", "channel", "board", "posts", "video", "community", "messages")
    }
    providers.add(json.loads((labels / "boards.json").read_bytes())["numbered"])
    providers.add(json.loads((labels / "index.json").read_bytes())["identity"].split("/")[0])
    providers.update(json.loads((labels / "external.json").read_bytes()).values())
    events = json.loads((labels / "events.json").read_bytes())
    for key in (
        "geo",
        "hazards",
        "advisories",
        "weather",
        "connectivity",
        "annotations",
        "view_events",
        "air",
        "vessels",
    ):
        providers.add(events[key])
    stream = json.loads((labels / "streams.json").read_bytes())
    providers.add(stream["post_collection"].split(".")[1])
    sites = re.compile("|".join(map(re.escape, sorted(providers))), re.I)

    # Match either operand, including a member reached through a pointer.
    # A delivery namespace alone never selects a parser or a permission.
    operator = r"(?:==|!=|<=>)"
    source = r"\brecord_source\b"
    reverse = r"(?:\s*(?:\w+|\(\*\w+\))\s*(?:\.|->))*\s*"
    raw = re.compile(rf"{source}\s*(?:{operator}|\.\s*compare\b)|{operator}{reverse}{source}")
    outputs = "|".join(map(re.escape, records.values()))
    dispatch = re.compile(rf'{operator}\s*"(?:{outputs})"|"(?:{outputs})"\s*{operator}')
    namespace = r"\bcompat\s*::\s*records\b"
    names = re.compile(rf"{namespace}\s*::\s*(\w+)")
    aliases = re.compile(rf"\b(?:using\b.*|namespace\s+\w+\s*=)\s*{namespace}")
    # Only adapters that encode retained wire fields need these names. The
    # dispatch table is the one place where they select output constraints.
    wire = {
        "atproto_stream.cpp": "stream",
        "channel_reader.cpp": "channel",
        "item.cpp": "community_group",
        "mtproto_channels.cpp": "channel",
        "mtproto_config.cpp": "channel",
        "reader_policy.cpp": "channel",
        "reader.cpp": "channel",
        "watch_format.cpp": "channel",
        "service_capabilities.cpp": "channel",
    }
    for root in ("native/src", "src/ghimera", "src/chimera", "native/tools", "scripts"):
        for path in sorted((project / root).rglob("*")):
            if path.suffix not in {".py", ".cpp", ".hpp", ".inc", ".h", ".cc"}:
                continue
            text = path.read_text()
            if sites.search(path.name) or sites.search(text):
                raise ValueError(
                    f"{path.name} names a site. Keep examples and legacy labels in data"
                )
            if raw.search(text):
                raise ValueError(
                    f"{path.name} compares a raw source. Use an owner or output contract"
                )
            if path.name != "record_contract.cpp":
                if aliases.search(text) or any(
                    label != wire.get(path.name) for label in names.findall(text)
                ):
                    raise ValueError(f"{path.name} uses an output label outside its wire adapter")
            # An event seed and a historical namespace share one spelling.
            if path.name in {"pages.cpp", "spec.cpp", "event_format.cpp"}:
                text = re.sub(r'\.kind\s*(?:==|!=)\s*"first_alert"', "", text)
            if dispatch.search(text):
                raise ValueError(f"{path.name} selects behavior with a literal output name")


def check_boundaries():
    check_reader_sources()
    # Operational policies must stay usable without individual acquisition engines.
    forbidden = {"runner", "control", "research", "browser", "worker", "pages", "profiles"}
    boundaries = {
        "resources": forbidden,
        "operations": forbidden,
        "maintenance": forbidden,
        "recovery_bundle": forbidden | {"research_service", "artifact_reader", "runner_pages"},
        "coverage": forbidden,
        "api_page": forbidden,
        "artifact_policy": forbidden,
        "artifact_reader": forbidden,
        "delegation": forbidden - {"profiles"},
        "delegated_jobs": forbidden - {"profiles"},
        "delegated_evidence": forbidden - {"runner"},
        "dynamic": forbidden - {"worker"},
        "discovery_links": forbidden,
        "discovery_frontier": forbidden,
        "extraction_review": forbidden - {"profiles"},
        "run_reports": forbidden,
        "page_collector": forbidden - {"pages"},
        "site_discovery": forbidden - {"profiles"},
    }
    for name, excluded in boundaries.items():
        for extension in ("cpp", "hpp"):
            source = ROOT / "native/src" / f"{name}.{extension}"
            imports = set(re.findall(r'^#include "([^"]+)\.hpp"', source.read_text(), re.M))
            if imports & excluded:
                raise ValueError(f"{source.name} depends directly on {imports & excluded}")


ONNX_CASES = {
    "B28": "onnx_layout_and_table_inference_survive_the_document_sandbox",
    "B29": "onnx_layout_and_table_inference_survive_the_document_sandbox",
    "B30": "onnx_rapidocr_detects_synthetic_ink_and_respects_pdf_text",
    "B31": "onnx_region_modes_select_tesseract_boxes",
    "D20": "native_research_runs_only_the_approved_standard_document_pipeline",
    "C41": "onnx_ranker_checks_the_declared_pairs_and_replays_without_the_files",
    "C43": "onnx_ranker_checks_the_declared_pairs_and_replays_without_the_files",
}


TOKENIZER_CASES = {
    "C41": "native_tokenizer_json_keeps_full_bpe_pairs_and_unicode_normalization",
    "C42": "native_safetensors_score_pytorch_checkpoints_and_replay_without_weights",
}


def inventory():
    check_boundaries()
    rows = {}
    for line in (ROOT / "NEXT-STEPS.md").read_text().splitlines():
        if not re.match(r"^\| [A-Z]\d+ ", line):
            continue
        key, label, status, cpp, tests, py, pytest = map(str.strip, line.split("|")[1:-1])
        if (
            key not in BASELINE
            or key in rows
            or status not in {"C++", "Partly", "Python only", "Needs a library"}
        ):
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
    for key, case in TOKENIZER_CASES.items():
        rows[key]["tokenizer_tests"] = native_tests(f"test_store.cpp: `{case}`")
        rows[key]["native_adapter"] = "native/tokenizers/src/lib.rs"
        if not (ROOT / rows[key]["native_adapter"]).is_file():
            raise ValueError(f"missing native tokenizer for {key}")
    rows["C41"]["build"] = "GHN_ONNX plus GHN_TOKENIZERS for tokenizer JSON"
    rows["C42"]["build"] = "GHN_TOKENIZERS"
    rows["C42"]["direct_artifacts"] = ["bert", "roberta", "xlm-roberta"]
    rows["C42"]["contract"] = "single-logit safetensors, F32/F16/BF16, absolute positions"
    rows["A15"]["scope"] = "Native status and hold evidence only. Python retains gateway recovery."
    rows["A15"]["recovery_runtime"] = "python_collector"
    rows["A15"]["handoff"] = "CHALLANGE-HANDOFF.md"
    # A status downgrade must be reviewed separately from a documentation edit.
    expected = {
        "Python only": set(),
        "Partly": {"A15"},
        "Needs a library": set(),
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
    parser.add_argument(
        "--tokenizers",
        action="store_true",
        help="require direct checkpoint tests and applicable ONNX JSON tests",
    )
    parser.add_argument(
        "--full-native",
        action="store_true",
        help="fail unless every capability is fully native and tested",
    )
    args = parser.parse_args()
    if (args.onnx or args.tokenizers or args.full_native) and not args.test_log:
        parser.error("build-specific checks require --test-log")
    if args.full_native and not (args.onnx and args.tokenizers):
        parser.error("--full-native requires --onnx --tokenizers")
    data = inventory()
    if args.test_log:
        seen = set(re.findall(r"^ok +([A-Za-z0-9_]+)$", args.test_log.read_text(), re.M))
        required = {test["case"] for row in data.values() for test in row["native_tests"]}
        if args.tokenizers:
            required.add(TOKENIZER_CASES["C42"])
            if args.onnx:
                required.add(TOKENIZER_CASES["C41"])
        if args.onnx:
            required.update(ONNX_CASES.values())
            required.add("onnx_checks_pins_and_shapes_and_uses_image_values")
            if "skipped:" in args.test_log.read_text():
                raise SystemExit("Install missing ONNX qualification dependencies")
        if required - seen:
            raise SystemExit(f"Missing passing native tests: {sorted(required - seen)}")
    if args.full_native:
        incomplete = [key for key, row in data.items() if row["status"] != "C++"]
        if incomplete:
            raise SystemExit(f"Native coverage incomplete: {', '.join(incomplete)}")
    print(json.dumps(data, ensure_ascii=False, indent=2))
