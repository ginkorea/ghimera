"""Measure real elapsed scheduled collection, bounded missions and research on Linux."""

import argparse
import contextlib
import hashlib
import json
import os
import platform
import shutil
import sqlite3
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_delegation import distribution
from benchmark_service import usage, write_calls
from control_delegation import read_items
from control_resilience import fenced, maintenance
from endurance import check_research
from test_service_command import research_fixture, wait_until

ROOT = Path(__file__).resolve().parents[1]
INVENTORY = ROOT / "native/tests/fixtures/resilience.json"
LIMITS = json.loads(INVENTORY.read_bytes())["mixed"]


def emit(event, **data):
    print(json.dumps(dict(event=event, at=time.time(), **data)), flush=True)


def size(path):
    return sum(p.stat().st_size for p in path.rglob("*") if p.is_file())


def provider_timeout(binary):
    from test_service_command import Models

    class Timeout(Models):
        def do_POST(self):
            if self.path == "/v1/chat/completions":
                self.server.attempts += 1
                time.sleep(3)
                return
            return super().do_POST()

    with research_fixture(binary) as (f, server, _):
        server.attempts = 0
        server.RequestHandlerClass = Timeout
        f.free("one")
        with f.running():
            job = f.http(
                "POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202
            )
            live = f.mission("one", "while-provider-down")
            f.reach(live, "completed")
            f.items(live)
            done = wait_until(
                lambda: f.http("GET", "/runs/" + job["run_id"]),
                lambda r: r["phase"] in ("completed", "failed", "held"),
                timeout=30,
            )
            assert done["archive"]["status"] == "failed" and done["archive"]["documents"] == 0
            assert server.attempts == 1 and done["phase"] == "completed", (
                server.attempts,
                done["phase"],
            )
            server.RequestHandlerClass = Models
            new = f.http(
                "POST", "/runs", dict(intent="What happened next?", languages=["en"]), status=202
            )
            check_research(f, new["run_id"])


def faults(binary):
    # Isolate the process-kill and saturation scenarios from the continuous
    # watch. All trials use separate installations of the same executable.
    import test_service_command as service

    for test in (
        provider_timeout,
        service.test_storage_contention_and_worker_exit_are_isolated,
        service.test_catalog_activation_preserves_running_work,
        service.test_shared_resources,
        service.test_delivery_backpressure_defers_standing_work_but_not_private_missions,
        service.test_research_questions_run_as_processes_of_their_own,
    ):
        test(binary)
        emit("passed", case=test.__name__)
    subprocess.run(
        [
            sys.executable,
            ROOT / "scripts/benchmark_artifacts.py",
            binary,
            "--interrupt",
            "--cursor",
        ],
        check=True,
    )
    stage = Path(binary).parents[1]
    for script in ("check-recovery.sh", "check-evidence-pressure.sh"):
        subprocess.run([ROOT / "scripts" / script, stage], check=True)
    subprocess.run([sys.executable, ROOT / "native/tests/control_receivers.py", binary], check=True)


def fault_cycle(binary):
    started = time.monotonic()
    result = subprocess.run(
        [sys.executable, __file__, binary, "--faults"], capture_output=True, timeout=1200
    )
    if result.returncode:
        raise RuntimeError(result.stderr[-1200:])
    emit(
        "faults",
        seconds=time.monotonic() - started,
        log_sha256=hashlib.sha256(result.stdout).hexdigest(),
        checks=[
            json.loads(line) for line in result.stdout.splitlines() if line.startswith(b'{"event"')
        ],
    )


def install(f):
    settings = (f.root / "service.settings").read_text()
    f.settings(
        "[jobs]\nmax_active_jobs=3\nmax_jobs=32\nmax_queued=12\n"
        "[resources]\nmax_active=3\nmax_per_host=1\nmin_free_bytes=16777216\n"
        "reserved_research=1\nreserved_collection=1\n" + settings[settings.index("[recovery]") :]
    )
    for name in f.names:
        recipe = f.root / (name + ".toml")
        text = recipe.read_text()
        if name == "one":
            text = text.replace("0 0 29 2 *", "* * * * *")
        recipe.write_text(text + "\n[pace]\nhourly_cap=100000\n")
        f.free(name)
    return hashlib.sha256((f.root / "service.settings").read_bytes()).hexdigest()


def start_watch(f):
    config = f.http(
        "POST", "/v1/configurations", dict(id="monitor", mode="standing", recipe="one"), status=201
    )
    watch = f.http(
        "POST",
        "/v1/collections",
        dict(
            configuration_id="monitor",
            revision=config["revision"],
            idempotency_key="watch",
            run_now=True,
        ),
        status=202,
    )
    return watch["id"]


