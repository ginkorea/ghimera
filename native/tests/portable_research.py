"""Prove native publication of delegated records and exact research citations."""

import contextlib
import gzip
import json
import os
import subprocess
import sys
import tempfile
import threading
import tomllib
from base64 import urlsafe_b64decode
from copy import deepcopy
from pathlib import Path
from unittest.mock import patch

from control_delegation import api_pages, approve, returned, setup
from control_fixtures import request, wait_until
from control_resilience import fenced, maintenance, refused
from portable_trial import digest, grant, objects, policy, write_policy
from test_service_command import TOKEN, research_fixture, toml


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
        assert health.get("schema") == "ghimera.collection-health/1", health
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


def verify_substitution(binary, stream, manifest, evidence, mutate, expected):
    """Refresh every public checksum after tampering. The semantic check must still fail."""

    def wire(value):
        return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()

    copy = deepcopy(evidence)
    mutate(copy)
    del copy["sha256"]
    copy["sha256"] = digest(wire(copy))
    expanded = wire(copy)
    damaged = gzip.compress(expanded)
    sha = digest(damaged)
    key = f"objects/{sha[:2]}/{sha}"
    (stream / key).parent.mkdir(exist_ok=True)
    (stream / key).write_bytes(damaged)
    header = deepcopy(manifest)
    header["objects"][0].update(
        bytes=len(damaged),
        sha256=sha,
        key=key,
        original_bytes=len(expanded),
        original_sha256=digest(expanded),
    )
    del header["delivery_id"], header["sequence"]
    header.update(sequence=1, delivery_id=digest(wire(header)))
    (marker,) = (stream / "complete").glob("*.json")
    known = marker.read_bytes()
    try:
        marker.write_bytes(wire(header) + b"\n")
        failure = publish(binary, "verify", stream, code=1)
        assert failure["reason"] == expected, failure
    finally:
        marker.write_bytes(known)
        (stream / key).unlink()


def direct(binary, root, *, archive=None):
    """Return a research result without delegated acquisition to an independent reader."""
    with research_fixture(binary) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        server.assess = assess
        del catalog["delegations"]
        catalog["profiles"] = {"study": catalog["profiles"]["study"]}
        catalog["sites"] = {"direct": catalog["sites"]["direct"]}
        file.write_text(json.dumps(catalog))
        with native_service(f, options):
            profile = request(f.sock, "profiles/study")
        route = grant(
            dict(mode="research", source="research", revision=profile["publication_revision"]),
            "results",
            protected_data=True,
        )
        config = f.root / "publication.json"
        data = policy(
            f.root,
            "research2",
            [dict(id="results", directory=str(root))],
            [route],
            research=str(f.root / "research"),
        )
        write_policy(config, data)
        review = publish(binary, "prepare", config)
        publish(binary, "approve", config, review["review_sha256"])
        with native_service(f, (*options, "--publication", config)):
            study = request(
                f.sock,
                "profiles/study/start",
                dict(revision=profile["revision"], idempotency_key="one"),
                202,
            )
            wait_until(
                lambda: f.http("GET", "/runs/" + study["run_id"]),
                lambda r: r["phase"] == "completed",
                timeout=35,
            )
            assert publish(binary, "run", config)["verified"] == 1
        server.shutdown()
        if archive:
            archive(config)
        original = server.page.encode()
    stream = root / "portable/v1/research2/results"
    report = publish(binary, "verify", stream)
    assert report["citations"] > 0 and report["originals"] == 1
    (marker,) = (stream / "complete").glob("*.json")
    m = json.loads(marker.read_bytes())
    (payload,) = objects(stream, m).values()
    raw = gzip.decompress(payload)
    assert b"approved_addresses" not in raw and b"service.settings" not in raw
    parcel = json.loads(raw)
    (doc,) = parcel["documents"]
    assert urlsafe_b64decode(doc["raw"]) == original and doc["sha256"] == digest(original)
    verify_substitution(
        binary,
        stream,
        m,
        parcel,
        lambda v: v["documents"][0].update(raw="YQ=="),
        "invalid_publication",
    )
    return report


