"""Cross the real service boundary with the frozen synthetic protocol inventory."""

import concurrent.futures
import gzip
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import time
import tomllib
from pathlib import Path
from unittest.mock import patch

from control_fixtures import request, wait_until
from test_service_command import research_fixture

HERE = Path(__file__).parent
INVENTORY = json.loads((HERE / "fixtures/delegation.json").read_text())


def setup(f, server, base):
    folder = f.root / "recipes/profiles"
    folder.mkdir(parents=True)
    file = folder / "catalog.json"
    source = HERE.parents[1] / "examples/delegation.toml"
    catalog = tomllib.loads(source.read_text())
    # Explicit run_now trials count every request. Keep scheduled runs several
    # days away, including on leap days. Timed fixtures set their own schedule.
    catalog["profiles"]["monitor"]["schedule"] = (
        "0 0 15 * *" if time.gmtime().tm_mday <= 10 else "0 0 5 * *"
    )
    server.page = "<article><h1>Harbour</h1><p>The eastern port is open this morning.</p></article>"
    address = base.split("//")[1]
    base = base.replace("127.0.0.1", "localhost.localdomain")
    catalog["sites"]["direct"].update(
        hosts=["localhost.localdomain"], seeds=[{"kind": "item", "url": base + "/start"}]
    )
    for plan in catalog["profiles"].values():
        plan["enabled"] = True
    catalog["profiles"]["study"]["limits"].update(
        max_questions=2, max_queries_per_round=2, max_pages_per_round=3
    )
    options = (
        "--specs",
        str(folder.parent),
        "--allow-sources",
        "outlet_fetch,web_news",
        "--test-server",
        address,
        "--test-server",
        f"[::1]:{server.server_port}",
    )
    with (f.root / "decisions.toml").open("a") as decisions:
        decisions.write(
            '[[decision]]\nid="direct"\nsources=["web_news"]\nhosts=["localhost.localdomain"]\ndecision="collect"\nrobots="obey"\n'
        )
        decisions.write(
            '[[decision]]\nid="metered"\nsources=["web_news"]\nhosts=["example.org"]\ndecision="collect"\nrobots="api_terms"\n'
        )
    return catalog, file, options


def response(f, url, body, kind="application/json", status=200):
    index = f.root / "index.jsonl"
    name = str(index.stat().st_size)
    (f.root / "bodies" / name).write_text(body)
    with index.open("a") as responses:
        print(
            json.dumps(
                {"url": url, "status": status, "body": name, "headers": {"content-type": kind}}
            ),
            file=responses,
        )


def api_pages(f):
    frozen = INVENTORY["api"]

    def row(key):
        return dict(id=key.split("-")[0], title=key, date=frozen["publication"][key])

    endpoint = "https://example.org/notices"
    first = [row(key) for key in ("before", "A", "B")]
    first[1]["replies"] = [row("A1")]
    second = [row(key) for key in frozen["pages"][1]]
    response(f, endpoint, json.dumps(dict(results=first, next=endpoint + "?after=second")))
    response(f, endpoint + "?after=second", json.dumps(dict(results=second)))


def approve(f, file, catalog):
    review = request(f.sock, "profiles")
    for name, binding in catalog["delegations"].items():
        binding.update(enabled=True, approval=review["delegations"][name]["required_approval"])
    file.write_text(json.dumps(catalog))
    preview = request(f.sock, "catalog/preview", {})
    request(f.sock, "catalog/activate", {"base": preview["base"], "review": preview["review"]})


def verify_returned_records(folder, evidence):
    delivered = read_items(folder)
    remaining = [row["item"] for row in evidence["records"]]
    assert len(delivered) == len(remaining)
    for item in delivered:
        key = item["provider_record"]["raw"].pop("key")
        stored = folder / key
        assert (
            hashlib.sha256(gzip.decompress(stored.read_bytes())).hexdigest()
            == item["watch"]["body_sha256"]
        )
        remaining.remove(item)
    assert not remaining
    return delivered


