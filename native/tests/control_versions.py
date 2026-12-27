"""Verify the versions and coordinates that survive replacement of an interrupted input."""

import argparse
import contextlib
import gzip
import json
import os
import signal
import sqlite3
from collections import Counter
from pathlib import Path
from unittest.mock import patch

from artifact_samples import packed, sha, warc
from control_artifacts import configure, idle, launch, publish, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request, wait_until
from control_resilience import maintenance
from resilience_samples import identity

EXPECTED = json.loads((Path(__file__).parent / "fixtures/resilience-rollover.json").read_bytes())


def raw(folder, item, read):
    key = item["provider_record"]["raw"]["key"]
    if key not in read:
        read[key] = sha(gzip.decompress((folder / key).read_bytes()))
    digest = read[key]
    assert (
        digest
        == item["watch"]["body_sha256"]
        == item["provider_record"]["artifact"]["source_sha256"]
    )
    return digest


def block(binary, injected, point):
    spec = EXPECTED["import"]
    expected = spec[point]
    rows = spec["rows"]

    def source(name):
        data = packed(
            b"".join(
                json.dumps({"id": str(i), "value": f"{name} {i}"}).encode() + b"\n"
                for i in range(rows)
            )
        )
        assert sha(data) == spec["sha256"][name]
        return data

    with research_fixture(injected) as (f, server, base):
        settings = {}
        if point == "replaced_pinned":
            settings.update(first_line=1, last_line=rows, source_sha256=spec["sha256"]["Port"])
        name = "ports.gz"
        definition = site(name, "jsonl", max_objects=rows, **settings)
        definition["max_items_per_run"] = rows
        catalog, file, options = configure(f, server, base, definition)
        del catalog["delegations"]
        file.write_text(json.dumps(catalog))
        path = publish(f, name, source("Port"))
        first = point == "before_commit"
        with (
            patch.dict(os.environ, GHN_FAULT="before-import" if first else "after-import"),
            f.running(*options) as proc,
        ):
            job = launch(f, "collect", "dataset")
            assert proc.wait(timeout=15) == -signal.SIGKILL
        state = f.root / "state"
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
            count = db.execute("SELECT count(*) FROM items").fetchone()[0]
            assert count == (0 if first else spec["commit"])
            query = "WHERE kind LIKE 'artifact-import:%' AND id='cursor'"
            saved = db.execute("SELECT value FROM native_control " + query).fetchone()
            assert (saved is None) == first
            if saved:
                cursor = json.loads(saved[0])
                assert cursor["count"] == count
                assert cursor["source"] == spec["sha256"]["Port"]
                if point == "damaged_checkpoint":
                    cursor["checksum"] = "0" * 64
                    db.execute("UPDATE native_control SET value=? " + query, (json.dumps(cursor),))
                    db.commit()
        if point.startswith("replaced"):
            path.write_bytes(source("Pier"))
        f.binary = binary
        with f.running(*options):
            f.reach(job, "completed")
            assert launch(f, "collect", "dataset")["id"] == job["id"]
            route = f"collections/{job['id']}/runs/0000000000000001"
            receipt = request(f.sock, route)["receipt"]
            if "reason" in expected:
                assert expected["reason"] in str(receipt), (point, receipt.get("refusals"))
        folder = state / "missions" / job["id"]
        records = read_items(folder)
        observed, seen, objects = Counter(), set(), {}
        for item in records:
            key = int(item["provider_record"]["artifact"]["key"])
            assert item["title"] == f"file#{key + 1}"
            assert item["provider_record"]["artifact"]["row"] == key + 1
            entry = json.loads(item["text"])
            name, number = entry["value"].split()
            assert entry["id"] == number == str(key)
            assert 0 <= key < expected[name]
            assert raw(folder, item, objects) == spec["sha256"][name]
            version = 2 if name == "Pier" and key < spec["commit"] else 1
            assert item["version"] == version
            assert (key, version) not in seen
            seen.add((key, version))
            observed[name] += 1
        assert observed["Port"] == expected["Port"] and observed["Pier"] == expected["Pier"], (
            observed,
            expected,
        )
        assert sum(version == 2 for _, version in seen) == expected["version_2"]
        assert maintenance(binary, "audit", state)["pending_deliveries"] == 0
        print(
            json.dumps(dict(point=point, committed=count, records=len(records), versions=observed)),
            flush=True,
        )