def wave(f, number):
    now = time.monotonic()
    research = f.http("POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202)[
        "run_id"
    ]
    jobs = [f.mission(name, f"mission-{number}-{i}") for i, name in enumerate(f.names * 2)]
    ops = f.http("GET", "/v1/operations")
    assert ops["scheduler"]["active"] <= LIMITS["max_active"]
    queued = ops["metrics"]["runs"]["queued"]
    assert queued <= LIMITS["max_queued"]
    for job in jobs:
        f.reach(job, "completed")
        f.items(job)
        f.act(job, "forget")
    bounded = time.monotonic() - now
    check_research(f, research)
    retired = f.http("POST", "/v1/operations/research/retire", dict(run_id=research, apply=True))
    assert retired["applied"]
    capacity = f.http("GET", "/v1/operations")["research"]
    assert capacity["occupied"] == 0 and capacity["pending_returns"] == 0
    assert capacity["retired"] == number + 1
    return bounded, time.monotonic() - now, queued


def run(binary, seconds, restart, with_faults):
    start = time.monotonic()
    changes = []
    waves = []
    drains = []
    queue = peak = fds = kills = starts = 0
    cpu = logical = physical = 0
    watch = None
    fault = None
    next_fault = start
    with research_fixture(binary, research_jobs=10) as (f, _, _), ThreadPoolExecutor(1) as pool:
        settings = install(f)
        emit(
            "start",
            hardware={
                "system": platform.system(),
                "machine": platform.machine(),
                "release": platform.release(),
            },
            with_faults=with_faults,
            load={"watch_seconds": 60, "missions": 6, "research": 1, "pause_seconds": 12},
            fault_interval_seconds=7200,
            inputs={
                name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
                for name in (
                    "scripts/benchmark_artifacts.py",
                    "scripts/check-evidence-pressure.sh",
                    "scripts/check-recovery.sh",
                    "scripts/evidence_pressure.py",
                    "scripts/recovery_trial.py",
                    "native/tests/control_receivers.py",
                    "native/tests/control_resilience.py",
                    "native/tests/test_service_command.py",
                    "native/tests/fixtures/research_golden.json",
                )
            },
            revision=subprocess.check_output(
                ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
            ).strip(),
            harness_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
            cores=os.cpu_count(),
            seconds=seconds,
            binary_sha256=hashlib.sha256(Path(binary).read_bytes()).hexdigest(),
            settings=settings,
            restart_seconds=restart,
            limits=LIMITS,
            inventory=hashlib.sha256(INVENTORY.read_bytes()).hexdigest(),
        )
        while True:
            launch = time.monotonic()
            crash = starts % 2 == 1 and launch - start < seconds
            with f.running(kill=crash) as proc:
                startup = time.monotonic() - launch
                starts += 1
                initial = usage(proc.pid)
                time.sleep(1)
                emitted = usage(proc.pid)
                emit(
                    "ready",
                    startup_ms=startup * 1000,
                    idle_cpu_seconds=emitted[0] - initial[0],
                    initial_peak_kib=initial[1],
                    startup_writes=initial[2],
                )
                if watch is None:
                    watch = start_watch(f)
                route = "/v1/collections/" + watch

                def state(route=route):
                    return f.http("GET", route)

                while True:
                    if shutil.disk_usage(f.root).free < 1024**3:
                        raise RuntimeError("insufficient free space on qualification volume")
                    before = wait_until(state, lambda s: "active_run" not in s)
                    if before["next_run_at"] - time.time() < 3:
                        time.sleep(3.1)
                        continue
                    if with_faults and time.monotonic() >= next_fault:
                        if fault:
                            fault.result()
                        fault = pool.submit(fault_cycle, binary)
                        next_fault = time.monotonic() + 7200
                    scheduler = f.http("GET", "/v1/operations")["scheduler"]
                    limits = dict(scheduler["limits"], max_active=2 + len(changes) % 2)
                    f.http(
                        "POST",
                        "/v1/operations/limits",
                        dict(revision=scheduler["revision"], limits=limits),
                    )
                    body = f.root / "bodies/one-plain"
                    title = f"Observed edition {len(changes) + 1}"
                    body.write_text(
                        f"<article><h1>{title}</h1><p>Evidence {len(changes) + 1}.</p></article>"
                    )
                    changed = time.time()
                    while True:
                        bounded, drain, waiting = wave(f, len(waves))
                        waves.append(1000 * bounded)
                        drains.append(1000 * drain)
                        queue = max(queue, waiting)
                        if before["next_run_at"] - time.time() < 18:
                            break
                        time.sleep(12)
                    done = wait_until(
                        state,
                        lambda s, before=before: (
                            s["run_count"] > before["run_count"] and "active_run" not in s
                        ),
                        timeout=185,
                    )
                    polls = done["run_count"] - before["run_count"]
                    assert polls <= LIMITS["max_watch_polls"]
                    status = f.http("GET", route + f"/runs/{done['run_count']:016d}")
                    assert (
                        status["state"] == "completed" and status["receipt"]["feed"]["written"] == 1
                    ), status.get("state")
                    changes.append(1000 * (status["finished_at"] - changed))
                    due_lag = 1000 * (status["finished_at"] - before["next_run_at"])
                    used, rss, writes = usage(proc.pid)
                    peak = max(peak, rss)
                    root = Path(f"/proc/{proc.pid}")
                    resident = int((root / "status").read_text().split("VmRSS:")[1].split()[0])
                    fds = max(fds, len(list((root / "fd").iterdir())))
                    _, chars = write_calls(proc.pid)
                    assert peak <= LIMITS["max_rss_kib"] and fds <= LIMITS["max_fds"]
                    now = time.monotonic()
                    emit(
                        "sample",
                        elapsed=now - start,
                        edits=len(changes),
                        waves=len(waves),
                        polls=polls,
                        delay_ms=changes[-1],
                        due_lag_ms=due_lag,
                        queue_peak=queue,
                        drain_ms=drains[-1],
                        rss_kib=resident,
                        peak_kib=peak,
                        max_fds=fds,
                        cpu=cpu + used,
                        write_chars=logical + chars,
                        write_bytes=physical + writes,
                        temp_bytes=size(f.root / "private"),
                    )
                    if fault and fault.done():
                        fault.result()
                    if now - launch >= restart or now - start >= seconds:
                        cpu += used
                        physical += writes
                        logical += chars
                        kills += int(crash)
                        break
            if now - start >= seconds:
                break
        if fault:
            fault.result()
        items = read_items(f.root / "out")
        edits = sorted(
            (row["version"], row["title"])
            for row in items
            if row["title"].startswith("Observed edition")
        )
        assert edits == [(i + 2, f"Observed edition {i + 1}") for i in range(len(changes))]
        assert len(items) == len(changes) + 2
        state_dir = f.root / "state"
        audit = json.loads(subprocess.check_output([binary, "maintenance", "audit", state_dir]))
        assert audit["pending_deliveries"] == 0
        with contextlib.closing(sqlite3.connect(state_dir / "watch-state.sqlite3")) as db:
            assert db.execute("SELECT count(*) FROM native_outbox").fetchone()[0] == 0
        assert len(list((f.root / "research").glob("*.retired"))) == len(waves)
        retained = (
            size(state_dir / "missions")
            + size(f.root / "out")
            + size(f.root / "research")
            + size(f.root / "runs")
        )
        verification = time.monotonic()
        completed = 0
        for folder in (state_dir / "missions").iterdir():
            rows = read_items(folder)
            assert len(rows) == 2 and {row["version"] for row in rows} == {1}
            assert len({row["url"] for row in rows}) == 2
            completed += 1
        assert completed == len(waves) * 6
        with fenced(f) as installation:
            summary = maintenance(binary, "bundle", "audit", installation)
            assert summary["checked_research_archives"] == len(waves)
            assert summary["checked_raw_links"] == 2 * completed
            assert summary["pending_deliveries"] == 0
        emit(
            "passed",
            seconds=now - start,
            verified_archives=summary["checked_research_archives"],
            verified_mission_records=summary["checked_raw_links"],
            verification_seconds=time.monotonic() - verification,
            edits=len(changes),
            watch=distribution(changes),
            missions=len(waves) * 6,
            research=len(waves),
            wave=distribution(waves),
            drain=distribution(drains),
            starts=starts,
            kills=kills,
            peak_kib=peak,
            max_fds=fds,
            queue_peak=queue,
            cpu=cpu,
            retained_bytes=retained,
            other_bytes=size(f.root) - retained,
            write_chars=logical,
            write_bytes=physical,
            faults=with_faults,
            audit=audit["database"],
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--seconds", type=int, default=LIMITS["seconds"])
    parser.add_argument("--restart", type=int, default=900)
    parser.add_argument("--faults", action="store_true")
    parser.add_argument("--with-faults", action="store_true")
    args = parser.parse_args()
    if not __debug__ or min(args.seconds, args.restart) <= 0:
        parser.error("enable assertions and supply positive durations")
    binary = str(args.binary.resolve())
    if args.faults:
        faults(binary)
    else:
        run(binary, args.seconds, args.restart, args.with_faults)