def returned(f, job):
    route = "delegations/" + job["run_id"]
    result = wait_until(
        lambda route=route: request(f.sock, route), lambda r: r["phase"] != "collecting", timeout=40
    )
    if result["phase"] != "accepted":
        print(
            json.dumps(request(f.sock, "collections/" + job["collection_id"] + "/runs"))[:4800],
            flush=True,
        )
    assert result["phase"] == "accepted", result
    research = job["run_id"]
    study = wait_until(
        lambda: f.http("GET", "/runs/" + research),
        lambda r: r["phase"] in ("completed", "failed", "held"),
        timeout=45,
    )
    assert study["phase"] == "completed", (
        study,
        (f.root / "research" / (research + ".log")).read_text(),
    )
    result_file = f.root / "research" / (research + ".output/result.json")
    harvest = json.loads(result_file.read_text())["harvest"]
    evidence = harvest["delegation"]
    assert result["return"]["sha256"] == evidence["sha256"] == harvest["goal"]["delegation_sha256"]
    verify_returned_records(f.root / "state/missions" / job["collection_id"], evidence)
    check = [f.binary, "research", "--bindings", str(f.root / "names.json"), "--check"]
    subprocess.run(
        [*check, str(result_file.parent), "--with-records"], check=True, stdout=sys.stderr
    )
    tampered = f.root / "invalid.json"
    altered = json.loads(result_file.read_text())
    altered["harvest"]["delegation"]["usage"]["requests"] += 1
    tampered.write_text(json.dumps(altered))
    assert subprocess.run([*check, str(tampered)], capture_output=True).returncode == 1
    if evidence["records"]:
        altered = json.loads(result_file.read_text())
        altered["harvest"]["delegation"]["records"][0]["item"]["title"] = "tampered"
        tampered.write_text(json.dumps(altered))
        assert subprocess.run([*check, str(tampered)], capture_output=True).returncode == 1
    assert harvest["documents"], "direct collection still runs"
    return evidence, harvest


def blocked_page(f):
    path = (
        f.root
        / "bodies"
        / json.loads((f.root / "index.jsonl").read_text().splitlines()[-1])["body"]
    )
    saved = path.with_suffix(".saved")
    path.rename(saved)
    os.mkfifo(path, 0o600)
    return path, saved


def interrupted_handoff(binary):
    """A conflicting staged research request must never replace the approved return."""
    with research_fixture(binary, research_jobs=1) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_units=2)
        _, catalog["sites"]["port"] = alternate(f, rule)
        file.write_text(json.dumps(catalog))
        path, saved = blocked_page(f)
        with f.running(*options) as proc:
            approve(f, file, catalog)
            start = "profiles/study/start"
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="handoff",
                delegation=dict(binding="notices"),
            )
            job = request(f.sock, start, payload, 202)
            route = "delegations/" + job["run_id"]
            wait_until(lambda: request(f.sock, route), lambda r: r.get("unsettled_attempt") == 2)
            capacity = request(f.sock, "operations")["research"]
            assert capacity["available"] == 0 and capacity["pending_returns"] == 1
            f.http("POST", "/runs", {"intent": "What happened?", "languages": ["en"]}, status=409)
            request(
                f.sock, "operations/research/retire", dict(run_id=job["run_id"], apply=True), 409
            )
            pending = f.root / "research" / (job["run_id"] + ".request")
            pending.write_text("{}")
            pending.chmod(0o600)
            with path.open("r+b", buffering=0) as pipe:
                pipe.write(saved.read_bytes())
            refusal = wait_until(
                lambda: request(f.sock, route), lambda r: r["phase"] != "collecting"
            )
            assert (
                refusal["phase"] == "handoff_held"
                and refusal["reason"] == "research_admission_refused"
            ), refusal
            assert refusal["usage"]["records"] == 2 and pending.read_text() == "{}"
            proc.kill()
            proc.wait(timeout=5)
        pending.rename(f.root / "conflicting.request")
        saved.replace(path)
        with f.running(*options):
            assert request(f.sock, start, payload, 202) == job
            assert request(f.sock, route)["phase"] == "handoff_held"
            request(f.sock, route + "/retry", dict(request_sha256="0" * 64), 409)
            retry = dict(request_sha256=job["request_sha256"])
            request(f.sock, route + "/retry", retry, 202)
            evidence, _ = returned(f, job)
            assert evidence["usage"]["units"] == 2
            assert (
                len(request(f.sock, "collections/" + job["collection_id"] + "/runs")["items"]) == 1
            )
            request(f.sock, route + "/retry", retry, 409)
            with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                assert db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                ).fetchall() == [("2",)]


