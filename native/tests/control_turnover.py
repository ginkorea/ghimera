"""Qualify automatic admissions after reclaiming both types of retained job."""

import argparse
import contextlib
import hashlib
import json
import sqlite3
import tomllib
from pathlib import Path

from control_artifacts import idle, launch
from control_delegation import read_items, research_fixture, response, setup
from control_fixtures import request, wait_until
from control_resilience import fenced, maintenance

HERE = Path(__file__).parent
SPEC = json.loads((HERE / "fixtures/resilience-triggers.json").read_bytes())


def configure(f, server, base):
    example, file, options = setup(f, server, base)
    catalog = tomllib.loads((HERE.parents[1] / "examples/profiles.toml").read_text())
    del catalog["sites"]["bulletins"]
    source = example["sites"]["direct"]
    catalog["sites"]["port"].update(hosts=source["hosts"], seeds=source["seeds"])
    plans = catalog["profiles"]
    plans["monitor"]["schedule"] = "0 0 29 2 *"
    plans["collect"]["sites"] = ["port"]
    for rule in catalog["triggers"].values():
        rule.update(
            max_active=SPEC["active_per_trigger"],
            max_launches=SPEC["launches_per_approval"],
            cooldown_seconds=SPEC["cooldown_seconds"],
        )
    file.write_text(json.dumps(catalog))
    url = source["seeds"][0]["url"]
    response(f, url, server.page, "text/html")
    page = (
        f.root
        / "bodies"
        / json.loads((f.root / "index.jsonl").read_text().splitlines()[-1])["body"]
    )
    response(f, url.replace("start", "robots.txt"), "User-agent: *\nAllow: /\n", "text/plain")
    return catalog, file, (*options, "--raw-store"), page


def approve(f, file, catalog):
    review = request(f.sock, "profiles")
    for name, rule in catalog["triggers"].items():
        assert review["triggers"][name]["refusal"] == "disabled"
        rule.update(enabled=True, approval=review["triggers"][name]["required_approval"])
    file.write_text(json.dumps(catalog))
    preview = request(f.sock, "catalog/preview", {})
    request(f.sock, "catalog/activate", dict(base=preview["base"], review=preview["review"]))
    return launch(f, "monitor", "observe", run_now=True)


def requests(f):
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        return db.execute("SELECT count(*) FROM requests").fetchone()[0]


def outage(binary):
    with research_fixture(binary) as (f, server, base):
        _, _, options, _ = configure(f, server, base)
        with f.running(*options):
            key = "outage"
            name = hashlib.sha256(("collection:manual:collect:" + key).encode()).hexdigest()[:32]
            destination = f.root / "state/missions" / name
            destination.mkdir(parents=True, mode=0o700)
            blocked = destination / "evidence"
            blocked.write_text("unavailable")
            job = launch(f, "collect", key)
            assert job["id"] == name
            f.reach(job, "completed")
            metrics = request(f.sock, "metrics")
            assert metrics["outbox"]["items"] == SPEC["pending_private_records"], metrics
            assert (
                f.act(job, "forget", status=SPEC["forget_pending_status"])["error"]
                == "delivery_pending"
            )
        before = requests(f)
        assert before > 0
        blocked.unlink()
        with f.running(*options):
            run = f.act(job, "retry_delivery")
            idle(f, job)
            receipt = request(f.sock, f"collections/{name}/runs/{run['id']}")["receipt"]
            assert receipt["feed"]["written"] == SPEC["pending_private_records"]
            assert request(f.sock, "metrics")["outbox"]["items"] == 0
            assert len(read_items(destination)) == SPEC["pending_private_records"]
            assert f.act(job, "forget")["state"] == "forgotten"
            assert launch(f, "collect", key)["id"] == name
            f.http("GET", f"/v1/collections/{name}", status=404)
        retried = requests(f) - before
        assert retried == SPEC["retry_delivery_source_requests"]
        print(
            json.dumps(
                dict(
                    pending_protected=True,
                    delivered=len(read_items(destination)),
                    retry_requests=retried,
                )
            ),
            flush=True,
        )


