# Milestone 11 engineering assessment

The new `artifact` reader shares one acquisition path across watches,
bounded missions and independently approved research delegations.
See the [operator guide](ARTIFACTS.md), [disabled catalog](../examples/artifacts.toml),
[frozen baseline](MILESTONE-11-BASELINE.md) and [original goal](MILESTONE-11-GOAL.md).
Measurements in this report apply to synthetic fixtures on the physical
18-core Qualcomm ARM64 Linux host. No external archive, publisher or
production deployment was used.

## What was recovered

The saved Milestone 10 executable rejected the new seed. It could already
collect live HTML, mapped rows, pictures, PDF and Word content. The figures
below count independently addressable artifact evidence under the new
contract. They do not assume that every byte was unreachable by other means.

The [inventory](../native/tests/fixtures/artifacts/inventory.json) was
committed at `79ead25` before implementation. The
[historical proof](../native/tests/control_artifacts.py) passed before
the other readers were added. The [cross-mode tests](../native/tests/control_originals.py)
compare item locators, projected values and SHA-256 identities after
reading actual delivery files and sealed returns. Each column uses its
own state. The research column counts delegated evidence alone.

| Source | Watch | Bounded | Research | Original bodies per mode | Explicit parent links per mode |
|---|---:|---:|---:|---:|---:|
| CDXJ selected WARC member | 1/1 | 1/1 | 1/1 | 1 | 0 |
| Sequential local gzip WARC including revisit | 2/2 | 2/2 | 2/2 | 1 | 1 |
| Export manifest and three distinct rows | 4/4 | 4/4 | 4/4 | 3 | 3 |
| Worksheet cells | 4/4 | 4/4 | 4/4 | 1 | 0 |
| Presentation shape | 1/1 | 1/1 | 1/1 | 1 | 0 |
| HTML table cells | 3/3 | 3/3 | 3/3 | 1 | 0 |
| Finite HLS with separate files | 4/4 | 4/4 | 4/4 | 4 | 3 |
| Audio, video, descriptor and three supplied tracks | 6/6 | 6/6 | 6/6 | 6 | 5 |
| **Initial inventory** | **25/25** | **25/25** | **25/25** | **18** | **12** |
| Additional HLS layout with byte ranges | 4/4 | 4/4 | 4/4 | 4 | 3 |

Each initial run recovered 100% of the eligible occurrences, versions,
locators and expected parent links. All 18 original bodies matched their
delivered digests. The eight independent research acquisitions retained
11,904 bytes and spent 18 request units in aggregate. Local reads use no
network units. Index bytes contribute to transfer costs. Indexed evidence
retains the selected line, index digest and original WARC range. Keep the
full index separately if required.

The first WARC observation occurs in both archive routes. This yields 24
distinct logical records across the 25 route occurrences. The separate CDX
proof recovers the same older edition. The second capture of that payload
is a distinct observation. The second HLS layout adds one manifest and
reuses all three part hashes. The complete MP4 also contains those same
parts. No cross-mode sum is a count of unique publications.

An independently replayed update added four records for a reordered second
release, a corrected slide, one changed SRT cue, a revised descriptor and
its newly advertised thumbnail. Each watch delivered just the expected
changes. Fresh private and research snapshots matched the updated watch
values. Repeated admission keys returned the same IDs. No unexpected
records, duplicate deliveries, invented values or out-of-scope requests
were observed in these fixtures.

## Fidelity and evidence

- The first watch delivered the live edition. A separate historical watch,
  stopped and resumed private mission and approved research request recovered
  the earlier WARC response. A second import produced no extra delivery.
  The live edit arrived on its first poll. The live item ID, URL, version,
  digest and validators agreed with an independent control.
- Archive identity preserves the target URI, record ID, observation time,
  payload hash and member or range. Retrieval, supplied modification and
  publication remain separate. A repeated payload can point to an earlier
  capture. Sequential lookup resolves forward and backward references
  within 16 links. Indexed lookup requires the parent first. An unresolved
  or cyclic revisit, stale index, invalid range, truncated record or
  mismatched published checksum cannot establish a verified capture.