def revoke(binary):
    with research_fixture(binary) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_units=2)
        _, catalog["sites"]["port"] = alternate(f, rule)
        file.write_text(json.dumps(catalog))
        path, saved = blocked_page(f)
        with f.running(*options):
            approve(f, file, catalog)
            start = "profiles/study/start"
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="blocked",
                delegation=dict(binding="notices"),
            )
            job = request(f.sock, start, payload, 202)
            route = "delegations/" + job["run_id"]
            pending = wait_until(
                lambda: request(f.sock, route), lambda r: r.get("unsettled_attempt") == 2
            )
            assert pending["usage"]["records"] == 1
            rule.update(enabled=False, max_records=24)
            file.write_text(json.dumps(catalog))
            preview = request(f.sock, "catalog/preview", {})
            request(
                f.sock, "catalog/activate", dict(base=preview["base"], review=preview["review"])
            )
            request(f.sock, start, dict(payload, idempotency_key="revoked"), 409)
            # Release the in-flight replay read after activation. The new grant cannot apply.
            with path.open("r+b", buffering=0) as pipe:
                pipe.write(saved.read_bytes())
            result = wait_until(lambda: request(f.sock, route), lambda r: r["phase"] == "cancelled")
            assert result["request"]["max_records"] == 16 and "return" not in result
        saved.replace(path)
        with f.running(*options):
            assert request(f.sock, route)["phase"] == "cancelled"
            assert not (f.root / "research" / (job["run_id"] + ".output")).exists()
            assert (
                request(f.sock, "profiles")["delegations"]["notices"]["required_approval"]
                != rule["approval"]
            )


def metered(binary, *, interrupt=False):
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_TEST_API_KEY="synthetic-api-secret"),
    ):
        catalog, file, options = setup(f, server, base)
        api_pages(f)
        if interrupt:
            catalog["profiles"]["study"]["limits"]["max_pages_per_round"] = 4
            catalog["delegations"]["notices"].update(max_requests=3, max_units=6)
            # Block inside the second provider attempt, after its durable reservation.
            path, saved = blocked_page(f)

        def assess(prompt):
            cited = [
                w["citation"]
                for w in prompt["evidence"]["windows"]
                if w["citation"]["quote"] == "A-edit"
            ]
            return {
                "citations": cited,
                "reason": "The corrected notice gives only part of the answer",
            }

        server.assess = assess
        file.write_text(json.dumps(catalog))
        with f.running(*options) as proc:
            start = "profiles/study/start"
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="start",
                delegation=dict(binding="notices"),
            )
            request(f.sock, start, payload, 409)
            approve(f, file, catalog)
            preview = dict(revision=payload["revision"], delegation=payload["delegation"])
            proposed = request(f.sock, "profiles/study/preview", preview)
            assert proposed["route"] == "api" and "collection_id" not in proposed
            for change in (
                {"binding": "unknown"},
                {"until": proposed["until"] + 1},
                {"max_requests": proposed["max_requests"] + 1},
                {"fields": ["secret"]},
            ):
                invalid = dict(preview, delegation={**payload["delegation"], **change})
                request(f.sock, "profiles/study/preview", invalid, 409)
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                jobs = list(pool.map(lambda _: request(f.sock, start, payload, 202), range(4)))
            assert jobs.count(jobs[0]) == 4
            request(
                f.sock, start, dict(payload, delegation=dict(binding="notices", max_units=2)), 409
            )
            if interrupt:
                route = "delegations/" + jobs[0]["run_id"]
                status = wait_until(
                    lambda: request(f.sock, route), lambda r: r.get("unsettled_attempt") == 2
                )
                assert status["usage"]["records"] == 3
                request(f.sock, start, dict(payload, idempotency_key="capacity"), 409)
                proc.kill()
                proc.wait(timeout=5)
                saved.replace(path)
            else:
                returned(f, jobs[0])
        with f.running(*options):
            assert request(f.sock, start, payload, 202) == jobs[0]
            if interrupt:
                held = wait_until(
                    lambda: request(f.sock, route),
                    lambda r: r.get("hold") == "provider_outcome_unknown",
                )
                decision = dict(
                    request_sha256=held["request_sha256"], attempt=2, action="retain_charge"
                )
                request(f.sock, route + "/reconcile", dict(decision, attempt=1), 409)
                request(f.sock, route + "/reconcile", decision)
                request(f.sock, route + "/reconcile", decision, 409)
            evidence, harvest = returned(f, jobs[0])
            records = [row["item"] for row in evidence["records"]]
            (edited,) = [row for row in evidence["records"] if row["item"]["version"] == 2]
            result = json.loads(
                (f.root / "research" / (jobs[0]["run_id"] + ".output/result.json")).read_text()
            )
            (citation,) = result["rounds"][0]["assessment"]["coverage"][0]["citations"]
            assert (
                citation["document_sha256"] == edited["citation_sha256"]
                and citation["quote"] == "A-edit"
            )
            with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                charges = db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                ).fetchall()
                assert [int(v) for (v,) in charges] == [6 if interrupt else 4], charges
            assert sorted(f"{r['title'].split('-')[0]}:{r['version']}" for r in records) == sorted(
                INVENTORY["api"]["versions"]
            )
            (child,) = [r for r in records if r["title"] == "A1"]
            assert child["thread"]["parent_id"] == "A"
            assert (
                evidence["usage"]["requests"] == 2 + interrupt
                and evidence["usage"]["units"] == 4 + 2 * interrupt
            )
            assert "synthetic-api-secret" not in json.dumps(evidence)
            assert evidence["status"] == "exhausted"
            if not interrupt:
                narrow = dict(
                    payload,
                    idempotency_key="narrow",
                    delegation=dict(binding="notices", max_records=1),
                )
                limited, _ = returned(f, request(f.sock, start, narrow, 202))
                assert limited["usage"]["requests"] == 1 and len(limited["records"]) == 1
                assert "record_limit" in limited["omissions"] and limited["status"] == "partial"
                assert limited["records"][0]["source_id"] == "A"
                mixed = json.loads(
                    (f.root / "research" / (jobs[0]["run_id"] + ".output/result.json")).read_text()
                )
                mixed["harvest"]["delegation"] = limited
                path = f.root / "substitution.json"
                path.write_text(json.dumps(mixed))
                check = [
                    f.binary,
                    "research",
                    "--bindings",
                    str(f.root / "names.json"),
                    "--check",
                    str(path),
                ]
                assert subprocess.run(check, capture_output=True).returncode == 1


