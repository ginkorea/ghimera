"""A worker for tests that takes every text for Malay."""
import json
import sys

for line in sys.stdin:
    ask = json.loads(line)
    out = {"schema": "ghimera.worker/1", "id": ask["id"], "ok": True}
    if ask["op"] == "hello":
        out["ops"] = ["hello", "detect_language"]
    else:
        out["language"] = "ms"
    print(json.dumps(out), flush=True)
