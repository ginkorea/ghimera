"""Cross the real service boundary with the frozen synthetic protocol inventory."""

import concurrent.futures
import gzip
import json
import os
import sqlite3
import subprocess
import sys
import tomllib
from pathlib import Path
from unittest.mock import patch

from control_fixtures import request, wait_until
from test_service_command import research_fixture

HERE = Path(__file__).parent
INVENTORY = json.loads((HERE / "fixtures/delegation.json").read_text())


def setup(f, server, base):
    folder = f.root / "recipes/profiles"
    folder.mkdir(parents=True)
    file = folder / "catalog.json"
    source = HERE.parents[1] / "examples/delegation.toml"
    catalog = tomllib.loads(source.read_text())
    server.page = "<article><h1>Harbour</h1><p>The eastern port is open this morning.</p></article>"
    address = base.split("//")[1]
    base = base.replace("127.0.0.1", "localhost.localdomain")
    catalog["sites"]["direct"].update(
        hosts=["localhost.localdomain"], seeds=[{"kind": "item", "url": base + "/start"}]
    )
    for plan in catalog["profiles"].values():
        plan["enabled"] = True
    catalog["profiles"]["study"]["limits"].update(
        max_questions=2, max_queries_per_round=2, max_pages_per_round=3
    )
    options = (
        "--specs",
        str(folder.parent),
        "--allow-sources",
        "outlet_fetch,web_news",
        "--test-server",
        address,
        "--test-server",
        f"[::1]:{server.server_port}",
    )
    with (f.root / "decisions.toml").open("a") as decisions:
        decisions.write(
            '[[decision]]\nid="direct"\nsources=["web_news"]\nhosts=["localhost.localdomain"]\ndecision="collect"\nrobots="obey"\n'
        )
        decisions.write(
            '[[decision]]\nid="metered"\nsources=["web_news"]\nhosts=["example.org"]\ndecision="collect"\nrobots="api_terms"\n'
        )
    return catalog, file, options


def response(f, url, body, kind="application/json"):
    index = f.root / "index.jsonl"
    name = str(index.stat().st_size)
    (f.root / "bodies" / name).write_text(body)
    with index.open("a") as responses:
        print(
            json.dumps(
                {"url": url, "status": 200, "body": name, "headers": {"content-type": kind}}
            ),
            file=responses,
        )


def api_pages(f):
    frozen = INVENTORY["api"]

    def row(key):
        return dict(id=key.split("-")[0], title=key, date=frozen["publication"][key])

    endpoint = "https://example.org/notices"
    first = [row(key) for key in ("before", "A", "B")]
    first[1]["replies"] = [row("A1")]
    second = [row(key) for key in frozen["pages"][1]]
    response(f, endpoint, json.dumps(dict(results=first, next=endpoint + "?after=second")))
    response(f, endpoint + "?after=second", json.dumps(dict(results=second)))


def approve(f, file, catalog):
    review = request(f.sock, "profiles")
    for name, binding in catalog["delegations"].items():
        binding.update(enabled=True, approval=review["delegations"][name]["required_approval"])
    file.write_text(json.dumps(catalog))
    preview = request(f.sock, "catalog/preview", {})
    request(f.sock, "catalog/activate", {"base": preview["base"], "review": preview["review"]})


def returned(f, job):
    route = "delegations/" + job["run_id"]
    result = wait_until(
        lambda: request(f.sock, route), lambda r: r["phase"] != "collecting", timeout=40
    )
    if result["phase"] != "accepted":
        print(
            json.dumps(request(f.sock, "collections/" + job["collection_id"] + "/runs"))[:4800],
            flush=True,
        )
    assert result["phase"] == "accepted", result
    research = job["run_id"]
    study = wait_until(
        lambda: f.http("GET", "/runs/" + research),
        lambda r: r["phase"] in ("completed", "failed", "held"),
        timeout=45,
    )
    assert study["phase"] == "completed", (
        study,
        (f.root / "research" / (research + ".log")).read_text(),
    )
    result_file = f.root / "research" / (research + ".output/result.json")
    harvest = json.loads(result_file.read_text())["harvest"]
    evidence = harvest["delegation"]
    assert result["return"]["sha256"] == evidence["sha256"] == harvest["goal"]["delegation_sha256"]
    delivered = [
        json.loads(line)
        for path in (f.root / "state/missions" / job["collection_id"]).rglob("*.items.jsonl.gz")
        for line in gzip.decompress(path.read_bytes()).splitlines()
    ]
    assert len(delivered) == len(evidence["records"])
    for item in delivered:
        key = item["provider_record"]["raw"].pop("key")
        assert (f.root / "state/missions" / job["collection_id"] / key).exists()
        assert any(row["item"] == item for row in evidence["records"])
    check = [f.binary, "research", "--bindings", str(f.root / "names.json"), "--check"]
    subprocess.run([*check, str(result_file.parent), "--with-records"], check=True)
    tampered = f.root / "invalid.json"
    altered = json.loads(result_file.read_text())
    altered["harvest"]["delegation"]["records"][0]["item"]["title"] = "tampered"
    tampered.write_text(json.dumps(altered))
    assert subprocess.run([*check, str(tampered)], capture_output=True).returncode != 0
    return evidence, harvest