def decision(f, source, host, name, robots="api_terms"):
    with (f.root / "decisions.toml").open("a") as decisions:
        decisions.write(
            f'[[decision]]\nid="{name}"\nsources=["{source}"]\nhosts=["{host}"]\ndecision="collect"\nrobots="{robots}"\n'
        )
    if robots == "obey":
        response(f, "https://" + host + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain")


def mapped_channel(f, rule):
    host = "films.example.test"
    decision(f, "outlet_fetch", host, "filmpages", "obey")
    origin = "https://" + host
    entries = "".join(
        f"<entry><f:clip>{video}</f:clip><f:station>{channel}</f:station>"
        f"<title>{video}</title><summary>Published description of {video}</summary>"
        "<published>2026-01-01T01:00:00Z</published></entry>"
        for video, channel in [("first", "c"), ("removed", "different"), ("second", "c")]
    )
    response(
        f,
        origin + "/recent",
        '<feed xmlns="http://www.w3.org/2005/Atom" xmlns:f="urn:example:films">'
        "<f:station>c</f:station>" + entries + "</feed>",
        "application/atom+xml",
    )
    mapping = dict(
        channel_id="c",
        canonical_origin=origin,
        namespace="urn:example:films",
        video_field="clip",
        channel_field="station",
        video_path="/clips/{video}",
        channel_path="/stations/{channel}",
    )
    return "outlet_fetch", dict(
        hosts=[host],
        seeds=[dict(kind="video_channel", url=origin + "/recent", video_channel=mapping)],
    )


def channel(f, rule):
    host = "video.example.test"
    decision(f, "youtube", host, "feed", "obey")
    origin = "https://" + host
    entries = "".join(
        f"<entry><y:videoId>{name}</y:videoId><y:channelId>channel-a</y:channelId><title>{name}</title>"
        "<published>2026-01-01T01:00:00Z</published><author><name>Station</name></author></entry>"
        for name in INVENTORY["channel"]["published"]
    )
    response(
        f,
        origin + "/recent",
        '<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015">'
        "<y:channelId>channel-a</y:channelId>" + entries + "</feed>",
        "application/atom+xml",
    )
    seed = dict(
        kind="youtube_atom",
        url=origin + "/recent",
        youtube_atom=dict(channel_id="channel-a", canonical_origin=origin),
    )
    return "youtube", dict(hosts=[host], seeds=[seed])


def stream(f, rule):
    actor = INVENTORY["stream"]["actor"]
    host = "stream.example.test"
    decision(f, "bluesky", host, "stream")
    decision(f, "bluesky", "profile.example.test", "profile")
    endpoint = "https://" + host + "/subscribe"
    profile = "https://profile.example.test/show"
    response(f, endpoint, "", status=426)
    response(
        f,
        profile + "?actor=did%3Aplc%3Asynthetic",
        json.dumps(dict(did=actor, handle="synthetic.example.test")),
    )
    anchor = int(time.time() - 30) * 1000000

    def post(position, name, operation):
        commit = dict(operation=operation, collection="app.bsky.feed.post", rkey=name)
        if operation != "delete":
            commit["record"] = dict(
                text=name + ("-edit" if operation == "update" else ""),
                langs=["en"],
                createdAt="2026-01-01T00:00:00Z",
            )
        return json.dumps(dict(kind="commit", did=actor, time_us=anchor + position, commit=commit))

    messages = [post(2, "k1", "create")] * 2 + [
        post(1, "k2", "create"),
        post(3, "k1", "update"),
        post(4, "k2", "delete"),
    ]
    response(
        f,
        endpoint + "?wantedCollections=app.bsky.feed.post&wantedDids=" + actor,
        "\n".join(messages),
        status=101,
    )
    rule.pop("from")
    rule.pop("until")
    rule.update(clock="event", lookback_seconds=120)
    settings = dict(
        profile_url=profile,
        profile_terms_decision="profile",
        canonical_origin="https://posts.example.test",
        actors=[actor],
        events_per_run=10,
    )
    return "bluesky", dict(
        hosts=[host, "profile.example.test"],
        terms_decision="stream",
        seeds=[dict(kind="jetstream", url=endpoint, jetstream=settings)],
    )


def discussion(f, rule):
    host = "forum.example.test"
    decision(f, "forum_web", host, "forum", "obey")
    origin = "https://" + host
    response(
        f,
        origin + "/c/article",
        json.dumps(
            dict(data=[dict(id="root", text="root", at=1767225600)], page=dict(after="two"))
        ),
    )
    response(
        f,
        origin + "/c/article?after=two",
        json.dumps(
            dict(
                data=[dict(id="reply", text="reply", at=1767225610, parent="root")],
                page=dict(after=None),
            )
        ),
    )
    thread = dict(
        format="json",
        comments_url=origin + "/c/{id}",
        pages=origin + "/c/{id}?after={cursor}",
        next="page.after",
        post="data",
        id="id",
        body="text",
        time="at",
        parent="parent",
    )
    return "forum_web", dict(
        hosts=[host],
        seeds=[dict(kind="item", url=origin + "/t/article")],
        item_id_pattern="/t/(?P<id>[a-z]+)$",
        thread=thread,
    )


def owner_pages(f, rule):
    host = "gallery.example.test"
    decision(f, "outlet_fetch", host, "journal", "obey")
    origin = "https://" + host
    response(
        f,
        origin + "/section",
        f'<a href="{origin}/entry/author/71">Edition</a>',
        "text/html",
    )
    response(
        f,
        origin + "/entry/author/71",
        "<h1>Report</h1><span class='writer'>Ada</span><time>2026-01-01T01:00:00Z</time>"
        "<p>Advertisement</p><main>Original source material</main>",
        "text/html",
    )
    response(
        f,
        origin + "/replies/author/71",
        json.dumps(dict(data=[dict(id="r", text="Response", at="2026-01-01T02:00:00Z")])),
    )
    rule.update(max_requests=4, max_units=4)
    address = origin + "/entry/{owner}/{post}"
    return "outlet_fetch", dict(
        hosts=[host],
        seeds=[dict(kind="owner_post", url=origin + "/section")],
        extraction=dict(
            title=["h1"], author=[".writer"], published=["time"], body=["main"], language="en"
        ),
        owner_post=dict(
            lead_pattern=r"https://gallery[.]example[.]test/entry/(?<owner>[a-z]+)/(?<post>[0-9]+)",
            public_url=address,
            article_url=address,
            author_scope=host,
            comments=dict(
                list_url=origin + "/replies/{owner}/{post}",
                rows="data",
                id="id",
                body="text",
                published="at",
            ),
        ),
    )


def message_rows(f, rule):
    host = "bulletin.example.test"
    decision(f, "forum_web", host, "bulletin", "obey")
    base = "https://" + host + "/archives/"
    for key, extra in (
        ("root", '<a class="next" href="second">Next</a>'),
        ("reply", '<a class="reply" data-parent="root" href="first#root">Earlier</a>'),
    ):
        path = "first" if key == "root" else "second"
        response(
            f,
            base + path,
            f'<article id="{key}"><p>{key}</p><time datetime="2026-01-01T01:00:00Z"></time>'
            f'<a class="post" href="#{key}">link</a>{extra}</article>',
            "text/html; charset=utf-8",
        )
    return "forum_web", dict(
        hosts=[host],
        seeds=[dict(kind="item", url=base + "first")],
        terms_decision="bulletin",
        public_paths=["/archives"],
        extraction=dict(language="en"),
        item_kind="channel_message",
        message_rows=dict(
            row="article",
            id_attribute="id",
            published="time",
            body="p",
            permalink=".post",
            next=".next",
            reply=".reply",
            reply_id_attribute="data-parent",
        ),
    )


def session(f, rule):
    host = "session.example.test"
    decision(f, "telegram", host, "channel")
    messages = []
    for n in [99, 101, 102]:
        date = "2026-01-01T00:00:00Z" if n > 100 else "2025-12-30T00:00:00Z"
        text = f"Notice {n}"
        item = dict(
            schema="ghimera.external-item/1",
            record_source="telegram",
            item_id=f"123/{n}",
            url=f"https://posts.example.test/harbour/{n}",
            author=dict(id="123", scope="telegram", handle="harbour"),
            thread=dict(post_id=f"123/{n}"),
            community=dict(id="123"),
            provider_record={"_": "Message", "id": n, "post": True, "message": text, "date": date},
            provenance=dict(fetched_at=date),
            text=text,
            published_at=date,
        )
        if n == 102:
            item["thread"]["parent_id"] = "123/101"
        messages.append(dict(peer="123", channel="harbour", position=n, item=item))
    (f.root / "session.json").write_text(json.dumps(messages))
    (f.root / "worker.py").write_text("""import json,sys
from pathlib import Path
for line in sys.stdin:
    ask=json.loads(line)
    header=dict(schema=ask["schema"],id=ask["id"])
    if ask["op"]=="hello":
        result=dict(ops=["telegram_poll"])
    else:
        assert ask["op"]=="telegram_poll" and ask["binding"]=="test"
        assert ask["channels"]==["harbour"]
        print(json.dumps(dict(header,authorize="telegram_rpc")),flush=True)
        assert json.loads(next(sys.stdin))["granted"]
        result=dict(events=json.loads(Path(__file__).with_name("session.json").read_text()),outcome="done")
    print(json.dumps(dict(header,ok=True,**result)),flush=True)
""")
    recipe = dict(
        binding="test",
        channels=["harbour"],
        canonical_origin="https://posts.example.test",
        duration_seconds=10,
        rpc_per_run=3,
    )
    return "telegram", dict(
        hosts=[host],
        terms_decision="channel",
        seeds=[dict(kind="telegram", url="https://" + host, telegram=recipe)],
    )


def alternate(f, rule):
    expected = INVENTORY["holdout"]
    endpoint = "https://example.org/history"
    for index, key in enumerate(expected["expected"]):
        data = dict(
            items=dict(posts=[dict(code=key, name=key, created="2026-01-01T00:00:00Z")]),
            meta=dict(next=None if index else "two"),
        )
        response(f, endpoint + ("?position=two" if index else ""), json.dumps(data))
    records = dict(path=expected["path"], id="{code}", title="{name}", published="created")
    api = dict(
        cursor_path=expected["cursor"],
        cursor_parameter="position",
        quota_scope="alternate",
        daily_units=8,
        reserve_units=2,
        request_units=1,
    )
    return "web_news", dict(
        hosts=["example.org"], seeds=[dict(kind="api", url=endpoint, records=records, api=api)]
    )


def provider_boundary(binary, status):
    """A terminal, empty window is different from losing the provider cursor."""
    with research_fixture(binary) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_units=2)
        _, catalog["sites"]["port"] = alternate(f, rule)
        if status != 200:
            index = f.root / "index.jsonl"
            lines = index.read_text().splitlines()
            last = json.loads(lines[-1])
            last["status"] = status
            lines[-1] = json.dumps(last)
            index.write_text("\n".join(lines) + "\n")
        file.write_text(json.dumps(catalog))
        with f.running(*options):
            approve(f, file, catalog)
            selection = dict(binding="notices")
            if status == 200:
                selection["from"] = rule["from"] + 1
            job = request(
                f.sock,
                "profiles/study/start",
                dict(
                    revision=request(f.sock, "profiles/study")["revision"],
                    idempotency_key="edge",
                    delegation=selection,
                ),
                202,
            )
            result = wait_until(
                lambda: request(f.sock, "delegations/" + job["run_id"]),
                lambda r: r["phase"] != "collecting",
            )
            assert result["phase"] == "accepted", result
            data = result["return"]
            assert data["usage"]["requests"] == data["usage"]["units"] == 2
            if status == 200:
                assert (
                    data["records"] == []
                    and data["status"] == "exhausted"
                    and not data["unknown_total"]
                ), data
            else:
                assert (
                    len(data["records"]) == 1
                    and data["unknown_total"]
                    and data["status"] == "partial"
                ), data
                if status == 410:
                    assert "api_cursor_reset" in data["omissions"], data
                else:
                    assert {"api_request_limit", "api_throttled"} <= set(data["omissions"]), data
                    assert "api_quota_deferred" not in data["omissions"]


