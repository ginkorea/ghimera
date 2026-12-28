"""Native spool, background publication and independent offline readback."""

import argparse
import contextlib
import gzip
import hashlib
import json
import shutil
import subprocess
import tempfile
from datetime import UTC
from pathlib import Path

import test_watch_command as watches

INVENTORY = json.loads((Path(__file__).parent / "fixtures/portable.json").read_text())
SHARED = INVENTORY["shared"]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def policy(root, producer, targets, grants, **options):
    state = root / "state"
    out = root / "out"
    for folder in state, out:
        folder.mkdir(mode=0o700, exist_ok=True)
    return dict(
        schema="ghimera.publication-config/1",
        producer=producer,
        state=str(state),
        out=str(out),
        destinations=targets,
        grants=grants,
        **options,
    )


def grant(scope, destination, **options):
    return dict(
        **scope,
        destination=destination,
        id=destination + "-" + scope["mode"],
        expires_at="2035-04-01T00:00:00Z",
        originals="required",
        **options,
    )


def watch_grant(b, path, dest="news", **options):
    (row,) = b.call("check", path)
    (scope,) = b.call("publish", "watch", path)
    assert scope["revision"] == row["sha256"] and scope["subject"] == row["watch_id"]
    return grant(
        dict(
            mode="standing",
            subject=row["watch_id"],
            source=row["record_source"],
            revision=row["sha256"],
        ),
        dest,
        **options,
    )


def write_policy(config, data):
    config.write_text(json.dumps(data))
    config.chmod(0o600)


def enable(b, data):
    config = b.root / "publication.json"
    write_policy(config, data)
    (approval,) = b.call("publish", "prepare", config)
    b.call("publish", "approve", config, approval["review_sha256"])
    b.call("publish", "check", config)
    return config


def deliver(b, config, watch, run, edition, url="https://one.test/a", extra=()):
    body = SHARED["original"].format(edition=edition)
    b.page(url, body)
    (receipt,) = b.call(
        "run",
        *b.options(),
        "--native-only",
        "--raw-store",
        "--publication",
        config,
        "--run-id",
        run,
        *extra,
        watch,
    )
    feed = receipt["feed"]
    assert feed["written"] == 1 and not feed["delivery_pending"], receipt
    (batch,) = feed["batches"]
    return batch["publication_id"]


def objects(stream, manifest):
    """Independent consumer, using no Ghimera code or SQLite."""
    assert manifest["schema"] == "ghimera.publication/1"
    owner = json.loads((stream / "producer.json").read_bytes())
    assert owner == dict(
        schema="ghimera.producer/1",
        **{k: manifest[k] for k in ("producer", "destination", "installation_sha256")},
    )
    body = {
        k: v
        for k, v in manifest.items()
        if k not in {"sequence", "delivery_id", "previous_manifest_sha256"}
    }
    assert (
        digest(json.dumps(body, sort_keys=True, ensure_ascii=False, separators=(",", ":")).encode())
        == manifest["delivery_id"]
    )
    members = {}
    for part in manifest["objects"]:
        sha = part["sha256"]
        assert part["key"] == f"objects/{sha[:2]}/{sha}"
        payload = (stream / part["key"]).read_bytes()
        assert len(payload) == part["bytes"] and digest(payload) == sha
        assert part["name"] not in members
        if part["role"] == "raw":
            payload = gzip.decompress(payload)
            assert (
                len(payload) == part["original_bytes"]
                and digest(payload) == part["original_sha256"]
            )
        members[part["name"]] = payload
    return members


