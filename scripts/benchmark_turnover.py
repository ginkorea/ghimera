"""Exercise a shared one-slot research queue with independent loopback publishers."""

import argparse
import contextlib
import http.server
import json
import os
import sqlite3
import threading
import time
import tomllib
from collections import deque
from pathlib import Path

from benchmark_audit import populate, retire, verify
from profile_sustained import snapshot

from control_fixtures import request, wait_until  # isort: skip
from test_service_command import Models, research_fixture, toml  # isort: skip

SPEC = json.loads(
    (
        Path(__file__).resolve().parents[1] / "native/tests/fixtures/resilience-retention.json"
    ).read_bytes()
)


class Publisher(Models):
    def do_GET(self):
        now = time.monotonic()
        instance = self.server
        instance.calls.append((self.headers.get("Host"), self.path))
        if self.path == "/start":
            instance.editions.append(instance.page)
        while instance.recent and instance.recent[0] <= now - 3600:
            instance.recent.popleft()
        instance.recent.append(now)
        instance.peak = max(instance.peak, len(instance.recent))
        super().do_GET()


@contextlib.contextmanager
def publish(f, count):
    options, sources = [], []
    recipe = f.root / "research.recipe"
    settings = tomllib.loads(recipe.read_text())
    with contextlib.ExitStack() as stack:
        with (f.root / "decisions.toml").open("a") as decisions:
            for i in range(count):
                host = f"publisher{i}.test"
                server = stack.enter_context(http.server.HTTPServer(("127.0.0.1", 0), Publisher))
                server.calls = []
                server.editions = []
                server.recent = deque()
                server.peak = 0
                port = server.server_port
                listener = threading.Thread(target=server.serve_forever, args=(0.05,))
                listener.start()
                stack.callback(listener.join)
                stack.callback(server.shutdown)
                sources.append((server, f"http://{host}:{port}"))
                options.extend(("--test-server", f"127.0.0.1:{port}"))
                settings["research"]["allowed_ports"].append(port)
                decisions.write(
                    f'[[decision]]\nid="port{i}"\nsources=["web_news"]\nhosts=["{host}"]\n'
                    'decision="collect"\nrobots="obey"\n'
                )
        recipe.write_text("".join(f"{key} = {toml(value)}\n" for key, value in settings.items()))
        yield options, sources


def saturated(binary):
    # The only modified ledger belongs to this throwaway control. The long
    # measurement uses a fresh database and only real loopback requests.
    with (
        research_fixture(binary, research_jobs=1) as (f, _, _),
        publish(f, 2) as (options, sources),
    ):
        f.free("one")
        populate(f, 1, 1, options, sources)
        publisher, base = sources[0]
        before = len(publisher.calls)
        assert before == 2
        work = f.root / "research/work/watch-state.sqlite3"
        with contextlib.closing(sqlite3.connect(work)) as db, db:
            host = "publisher0.test"
            assert (
                db.execute("SELECT count(*) FROM requests WHERE host=?", (host,)).fetchone()[0]
                == before
            )
            additional = SPEC["source_hourly_limit"] - before
            db.executemany(
                "INSERT INTO requests(host,at) VALUES (?,?)",
                [(host, time.time() - 120)] * additional,
            )
        with f.running("--raw-store", *options):
            query = dict(
                intent="What happened at port one?", languages=["en"], seeds=[base + "/start"]
            )
            key = f.http("POST", "/runs", query, status=202)["run_id"]
            job = wait_until(
                lambda: f.http("GET", "/runs/" + key),
                lambda r: r["phase"] == "completed",
                timeout=30,
            )
            target = SPEC["saturated_publisher"]
            assert job["archive"]["documents"] == target["documents"]
            assert len(publisher.calls) - before == target["requests"]
            coverage = f.http("GET", "/runs/" + key + "/coverage")
            assert coverage["outcomes"][target["disposition"]] == 1
            reasons = [
                reason
                for candidate in coverage["candidates"]
                for reason in candidate.get("reasons", [])
            ]
            assert (
                dict(
                    category="deferred",
                    code="hourly_cap",
                    stage="robots_lookup",
                    retry="when_host_capacity_returns",
                )
                in reasons
            ), reasons
            assert host not in json.dumps(coverage)
            assert request(f.sock, "operations/research/retire", dict(run_id=key, apply=True))[
                "applied"
            ]
            retire(f, 1, sources[1])
            assert len(publisher.calls) == before and len(sources[1][0].calls) == 2
        # Expire only the synthetic filler in the closed control database.
        with contextlib.closing(sqlite3.connect(work)) as db, db:
            aged = db.execute(
                "UPDATE requests SET at=? WHERE host=? AND at<?",
                (time.time() - 3601, host, time.time() - 90),
            )
            assert aged.rowcount == additional
        with f.running("--raw-store", *options):
            retire(f, 2, sources[0])
            assert [path for _, path in publisher.calls[before:]] == SPEC["per_study"]["paths"]
            assert len(publisher.editions) == 2