def concurrent_callers(binary):
    with research_fixture(binary) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_units=2)
        _, catalog["sites"]["port"] = alternate(f, rule)
        catalog["profiles"]["other"] = dict(
            catalog["profiles"]["study"], intent="Collect all Eastern harbour notices."
        )
        catalog["delegations"]["other"] = dict(rule, caller="other")
        file.write_text(json.dumps(catalog))
        with f.running(*options):
            approve(f, file, catalog)
            plans = request(f.sock, "profiles")["profiles"]

            def launch(name):
                payload = dict(revision=plans[name]["revision"], idempotency_key="shared")
                if name == "monitor":
                    payload.update(run_now=True)
                else:
                    payload.update(
                        delegation=dict(binding="notices" if name == "study" else "other")
                    )
                return request(f.sock, "profiles/" + name + "/start", payload, 202)

            with concurrent.futures.ThreadPoolExecutor(3) as pool:
                watch, first, other = pool.map(launch, ("monitor", "study", "other"))
            assert first["run_id"] != other["run_id"]
            for job in (first, other):
                route = "delegations/" + job["run_id"]
                result = wait_until(
                    lambda route=route: request(f.sock, route), lambda r: r["phase"] != "collecting"
                )
                assert result["phase"] == "accepted", result
                assert result["usage"]["units"] == result["usage"]["records"] == 2
            state = wait_until(
                lambda: request(f.sock, "collections/" + watch["id"]),
                lambda w: "active_run" not in w,
            )
            assert state["run_count"] == 1
            check_inventory(alternate, read_items(f.root / "out"))
            with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                assert db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                ).fetchall() == [("6",)]


