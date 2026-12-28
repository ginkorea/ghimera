"""Push actual watch and bounded runs through the Unix control API."""

import contextlib
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import time
from pathlib import Path
from unittest.mock import patch

import test_watch_command as watches
from control_fixtures import request, service, wait_until
from portable_processing import controller_loss
from portable_trial import deliver, enable, objects, policy, watch_grant


def requires_native_helper(binary):
    watches.BINARY = binary
    with watches.bench() as b:
        release = b.watch("operator")
        helper = b.root / "bwrap"
        helper.write_text("#!/usr/bin/python3\nraise AssertionError('unexpected launch')\n")
        helper.chmod(0o700)
        pages = b.root / "pages.toml"
        pages.write_text(f'schema = "ghimera.sealed-pages/1"\nbubblewrap = "{helper}"\n')
        command = [
            binary,
            "preflight",
            "--native-only",
            "--allow-sources",
            "outlet_fetch",
            "--decisions",
            b.root / "decisions.toml",
            release,
        ]
        for flags in (["--sealed-pages", pages], ["--worker", helper], ["--worker-pool", pages]):
            done = subprocess.run([*command, *flags], capture_output=True, timeout=10)
            assert done.returncode and b"--native-only" in done.stdout + done.stderr, done
        assert not (b.root / "state").exists()
        row = json.loads(subprocess.check_output([*command, "--detect-languages"], timeout=10))
        runtime = row["runtime"]
        assert runtime["native_only"] and runtime["operations"]["detect_language"] == "native"
        assert (
            runtime["operations"]["maintenance"]
            == runtime["operations"]["verification"]
            == "native"
        )


def storage_settings(binary):
    watches.BINARY = binary
    with watches.bench() as b:
        recipe = b.watch("harbour")
        args = ["run", *b.options(), "--raw-store", recipe]
        preflight = [
            binary,
            "preflight",
            "--native-only",
            "--allow-sources",
            "outlet_fetch",
            "--decisions",
            b.root / "decisions.toml",
            recipe,
        ]
        db = b.root / "state/watch-state.sqlite3"
        for key in (
            "GHIMERA_OUTBOX_STORAGE",
            "GHIMERA_RECEIPT_STORAGE",
            "GHIMERA_JOURNAL_STORAGE",
            "GHIMERA_RESULT_STORAGE",
        ):
            with patch.dict(os.environ, {key: "invalid-setting"}):
                for command in (preflight, [binary, *args]):
                    rejected = subprocess.run(command, capture_output=True, timeout=10)
                    message = rejected.stdout + rejected.stderr
                    assert rejected.returncode and key.encode() in message
                    assert b"invalid-setting" not in message
                    assert not db.parent.exists() and not b.delivered()
        with patch.dict(os.environ, GHIMERA_STATE_PAGE_BYTES="513"):
            for command in (preflight, [binary, *args]):
                rejected = subprocess.run(command, capture_output=True, timeout=10)
                assert rejected.returncode and not db.exists()
        for size in ("2048", "512"):
            storage = "gzip" if size == "512" else "plain"
            with patch.dict(
                os.environ, GHIMERA_STATE_PAGE_BYTES=size, GHIMERA_RECEIPT_STORAGE=storage
            ):
                info = json.loads(subprocess.check_output(preflight))
                assert info["runtime"]["new_state_page_bytes"] == int(size)
                assert info["runtime"]["receipt_storage"] == storage
                b.call(*args)
            with contextlib.closing(sqlite3.connect(db)) as state:
                assert state.execute("PRAGMA page_size").fetchone() == (2048,)
        assert len(b.delivered()) == 1


