"""Kill the service at handoff and verify sealed evidence through recovery."""

import gzip
import json
import os
import signal
from pathlib import Path
from unittest.mock import patch

from artifact_samples import sha
from control_resilience import maintenance
from test_service_command import Models, research_fixture, wait_until

TRIAL = json.loads((Path(__file__).parent / "fixtures/portable-processing.json").read_bytes())


def inventory(f, run):
    files = [f.root / "runs", f.root / "research" / (run + ".output")]
    return {
        p.relative_to(f.root): sha(p.read_bytes())
        for root in files
        for p in root.rglob("*")
        if p.is_file()
    }


def handoff(binary, injected, point):
    calls = []

    class Count(Models):
        def do_POST(self):
            calls.append(self.path)
            super().do_POST()

        def do_GET(self):
            calls.append(self.path)
            super().do_GET()

    expected = TRIAL["expected"]
    edge, boundary = point.split("-")
    assert boundary == "handoff"
    with (
        research_fixture(injected) as (f, server, _),
        patch.dict(os.environ, GHIMERA_JOURNAL_STORAGE="gzip", GHIMERA_RESULT_STORAGE="gzip"),
    ):
        server.RequestHandlerClass = Count
        with patch.dict(os.environ, GHN_FAULT=point), f.running() as proc:
            run = f.http("POST", "/runs", {"intent": "What happened?"}, status=202)["run_id"]
            assert proc.wait(timeout=45) == -signal.SIGKILL
        path = f.root / "research"
        job = json.loads((path / (run + ".json")).read_bytes())
        assert (job["phase"] == "handoff_pending") == (edge == "after")
        assert job["handoff_attempts"] == int(edge == "after")
        assert bool(job.get("archive")) == (edge == "after")
        payload = gzip.decompress((path / (run + ".output") / "result.json.gz").read_bytes())
        held = inventory(f, run)
        count = len(calls)
        assert count and held
        f.binary = binary
        with f.running():
            done = wait_until(
                lambda: f.http("GET", "/runs/" + run),
                lambda r: r["phase"] in {"completed", "failed", "held"},
                timeout=45,
            )
            assert done["phase"] == "completed", (done["phase"], done.get("failure"))
            assert done["handoff_attempts"] == expected["handoff_attempts"][edge]
            assert done["archive"]["run_id"] == run
            assert done["archive"]["result_sha256"] == sha(payload)
            if edge == "after":
                assert done["archive"] == job["archive"]
            params = dict(run_id=run, apply=True)
            assert f.http("POST", "/v1/operations/research/retire", params)["applied"]
            assert not f.http("POST", "/v1/operations/research/retire", params)["applied"]
        assert len(calls) - count == expected["new_provider_calls"]
        assert (
            len(set(held.items()) ^ set(inventory(f, run).items()))
            == expected["changed_sealed_files"]
        )
        assert len(list(path.glob("*.retired"))) == expected["publication_count"]
        maintenance(binary, "audit", f.root / "state")