def consume(root, previous):
    observations = {}
    articles = set()
    versions = set()
    originals = set()
    deliveries = set()
    aliases = {}
    for arrival in SHARED["ordered_with_retry"]:
        producer = arrival[0]
        seq = int(arrival[1:])
        stream = root / f"{producer}/news"
        manifest = json.loads((stream / f"complete/{seq:020d}.json").read_bytes())
        members = objects(stream, manifest)
        assert manifest["sequence"] == seq and manifest["producer"] == producer
        assert manifest["destination"] == "news" and manifest["mode"] == "standing"
        assert manifest["delivery_id"] == previous[arrival]
        assert manifest["records"] == 1 and manifest["format"] == "ghimera.external-item/2"
        deliveries.add(manifest["delivery_id"])
        row = json.loads(gzip.decompress(members[manifest["objects"][0]["name"]]))
        watch = row["watch"]
        assert watch["run_id"] == arrival and watch["spec_sha256"] == manifest["revision"]
        expected = SHARED["producers"][producer]
        article = expected["article"]
        articles.add(article)
        assert row["url"] == f"https://one.test/article-{article}"
        assert (
            row["version"] == seq and aliases.setdefault(article, row["item_id"]) == row["item_id"]
        )
        raw = row["provider_record"]["raw"]
        fingerprint = digest(members[raw["key"]])
        assert (
            fingerprint
            == watch["body_sha256"]
            == raw["sha256"]
            == SHARED["sha256"][expected["versions"][seq - 1]]
        )
        obs = (producer, row["item_id"], seq, watch["run_id"])
        assert observations.setdefault(obs, fingerprint) == fingerprint
        versions.add((article, fingerprint))
        originals.add(fingerprint)
    counts = dict(
        observations=len(observations),
        publisher_items=len(articles),
        publisher_versions=len(versions),
        source_digests=len(originals),
        deliveries=len(deliveries),
        original_links=len(observations),
    )
    assert counts == SHARED["counts"] and len(set(aliases.values())) == len(articles)
    return counts


def shared(binary, sample=None, *, archive=None):
    ids = {}
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        unrelated = root / SHARED["unrelated"]["key"]
        unrelated.parent.mkdir()
        unrelated.write_text(SHARED["unrelated"]["bytes"])
        before = unrelated.stat()
        with contextlib.ExitStack() as stack:
            nodes = {}
            for name, fixture in SHARED["producers"].items():
                b = stack.enter_context(watches.bench())
                url = "/article-" + str(fixture["article"])
                watch = b.watch("harbour", path=url, extra="[sites.extraction]\nmin_body_chars=1")
                config = enable(
                    b,
                    policy(
                        b.root,
                        name,
                        [dict(id="news", directory=directory, prefix="approved/")],
                        [watch_grant(b, watch)],
                    ),
                )
                nodes[name] = (b, config)
                for index, edition in enumerate(fixture["versions"], 1):
                    run = name + str(index)
                    ids[run] = deliver(b, config, watch, run, edition, "https://one.test" + url)
                assert not (root / f"approved/portable/v1/{name}").exists()
            processes = [
                subprocess.Popen([binary, "publish", "run", nodes[name][1]], stdout=subprocess.PIPE)
                for name in "bca"
            ]
            for process in processes:
                data, _ = process.communicate(timeout=20)
                assert (
                    process.returncode == 0 and json.loads(data)["publication"]["pending"] == 0
                ), data
            if archive:
                from concurrent.futures import ThreadPoolExecutor

                with ThreadPoolExecutor(3) as pool:
                    list(pool.map(archive, [node[1] for node in nodes.values()]))
            a, config = nodes["a"]
            a.call("publish", "reconcile", config, ids["a2"])
            for node, config in nodes.values():
                (report,) = node.call("publish", "run", config)
                assert report["verified"] == report["unresolved"] == 0
        # All producer directories have been removed, including replay fixtures.
        streams = root / "approved/portable/v1"
        for name, fixture in SHARED["producers"].items():
            stream = streams / name / "news"
            report = json.loads(
                subprocess.check_output([binary, "publish", "verify", stream], timeout=10)
            )
            assert report["records"] == report["originals"] == len(fixture["versions"])
            if report["records"] > 1:
                (first, second) = sorted((stream / "complete").glob("*.json"))
                after = digest(first.read_bytes())
                assert json.loads(second.read_bytes())["previous_manifest_sha256"] == after
                delta = json.loads(
                    subprocess.check_output(
                        [binary, "publish", "verify", stream, "--after", "1", "--anchor", after],
                        timeout=10,
                    )
                )
                assert delta["records"] == 1 and delta["through"] == 2
        info = consume(streams, ids)
        assert (
            before.st_mtime_ns == unrelated.stat().st_mtime_ns
            and unrelated.read_text() == SHARED["unrelated"]["bytes"]
        )
        if sample:
            for producer in SHARED["producers"]:
                shutil.copytree(streams / producer, Path(sample) / producer)
        return info


