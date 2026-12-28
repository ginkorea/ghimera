"""Read old writer state through both command vocabularies, entirely offline."""

import hashlib
import json
import sqlite3
import subprocess
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from control_resilience import rollback_readers

POST = """
[[sites.seeds]]
kind = "naver_rss"
url = "https://content.example.test/feed/owner"
[sites.naver]
kind = "blog"
lead_pattern = 'https://content[.]example[.]test/read/(?<owner>[a-z]+)/(?<post>[0-9]+)'
public_url = "https://content.example.test/read/{owner}/{post}"
article_url = "https://content.example.test/read/{owner}/{post}"
author_scope = "example"
rss_url = "https://content.example.test/feed/{owner}"
rss_owners = ["owner"]
rss_refresh_seconds = 60
"""
VIDEO = """
[[sites.seeds]]
kind = "youtube_atom"
url = "https://content.example.test/feed"
[sites.seeds.youtube_atom]
channel_id = "channel-a"
canonical_origin = "https://content.example.test"
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://content.example.test/videos"
channels_url = "https://content.example.test/channels"
[sites.seeds.youtube_atom.enrichment.api]
credential_env = "FIXTURE_KEY"
credential_header = "X-API-Key"
quota_scope = "cutover"
quota_timezone = "America/Los_Angeles"
daily_units = 40
"""
CHANNEL = """
terms_decision = "channel"
[[sites.seeds]]
kind = "telegram"
url = "https://content.example.test"
[sites.seeds.telegram]
binding = "test"
channels = ["harbour"]
canonical_origin = "https://posts.example.test"
duration_seconds = 10
rpc_per_run = 3
"""


def inputs(directory, source, body):
    recipe = directory / "recipe.toml"
    recipe.write_text(f"""schema = "ghimera.watch/2"
watch_id = "handoff"
title = "Recovery"
record_source = "{source}"
schedule = "0 0 * * *"
[[sites]]
site_id = "one"
hosts = ["content.example.test"]
{body}""")
    checkpoint = directory / "writer.json"
    cursor = {"123": 7} if source == "telegram" else {}
    checkpoint.write_text(
        json.dumps(
            dict(
                schema="ghimera.external-collector-state/1",
                day="2026-12-09",
                written_today=0,
                cursor=cursor,
            )
        )
    )
    if source == "naver":
        original = directory / "collector.sqlite"
        with closing(sqlite3.connect(original)) as db, db:
            db.executescript("""
                CREATE TABLE watch(blog_id TEXT PRIMARY KEY,origin TEXT,added TEXT,hits INTEGER,
                                   polled REAL,active INTEGER);
                INSERT INTO watch VALUES('owner','seed','2026-12-09',34,55.0,1);
                CREATE TABLE seen(key TEXT PRIMARY KEY,day TEXT);
                CREATE TABLE pending(key TEXT PRIMARY KEY,lead TEXT,day TEXT,attempts INTEGER);
                CREATE TABLE counters(day TEXT,name TEXT,host TEXT,value INTEGER,
                                      PRIMARY KEY(day,name,host));
            """)
        return recipe, original, checkpoint
    if source == "youtube":
        quota = directory / "quota.json"
        quota.write_text('{"schema":"ghimera.youtube-quota/1","days":{"2026-12-09":{"units":5}}}')
        return "--writer", "writer", recipe, checkpoint, quota
    return recipe, checkpoint


def exercise(binary, source, name, settings):
    def run(command, *args, refuse=False):
        result = subprocess.run([binary, command, *args], capture_output=True, timeout=15)
        if refuse:
            assert result.returncode > 0
            return None
        assert result.returncode == 0, (command, result.stdout, result.stderr)
        return json.loads(result.stdout)

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        state = root / "state"
        files = inputs(root, source, settings)
        if settings == CHANNEL:
            recipe = files[0]
            approved = recipe.read_text()
            recipe.write_text(approved.replace('terms_decision = "channel"', ""))
            run(f"import-{name}-state", "--dry-run", *files, refuse=True)
            recipe.write_text(approved)
        previews = [run(f"import-{reader}-state", "--dry-run", *files) for reader in (name, source)]
        assert previews[0] == previews[1] and not state.exists()
        run(f"import-{name}-state", "--out", state, *files, refuse=True)
        run(f"export-{name}-state", "--dry-run", *files, refuse=True)
        applied = run(f"import-{source}-state", "--state", state, *files)
        repeated = run(f"import-{name}-state", "--state", state, *files)
        assert repeated["replayed"] and applied["snapshot_sha256"] == repeated["snapshot_sha256"]
        receipts = []
        for reader in (name, source):
            out = root / reader
            receipt = run(f"export-{reader}-state", "--state", state, "--out", out, *files)
            if "files" in receipt:
                for path, expected in receipt["files"].items():
                    assert hashlib.sha256((out / path).read_bytes()).hexdigest() == expected
            else:
                assert hashlib.sha256(out.read_bytes()).hexdigest() == receipt["sha256"]
            receipts.append(receipt)
            if reader == name:
                rollback_readers(binary, state)
        assert receipts[0] == receipts[1]


if __name__ == "__main__":
    exercise(sys.argv[1], "naver", "owner-post", POST)
    exercise(sys.argv[1], "youtube", "video-channel", VIDEO)
    exercise(sys.argv[1], "telegram", "mtproto-channels", CHANNEL)
    print("verified command aliases, import, replay and rollback")