@contextlib.contextmanager
def monitor(root):
    """Include subprocesses and sample peak allocation on the private tmpfs."""
    done = threading.Event()
    stats = dict(samples=0, failures=0)

    def measure():
        while not done.is_set():
            try:
                pss, rss, fds, count, denied = snapshot(os.getpid())
                fs = os.statvfs(root)
                for key, value in dict(
                    pss_kib=pss,
                    rss_kib=rss,
                    fds=fds,
                    processes=count,
                    used_bytes=(fs.f_blocks - fs.f_bfree) * fs.f_frsize,
                    inodes=fs.f_files - fs.f_ffree,
                ).items():
                    stats[key] = max(value, stats.get(key, 0))
                stats["samples"] += 1
                stats["failures"] += denied
            except OSError:
                stats["failures"] += 1
            done.wait(1)

    thread = threading.Thread(target=measure)
    thread.start()
    try:
        yield stats
    finally:
        done.set()
        thread.join()


def turnover(binary, short):
    count = SPEC["publishers"]
    studies = count if short else SPEC["studies"]
    interval = count // 2 if short else SPEC["restart_every"]
    per_host = 1 if short else SPEC["per_publisher"]
    assert studies == per_host * count
    with research_fixture(binary, research_jobs=SPEC["retained_slots"]) as (f, models, _):
        f.free("one")
        with publish(f, count) as (options, sources), monitor(f.root) as tree:
            start = time.monotonic()
            populate(f, studies, interval, options, sources)
            elapsed = time.monotonic() - start
        models.shutdown()
        for index, (server, base) in enumerate(sources):
            expected = [(base.split("//")[1], path) for path in SPEC["per_study"]["paths"]]
            assert server.calls == expected * per_host
            assert server.editions == [
                SPEC["per_study"]["original"].format(number=n) for n in range(index, studies, count)
            ]
            assert server.peak <= SPEC["source_hourly_limit"]
        verify(
            f,
            binary,
            studies=studies,
            pairs=SPEC["offline_passes"],
            interval=interval,
            seeded=True,
            populate_seconds=elapsed,
            publishers=count,
            requests_per_publisher=len(sources[0][0].calls),
            hourly_peak=max(s.peak for s, _ in sources),
            saturated_control="deferred",
            saturated_reason="hourly_cap",
            retry_stage="robots_lookup",
            resumed_editions=1,
            independent_editions=1,
            tree=tree,
            journal_storage=os.getenv("GHIMERA_JOURNAL_STORAGE", "plain"),
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--short", action="store_true")
    parser.add_argument("--compressed", action="store_true")
    args = parser.parse_args()
    if args.compressed:
        os.environ["GHIMERA_JOURNAL_STORAGE"] = "gzip"
    if not __debug__:
        parser.error("enable assertions")
    binary = str(args.binary.resolve())
    saturated(binary)
    turnover(binary, args.short)
