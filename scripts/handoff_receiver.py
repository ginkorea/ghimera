"""Synthetic comparison peers only. Read completed batches without producer state."""

import gzip
import json
import os
import signal
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from portable_trial import INVENTORY, digest, objects  # noqa: E402

PLAN = json.loads(
    (Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable-load.json").read_text()
)
HOUR = json.loads(
    (Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable-hour.json").read_text()
)
CONCURRENT = json.loads(
    (
        Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable-concurrent.json"
    ).read_text()
)
LOAD = INVENTORY["overload"]
RULES = PLAN["authorizations"]
LIMITS = PLAN["boundary"]
STREAM = Path(RULES["prefix"]) / "portable/v1" / RULES["producer"] / RULES["destination"]
running = True


def stop(*args):
    global running
    running = False


def decoded(batch):
    return [json.loads(line) for line in gzip.decompress(batch).splitlines()]


def checked(row, payload, watches=RULES["standing"]):
    binding = row["provider_record"]["raw"]
    watch = row["watch"]
    site = watch["site_id"]
    assert site in watches or site in RULES["mission"]
    assert row["url"] == watch["final_url"] and row["url"].startswith("https://" + site + ".test/")
    assert payload == PLAN["body"].format(title=row["title"]).encode()
    assert row["text"] == row["title"] + "\nEvidence."
    assert (
        len(payload) == binding["bytes"]
        and digest(payload) == binding["sha256"] == watch["body_sha256"]
    )
    return (site, row["url"], row["title"], binding["sha256"], row["version"])


def read_batch(stream, path, portable, watches):
    if portable:
        manifest = json.loads(path.read_bytes())
        assert manifest["format"] == "ghimera.external-item/2"
        assert (
            manifest["producer"] == RULES["producer"]
            and manifest["destination"] == RULES["destination"]
        )
        assert manifest["sequence"] == int(path.stem)
        members = objects(stream, manifest)
        rows = decoded(members.pop(manifest["objects"][0]["name"]))
        assert len(rows) == manifest["records"] and manifest["mode"] in ("mission", "standing")
        for row in rows:
            watch = row["watch"]
            assert (
                watch["watch_id"] == manifest["subject"]
                and watch["spec_sha256"] == manifest["revision"]
            )
            assert watch["site_id"] in (
                watches if manifest["mode"] == "standing" else RULES["mission"]
            )
        assert members.keys() == {r["provider_record"]["raw"]["key"] for r in rows}

        def body(r):
            return members[r["key"]]
    else:
        rows = decoded(path.read_bytes())

        def body(r):
            return gzip.decompress((stream / r["key"]).read_bytes())

    run = rows[0]["watch"]["run_id"]
    assert all(row["watch"]["run_id"] == run for row in rows)
    return dict(
        run=run, records=[checked(r, body(r["provider_record"]["raw"]), watches) for r in rows]
    )


def receive(root, profile, receiver_ms=LOAD["slow_receiver_ms"]):
    portable = profile != "legacy"
    hourly = profile == "hour"
    watches = [w["name"] for w in HOUR["watches"]] if hourly else RULES["standing"]
    stream = root / (STREAM if portable else RULES["prefix"])
    complete = stream / ("complete" if portable else "batches")
    seen = set()
    with (root / "receipts").open("xb", buffering=0) as output:
        while running:
            if hourly:
                # Follow a per-producer high-water mark through the long run.
                path = complete / f"{len(seen) + 1:020d}.json"
                paths = [path] if path.is_file() else []
            else:
                paths = sorted(
                    set(complete.glob("*.json" if portable else "*.items.jsonl.gz")) - seen
                )
            if not paths:
                time.sleep(0.05)
            for path in paths:
                arrived = read_batch(stream, path, portable, watches)
                time.sleep(receiver_ms / 1000)
                line = json.dumps(arrived).encode() + b"\n"
                assert output.write(line) == len(line)
                os.fsync(output.fileno())
                # The test clock samples after the receiver's durable commit.
                print(time.monotonic(), flush=True)
                seen.add(path)


def transfer(path, wire):
    if not path.exists():
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        temporary = path.with_suffix(".part")
        with temporary.open("xb") as out:
            out.write(wire)
            out.flush()
            os.fsync(out.fileno())
        temporary.rename(path)
        parent = os.open(path.parent, os.O_DIRECTORY)
        try:
            os.fsync(parent)
        finally:
            os.close(parent)
    assert path.read_bytes() == wire


def copy_batch(root, batch, stream, approvals):
    wire = batch.read_bytes()
    rows = decoded(wire)
    site = rows[0]["watch"]["site_id"]
    assert site in approvals
    for row in rows:
        watch = row["watch"]
        assert watch["site_id"] == site and watch["spec_sha256"] == approvals[site]
        key = row["provider_record"]["raw"]["key"]
        assert not Path(key).is_absolute() and ".." not in Path(key).parts
        data = (root / key).read_bytes()
        checked(row, gzip.decompress(data))
        transfer(stream / key, data)
    transfer(stream / "batches" / batch.name, wire)
    return wire


def legacy(root, target):
    """The separately scheduled copy pattern using the unmodified M12 spool."""
    stream = target / RULES["prefix"]
    authorization = root / "approved.json"
    approvals = json.loads(authorization.read_bytes())
    seen = set()
    settled = set()
    attempts = 0
    while running:
        started = time.monotonic()
        if os.access(stream, os.W_OK):
            sources = [root / "out"]
            missions = root / "state/missions"
            if missions.exists():
                sources.extend(p for p in missions.iterdir() if p.name not in settled)
            for source in sources:
                for path in source.rglob("*.items.jsonl.gz"):
                    if path in seen or path.relative_to(source).parts[:2] not in {
                        ("evidence", "outlet_fetch"),
                        ("external", "outlet_fetch"),
                    }:
                        continue
                    assert json.loads(authorization.read_bytes()) == approvals
                    wire = copy_batch(source, path, stream, approvals)
                    transfer(root / ".shipped" / path.name, (digest(wire) + "\n").encode())
                    seen.add(path)
                    if source.parent == missions:
                        settled.add(source.name)
        else:
            attempts += 1
        while running and time.monotonic() < started + LIMITS["poll_seconds"]:
            time.sleep(0.02)
    print(json.dumps(dict(verified=len(seen), offline_polls=attempts)))


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("receiver checks require Python assertions")
    signal.signal(signal.SIGTERM, stop)
    if sys.argv[1] == "legacy":
        legacy(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        assert sys.argv[1] == "receiver"
        assert sys.argv[3] in ("portable", "legacy", "hour")
        delay = int(sys.argv[4]) if len(sys.argv) > 4 else LOAD["slow_receiver_ms"]
        receive(Path(sys.argv[2]), sys.argv[3], delay)
