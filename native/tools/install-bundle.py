#!/usr/bin/env python3
"""Stage and select a pinned Ghimera ARM64 bundle on Linux."""

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import tempfile


FILES = {
    "bin/ghimera-native": 0o555,
    "lib/libcurl-impersonate.so.4": 0o444,
    "lib/libminizip.so.1": 0o444,
}
SHA256 = re.compile(r"[0-9a-f]{64}")
DIRECTORY = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW


@contextmanager
def directory(path, parent_fd=None):
    descriptor = os.open(path, DIRECTORY, dir_fd=parent_fd)
    try:
        yield descriptor
    finally:
        os.close(descriptor)


def regular_file(parent_fd, name):
    descriptor = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent_fd)
    if not stat.S_ISREG(os.fstat(descriptor).st_mode):
        os.close(descriptor)
        raise ValueError(f"expected a regular file at {name}")
    return os.fdopen(descriptor, "rb")


def read_manifest(bundle_fd, pin):
    with regular_file(bundle_fd, "SHA256SUMS") as manifest:
        content = manifest.read(1024)
    if len(content) == 1024 or hashlib.sha256(content).hexdigest() != pin:
        raise ValueError("SHA256SUMS does not match the supplied pin")

    entries = {}
    for line in content.decode("ascii").splitlines():
        digest, separator, name = line.partition("  ")
        if not separator or not SHA256.fullmatch(digest) or name not in FILES or name in entries:
            raise ValueError("invalid SHA256SUMS entry")
        entries[name] = digest
    if entries.keys() != FILES.keys():
        raise ValueError("SHA256SUMS does not list every bundle file")
    return content, entries


def digest_payload(source, name, output=None):
    header = source.read(20)
    if header[:6] != b"\x7fELF\x02\x01" or header[18:20] != b"\xb7\x00":
        raise ValueError(f"{name} is not an ARM64 ELF file")
    digest = hashlib.sha256(header)
    if output is not None:
        output.write(header)
    while block := source.read(1024 * 1024):
        digest.update(block)
        if output is not None:
            output.write(block)
    return digest.hexdigest()


def verify_bundle(bundle, pin, destination=None):
    with directory(bundle) as bundle_fd:
        manifest, entries = read_manifest(bundle_fd, pin)
        for name, mode in FILES.items():
            section, filename = name.split("/")
            with directory(section, bundle_fd) as section_fd, regular_file(section_fd, filename) as source:
                if destination is None:
                    if mode & 0o100 and not os.fstat(source.fileno()).st_mode & 0o100:
                        raise ValueError(f"{name} is not executable")
                    digest = digest_payload(source, name)
                else:
                    with (destination / name).open("xb") as output:
                        digest = digest_payload(source, name, output)
                        os.fchmod(output.fileno(), mode)
                        output.flush()
                        os.fsync(output.fileno())
                if digest != entries[name]:
                    raise ValueError(f"checksum mismatch for {name}")

    if destination is not None:
        with (destination / "SHA256SUMS").open("xb") as output:
            output.write(manifest)
            os.fchmod(output.fileno(), 0o444)
            output.flush()
            os.fsync(output.fileno())
        for path in (destination / "bin", destination / "lib", destination):
            with directory(path) as descriptor:
                os.fsync(descriptor)


def stage(releases, bundle, pin):
    release = releases / pin
    if release.exists() or release.is_symlink():
        verify_bundle(release, pin)
        return
    with tempfile.TemporaryDirectory(prefix=".stage-", dir=releases) as temporary:
        target = Path(temporary) / "release"
        for section in ("bin", "lib"):
            (target / section).mkdir(parents=True)
        verify_bundle(bundle, pin, destination=target)
        target.rename(release)
        with directory(releases) as descriptor:
            os.fsync(descriptor)


def activate(root, root_fd, pin, expected):
    try:
        link = os.readlink("current", dir_fd=root_fd)
    except FileNotFoundError:
        previous = "none"
    else:
        prefix, _, previous = link.partition("/")
        if prefix != "releases" or not SHA256.fullmatch(previous):
            raise ValueError("current points outside the versioned releases")
    if expected is not None and previous not in (expected, pin):
        raise ValueError(f"current is {previous}, expected {expected}")
    verify_bundle(root / "releases" / pin, pin)
    if previous != pin:
        with tempfile.TemporaryDirectory(prefix=".activate-", dir=root) as temporary:
            link = Path(temporary) / "current"
            link.symlink_to(f"releases/{pin}")
            os.replace(link, "current", dst_dir_fd=root_fd)
            os.fsync(root_fd)
    return previous


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="operation", required=True)
    stage_args = commands.add_parser("stage")
    stage_args.add_argument("--bundle", required=True, type=Path)
    activate_args = commands.add_parser("activate")
    activate_args.add_argument("--expect-current")
    for command in (stage_args, activate_args):
        command.add_argument("--root", required=True, type=Path)
        command.add_argument("--manifest-sha256", required=True)
    args = parser.parse_args()

    pin = args.manifest_sha256
    expected = getattr(args, "expect_current", None)
    if not SHA256.fullmatch(pin) or (expected not in (None, "none") and not SHA256.fullmatch(expected)):
        parser.error("pins must be lowercase SHA-256 digests")

    try:
        args.root.mkdir(parents=True, exist_ok=True, mode=0o700)
        releases = args.root / "releases"
        with directory(args.root) as root_fd:
            lock = os.open(".install.lock", os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600, dir_fd=root_fd)
            with os.fdopen(lock, "rb+") as lock_file:
                fcntl.flock(lock_file, fcntl.LOCK_EX)
                if args.operation == "stage":
                    releases.mkdir(exist_ok=True, mode=0o700)
                with directory(releases):
                    result = {"operation": args.operation, "manifest_sha256": pin}
                    if args.operation == "stage":
                        stage(releases, args.bundle, pin)
                    else:
                        result["previous"] = activate(args.root, root_fd, pin, expected)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
