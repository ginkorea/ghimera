"""Conversion must preserve the approved recipe and the live delivery cursor."""

import hashlib
import stat
import subprocess
import sys
import tomllib
from pathlib import Path

import test_watch_command as watches
from control_fixtures import request, service, wait_until
from control_resilience import rollback_readers


def confirm(b, source, target):
    before = source.read_bytes()
    (receipt,) = b.call("profiles", "convert-watch", source, "--out", target)
    assert source.read_bytes() == before
    assert receipt["basis"] == tomllib.loads(before.decode())["schema"]
    assert receipt["sha256"] == hashlib.sha256(target.read_bytes()).hexdigest()
    assert stat.S_IMODE(target.stat().st_mode) == 0o600
    value = tomllib.loads(target.read_text())
    assert value["schema"] == "ghimera.watch/3"
    assert all(site["collector"] for site in value["sites"])
    for path in (source, target):
        (check,) = b.call("check", path)
        assert check["ok"] and receipt["digest"] == check["sha256"], check
        (profile,) = b.call("profiles", "migrate", path)
        assert not profile.get("triggers")
    return value


def examples(binary):
    watches.BINARY = binary
    root = Path(__file__).resolve().parents[2] / "examples" / "watches"
    with watches.bench() as b:
        for name, family, digest in (
            (
                "harbour",
                "pages",
                "aded56a1a9bcea5780d651d97253ac5eff19dcc22943f4e7e101d83f455c2ade",
            ),
            (
                "journal",
                "owner_post",
                "0d97ae9a67263051fcabeaefb7cd9c460dd831e93ece489332ed8dd2a62bc2dd",
            ),
            (
                "owner-post",
                "owner_post",
                "8f8c9482bc93a81a5a8430675bb21bace7954e2f716a4101e9b16084d8013655",
            ),
        ):
            path = root / f"{name}.toml"
            declared = tomllib.loads(path.read_text())
            assert declared["schema"] == "ghimera.watch/3"
            assert declared["sites"][0]["collector"] == family
            (check,) = b.call("check", path)
            assert check["schema"] == "ghimera.watch/2" and check["sha256"] == digest, check
            (catalog,) = b.call("profiles", "migrate", path)
            assert not catalog.get("triggers")
            assert catalog["profiles"]["watch"]["record_source"] == declared["record_source"]


def replay(binary, preceding):
    for version in (1, 2):
        with watches.bench() as b:
            source = b.watch(
                "opening",
                source="web_news",
                schema=version,
                extra="""revisit_after_seconds = [60, 3600]
[sites.extraction]
title = ["h1"]
body = ["article"]
min_body_chars = 5
""",
            )
            decision = b.root / "decisions.toml"
            with decision.open("a") as file:
                file.write('ua = "declared"\n')
            approval = decision.read_bytes()
            watches.BINARY = preceding
            (then,) = b.call("version")
            b.page("https://one.test/a", "<h1>Office</h1><article>Open until 5pm.</article>")
            (first,) = b.call("run", *b.options(), source)
            assert first["feed"]["written"] == 1
            (original,) = b.delivered()
            (historical,) = (b.root / "out").rglob("*.items.jsonl.gz")
            sealed = historical.read_bytes()
            watches.BINARY = binary
            (now,) = b.call("version")
            assert now["version"] == "1.0.0-rc.1"
            target = b.root / "new.toml"
            value = confirm(b, source, target)
            site = value["sites"][0]
            assert site["collector"] == "pages"
            assert site["revisit"]["after_seconds"] == [60, 3600]
            assert site["pages"]["body"] == ["article"]
            (again,) = b.call("run", *b.options(), target)
            assert again["feed"]["written"] == 0, again
            b.page("https://one.test/a", "<h1>Office</h1><article>Open until 6pm.</article>")
            (updated,) = b.call("run", *b.options(), target)
            assert updated["feed"]["written"] == 1, updated
            if binary != preceding:
                rollback_readers(binary, b.root / "state")
            watches.BINARY = preceding
            (rollback,) = b.call("run", *b.options(), source)
            assert rollback["feed"]["written"] == 0, rollback
            items = b.delivered()
            assert len(items) == 2 and len({v["item_id"] for v in items}) == 1
            assert {item["text"] for item in items} == {"Open until 5pm.", "Open until 6pm."}
            assert historical.read_bytes() == sealed and decision.read_bytes() == approval
            earlier, newer = sorted(items, key=lambda item: item["version"])
            assert earlier == original and [earlier["version"], newer["version"]] == [1, 2]
            for item, report in ((earlier, then), (newer, now)):
                assert item["schema"] == "ghimera.external-item/2"
                assert item["watch"]["spec_sha256"] == original["watch"]["spec_sha256"]
                producer = item["provenance"]
                assert producer["collector"] == report["collector"] == "ghimera-native"
                assert producer["version"] == report["version"]
                assert producer["user_agent"].startswith(f"ghimera-native/{report['version']} ")
                assert producer["terms_decision_id"] == "fixture"
            watches.BINARY = binary


