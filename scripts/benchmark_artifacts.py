"""Run a large compressed import beside an independent mission and a changing watch."""

import argparse
import gzip
import json
import os
import sqlite3
import subprocess
import time
from contextlib import closing
from dataclasses import dataclass
from pathlib import Path

from benchmark_service import distribution, usage, write_calls

from artifact_samples import URL, packed, sha  # isort: skip
from control_artifacts import configure, idle, launch, live_page, publish, site
from control_delegation import read_items, research_fixture
from control_fixtures import request, wait_until


def storage(folder):
    return sum(p.stat().st_size for p in folder.rglob("*") if p.is_file())


def scheduled_watch(f, options, path, page, source, same_host):
    """Deliver while the independent host is blocked and after a shared host frees up."""
    with f.running(*options):
        watch = launch(f, "monitor", "live", run_now=True)
        idle(f, watch)
    page.write_bytes(live_page("Scheduled edition"))
    path.unlink()
    os.mkfifo(path, 0o600)
    # Set a deterministic due time while the synthetic service is stopped.
    due = round(time.time() + 1.5, 3)
    with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db, db:
        db.execute(
            "UPDATE native_control SET value=json_set(value,'$.next_run_at',?) "
            "WHERE kind='collections' AND id=?",
            (due, watch["id"]),
        )

    def connected():
        try:
            return os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError:
            return None

    with f.running(*options, "--parallel-standing"):
        job = launch(f, "collect", "backfill")
        fd = wait_until(connected, lambda n: n is not None)
        os.set_blocking(fd, True)

        def scheduled(state):
            return wait_until(
                lambda: request(f.sock, "collections/" + watch["id"] + "/runs")["items"],
                lambda items: any(
                    r.get("scheduled_at") == due and r["state"] == state for r in items
                ),
            )

        with os.fdopen(fd, "wb") as pipe:
            if same_host:
                scheduled("running")
                assert len(read_items(f.root / "out")) == 1
            else:
                scheduled("completed")
                assert len(read_items(f.root / "out")) == 2
            pipe.write(source)
        runs = scheduled("completed")
        assert sorted(r["title"] for r in read_items(f.root / "out")) == [
            "Initial",
            "Scheduled edition",
        ]
        lag = next(r["finished_at"] - due for r in runs if r.get("scheduled_at") == due)
        print(
            "Scheduled watch",
            "same host" if same_host else "independent host",
            "lag ms",
            round(lag * 1000, 3),
            flush=True,
        )
        f.reach(job, "completed")
        return f.root / "state/missions" / job["id"]


@dataclass(frozen=True)
class Restart:
    after_rows: int
    require_cursor: bool = True


def stop_after_commit(proc, database, target):
    deadline = time.monotonic() + 30
    while database.execute("SELECT count(*) FROM items").fetchone()[0] < target:
        if time.monotonic() > deadline or proc.poll() is not None:
            raise RuntimeError("import stopped before the planned crash")
        time.sleep(0.001)
    proc.kill()


def exercise(binary, rows, interrupt, workers, scheduled=None):
    if rows <= 5000:
        return window(binary, 0, rows, rows, interrupt, workers, scheduled)
    parts = []
    for start in range(0, rows, 4000):
        parts.extend(
            window(binary, start, min(4000, rows - start), rows, interrupt, workers, scheduled)
        )
    assert len(parts) == rows and len({item[0] for item in parts}) == rows
    return sorted(parts)


def compare_encodings(trial, root, mission):
    # Keep the exact wire bytes in source order, outside the timed collection.
    lines = [
        line
        for path in mission.rglob("*.items.jsonl.gz")
        for line in gzip.decompress(path.read_bytes()).splitlines(keepends=True)
    ]
    lines.sort(key=lambda line: json.loads(line)["provider_record"]["artifact"]["row"])
    scratch = root / "encodings"
    scratch.mkdir(mode=0o700)
    subprocess.run([trial, scratch], input=b"".join(lines), check=True)

    # Arrow infers a nullable column for an absent field. Materializing a null
    # there would change the original record even if the tables compare equal.
    missing = root / "missing-field"
    missing.mkdir(mode=0o700)
    lines[0] = lines[0].replace(b'"published_at":"",', b"", 1)
    result = subprocess.run([trial, missing], input=b"".join(lines), capture_output=True)
    assert result.returncode == 1 and b"Parquet changed the evidence" in result.stderr


