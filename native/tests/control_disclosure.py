"""Qualify container-level grants across live changes, relocated replay and rollback."""

import argparse
import gzip
import io
import json
import os
import subprocess
import zipfile
from base64 import b64encode, urlsafe_b64decode, urlsafe_b64encode
from pathlib import Path

from artifact_samples import samples, sha
from control_artifacts import EXPECTED, configure, launch, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request
from control_resilience import fenced, maintenance, refused, rollback_readers
from test_service_command import TOKEN, Models

PRIVATE = b"not-selected-86B2"
SIGNED = b"fixture-signature-f97a"


def workbook():
    stream = io.BytesIO()
    with (
        zipfile.ZipFile(io.BytesIO(samples()["sheet.xlsx"])) as source,
        zipfile.ZipFile(stream, "w", compression=zipfile.ZIP_STORED) as dest,
    ):
        for name in source.namelist():
            dest.writestr(zipfile.ZipInfo(name), source.read(name).replace(b"Restricted", PRIVATE))
    content = stream.getvalue()
    assert PRIVATE in content
    return content


class Publisher(Models):
    def do_GET(self):
        self.server.requests.append(self.path)
        if self.path != "/sheet.xlsx":
            return super().do_GET()
        self.send_response(200)
        self.send_header(
            "Content-Type", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"
        )
        self.send_header("Content-Length", str(len(self.server.book)))
        self.end_headers()
        self.wfile.write(self.server.book)

    def do_POST(self):
        self.server.requests.append(self.path)
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.model_inputs.append(body)
        original = self.rfile
        try:
            self.rfile = io.BytesIO(body)
            super().do_POST()
        finally:
            self.rfile = original


def clean(body, server, original=False):
    assert TOKEN.encode() not in body
    assert SIGNED not in body and os.environ["GHN_FIXTURE_MODEL"].encode() not in body
    if not original:
        assert PRIVATE not in body
        assert urlsafe_b64encode(server.book) not in body and b64encode(server.book) not in body


def inspect(f, server, approved):
    for body in server.model_inputs:
        clean(body, server)
    for path in f.root.rglob("*"):
        if not path.is_file():
            continue
        data = path.read_bytes()
        if data.startswith(b"\x1f\x8b") and path.suffix == ".gz":
            data = gzip.decompress(data)
        # Full originals may occur only in the reviewed evidence stores.
        allowed = approved and path.relative_to(f.root).parts[0] in (
            "research",
            "runs",
            "state",
            "snapshot",
            "after",
            "fenced-source",
        )
        try:
            clean(data, server, allowed)
        except AssertionError as error:
            raise AssertionError(path.relative_to(f.root)) from error
    assert not read_items(f.root / "out")


def preview(f, catalog, file, server):
    source = catalog["sites"]["port"]["seeds"][0]
    for grant in ("retain_original", "deliver_original", "research_original"):
        source["artifact"][grant] = False
        file.write_text(json.dumps(catalog))
        clean(json.dumps(request(f.sock, "catalog/preview", {}, 400)).encode(), server)
        source["artifact"][grant] = True
    address = source["url"]
    source["url"] += "?signature=" + SIGNED.decode()
    file.write_text(json.dumps(catalog))
    clean(json.dumps(request(f.sock, "catalog/preview", {}, 400)).encode(), server)
    source["url"] = address
    file.write_text(json.dumps(catalog))


def denied(f, key):
    payload = dict(
        revision=request(f.sock, "profiles/study")["revision"],
        idempotency_key=key,
        delegation=dict(binding="notices", max_records=1),
    )
    request(f.sock, "profiles/study/start", payload, 409)


def relocated(f, server, run, evidence, dest):
    output = dest / "research" / (run + ".output")
    count = len(server.requests)
    replay = subprocess.run(
        [
            f.binary,
            "research",
            "--bindings",
            f.root / "names.json",
            "--check",
            output,
            "--with-records",
            "--journal-directory",
            dest / "runs",
        ],
        env={"PATH": os.environ["PATH"]},
        capture_output=True,
        timeout=20,
    )
    assert replay.returncode == 0, replay.stderr
    clean(replay.stdout + replay.stderr, server)
    assert json.loads((output / "result.json").read_text())["harvest"]["delegation"] == evidence
    assert len(server.requests) == count


