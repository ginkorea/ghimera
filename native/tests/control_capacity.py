"""Keep admission, pending returns and retirement consistent with one retained research slot."""

import argparse
import contextlib
import json
import os
import signal
import time
from pathlib import Path
from unittest.mock import patch

from control_delegation import (
    alternate,
    approve,
    blocked_page,
    read_items,
    research_fixture,
    returned,
    setup,
)
from control_fixtures import request, wait_until
from control_resilience import totals


@contextlib.contextmanager
def single(binary, *, expires=False):
    with research_fixture(binary, research_jobs=1) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_units=2)
        if expires:
            rule.update(expires_at=int(time.time()) + 8)
        _, catalog["sites"]["port"] = alternate(f, rule)
        file.write_text(json.dumps(catalog))
        yield f, options, catalog, file


def start(f, catalog, file):
    approve(f, file, catalog)
    payload = dict(
        revision=request(f.sock, "profiles/study")["revision"],
        idempotency_key="race",
        delegation=dict(binding="notices"),
    )
    job = request(f.sock, "profiles/study/start", payload, 202)
    return job, payload


def slots(f):
    return request(f.sock, "operations")["research"]


def full(f):
    status = slots(f)
    assert status["available"] == 0 and status["occupied"] == 1
    f.http("POST", "/runs", dict(intent="Any other reports?", languages=["en"]), status=409)


def retire(binary, injected, point):
    with single(injected) as (f, options, catalog, file):
        with patch.dict(os.environ, GHN_FAULT=point), f.running(*options) as proc:
            job, payload = start(f, catalog, file)
            evidence, _ = returned(f, job)
            full(f)
            params = dict(run_id=job["run_id"], apply=True)
            with contextlib.suppress(ConnectionError):
                request(f.sock, "operations/research/retire", params)
            assert proc.wait(timeout=10) == -signal.SIGKILL
        f.binary = binary
        with f.running(*options):
            already = point == "after-retire"
            assert slots(f)["available"] == int(already)
            status = request(f.sock, "operations/research/retire", params)
            assert status["applied"] == (not already)
            assert slots(f)["retired"] == 1 and slots(f)["available"] == 1
            assert request(f.sock, "profiles/study/start", payload, 202) == job
            assert returned(f, job)[0] == evidence
            assert totals(f) == 2 and len(read_items(f.root / "state/missions")) == 2
            assert slots(f)["available"] == 1


def staged(binary, injected, expires):
    with single(injected, expires=expires) as (f, options, catalog, file):
        point = "before-return" if expires else "before-release"
        with patch.dict(os.environ, GHN_FAULT=point), f.running(*options) as proc:
            job, payload = start(f, catalog, file)
            assert proc.wait(timeout=20) == -signal.SIGKILL
        f.binary = binary
        prefix = f.root / "research" / job["run_id"]
        assert prefix.with_suffix(".prepared").exists()
        path = prefix.with_suffix(".request")
        if expires:
            expiry = catalog["delegations"]["notices"]["expires_at"]
            time.sleep(max(0, expiry - time.time() + 0.1))
        else:
            original = path.read_bytes()
            changed = original.replace(b"north", b"North", 1)
            assert changed != original and len(changed) == len(original)
            path.write_bytes(changed)
        with f.running(*options):
            route = "delegations/" + job["run_id"]
            if expires:
                wait_until(
                    lambda: request(f.sock, route), lambda s: s["phase"] == "authorization_refused"
                )
                wait_until(lambda: slots(f), lambda state: state["available"] == 1)
                assert prefix.with_suffix(".refused").exists()
                request(
                    f.sock, "profiles/study/start", dict(payload, idempotency_key="expired"), 409
                )
            else:
                assert slots(f)["awaiting_settlement"] == 1
                assert request(f.sock, route)["phase"] == "accepted"
                full(f)
            assert totals(f) == 2 and not prefix.with_suffix(".output").exists()
            assert not prefix.with_suffix(".json").exists()
        if not expires:
            path.write_bytes(original)
            with f.running(*options):
                assert len(returned(f, job)[0]["records"]) == 2
                assert totals(f) == 2 and slots(f)["awaiting_settlement"] == 0


def pending(binary, action):
    with single(binary) as (f, options, catalog, file):
        page, saved = blocked_page(f)
        with f.running(*options):
            job, payload = start(f, catalog, file)
            route = "delegations/" + job["run_id"]
            mission = dict(id=job["collection_id"])
            wait_until(lambda: request(f.sock, route), lambda s: s.get("unsettled_attempt") == 2)
            try:
                full(f)
                assert slots(f)["pending_returns"] == 1
                if action == "drain":
                    request(f.sock, "operations/drain", {})
                    assert slots(f)["admission"] == "draining"
                else:
                    f.act(mission, action)
            finally:
                with page.open("r+b", buffering=0) as pipe:
                    pipe.write(saved.read_bytes())
            if action == "cancel":
                wait_until(lambda: request(f.sock, route), lambda s: s["phase"] == "cancelled")
                wait_until(lambda: slots(f), lambda state: state["available"] == 1)
                assert not (f.root / "research" / (job["run_id"] + ".output")).exists()
            elif action == "drain":
                # Drain allows acquisition to settle but defers the next admission.
                f.reach(mission, "completed")
                assert request(f.sock, route)["phase"] == "collecting"
                assert slots(f)["pending_returns"] == slots(f)["occupied"] == 1
                assert (
                    totals(f) == 2
                    and not (f.root / "research" / (job["run_id"] + ".output")).exists()
                )
            else:
                f.reach(mission, "paused")
                full(f)
        saved.replace(page)
        with f.running(*options):
            if action == "pause":
                full(f)
                f.act(mission, "resume")
            if action == "drain":
                assert slots(f)["admission"] == "draining"
                assert request(f.sock, route)["phase"] == "collecting"
                full(f)
                request(f.sock, "operations/resume", {})
            if action != "cancel":
                assert len(returned(f, job)[0]["records"]) == 2
                assert len(read_items(f.root / "state/missions")) == 2
            assert request(f.sock, "profiles/study/start", payload, 202) == job
            assert totals(f) == 2


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("injected", type=Path)
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires enabled assertions")
    binary, injected = str(args.binary.resolve()), str(args.injected.resolve())
    for case in args.cases or [
        "before-retire",
        "after-retire",
        "expired",
        "substituted",
        "pause",
        "cancel",
        "drain",
    ]:
        if case.endswith("-retire"):
            retire(binary, injected, case)
        elif case in ("expired", "substituted"):
            staged(binary, injected, case == "expired")
        elif case in ("pause", "cancel", "drain"):
            pending(binary, case)
        else:
            parser.error("unknown capacity scenario")
        print(json.dumps(dict(point=case, slots=1, units=2, duplicate_admissions=0)), flush=True)