def check_inventory(fixture, rows):
    assert len(rows) == len({(r["item_id"], r["version"]) for r in rows})
    if fixture is mapped_channel:
        assert {r["title"] for r in rows} == {"first", "second"}
        for row in rows:
            video = row["title"]
            assert row["url"] == "https://films.example.test/clips/" + video
            assert row["community"]["url"] == "https://films.example.test/stations/c"
            assert row["item_id"] == "https://films.example.test:443/c/" + video, row
            assert row["text"] == "Published description of " + video
            assert row["provider_record"]["kind"] == "video_channel"
            assert row["author"]["scope"] == "films.example.test"
    if fixture is channel:
        assert sorted(r["item_id"] for r in rows) == INVENTORY["channel"]["published"]
    if fixture is stream:
        keys = [
            r["item_id"].rsplit("/", 1)[-1] + "-delete"
            if r["watch"]["change"] == "withdrawn"
            else r["text"]
            for r in rows
        ]
        assert sorted(keys) == sorted(INVENTORY["stream"]["eligible"]), keys
        assert sorted(r["version"] for r in rows) == [1, 1, 2, 2]
    if fixture is discussion:
        posts = {r["text"]: r["thread"] for r in rows if r["watch"]["item_kind"] == "forum_post"}
        assert set(posts) == set(INVENTORY["comments"]["eligible"])
        assert posts["reply"]["parent_id"] == posts["root"]["post_id"]
    if fixture is owner_pages:
        records = {row["item_id"]: row for row in rows}
        assert set(records) == {"page.port/author/71", "page.port/author/71/comment/r"}
        post = records["page.port/author/71"]
        comment = records["page.port/author/71/comment/r"]
        assert post["text"] == "Original source material" and post["title"] == "Report"
        assert post["author"]["name"] == "Ada" and comment["text"] == "Response"
        assert comment["thread"]["parent_id"] == post["item_id"]
        assert all(row["language"] == "en" and row["watch"]["body_sha256"] for row in rows)
    if fixture is message_rows:
        by_id = {r["provider_record"]["public_message_id"]: r for r in rows}
        assert set(by_id) == {"root", "reply"}
        assert by_id["reply"]["thread"]["parent_id"] == by_id["root"]["item_id"]
        assert all(r["text"] == key and "author" not in r for key, r in by_id.items())
    if fixture is session:
        selected = [r for r in rows if r["published_at"].startswith("2026")]
        assert (
            sorted(int(r["item_id"].split("/")[1]) for r in selected)
            == INVENTORY["channel"]["session"]
        )
        assert (
            next(r for r in rows if r["item_id"] == "123/102")["thread"]["parent_id"] == "123/101"
        )
    if fixture is alternate:
        assert sorted(r["title"] for r in rows) == INVENTORY["holdout"]["expected"]