def parallel():
    with watches.bench() as b:
        root = b.root / "receiver"
        root.mkdir(mode=0o700)
        recipe = b.watch("harbour")
        data = policy(
            b.root,
            "primary",
            [dict(id="news", directory=str(root))],
            [watch_grant(b, recipe)],
            directory_workers=4,
        )
        config = enable(b, data)
        stream = root / "portable/v1/primary/news"
        previous = ""
        ids = [
            deliver(b, config, recipe, f"item-{n}", edition) for n, edition in enumerate("XYZ" * 8)
        ]
        assert len(ids) == len(set(ids))
        (report,) = b.call("publish", "run", config)
        assert report["verified"] == len(ids) and not report["unresolved"]
        (report,) = b.call("publish", "verify", stream)
        assert report["deliveries"] == report["records"] == len(ids)
        for i, identity in enumerate(ids, start=1):
            wire = (stream / f"complete/{i:020d}.json").read_bytes()
            manifest = json.loads(wire)
            assert manifest["delivery_id"] == identity
            assert manifest.get("previous_manifest_sha256", "") == previous
            objects(stream, manifest)
            previous = digest(wire)
        assert len(list((stream / "objects").glob("*/*"))) == len(ids) + 3
        (again,) = b.call("publish", "run", config)
        assert again["verified"] == again["publication"]["pending"] == 0


def pressure():
    with watches.bench() as b:
        root = b.root / "receiver"
        root.mkdir(mode=0o700)
        recipe = b.watch("harbour")
        limit = INVENTORY["backlog"]
        data = policy(
            b.root,
            "primary",
            [dict(id="news", directory=str(root))],
            [watch_grant(b, recipe)],
            max_pending=limit["deliveries"],
            max_bytes=limit["bytes"],
        )
        config = enable(b, data)
        first = deliver(b, config, recipe, "start", "X")
        second = deliver(b, config, recipe, "edit", "Y")
        (report,) = b.call("publish", "status", config)
        assert report["publication"]["pressure"]
        (run,) = b.call("run", *b.options(), "--raw-store", "--publication", config, recipe)
        assert run["what"] == "publication_backpressure"
        independent = b.watch("inland", host="two.test")
        (run,) = b.call("run", *b.options(), "--raw-store", "--publication", config, independent)
        assert run["feed"]["written"] == 1
        assert "publication_id" not in run["feed"]["batches"][0]
        # A changed approval does not authorize work already staged for another recipient.
        data["destinations"][0]["prefix"] = "other/"
        write_policy(config, data)
        (result,) = b.call("publish", "run", config, code=1)
        assert result["publication"]["states"] == {"held": 2} and not (root / "other").exists()
        data["destinations"][0].pop("prefix")
        write_policy(config, data)
        for delivery in (second, first):
            b.call("publish", "reconcile", config, delivery, code=int(delivery == second))
        b.call("publish", "reconcile", config, second)
        assert deliver(b, config, recipe, "return", "X") not in {first, second}
        b.call("publish", "run", config)
        (report,) = b.call("publish", "verify", root / "portable/v1/primary/news")
        assert report["records"] == 3
        rows = sorted(
            (r for r in b.delivered() if r["watch"]["watch_id"] == "harbour"),
            key=lambda r: r["version"],
        )
        assert [r["version"] for r in rows] == SHARED["holdout"]["versions"]
        assert [r["watch"]["body_sha256"] for r in rows] == [
            SHARED["sha256"][k] for k in SHARED["holdout"]["return_to_original"]
        ]
        # Removing either mount can't initialize an empty replacement.
        for key in ("out", "state"):
            path = Path(data[key])
            old = path.with_suffix(".old")
            path.rename(old)
            b.call("run", *b.options(), "--raw-store", "--publication", config, recipe, code=1)
            assert not path.exists()
            path.mkdir(mode=0o700)
            b.call("run", *b.options(), "--raw-store", "--publication", config, recipe, code=1)
            assert not list(path.iterdir())
            path.rmdir()
            old.rename(path)