def window(binary, start, rows, total, interrupt, workers, scheduled, parquet_trial=None):
    data = b"".join(
        json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n" for i in range(total)
    )
    source = packed(data)
    digest = sha(source)
    inventory = Path(__file__).resolve().parents[1] / "native/tests/fixtures/resilience.json"
    for expected in json.loads(inventory.read_bytes())["imports"]:
        if expected["rows"] == total:
            assert digest == expected["sha256"], digest
    with research_fixture(binary) as (f, server, base):
        if workers > 1:
            settings = f.root / "service.settings"
            with settings.open("a") as out:
                print("[jobs]", f"max_active_jobs = {workers}", sep="\n", file=out)
        history = site("ports.jsonl.gz", "jsonl", max_objects=rows)
        if rows < total:
            history["seeds"][0]["artifact"].update(
                first_line=start + 1, last_line=start + rows, source_sha256=digest
            )
        host = "example.org" if scheduled == "shared" else "archive.example.test"
        origin = "https://" + host + "/"
        history.update(max_items_per_run=rows, hosts=[host])
        history["seeds"][0]["url"] = origin + "ports.jsonl.gz"
        if host == "archive.example.test":
            with (f.root / "decisions.toml").open("a") as out:
                out.write(
                    '\n[[decision]]\nid="archives"\nsources=["web_news"]\n'
                    'hosts=["archive.example.test"]\ndecision="collect"\nrobots="api_terms"\n'
                )
        catalog, file, options = configure(f, server, base, history)
        del catalog["delegations"]
        catalog["sites"]["live"] = dict(
            hosts=["example.org"],
            seeds=[dict(kind="item", url=URL)],
            extraction=dict(title=["h1"], body=["article"]),
        )
        catalog["profiles"]["monitor"]["sites"] = ["live"]
        catalog["profiles"]["independent"] = dict(catalog["profiles"]["collect"], sites=["live"])
        file.write_text(json.dumps(catalog))
        archive = publish(f, "ports.jsonl.gz", source, origin=origin)
        page = publish(f, "port", live_page("Initial"), "text/html")
        if scheduled:
            mission = scheduled_watch(f, options, archive, page, source, scheduled == "shared")
            return sorted((r["title"], r["text"], r["version"]) for r in read_items(mission))
        if interrupt:
            with f.running(*options, kill=True) as proc:
                job = launch(f, "collect", "backfill")
                mission = f.root / "state/missions" / job["id"]
                boundary = Restart(rows // 4) if interrupt == "cursor" else interrupt
                if isinstance(boundary, Restart):
                    with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as database:
                        stop_after_commit(proc, database, boundary.after_rows)
                else:
                    wait_until(lambda: list(mission.rglob("*.items.jsonl.gz")), bool, timeout=30)
                    proc.kill()
                proc.wait(timeout=10)
                partial = len(read_items(mission))
                if not isinstance(boundary, Restart):
                    assert 0 < partial < rows, partial
                with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                    committed = db.execute("SELECT count(*) FROM items").fetchone()[0]
                    held = db.execute(
                        "SELECT value FROM native_control WHERE kind LIKE 'artifact-import:%' "
                        "AND id='cursor'"
                    ).fetchone()
                if isinstance(boundary, Restart):
                    assert boundary.after_rows <= committed < rows, committed
                    if boundary.require_cursor:
                        assert held and json.loads(held[0])["count"] == committed
                if held:
                    saved = json.loads(held[0])
                    assert saved["source"] == sha(source) and partial <= saved["count"] <= rows
                    print("committed cursor", saved["count"], flush=True)
        started = time.perf_counter()
        with f.running(*options) as proc:
            startup = time.perf_counter() - started
            if interrupt:
                f.reach(job, "completed")
                restart = time.perf_counter() - started
                print("killed after", partial, "records", flush=True)
                if held:
                    route = "collections/" + job["id"] + "/runs/"
                    receipt = request(f.sock, route + "0000000000000001")
                    assert "artifact_resumed_rows" in str(receipt), str(receipt)[:800]
                    print(
                        "resumed in ms",
                        round(restart * 1000, 2),
                        flush=True,
                    )
                cpu, peak, written = usage(proc.pid)
                calls, chars = write_calls(proc.pid)
                print(
                    json.dumps(
                        dict(
                            binary=binary,
                            first_line=start + 1,
                            rows=rows,
                            committed=committed,
                            delivered_before=partial,
                            skipped=json.loads(held[0])["count"] if held else 0,
                            startup_seconds=startup,
                            restart_seconds=restart,
                            cpu=cpu,
                            peak_kib=peak,
                            write_bytes=written,
                            write_chars=chars,
                            write_syscalls=calls,
                        )
                    ),
                    flush=True,
                )
            else:
                watch = launch(f, "monitor", "live", run_now=True)
                idle(f, watch)
                initial, _, start_io = usage(proc.pid)
                start_writes, chars = write_calls(proc.pid)
                started = time.perf_counter()
                job = launch(f, "collect", "backfill")
                mission = f.root / "state/missions" / job["id"]
                other = launch(f, "independent", "side")
                lag = []
                for number in range(12):
                    before = time.perf_counter()
                    page.write_bytes(live_page(f"Revision {number}"))
                    f.act(watch, "run_now", key=f"edit-{number}")
                    idle(f, watch)
                    lag.append(1000 * (time.perf_counter() - before))
                    if request(f.sock, "collections/" + job["id"])["state"] == "completed":
                        break
                f.reach(other, "completed")
                f.reach(job, "completed")
                elapsed = time.perf_counter() - started
                cpu, peak, end_io = usage(proc.pid)
                end_writes, written = write_calls(proc.pid)
                assert len(read_items(f.root / "state/missions" / other["id"])) == 1
                output = sorted(read_items(f.root / "out"), key=lambda r: r["version"])
                assert [r["title"] for r in output] == [
                    "Initial",
                    *(f"Revision {i}" for i in range(len(lag))),
                ]
                print(
                    json.dumps(
                        dict(
                            startup_ms=1000 * startup,
                            rows=rows,
                            first_line=start + 1,
                            workers=workers,
                            wire=len(source),
                            expanded=len(data),
                            seconds=elapsed,
                            rows_per_second=rows / elapsed,
                            watch_polls=len(lag),
                            lag=distribution(lag),
                            cpu=cpu - initial,
                            peak_kib=peak,
                            write_chars=written - chars,
                            write_bytes=end_io - start_io,
                            write_syscalls=end_writes - start_writes,
                            state_bytes=storage(f.root / "state"),
                            output_bytes=storage(mission),
                        )
                    ),
                    flush=True,
                )
            received = read_items(mission)
            assert len(received) == rows, len(received)
            assert {int(r["provider_record"]["artifact"]["key"]) for r in received} == set(
                range(start, start + rows)
            )
            for item in received:
                meta = item["provider_record"]["artifact"]
                assert int(meta["key"]) + 1 == meta["row"] and item["version"] == 1
                assert json.loads(item["text"])["value"] == "Port " + meta["key"]
            assert {r["watch"]["body_sha256"] for r in received} == {sha(source)}
            if parquet_trial:
                compare_encodings(parquet_trial, f.root, mission)
            return sorted((r["title"], r["text"], r["version"]) for r in received)


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("binary", type=Path)
    args.add_argument("--rows", type=int, default=4000)
    args.add_argument("--workers", type=int, default=1)
    args.add_argument("--parquet-trial", type=Path, metavar="GHN_PARQUET_TRIAL")
    args.add_argument("--interrupt", action="store_true")
    args.add_argument("--cursor", action="store_true")
    args.add_argument("--compare-recovery", type=Path, metavar="PREVIOUS")
    args.add_argument("--pairs", type=int, default=5)
    options = args.parse_args()
    if not __debug__:
        args.error("qualification requires assertions")
    if options.compare_recovery and (not 1024 <= options.rows <= 5000 or options.pairs < 1):
        args.error("compare single-file imports of 1024 to 5000 rows with at least one pair")
    path = str(options.binary.resolve())
    if options.parquet_trial:
        if options.rows != 4000 or options.compare_recovery or options.cursor or options.interrupt:
            args.error("the encoding trial uses the uninterrupted 4,000-row fixture")
        window(path, 0, 4000, 4000, False, options.workers, None, options.parquet_trial.resolve())
        raise SystemExit
    expected = exercise(path, options.rows, False, options.workers)
    if options.compare_recovery:
        paths = [(str(options.compare_recovery.resolve()), False), (path, True)]
        for i in range(options.pairs):
            for app, required in paths[:: (-1 if i % 2 else 1)]:
                boundary = Restart(options.rows * 3 // 4, required)
                assert expected == exercise(app, options.rows, boundary, options.workers)
    if options.cursor:
        assert expected == exercise(path, options.rows, "cursor", options.workers)
    if options.interrupt:
        assert expected == exercise(path, options.rows, True, options.workers)
        for mode in ("independent", "shared"):
            assert expected == exercise(path, options.rows, False, options.workers, scheduled=mode)
        print("matched uninterrupted delivery")
