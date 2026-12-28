# Native Linux deployment and qualification

**Status — supervised evaluation.** The native Unix socket service can collect
without Python. Research requires its own reviewed recipe, authenticated HTTP
listener, model bindings and service directory. Use [the operations guide](OPERATIONS.md)
for admission, site review, profile activation, recovery and receipt inspection.
Keep triggers off unless each template and scope has independent authorization.

For multiple independent collectors, follow the [native publisher setup](PUBLICATION.md).
The [public wire format](PORTABLE-EVIDENCE.md) includes offline verification,
incremental consumption and sample deliveries.

## Build and stage

Use the [development packages](FINISHING.md) for the target Linux distribution.
Build on the intended architecture and compatible libc. On a small ARM64 host
set `CMAKE_BUILD_PARALLEL_LEVEL=1`. On a development host the following produces
a local package with the system curl transport. See [native builds](../native/BUILD.md)
for the optional curl transport and the separate Pi cross-build procedure.

```sh
cmake -S native -B gate-work/core -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build gate-work/core --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
scripts/package-native.sh gate-work/core gate-work/staged
python3 scripts/verify_install.py gate-work/staged
```

Use a new destination for each build. Staging supplies a checksum manifest,
a normalized tar archive and the MiniZip and optional curl libraries found
by the build. The binary still needs the target OS runtime libraries. Record
the archive digest independently and verify its origin before extraction.
The package script executes only a trusted local build. Verification uses
Python on the qualification host. The staged process runs without Python,
a worker or library path overrides. It starts idle with no approved decisions,
checks two service configurations, replays a bounded mission and tests restore.

For a candidate, repeat the build in a separate empty directory at the
same commit, with the same compiler, SDK, flags and package settings.
Compare the tested installation, the original tarball beside it and the
second tarball together. This development check runs with Python 3.11 or
later and accepts either supported target machine.

```sh
python3 scripts/check_package_pair.py gate-work/staged gate-work/rebuilt.tar.gz \
    --machine aarch64 >gate-work/arm-package.json
```

Retain that JSON independently with the build record. Before any trial,
compare the package, executable and installed checksum manifest digests
with the three hashes from [the native qualification plan](QUALIFICATION-WINDOW.md).
The file comparison also checks ownership in the archive, installed modes,
extra files and the target architecture of every packaged ELF library.

### Optional native archive package

For a recipient or producer that needs the [archive codecs](ARCHIVE.md),
use Zstandard and matching C++ Arrow and Parquet development files.
The following assumes a private target SDK with `include/`, one shared
library per component and separate redistributable notices. Set `sdk`
and `notices` to trusted absolute paths. The application never imports
Python to use these libraries.

```sh
cmake -S native -B gate-work/archive -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF -DGHN_PARQUET=ON -DGHN_ARROW_HEADERS="$sdk/include" \
  -DGHN_ARROW_LIBRARY="$sdk/libarrow.so.2500" \
  -DGHN_PARQUET_LIBRARY="$sdk/libparquet.so.2500"
cmake --build gate-work/archive --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
GHIMERA_ARROW_NOTICES="$notices" scripts/package-native.sh gate-work/archive gate-work/archive-stage
python3 scripts/verify_install.py gate-work/archive-stage
```

Setting `GHIMERA_ARROW_NOTICES` includes both native libraries and their
`LICENSE.txt` and `NOTICE.txt` in the package checksum manifest. Omit it
to depend on system Arrow and Parquet. Check the installed runtime and
store the actual library versions with the package hashes. Both packages
ship with retirement off. Keep the synthetic `deploy/qualification-window.json`
separate from the service configuration.

### ARM64 package and runtime compatibility

Match the target distribution and library ABI as well as the CPU.
For a Debian 13 ARM64 installation, build both variants above inside
Debian 13 ARM64 with GCC 14 or a compatible C++20 compiler. Use CMake,
Ninja, pkg-config, the standard compiler and packaging tools, and the
development packages for libxml2, SQLite, PCRE2, zlib, MiniZip, OpenSSL
and system curl. Add libzstd and the matching Arrow and Parquet SDK for
the archive variant. The build with `BUILD_TESTING=OFF` and the resulting
service need no Python interpreter. Keep the compiler, SDK and distribution
package versions with the hashes. Verify the actual target dependencies
before selecting a package for a trial.

