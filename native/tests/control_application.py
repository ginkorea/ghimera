"""Qualify real sealed acquisition, delivery and restart on a local synthetic application."""

import base64
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from control_depth import digest, exercise

FIXTURES = Path(__file__).parent / "fixtures"


def prepare(root):
    manifest = json.loads((FIXTURES / "application.json").read_text())
    origin = manifest["origin"]
    bodies = root / "bodies"
    bodies.mkdir()
    replay = []

    def provide(path, body, mime="text/html"):
        name = str(len(replay))
        (bodies / name).write_text(body)
        replay.append(
            dict(url=origin + path, status=200, body=name, headers={"content-type": mime})
        )

    provide("robots.txt", "User-agent: *\nAllow: /\n", "text/plain")
    provide("start", (FIXTURES / "application.html").read_text())
    items = "".join(
        f"<item><link>{origin}story/{name}</link></item>" for name in manifest["originals"]["feed"]
    )
    provide("feed.xml", f"<rss><channel>{items}</channel></rss>", "application/rss+xml")
    expected = {}
    for name in sorted({name for group in manifest["originals"].values() for name in group}):
        body = f"<title>Notice {name}</title><article><h1>Harbour</h1>Notice {name}.</article>"
        provide("story/" + name, body)
        expected[origin + "story/" + name] = digest(body)
    (root / "index.jsonl").write_text("\n".join(map(json.dumps, replay)))
    example = (FIXTURES.parents[2] / "examples/application.toml").read_text()
    site = example[example.index("[sites.port]") : example.index("[profiles.monitor]")]
    (root / "port.toml").write_text(
        """schema = "ghimera.watch/2"
watch_id = "port"
title = "Synthetic application"
record_source = "web_news"
schedule = "0 0 29 2 *"
"""
        + site.replace("[sites.port]", '[[sites]]\nsite_id = "port"').replace(
            "sites.port.", "sites."
        )
    )
    (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "port"
sources = ["web_news"]
hosts = ["example.org"]
decision = "collect"
robots = "obey"
""")
    return expected


def check_records(root):
    source = (FIXTURES / "application.html").read_bytes()
    seen = set()
    for path in root.rglob("watch-state.sqlite3"):
        with sqlite3.connect(f"file:{path}?mode=ro", uri=True) as db:
            for key, value in db.execute(
                "SELECT id,value FROM native_control WHERE kind='dynamic_evidence'"
            ):
                pair = json.loads(value)
                assert base64.urlsafe_b64decode(pair["response"]) == source
                rendered = pair["rendered"]
                assert rendered["source_sha256"] == hashlib.sha256(source).hexdigest()
                html = base64.urlsafe_b64decode(rendered["html"])
                assert hashlib.sha256(html).hexdigest() == key == rendered["html_sha256"]
                trace = json.loads(
                    base64.b64decode(html.rsplit(b"<!--ghimera.dynamic/1 ", 1)[1][:-3])
                )
                assert trace["actions"] == 6 and trace["stop"] == "exhausted"
                assert len(trace["versions"]) == 15
                assert [row["action"] for row in trace["batches"]] == list(range(7))
                seen.add(trace["run"])
    assert len(seen) == 3, seen


def preview(binary, root, policy, recipe):
    start = time.monotonic()
    proc = subprocess.run(
        [
            binary,
            "try",
            str(recipe),
            "--replay",
            str(root),
            "--json",
            "--items",
            "32",
            "--pages",
            "2",
            "--browser",
            str(policy),
            "--decisions",
            str(root / "decisions.toml"),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=True,
    )
    result = json.loads(proc.stdout)
    print(recipe.name, "items", len(result["items"]), "seconds", round(time.monotonic() - start, 3))
    return result


def main(binary, baseline=None):
    executable = os.getenv("CHIMERA_TEST_BROWSER")
    isolator = os.getenv("CHIMERA_TEST_ISOLATOR", "/usr/bin/bwrap")
    if not executable or not Path(isolator).is_file():
        print(
            "skipped: set CHIMERA_TEST_BROWSER and install bubblewrap to qualify dynamic delivery"
        )
        return
    with tempfile.TemporaryDirectory(prefix="ghn-app-") as temporary:
        root = Path(temporary)
        with open(executable, "rb") as stream:
            identity = hashlib.file_digest(stream, "sha256").hexdigest()
        policy = root / "sealed.toml"
        policy.write_text(f"""[browser]
schema = "chimera.browser/1"
engine = "devtools"
executable = "{executable}"
executable_sha256 = "{identity}"
isolator = "{isolator}"
work_directory = "{root}/work"
sandbox_work_directory = "/run/ghimera"
max_workers = 1
timeout_seconds = 30
cleanup_timeout_seconds = 5
max_input_bytes = 1000000
max_rendered_bytes = 1000000
max_protocol_bytes = 8000000
max_diagnostic_bytes = 32000
max_resources = 20
resource_types = ["script", "stylesheet", "fetch", "xhr"]
resource_content_types = ["text/javascript", "application/json", "text/css"]
ready_selector = "body"
settle_seconds = 0.1
viewport_width = 1280
viewport_height = 800
""")
        exercise(binary, root, prepare, ["--browser", str(policy)])
        check_records(root)
        recipe = root / "port.toml"
        if baseline:
            # The previous engine can render a listing once, without typed actions.
            legacy = root / "legacy.toml"
            legacy.write_text(recipe.read_text().split("[sites.dynamic]")[0])
            snapshot = preview(baseline, root, policy, legacy)
            assert len(snapshot["items"]) == 4
            limited = root / "limited.toml"
            limited.write_text(recipe.read_text().replace("max_actions = 10", "max_actions = 2"))
            assert len(preview(binary, root, policy, limited)["items"]) == 8
        result = preview(binary, root, policy, recipe)
        assert len(result["items"]) == 16 and len(result["links"]) == 15
        assert result["dynamic"] == [
            {"site": "port", "actions": 6, "versions": 15, "stop": "exhausted"}
        ]
        assert {link.get("context") for link in result["links"]} >= {"frame", "shadow"}
        print("Verified dynamic deliveries, restart and rendered evidence")


if __name__ == "__main__":
    main(*sys.argv[1:])