- The release fixture preserved quoted newlines and collapsed one repeated
  row. Stable keys and release pins reject conflicts. An incomplete export
  makes no withdrawal claim. The workbook retained the Korean header,
  merged range, literal formula, supplied cached value and explicit blank.
  The absent cell and hidden sheet produced no projected values. Slide
  order, shape ID, multilingual table headers, row spans and column
  positions survived readback.
- The AV1 playlist retained initialization bytes, two ordered parts and
  the completed manifest. The alternate layout verified explicit and
  implicit offsets. Korean VTT, English SRT and an untimed transcript kept
  their own language, role, version and supplied timing. A subtitle edit
  left the audio and video untouched. Tests distinguish unavailable tracks,
  declared absence and unknown availability. Encryption and missing parts
  prevented completion.
- Research verified the historical quote against its exact citation digest
  after removing the index and archive. Other families passed record and
  location readback and journal verification. A verified return does not
  imply the planner answered its whole question. The fixture planner can
  stop at saturation with a partial answer.

## Access, interruption and delivery

The reader uses existing decisions, pacing, request handling, identity,
transactional staging and delivery proofs. Archive targets, sibling file
names, local digest pins and recipient grants are independent. Profile
previews expose the route, original store, delivery form, selection and
limits. Triggers and delegation remain opt-in. The recorded rude-mode
default and explicit exceptions are unchanged.

Separate storage, delivery and research approvals are mandatory for
their respective recipients. Selecting a visible sheet with restricted
content elsewhere in the workbook did not authorize transfer. Removing
each grant independently caused validation failure. With full-container
permission, narrowing the research record limit to one returned one cell,
one original and a partial result with a record-limit omission. A whole
container must be acceptable at each destination. A restricted excerpt
alone cannot use this route.

The [range test](../native/tests/control_ranges.py) used a loopback HTTP
publisher and a 16,778,478-byte MP4. After a real process kill during
the second range the service resumed at byte 8,388,608. Only the interrupted
request repeated. The complete path used three approved requests. A
changed strong ETag invalidated partial storage. A non-private directory
stopped the operation before any request. A kernel file-size limit
interrupted a write while leaving the prior verified file and delivery
intact. Identical approvals in independent executions produced one stored
object. The serialized return stayed under 50,000 bytes. Replacing the
object with different bytes of identical length invalidated offline replay.

The 4,000-row test killed the service after a committed delivery batch
and compared every key, location, text, digest and version to the
uninterrupted run. Orchestration tests exercise pause, cancellation,
draining, revocation, held evidence return, retry and interrupted delivery.
A conflicting return stays held. An operator reconciles uncertain provider
outcomes before another attempt. The M10 → M11 → M10 exercise kept the
same existing catalog, quota and saved watch state. New formats require
a reader that understands them.

## Performance

Alternating paired Release measurements used the preserved M10 binary
and the new executable. Each service sample processed 120 missions and
242 requests with 13,320 fixture body bytes. Values are medians over seven
pairs, with the prior value first. CPU and RSS describe the collector.

| Workers | Items/s | CPU seconds | Peak KiB | p95 submission ms | State bytes |
|---|---:|---:|---:|---:|---:|
| 1 | 694.1 → 681.0 | 0.40 → 0.41 | 29,396 → 30,076 | 1.348 → 1.563 | 3,318,814 → 3,316,766 |
| 3 | 1,057.9 → 1,078.1 | 0.33 → 0.33 | 37,376 → 38,000 | 2.302 → 2.342 | 3,316,798 → 3,308,552 |

