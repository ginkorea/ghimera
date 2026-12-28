/goal Milestone 14A — Complete Ghimera engineering and freeze the release candidate

Implement the final engineering phase of [Milestone 14](COLLECTION-COVERAGE-PLAN.md#how-to-finish-the-modernization).
Finish the software for **Ghimera 1.0.0 RC1**. Produce a reproducible
candidate that can collect, preserve, deliver and recover evidence
with bounded local storage. Once 14A passes, designate the tested
packages RC1 locally. The [live 14B trial](COLLECTION-COVERAGE-PLAN.md#live-qualification-of-ghimera-100-rc1)
will qualify those exact packages for deployment.

## Starting point

Read [NEXT-STEPS.md](../NEXT-STEPS.md), the [roadmap](COLLECTION-COVERAGE-PLAN.md),
the [Milestone 13 assessment](MILESTONE-13.md) and its
[measurements](MILESTONE-13-RESULTS.json). Review the [reader](READERS.md)
and [profile](PROFILES.md) contracts, [portable evidence](PORTABLE-EVIDENCE.md),
[publication](PUBLICATION.md), [resilience](RESILIENCE.md),
[production qualification](PRODUCTION.md#qualification) and the
[A15 decision](../CHALLANGE-HANDOFF.md#what-remains-open) before changing code.

The native publisher already works across standing watches, bounded
missions and research. The [Parquet comparison](RESILIENCE.md#compare-completed-record-formats)
is a developer trial. The existing [reclaim command](PUBLICATION.md#reclaim-only-reproducible-projections)
removes reproducible projections. Production archival and retirement of
eligible local evidence still require implementation.

## Scope and invariants

- Use native C++ for all new production functionality. Preserve a lightweight
  installation without Python. Keep heavyweight libraries optional and
  report an unavailable configured format before collection starts.
- Preserve all 192 capabilities, public interfaces, old recipes, stores,
  evidence identities and Python workflows. Keep the 191 native capabilities
  and the documented A15 Python recovery exception accurately classified.
- Share acquisition, storage and delivery across all three modes. Keep
  schedules, state, permissions, disclosure limits, budgets and cursors
  independent. Preserve rude mode as recorded, source exceptions and
  existing access controls. Keep automation and destructive maintenance
  opt-in. Never widen authority through configuration, replay or restore.
- Focus on acquisition and evidence preservation. Add no new source
  families, downstream content processing, ingestion database, distributed
  scheduler or unrelated infrastructure. Preserve existing research,
  synthesis, OCR and extraction behavior.
- Use synthetic fixtures and isolated disposable installations exclusively.
  Leave the production Pi, its disks, credentials and destinations untouched.

## Implementation sequence

### 1. Freeze the baseline

Start from a clean checkout. Record the revision, package hashes, options,
fixture digests, volume, filesystem settings and resource ceilings. Preserve
a separately built pre-change reference. Run the affected tests and short
paired measurements before each significant change and again afterward.

Keep the [portable inventory](../native/tests/fixtures/portable.json),
[overload schedule](../native/tests/fixtures/portable-load.json) and
[historical controls](../native/tests/fixtures/resilience.json) intact.
Freeze additional expected records, bytes, versions, occurrences, locations,
relationships, grants, debits, receipts and failures before implementation.
Hold back variations for final verification. Keep missing, delayed, refused
and ineligible material distinguishable.

Use short paired runs and explicit extrapolation throughout development.
Retain actual counters and elapsed seconds. Label every projected rate and
its workload. Never extrapolate a successful audit, absence of failures,
hardware qualification or evidence completeness.

### 2. Implement compressed archival and offline recovery

Prove one complete path first. Have an approved watch produce structured
records, seal a batch, publish it, verify it independently, retire an
eligible local copy under explicit policy, restore it and replay it without
new external effects. Interrupt each transition. Then exercise both mission
types and concurrent producers.

- Implement real native **Parquet with Zstandard** writing, reading,
  verification and restoration for sealed structured records. Use an
  explicit versioned schema. Preserve missing versus null fields, numeric
  precision, timestamps, repeated positions, record order and exact bytes
  wherever identities or receipts depend on them. Preserve any information
  the column layout cannot represent losslessly. Reject unsupported or
  damaged inputs before they can authorize cleanup.
- Keep originals, media, documents and published tracks byte-exact.
  Link them by stable identity and digest within approved boundaries.
  Preserve every occurrence, edit, reappearance, withdrawal, relationship,
  source coordinate, authorization commitment and research citation.
  Never infer permission to disclose one copy from a matching digest.
- Keep SQLite for live transactions, scheduling, quotas, recovery,
  deduplication and receipts. Preserve the existing portable v1 contract,
  gzip JSON Lines, private archives, legacy consumers and local-only
  operation. Make the new format independently selectable. Never silently
  substitute an encoding or invalidate an existing receipt.
- Bound file size, rows, memory, open files, temporary space and flush
  time. Seal immutable batches within one producer, destination, schema
  and disclosure scope. Compare small compressed JSON Lines batches with
  Parquet, and direct writing with packing at the approved destination.
  Count every durable copy and conversion. Keep small deliveries timely.
  Select defaults by measured end-to-end cost and recoverability.
- Write complete members first and publish the manifest last. Verify
  lengths, digests, schema, producer, scope, sequence and relationships
  against trusted independent records. Provide versioned format
  documentation, synthetic samples and a native offline reader that works
  without a collector, its SQLite databases or Python.

### 3. Keep local storage nearly flat

Implement configurable per-volume limits for retained bytes, age,
workspace, free capacity and inodes. Model the 4 TB Pi using measured
input rates and a small bounded synthetic volume. Reserve space for
pending delivery, interruptions and recovery. Explain which limit applies
and what can safely be released. Include SQLite and WAL, journals, durable
queues, archive indexes, receipts, caches and temporary files in accounting.

1. Provide native inspection, dry-run and bounded execution through the
   existing administration surfaces. Show reclaimable bytes, protected
   references, expected workspace, exclusions and progress. Keep deletion
   disabled until an operator explicitly approves a policy.
2. Require fresh authorization, matching local identity, independent
   readback from an approved durable archive and a proven restore path
   before retiring eligible local evidence. A metadata export, upload
   response or delivery receipt alone is insufficient. Preserve evidence
   needed for local replay, holds, shared references, pending and uncertain
   outcomes and all required authorization and deduplication history.
3. Make each transition recoverable and idempotent. Recheck the proof
   immediately before removal. Refuse stale plans, revoked scope, missing
   or changed volumes and corrupted replacements. Hold ambiguous work.
   Apply backpressure before consuming recovery reserves. Continue
   independent eligible work and resume safely when capacity returns.
4. Prefer page reuse and incremental reclamation. Measure retained file
   length, allocated blocks, reusable database pages, space actually freed
   and maintenance writes separately. Avoid routine full database rewrites.

Exercise ten equal retention windows after warm-up. Admit enough distinct
eligible data to exceed the local budget several times. After every drain,
require allocated space and file count to stay within the frozen limits.
Show peak usage and explain all protected growth. Repeat with outages,
revocation, corrupted readback, storage exhaustion and interrupted cleanup.
Verify recovery to the operating range, every archived key and zero new
admissions, debits or deliveries on replay. A test that stays under the
limit by silently dropping work or permanently deferring it fails.

### 4. Reduce write traffic and recover transient editions

Use the [mixed write comparison](RESILIENCE.md#compare-mixed-writes)
and [short-run estimator](RESILIENCE.md#estimate-writes-from-a-short-run).
Use elapsed time for an observed-rate projection and cost per completed
wave for an equal-work estimate. Keep those two results separate.
The following are decimal GB/day for the original controller workload.
The reference figures are [M13 projections](MILESTONE-13.md#what-ran-and-what-was-extrapolated).

| Counter | M13 observed-rate projection | Target | Stretch |
|---|---:|---:|---:|
| Logical writes, `wchar` | 3.88 | 5 | 3 |
| Linux-accounted writes, `write_bytes` | 69.44 | 25 | 10 |

- Run at least three alternating equal-work pairs with the frozen limits.
  Include idle, unchanged sources, monitored operation, pinned SQLite
  readers, the 48-mission workload and mixed studies. Attribute writes
  to SQLite, WAL, files, syncs, publisher, archive and cleanup. Measure
  through drain, checkpoint and shutdown. Report the complete producer
  cost and independent receiver cost alongside the controller comparison.
- Reduce duplicate serialization, small file creation, unchanged updates
  and redundant transactions. Group compatible commits while preserving
  intent, durable acknowledgment and per-job failure isolation. Require
  zero recurring application writes when idle after drain. Account for
  necessary observations and quota updates on unchanged sources.
- Track distinct verified versions delivered per hour and per GB for both
  counters. Record CPU, peak memory, network bytes, queue and descriptor
  peaks, temporary space and p95 submission, detection, sync, publication
  and drain times. Compare durable filesystems where available. Report
  shared device counters separately. Investigate every missed target
  and quantify its residual cost. A missed target stays visible.
- Use the [short changing-source pilots](RESILIENCE.md#measure-portable-delivery-under-a-changing-source)
  at two and six offers per second, with independent and after-publication
  timing. Use `--hour pilot --scoped` for six, repeat with
  `--additional-rate 2` for two, then run both with `--after-publication`.
  Vary availability delays, slow receivers and outages. Reproduce
  missed editions and fix causes within the approved request budgets.
  Preserve original deadlines. Measure the highest passing short-run rate
  for each profile. Require every intended edition, no client misses or
  refusals, both watches current within three polls, full drain and
  request-free replay at every rate reported as passing.
- Repeat the original three overload pairs against the frozen earlier
  delivery route. Require a timely-version gain in each pair and progress
  for every publisher. Separately compare with M13. Explain every missed,
  repeated, early and late edition. Never claim a speedup from skipping
  work, delaying delivery, shifting unmeasured costs or weakening durability.

### 5. Finish the shared engine redesign

Close [the original checklist](../NEXT-STEPS.md#the-work-in-order).
Verify existing implementations before replacing them. Work through rows,
owner posts, video channels, streams, messaging, pages and legacy publisher
behavior. Preserve necessary protocol adapters and compatibility names.
Remove special execution modes where the shared reader and abilities can
express the same behavior.

- Inventory every direct source comparison. The original check matched
  47 lines in 14 files at `eaaab69`. Use typed identities to preserve
  authorization, state ownership, migration and revision checks. Move
  acquisition decisions to registered readers, abilities and policy.
  Keep control, command parsing and research orchestration independent
  of individual sites.
- Require `grep -rnE 'record_source *(==|!=)' native/src` to return no
  matches. Extend automated architecture checks to catch equivalent
  misplaced dispatch. Renaming a field, reversing comparisons, hiding
  a switch in a helper or removing a safety check fails this requirement.
- Demonstrate configuration-only onboarding of a new synthetic site of
  a supported type in every applicable mode. Prove identical effective
  settings, omissions, state transitions and readback on old fixtures.
  Test watch/1 and watch/2 conversion on copies, continued operation
  without migration, active revision pinning, upgrade and rollback.
- Simplify affected C++ and Python components. Follow current formatting,
  ownership and error handling conventions. Keep reader and ability
  changes independently testable. Compare behavior and performance
  before and after each extraction.

### 6. Prepare live qualification without starting it

The [continuous synthetic trial](RESILIENCE.md#continuous-qualification)
has a known workload and injects faults. Keep that trial isolated. Prepare
a separate way to record and verify approved live service activity in 14B.
Reuse native monitoring, receipts and the offline audit. Bind the report
to the package hashes, deployment profile, hardware, approved scope,
observed workload, measurement window and recipient checkpoints.

Rehearse the reporting path in 14A using synthetic services only. Verify
a short, complete rehearsal and reject gaps, joined runs, changed builds,
insufficient load and mismatched recipient evidence. Keep sensitive data
out of diagnostics and committed reports. Record unobservable live
editions as unknown. Preserve the synthetic verifier's existing assertions.
A rehearsal cannot confer a live or physical pass.

### 7. Qualify one candidate revision

Freeze features. Prepare RC1 version metadata before building the final
packages. Use `1.0.0-rc.1` for the native candidate and `1.0.0rc1` for the
corresponding Python distribution. Keep packaging, declared user agent,
new provenance, version reporting and release notes consistent. Retain
historical producer versions and old fixture bytes. Test upgrade from
the existing 0.6.0 development line without changing persisted identities,
wire schema versions, approvals or deduplication behavior.

Use a single clean source revision for all final software checks. Build
each intended package reproducibly and record build options and hashes.
Fix defects and repeat qualification against the final candidate. Keep
the assessment in a separate documentation commit that identifies the
tested revision. Designate only passing artifacts as RC1. Do not rebuild,
relabel evidence or change the tested binary after sign-off.

- Exercise real native services, persistent stores, actual directory and
  synthetic S3-compatible delivery, sealed journals and independent offline
  readback. Verify all 4,688 eligible historical occurrences per mode,
  all required originals, versions, locations, relationships and citations.
  Test each archive policy with sufficient approvals and budgets, then
  account for omissions with tighter limits.
- Run three independent collectors with overlapping evidence alongside
  an unrelated feed. Stop every collector and make its databases unavailable.
  From the destination alone, recover every authorized record and original.
  Test retries, gaps, out-of-order arrival, withdrawals, conflicting owners,
  lost replies, expiry, revocation and restricted originals. Preserve the
  unrelated feed and private material.
- Terminate processes at acquisition, commit, archival, publication,
  receipt and retirement boundaries. Exercise actual isolated space and
  inode exhaustion, read-only storage, database contention and unavailable
  receivers. Test both backup formats, independent restore, replay,
  software relocation, mixed Python/native migration and rollback.
- Require zero lost committed evidence, duplicate logical evidence,
  duplicate admissions or deliveries, unexplained provider charges,
  unauthorized requests or disclosures, permission expansion or movement
  of unrelated state. Require explicit reconciliation of uncertain external outcomes.
- Run the complete [software qualification](PRODUCTION.md#qualification)
  with its predecessor fixtures, native and optional builds, integrations,
  Python regressions, inventory, architecture checks, formatting, static
  analysis, sanitizers and concurrency tests. Use the supported
  `GHIMERA_ENDURANCE_SECONDS` setting for the short engineering run,
  allowing actual restart and recovery. Record its duration. Keep all
  correctness, fault and inventory assertions. Exercise the full x86-64
  guest schedule and native ARM64 checks where available. Verify the
  standard package in an image without Python, and test the native archive
  integration both enabled and absent. Preserve existing test strength.

## Execution and handoff

Work autonomously in the order above. Make incremental, locally verified
commits and keep the working tree clean. Deliver working production paths.
Documentation, trial binaries and mocks cannot replace them. Resolve
in-scope defects. If a genuine external dependency is unavailable, finish
all independent work and record the exact blocked check.

Use the existing short engineering controls and full correctness suites.
Reserve the formal one-hour rate profiles, four-hour comparison,
17-hour constrained run, full deployment-scale turnover tests, 24-hour
physical runs per target, real power cuts, second-host transfer and
selected destination qualification for [14B](COLLECTION-COVERAGE-PLAN.md#qualification-checklist).
Preserve their complete requirements. Do not begin 14B in this goal.

Deliver `docs/MILESTONE-14A.md`, `docs/MILESTONE-14A-RESULTS.json`,
updated operator instructions, working examples and the capability inventory.
Report actual versus projected costs, coverage by mode, target misses,
failure recovery, archive fidelity, software results, runtime dependencies
and remaining blockers. Identify the candidate by commit and package hashes.
Give an explicit engineering verdict. On a pass, include an RC1 manifest,
local release notes and a reproducible 14B live qualification plan covering
target hardware, approved inputs, isolation, monitoring, expected outcomes,
stop conditions, reconciliation and rollback. Use placeholders for private
deployment details. Hand off the exact tested artifacts only after 14A
passes. Keep failed engineering requirements open in 14A. New feature
proposals require separate scope.

Stop at the local candidate. Do not modify the operational Pi, run live
collection, deploy, push, tag, publish a release or declare production
readiness. There is no automatic Milestone 15.
