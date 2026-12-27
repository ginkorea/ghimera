"""Run a large compressed import beside an independent mission and a changing watch."""

import argparse
import json
import time
from pathlib import Path

from benchmark_delegation import distribution
from benchmark_service import usage, write_calls

from artifact_samples import URL, packed, sha  # isort: skip
from control_artifacts import configure, idle, launch, live_page, publish, site
from control_delegation import read_items, research_fixture
from control_fixtures import request, wait_until


def storage(folder):
    return sum(p.stat().st_size for p in folder.rglob("*") if p.is_file())


def exercise(binary, rows, interrupt):
    data = b"".join(
        json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n" for i in range(rows)
    )
    source = packed(data)
    with research_fixture(binary) as (f, server, base):
        history = site("ports.jsonl.gz", "jsonl", max_objects=rows)
        history.update(max_items_per_run=rows)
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
        publish(f, "ports.jsonl.gz", source)
        page = publish(f, "port", live_page("Initial"), "text/html")
        if interrupt:
            with f.running(*options, kill=True) as proc:
                job = launch(f, "collect", "backfill")
                mission = f.root / "state/missions" / job["id"]
                wait_until(lambda: list(mission.rglob("*.items.jsonl.gz")), bool, timeout=30)
                proc.kill()
                proc.wait(timeout=10)
                partial = len(read_items(mission))
                assert 0 < partial < rows, partial
        started = time.perf_counter()
        with f.running(*options) as proc:
            startup = time.perf_counter() - started
            if interrupt:
                f.reach(job, "completed")
                print("killed after", partial, "records", flush=True)
            else:
                watch = launch(f, "monitor", "live", run_now=True)
                idle(f, watch)
                initial, _, _ = usage(proc.pid)
                _, chars = write_calls(proc.pid)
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
                cpu, peak, _ = usage(proc.pid)
                _, written = write_calls(proc.pid)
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
                            wire=len(source),
                            expanded=len(data),
                            seconds=elapsed,
                            rows_per_second=rows / elapsed,
                            watch_polls=len(lag),
                            lag=distribution(lag),
                            cpu=cpu - initial,
                            peak_kib=peak,
                            write_chars=written - chars,
                            state_bytes=storage(f.root / "state"),
                            output_bytes=storage(mission),
                        )
                    ),
                    flush=True,
                )
            received = read_items(mission)
            assert len(received) == rows, len(received)
            assert {int(r["provider_record"]["artifact"]["key"]) for r in received} == set(
                range(rows)
            )
            assert {r["watch"]["body_sha256"] for r in received} == {sha(source)}
            return sorted((r["title"], r["text"], r["version"]) for r in received)


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("binary", type=Path)
    args.add_argument("--rows", type=int, default=4000)
    args.add_argument("--interrupt", action="store_true")
    options = args.parse_args()
    path = str(options.binary.resolve())
    expected = exercise(path, options.rows, False)
    if options.interrupt:
        assert expected == exercise(path, options.rows, True)
        print("matched uninterrupted delivery")
