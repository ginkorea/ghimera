/goal Milestone 12 — Prove collection resilience, sustained freshness and single-host scale

Implement Milestone 12 of Ghimera's approved modernization roadmap.
Read [NEXT-STEPS.md](../NEXT-STEPS.md), the [collection roadmap](COLLECTION-COVERAGE-PLAN.md),
the [Milestone 11 assessment](MILESTONE-11.md), the [artifact guide](ARTIFACTS.md),
the [delegation guide](DELEGATION.md), [operations](OPERATIONS.md),
[production procedures](PRODUCTION.md) and this entire goal before changing code.
Treat this document as part of the instruction.

## Outcome

Keep acquiring distinct, usable source evidence while storage fills,
providers stall, jobs compete, delivery fails and operators change or
restore the service. Prove that the same evidence, authorizations and
recovery decisions survive restart, maintenance and upgrade. Establish
measured operating limits for each tested deployment class.

Use the shared native C++ engine for standing watches, bounded collection
missions and autonomous research. Preserve each mode's independent state,
approvals, limits, scheduling and delivery.

## Implementation order

### 1. Freeze the controls and start endurance testing

Preserve a Milestone 11 build from `28e498a` for paired comparisons.
Review the existing qualification, backup, maintenance, scheduling and
recovery paths. Extend `scripts/qualify.sh`, `scripts/check-storage-pressure.sh`,
`scripts/endurance.py` and the artifact and delegation benchmarks where useful.
Reuse the [artifact inventory](../native/tests/fixtures/artifacts/inventory.json)
and all earlier regression fixtures.

Before changing behavior, commit independent expected inventories for the
new fixtures. Freeze eligible originals, versions, observations, relationships,
source locations, authorization revisions, charges, deliveries, permitted
retries, fault points, freshness targets and resource ceilings. Keep
held-out variations for final verification. Measure both equal-budget and
sufficient-budget runs.

Start long-running checks alongside independent work. Record the precise
binary and settings for each run. Qualify the final candidate for the full
duration on each available target. Restart affected qualification after
material changes. Report unavailable hardware and incomplete runs explicitly.

### 2. Prove recovery from one complete failure sequence

Begin with a changing watch, a 4,000-row import, a pinned multi-range
original and an approved research return. Establish an uninterrupted
control. Interrupt a write on an isolated, capacity-limited filesystem,
restart, restore a verified backup into an independent installation,
reconcile delivery and verify the sealed citation with providers offline.
Compare identities, grants, charges, bytes, cursors and receipts to the
control before expanding the fault matrix.

Exercise real ENOSPC on isolated storage. Never exhaust the host or touch
operator data. Distinguish filesystem exhaustion, quota failures, file-size
limits and injected errors. Exercise the database and journal, checkpoints,
outbox, raw evidence, private content store, partial downloads, temporary
files and backups. Interrupt before and after writes, syncs, commits,
publication, provider debits, evidence return, delivery and acknowledgment.
Use actual process termination as well as deterministic fault injection.

Implement safe pressure handling, bounded retries, actionable diagnostics
and recovery at verified boundaries. Preserve the last good original and
backup. Use an independent receiver ledger to distinguish an unsent request
from a successful delivery whose acknowledgment was lost. Reconcile uncertain
outcomes before retrying. Test both idempotent receivers and destinations
without a way to confirm the outcome. Leave the latter held for explicit
operator resolution.

### 3. Make backup, restoration and maintenance safe across stores

Cover all state needed to reconstruct a consistent recovery point, including
external original files, partial transfers, retained journals, approvals,
trigger history, deduplication identities, provider quotas and receipts.
Verify a backup before allowing restoration. Refuse corrupt, incomplete,
substituted or incompatible snapshots without disturbing the current state.

Restore on a second host with a relocated private store. Verify every
retained reference and citation offline. Exercise a backup predating a
revocation, accepted delivery or provider debit. Require current authority
and reconcile later external effects before resuming. Fail closed if
freshness of authority or external outcomes cannot be established.

Test Milestone 11 → 12 → 11 with existing catalogs, evidence and pending
work. Verify compatible rollback or restore the matching verified snapshot
when older software cannot read newer state. Preserve subsequent receipts
and revocations across rollback.

Provide operator-visible storage accounting and a dry run identifying what
would be retained, archived or reclaimed and why. Keep destructive cleanup
disabled by default. Protect active jobs, pending handoffs, cited originals,
shared blobs, unresolved outcomes and replay identities. Interrupt cleanup
and repeat it safely. Verify that removing one reference never deletes
bytes still required by another.

### 4. Bound queues and preserve independent execution

Run at least three complete 20-study bursts with one research worker and
the same 20 retained-job slots. Use a fresh set of approved keys per cycle.
Attempt admission 21 while full. Require refusal before any new acquisition
or provider charge. For the unchanged metered fixture verify exactly 80
units, 40 private records and 21 watch versions per cycle. Account separately
for any explicitly injected retry or additional race workload.

Drain through research completion, reclaim eligible inactive state, restart
and resubmit previous keys. Require no repeated study, acquisition, debit
or delivery. Retain enough durable identity and audit history to prove it.
Race direct submissions with pending delegated returns. Cover cancellation,
pause, drain, expiry, revocation and a held handoff. Resolve capacity races
without losing accepted evidence or charging for a second acquisition.

Expose occupied and available capacity, retained completions, pending
returns, oldest wait, deferral reason and safe recovery actions via the
existing CLI and API. Measure queue depth, time to first service, completion
and drain, disk growth and resource use per cycle. Explain how to size
retention separately from worker concurrency.

