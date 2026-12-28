"""Conversion must preserve the approved recipe and the live delivery cursor."""

import hashlib
import stat
import subprocess
import sys
import tomllib
from pathlib import Path

import test_watch_command as watches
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
            watches.BINARY = preceding
            b.page("https://one.test/a", "<h1>Office</h1><article>Open until 5pm.</article>")
            (first,) = b.call("run", *b.options(), source)
            assert first["feed"]["written"] == 1
            watches.BINARY = binary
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


if __name__ == "__main__":
    replay(sys.argv[1], sys.argv[-1])
    guard(sys.argv[1])
    print("watch/1 and /2 conversion, preflight, state reuse and rollback passed")
