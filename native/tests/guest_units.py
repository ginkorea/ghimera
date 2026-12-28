"""Exercise installed instance units and independent delivery in the disposable x86 guest."""

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import test_watch_command as watches
from control_fixtures import wait_until
from portable_trial import deliver, enable, objects, policy, watch_grant

PLAN = json.loads((Path(__file__).parent / "fixtures/portable-units.json").read_bytes())
INSTANCE = PLAN["instance"]
UID = PLAN["uid"]
CONFIG = Path("/etc/ghimera") / INSTANCE
STORE = Path("/var/lib") / PLAN["account"]
TARGET = Path("/srv/ghimera") / INSTANCE
SOCKET = Path("/run") / PLAN["account"] / "api.sock"
BINARY = "/opt/ghimera/current/bin/ghimera-native"


def offline():
    if (
        not __debug__
        or "testmode=systemd" not in Path("/proc/cmdline").read_text().split()
        or os.uname().machine != "x86_64"
        or not Path("/dev/vda").is_block_device()
        or os.listdir("/sys/class/net") != ["lo"]
        or not Path("/etc/systemd/system/ghimera-trial.service").is_file()
    ):
        raise SystemExit("use the offline systemd guest")


def provision(binary, settings, store, target, editions):
    watches.BINARY = str(binary)

    class Instance(watches.Bench):
        def options(self):
            return [
                "--state",
                store / "state",
                "--out",
                store / "out",
                "--replay",
                settings,
                "--decisions",
                settings / "decisions.toml",
            ]

    bench = Instance(settings)
    recipe = bench.watch("port", source="web_news")
    grant = watch_grant(bench, recipe)
    target_info = dict(id="news", directory=str(target))
    config = enable(bench, policy(store, "edge", [target_info], [grant], poll_seconds=1))
    ids = [deliver(bench, config, recipe, f"obs{n}", edition) for n, edition in enumerate(editions)]
    (report,) = bench.call("publish", "status", config)
    return dict(ids=ids, pending=report["publication"]["pending"])


def as_instance(*command):
    data = subprocess.check_output(command, user=UID, group=UID, extra_groups=[], timeout=60)
    return json.loads(data)


def control(*args):
    return subprocess.check_output(["systemctl", *args], text=True, timeout=90)


def running(unit, previous):
    def show():
        text = control("show", unit, "--property=ActiveState,MainPID,NRestarts,ControlGroup")
        return dict(row.split("=", 1) for row in text.splitlines())

    info = wait_until(
        show,
        lambda r: (
            r.get("ActiveState") == "active" and int(r["MainPID"]) > 1 and r["MainPID"] != previous
        ),
        timeout=65,
    )
    pid = Path("/proc") / info["MainPID"]
    assert pid.stat().st_uid == UID and (pid / "exe").resolve() == Path(BINARY)
    args = (pid / "cmdline").read_bytes().decode().split("\0")
    limits = PLAN["units"][unit]
    assert args[1] == limits["operation"] and "libpython" not in (pid / "maps").read_text()
    assert "NoNewPrivs:\t1" in (pid / "status").read_text()
    group = Path("/sys/fs/cgroup") / info["ControlGroup"].lstrip("/")
    assert int((group / "memory.max").read_text()) == limits["memory"]
    assert int((group / "pids.max").read_text()) == limits["tasks"]
    (files,) = (
        row.split()[3]
        for row in (pid / "limits").read_text().splitlines()
        if row.startswith("Max open files")
    )
    assert int(files) == limits["files"]
    return info


def check():
    offline()
    assert os.geteuid() == 0
    for directory in (CONFIG, STORE, TARGET):
        directory.mkdir(mode=0o700, parents=True)
        os.chown(directory, UID, UID)
    seed = as_instance(sys.executable, "-B", __file__, "seed")
    expected = PLAN["expected"]
    assert seed["pending"] == expected["deliveries"] and not (TARGET / "portable").exists()
    collector = f"ghimera@{INSTANCE}.service"
    publisher = f"ghimera-publisher@{INSTANCE}.service"
    units = (collector, publisher)
    control("start", collector)
    first = {u: running(u, None) for u in units}
    assert all(int(i["NRestarts"]) == 0 for i in first.values())

    def ops(*args):
        return as_instance(
            BINARY,
            "profiles",
            "api",
            SOCKET,
            "/v1/operations" + (args[0] if args else ""),
            *args[1:],
        )

    wait_until(SOCKET.exists, bool, timeout=30)
    status = wait_until(ops, lambda s: s["publication"]["pending"] == 0, timeout=45)
    stream = TARGET / "portable/v1" / INSTANCE / "news"

    def evidence():
        ids = []
        for path in sorted((stream / "complete").glob("*.json")):
            manifest = json.loads(path.read_bytes())
            objects(stream, manifest)
            ids.append(manifest["delivery_id"])
        return ids

    assert evidence() == seed["ids"]
    control("kill", "--kill-whom=main", "--signal=KILL", *units)
    second = {u: running(u, first[u]["MainPID"]) for u in units}
    wait_until(SOCKET.exists, bool, timeout=30)
    assert ops()["publication"]["pending"] == 0
    assert ops("/drain", "{}")["draining"]
    control("stop", *units)
    for unit in units:
        assert control("show", unit, "--property=ActiveState", "--value").strip() == "inactive"
        assert int(control("show", unit, "--property=ExecMainStatus", "--value")) == 0
    # The verifier now sees the recipient alone. Hide state, raw files and the local copy.
    STORE.rename(STORE.with_suffix(".offline"))
    report = as_instance(BINARY, "publish", "verify", stream)
    after = evidence()
    assert after == seed["ids"]
    result = dict(
        unit_count=len(units),
        service_restarts=int(second[collector]["NRestarts"]),
        publisher_restarts=int(second[publisher]["NRestarts"]),
        deliveries=report["deliveries"],
        originals=report["originals"],
        records=report["records"],
        pending=status["publication"]["pending"],
        second_publications=len(after) - seed["pending"],
        python_services=0,
        shutdown_status=0,
    )
    assert result == expected
    return result


if __name__ == "__main__":
    offline()
    assert sys.argv[1:] == ["seed"] and os.geteuid() == UID
    os.umask(0o077)
    shutil.copyfile("/stage/deploy/service.toml", CONFIG / "service.toml")
    print(json.dumps(provision(BINARY, CONFIG, STORE, TARGET, PLAN["editions"])))