The first single-worker p95 increase did not repeat across 11 further
pairs. Submission p95 moved from 1.263 to 1.218 ms with one worker and
from 1.964 to 2.103 ms with three. Throughput moved from 861.8 to 836.6
and from 1,167.7 to 1,165.9 items/s. Other qualification ran concurrently.
The 13 cold cases used 21 alternating pairs each. Median changes ranged
from −1.3% to +2.8%. Research admission moved from 108.04 to 108.60 ms.

### Disk cost of historical imports

A compressed 19,173-byte export expanded to 145,780 bytes and 4,000 rows.
The first disk run was much slower than tmpfs. Two alternating measurements
per build on the same Btrfs workspace isolated the per-row commit cost.
An isolated bulk reader now groups at most 64 verified rows, flushing
when buffered row text reaches 512 KiB. SQLite savepoints preserve item
rollback within the group. Delivery drains after commit. Network fetches,
multi-site jobs, copy detection and research handoff stay outside this
optimization.

| Btrfs metric | Before batching | After batching |
|---|---:|---:|
| Elapsed seconds | 8.30 | 1.09 |
| Rows/s | 482 | 3,662 |
| CPU seconds | 1.405 | 0.485 |
| Peak KiB | 46,140 | 46,440 |
| Logical bytes written | 132.74 MB | 76.71 MB |
| State size | 15.98 MB | 15.98 MB |
| Manual watch lag | 8.26 s | 1.06 s |

Startup was measured separately by polling readiness. The small replay
service usually reported ready on the first 50 ms poll. Write totals are
process counters. Physical write amplification was not measured.
One post-change interrupted disk run recovered after 512 delivered records
and matched all 4,000 rows. With `--parallel-standing`, the scheduled
independent-host edit reached delivery 48.8 ms after its due time while the
archive response was still blocked. A same-host request began under the
shared pacing rule and delivered after the fixture freed the origin,
124.9 ms after due time. Both required one poll against a target of three.
The final lightweight and optional tmpfs runs each took 0.367 s for
4,000 rows. Forced stops at 512 and 256 delivered records respectively
produced the same output on restart. Independent-host scheduled lag was
24.9 and 27.1 ms, with shared-host lag of 92.1 and 103.4 ms.
A busy host can still delay a watch until a transfer completes or times out.

## Capacity

The first 20-study burst with one worker and 20 retained-job slots left 19
queued. Maximum observed time from submission to leaving the queue was
98.545 seconds, sampled every 250 ms. Drain through completion took
101.592 seconds after acquisition. Admission 21 received HTTP 409 before
another provider debit. The ledger showed exactly 80 units for the private
and standing requests. All 40 private records and 21 watch versions were
present. No edit needed a second poll. A repeat on the final code
also left 19 queued, with a 93.927 s maximum observed wait and 96.795 s
drain. All 20 completed again with exactly 80 units.

| Route | Acquisition median / p95 ms | Watch median / p95 ms | Private records/s | CPU seconds | Peak KiB |
|---|---:|---:|---:|---:|---:|
| M10 bounded | 4.58 / 4.94 | 4.39 / 7.36 | 236.71 | 0.10 | 30,776 |
| M11 bounded | 4.66 / 5.13 | 4.46 / 7.52 | 236.96 | 0.10 | 31,496 |
| M11 delegated | 6.62 / 7.87 | 9.33 / 10.36 | 148.92 | 0.18 | 35,568 |

Allow at least 20 free retention slots for this burst in addition to
existing jobs. Set worker count from the acceptable wait and available
resources. One worker suits a roughly two-minute synthetic drain window.
A completion still occupies a retention slot. Pending collections count
during preflight. A direct admission racing a handoff can still require
explicit retry without repeating acquisition.

## Architecture and verification

Reader registration dispatches to one artifact session. Format handling
lives in the WARC, bulk, structured document and published media adapters.
Source policy, file access and storage have separate implementations.
The Office readers reuse the existing safe ZIP package checks. CSV
extraction and legacy record mapping share the row parser. Generic
orchestration retains scheduling, access decisions, resource accounting
and evidence delivery. The new paths require no additional Python worker
or media encoder. The existing 192 capability definitions remain intact,
with 191 classified C++ under the optional native build and A15 still
partial. The [existing gateway handoff](../CHALLANGE-HANDOFF.md) remains
in force. No challenge, translation or content-production work was added.