On a development host of the same architecture, use a trusted unpacked
target filesystem with its own dynamic loader, `ldd` and runtime libraries.
The following offline check resolves the candidate against that root,
mounts only its required libraries and tests a transition from an older
package that uses the host distribution. Set `older` and `runtime` to
absolute paths. Keep the scratch directories on distinct test volumes.

```sh
python3 scripts/verify_native_image.py gate-work/archive-stage "$older" \
    --runtime-root "$runtime" --archive enabled --first gate-work --second /tmp
```

For a core package use `--archive absent`. Omit `--runtime-root` when both
packages use the host ABI. The synthetic fixture driver needs Python and
Bubblewrap on the development host. The loader trace checks every isolated
service start for Python dependencies. This exercise leaves hardware,
power and live workload qualification to [14B](MILESTONE-14B.md).

### Python compatibility distribution

From a clean checkout with a populated offline uv cache for the lockfile
and Hatchling, use a new output directory. This development command needs
Git, Python 3.11 or newer, uv and tar.

```sh
python3 scripts/package_python.py gate-work/python-distribution >gate-work/python-build.json
```

The command exports the current commit twice, uses its timestamp for both
builds, compares source and wheel hashes and checks every file against the
export. It installs the base wheel and locked dependencies into an empty
temporary environment. It checks the four console commands, legacy imports,
native worker interface, configuration loading and example watch without
contacting a source. Install this separate distribution only for Python
interfaces or explicitly selected workers.

### Cross-build on ARM64

For an emulated x86-64 compatibility check on Fedora 45 ARM64, use
`native/tools/build-x86_64.sh gate-work/check-x86` with a new work directory.
Install Clang, CMake, Ninja, rpmkeys, rpm2cpio, cpio and the DNF download
command first. Supply a second argument pointing to a saved `packages`
directory for offline rebuilds. Keep the signed RPM set and verify its
checksum manifest independently. This procedure extracts a separate sysroot,
runs selected tests under QEMU user emulation and exercises the service,
scheduled recovery, delegated acquisition, research restart and settlement.

To build the archive variant, also export `GHIMERA_X86_ARROW` pointing
at the matching x86-64 SDK and `GHIMERA_ARROW_NOTICES` as above. Keep
host and target libraries separate. On a host with high 48-bit mappings
the emulation launcher chooses a guest base to keep addresses within the
x86-64 user range. When checking an extracted tarball outside the
launcher, repeat the host check in [the cross-build script](../native/tools/build-x86_64.sh).
Use its `QEMU_GUEST_BASE=0x800000000000` setting for that user-mode
emulator when the check matches. This setting is unnecessary on native
x86-64 Linux and in a full-system guest.

The target archive is `gate-work/check-x86/package.tar.gz`. It contains
the installed x86-64 executable, target libraries, settings, units, schemas
and checksums. The launcher in `stage/bin` and the simulator are test
tools that stay on the build host. The package step resolves library
names with the target loader and runs the installed binary under QEMU.
A fresh guest image verifies the package checksums before copying those
files. Check reproducibility with a second empty build using the same
RPM cache, compiler and source revision.

```sh
native/tools/build-x86_64.sh gate-work/check-x86-again gate-work/check-x86/packages
cmp gate-work/check-x86/package.tar.gz gate-work/check-x86-again/package.tar.gz
python3 scripts/check_package_pair.py gate-work/check-x86/package \
    gate-work/check-x86-again/package.tar.gz --machine x86_64 >gate-work/x86-package.json
```

