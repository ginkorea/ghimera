# Milestone 5 engineering assessment

**Decision — supervised evaluation on the tested ARM64 Linux host. Production
and release approval remain open.** See [deployment](PRODUCTION.md),
[operations](OPERATIONS.md), [measurements](NATIVE-BENCHMARKS.md) and the
[capability inventory](../NEXT-STEPS.md#the-192-capabilities).

## Capability coverage

| Status | Milestone 4 | Milestone 5 |
| --- | ---: | ---: |
| Native C++ | 180 | 188 |
| Partially native | 5 | 2 |
| Python only | 4 | 1 |
| Additional libraries required | 3 | 1 |
| Total | 192 | 192 |

The inventory gate checks the 192 original IDs, implementation paths, 109
Python test files, and 213 distinct native test cases against the passing
log. The optional build requires five more tests. Changes to the remaining
exceptions need an explicit review. This is traceability evidence. Test coverage varies by
capability. External model quality, remote delivery and physical deployments
need separate qualification.

- A29 now ties observations, page bytes and current graph documents to the
  same browser capture. The effective digest is derived from the DOM or file
  field. Retained evidence keeps its original run's authorization chain.
- B18 and B19 support all 75 candidate codes, including 36 additions to the
  39 present in the previous table. The older estimate of 35 was stale.
  Common word and script evidence drives decisions. Keep the existing
  confidence thresholds and review ambiguous short text. Configurable language
  support does not establish accuracy for every language pair.
- B28–B31 run layout, table reconstruction, RapidOCR and Tesseract region
  extraction in a sealed native document helper. The lightweight build
  retains PDFium and whole-page Tesseract support. Neural inference needs
  `GHN_ONNX=ON` and approved graph, configuration and vocabulary files.
- C41 supports explicit native CPU WordPiece pairs in
  `ghimera.offline-reranking/3`. Python tokenizer JSON policies and C42
  direct PyTorch weights retain their Python implementations. A general
  PyTorch/Transformers loader would add substantial dependencies and needs
  its own approved model and tokenizer tests. C43 replays a completed score
  from its journal even if the model files have since changed.
- D20 can select Python worker operations independently using repeated
  `--only` flags. Research policies that request the standard Python PDF
  pipeline still need it. A15 remains a separate Python gateway integration.
  Native-only configurations need neither the Python worker nor its virtual
  environment.

The optional ARM64 build used ONNX Runtime 1.26.0 and ONNX Protobuf 1.21.0.
The tests executed small synthetic graphs with real data-dependent outputs,
including checks for bad dimensions, modified files and external tensors.
No pretrained weights were available. Correct inference contracts and
recovery say nothing about the accuracy of a specific pretrained model.
Qualify each export before enabling it. The standard package excludes this
runtime and the assets.

## Architecture and operational guarantees

The service coordinates job admission in a shared resource ledger. The
underlying acquisition and research implementations retain separate workers,
policy boundaries and recovery behavior. A bounded revision cache avoids
reparsing site definitions while making admission decisions. Operators can
reduce limits during activity without changing a job's pinned configuration.
The optional service table preserves legacy behavior when absent.

The controller samples disk bytes, free inodes, process RSS and delivery
pressure before admitting affected work. A single queue decision avoids
turning a changing capacity sample into an exception during timed scheduling.
Native delivery senders share the dispatch limit through outstanding queue
leases. Duplicate enqueue remains idempotent under pressure. The controller
reports overdue watches, repeated failures, resource deferrals, configuration
drift and outstanding work without returning the underlying page or exception.

Forum growth scheduling moved out of Runner. Batched indexed reads and a
bounded oldest-first heap keep the eligible selection within the site's
read budget. The architecture check keeps resource, operations and
maintenance modules independent of specific readers and execution services.
Runner, Control and main remain the largest implementation files, at 3,160,
2,562 and 2,107 lines respectively. Control still owns scheduling and parts
of the HTTP and catalog workflows.

The new maintenance command shares the collector's writer lease. It validates
ledger relationships and local evidence, streams file digests and publishes
verified copies using atomic rename. Directory outputs outside the state
root need their own verification and backup. Snapshot verification relies on
a separately retained trusted digest. Restoring older bytes cannot restore
knowledge of later revocations or external side effects. A restore with
`--current` refuses divergence. Apply requires a matching reconciliation
digest. Operators still need independent evidence of current authority,
past admissions and destination outcomes.

## Tests and failure exercises

All development inputs were synthetic. These runs used Fedora 45 AArch64,
GCC 16.2.1 and Clang 23.1.8. Native integration drivers exercised real
processes, loopback services and private Unix sockets.

- Milestone 4 passed 496 core tests. The updated lightweight build passed
  503 native tests and six CTest suites in 170.47 seconds. The ONNX build
  passed 508 native tests and the same six suites in 174.84 seconds.
  Neither CTest run reported a skipped fixture.
- The Python gate passed 2,194 tests in 1,391.92 seconds. A combined
  run under umask 077 found two tests that unintentionally created private
  directories for shared-directory refusal scenarios. Both fixtures now
  explicitly set the intended 0755 mode. The unchanged assertions passed
  under both masks. The full rerun passed 2,194 tests in 1,253.10 seconds,
  the offline lock check, Ruff, formatting and strict mypy over 247 files.
- AddressSanitizer exposed an out-of-bounds JPEG fixture read and an
  expired scoring configuration reference in the journal replay fixture.
  Both were corrected. All 503 cases passed with ASan, UBSan and leak
  detection. The Python-created journal driver passed separately under
  sanitizers. The instrumented parent uses the Release helper
  inside address-space-limited sandboxes. Its shadow mappings would
  exceed the real limit. Eight focused scheduling, delivery and worker
  tests passed under ThreadSanitizer. Clang static analysis reported
  no outstanding diagnostics in the eight reviewed translation units.
- A single contested slot alternated between eligible schedulers over
  100 turns. Tests covered reserved capacity, per-host deferral, stale live
  updates, lower ceilings across restart, SQLite contention, worker faults,
  a down destination, unavailable research services and an overdue watch.
- Integration tests covered opt-in triggered research and collection,
  pinned revisions, rollback, extraction corrections, uncertain outcomes
  and interruption during work. Receipt compaction preserved prior
  identities. Recovery refused tampered originals and batches, corrupt
  snapshots, active writers, links and orphaned trigger reservations.
- Dedicated private filesystems exhausted state and temporary space.
  After reclamation, replay with the same keys succeeded once. Tight inode
  floors independently deferred work even with free bytes. A full snapshot
  volume and an imposed file-size limit left no partial publication.
- The staged native-only service started with an empty approval list and
  no Python on PATH. A Milestone 4 executable created state, the new build
  replayed the old admission and ran a new job, and a divergent restore was
  refused. After independent review of the local-only job, rollback to a
  restored copy with the old binary returned the original receipt.
- The packaging gate verifies normalized archives and checks systemd
  syntax using a staged executable. A restrictive build mask initially
  prevented traversal of the packaged binary directory. It also exposed
  a mismatch in configuration modes. Staging now fixes package permissions
  explicitly. The native writer shares exclusive private staging, checks
  synchronization and preserves explicitly requested modes on replacement.
- The x86-64 build used a signed Fedora sysroot, Clang and QEMU user mode
  on ARM64. Seventeen focused tests passed, plus staged service startup,
  backup, restore and scheduled recovery. Emulation supplies compatibility
  evidence only.

### Reproducing the qualification

The combined workflow used `523dc37` with the older Milestone 4 binaries in
a separate directory. The same source tree produced two identical 5,917,877
byte archives under masks 022 and 077. The locally observed archive SHA-256
was `0196eabcd047dfd2ad8a2dd12b8943e353be5e77ab7a15f5e5b5c4d02654bce6`.
This digest identifies a local test artifact. Authenticate installation
packages independently. No release was published.

```sh
export CTEST_PARALLEL_LEVEL=5 CMAKE_BUILD_PARALLEL_LEVEL=5
export GHIMERA_SANITIZER_JOBS=1 GHIMERA_SANITIZER_SHARDS=4
GHIMERA_ENDURANCE_SECONDS=90 scripts/qualify.sh PREVIOUS_BUILD
scripts/check-native-analysis.sh
```

The workflow ran a five-minute burst and a 90-second mixed smoke test.
Longer isolated runs used `scripts/stress-native.sh STAGE mixed` separately.
During the combined workflow a three-job sanitizer build produced a
truncated assembler input. Rebuilding the remaining targets in the same
directory with the default single compiler process succeeded. All four
shards passed and the workflow recorded a local pass for the same commit. See [setup and target checks](PRODUCTION.md#qualification)
for the fixture and runtime requirements.

### Performance

The [paired measurements](NATIVE-BENCHMARKS.md#milestone-5) compare against
`49f476c`. Three-slot default throughput went from 1,216 to 1,200 items/s
in memory and 69.6 to 67.7 on Btrfs. One-slot throughput went from 922 to
944 items/s in memory. Three-slot controller CPU remained at 0.17 seconds
for 72 memory-backed missions. Polling operations on every submission
increased median submission time from 0.55 to 1.33 ms. A larger comparison
showed a 12% throughput drop during concurrent disk testing and 0.7% on
the 31-pair follow-up. Controller write accounting on Btrfs reached about
105 MB per 72 missions. Measure durability and media wear before approving
removable storage. Forum growth time fell by 24.1% with bounded selection.

### Endurance

The same development host ran several synthetic workloads. Each trial
repeated standing work, submitted bursts of six bounded missions and changed
the live admission limit. Mixed trials submitted one research question about
every five seconds and verified each result's archive digest. The parent
service CPU figures exclude helpers, and descriptors were sampled between
batches. Restarts occurred at batch boundaries. Separate integration tests
interrupted work during acquisition, processing and delivery.

| Trial | Seconds | Bounded | Research | Restarts | Forced stops | CPU s | Peak KiB | Max FDs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Early mixed | 1,800.72 | 25,944 | 349 | 10 | 5 | 146.29 | 40,972 | 16 |
| Staged mixed | 900.45 | 13,008 | 174 | 10 | 5 | 66.47 | 40,964 | 16 |
| Scheduled recovery build | 600.85 | 8,706 | 117 | 10 | 5 | 43.37 | 38,008 | 16 |
| Isolated burst | 300.15 | 75,552 | 0 | 4 | 2 | 302.14 | 37,448 | 16 |
| Isolated mixed before writer consolidation | 3,600.27 | 51,942 | 694 | 12 | 6 | 283.85 | 42,812 | 16 |
| Isolated mixed with final writer | 3,000.62 | 43,428 | 577 | 10 | 5 | 230.68 | 41,068 | 16 |
| Final package burst | 300.17 | 80,334 | 0 | 4 | 2 | 334.62 | 39,096 | 16 |
| Final package mixed smoke | 90.42 | 1,314 | 18 | 0 | 0 | 6.91 | 40,880 | 15 |

The first hour attempt on shared temporary storage failed with a pending
delivery after the 2,703-second checkpoint (42,504 missions). The receipt
reported two acquired items and no confirmed delivery. Concurrent trials
required about 15 file entries per mission on a shared 1,048,576-inode
volume. That points to inode exhaustion. The receipt alone cannot establish
the exact cause. The fixture removed its test tree, so this run cannot
demonstrate recovery of that specific batch. It is excluded from the
successful trials. The service now checks configurable inode floors,
and qualification mounts separate bounded scratch volumes for high loads.

The isolated burst checked 151,104 compressed originals in 338,162,903
logical bytes, with SQLite integrity OK and no pending deliveries or events.
The accelerated fixture uses an explicit local hourly request budget.
Completed test missions were forgotten after receipt inspection. Their
evidence remained present. The audits therefore report zero retained local
batch receipts and one external standing output. Separate restoration
tests validate retained batches and their identities. Evidence grows even
when controller memory stays bounded.

The final package burst verified 160,668 originals in 359,910,722
logical bytes and recorded zero pending deliveries and events.
The isolated one-hour mixed run verified 103,884 originals in 233,989,302
logical bytes. The final writer's 50-minute trial verified 86,856 originals
in 195,671,328 logical bytes. Both finished with SQLite integrity OK,
no pending deliveries, no pending events and no unfinished checkpoints.
Each test volume started with a separate 4 GiB limit. The hour trial retained
3,242,637 free inodes at the last sample. Hour-long observations with
periodic restarts cannot prove leak-free multi-day operation without restarts.

## Readiness and outstanding work

- **Supervised evaluation on ARM64 Linux** is supported for the tested
  configurations. Follow [installation and rollback](PRODUCTION.md) and
  [operational controls](OPERATIONS.md). Triggers require separate approval
  and remain disabled by default.
- **Unattended production and release approval remain open.** Test physical
  Raspberry Pi and x86-64 hardware, cooling, storage wear, abrupt power loss,
  systemd restart and cgroup enforcement. These Linux process trials do
  not exercise physical power failure or a running systemd unit.
- The shared ledger covers jobs in one service. Stage and child budgets are
  separate. Per-host accounting uses declared scopes. Standalone senders
  coordinate through their own queue. Active writes can consume disk after
  admission. Hard resource isolation still depends on the operating system.
  Compaction preserves identities and historical evidence can grow indefinitely.
- A revoked permission, later admission or downstream receipt can exist
  outside a restored tree. Always reconcile those decisions with the current
  authority before cutover. Uncertain remote outcomes can require human review.
  The synthetic rollback retains the upgraded tree separately and uses the
  old build with its matching checkpoint.
- Model-backed deployments require independent qualification of real assets,
  language accuracy and resource ceilings. Synthetic graphs verify the
  execution path. Platform and library combinations outside the tested set
  remain unqualified.

**Recommended Milestone 6** — run a 24-hour mixed workload on physical Pi
and x86-64 hosts with the actual service manager. Exercise filesystem and
power failures, quantify SQLite write volume on target media, and rehearse
cross-host restore against post-snapshot revocations and downstream receipts.
Qualify approved document and reranking exports against accuracy and memory
budgets. Preserve Python compatibility for gateways, tokenizer policies and
direct model loading.
