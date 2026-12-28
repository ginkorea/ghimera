"""Run and independently check a disposable x86-64 Linux guest. No host mounts or NIC."""

import argparse
import json
import os
import signal
import subprocess
import time
from pathlib import Path

from qualification_report import history, inode_pressure, relocated_history, rows, scheduled
from sustained_report import digest, require

MODES = (
    "probe",
    "systemd",
    "quota",
    "cut",
    "resume",
    "relocation",
    "evidence",
    "recovery",
    "history",
)
BINARY = "root/opt/ghimera/current/bin/ghimera-native"


def boot(mode, disk, log):
    (kernel,) = Path("packages/lib/modules").glob("*/vmlinuz")
    qemu = [
        "tools/usr/bin/qemu-system-x86_64",
        "-nodefaults",
        "-no-user-config",
        "-no-reboot",
        "-display",
        "none",
        "-serial",
        "stdio",
        "-monitor",
        "none",
        "-nic",
        "none",
        "-M",
        "pc",
        "-cpu",
        "max",
        "-accel",
        "tcg,thread=multi",
        "-m",
        "2304M",
        "-smp",
        "3",
        "-L",
        str(Path("tools/usr/share/qemu").absolute()),
        "-bios",
        str(Path("tools/usr/share/seabios/bios-256k.bin").absolute()),
        "-kernel",
        kernel,
        "-append",
        "console=ttyS0 loglevel=4 panic=-1 root=/dev/vda rw rootwait=20 "
        f"rootflags=usrquota init=/init testmode={mode} random.trust_cpu=on "
        "selinux=0 audit=0 systemd.unit=ghimera-trial.target "
        "systemd.show_status=false systemd.log_target=console",
        "-drive",
        f"file={disk},format=raw,if=virtio,cache=writeback",
        "-sandbox",
        "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny",
    ]

    def expired(*_):
        raise TimeoutError(f"guest did not finish {mode}")

    with (
        log.open("x") as console,
        subprocess.Popen(
            qemu,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            env=dict(PATH="/usr/bin", TMPDIR=str(Path.cwd())),
        ) as vm,
    ):
        prior = signal.signal(signal.SIGALRM, expired)
        signal.alarm({"history": 2400, "scheduled": 14700, "transferred": 2400}.get(mode, 480))
        try:
            cut = False
            for line in vm.stdout:
                console.write(line)
                console.flush()
                if mode == "cut" and line.startswith("GHIMERA_CUT "):
                    vm.kill()
                    cut = True
                    break
            require(
                vm.wait() == (-signal.SIGKILL if cut else 0) and cut == (mode == "cut"),
                f"{mode} failed",
            )
        finally:
            signal.alarm(0)
            signal.signal(signal.SIGALRM, prior)
            if vm.poll() is None:
                vm.kill()


def transfer_readback(log, result):
    expected = json.loads(
        Path("root/native/tests/fixtures/resilience-guest-transfer.json").read_bytes()
    )
    proof = expected["replay"]
    source = Path("history-export.log")
    history(source)
    require(
        result["peer_refused"]
        and result["producer"] == expected["producer"]
        and result["consumer"] == expected["consumer"],
        "transfer authority mismatch",
    )
    host = relocated_history(source, False)
    guest = relocated_history(log, False)

    def inventory(path):
        return {r["kind"]: r["restored"] for r in rows(path) if "restored" in r}

    require(
        host == guest
        and inventory(source) == inventory(log)
        and len(host["sources"]) == proof["source_trees"]
        and host["original_digests"] == proof["distinct_source_sha256"]
        and host["totals"]["archives"] == proof["sealed_journals"]
        and host["totals"]["raw_links"] == proof["verified_raw_links"]
        and host["totals"]["rejected"] == proof["mismatched_member_rejections"],
        "changed source, delivery or location in transferred history",
    )
    return dict(result, coverage=guest, producer_log_sha256=digest(source))


