# Building `ghimera-native`

## Dependencies

Runtime: libxml2, SQLite 3, PCRE2 (8-bit), zlib, OpenSSL's libcrypto, libstdc++ — all already on
the Pi (Debian 13 trixie: libxml2 2.12.7+really2.9.14, sqlite 3.46.1, pcre2 10.46), so the Pi needs
**no package installed**. Plus either the system libcurl, or (production) curl-impersonate's
`libcurl-impersonate.so.4`, shipped in the bundle's `lib/`.

Bluesky Jetstream requires libcurl 8.11 or later with WSS enabled. The ARM64 bundle ships a WSS-enabled build. System libcurl builds without WSS keep the HTTP collection routes available, and the collection API reports `jetstream: false` in their live capabilities.

The arm64 bundle includes MiniZip for ZIP-compressed index files. MiniZip uses the existing zlib dependency.

Build: CMake ≥ 3.20, Ninja, pkg-config, a C++20 compiler (GCC ≥ 14 or clang), the `-dev`
packages of the above, including the MiniZip compatibility development package (`libminizip-dev` on Debian). toml++ 3.4.0 is vendored (`third_party/tomlplusplus`, MIT).

## x86_64 (a dev box)

```bash
cmake -S native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      [-DGHN_IMPERSONATE=ON -DGHN_IMPERSONATE_DIR=/path/to/libcurl-impersonate-v2.3.2.x86_64-linux-gnu]
ninja -C build && ctest --test-dir build --output-on-failure
build/ghimera-native version                 # {"impersonation_built": true, ...}
```

Sanitizers: `CC=clang CXX=clang++ cmake ... -DGHN_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug` (GCC needs
its libasan installed; clang carries its own runtime).

## aarch64 (the Pi), from an x86_64 box

```bash
native/tools/build-aarch64.sh WORK_DIR      # no root, no containers
```

It downloads, into `WORK_DIR`, Fedora's `binutils-aarch64-linux-gnu` (for `ld`), the Debian
trixie arm64 packages of the libraries above (a sysroot), and curl-impersonate v2.3.2's aarch64
release; builds with clang `--target=aarch64-linux-gnu` and `cmake-aarch64-toolchain.cmake`;
runs `ghn_tests` under `qemu-aarch64-static`; and leaves `WORK_DIR/bundle/` (`bin/ghimera-native`,
`lib/libcurl-impersonate.so.4`, `lib/libminizip.so.1`, and `SHA256SUMS`). The binary finds `lib/`
through `$ORIGIN/../lib`. The cross-build script links with that relative path and makes the same
library layout available to the executables under `build/`. With the same compiler and dependencies,
the installed bundle can be reproduced from different source and work directories. The script verifies
the installed path and starts the packaged executable without a host library override before writing
`SHA256SUMS`.

You can also build on a Pi with a compatible C++20 compiler, CMake and the development libraries.

## Stage and select an ARM64 release

Record the SHA-256 digest of `bundle/SHA256SUMS` on the trusted build host. Transfer the bundle and
obtain the recorded digest through your release channel. Set `PIN` to that digest and set
`CURRENT_PIN` to the digest of the release being replaced or to `none` on first activation.

```bash
ROOT="$HOME/.local/opt/ghimera-native"
python3 native/tools/install-bundle.py stage --root "$ROOT" \
  --bundle ./bundle --manifest-sha256 "$PIN"
python3 native/tools/install-bundle.py activate --root "$ROOT" \
  --manifest-sha256 "$PIN" --expect-current "$CURRENT_PIN"
```

The installer verifies the pinned manifest, file checksums, and ELF architecture before placing the
release in `releases/$PIN`. Activation re-verifies it and atomically selects it through `current`.
Use `$ROOT/current/bin/ghimera-native` as the service entry point. Restart the service during the
planned rollout. To roll back, activate the verified previous release with `--expect-current "$PIN"`
and restart. Check state compatibility before selecting an older release. Python is used by the
installation command and any configured specialist workers. Ordinary native collection can start
directly from the packaged executable.

## Checks before a roll

```bash
ctest --test-dir build --output-on-failure
python3 native/tools/mutants.py --build /tmp/ghn-mutants             # 32 killed, 0 survived
python -I native/tools/conformance.py --native build/ghimera-native --src src SPEC.toml...   # 0 mismatches
ghimera-native check SPEC.toml...                                    # digests; not_native lists unported seeds
```
