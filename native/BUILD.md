# Building `ghimera-native`

## Dependencies

Runtime: libxml2, SQLite 3, PCRE2 (8-bit), zlib, OpenSSL's libcrypto, libstdc++ — all already on
the Pi (Debian 13 trixie: libxml2 2.12.7+really2.9.14, sqlite 3.46.1, pcre2 10.46), so the Pi needs
**no package installed**. Plus either the system libcurl, or (production) curl-impersonate's
`libcurl-impersonate.so.4`, shipped in the bundle's `lib/`.

Build: CMake ≥ 3.20, Ninja, pkg-config, a C++20 compiler (GCC ≥ 14 or clang), the `-dev`
packages of the above. toml++ 3.4.0 is vendored (`third_party/tomlplusplus`, MIT).

## x86_64 (a dev box)

```bash
cmake -S native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      [-DGHN_IMPERSONATE=ON -DGHN_IMPERSONATE_DIR=/path/to/libcurl-impersonate-v2.3.2.x86_64-linux-gnu]
ninja -C build && build/ghn_tests            # 38 tests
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
`lib/libcurl-impersonate.so.4`, `SHA256SUMS`). The binary finds `lib/` through `$ORIGIN/../lib`.

Building on the Pi itself also works (GCC 14.2 and CMake 3.31 are there) once the `-dev`
packages are installed; that is a change to the node and Main's call, so the cross build is
the documented route.

## Checks before a roll

```bash
build/ghn_tests                                                     # 38/38
python3 native/tools/mutants.py --build /tmp/ghn-mutants             # 32 killed, 0 survived
python -I native/tools/conformance.py --native build/ghimera-native --src src SPEC.toml...   # 0 mismatches
ghimera-native check SPEC.toml...                                    # digests; not_native lists unported seeds
```
