/goal Milestone 13 — Collect efficiently and deliver portable evidence

Implement Milestone 13 of Ghimera's modernization roadmap.

Read [NEXT-STEPS.md](../NEXT-STEPS.md), the [collection roadmap](COLLECTION-COVERAGE-PLAN.md),
the [Milestone 12 assessment](MILESTONE-12.md) and its
[measurements](MILESTONE-12-RESULTS.json), the [item format](EXTERNAL-ITEM-2.md),
[collection API](COLLECTION-API.md), [delivery contract](DELIVERY_OUTBOX.md),
[artifact guide](ARTIFACTS.md),
[delegation guide](DELEGATION.md), [resilience runbook](RESILIENCE.md)
and [production procedures](PRODUCTION.md) before making changes.

## Outcome

Deliver more distinct, usable source evidence per hour and per gigabyte
written. Reduce write traffic, retained bytes and repeat acquisition
independently. Preserve all 192 capabilities, native C++ and Python
functionality, configuration, existing stores and public interfaces.

Several independent Raspberry Pis may collect overlapping material.
A central data platform consumes their output alongside other external
feeds. **Ghimera's deliverable is portable evidence.** A consumer must
be able to read and verify everything approved for that destination
while every collector is offline and its SQLite files are inaccessible.

Use SQLite locally where it serves scheduling, recovery, approvals,
admission, quotas, delivery and deduplication. A local commit can make
work recoverable. Only verified publication to the configured destination
can complete an external delivery. Preserve existing local-only workflows.
Keep the platform's database design, loaders, integration of unrelated
feeds, enrichment and analytics outside Ghimera. No direct database
credentials, shared SQLite file, broker or central scheduler are required.

The existing installation sets the minimum for compatibility. Preserve
its useful behavior while allowing a simpler deployment. An operator
should be able to configure a source and its approved destination once,
then collect, queue, publish, verify and recover unattended with the
packaged native tools. Keep the number of processes, local folder layout
and choice of shipping script out of the new consumer contract.

## Measurement and targets

Preserve the Milestone 12 tree at `fbbbebf`, tested native code at
`55674f0` and qualification at `a1fd15d`. Reproduce the baseline before
changing behavior. Reuse the [frozen limits](../native/tests/fixtures/resilience.json)
and existing inventories. Freeze additional expected versions, occurrences,
source locations, bytes, relationships, grants, charges, destination
receipts and permitted retries before implementation. Hold out variations.

The main four-hour Btrfs window confirmed 240 edits, 7,080 bounded
missions, 14,160 private records and 1,180 studies. Compare at equal
completed work and then at equal budgets. Keep extra export work visible.
Use decimal GB. The **daily projection** is six times the measured
four-hour counter. The targets are proposed objectives for the same mix.

| Controller counter | Measured in four hours | Daily projection | Daily target | Stretch |
| --- | ---: | ---: | ---: | ---: |
| Logical writes (`wchar`) | 1.82 GB | 10.93 GB | 5 GB | 3 GB |
| Linux-accounted writes (`write_bytes`) | 12.53 GB | 75.18 GB | 25 GB | 10 GB |

These are optimization targets. Report misses and investigate them.
Retain the unrounded counts. Report the measured four-hour total and
its projection separately. Do not claim a saving by doing less work.
The original completed-work counts include repeated observations and
cannot be used as counts of distinct evidence.

- Count each verified publisher item and distinct source version once
  per test inventory. Report unique versions delivered per hour and
  per decimal GB of writes for each counter. Count occurrences, edits,
  collection observations and original byte digests separately. Show
  the numerator and denominator. Report an unavailable ratio when the
  denominator is zero or missing.
- For a fair comparison run the same existing delivery route on both
  binaries. Separately measure the complete new external handoff, including
  spooling, manifests, receiver verification, retries and reclamation.
  Count all producer services, including independently scheduled shippers.
  Report the receiver separately. Avoid double-counting child processes.
  Include deferred writes through drain and checkpoint. Compare idle,
  startup, steady and burst costs.
- Split database, write-ahead log (WAL), files, network traffic and sync
  time. Record cancellation counters, device activity, filesystem settings,
  free space, logical and allocated bytes, temporary peaks and inode use.
  Keep shared-device traffic and estimates of media wear distinct from
  process accounting. Compare equivalent Btrfs and ext4 installations
  where available. Use tmpfs only as a control.

## Implementation order

### 1. Prove delivery outside the collector