def archive(binary, kind):
    spec = EXPECTED["indexes"]
    url = spec["target"]
    with research_fixture(binary) as (f, server, base):
        lines, digests, paths = {}, {}, {}
        for key, body in spec["payloads"].items():
            index = int(key)
            member = packed(warc(index, body, revisit=spec["revisit"].get(key, 0)))
            digests[index] = sha(member)
            part = f"part-{index}.gz"
            paths[index] = publish(
                f,
                part,
                member,
                "application/gzip",
                206,
                **{"content-range": f"bytes 0-{len(member) - 1}/{len(member)}"},
            )
            prefix = f"org,example)/port 202001020304{4 + index:02d} "
            check = "sha256:" + sha(body.encode())
            suffix = (
                f"{url} {check} {len(member)} 0 {part}"
                if kind == "cdx"
                else json.dumps(
                    dict(url=url, filename=part, digest=check, offset=0, length=len(member))
                )
            )
            lines[index] = prefix + suffix

        def source(order):
            header = " CDX N b a k S V g\n" if kind == "cdx" else ""
            return (header + "".join(lines[i] + "\n" for i in spec[order])).encode()

        def verify(records, prior):
            assert len(records) == spec["expected_complete_occurrences"]
            assert len({r["item_id"] for r in records}) == len(records)
            assert len({r["text"] for r in records}) == spec["expected_unique_payloads"]
            for item in records:
                data = item["provider_record"]["artifact"]
                index = next(i for i in lines if identity(i) == data["record_id"])
                edition = "initial" if prior and index in spec["initial"] else "revised"
                assert item["title"] == identity(index) and item["version"] == 1
                assert (
                    data["index_sha256"] == sha(source(edition))
                    and data["index_entry"] == lines[index]
                )
                assert data["source_sha256"] == digests[index] and data["offset"] == 0
                assert item["text"] == spec["payloads"][str(index)]
                if index == 2:
                    assert (
                        data["refers_to"] == identity(1) and data["ref_source_sha256"] == digests[1]
                    )

        index = publish(f, f"index.{kind}", source("initial"), "text/plain")
        definition = site(index.name, kind, target=url, members=[p.name for p in paths.values()])
        catalog, file, options = configure(f, server, base, definition)
        catalog["profiles"]["monitor"]["schedule"] = "0 0 29 2 *"
        file.write_text(json.dumps(catalog))
        with f.running(*options, kill=True) as proc:
            approve(f, file, catalog)
            watch = launch(f, "monitor", "watch", run_now=True)
            idle(f, watch)
            before = read_items(f.root / "out")
            assert len(before) == spec["expected_prior_occurrences"]
            index.write_bytes(source("during_interruption"))
            waiting = paths[2]
            data = waiting.read_bytes()
            waiting.unlink()
            os.mkfifo(waiting, 0o600)
            job = launch(f, "collect", "bounded")

            def opened():
                try:
                    return os.open(waiting, os.O_WRONLY | os.O_NONBLOCK)
                except OSError:
                    return None

            fd = wait_until(opened, lambda x: x is not None)
            proc.kill()
            proc.wait(timeout=10)
            os.close(fd)
            waiting.unlink()
            waiting.write_bytes(data)
            index.write_bytes(source("revised"))
        with f.running(*options):
            f.reach(job, "completed")
            assert launch(f, "collect", "bounded")["id"] == job["id"]
            bounded = f.root / "state/missions" / job["id"]
            verify(read_items(bounded), False)
            study = launch(f, "study", "research", delegation=dict(binding="notices"))
            evidence, _ = returned(f, study)
            verify([r["item"] for r in evidence["records"]], False)
            assert len(evidence["relationships"]) == 1 and evidence["relationships"][0]["present"]
            assert read_items(f.root / "out") == before
            f.act(watch, "run_now", key="revised")
            idle(f, watch)
            verify(read_items(f.root / "out"), True)
            for folder in (
                bounded,
                f.root / "out",
                f.root / "state/missions" / study["collection_id"],
            ):
                objects = {}
                for record in read_items(folder):
                    raw(folder, record, objects)
                assert set(objects.values()) == set(digests.values())
        print(
            json.dumps(
                dict(point=kind, records_per_mode=3, relationships_per_mode=1, withdrawals=0)
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("injected", type=Path)
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires enabled assertions")
    binary, injected = str(args.binary.resolve()), str(args.injected.resolve())
    formats = EXPECTED["indexes"]["formats"]
    for case in args.cases or [
        *formats,
        "before_commit",
        "after_commit",
        "replaced",
        "replaced_pinned",
        "damaged_checkpoint",
    ]:
        if case in formats:
            archive(binary, case)
        else:
            block(binary, injected, case)