def research(binary, root, *, archive=None):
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
        if archive:
            archive(config)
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
    for change, reason in (
        (lambda value: value.update(endpoint="internal"), "research_fields"),
        (lambda value: value["questions"].append(value["questions"][0]), "duplicate_question"),
        (
            lambda value: value["assessments"][0]["coverage"][0].update(question_id="unknown"),
            "coverage_mismatch",
        ),
        (lambda value: value["assessments"][0]["coverage"].clear(), "coverage_mismatch"),
        (lambda value: value["assessments"][0].update(round=0), "assessment_order"),
        (
            lambda value: value["assessments"][0]["coverage"][0]["citations"][0].update(
                quote="B-edit"
            ),
            "unverified_citation",
        ),
    ):
        verify_substitution(binary, stream, m, portable, change, reason)
    assert publish(binary, "verify", stream) == report
    return report


def capacity(binary, scoped):
    with research_fixture(binary) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        recipe_path = f.root / "research.recipe"
        config = tomllib.loads(recipe_path.read_text())
        for role in ("planner", "analyst", "reviewer", "judge"):
            config["models"][role]["timeout_seconds"] = 15.0
        recipe_path.write_text("".join(f"{k} = {toml(v)}\n" for k, v in config.items()))
        del catalog["delegations"]
        catalog["profiles"] = {"study": catalog["profiles"]["study"]}
        catalog["sites"] = {"direct": catalog["sites"]["direct"]}
        file.write_text(json.dumps(catalog))
        settings = f.root / "service.settings"
        settings.write_text(
            settings.read_text().replace("[resources]", "[resources]\nmax_per_host=1")
        )
        decisions = f.root / "decisions.toml"
        decisions.write_text(
            decisions.read_text().replace(
                'hosts = ["one.test"', 'hosts = ["localhost.localdomain", "one.test"'
            )
        )
        for name in ("one", "two"):
            recipe = (
                (f.root / (name + ".toml"))
                .read_text()
                .replace("render_html = true", "render_html = false")
            )
            if name == "one":
                recipe = recipe.replace(
                    'hosts = ["one.test"]', 'hosts = ["one.test", "localhost.localdomain"]'
                )
            (file.parent.parent / (name + ".toml")).write_text(recipe)
        with native_service(f, options):
            server.hold = threading.Event()
            try:
                if scoped:
                    plan = request(f.sock, "profiles/study")
                    study = request(
                        f.sock,
                        "profiles/study/start",
                        dict(revision=plan["revision"], idempotency_key="one"),
                        202,
                    )
                else:
                    study = f.http(
                        "POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202
                    )
                assert server.waiting.wait(8)
                shared = f.mission("one")
                disjoint = f.mission("two")
                assert (
                    request(f.sock, "operations/" + shared["id"])["waiting_for"] == "host_capacity"
                )
                if scoped:
                    wait_until(
                        lambda: request(f.sock, "collections/" + disjoint["id"]),
                        lambda j: j["state"] == "completed",
                        timeout=4,
                    )
                    assert (
                        request(f.sock, "operations/" + shared["id"])["waiting_for"]
                        == "host_capacity"
                    )
                else:
                    assert (
                        request(f.sock, "operations/" + disjoint["id"])["waiting_for"]
                        == "host_capacity"
                    )
            finally:
                server.hold.set()
                server.hold = None
            for job in (shared, disjoint):
                f.reach(job, "completed")
            wait_until(
                lambda: f.http("GET", "/runs/" + study["run_id"]),
                lambda r: r["phase"] == "completed",
                timeout=30,
            )
        server.shutdown()


if __name__ == "__main__":
    for scoped in (False, True):
        capacity(sys.argv[1], scoped)
    with tempfile.TemporaryDirectory() as root:
        print(json.dumps(direct(sys.argv[1], Path(root))))
        print(json.dumps(research(sys.argv[1], Path(root))))
