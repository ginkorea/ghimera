"""Independent source inventory for the accelerated archive turnover trial."""

import base64
import hashlib
import json
from pathlib import Path

FIXTURES = Path(__file__).parent / "fixtures"
ARCHIVE = json.loads((FIXTURES / "archive.json").read_bytes())
TURN = ARCHIVE["turnover"]
PORTABLE = json.loads((FIXTURES / "portable.json").read_bytes())


def original(edition, seed="edition"):
    body = PORTABLE["shared"]["original"].format(edition=edition)
    padding = hashlib.shake_256(f"{seed}-{edition}".encode()).digest(TURN["source_entropy_bytes"])
    return body.encode() + b"<!--" + base64.b64encode(padding) + b"-->"


def inventory():
    for name, value in ARCHIVE["reference"].items():
        if name.endswith(".json"):
            assert hashlib.sha256((FIXTURES / name).read_bytes()).hexdigest() == value
    count = (TURN["windows"] + TURN["warmup"]) * TURN["editions_per_window"]
    assert TURN["last_version"] - TURN["first_version"] + 1 == count
    assert count == TURN["expected"]["observations"]
    for seed, digest in TURN["concatenated_sha256"].items():
        total = 0
        sha = hashlib.sha256()
        for i in range(TURN["first_version"], TURN["last_version"] + 1):
            body = original(i, seed)
            total += len(body)
            sha.update(body)
        assert total == TURN["source_bytes"] and sha.hexdigest() == digest
    assert count * TURN["source_entropy_bytes"] > 3 * TURN["max_allocated_after_drain"]


if __name__ == "__main__":
    inventory()