To check a relocated archive in both architectures on this machine, use
the [isolated restore drill](RESILIENCE.md#backup-and-restore) with

```sh
cross=gate-work/check-x86
python native/tests/control_upgrade.py STAGE/bin/ghimera-native PREVIOUS/ghimera-native \
  --isolated --alternate "$cross/package/bin/ghimera-native" \
  "$cross/tools/usr/bin/qemu-x86_64-static" "$cross/sysroot"
```

Use the [offline x86-64 guest](RESILIENCE.md#offline-x86-64-compatibility-and-interruption)
to test the shipped systemd unit, native research child processes, real
filesystem quotas and reboot recovery with a separate Linux kernel.
Measure throughput and endurance on physical hardware.

## Install on a dedicated host

Keep the selected package and configuration writable only by the administrator.
Use a dedicated unprivileged `ghimera` system user and group without login.
Example for a **fresh installation** on a host with systemd, after authenticating
the package and creating that account. Choose a unique build directory.

```sh
base=/opt/ghimera
build="$base/build-001"
install -d -m 0755 "$base" "$build"
tar -xzf gate-work/staged.tar.gz -C "$build" --no-same-owner
(cd "$build" && sha256sum --check SHA256SUMS)
ln -s "$build" "$base/current"
install -d -o root -g ghimera -m 0750 /etc/ghimera /etc/ghimera/specs
install -o root -g ghimera -m 0640 "$build/deploy/service.toml" "$build/deploy/decisions.toml" /etc/ghimera/
install -m 0644 "$build/deploy/ghimera.service" /etc/systemd/system/
systemd-analyze verify /etc/systemd/system/ghimera.service
systemctl daemon-reload
systemctl start ghimera
sudo -u ghimera "$base/current/bin/ghimera-native" profiles api /run/ghimera/api.sock /v1/operations
```

Verify an empty active list, worker state, resource ceilings and disk headroom.
The example accepts only `web_news`, grants no hosts, listens on a private Unix
socket and starts no watches. Add reviewed source decisions and recipes to
`/etc/ghimera`. Check populated specs with the same binary, decisions,
allowlist, worker options and service file before activating them.

```sh
sudo -u ghimera /opt/ghimera/current/bin/ghimera-native preflight --native-only \
  --specs /etc/ghimera/specs --decisions /etc/ghimera/decisions.toml \
  --service /etc/ghimera/service.toml --allow-sources web_news
```

The small-host example provides two active jobs, 16 queued collection runs,
one active job per configured host, a 512 MiB state volume floor and a 45 second
grace period. Both profiles reserve headroom for 4,096 state inodes and 1,024
temporary inodes at admission on filesystems with fixed inode capacity. The unit sets a 512 MiB cgroup memory limit, 150% CPU quota,
128 tasks, a 64 MiB temporary filesystem and a 90 second stop timeout. Tune
these after measuring the whole service including its children. Use
`deploy/server.toml` for a larger collection pool and a matching systemd
override for CPU, memory and temporary storage. Check actual cgroup enforcement
on each target. A memory limit can terminate a job. Leave room for recovery.

`systemctl stop ghimera` requests graceful shutdown. Check `journalctl -u ghimera`
and the operations endpoint after restart. Enable boot startup only after local
qualification. Keep sensitive service output and reports private. A systemd
restart does not retry a held mission automatically with the supplied policy.

### Optional integrations

The socket-only profile rejects HTTP and research listener settings. For
research use the HTTP service configuration in [the example](../examples/native-service.toml)
with protected credentials and an explicit research section. Review the
sandbox, helper paths, child permissions and budgets before enabling workers.
A document reader can use local PDFium, Tesseract and trained data without the
Python worker. Use `--worker "/opt/ghimera/venv/bin/python -m ghimera.native_worker --only detect_language"`
for a Python language fallback. Repeat `--only` for additional operations.
The worker rejects missing or inconsistent bindings and filters both the
handshake and requests. Omitting the option preserves the previous handshake.
Never store secret values in command lines, recipes or the service unit.

The base package excludes ONNX. For [document inference](NATIVE.md#optional-native-inference)
and [native reranking](OFFLINE_RERANKING.md#native-cpu-reranking), qualify a
separate `-DGHN_ONNX=ON` build. Provision compatible platform libraries and
pinned model exports separately. Verify the complete runtime dependency chain
in the isolated helper, including its memory limits. Run both the lightweight
and enabled test suites. Existing Python policies keep their original backend.

For ONNX tokenizer JSON, add `-DGHN_TOKENIZERS=ON`. The same option alone
enables direct safetensors scoring without ONNX. Cargo builds the pinned
Tokenizers static library on the build host. The service requires neither
Cargo nor a Python interpreter for this path. Install the reviewed model
files separately and use `ghimera-native store check-ranker FILE` under
the intended service account before approval. This command prepares the
model within the configured worker limits. It can create the private work
directory and never opens the corpus. The package script expects compatible
ONNX shared libraries on the target when that option is selected.

The installed collector units pass `--native-only`. Match that selection
during preflight. Check `runtime.native_only`, `runtime.operations` and
the selected storage encodings. Configure a separate profile without
this flag if an approved external worker is required. See
[native operation selection](WORKER-PROTOCOL.md#native-operation-selection).

## Storage and recovery

New watch databases default to 512-byte SQLite pages. Existing databases
keep their page size. Compare the [layout options](OPERATIONS.md#choose-the-layout-for-a-new-installation)
on the intended workload before the first start. Schema installation
and compatible upgrades run in one transaction. Keep the database and WAL
sidecars together, use the verified backup procedure, and account for
temporary WAL and checkpoint space separately from retained evidence.
The controller benchmark now reports startup write bytes, write calls,
bytes submitted to write operations and WAL size in addition to throughput.
Linux process counters include activity beyond the database. Measure
physical media wear on the intended hardware.

For an installation with native consumers, enable lossless compression
in a service drop-in after reviewing the [compatibility and rollback
procedure](RESILIENCE.md#convert-sealed-research-stores). Use the same
settings for preflight and the collector. The publisher reads each
format directly.

```ini
[Service]
Environment=GHIMERA_OUTBOX_STORAGE=gzip
Environment=GHIMERA_JOURNAL_STORAGE=gzip
Environment=GHIMERA_RESULT_STORAGE=gzip
```

Each setting defaults to `plain`. Select them independently. Leave
`GHIMERA_RESULT_STORAGE` unset for tools that open `result.json` by name.
Inspect `runtime.outbox_storage`, `runtime.journal_storage`,
`runtime.result_storage` and `runtime.new_state_page_bytes` in preflight.
These choices affect new writes. The external evidence format is independent
of all four settings.


| Owner and location | Recovery and retention rule |
| --- | --- |
| Collector state root and SQLite sidecars | Preserve the complete tree, including versions, admission keys, trigger ledger, counters, outbox, checkpoints, live limits and active catalog. Never truncate it to clear a backlog. |
| Standing output under `state/out` and private mission evidence under `state/missions` | Keep raw originals, batches, manifests, relationship data and receipts together. Archive using verified snapshots. |
| Research service, journals, delivery queues, retained corpus and model evidence | Place below state where practical. Quiesce and back up each independently configured external location in the same maintenance window. |
| Reviewed configuration, decisions and protected credentials | Manage independently. Keep historical revisions and current revocations. Verify current authority separately at cutover. |
| Runtime socket, temporary worker files and caches | Keep outside state. Let systemd remove its own runtime directory after stop. Never treat unknown checkpoints or delivery spools as caches. |

Use [receipt compaction](OPERATIONS.md#maintain-history) with an explicit
keep count, preview and cursor. It preserves identities. There is no age-based
deletion of evidence or authorization records. Use filesystem quotas and
capacity monitoring for archive growth. The disk floor checks the state
filesystem at admission. It cannot reserve future writes or space on another volume.

### Offline audit and backup

For a service with private originals, research archives or multiple stores
use [bundle maintenance](RESILIENCE.md#backup-and-restore). A [packed private backup](RESILIENCE.md#packed-private-backups) can reduce backup writes on installations with many small files. Restoration requires a
fenced current installation for restoration. The following single-tree
procedure remains available for standalone collector state. It cannot
verify archives and evidence held in other trees.

Drain first. Check active work, outstanding delivery reservations and held
operations. Stop **all** writers, including standalone helpers or delivery
commands. The collector lease excludes the native collector. It cannot
coordinate external writers. Run maintenance as the state owner. Use trusted
private directories on a filesystem supporting atomic no-replace directory
rename. The example assumes a private backup mount and a new destination.

```sh
umask 077
bin=/opt/ghimera/current/bin/ghimera-native
state=/var/lib/ghimera
snap=/backup/ghimera/snapshot-001
"$bin" maintenance audit "$state" > /backup/ghimera/audit-001.json
"$bin" maintenance backup "$state" "$snap"
"$bin" maintenance backup "$state" "$snap" --apply > /backup/ghimera/snapshot-001.json
```

Store the returned SHA-256 separately in a trusted location. Backup and restore
default to previews. Every file and relative name enters the digest. Special
files and symbolic links are refused. Audit checks SQLite integrity, selected
ledger links, archived receipts, local feed batches and digest-named gzip
originals. Review `external_batches` separately. For a growth forecast pass
the previous audit report from the same root as a final argument. The estimate
uses logical byte growth and current free space. A flat or shrinking sample
returns a null time estimate. It cannot predict other writers or workload changes.

```sh
"$bin" maintenance verify "$snap" "$digest"
dest=/var/lib/ghimera-restored
"$bin" maintenance restore "$snap" "$dest" "$digest" --current "$state"
```

Restore into a **new** directory. Inspect the preview and its `review.checks`
before separately recording the `review_digest`. With `--current` Ghimera
locks and compares the entire quiescent tree with the verified snapshot.
A difference, even a changed checkpoint, yields `current_state_diverged`
and withholds the digest. Preserve the newer state and reconcile it.
When recovering from complete loss of the original tree, omit `--current`
on both calls. That path cannot check for later writes. Keep all destinations
fenced until you have independent records of subsequent admissions, deliveries,
unknown outcomes and authorization changes including revocations.

After reconciling **all** checks and fencing the old writer, use the reviewed
digest with the same arguments. The review digest binds the snapshot, destination
and optional current tree. It does not grant authority. A bare `--apply` fails.

```sh
"$bin" maintenance restore "$snap" "$dest" "$digest" --current "$state" \
  --reconciled "$review_digest" --apply
```

Inspect the offline copy in isolation. Absolute store references retain their
original paths. Keep the old instance disabled. For cutover, mount the restored
state at the original paths, recheck external stores, repeat the audit and
verify current decisions. Never start two writers from the same snapshot.
A stale backup alone cannot establish whether a destination already accepted
a delivery. Hold uncertain outcomes for independent receipt reconciliation.

### Upgrade and roll back

1. Verify the candidate on matching hardware. Run `scripts/verify_install.py STAGE --previous /absolute/path/to/old/ghimera-native` with both builds' required libraries available.
2. Drain and quiesce the service. Take and verify a snapshot. Preserve existing configuration, unit, decisions and previous binary.
3. Stage the new package alongside the old one. Run preflight against actual reviewed inputs. Switch `current` using a temporary symlink and atomic rename on the same filesystem. Keep the service fenced until state and approval checks pass.
4. Inspect revision, holds, backlog, evidence, effective limits and authorization. Resume only eligible work. Inspect any unknown external result before retrying it.
5. For rollback, stop again. Revert the binary and reviewed configuration only when the old build understands the current state. For incompatible changes follow the offline restoration procedure. A snapshot rollback needs explicit reconciliation of later activity. The automated rehearsal exercises synthetic state with no irreversible external effects.

## Qualification

For an approved RC trial, follow the [14B plan](MILESTONE-14B.md)
and [continuous service verification](QUALIFICATION-WINDOW.md).
The software qualification below exercises its synthetic rehearsal.

Start from a clean local revision with the [fixture dependencies](FINISHING.md),
Clang Format, CMake, Ninja, systemd-analyze, bubblewrap, Linux user namespaces
and `/usr/bin/python3` 3.11 or newer. Set `CLANG_FORMAT` if the formatter
is outside `PATH`. If the checkout has no PDFium library under `.venv`,
set `GHIMERA_TEST_PDFIUM` to its absolute path. Release and sanitizer
tests must use the same library. Use a separate lightweight build directory. Supply both
`ghimera-native` and `ghn_tests` from the [previous build](MILESTONE-12-BASELINE.md)
without rebuilding it in place. Keep the checkout and package fixed while
the tests run.

```sh
export GHIMERA_CLANG_CHECKS=1
export GHIMERA_PREVIOUS_PACKAGE=/absolute/path/to/isolated-milestone-12-package
scripts/qualify.sh MILESTONE_11_BUILD
```

Keep the two predecessors separate. The Milestone 11 build exercises an
interrupted transfer without prefix digests. The installed Milestone 12
package supplies the previous native image for migration, outbox rollback,
publication and a second interrupted 8 MiB transfer with a verified prefix.
Use a clean staging directory containing `bin/ghimera-native`, libraries
and `SHA256SUMS`. No production data or services are needed. Omitting
`GHIMERA_PREVIOUS_PACKAGE` selects the legacy single-build checks and
leaves qualification of the Milestone 12 upgrade open.

The command prints a new private `gate-work/qualification.*` directory.
It checks the inventory against passing tests, runs regressions, builds a
standalone package twice, verifies the unit and rehearses install, upgrade,
rollback and isolated restore. It exercises process termination, real
storage pressure, returned evidence, paced research, fresh watches and
historical acquisition. It checks one scheduled watch and both triggers
during two blocked imports and reuses 20 private and 20 research slots
across three independent bursts. It compares performance, then runs address,
undefined behavior and leak sanitizers. Set `GHIMERA_CLANG_CHECKS=1` for
the focused Clang analyzer and ThreadSanitizer checks, or run
`scripts/check-native-analysis.sh` separately.

The accelerated replay trials use isolated 4 GiB temporary filesystems.
The short retention control uses a separate 6 GiB ceiling. These limits
do not reserve memory. Run the [long retention trial](RESILIENCE.md#research-retention-trial)
separately.
Budget RAM and swap accordingly. The burst runs at least 60,000 missions and
the mixed workload runs for one hour by default. Exercise one independently
with `scripts/stress-native.sh STAGE burst` or `scripts/stress-native.sh STAGE mixed`.
Use `GHIMERA_ENDURANCE_SECONDS` for shorter local checks. For physical
hardware qualification use the [continuous mixed workload](RESILIENCE.md#continuous-qualification)
with `TMPDIR` on a **dedicated** test volume with ample inodes.
Size it from measured growth with headroom for evidence and journals.
Check `df -i` as well as `df -h`. Exhausting a shared temporary filesystem
can affect unrelated services.
Use `GHIMERA_SANITIZER_JOBS=1` on a memory-constrained build host. Set `GHIMERA_SANITIZER_SHARDS=4` for four parallel test processes on larger hosts. The release
helper runs under the real sandbox memory ceiling because ASan shadow mappings
exceed it. The parent and in-process implementations remain instrumented.

### Read and verify the local report

Keep `summary.json` and its private input logs with the tested package.
The report records the revision, fixture and log hashes, compiler, build
settings, operator-selected options, resource use, fault checks and timings.
Keep raw logs private. The software run includes a short timed control.
An incomplete physical run remains a separate, failed hardware gate.

To run the additional full day automatically as part of qualification,
set `GHIMERA_PHYSICAL_ENDURANCE=1` on a verified physical test machine.
Alternatively run the [continuous workload](RESILIENCE.md#continuous-qualification)
alongside the software tests with a byte-identical binary. Use the actual
directory printed by the script and write the combined report separately.

```sh
work=gate-work/qualification.XXXXXXXX
python scripts/qualification_report.py "$work" --sustained "$TMPDIR/mixed.jsonl" \
  --physical --require-24h > "$work/hardware.json"
```

Use `--physical` only to attest an actual hardware run. The verifier checks
the continuous log against the staged executable and the software summary
against the original logs. Omit `--require-24h` only to inspect progress.
A physical pass requires the measured duration and final evidence audit.

Run separately on x86-64 Linux, ARM64 Linux and each intended physical Pi model.
Record OS, compiler, CPU, storage medium and filesystem, RAM, cooling, throttling,
service limits and worker selection. Repeat with the actual cgroup and systemd
unit on a disposable host. Observe RSS, child memory, disk writes, temperature,
queue age, restart counts and delivery backlog. Exercise bounded filesystem
space, unclean power loss, recovery and restore under isolated synthetic load.
Require passing checks, no unexplained growth, no lost or repeated receipts,
stable throughput and acceptable storage wear before approving a target.
See the [deployment baseline](MILESTONE-5.md) and
[Milestone 12 measurements](MILESTONE-12.md).
