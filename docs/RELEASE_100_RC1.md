# Ghimera 1.0.0 RC1 downloads and verification

[Download the GitHub prerelease](https://github.com/ginkorea/ghimera/releases/tag/v1.0.0-rc.1)
for supervised evaluation. The annotated tag `v1.0.0-rc.1` identifies the
[tested source](https://github.com/ginkorea/ghimera/commit/685ffbbedb970f2ad583a09a189602b407a3bce8).
The [engineering manifest](MILESTONE-14A-RC1.json) records the eight
packages at the time of qualification. Its `published` field describes
that earlier snapshot. The tag annotation records the SHA-256 of the
download inventory, including the two bundles and that unchanged manifest.

## Choose a package

| System | Download |
|---|---|
| Raspberry Pi running 64-bit Debian 13 | [Pi bundle](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-pi-arm64-bundle.tar.gz) with the ARM64 archive package, setup checks, examples, notices and optional Python wheel |
| Debian 13 ARM64 | [Core](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-aarch64-debian13-core.tar.gz) or [archive](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-aarch64-debian13-archive.tar.gz) |
| Fedora 45 ARM64 | [Core](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-aarch64-fedora45-core.tar.gz) or [archive](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-aarch64-fedora45-archive.tar.gz) |
| Fedora 45 x86-64 | [Core](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-x86_64-fedora45-core.tar.gz) or [archive](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-linux-x86_64-fedora45-archive.tar.gz) |
| Optional Python compatibility | [Wheel](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0rc1-py3-none-any.whl) or [source distribution](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0rc1.tar.gz) |

Both native variants run without Python. Core supports portable evidence.
Archive adds Parquet and JSON Lines with Zstandard. Check the system
libraries for the selected distribution. Keep the [support files](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-support.tar.gz)
for notices, build inputs, offline sample data and verification tools.
To reconstruct the full engineering directory, extract the support files
and place all eight individual packages in `ghimera-1.0.0-rc.1/`. Run
`sha256sum --check --strict SHA256SUMS` inside that directory.

## Verify a single download

In an empty directory, download [SHA256SUMS](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/SHA256SUMS)
and your chosen file. Compare the checksum list with a trusted copy of
the tag annotation or this guide before extraction. The following checks
the Pi bundle. Change `package` to verify another file.

```sh
set -eu
package=ghimera-1.0.0-rc.1-pi-arm64-bundle.tar.gz
printf '%s  SHA256SUMS\n' 6703d076699de5034b3f8a2069534a111da73fc93f1ef21061223c361e2727c5 | sha256sum --check --strict -
awk -v file="$package" '$2 == file' SHA256SUMS | sha256sum --check --strict -
```

For the Pi bundle, verify the contents and follow its `README.md` for
runtime checks. These steps leave running services and stores untouched.

```sh
tar --extract --no-same-owner --gzip --file ghimera-1.0.0-rc.1-pi-arm64-bundle.tar.gz
cd ghimera-1.0.0-rc.1-pi-arm64
sha256sum --check --quiet --strict SHA256SUMS
```

## Before using existing state

Read the [upgrade and rollback guide](PRODUCTION.md) and the
[deployment limits](MILESTONE-14A.md#deployment-limits). A blank optional
nickname can prevent collection of a thread. A malformed hostname can
cause a recipient to reject a batch. Keep the originals and receipts for
reconciliation. The subsequent fixes are outside RC1. Production
approval still requires [live qualification](MILESTONE-14B.md).