def idle_publisher(binary):
    plan = json.loads((Path(__file__).parent / "fixtures/portable-concurrent.json").read_bytes())[
        "idle"
    ]
    watches.BINARY = binary
    with watches.bench() as b:
        recipe = b.watch("harbour")
        target = b.root / "receiver"
        target.mkdir(mode=0o700)
        dest = dict(id="news", directory=str(target))
        config = enable(
            b,
            policy(
                b.root,
                "primary",
                [dest],
                [watch_grant(b, recipe)],
                poll_seconds=plan["poll_seconds"],
                wake_on_write=True,
            ),
        )
        first, second = plan["editions"]
        initial = deliver(b, config, recipe, "first", first)
        stream = target / "portable/v1/primary/news"
        child = subprocess.Popen([binary, "publish", "serve", config], stdout=subprocess.PIPE)

        def confirmed(n):
            manifests = wait_until(
                lambda: sorted((stream / "complete").glob("*.json")),
                lambda files: len(files) == n,
                timeout=plan["max_observation_seconds"],
            )
            return json.loads(manifests[-1].read_bytes())["delivery_id"]

        try:
            assert confirmed(1) == initial
            time.sleep(plan["arrival_after_idle_seconds"])
            update = deliver(b, config, recipe, "second", second)
            assert confirmed(2) == update
        finally:
            child.terminate()
            result, _ = child.communicate(timeout=10)
            assert child.returncode == 0
        assert json.loads(result)["verified"] == plan["deliveries"]
        (proof,) = b.call("publish", "verify", stream)
        for key in ("deliveries", "originals"):
            assert proof[key] == plan[key]


