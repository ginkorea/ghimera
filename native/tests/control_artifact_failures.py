"""Negative controls for independent disclosure, file identity and container trust."""

import io
import json
import os
import subprocess
import sys
import zipfile
from unittest.mock import patch

from artifact_samples import samples, sha
from control_artifacts import configure, idle, launch, site
from control_delegation import read_items, research_fixture
from control_fixtures import request
from control_originals import spreadsheet


def approvals(binary):
    with research_fixture(binary) as (f, server, base):
        source = spreadsheet(f, samples())
        policy = source["seeds"][0]["artifact"]
        catalog, file, _ = configure(f, server, base, source)

        def check():
            file.write_text(json.dumps(catalog))
            return subprocess.run([binary, "profiles", "check", str(file)], capture_output=True)

        review = json.loads(check().stdout)
        route = review["profiles"]["collect"]["routes"]["port"]
        assert route["delivery"] == "full_original"
        assert route["projection"] == "selected_locations"
        assert route["artifact"]["sheets"] == ["Ports"]
        for key in ("retain_original", "deliver_original", "research_original"):
            policy[key] = False
            result = check()
            assert result.returncode and key.encode() in result.stderr + result.stdout, (
                key,
                result,
            )
            policy[key] = True
        assert not (f.root / "out").exists() or not read_items(f.root / "out")


def containers(binary):
    data = samples()["sheet.xlsx"]
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_ARTIFACT_ROOT=str(f.root)),
    ):
        path = f.root / "sheet.xlsx"
        source = site(path.name, "xlsx", local_sha256={path.name: sha(data)}, sheets=["Ports"])
        catalog, file, options = configure(f, server, base, source)
        file.write_text(json.dumps(catalog))

        def rejection():
            idle(f, watch)
            route = "collections/" + watch["id"] + "/runs"
            run = request(f.sock, route)["items"][-1]["id"]
            return request(f.sock, route + "/" + run)["receipt"]["refusals"]

        path.write_bytes(b"substitute")
        with f.running(*options):
            watch = launch(f, "monitor", "watch", run_now=True)
            assert "artifact_local_digest" in str(rejection())
            path.rename(f.root / "other")
            path.symlink_to(f.root / "other")
            f.act(watch, "run_now", key="link")
            assert "artifact_local_refused" in str(rejection())
            path.unlink()
            path.write_bytes(data)
            f.act(watch, "run_now", key="approved")
            assert not rejection()
            assert len(read_items(f.root / "out")) == 4


def external(binary):
    out = io.BytesIO()
    with (
        zipfile.ZipFile(io.BytesIO(samples()["sheet.xlsx"])) as z,
        zipfile.ZipFile(out, "w") as dest,
    ):
        for name in z.namelist():
            data = z.read(name)
            if name == "_rels/.rels":
                data = data.replace(
                    b'Target="xl/workbook.xml"',
                    b'TargetMode="External" Target="https://outside.example.test/file"',
                )
                assert b"External" in data
            dest.writestr(name, data)
    with research_fixture(binary) as (f, server, base):
        source = spreadsheet(f, {"sheet.xlsx": out.getvalue()})
        catalog, file, options = configure(f, server, base, source)
        file.write_text(json.dumps(catalog))
        with f.running(*options):
            watch = launch(f, "monitor", "watch", run_now=True)
            idle(f, watch)
            route = "collections/" + watch["id"] + "/runs"
            result = request(f.sock, route + "/" + request(f.sock, route)["items"][-1]["id"])
            assert "document_external_reference" in str(result), result
            assert not read_items(f.root / "out")
            assert "outside.example.test" not in json.dumps(result)


if __name__ == "__main__":
    approvals(sys.argv[1])
    containers(sys.argv[1])
    external(sys.argv[1])
    print("Verified independent disclosure, private roots, substitution and external relationships")