def protected_response():
    for scope in ("required", "metadata"):
        with watches.bench() as b:
            path = b.watch("private")
            target = b.root / "receiver"
            target.mkdir(mode=0o700)
            config = enable(
                b,
                policy(
                    b.root,
                    "sender",
                    [dict(id="news", directory=str(target))],
                    [dict(watch_grant(b, path), originals=scope)],
                ),
            )
            marker = target / ".ghimera-recipient"
            provisioned = marker.read_bytes()
            secret = "https://one.test/file?%2573ig=private-token"
            body = f"<h1>Notice</h1><article>New notice.</article><!-- {secret} -->"
            b.page("https://one.test/a", body)
            args = (*b.options(), "--raw-store", "--publication", config, path)
            process = subprocess.run(
                [watches.BINARY, "run", *args], capture_output=True, text=True, timeout=10
            )
            assert process.returncode == 0
            assert "private-token" not in process.stdout + process.stderr
            feed = json.loads(process.stdout)["feed"]
            (sent,) = b.call("publish", "run", config)
            status = sent["publication"]
            assert "private-token" not in json.dumps(status)
            assert status["pending"] == 0
            local = status["staged_outbox"]
            if scope == "required":
                assert feed["batches"][0]["refused"] == "private_locator"
                assert feed["written"] == 0 and feed["delivery_pending"]
                assert not status["queues_empty"] and sent["verified"] == 0
                assert local["records"] == local["entries"] == local["reserved"] == 1
                assert local["payload_bytes"] > len(body) and local["oldest_attempt_at"] > 0
                assert local["action"] == "inspect_collector_receipts"
                b.page("https://one.test/a", "<article>Unrelated edit</article>")
                (held,) = b.call("run", *args)
                assert held["what"] == "private_locator"
                (again,) = b.call("publish", "status", config)
                assert again["publication"]["staged_outbox"] == local
                assert list(target.iterdir()) == [marker] and marker.read_bytes() == provisioned
            else:
                assert feed["written"] == sent["verified"] == 1
                assert local["entries"] == 0 and status["queues_empty"]
                stream = target / "portable/v1/sender/news"
                (result,) = b.call("publish", "verify", stream)
                assert result["originals"] == 0 and result["records"] == 1
                manifest = json.loads(next((stream / "complete").glob("*.json")).read_bytes())
                (payload,) = objects(stream, manifest).values()
                assert b"private-token" not in gzip.decompress(payload)


