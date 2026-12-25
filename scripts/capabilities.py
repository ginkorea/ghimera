"""Validate the inventory in NEXT-STEPS.md and export it as JSON."""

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


def inventory():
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
    missing = BASELINE.difference(rows)
    if missing:
        raise ValueError(f"missing capabilities {sorted(missing)}")
    return rows


if __name__ == "__main__":
    print(json.dumps(inventory(), ensure_ascii=False, indent=2))
