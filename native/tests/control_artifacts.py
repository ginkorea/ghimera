"""Exercise the native controllers, existing deliveries and sealed research records."""

import json
import os
import sqlite3
import subprocess
import sys

from artifact_samples import CAPTURE, OLD, ROOT, URL, packed, samples, sha, warc
from control_delegation import approve, read_items, research_fixture, returned, setup
from control_fixtures import request, wait_until

EXPECTED = json.loads((ROOT / "inventory.json").read_text())
ORIGIN = "https://example.org/"


def publish(f, name, body, kind="application/octet-stream", status=200, origin=ORIGIN, **headers):
    path = f.root / "bodies" / name
    path.write_bytes(body)
    with (f.root / "index.jsonl").open("a") as stream:
        print(
            json.dumps(
                dict(
                    url=origin + name,
                    status=status,
                    body=name,
                    headers={"content-type": kind, **headers},
                )
            ),
            file=stream,
        )
    return path


def site(name, kind, **more):
    policy = dict(
        format=kind, retain_original=True, deliver_original=True, research_original=True, **more
    )
    return dict(
        hosts=["example.org"],
        max_pages_per_run=12,
        max_items_per_run=32,
        seeds=[dict(kind="artifact", url=ORIGIN + name, artifact=policy)],
    )


def configure(f, server, base, source):
    catalog, file, options = setup(f, server, base)
    catalog["sites"]["port"] = source
    rule = catalog["delegations"]["notices"]
    rule.update(
        max_units=12,
        max_requests=12,
        max_bytes=1048576,
        max_records=32,
        clock="observed",
        **{"from": 1577836800, "until": 1893456000},
    )
    catalog["profiles"]["study"]["limits"]["max_pages_per_round"] = 13
    recipe = f.root / "research.recipe"
    recipe.write_text(
        recipe.read_text().replace("max_pages_per_round = 4", "max_pages_per_round = 13")
    )
    return catalog, file, (*options, "--raw-store")


def launch(f, profile, key, **options):
    rev = request(f.sock, "profiles/" + profile)["revision"]
    return request(
        f.sock,
        "profiles/" + profile + "/start",
        dict(revision=rev, idempotency_key=key, **options),
        202,
    )


def idle(f, watch):
    return wait_until(
        lambda: request(f.sock, "collections/" + watch["id"]), lambda w: "active_run" not in w
    )


def replay(f, run):
    folder = f.root / "research" / (run + ".output")
    subprocess.run(
        [
            f.binary,
            "research",
            "--bindings",
            str(f.root / "names.json"),
            "--check",
            str(folder),
            "--with-records",
        ],
        check=True,
    )
    return json.loads((folder / "result.json").read_text())


def live_page(title):
    return (
        f"<article><h1>{title}</h1><p>The shipping bureau issued a "
        "detailed update about the harbour.</p></article>"
    ).encode()


def history(binary, control=False):
    with research_fixture(binary) as (f, server, base):
        source = site("index.cdx", "cdx", target=URL, members=["history.warc.gz"])
        catalog, file, options = configure(f, server, base, source)
        catalog["sites"]["live"] = dict(
            hosts=["example.org"],
            seeds=[dict(kind="item", url=URL)],
            extraction=dict(title=["h1"], body=["article"]),
        )
        catalog["profiles"]["monitor"]["sites"] = ["live"]
        catalog["profiles"]["backfill"] = dict(catalog["profiles"]["monitor"], sites=["port"])
        catalog["delegations"]["notices"].update(clock="captured", **{"until": 1609459200})
        file.write_text(json.dumps(catalog))
        first, second = EXPECTED["historical"]["live"]
        live = publish(f, "port", live_page(first), "text/html", etag='"first"')
        data = samples()
        index = publish(f, "index.cdx", data["index.cdx"], "text/plain")
        member = packed(warc())
        part = publish(
            f,
            "history.warc.gz",
            member,
            "application/gzip",
            206,
            **{"content-range": f"bytes 0-{len(member) - 1}/{len(data['history.warc.gz'])}"},
        )

        def assess(prompt):
            return dict(
                citations=[
                    w["citation"]
                    for w in prompt["evidence"]["windows"]
                    if w["citation"]["quote"] == OLD
                ],
                reason="The historic record gives only part of the answer",
            )

        server.assess = assess
        with f.running(*options) as proc:
            approve(f, file, catalog)
            watch = launch(f, "monitor", "current", run_now=True)
            idle(f, watch)
            assert len(read_items(f.root / "out")) == 1, request(
                f.sock, "collections/" + watch["id"] + "/runs"
            )
            if not control:
                back = launch(f, "backfill", "previous", run_now=True)
                idle(f, back)
                f.act(back, "run_now", 202, key="again")
                idle(f, back)
                rows = read_items(f.root / "out")
                assert len(rows) == 2, request(f.sock, "collections/" + back["id"] + "/runs")
                part.unlink()
                os.mkfifo(part, 0o600)
                job = launch(f, "collect", "bounded")

                # Wait until the archive reader has actually opened the second response.
                def blocked():
                    try:
                        return os.open(part, os.O_WRONLY | os.O_NONBLOCK)
                    except OSError:
                        return None

                fd = wait_until(blocked, lambda x: x is not None)
                proc.kill()
                proc.wait(timeout=5)
                os.close(fd)
                part.unlink()
                part.write_bytes(member)
        with f.running(*options):
            if not control:
                f.reach(job, "completed")
                bounded = read_items(f.root / "state/missions" / job["id"])
                assert len(bounded) == 1 and bounded[0]["text"] == OLD
                study = launch(f, "study", "archive", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert len(evidence["records"]) == 1, evidence["omissions"]
                row = evidence["records"][0]
                meta = row["item"]["provider_record"]["artifact"]
                assert meta["payload_sha256"] == EXPECTED["historical"]["payload_sha256"]
                assert meta["captured_at"] == CAPTURE and row["item"]["text"] == OLD
                assert meta["source_sha256"] == sha(member) and meta["index_sha256"] == sha(
                    index.read_bytes()
                )
            live.write_bytes(live_page(second))
            f.act(watch, "run_now", key="new")
            idle(f, watch)
            rows = [r for r in read_items(f.root / "out") if r["watch"]["watch_id"] == "monitor"]
            versions = sorted((r["version"], r["title"], r["watch"]["body_sha256"]) for r in rows)
            assert [v[1] for v in versions] == [first, second], versions
        with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
            validators = db.execute(
                "SELECT item_key, item_id, url, etag, last_modified, content_sha256, version "
                "FROM items WHERE watch_id='monitor'"
            ).fetchall()
            assert len(validators) == 1 and validators[0][-1] == 2, validators
        if not control:
            index.unlink()
            part.unlink()
            result = replay(f, study["run_id"])
            citations = result["rounds"][0]["assessment"]["coverage"][0]["citations"]
            assert any(
                c["document_sha256"] == row["citation_sha256"] and c["quote"] == OLD
                for c in citations
            ), citations
        return versions, validators


if __name__ == "__main__":
    assert history(sys.argv[1]) == history(sys.argv[1], True)
    print("Verified archive recovery, research citation and live control")