| Check | Outcome |
|---|---|
| Lightweight Release | 541 native cases, 6/6 CTest suites |
| ONNX and native tokenizers | 549 native cases, 6/6 CTest suites |
| Real Chromium, discovery, dynamic applications and dedicated protocols | Production service fixtures, including interruption and sealed replay |
| Archive, original, storage and disclosure fixtures | Delivery readback in all applicable modes and negative controls |
| Python compatibility | 2,194 passed across six disjoint file groups |
| AddressSanitizer and UndefinedBehaviorSanitizer, leak detection enabled | 541 native cases in four shards plus the records compatibility suite |
| Native race checks | 20 focused cases under ThreadSanitizer |
| Quality | Inventory, format, lint, strict Python type check, Clang analysis on touched collection modules and storage, Rust formatting and offline Clippy |

The initial Python run passed 2,193 cases and exposed a startup race
reading Chromium's debugging endpoint. The browser fixture now waits
up to ten seconds for both endpoint lines before connecting to the same
owned tab. All original assertions remain. The full rerun passed.
Initial native runs caught an outdated example approval and a test
executable replaced during a rebuild. The corrected catalog and stable
executables passed the repeated suites.

### Reproduce

Use the [native build instructions](../native/BUILD.md) and existing
[gate environment](../scripts/gate.sh). Set `GHIMERA_NATIVE_BUILD` to the
optional build directory for the second pass. The Python checks need
the actual Chromium, isolation, font and OCR fixtures. Use the same build
type, storage and resource settings for comparisons.

```sh
scripts/verify.sh fast
scripts/verify.sh native
scripts/check-collection.sh aa6b90c
bash scripts/gate.sh
python scripts/benchmark_artifacts.py "$CURRENT" --interrupt
python scripts/benchmark_delegation.py "$M10" "$CURRENT" --upgrade
python scripts/benchmark_delegation.py "$M10" "$CURRENT" --count 20
python scripts/benchmark_service.py "$M10" "$CURRENT" --count 120 --pairs 7 --all-limits --min-relative 0.85
python scripts/benchmark.py "$CURRENT_TESTS" --baseline "$M10_TESTS" --runs 21
```

Use collector paths for `M10` and `CURRENT` and test executables for
`M10_TESTS` and `CURRENT_TESTS`. The baseline is `aa6b90c`. For the disk
comparison, use `47d77b7` and `63ce3bb` with the same current benchmark
script and a private disk-backed `TMPDIR`. The synthetic service loader
uses a 30-second mission window. A very slow disk may require a larger
approved test window.

## Boundaries and next qualification

The results qualify the exercised contracts. They cannot establish
universal web coverage, production endurance or recovery under physical
power loss. The fixed-file reader supports approved sibling names and
exact targets. Its bounded in-memory containers and indexes can require
a repeated scan after interruption. Only pinned direct audio and video
have durable range resume. A complete source export needs the supported
versioned manifest shape. Playlist support is finite and unencrypted.
Unsupported Office variants, formula execution and generated tracks are
outside the reader. The test for a constrained write used EFBIG. A genuine
full filesystem, long-term compaction of the separate content store and
cross-host restoration of these new references remain unqualified.
No new physical x86-64, Raspberry Pi or live-provider run was made.
No required native case was skipped on the tested configurations.

The next priority is **Milestone 12 resilience and scale**. The
[roadmap acceptance checks](COLLECTION-COVERAGE-PLAN.md#milestone-12-qualification-after-historical-imports)
cover storage failure and restore, queue retention, mixed-host freshness,
hardware endurance, larger indexes and disclosure. Preserve this inventory
as a control. No distributed execution, release or production deployment
was undertaken.