#### Preserve existing collection and delivery

Build a synthetic upgrade fixture with independently supervised native
collectors and a Python watch. Give each its own state, output directory
and separately scheduled publisher. Distribute the directories across
two volumes. Include scheduled and one-time requests, parallel sources,
stop checkpoints, daily caps, deferred items and restricted originals.
Exercise separate failures of a publisher, a collector and the secondary
volume. A missing, replaced or read-only volume must hold affected writes
without filling the system disk or starting an empty state. Keep other
sources working.

- Preserve [Python watch files and receipts](NATIVE.md#watches-from-files-without-the-api),
  native gzip batches, media bindings, [configured names](NAMES.md),
  source prefixes and destination approvals. Compare each format against
  its own contract, including empty runs, edits and withdrawals. Keep new
  manifests separate from legacy file discovery. Require no change to
  an existing reader or local-only configuration.
- Provide a read-only migration preview using `preflight --inspect-state`.
  Account for queued records, unshipped files, verified deliveries and
  uncertain outcomes per source. Verify destination bytes independently
  of local receipts and files under `.shipped/`.
  If the prior outcome cannot be verified, hold it for review.
- Compare both versions on isolated inputs with publication disabled for
  the candidate. Drain or reconcile the previous route under its original
  approvals. Transfer one source at a time, ensuring only one collector
  can advance its state and only one publisher can deliver its backlog.
  Block conflicting prefix changes while work is pending. Exercise a
  crash during transfer and rollback after the replacement has published
  an edit. Preserve versions, cursors, quota use and replay protection.

#### Provide native background delivery

Start with a standing watch publishing from a durable local spool to a
separate directory. Repeat against a synthetic S3-compatible destination
using the [native sink](../native/src/sink.cpp). Ship complete approved
batches asynchronously without a deployment-specific script or a Python
runtime. Preserve parallel standing work, shutdown checkpointing, per-source
routing and private original storage where these require local `--out`.
Keep direct publication and separately operated shippers available.
Verify that the replacement works with the old shipper stopped.

Then prove the handoff across bounded collection and authorized research.
Reuse the delivery outbox, health reporting and appropriate remote adapters.
Keep private mission evidence, completed research results and standing feeds
separate. Require an explicit grant for each export. A source allowlist
alone cannot authorize delivery to a bucket, prefix or other recipient.

- Keep `ghimera.external-item/2` as deterministic UTF-8 gzip JSON Lines
  and retain existing media bindings, result formats and legacy readers.
  Document the exact wire fields, types, optional values, encodings,
  timestamps with offsets, schema evolution and unknown-version handling.
  Supply machine-readable schemas, small public synthetic examples and a
  streaming validation command that needs only the published inputs.
- Provide a versioned manifest for a complete delivery. Bind a stable,
  nonsecret producer ID, destination scope, schema versions, immutable
  delivery ID, counts, object keys, lengths and full digests. Make clear
  which hashes cover transferred bytes and which cover original bytes.
  Preserve operator-defined prefixes and separate producer namespaces.
  An identity must survive restart and an authorized move. Provision
  independent identities for new installations cloned from one image.
- Preserve publisher and native item IDs, source versions, observation
  IDs, occurrence locations, acquisition and publication times, historical
  capture time, corrections, explicit withdrawals, parent links, media
  positions and research citations where applicable. Carry the permitted
  provenance back to a site revision, execution mode, run and authorization.
  Document which IDs and version counters are local to a producer or run.
  A later arrival can contain an older observation. A repeated body can
  represent a different occurrence, publisher or return to an earlier state.
- Give consumers a documented way to discover completed deliveries
  incrementally per producer, detect gaps and recover late batches without
  consulting a Pi. Test overlapping paths, clock skew and a producer
  reconnecting with older evidence. Keep manifests and data in the
  producer's authorized namespace. No collector may overwrite another
  producer's deliveries.
- Deliver authorized original bytes or a durable recipient-readable
  object reference with digest and length. A reference into the Pi's
  private artifact directory cannot satisfy an original delivery.
  Keep digest-only and metadata-only grants explicit. Refuse any delivery
  whose required material cannot be disclosed. Keep storage, delivery,
  original access and research grants independent. Exclude credentials,
  local paths, signed URLs and unrelated protected content. Keep private
  journals local. Preserve the full-container refusal.
- Publish immutable payloads first and expose the completion manifest
  last. Verify destination contents and reconcile an acknowledgment lost
  after publication. Use the exact prior ID and bytes on retry. Detect
  conflicts, damaged or absent objects, interrupted uploads, stale receipts
  and unsupported required schemas. Hold uncertain outcomes. A receiver's
  durable publication receipt proves only the agreed handoff. Leave
  downstream ingestion status to the platform. Distinguish locally
  queued, externally published, verified and unresolved states. A local
  handoff to a worker is insufficient to retire the last deliverable copy.
- Bound the local backlog by count and bytes. Expose oldest pending age,
  receipt identity, last verified delivery, retry time, pressure and safe
  reconciliation actions through the CLI and API. Protect pending evidence
  during receiver outages. Apply backpressure before exhausting disk.
  Keep independent work progressing within its approved limits.
- Route scheduled items and one-time responses to their approved
  recipients. Test two outputs with the same relative key and different
  grants. A stale approval, swapped destination or missing request binding
  must hold the affected batch without exporting it to a default feed.

#### Prove operation without Python

Make the standard production profile native C++ throughout. Provide
installable settings and service units for a single collector and for
independent instances on one machine. Keep Python libraries, commands,
plugins and tests supported. No new production step may require Python.

- Map each selected operation to its actual runtime. Prefer the
  [native operations](WORKER-PROTOCOL.md#native-operation-selection)
  already available. The current `--native-only` guard checks external
  worker flags. Include separately configured research helpers, model
  bindings, shipping, verification and maintenance in the deployment
  check. Explain any dependency before starting work. Reject an
  incompatible profile without silently switching backend or dropping
  an operation. Keep optional Python integrations explicitly selectable.
- Install the package in a clean Linux image without a Python interpreter,
  Python libraries or a virtual environment. From that image run
  preflight, scheduled and one-time collection, both mission types,
  delivery, inspection, reconciliation, backup, restore and rollback.
  Interrupt the publisher after destination commit and before local
  acknowledgment. Restart, drain and verify offline. Confirm the package,
  loaded libraries and all launched helpers used no Python. Keep the
  synthetic providers and test driver outside the image.
- Repeat the upgrade fixture with Python available only to the legacy
  installation. Match approved observations and verify receipts against
  each format's contract. Report every remaining Python dependency,
  its operation, the native alternative if available and any migration
  blocker. Separate development tools from installed requirements.

#### Verify a shared destination

Run three independent installations against one separate synthetic
destination. Give A and B an explicitly shared publisher item. Use
distinct original bodies X, Y and Z.

| Producer | Publisher item | Observations in producer order |
| --- | --- | --- |
| A | Article 1 | X as version 1, Y as version 2 |
| B | Article 1 | X as version 1, Z as version 2 |
| C | Article 2 | X as version 1 |

With sufficient permissions expect five observations, two publisher
items, four distinct publisher versions and three distinct original byte
digests. The fixture defines the shared item explicitly. Leave identity
resolution across unrelated sources to the consumer. Repeat one delivery
and reorder the batches. All counts must remain unchanged. Exercise an
explicit withdrawal and a return to earlier bytes separately.

Cut connectivity, restart a Pi and the receiver, lose an acknowledgment,
change a grant and restore service. Demonstrate that a fresh, independent
reader can validate the complete approved delivery, including original
bytes and exact relationships, using only the published material. Remove
access to producer state and block source access during readback. Include
an unrelated external feed at the destination. Leave it untouched. Report
process-isolated instances separately from physical Pi measurements.

### 2. Reduce write traffic without weakening recovery

Measure the cost of admission, acquisition, checkpoints, provider
accounting, delivery, receipts and retirement. In Milestone 12 the
WAL consumed 66.8% of measured sync time in one service comparison.
A separate exploratory trace of three 48-mission trials attributed
about 98.5% of logical writes to SQLite and its WAL on tiny pages.
Reproduce the attribution on representative mixed workloads before
selecting an optimization.

- Group compatible local updates and test bounded group commits with
  concurrent writers. Measure commit delay and throughput. Do not expose
  success until the required commit is durable. Preserve intent before
  external effects and verified settlement afterward.
- Separate frequently changing fields from immutable records where
  measurements justify it. Avoid duplicate serialization, unchanged writes
  and repeated payload copies. Compare checkpoint policies under load,
  slow readers, shutdown and restart. Bound WAL growth and worker memory.
- Compare the same concurrency on durable volumes and tmpfs. Repeat
  with monitoring enabled and disabled. Accept improvements only with
  equivalent readback, timely watches and successful interruption tests.
  Preserve synchronization guarantees for evidence, authority, charges
  and receipts.

### 3. Reduce the size of retained evidence

In the four-hour trial, journals and research files accounted for
246.91 MB of 285.37 MB in logical file lengths. Measure both logical
and allocated savings with filesystem compression recorded. Compare
storage, CPU, RAM, write volume, read latency, restart and replay.

1. Start with sealed journals and results. Compare the existing JSON
   and JSON Lines files against lossless gzip and Zstandard. Benchmark
   independently decodable blocks for active journals only after proving
   sealed replay. Preserve bounded streaming reads and interrupted tails.
2. Compare compact binary encodings such as CBOR or MessagePack for
   internal metadata only where repeated parsing or size remains costly.
   Measure shared immutable metadata and content-addressed original reuse
   within permitted access and retention boundaries. Avoid adding runtime
   dependencies without a demonstrated end-to-end benefit.
3. Require byte-exact reconstruction of canonical records and original
   files. Verify every digest, ledger link, citation and receipt offline.
   Refuse missing, reordered, substituted, oversized and corrupt data.
   Preserve independent identities and charges even when bytes can be shared.
4. Keep existing stores readable and the public handoff stable. Provide
   a versioned, opt-in migration with a space estimate, verified staged
   copy, atomic publication and recovery from interrupted conversion.
   Exercise C++ and Python readers, backup, relocation and compatible
   rollback. Leave the last good copy intact until verification succeeds.

### 4. Reclaim eligible space and prove long-term capacity

Make routine cleanup configurable, bounded and previewable. Keep
destructive maintenance off by default. Explain what is retained,
archived or reclaimed, why, how much workspace is needed and when
capacity will run out at the measured rate for each store.

- Recheck durable destination bytes and receipts before pruning an
  eligible acknowledged local copy. Keep originals required for offline
  replay, shared references, unresolved outcomes, pending handoffs,
  approval history, quota records and replay identities. Do not use a
  delivery receipt alone to authorize destruction of retained evidence.
- Compare page reuse, receipt compaction, incremental reclamation where
  supported and explicit full SQLite `VACUUM`. Use measured reclaimable
  space, spare capacity and write cost to govern compaction. Report
  logical row savings, pages available for reuse and filesystem blocks
  actually released separately. Interrupt each operation and repeat it
  safely. Recheck every receipt, version and archived key after recovery.
- Test 7,200 and 72,000 retained studies. Measure cold start, queue lookup,
  compaction, complete verification and restore. Repeat the private
  mission health test at 2,048, 20,480 and 72,000 missions. Compare each
  result to an independent directory walk before, during and after retry,
  retirement, a new admission and restart. Show measurement failure on an
  unreadable store. Repeated health reads must avoid scanning settled jobs.
- Repeat archival cycles, account for every byte removed and replay every
  prior key. Require no new acquisition, provider debit or delivery.
  Retain a full offline audit even if incremental verification is added.

### 5. Put the savings back into collection

Prove the effect of the changes on coverage and freshness at equal
resource limits. Include historical work, a busy source, a slow receiver
and fresh observations in the same trial.

- Freeze a second, oversubscribed inventory with short-lived items and
  edits. Compare the previous deployment pattern and the native replacement
  with the same source schedule, cutoff, approvals, CPU, memory, storage
  and network limits. Measure distinct versions verified by the deadline,
  p95 publication lag and time to clear the outage backlog. Require a
  repeatable increase in timely verified versions, with no loss in the
  exhaustive trial. Report each source and mode so gains on one busy feed
  cannot conceal starvation elsewhere.
- Compare indexed, compressed and partitioned sources at 12,000 and
  120,000 rows. Count bytes scanned, expanded, retransmitted and retained.
  Resume only from a verifiable boundary with a pinned identity. Keep a
  verified full-read fallback. Test changed validators, reordered releases,
  repeated ranges, deep and missing revisits and multiple research returns.
  Verify cross-journal joins offline and refuse a mismatched member.
- Distinguish an hourly pacing limit at a robots lookup from a policy
  denial, timeout or unreachable publisher. Require a redacted reason,
  retry indication, no requests to the saturated source, progress on
  independent work and one eligible acquisition when capacity returns.
- Repeat three 20-study bursts with one worker and 20 retained slots.
  Refuse admission 21 before acquisition. Verify 80 provider units, 40
  private records, 21 watch versions and drain within 240 seconds per
  cycle. Exercise eight-publisher turnover during imports and delivery
  outages. Report p95 wait, detection lag, throughput, process-tree memory
  and temporary space by workload.
- Finish the fixed-rate sweep and confirm the proposed sustainable rate
  for one hour with competing watches and a slow receiver. Require zero
  client misses, refusals, unexplained deliveries or requests on replay
  at that rate. Above it, separate refusals from client misses and verify
  that every admitted job drains. Record the tested operating range per
  profile. Keep scheduling local unless an approved workload demonstrably
  exceeds an optimized single host.

### 6. Verify recovery across installations

Use a second physical host when available. Fence the old writer and
restore a verified synthetic bundle under new paths. Verify every
original and citation offline. Replay old keys without additional
charges or deliveries. Test upgrades and rollback with pending work.

For loss of the original installation, evaluate an independently
retained, current record of authority, admissions, debits and receipts.
Exercise a revocation, provider debit and accepted delivery newer than
the backup in separate trials. Refuse stale, missing or conflicting proof.
Keep uncertain outcomes held through restart. Repeat the restricted
workbook and equal-length substitution checks. Reconnecting a restored
collector must never expand permission or silently fork a producer ID.

## Qualification and handoff

Use **four continuous hours** for the engineering comparison on available
hardware. Run through a normal final audit with identical workload,
limits and fault schedules. Record the exact binary, fixture hashes,
operating system, CPU, memory, medium, filesystem settings and limits.
Include a constrained ARM64 profile and a Raspberry Pi 5 class profile
with 8 GB of memory and separate ext4 system and data volumes. Label
simulations and extrapolations explicitly.

Keep the [physical deployment requirements](RESILIENCE.md#continuous-qualification)
open until independently passed. A full day requires at least 86,400
continuous seconds at deployment load and a complete audit on each
intended physical x86-64, ARM64 server and Raspberry Pi Linux target.
Exercise the installed systemd unit, startup, drain, automatic restart,
selected optional libraries and transport. Record power, cooling and
throttling. Interrupt power on disposable hardware at writes, checkpoints,
publication, debits and receipts. Compare committed effects with an
independent receiver. Report unavailable targets separately. Emulation,
CPU limits and projections cannot qualify a physical deployment.

### Acceptance

- Pass both the mixed installation upgrade and the Python-free production
  trial. Verify all three producers' permitted evidence from the shared
  destination alone. Report the results of the oversubscribed trial
  separately from the exhaustive inventory.
- Demonstrate repeatable gains in verified versions delivered per GB
  written and a smaller retained footprint for the same evidence. Keep
  throughput and freshness within limits frozen before optimization.
  Include both the complete handoff cost and maintenance overhead.
  Report the measured improvement and any gap to each target.
- Recover 100% of eligible originals, versions, occurrences, required
  relationships and source locations with sufficient approvals and
  budgets. Account for every omission under tighter limits. Preserve
  live state and collect each accessible edit in at most three polls.
- Require zero lost committed evidence, duplicate admissions or logical
  deliveries, unexplained charges, unauthorized accesses or disclosures,
  permission expansion and unintended movement of independent cursors.
  Preserve the recorded rude-mode default and source exceptions. Keep
  automated triggers and delegation disabled by default.
- Repeat the Milestone 12 fault matrix, including actual process termination,
  isolated filesystem and inode exhaustion, quotas, file-size limits,
  database contention and receiver outages. Retest every new commit,
  conversion, publication and cleanup boundary. Maintain the existing
  memory, queue and descriptor limits.
- Run the inventory, formatting, lint, native and optional builds,
  integration and Python regression suites, static analysis, sanitizers
  and concurrency checks. Record any skipped or blocked check.

Work autonomously with synthetic fixtures only. Keep C++ primary and
share the engine across watches, bounded missions and research. Preserve
existing extraction, OCR and research. Add no downstream processing.
Make incremental, independently verifiable local commits. Continue
independent work when hardware or a dependency is unavailable.

Deliver working implementations, public format documentation, sample
deliveries, operational instructions and machine-readable results.
Report collection gains, costs, recovery, limitations and separate
engineering, production and release decisions. Carry every recommendation
into the roadmap or Milestone 14 goal with a concrete test. Finish with
a clean tree. Do not push, tag, publish or deploy without explicit approval.