### 5. Protect freshness and reduce repeat work

Repeat the blocked-origin test with independent and shared origins.
With parallel standing collection enabled, require the scheduled independent
watch to deliver before releasing the blocked archive. Keep shared-origin
requests within pacing and concurrency limits. Recover each eligible edit
within three scheduled polls. Record elapsed delay as well as poll count.
Report any period when a source was inaccessible. Preserve validators,
live cursors and current versions through all historical work.

Scale the 4,000-row test, WARC, CDX and CDXJ indexes, gzip exports,
partitioned releases, manifests and segmented files. Measure repeated
scanning and retransmission. Implement bounded, version-aware recovery
where measurements show avoidable work. Exercise cross-file and out-of-order
revisits, changed indexes, reordered or replaced releases, ignored ranges,
expired validators, reused byte ranges and rolling caption corrections.
Never splice versions or infer withdrawal from a partial scan. Record
unsupported inputs and unresolved dependencies explicitly.

### 6. Enforce disclosure and offline verification

Exercise independent grants for storage, delivery and research before and
after revocation, restoration, relocation and rollback. Use a permitted
cell in a workbook containing unrelated restricted material. Keep the
full-container refusal whenever any required recipient lacks permission.
Do not add an excerpt-only route in this milestone.

Inspect model inputs, destination files, temporary storage, caches,
diagnostics, logs and replay artifacts for unauthorized content, credentials
or signed URLs. Require zero unauthorized disclosure and zero network
requests on offline replay. Verify exact versions, parent links, locations,
timing, original hashes and delivery proofs. Detect missing or substituted
bytes even when file lengths agree.

### 7. Qualify sustained mixed collection on physical Linux targets

Run at least **24 continuous hours per available physical target** covering
x86-64 Linux, ARM64 Linux and a constrained ARM64 board such as a Raspberry Pi.
Include scheduled live edits, independent backfills, approved triggers,
manual missions, research, workers and delivery. Exercise approved live
configuration and resource changes, rollback, worker failure, dependency
timeouts, database contention, storage pressure, receiver outages, graceful
shutdown and unexpected restart. Keep active jobs pinned to their reviewed
revisions and limits. Refuse invalid or wider permissions.

Measure startup, idle and sustained operation separately. Report median
and p95 latency, throughput, freshness, CPU, peak and steady memory, open
descriptors, temporary and retained bytes, logical and physical write
traffic where available, retry amplification, queue growth and drain time.
Separate retained evidence growth from operational overhead. Verify bounded
backlogs, fair progress for every eligible workload and recovery after each
fault. Compare against the archived baseline on equivalent hardware and
storage. Investigate and resolve or explicitly justify material regressions.

Record actual elapsed time and hardware identity. Short tests, emulation
and constrained server profiles are useful supplemental evidence. Only
a complete physical run counts toward that target's endurance gate.
If a target is unavailable, prepare a repeatable qualification command,
continue all independent work and mark that target unverified.

Measure the sustainable single-host ceiling first. Keep execution local
unless a reproducible approved workload misses its targets after measured
single-host improvements and the evidence justifies distributed execution.
Record the bottleneck and decision in the assessment. Avoid speculative
infrastructure.

## Acceptance and handoff

- Require 100% recovery of eligible originals, versions, occurrences,
  relationships and exact locations in exhaustive synthetic fixtures with
  sufficient approvals and budgets. Explain every omission under constrained
  budgets. Count overlapping sources separately from unique evidence.
- Require zero lost committed evidence, duplicate logical records, duplicate
  admissions or deliveries, unexplained charges, unauthorized requests,
  permission expansion or unintended movement of independent watch state.
  Demonstrate safe holds for genuinely uncertain external outcomes.
- Exercise production adapters, native services, real Chromium where
  applicable, persistent databases, delivery readback and sealed research
  journals. Synthetic fixtures may simulate external systems and failures.
  Keep production paths functional and independently deployable.
- Preserve all 192 existing capabilities, Python functionality, public
  interfaces, saved state and the existing A15 integration. Keep rude mode
  as the default under recorded owner decisions. Respect explicit exceptions.
  Keep automated triggers and delegation disabled by default.
- Run lightweight and optional native suites, integration and compatibility
  tests, Python regressions, inventory, formatting, lint, static analysis,
  sanitizers and concurrency checks. Record every skipped or blocked check.
  Provide repeatable commands, machine-readable results and a local report
  identifying the exact revision, builds, configuration, fixtures and hardware.
- Keep changes focused on acquisition, preservation, verification, recovery
  and delivery. Preserve existing extraction, OCR, research and synthesis.
  Add no downstream translation, transcription, summarization, transcoding
  or media production. Simplify touched components where beneficial.
- Work autonomously through implementation, testing, optimization and
  documentation. Use synthetic fixtures exclusively. Make incremental,
  independently verifiable local commits. Do not weaken tests, replace
  working functionality with scaffolding or substitute plans for results.
  Continue until acceptance passes or a genuine external dependency blocks
  further progress on a specific requirement.
- Finish with a clean working tree and a Milestone 12 engineering assessment
  covering collection completeness by mode, fault recovery, evidence and disclosure,
  retention, scheduling, resource use, performance, endurance, hardware,
  unresolved risks and separate production and release readiness decisions.
  Record every recommendation in the roadmap or next goal with a concrete
  verification criterion.
- Do not push, tag, publish a release or deploy to production without explicit
  authorization.
