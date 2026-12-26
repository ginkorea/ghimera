"""Exercise native ranker migration and sealed preparation with no Python on the child PATH."""

import argparse
import hashlib
import json
import os
import subprocess
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "native/tests/fixtures/page-models"


def check(binary: Path, family: str, version: str | None) -> None:
    def execute(*command: str, success: bool = True) -> str:
        env = {"PATH": "/no-programs", "LANG": "C.UTF-8"}
        if "LD_LIBRARY_PATH" in os.environ:
            env["LD_LIBRARY_PATH"] = os.environ["LD_LIBRARY_PATH"]
        result = subprocess.run(
            [binary, "store", *command], env=env, capture_output=True, text=True, timeout=30
        )
        if (result.returncode == 0) != success:
            raise RuntimeError(f"{family} {command[0]} failed verification: {result}")
        return result.stdout

    with tempfile.TemporaryDirectory() as tmp:
        home = Path(tmp)
        model = home / "files"
        model.mkdir()
        template = "offline-reranking-onnx.toml" if version else "offline-reranking.toml"
        old = tomllib.loads((ROOT / "examples" / template).read_text())
        old.update(
            model_id=f"synthetic-{family}",
            revision="1",
            work_directory=str(home / "worker"),
            model_directory=str(model),
        )
        options = ["--bubblewrap", "/usr/bin/bwrap", "--memory-mb", "1024"]
        if version:
            fixture_graph = tomllib.loads((FIXTURES / "ranking.toml").read_text())["onnx"]
            old["onnx"]["input_bindings"] = fixture_graph["input_bindings"]
            old["onnx"]["onnxruntime_version"] = version
        else:
            options.extend(
                ["--pad-id", "0", "--pad-token", "[PAD]", "--tokenizer", "tokenizer.json"]
            )
        for row in old["artifacts"]:
            name = row["path"]
            if name == "tokenizer.json":
                fixture = FIXTURES / name
            elif version:
                fixture = FIXTURES / "rank.onnx"
            else:
                fixture = FIXTURES / family / name
            data = fixture.read_bytes()
            (model / name).write_bytes(data)
            row["sha256"] = hashlib.sha256(data).hexdigest()
        path = home / "original.json"
        path.write_text(json.dumps(old))
        proposal = execute("native-policy", str(path), *options)
        native = tomllib.loads(proposal)["reranking"]
        assert native["artifacts"] == old["artifacts"]
        if version:
            assert native["onnx"]["input_bindings"] == old["onnx"]["input_bindings"]
        assert "worker_python" not in native
        assert json.loads(path.read_text()) == old
        proposed = home / "candidate.toml"
        proposed.write_text(proposal)
        status = json.loads(execute("check-ranker", str(proposed)))
        assert status["ok"] and status["model_id"] == old["model_id"]
        (model / "tokenizer.json").write_bytes(b"changed")
        execute("check-ranker", str(proposed), success=False)
        print(json.dumps(status))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--onnx-version", help="also exercise this exact installed ONNX Runtime")
    args = parser.parse_args()
    for name in ("bert", "roberta", "xlm-roberta"):
        check(args.binary.resolve(), name, None)
    if args.onnx_version:
        check(args.binary.resolve(), "onnx", args.onnx_version)