def metered(binary, *, interrupt=False):
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_TEST_API_KEY="synthetic-api-secret"),
    ):
        catalog, file, options = setup(f, server, base)
        api_pages(f)
        if interrupt:
            catalog["profiles"]["study"]["limits"]["max_pages_per_round"] = 4
            catalog["delegations"]["notices"].update(max_requests=3, max_units=6)
            # Block inside the second provider attempt, after its durable reservation.
            path = (
                f.root
                / "bodies"
                / json.loads((f.root / "index.jsonl").read_text().splitlines()[-1])["body"]
            )
            saved = path.with_suffix(".saved")
            path.rename(saved)
            os.mkfifo(path, 0o600)

        def assess(prompt):
            cited = [
                w["citation"]
                for w in prompt["evidence"]["windows"]
                if w["citation"]["quote"] == "A-edit"
            ]
            return {
                "citations": cited,
                "reason": "The corrected notice gives only part of the answer",
            }

        server.assess = assess
        file.write_text(json.dumps(catalog))
        with f.running(*options) as proc:
            start = "profiles/study/start"
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="start",
                delegation=dict(binding="notices"),
            )
            request(f.sock, start, payload, 409)
            approve(f, file, catalog)
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                jobs = list(pool.map(lambda _: request(f.sock, start, payload, 202), range(4)))
            assert jobs.count(jobs[0]) == 4
            request(
                f.sock, start, dict(payload, delegation=dict(binding="notices", max_units=2)), 409
            )
            if interrupt:
                route = "delegations/" + jobs[0]["run_id"]
                status = wait_until(
                    lambda: request(f.sock, route), lambda r: r.get("unsettled_attempt") == 2
                )
                assert status["usage"]["records"] == 3
                request(f.sock, start, dict(payload, idempotency_key="capacity"), 409)
                proc.kill()
                proc.wait(timeout=5)
                saved.replace(path)
            else:
                returned(f, jobs[0])
        with f.running(*options):
            assert request(f.sock, start, payload, 202) == jobs[0]
            if interrupt:
                held = wait_until(
                    lambda: request(f.sock, route),
                    lambda r: r.get("hold") == "provider_outcome_unknown",
                )
                decision = dict(
                    request_sha256=held["request_sha256"], attempt=2, action="retain_charge"
                )
                request(f.sock, route + "/reconcile", dict(decision, attempt=1), 409)
                request(f.sock, route + "/reconcile", decision)
                request(f.sock, route + "/reconcile", decision, 409)
            evidence, harvest = returned(f, jobs[0])
            records = [row["item"] for row in evidence["records"]]
            (edited,) = [row for row in evidence["records"] if row["item"]["version"] == 2]
            result = json.loads(
                (f.root / "research" / (jobs[0]["run_id"] + ".output/result.json")).read_text()
            )
            (citation,) = result["rounds"][0]["assessment"]["coverage"][0]["citations"]
            assert (
                citation["document_sha256"] == edited["citation_sha256"]
                and citation["quote"] == "A-edit"
            )
            with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                charges = db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                ).fetchall()
                assert [int(v) for (v,) in charges] == [6 if interrupt else 4], charges
            assert sorted(f"{r['title'].split('-')[0]}:{r['version']}" for r in records) == sorted(
                INVENTORY["api"]["versions"]
            )
            (child,) = [r for r in records if r["title"] == "A1"]
            assert child["thread"]["parent_id"] == "A"
            assert (
                evidence["usage"]["requests"] == 2 + interrupt
                and evidence["usage"]["units"] == 4 + 2 * interrupt
            )
            assert "synthetic-api-secret" not in json.dumps(evidence)
            assert evidence["status"] == "exhausted"


if __name__ == "__main__":
    metered(sys.argv[1])
    metered(sys.argv[1], interrupt=True)
