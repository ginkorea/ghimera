"""Prove native publication of delegated records and exact research citations."""

import contextlib
import gzip
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

from control_delegation import api_pages, approve, returned, setup
from control_fixtures import request, wait_until
from control_resilience import fenced, maintenance, refused
from portable_trial import digest, grant, objects, policy, write_policy
from test_service_command import TOKEN, research_fixture


@contextlib.contextmanager
def native_service(f, options):
    command = [
        f.binary,
        "api",
        "--socket",
        f.sock,
        "--state",
        f.root / "state",
        "--out",
        f.root / "out",
        "--decisions",
        f.root / "decisions.toml",
        "--replay",
        f.root,
        "--native-only",
        "--service",
        f.root / "service.settings",
        *options,
    ]
    with (f.root / "log").open("w") as output, (f.root / "errors").open("w") as errors:
        process = subprocess.Popen(
            command, stdout=output, stderr=errors, env=dict(os.environ, GHN_FIXTURE_TOKEN=TOKEN)
        )
    try:
        line = wait_until(
            lambda: (f.root / "log").read_text(),
            lambda text: "\n" in text or process.poll() is not None,
        )
        assert line, (f.root / "errors").read_text()
        health = json.loads(line.splitlines()[0])
        assert health["schema"] == "ghimera.collection-health/1", health
        f.port = health["address"][1]
        yield process
        process.terminate()
        assert process.wait(timeout=15) == 0
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=10)
        assert TOKEN not in (f.root / "log").read_text() + (f.root / "errors").read_text()


def publish(binary, *args, code=0):
    proc = subprocess.run([binary, "publish", *args], timeout=25, capture_output=True)
    assert proc.returncode == code, proc
    return json.loads(proc.stdout)


def assess(prompt):
    candidates = [w["citation"] for w in prompt["evidence"]["windows"]]
    chosen = next((c for c in candidates if c["quote"] == "A-edit"), candidates[0])
    return dict(citations=[chosen], reason="This notice resolves only part of the question.")


def research(binary, root):
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_TEST_API_KEY="synthetic-api-secret"),
    ):
        catalog, file, options = setup(f, server, base)
        server.assess = assess
        file.write_text(json.dumps(catalog))
        api_pages(f)
        check = [
            binary,
            "preflight",
            "--native-only",
            "--service",
            f.root / "service.settings",
            "--decisions",
            f.root / "decisions.toml",
            "--replay",
            f.root,
            *options,
        ]
        environment = dict(os.environ, GHN_FIXTURE_TOKEN=TOKEN)
        result = subprocess.run(check, env=environment, capture_output=True, timeout=20)
        assert result.returncode == 0, (result.stdout, result.stderr)
        operations = json.loads(result.stdout)["runtime"]["operations"]
        assert (
            operations["research"] == "same_executable"
            and operations["models"] == "native_service_client"
        )
        del environment["GHN_FIXTURE_MODEL"]
        bad = subprocess.run(check, env=environment, capture_output=True, timeout=20)
        assert bad.returncode and b"fixture-model-key" not in bad.stdout + bad.stderr
        assert not (f.root / "research").exists()
        with native_service(f, options):
            profile = request(f.sock, "profiles/study")
            study = profile["publication_revision"]
            approve(f, file, catalog)
        revision = dict(mode="research", source="research", revision=study)
        route = grant(revision, "results", protected_data=True)
        config = f.root / "publication.json"
        data = policy(
            f.root,
            "research1",
            [dict(id="results", directory=str(root))],
            [route],
            research=str(f.root / "research"),
            retention=dict(min_age_seconds=0),
        )
        write_policy(config, data)
        review = publish(binary, "prepare", config)
        publish(binary, "approve", config, review["review_sha256"])
        with native_service(f, (*options, "--publication", config)):
            start = "profiles/study/start"
            submission = dict(
                revision=profile["revision"],
                idempotency_key="start",
                delegation=dict(binding="notices"),
            )
            request(f.sock, start, submission, 409)
            approve(f, file, catalog)
            job = request(f.sock, start, submission, 202)
            run = job["run_id"]
            evidence, harvest = returned(f, job)
            assert evidence["usage"]["units"] == 4 and len(evidence["records"]) == 4
            before = request(f.sock, "operations")["publication"]
            assert before["pending"] == 1 and before["oldest"][0]["mode"] == "research"
            retire = dict(run_id=run, apply=True)
            request(f.sock, "operations/research/retire", retire, 409)
            report = publish(binary, "run", config)
            assert report["verified"] == 1
            assert request(f.sock, "operations/research/retire", retire)["applied"]
            assert request(f.sock, start, submission, 202)["run_id"] == run
            assert not publish(binary, "run", config)["verified"]
            seal = digest((f.root / "research" / (run + ".output") / "result.json").read_bytes())
        args = ("reclaim", config, "results", "0")
        blocked = publish(binary, *args)
        assert (
            not blocked["eligible"]
            and blocked["entries"][0]["reason"] == "check_bindings_and_journal"
        )
        args += ("--bindings", f.root / "names.json")
        with patch.dict(os.environ, {}, clear=True):
            plan = publish(binary, *args)
        assert plan["eligible"] == 1, plan
        result = f.root / "research" / (run + ".output") / "result.json"
        saved = result.read_bytes()
        result.write_bytes(b"x" * len(saved))
        publish(binary, *args, "--apply", plan["review_sha256"], code=1)
        projection = f.root / "research" / (run + ".evidence.json.gz")
        assert projection.exists()
        result.write_bytes(saved)
        assert publish(binary, *args, "--apply", plan["review_sha256"])["applied"]
        assert not projection.exists() and result.read_bytes() == saved
        with native_service(f, (*options, "--publication", config)):
            assert request(f.sock, start, submission, 202)["run_id"] == run
            assert not publish(binary, "run", config)["verified"]
            assert not projection.exists()
        with fenced(f) as installation:
            proof = maintenance(binary, "bundle", "audit", installation)
            assert proof["publication"]["verified"] == proof["publication"]["removed"] == 1
            assert proof["checked_research_archives"] == 1
            pin = installation / "research" / (run + ".publication")
            saved = pin.read_bytes()
            pin.write_bytes(b"0" * len(saved))
            refused(binary, "audit", installation)
            pin.write_bytes(saved)
        private = str(f.root).encode()

    stream = root / "portable/v1/research1/results"
    report = publish(binary, "verify", stream)
    assert report["citations"] > 0 and report["relationships"] == 1 and report["originals"] == 3, (
        report
    )
    (marker,) = (stream / "complete").glob("*.json")
    m = json.loads(marker.read_bytes())
    (payload,) = objects(stream, m).values()
    raw = gzip.decompress(payload)
    for key in [
        private,
        b"synthetic-api-secret",
        b"fixture-model-key",
        b"effective_config",
        b"config_path",
    ]:
        assert key not in raw
    portable = json.loads(raw)
    assert portable["delegation"] == evidence and portable["documents"] == harvest["documents"]
    assert portable["seal"]["result_sha256"] == seal
    assert portable["recipe_sha256"] != m["revision"] == study
    assert m["subject"] == run and portable["run_id"] == run
    assert portable["assessments"][0]["coverage"][0]["citations"][0]["quote"] == "A-edit"
    return report


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root:
        print(json.dumps(research(sys.argv[1], Path(root))))