def guard(binary):
    with watches.bench() as b:
        fixture = Path(__file__).parent / "fixtures"
        for name in ("fivech_v2", "ptt_v1", "ptt_v2"):
            source = b.root / f"{name}.toml"
            source.write_bytes((fixture / source.name).read_bytes())
            confirm(b, source, b.root / f"{name}-converted.toml")

        shared = b.watch("shared", schema=2)
        shared.write_text('user_agent = "Example issue reader"\n' + shared.read_text())
        confirm(b, shared, b.root / "shared-copy.toml")

        source = b.watch("existing")
        saved = source.read_bytes()
        existing = b.root / "protected.toml"
        existing.symlink_to(source)
        for path in (source, existing):
            b.call("profiles", "convert-watch", source, "--out", path, code=1)
            assert source.read_bytes() == saved and existing.is_symlink()

        new = b.watch(
            "market",
            schema=3,
            source="web_news",
            extra="""collector = "pages"
abilities = ["comments", "revisit", "duplicates", "pictures"]
[sites.pages]
body = ["article"]
min_body_chars = 5
[sites.revisit]
after_seconds = [3600]
[sites.duplicates]
copies = "mark"
[sites.comments]
id = "data-id"
row = "li"
body = "p"
[sites.pictures]
wanted_words = ["gate"]
""",
        )
        (check,) = b.call("check", new)
        assert check["ok"], check
        text = new.read_text()
        for old, patch, reason in (
            ('"pages"', '"rows"', "market.site.collector"),
            ("[sites.pages]", "[sites.extraction]\n[sites.pages]", "conflicts"),
            ("after_seconds", "after_minutes", "unknown revisit"),
            ("[sites.revisit]", "[sites.media]\ncapture=false\n[sites.revisit]", "media.pictures"),
            ("[sites.comments]", "[sites.comments]\nid_attribute='data-id'", "conflicts"),
            ('[sites.duplicates]\ncopies = "mark"', "", "requires a duplicates policy"),
            ('"pictures"', '"duplicates"', "duplicate ability"),
            ('"duplicates", ', "", "unlisted ability"),
            ("schema =", "basis = 'ghimera.watch/3'\nschema =", "basis"),
            (
                text,
                text + '\n[[sites]]\nsite_id = "other"\nhosts = ["two.test"]\n'
                'seeds = [{kind="item", url="https://two.test/a"}]\n',
                "all sites",
            ),
        ):
            new.write_text(text.replace(old, patch, 1))
            for command in ("check", "try"):
                done = subprocess.run(
                    [binary, command, new], capture_output=True, text=True, timeout=10
                )
                message = done.stdout + done.stderr
                assert done.returncode and reason in message, (reason, message)
        assert not (b.root / "state").exists()
        new.write_text(text)
        b.page(
            "https://one.test/a",
            '<article>The blue gate</article><li data-id="7"><p>At noon?</p></li>',
        )
        (receipt,) = b.call("run", *b.options(), new)
        assert receipt["feed"]["written"] == 2, receipt
        assert {v["text"] for v in b.delivered()} == {"The blue gate", "At noon?"}


def service_round_trip(binary):
    watches.BINARY = binary
    with watches.bench() as b:
        sock = b.root / "collector.sock"
        original = b.watch("notice", schema=2, source="web_news")
        before = original.read_bytes()
        converted = b.root / "converted.toml"
        (verified,) = b.call("profiles", "convert-watch", original, "--out", converted)
        command = [
            binary,
            "api",
            "--socket",
            sock,
            *b.options(),
            "--specs",
            original.parent,
            "--allow-sources",
            "web_news",
        ]
        with service(command, sock):
            capabilities = request(sock, "capabilities")
            assert "ghimera.watch/3" in capabilities["configurations"]
            assert capabilities["registered_abilities"] == ["revisit", "pictures", "comments"]
            assert capabilities["worker_state"] == "unconfigured"
            assert "search" not in capabilities["seeds"]
            for mode in ("mission", "standing"):
                binding = {"id": mode, "recipe": "notice", "mode": mode}
                if mode == "mission":
                    binding.update(max_requests=5, max_seconds=15)
                original.write_bytes(before)
                admitted = request(sock, "configurations", binding, 201)
                original.write_bytes(converted.read_bytes())
                assert request(sock, "configurations", binding, 201) == admitted
                assert admitted["spec_sha256"] == verified["digest"]
                key = f"configurations/{mode}/revisions/{admitted['revision']}"
                original.write_text(
                    converted.read_text()
                    .replace("collector = 'pages'", "collector = 'rows'")
                    .replace('collector = "pages"', 'collector = "rows"')
                )
                error = request(sock, "configurations", binding, 400)
                assert error["error"] == "invalid_recipe", error
                assert request(sock, key) == admitted
                original.write_bytes(converted.read_bytes())
                start = {
                    "configuration_id": mode,
                    "revision": admitted["revision"],
                    "idempotency_key": "launch." + mode,
                }
                if mode == "mission":
                    error = request(sock, "collections", {**start, "await_rounds": "true"}, 400)
                    assert error["error"] == "invalid_boolean", error
                else:
                    start["run_now"] = True
                launched = request(sock, "collections", start, 202)
                assert request(sock, "collections", start, 202) == launched
                assert launched["spec_sha256"] == admitted["spec_sha256"]
                runs = wait_until(
                    lambda run=launched["id"]: request(sock, f"collections/{run}/runs")["items"],
                    lambda runs: runs and runs[0].get("state") == "completed",
                )
                assert len(runs) == 1
                record = request(sock, f"collections/{launched['id']}/runs/{runs[0]['id']}")
                assert record["receipt"]["feed"]["written"] == 1
            assert len(b.delivered()) == 1


if __name__ == "__main__":
    examples(sys.argv[1])
    replay(sys.argv[1], sys.argv[-1])
    guard(sys.argv[1])
    service_round_trip(sys.argv[1])
    print("watch/1 and /2 conversion, preflight, state reuse and rollback passed")