def metadata_only(sample=None, *, archive=None):
    with watches.bench() as b:
        d = b.root / "decisions.toml"
        d.write_text(d.read_text().replace('"obey"', '"api_terms"').replace('["*"]', '["discord"]'))
        recipe = b.watch("notice", source="discord", schema=2)
        recipe.write_text(
            recipe.read_text().split("seeds =")[0]
            + """terms_decision="fixture"
discord_public_paths = ["/public"]
item_kind = "channel_message"
[[sites.seeds]]
kind = "api"
url = "https://one.test/public/messages"
[sites.seeds.api]
[sites.seeds.records]
path = "messages"
id = "{id}"
title = "{title}"
body = "{text}"
url = "https://one.test/public/message/{id}"
published = "published"
    withdrawal_field = "state.deleted"
require = ["title", "text"]
"""
        )
        target = b.root / "recipient"
        target.mkdir(mode=0o700)
        c = enable(
            b,
            policy(
                b.root,
                "timeline",
                [dict(id="news", directory=str(target))],
                [dict(watch_grant(b, recipe), originals="metadata")],
            ),
        )
        for i, t in enumerate(("X", "Y", "")):
            item = (
                dict(
                    id="public-id",
                    text=t + " content text",
                    title="unshared",
                    published="2026-01-02T01:00:00Z",
                )
                if t
                else dict(id="public-id", published="2026-01-02T01:00:00Z", state={"deleted": True})
            )
            b.page(
                "https://one.test/public/messages",
                json.dumps({"messages": [item]}),
                "application/json",
            )
            (r,) = b.call(
                "run",
                *b.options(),
                "--raw-store",
                "--run-id",
                "round" + str(i),
                "--publication",
                c,
                recipe,
            )
            assert r["feed"]["written"] == 1
        (drained,) = b.call("publish", "run", c)
        assert drained["verified"] == 3
        if archive:
            archive(c)
        stream = target / "portable/v1/timeline/news"
        (offline,) = b.call("publish", "verify", stream)
        assert offline["records"] == 3 and offline["originals"] == offline["media"] == 0
        records = []
        for path in sorted((stream / "complete").glob("*.json")):
            m = json.loads(path.read_text())
            assert m["format"] == "ghimera.publication-metadata/1"
            assert m["approval"]["originals"] == "metadata"
            (member,) = m["objects"]
            assert member["role"] == "metadata"
            assert (
                digest((b.root / "out" / member["name"]).read_bytes()) == m["source_batch_sha256"]
            )
            (payload,) = objects(stream, m).values()
            row = json.loads(gzip.decompress(payload))
            assert set(row) == {
                "schema",
                "record_source",
                "watch_id",
                "spec_sha256",
                "run_id",
                "site_id",
                "item_id",
                "version",
                "change",
                "fetched_at",
                "published_at",
                "terms_decision_id",
            }
            records.append((row["version"], row["change"]))
        assert records == [(1, "new"), (2, "changed"), (3, "withdrawn")]
        assert len(list((stream / "objects").rglob("?" * 64))) == 3
        if sample:
            shutil.copytree(stream, Path(sample) / "timeline/news")
        # A self-consistent transfer can still violate its schema.
        row["text"] = "private"
        damaged = gzip.compress((json.dumps(row) + "\n").encode())
        sha = digest(damaged)
        key = f"objects/{sha[:2]}/{sha}"
        (stream / key).parent.mkdir(exist_ok=True)
        (stream / key).write_bytes(damaged)
        member.update(bytes=len(damaged), sha256=sha, key=key)
        m.pop("delivery_id")
        seq = m.pop("sequence")
        previous = m.pop("previous_manifest_sha256")

        def wire(data):
            return json.dumps(
                data, sort_keys=True, ensure_ascii=False, separators=(",", ":")
            ).encode()

        m.update(sequence=seq, previous_manifest_sha256=previous, delivery_id=digest(wire(m)))
        path.write_bytes(wire(m) + b"\n")
        (failure,) = b.call("publish", "verify", stream, code=1)
        assert failure["reason"] == "metadata_scope", failure