def watch_and_mission(binary, sample=None, *, split=False, archive=None):
    requires_native_helper(binary)
    storage_settings(binary)
    watches.BINARY = binary
    with watches.bench() as b:
        recipe = b.watch("harbour")
        target = b.root / "receiver"
        target.mkdir(mode=0o700)
        public = watch_grant(b, recipe)
        private = dict(public, mode="mission", destination="private", id="bounded")
        private.pop("subject")
        targets = [dict(id=name, directory=str(target)) for name in ("news", "private")]
        if split:
            targets[0].update(max_pending=1, max_bytes=1048576)
        config = enable(
            b, policy(b.root, "primary", targets, [public, private], max_pending=3 if split else 2)
        )
        sock = b.root / "control"
        command = [
            binary,
            "api",
            "--socket",
            sock,
            "--specs",
            b.root / "specs",
            "--allow-sources",
            "outlet_fetch",
            "--publication",
            config,
            *b.options(),
            "--raw-store",
            "--native-only",
            "--parallel-standing-sources",
            "--checkpoint-standing-on-stop",
        ]
        ids = {}
        with service(command, sock):
            assert (
                request(sock, "capabilities")["runtime"]["operations"]["publication"]
                == "native_publisher"
            )
            for mode in ("standing", "mission"):
                limits = {"max_requests": 20, "max_seconds": 90} if mode == "mission" else {}
                recipe = request(
                    sock,
                    "configurations",
                    dict(id=mode, mode=mode, recipe="harbour", **limits),
                    201,
                )
                start = {"run_now": True} if mode == "standing" else {}
                collection = request(
                    sock,
                    "collections",
                    dict(
                        configuration_id=recipe["id"],
                        revision=recipe["revision"],
                        idempotency_key=mode,
                        **start,
                    ),
                    202,
                )
                run = collection["active_run"]
                path = f"collections/{collection['id']}/runs/{run}"
                receipt = wait_until(
                    lambda path=path: request(sock, path), lambda row: "receipt" in row
                )["receipt"]
                feed = receipt["feed"]
                assert feed["written"] == 1 and not feed["delivery_pending"]
                ids[mode] = feed["batches"][0]["publication_id"]
                if mode == "standing":
                    route = f"collections/{collection['id']}"
            head = "operations/publication/checkpoints"
            queued = request(sock, head)
            assert queued["schema"] == "ghimera.publication-checkpoints/1"
            (review,) = b.call("publish", "review", config)
            assert queued["approval_sha256"] == review["review_sha256"]
            assert len(queued["streams"]) == 2
            assert all(
                tip == dict(admitted=1, through=0, last_manifest_sha256="")
                for tip in queued["streams"].values()
            )
            status = request(sock, "operations")
            for mode in ("standing", "mission"):
                counters = status["activity"][mode]
                assert counters["completed"] == 1 and counters["last_completed_ms"] > 0
                assert counters["failed"] == counters["extraction_failures"] == 0
            pressure = status["publication"]
            assert {row["delivery_id"] for row in pressure["oldest"]} == set(ids.values())
            assert pressure["pending"] == 2
            if split:
                # The watch exhausted its own allowance. The bounded mission
                # still acquired and queued its independently approved batch.
                assert not pressure["pressure"]
                news = pressure["by_destination"]["news"]
                assert news["max_pending"] == news["pending"] == 1
                assert 0 < news["pending_bytes"] < news["max_bytes"] == 1048576
                assert news["pressure"]
            else:
                assert pressure["pressure"]
            assert pressure["states"] == {"queued": 2}
            assert not pressure["queues_empty"] and pressure["pending_bytes"] > 0
            assert "last_verified" not in pressure
            (online,) = b.call("publish", "status", config)
            assert online["producer"] == "primary"
            # Age advances between the API snapshot and the command.
            assert online["publication"]["oldest_seconds"] >= pressure["oldest_seconds"]
            assert online["publication"] == dict(
                pressure, oldest_seconds=online["publication"]["oldest_seconds"]
            )
            resume = request(
                sock, route + "/actions", dict(action="run_now", idempotency_key="fresh"), 202
            )
            assert (
                request(sock, "operations/" + route.split("/")[1])["waiting_for"]
                == "publication_backpressure"
            )
            b.call("publish", "run", config)
            result = wait_until(
                lambda: request(sock, route + "/runs/" + resume["id"]), lambda r: "receipt" in r
            )
            assert not result["receipt"]["feed"]["written"]
            confirmed = request(sock, head)
            assert dict(confirmed, streams=queued["streams"]) == queued
            approval = b.root / "state/.ghimera-grants"
            detached = approval.with_suffix(".detached")
            approval.rename(detached)
            try:
                request(sock, head, None, 409)
            finally:
                detached.rename(approval)
            original = config.read_bytes()
            try:
                config.write_bytes(original + b"\n")
                request(sock, head, None, 409)
            finally:
                config.write_bytes(original)
            assert request(sock, head) == confirmed
            settled = request(sock, "operations")["publication"]
            assert settled["pending"] == 0 and settled["queues_empty"]
            assert not settled["oldest"] and not settled["states"] and not settled["pressure"]
            assert settled["last_verified"]["delivery_id"] in ids.values()
            assert settled["last_verified"]["at"] > 0
            if split:
                news = settled["by_destination"]["news"]
                assert not news["pressure"] and news["pending"] == news["pending_bytes"] == 0
            (online,) = b.call("publish", "status", config)
            assert online["publication"] == settled
        if archive:
            archive(config)
        published = {}
        for auth in public, private:
            stream = target / "portable/v1/primary" / auth["destination"]
            (checked,) = b.call("publish", "verify", stream)
            name = hashlib.sha256(("primary/" + auth["destination"]).encode()).hexdigest()
            assert confirmed["streams"][name] == dict(
                admitted=1, through=1, last_manifest_sha256=checked["last_manifest_sha256"]
            )
            assert confirmed["installation_sha256"] == checked["installation_sha256"]
            (path,) = (stream / "complete").glob("*.json")
            m = json.loads(path.read_bytes())
            assert m["approval"]["id"] == auth["id"]
            assert m["delivery_id"] == ids[auth["mode"]]
            published[auth["mode"]] = [
                value for key, value in objects(stream, m).items() if "/raw/" in key
            ]
        assert len(published["standing"]) == 1 and published["standing"] == published["mission"]
        if sample:
            shutil.copytree(target / "portable/v1/primary", sample / "primary")


if __name__ == "__main__":
    for encoding in ("plain", "gzip"):
        controller_loss(sys.argv[1], encoding)
    idle_publisher(sys.argv[1])
    watch_and_mission(sys.argv[1])
    watch_and_mission(sys.argv[1], split=True)
    print("OK independent watch and mission grants with API backpressure")