def qualify(binary, previous):
    with research_fixture(binary) as (f, server, base):
        server.book = workbook()
        server.model_inputs, server.requests = [], []
        server.RequestHandlerClass = Publisher
        source = site("sheet.xlsx", "xlsx", sheets=["Ports"])
        source["hosts"] = ["localhost.localdomain"]
        source["seeds"][0]["url"] = (
            base.replace("127.0.0.1", "localhost.localdomain") + "/sheet.xlsx"
        )
        catalog, file, options = configure(f, server, base, source)
        file.write_text(json.dumps(catalog))
        with f.running(*options, replay=False):
            preview(f, catalog, file, server)
            denied(f, "unapproved")
            assert not server.requests
            inspect(f, server, False)
            approve(f, file, catalog)
            study = launch(
                f, "study", "one-cell", delegation=dict(binding="notices", max_records=1)
            )
            evidence, _ = returned(f, study)
            # Remove only the intentionally altered copy generated by returned().
            tampered = f.root / "invalid.json"
            record = json.loads(tampered.read_bytes())["harvest"]["delegation"]["records"][0]
            assert record["item"]["title"] == "tampered"
            tampered.unlink()
            assert evidence["status"] == "partial" and "record_limit" in evidence["omissions"]
            (record,) = evidence["records"]
            item = record["item"]
            assert item["title"] == "Ports!A1" and item["text"] == EXPECTED["cells"]["Ports!A1"]
            assert urlsafe_b64decode(evidence["originals"][sha(server.book)]) == server.book
            assert server.requests.count("/sheet.xlsx") == 1 and server.model_inputs
            assert len(read_items(f.root / "state/missions")) == 1
            clean(json.dumps(request(f.sock, "operations")).encode(), server)
        inspect(f, server, True)
        before, after, dest = (f.root / name for name in ("snapshot", "after", "restored"))
        with fenced(f) as root:
            digest = maintenance(binary, "bundle", "backup", root, before, "--apply")["sha256"]
            stale = ("restore", before, dest, digest, "--current", root)
            token = maintenance(binary, "bundle", *stale)["review_digest"]
        count = len(server.requests)
        with f.running(*options, replay=False):
            catalog["delegations"]["notices"]["enabled"] = False
            file.write_text(json.dumps(catalog))
            proposal = request(f.sock, "catalog/preview", {})
            request(f.sock, "catalog/activate", {key: proposal[key] for key in ("base", "review")})
            denied(f, "revoked")
            preview(f, catalog, file, server)
        with fenced(f) as root:
            refused(binary, *stale, "--reconciled", token, "--apply")
            assert not dest.exists()
            current = maintenance(binary, "bundle", "backup", root, after, "--apply")["sha256"]
            assert current != digest
            restore = ("restore", after, dest, current, "--current", root)
            review = maintenance(binary, "bundle", *restore)["review_digest"]
            assert maintenance(binary, "bundle", *restore, "--reconciled", review, "--apply")[
                "applied"
            ]
            relocated(f, server, study["run_id"], evidence, dest)
            root.rename(f.root / "fenced-source")
            dest.rename(root)
        for index, executable in enumerate((binary, previous, binary)):
            if executable == previous and previous != binary:
                with fenced(f) as root:
                    rollback_readers(binary, root, bundle=True)
            f.binary = executable
            with f.running(*options, replay=False):
                denied(f, f"restart-{index}")
                assert not request(f.sock, "profiles")["delegations"]["notices"]["enabled"]
                assert len(read_items(f.root / "state/missions")) == 1
                assert (
                    request(f.sock, "delegations/" + study["run_id"])["return"]["sha256"]
                    == evidence["sha256"]
                )
        assert len(server.requests) == count
        inspect(f, server, True)
        print(
            json.dumps(
                dict(
                    projected_cells=1,
                    original_sha256=sha(server.book),
                    workbook_gets=1,
                    model_inputs=len(server.model_inputs),
                    replay_requests=0,
                    after_revocation_requests=0,
                    previous_binary=previous != binary,
                    relocated=True,
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("previous", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    qualify(str(args.binary.resolve()), str(args.previous.resolve()))