def read_items(folder):
    return [
        json.loads(line)
        for path in folder.rglob("*.items.jsonl.gz")
        for line in gzip.decompress(path.read_bytes()).splitlines()
    ]


def dedicated(binary, fixture):
    pages = 5 if fixture is owner_pages else 4
    with research_fixture(binary, research_pages=pages) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        catalog["profiles"]["study"]["limits"]["max_pages_per_round"] = pages
        if fixture is channel:
            catalog["profiles"]["study"]["delegation"] = "notices"
        rule = catalog["delegations"]["notices"]
        rule.update(max_requests=3, max_units=3)
        source, site = fixture(f, rule)
        catalog["sites"]["port"] = site
        for profile in ("monitor", "collect"):
            catalog["profiles"][profile]["record_source"] = source
        if source != "web_news":
            options = tuple(
                x + "," + source if x == "outlet_fetch,web_news" else x for x in options
            )
        file.write_text(json.dumps(catalog))
        with f.running(*options, replay=fixture is not session):
            approve(f, file, catalog)
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="start",
                delegation=dict(binding="notices"),
            )

            def launch(name):
                revision = request(f.sock, "profiles/" + name)["revision"]
                body = dict(revision=revision, idempotency_key=name)
                if name == "monitor":
                    body.update(run_now=True)
                return request(f.sock, "profiles/" + name + "/start", body, 202)

            # Start a public archive on a cold robots cache. The approval pays for
            # the policy read plus each page, independently of later watches.
            if fixture not in (message_rows, owner_pages):
                watch = launch("monitor")
                mission = launch("collect")
            if fixture is channel:
                del payload["delegation"]
            job = request(f.sock, "profiles/study/start", payload, 202)
            evidence, harvest = returned(f, job)
            rows = [row["item"] for row in evidence["records"]]
            assert len(rows) == (4 if fixture is stream else 2)
            check_inventory(fixture, rows)
            if fixture in (discussion, session, message_rows, owner_pages):
                assert all(edge["present"] for edge in evidence["relationships"])
            if fixture in (message_rows, owner_pages):
                assert evidence["relationships"], evidence["omissions"]
                expected = 4 if fixture is owner_pages else 3
                assert evidence["usage"]["requests"] == evidence["usage"]["units"] == expected, (
                    evidence["usage"]
                )
                watch = launch("monitor")
                mission = launch("collect")
            f.reach(mission, "completed")
            wait_until(
                lambda: request(f.sock, "collections/" + watch["id"]),
                lambda w: "active_run" not in w,
            )
            bounded = read_items(f.root / "state/missions" / mission["id"])
            standing = read_items(f.root / "out")
            check_inventory(fixture, bounded)
            check_inventory(fixture, standing)
            assert {r["watch"]["watch_id"] for r in rows} == {"mission-" + job["collection_id"]}
            assert {r["watch"]["watch_id"] for r in bounded} == {"mission-" + mission["id"]}
            assert {r["watch"]["watch_id"] for r in standing} == {"monitor"}
            if fixture is alternate:
                # All six usable units were spent. The reserve remains protected.
                refused = request(
                    f.sock, "profiles/study/start", dict(payload, idempotency_key="reserve"), 202
                )
                empty, _ = returned(f, refused)
                assert (
                    not empty["records"]
                    and empty["usage"]["requests"] == 0
                    and "api_quota_deferred" in empty["omissions"]
                ), empty["omissions"]
                with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                    assert (
                        int(
                            db.execute(
                                "SELECT value FROM native_control WHERE kind='api_quota_units'"
                            ).fetchone()[0]
                        )
                        == 6
                    )
            print(
                source,
                len(rows),
                "versions in scope across three independent runs",
                evidence["usage"],
                flush=True,
            )


if __name__ == "__main__":
    cases = sys.argv[2:] or [
        "metered",
        "handoff",
        "edges",
        "revoke",
        "channel",
        "mapped_channel",
        "stream",
        "discussion",
        "message_rows",
        "owner_pages",
        "session",
        "alternate",
    ]
    if "handoff" in cases:
        interrupted_handoff(sys.argv[1])
    if "edges" in cases:
        for status in (200, 410, 429):
            provider_boundary(sys.argv[1], status)
        concurrent_callers(sys.argv[1])
    if "revoke" in cases:
        revoke(sys.argv[1])
    if "metered" in cases:
        metered(sys.argv[1])
        metered(sys.argv[1], interrupt=True)
    for case in (
        channel,
        mapped_channel,
        stream,
        discussion,
        message_rows,
        owner_pages,
        session,
        alternate,
    ):
        if case.__name__ in cases:
            dedicated(sys.argv[1], case)
