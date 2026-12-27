"""Time whole-installation checks on the same fenced synthetic evidence."""

import argparse
import hashlib
import json
import resource
import shutil
import time
from pathlib import Path

from benchmark_service import distribution, usage, write_calls

from control_fixtures import request, wait_until  # isort: skip
from control_resilience import fenced, maintenance  # isort: skip
from test_service_command import research_fixture  # isort: skip


def audit(binary, root):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    begin = time.monotonic()
    result = maintenance(binary, "bundle", "audit", root)
    elapsed = time.monotonic() - begin
    end = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu = end.ru_utime + end.ru_stime - before.ru_utime - before.ru_stime
    return result, 1000 * elapsed, 1000 * cpu


def retire(f, number, source):
    query = dict(intent=f"What happened at port {number}?", languages=["en"])
    if source:
        server, base = source
        server.page = f"<article><h1>Port {number}</h1><p>The harbour reopened today.</p></article>"
        query["seeds"] = [base + "/start"]
    run = f.http(
        "POST",
        "/runs",
        query,
        status=202,
    )["run_id"]
    done = wait_until(
        lambda: f.http("GET", "/runs/" + run), lambda r: r["phase"] == "completed", timeout=30
    )
    # The base audit fixture has an empty search engine. Turnover also
    # exercises a different source edition in each independent journal.
    assert done["archive"]["status"] == "partial", done["archive"]
    assert done["archive"]["documents"] == int(bool(source)), done["archive"]
    if source:
        result = f.root / "research" / (run + ".output") / "result.json"
        (doc,) = json.loads(result.read_bytes())["harvest"]["documents"]
        assert doc["url"] == query["seeds"][0]
        assert doc["sha256"] == hashlib.sha256(server.page.encode()).hexdigest()
    assert request(f.sock, "operations/research/retire", dict(run_id=run, apply=True))["applied"]
    return run, done["archive"]


def single_source(f, source):
    if not source:
        return [], []
    server, base = source
    with (f.root / "decisions.toml").open("a") as decisions:
        decisions.write(
            '[[decision]]\nid="direct"\nsources=["web_news"]\n'
            'hosts=["localhost.localdomain"]\ndecision="collect"\nrobots="obey"\n'
        )
    options = [
        "--test-server",
        base.split("//")[1],
        "--test-server",
        f"[::1]:{server.server_port}",
    ]
    return options, [(server, base.replace("127.0.0.1", "localhost.localdomain"))]


def populate(f, studies, interval, options, sources, *, checkpoint=None):
    first = None
    for start in range(0, studies, interval):
        if shutil.disk_usage(f.root).free < (16 + min(interval, studies - start)) * 1024**2:
            raise RuntimeError("insufficient scratch space for retained studies")
        launched = time.monotonic()
        with f.running("--raw-store", *options) as process:
            ready = time.monotonic()
            if first:
                key, receipt = first
                assert f.http("GET", "/runs/" + key)["archive"] == receipt
            else:
                job = f.mission("one")
                f.reach(job, "completed")
                f.items(job)
            before = f.http("GET", "/health")["research"]
            assert before["retired"] == start and before["available"] == 1
            delays = []
            limit = min(start + interval, studies)
            for n in range(start, limit):
                begin = time.monotonic()
                study = retire(f, n, sources[n % len(sources)] if sources else None)
                if first is None:
                    first = study
                delays.append(1000 * (time.monotonic() - begin))
            after = f.http("GET", "/health")["research"]
            assert after["retired"] == limit and after["available"] == 1
            assert after["pending_returns"] == after["occupied"] == 0
            cpu, peak, writes = usage(process.pid)
            _, chars = write_calls(process.pid)
            if studies > interval:
                print(
                    json.dumps(
                        dict(
                            retired=limit,
                            phase_studies=limit - start,
                            startup_ms=round((ready - launched) * 1000, 3),
                            study=distribution(delays),
                            peak_kib=peak,
                            cpu=cpu,
                            write_bytes=writes,
                            write_chars=chars,
                        )
                    ),
                    flush=True,
                )
        if checkpoint:
            checkpoint(f, limit, first, options)


def compare(current, previous, studies, pairs, interval, seeded):
    started = time.monotonic()
    with research_fixture(current, research_jobs=1) as (f, server, base):
        f.free("one")
        options, sources = single_source(f, (server, base) if seeded else None)
        populate(f, studies, interval, options, sources)
        populate_seconds = time.monotonic() - started
        server.shutdown()
        verify(
            f,
            current,
            studies=studies,
            pairs=pairs,
            interval=interval,
            seeded=seeded,
            populate_seconds=populate_seconds,
            previous=previous,
        )


def verify(
    f, current, *, studies, pairs, interval, seeded, populate_seconds, previous=None, **metrics
):
    runs = {"current": current}
    if previous:
        runs["previous"] = previous
    elapsed = {k: [] for k in runs}
    cpu = {k: [] for k in runs}
    with fenced(f) as root:
        digest = None
        for iteration in range(pairs):
            order = list(runs)
            if iteration % 2:
                order.reverse()
            for label in order:
                result, wall, used = audit(runs[label], root)
                if digest is None:
                    digest = result["sha256"]
                assert result["sha256"] == digest and result["pending_deliveries"] == 0
                assert result["checked_originals"] == 2 and result["checked_batches"] > 0
                if label == "current":
                    assert result["checked_research_archives"] == studies
                    assert result["checked_raw_links"] == 2
                elapsed[label].append(wall)
                cpu[label].append(used)
    print(
        json.dumps(
            dict(
                **metrics,
                studies=studies,
                documents=int(seeded) * studies,
                restarts=(studies - 1) // interval,
                populate_seconds=round(populate_seconds, 3),
                bytes=result["bytes"],
                files=result["files"],
                pairs=pairs,
                samples={
                    k: dict(elapsed_ms=distribution(elapsed[k]), cpu_ms=distribution(cpu[k]))
                    for k in runs
                },
            )
        )
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument(
        "--previous-bundle", type=Path, help="Optional earlier CLI with bundle support"
    )
    parser.add_argument("--studies", type=int, default=20)
    parser.add_argument("--pairs", type=int, default=9)
    parser.add_argument(
        "--restart-every", type=int, help="restart and verify the first retired run every N studies"
    )
    parser.add_argument(
        "--seeded",
        action="store_true",
        help="collect and check a different approved loopback edition in every study",
    )
    args = parser.parse_args()
    interval = args.restart_every if args.restart_every is not None else args.studies
    if not __debug__ or min(args.pairs, args.studies, interval) < 1:
        parser.error("enable assertions, use positive study and repetition counts")
    previous = str(args.previous_bundle.resolve()) if args.previous_bundle else None
    compare(str(args.binary.resolve()), previous, args.studies, args.pairs, interval, args.seeded)
