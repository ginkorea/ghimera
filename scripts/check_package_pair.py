"""Check reproducibility and bind a Linux package to the exact installation tested."""

import argparse
import hashlib
import json
import stat
import tarfile
from pathlib import Path

EXECUTABLE = "bin/ghimera-native"
MACHINES = {"aarch64": 183, "x86_64": 62}


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def inspect(stage, rebuilt, machine):
    archive = Path(f"{stage}.tar.gz")
    package_sha256 = digest(archive)
    assert not archive.samefile(rebuilt), "supply two distinct tarballs"
    assert digest(rebuilt) == package_sha256, "builds produced different tarballs"
    members = {}
    for path in stage.rglob("*"):
        assert not path.is_symlink() and (path.is_file() or path.is_dir()), path
        members[str(path.relative_to(stage))] = path

    # Stream member bytes without writing anything to the installation or executing the target.
    seen = set()
    contents = {}
    with tarfile.open(archive, "r|gz") as package:
        for member in package:
            name = member.name
            assert name in members and name not in seen, name
            seen.add(name)
            path = members[name]
            mode = 0o755 if path.is_dir() or name == EXECUTABLE else 0o644
            assert member.uid == member.gid == 0, name
            assert member.mode == stat.S_IMODE(path.stat().st_mode) == mode, name
            if member.isdir():
                assert path.is_dir(), name
                continue
            assert member.isfile() and path.is_file() and member.size == path.stat().st_size, name
            with package.extractfile(member) as stream:
                contents[name] = hashlib.file_digest(stream, "sha256").hexdigest()
            assert contents[name] == digest(path), name
    assert seen == members.keys(), "installation differs from package"
    manifest = contents.pop("SHA256SUMS")
    lines = "".join(f"{contents[name]}  {name}\n" for name in sorted(contents))
    assert lines.encode() == (stage / "SHA256SUMS").read_bytes(), "incomplete package manifest"
    libraries = {name: sha for name, sha in contents.items() if name.startswith("lib/")}
    for name in [EXECUTABLE, *libraries]:
        with members[name].open("rb") as file:
            header = file.read(20)
        assert header[:6] == b"\x7fELF\x02\x01", name
        assert int.from_bytes(header[18:20], "little") == MACHINES[machine], name
    return dict(
        machine=machine,
        bytes=archive.stat().st_size,
        package_sha256=package_sha256,
        binary_sha256=contents[EXECUTABLE],
        manifest_sha256=manifest,
        library_sha256=libraries,
        files=len(contents),
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path, help="tested installation next to STAGE.tar.gz")
    parser.add_argument("rebuild", type=Path, help="second package tarball")
    parser.add_argument("--machine", required=True, choices=MACHINES)
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires Python assertions")
    print(json.dumps(inspect(args.stage, args.rebuild, args.machine), sort_keys=True))