def turnover(binary, previous):
    with research_fixture(previous or binary, research_jobs=SPEC["retained_research_slots"]) as (
        f,
        server,
        base,
    ):
        catalog, file, options, page = configure(f, server, base)
        with f.running(*options):
            watch = approve(f, file, catalog)
            assert idle(f, watch)["run_count"] == 1
        events = {}
        jobs = set()
        for n, change in enumerate(SPEC["changes"], 1):
            with f.running(*options, kill=n == 1):
                marker = f"Update {n}."
                server.page = (
                    f"<article><h1>Harbour</h1><p>The port is open. {marker}</p></article>"
                )
                page.write_text(server.page)
                run = f.act(watch, "run_now", key=f"edition-{n}")
                assert idle(f, watch)["run_count"] == n + 1
                assert f.act(watch, "run_now", key=f"edition-{n}") == run
                issued = wait_until(
                    lambda: request(f.sock, "events")["items"],
                    lambda rows, n=n: (
                        len(rows) == n * 2 and all(x["state"] != "pending" for x in rows)
                    ),
                )
                new = [row for row in issued if row["id"] not in events]
                assert {row["target"] for row in new} == set(SPEC["triggers"])
                assert len({row["observation"] for row in new}) == 1
                assert all(events[row["id"]] == row for row in issued if row["id"] in events)
                for event in new:
                    target = event["target"]
                    assert event["version"] == change["version"]
                    assert event["authorization"] == catalog["triggers"][target]["approval"]
                    assert event["state"] == change["decision"], (
                        target,
                        n,
                        event["state"],
                        event["refusal"],
                    )
                    events[event["id"]] = event
                    if event["state"] == "refused":
                        assert "job_id" not in event and event["refusal"] == change["reason"]
                        continue
                    job = event["job_id"]
                    assert (
                        job not in jobs
                        and request(f.sock, "profile-runs/" + job)["id"] == event["id"]
                    )
                    jobs.add(job)
                    if target == "collect":
                        f.reach({"id": job}, "completed")
                        (row,) = read_items(f.root / "state/missions" / job)
                        assert marker in row["text"]
                        assert (
                            f.act({"id": job}, "forget", key=f"release-{n}")["state"] == "forgotten"
                        )
                    else:
                        wait_until(
                            lambda job=job: f.http("GET", "/runs/" + job),
                            lambda j: j["phase"] == "completed",
                            timeout=40,
                        )
                        result = json.loads(
                            (f.root / "research" / (job + ".output/result.json")).read_bytes()
                        )
                        (doc,) = result["harvest"]["documents"]
                        assert marker in json.dumps(doc)
                        study = job
            f.binary = binary
            with f.running(*options):
                if change["decision"] == "launched":
                    assert request(
                        f.sock, "operations/research/retire", dict(run_id=study, apply=True)
                    )["applied"]
                assert (
                    request(f.sock, "operations")["research"]["available"]
                    == SPEC["retained_research_slots"]
                )
        assert len(events) == SPEC["trigger_events"]
        assert len({row["observation"] for row in events.values()}) == SPEC["observations"]
        assert len(jobs) == len(SPEC["triggers"]) * SPEC["launches_per_approval"]
        assert len(read_items(f.root / "state/missions")) == SPEC["mission_records"]
        assert sorted(row["version"] for row in read_items(f.root / "out")) == list(
            range(1, SPEC["watch_versions"] + 1)
        )
        server.shutdown()
        with fenced(f) as root:
            checked = maintenance(binary, "bundle", "audit", root)
            assert checked["checked_research_archives"] == SPEC["research_archives"]
            assert checked["pending_events"] == checked["pending_deliveries"] == 0
        print(
            json.dumps(
                dict(
                    upgraded=bool(previous),
                    trigger_events=len(events),
                    jobs=len(jobs),
                    archives=checked["checked_research_archives"],
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("previous", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    cli = str(args.binary.resolve())
    outage(cli)
    turnover(cli, None)
    turnover(cli, str(args.previous.resolve()))