def verify_quota_evidence(result):
    fixtures = Path("root/native/tests/fixtures")
    plan = json.loads((fixtures / "resilience-guest-quota.json").read_bytes())
    outputs = json.loads((fixtures / plan["delivery"]).read_bytes())
    watch = outputs["watch"]
    reading = result["delivery"]
    require(
        result["errno"] == plan["expected_error"]
        and result["hard_limit_kib"] == plan["hard_limit_kib"]
        and reading["delivery_free_bytes"] >= plan["minimum_free_bytes"]
        and reading["watch"] == watch["deliveries"]
        and reading["versions"] == watch["versions"]
        and reading["replay_candidates"] == watch["source_requests_after_kill"]
        and reading["independent"] == outputs["independent"]["deliveries"]
        and reading["pending"] == outputs["pending_after_recovery"],
        "incomplete recovery of a quota-limited delivery",
    )
    control = plan["acquisition"]
    transfer = result["transfer"]
    require(
        transfer["free_bytes"] >= plan["minimum_free_bytes"]
        and transfer["reason"] == control["refusal"]
        and transfer["committed"] == control["offset_after_failure"]
        and transfer["committed"]
        <= transfer["partial_bytes"]
        <= control["available_after_reservation"]
        and transfer["offsets"] == control["standing_ranges"] + control["research_ranges"]
        and transfer["units"] == control["research_units"]
        and transfer["objects"] == control["files"]
        and transfer["partials"] == control["expired_prefixes_after_recovery"]
        and transfer["references"] == control["checked_references"]
        and transfer["pending"] == control["pending_deliveries"]
        and transfer["studies"] == control["sealed_studies"],
        "quota-limited transfer lost its prefix, original or independent study",
    )


def verify(log, mode, binary):
    text = log.read_text()
    require(
        f"GHIMERA_GUEST_START {mode}\n" in text
        and f"{binary}  /opt/ghimera/current/bin/ghimera-native\n" in text,
        f"missing guest or wrong binary in {log}",
    )
    if mode == "systemd":
        require("ghimera.service: Deactivated successfully." in text, "unit did not stop cleanly")
    elif mode != "cut":
        require("GHIMERA_GUEST_EXIT 0\n" in text, f"guest trial failed, see {log}")
    if mode == "probe":
        install = rows(log)
        require(
            len(install) == 2
            and all(s["native_only"] and s["restored"] for s in install)
            and "temporary preview short write recovered" in text
            and "full snapshot volume left no partial copy" in text,
            "install or pressure failure",
        )
        return install
    if mode == "evidence":
        checks = rows(log)
        require(
            [v["edge"] for v in checks] == ["raw", "batch", "wal"]
            and all(v["pending"] == 1 for v in checks)
            and [v["delivered"] for v in checks] == [1, 1, 2]
            and checks[0]["acquired_again"]
            == checks[1]["acquired_again"]
            == checks[2]["duplicates"]
            == 0,
            "missing or duplicate delivery",
        )
        return checks
    if mode == "inodes":
        return inode_pressure(log)
    if mode == "scheduled":
        return scheduled(log, Path(BINARY), "expected")
    if mode == "history":
        return history(log)
    if mode == "recovery":
        counts = [
            {
                key: v[key]
                for key in (
                    "checked_raw_links",
                    "checked_research_archives",
                    "original_references",
                    "private_objects",
                    "pending_deliveries",
                )
            }
            for v in rows(log)
        ]
        require(
            "Recovered exact mixed inventory after ENOSPC, SIGKILL and relocation" in text
            and len(counts) == 2
            and counts[0]
            == counts[1]
            == dict(
                checked_raw_links=4004,
                checked_research_archives=1,
                original_references=2,
                private_objects=1,
                pending_deliveries=0,
            ),
            "guest recovery differs from control",
        )
        return counts
    marker = "GHIMERA_CUT " if mode == "cut" else "GHIMERA_VERIFIED "
    (result,) = [
        json.loads(row.removeprefix(marker)) for row in text.splitlines() if row.startswith(marker)
    ]
    if mode != "cut":
        require(result["mode"] == mode, "wrong guest verification")
    if mode == "transferred":
        return transfer_readback(log, result)
    if mode == "quota_evidence":
        verify_quota_evidence(result)
    return result