def media(sample=None, *, archive=None):
    from base64 import b64decode
    from datetime import datetime, timedelta

    with watches.bench() as b:
        spec = b.watch(
            "photographs",
            source="web_news",
            schema=2,
            extra="""
abilities = ["pictures"]
[sites.media]
capture = true
kinds = ["image"]
[sites.extraction]
body = ["article"]
min_body_chars = 1
""",
        )
        photo = b64decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="
        )
        b.page(
            "https://one.test/a",
            "<h1>East</h1><article>Harbour report."
            '<img src="/first.png"><img src="/second.png"></article>',
        )
        for name in ("first", "second"):
            url = "https://one.test/" + name + ".png"
            b.page(url, "", "image/png")
            (b.root / "bodies" / b.pages[url]["body"]).write_bytes(photo)
        target = b.root / "target"
        target.mkdir(mode=0o700)
        config = enable(
            b,
            policy(
                b.root,
                "photographer",
                [dict(id="news", directory=str(target))],
                [watch_grant(b, spec, media=True)],
            ),
        )
        admissions = b.root / "media.json"
        args = (
            *b.options(),
            "--raw-store",
            "--publication",
            config,
            "--media-admissions",
            admissions,
        )

        def allow(entries):
            write_policy(
                admissions,
                dict(
                    schema="ghimera.media-admissions/1",
                    entries=entries,
                    expires_at=(datetime.now(UTC) + timedelta(minutes=10)).isoformat(),
                ),
            )

        allow([])
        (before,) = b.call("run", *args, "--run-id", "waiting", spec)
        (pending,) = before["media_pending"]
        allow(
            [
                dict(
                    source=pending["source"],
                    item_id=pending["item_id"],
                    content_sha256=pending["content_sha256"],
                    decision="allow",
                )
            ]
        )
        (after,) = b.call("run", *args, "--run-id", "ready", spec)
        assert before["feed"]["written"] == after["feed"]["written"] == 1
        (sent,) = b.call("publish", "run", config)
        assert sent["verified"] == 2
        if archive:
            archive(config)
        stream = target / "portable/v1/photographer/news"
        (report,) = b.call("publish", "verify", stream)
        assert report["bindings"] == report["records"] == 2 and report["media"] == 1
        marker = sorted((stream / "complete").glob("*.json"))[-1]
        last = json.loads(marker.read_bytes())
        decoded = objects(stream, last)
        (image,) = [part for part in last["objects"] if part["role"] == "media"]
        assert decoded[image["name"]] == photo
        (rows,) = [data.splitlines() for name, data in decoded.items() if name.endswith(".jsonl")]
        bindings = list(map(json.loads, rows))
        assert len(bindings) == 2 and len({r["ordinal"] for r in bindings}) == 2
        assert {r["sha256"] for r in bindings} == {digest(photo)}
        assert {r["vendor_url"] for r in bindings} == {
            "https://one.test/first.png",
            "https://one.test/second.png",
        }
        if sample:
            shutil.copytree(stream, Path(sample) / "photographer/news")
        blob = stream / image["key"]
        blob.write_bytes(photo[::-1])
        (refused,) = b.call("publish", "verify", stream, code=1)
        assert refused["reason"] == "object_mismatch"
        blob.write_bytes(photo)
        b.call("publish", "verify", stream)


def request_scope(sample=None, *, archive=None):
    with watches.bench() as b:
        target = b.root / "receiver"
        target.mkdir(mode=0o700)
        request_file = b.root / "request.json"

        def ask(name):
            request_file.write_text(watches.ask(name, "https://one.test/asked"))

        ask("answer")
        b.page("https://one.test/asked", "<article>Asked for</article>")
        (scope,) = b.call("publish", "request", request_file)
        recipe = b.watch("harbour")
        config = enable(
            b,
            policy(
                b.root,
                "requests",
                [dict(id=name, directory=str(target)) for name in ("news", "responses")],
                [watch_grant(b, recipe), grant(scope, "responses")],
            ),
        )
        args = (
            *b.options(),
            "--allow-sources",
            "outlet_fetch",
            "--raw-store",
            "--publication",
            config,
            request_file,
        )
        (result,) = b.call("request", *args)
        assert result["feed"]["written"] == 1, result
        ask("unbound")
        (bad,) = b.call("request", *args)
        assert bad["what"] == "missing_request_binding", bad
        (report,) = b.call("publish", "run", config)
        assert report["verified"] == 1
        if archive:
            archive(config)
        stream = target / "portable/v1/requests"
        assert not (stream / "news").exists()
        manifest = json.loads(next((stream / "responses/complete").glob("*.json")).read_bytes())
        assert all(manifest[key] == value for key, value in scope.items())
        b.call("publish", "verify", stream / "responses")
        if sample:
            shutil.copytree(stream, Path(sample) / "requests")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--sample")
    args = parser.parse_args()
    watches.BINARY = args.binary
    print(json.dumps(shared(args.binary, args.sample)))
    pressure()
    protected_response()
    parallel()
    request_scope(args.sample)
    metadata_only(args.sample)
    media(args.sample)
    print("OK native publication, overlap, replay, pressure, volumes and request binding")
