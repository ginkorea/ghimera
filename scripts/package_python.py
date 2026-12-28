"""Build the compatibility distribution twice from Git, then use only the installed wheel."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_contents(source, sdist, wheel, version):
    prefix = f"ghimera-{version}/"
    with tarfile.open(sdist, "r|gz") as archive, zipfile.ZipFile(wheel) as package:
        sources = {str(f.relative_to(source)): f for f in source.rglob("*") if f.is_file()}
        expected = {prefix + name for name in sources} | {prefix + "PKG-INFO"}
        entries = package.namelist()
        assert len(set(entries)) == len(entries)
        assert {s for s in entries if ".dist-info/" not in s} == {
            s[4:] for s in sources if s.startswith("src/")
        }
        for member in archive:
            assert member.isfile() and member.name in expected
            expected.remove(member.name)
            name = member.name.removeprefix(prefix)
            if name == "PKG-INFO":
                continue
            data = sources[name].read_bytes()
            with archive.extractfile(member) as stream:
                assert stream.read() == data, name
            if name.startswith("src/"):
                assert package.read(name[4:]) == data, name
        assert not expected, sorted(expected)
        assert (
            package.read(f"ghimera-{version}.dist-info/licenses/LICENSE")
            == (source / "LICENSE").read_bytes()
        )


def verify_install(source, wheel, version, commands, env):
    venv = source.parent / "installed"
    python = venv / "bin/python"

    def run(*cmd):
        return subprocess.check_output(cmd, cwd=source, env=env, text=True, timeout=120)

    run(
        "uv",
        "sync",
        "--offline",
        "--frozen",
        "--no-install-project",
        "--no-dev",
        "--python",
        sys.executable,
    )
    run("uv", "pip", "install", "--offline", "--no-deps", "--python", python, wheel)
    run("uv", "pip", "check", "--offline", "--python", python)
    run(
        python,
        "-I",
        "-c",
        """
from importlib.metadata import version
from pathlib import Path
import sys
import chimera
import ghimera
from ghimera import native_worker

site = Path(ghimera.__file__).parent.parent
assert site.is_relative_to(sys.prefix)
for source in Path("src").rglob("*"):
    if source.is_file():
        assert (site / source.relative_to("src")).read_bytes() == source.read_bytes(), source
assert version("ghimera") == sys.argv[1]
assert chimera.Collector is ghimera.Collector
assert "hello" in native_worker.OPS
assert ghimera.GhimeraConfig.from_toml(Path("examples/chimera.toml"))
""",
        version,
    )
    for name in commands:
        assert "usage:" in run(venv / "bin" / name, "--help")
    watch = json.loads(run(venv / "bin/ghimera-watch", "check", "examples/watch.toml"))
    assert watch["record_source"] == "example_daily" and watch["sites"] == ["example.reports"]
    return watch["spec_sha256"]


def package(destination, work):
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()

    revision = git("rev-parse", "HEAD")
    epoch = git("show", "-s", "--format=%ct", revision)
    env = dict(os.environ, SOURCE_DATE_EPOCH=epoch, UV_PROJECT_ENVIRONMENT=str(work / "installed"))
    for name in ("PYTHONPATH", "PYTHONHOME", "PYTHONOPTIMIZE", "VIRTUAL_ENV"):
        env.pop(name, None)
    export = work / "source.tar"
    git("archive", "--format=tar", "-o", str(export), revision)
    for name in ("one", "two"):
        source = work / name
        source.mkdir()
        subprocess.run(["tar", "xf", export], cwd=source, check=True)
        output = work / f"{name}-dist"
        subprocess.run(
            ["uv", "build", "--offline", "--out-dir", output],
            cwd=source,
            env=env,
            check=True,
            timeout=180,
        )
        project = tomllib.loads((source / "pyproject.toml").read_text())["project"]
        version = project["version"]
        wheel = output / f"ghimera-{version}-py3-none-any.whl"
        sdist = output / f"ghimera-{version}.tar.gz"
        check_contents(source, sdist, wheel, version)
    hashes = {p.name: digest(p) for p in (sdist, wheel)}
    for filename, expected in hashes.items():
        assert digest(work / "one-dist" / filename) == expected
    watch = verify_install(source, wheel, version, project["scripts"], env)
    destination.mkdir(mode=0o700)
    for file in (sdist, wheel):
        shutil.copyfile(file, destination / file.name)
        assert digest(destination / file.name) == hashes[file.name]
    return dict(
        revision=revision,
        source_date_epoch=epoch,
        version=version,
        sha256=hashes,
        entry_points=sorted(project["scripts"]),
        watch_sha256=watch,
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires Python assertions")
    with tempfile.TemporaryDirectory(prefix="python-package-") as folder:
        print(json.dumps(package(args.destination.resolve(), Path(folder)), sort_keys=True))