def qualify(directory, readback, include_schedule):
    os.chdir(directory)
    subprocess.run(["sha256sum", "--quiet", "-c", "SHA256SUMS"], check=True)
    binary = digest(Path(BINARY))
    out = Path("trials")
    if not readback:
        out.mkdir(mode=0o700)
    results = {}
    hashes = {}
    modes = list(MODES)
    if Path("root/native/tests/fixtures/resilience-guest-transfer.json").exists():
        modes.append("inodes")
    if Path("root/native/tests/guest_quota.py").is_file():
        modes.append("quota_evidence")
    if Path("history-export.log").is_file():
        modes.append("transferred")
    if include_schedule:
        modes.append("scheduled")
    for mode in modes:
        log = out / f"{mode}.log"
        if not readback:
            start = time.monotonic()
            disk = out / "run.ext4"
            if mode != "resume":
                require(not disk.exists() and not disk.is_symlink(), "choose a new test directory")
                subprocess.run(["cp", "--reflink=auto", "guest.ext4", disk], check=True)
            boot(mode, disk, log)
            if mode != "cut":
                disk.unlink()
            print(f"{mode} ran in {time.monotonic() - start:.2f}s", flush=True)
        results[mode] = verify(log, mode, binary)
        hashes[mode] = digest(log)
    require(
        all(results["cut"][k] == results["resume"][k] for k in ("jobs", "first_receipt")),
        "admissions or first receipt changed after reboot",
    )
    plan = json.loads(Path("root/native/tests/fixtures/resilience-guest.json").read_bytes())
    service, capacity, reboot = results["systemd"], results["quota"], results["resume"]
    installed = dict(plan["service"], mode="systemd", verified=True)
    units = Path("root/native/tests/fixtures/portable-units.json")
    if units.is_file():
        installed["instance"] = json.loads(units.read_bytes())["expected"]
    require(service == installed, "unit limits or publication evidence changed")
    require(
        capacity["errno"] == plan["quota"]["expected_error"]
        and capacity["hard_limit_kib"] == plan["quota"]["hard_limit_kib"]
        and capacity["free_bytes"] >= plan["quota"]["minimum_free_bytes"]
        and capacity["records"] == plan["quota"]["after"] * plan["quota"]["items_per_job"]
        and capacity["prior_verified"]
        and capacity.get("wal") == plan["quota"].get("wal"),
        "quota recovery failed",
    )
    require(
        sorted(reboot["jobs"].values()) == sorted(plan["power"]["expected_sites"])
        and reboot["recoveries"] == plan["power"]["recovery_attempts"]
        and reboot["records"] == plan["power"]["admissions"] * plan["power"]["items_per_job"],
        "reboot recovery failed",
    )
    transfer = results["relocation"]
    require(
        transfer["binary_sha256"] == binary
        and transfer["stale_refused"]
        and transfer["substitution_refused"]
        and transfer["checked_archives"] == 1
        and transfer["checked_batches"] == transfer["references"] == 2
        and transfer["digest"]
        == json.loads(Path("root/transfer/review.json").read_bytes())["digest"],
        "relocated transfer differs from the reviewed snapshot",
    )
    report = dict(
        schema="ghimera.guest-trial/1",
        emulated=True,
        machine="x86_64",
        vcpus=3,
        memory_mib=2304,
        revision=Path("revision").read_text().strip(),
        binary_sha256=binary,
        inputs_sha256=digest(Path("SHA256SUMS")),
        logs_sha256=hashes,
        results=results,
    )
    if not readback:
        with (out / "summary.json").open("x") as stream:
            json.dump(report, stream, sort_keys=True, indent=2)
    require(
        json.loads((out / "summary.json").read_text()) == report,
        "guest readback differs from report",
    )
    print("Verified offline guest trials", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "guest", type=Path, help="new private image from native/tools/build-test-guest.sh"
    )
    parser.add_argument(
        "--readback", action="store_true", help="check existing logs against the verified image"
    )
    parser.add_argument(
        "--scheduled",
        action="store_true",
        help="also qualify 181 scheduled edits and both triggers",
    )
    args = parser.parse_args()
    if os.geteuid() == 0 or not __debug__:
        parser.error("use a regular user with assertions enabled")
    qualify(args.guest, args.readback, args.scheduled)
