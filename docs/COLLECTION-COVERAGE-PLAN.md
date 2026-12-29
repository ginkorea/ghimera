# Ghimera collection roadmap

The original collection plan at `d1c2443` covers Milestones 7–14.
[Milestone 14](#milestone-14--qualify-sustained-delivery-on-deployment-hardware)
is the last numbered stage. The [14A engineering assessment](MILESTONE-14A.md)
reports against the [approved goal](MILESTONE-14A-GOAL.md).
[Ghimera 1.0.0 RC1](RELEASE_100_RC1.md) is a GitHub prerelease.
Production approval still requires [14B deployment qualification](#live-qualification-of-ghimera-100-rc1).
The [Milestone 7 implementation goal](MILESTONE-7-GOAL.md) defines the shared acquisition baseline.
The [Milestone 7 results and reader matrix](MILESTONE-7.md) and
[Milestone 8 discovery results](MILESTONE-8.md),
[Milestone 9 application and API assessment](MILESTONE-9.md) and
[Milestone 10 dedicated acquisition results](MILESTONE-10.md) supplement the
[profile guide](PROFILES.md). The sequence below records the original scope.
The [Milestone 11 implementation goal](MILESTONE-11-GOAL.md) carries forward
the archive, document and media priorities and the research capacity and
disclosure checks from Milestone 10. See the [measured results](MILESTONE-11.md)
and [configuration and operating limits](ARTIFACTS.md).
The [Milestone 12 implementation goal](MILESTONE-12-GOAL.md) turns
the remaining resilience and scale checks into an ordered work plan.
See the [four-hour results and daily projections](MILESTONE-12.md) and the
[recovery runbook](RESILIENCE.md). The
[Milestone 13 goal](MILESTONE-13-GOAL.md) covers portable evidence
delivery, write reduction, storage reclamation and qualification.

## Goal

Given one approved site, find and preserve as much distinct, usable evidence
as the source exposes within scope. Keep doing so as the source changes.
Count a usable item only when its content, identity, provenance and required
relationships survive readback. Preserve materially different versions and
the occurrence of a syndicated item at each publisher.

A known fixture can prove completeness against a fixed inventory. On an
open site, report the observed reach, omissions and uncertainty. An empty
queue cannot establish that every item was found.

## Scope of collection

A proposed feature belongs in this roadmap if it helps Ghimera find,
acquire, faithfully extract, preserve, verify, recover or deliver evidence,
or makes that work easier to operate and maintain. For each change, name
the source material at risk, the failure or omission it addresses and how
a test will demonstrate the improvement.

| Source | Ghimera collects and preserves | Downstream tools may produce |
| --- | --- | --- |
| Video or audio | Original media where authorized, source metadata, thumbnails, published captions, transcripts and track timestamps | New transcripts, translations, subtitles, dubbing, highlight reels and summaries |
| Web pages and discussions | Source text in its original language, links, authors, publication times, edits and reply relationships | Translated articles, sentiment scores and editorial rewrites |
| Documents and tables | Original files, extracted text, tables, cell locations, layout and source references | Commentary, forecasts, enriched datasets and new reports |

For example, keep a publisher's Korean video and its supplied Korean
and English caption tracks as distinct linked artifacts. If no captions
exist, record their absence. If a listed track could not be retrieved,
record that failure separately. Ghimera does not translate the video or
generate missing tracks. A downstream consumer can use the evidence IDs,
digests and timestamps to perform that work independently.

Preserve the existing 192 capabilities, including OCR, document extraction,
research planning, synthesis and citations. Keep derived representations
distinguishable from originals. Research can direct acquisition and consume
its results. This roadmap adds no new post-processing services, model tasks
or dependencies for content transformation.

## Milestone 7 starting point

The synthetic harbour landing page led to one article via HTML, one via
RSS and one via the published sitemap. Discovery and replay recovered
three instead of one. A second fixture recovered five distinct articles
across HTML, RSS, Atom, JSON Feed and a sitemap, with a duplicate lead.

[Discovery](../native/src/site_discovery.cpp) produced a disabled
standing profile. In a temporary catalog I attached a bounded profile to
that same site and both profiles passed `profiles check`. Adding research
failed with `profiles.investigate.harbour.robots: cannot be applied by the
research page reader`. Removing the robots field from the temporary copy
isolated the conflict. The generated site requests crawl delay. The
[research compiler](../native/src/profiles.cpp) rejected the entire table.

The [runtime regression](../native/tests/test_sources.cpp) now verifies
that the setting survives compilation and controls actual research pacing.

## One acquisition engine, three independent callers

| Caller | Decides | Owns |
| --- | --- | --- |
| Standing watch | Which sources are due, how to divide time between fresh items and historical gaps | Schedule, versions, revisit times, checkpoints and delivery |
| Bounded mission | Which targets, date windows and backfill goals to pursue before its limits expire | Request and time allowances, private queue, checkpoints and output |
| Research | Which evidence is relevant, what is missing, when to search again and when to conclude | Intent, rounds, model and query budgets, journal, citations and synthesis |

All three should select the same immutable site revision. Extend the existing
[reader and ability registry](../native/src/reader.cpp), [source policy](../native/src/reader_policy.cpp),
[Runner](../native/src/runner.cpp) and [research page adapter](../native/src/runner_pages.cpp).
Keep discovery, URL selection, transport, parsing, optional abilities,
identity, evidence validation and recovery logic common. Use adapters for
caller-specific scheduling and results. Preserve existing storage formats.

Share code by default. Keep queues, approval records, credentials, cursor
positions, receipts and budgets separate. Reuse a saved response only when
access scope, freshness, provenance and the caller's evidence policy agree.
Record reuse as a historical observation. An independent fresh observation
requires revalidation or a new acquisition.

Keep rude mode as the default where the deployment's recorded owner decision
applies. Preserve explicit source exceptions and each caller's independent
authorization. Discovery cannot copy an override, grant access, enable a
trigger or add another host to an approved revision. Keep authentication,
subscription and verification outcomes distinct from technical failures.

## Milestone 7 — Shared acquisition, coverage and maintainability

The [copy-ready goal](MILESTONE-7-GOAL.md) defines the scope and completion
criteria. Prove existing formats across modes before adding more formats.
Keep the first cleanup focused on the code changed by this work.

1. **Make the existing harbour fixtures fail in the right place.** Add the
   unchanged discovery output to a test catalog with all three profiles.
   Verify discovery, compilation, service preflight, execution, interrupted
   recovery and evidence readback. Use a controlled clock to check real
   pacing decisions. Include a negative case where research lacks feed
   or MIME approval and verify refusal before source contact.
2. **Separate reusable site settings from caller policy.** Resolve shared
   reader settings once. Compose restrictive settings with each service's
   policy and enforce the tighter applicable limit. Explain conflicts at
   preflight. Keep the existing research recipe and its approved hosts,
   reader bindings and model limits. Ensure legacy profiles remain valid.
3. **Make discovery a shared operation.** Return reusable source candidates
   and their evidence independently of the CLI's standing profile template.
   Retain the current CLI output by default. Let watches refresh known
   sources, bounded jobs find more applicable material and research request
   new leads within the same approved scope. Support discovery from already
   fetched evidence without another request. A newly discovered source
   outside scope stays a proposal.
4. **Account for every candidate.** Record where it came from, applicable
   reader, admission decision, attempt, outcome, parent evidence and any
   continuation. Distinguish duplicates, unchanged items, deferred work,
   scope restrictions, blocked responses, unsupported formats, extraction
   failures and terminal errors. Expose a redacted report through the CLI
   and API. Bound history while preserving recovery and deduplication keys.
5. **Build a compatibility matrix from the registry.** Exercise every
   existing seed type and applicable ability in each mode. Require a
   direct reader, an approved bounded acquisition path or an explicit
   refusal with a tested reason. Maintain all 192 existing capability IDs.
   Keep [A15's Python integration](../CHALLANGE-HANDOFF.md) available.

### First acceptance demonstration

Use a single site definition and the five-article fixture. In a controlled
exhaustive test, each caller receives the same eligible inputs, sufficient
budget and an objective requiring all five articles. Require five distinct
items per caller, correct parent links, matching source digests for identical
bytes, one logical record per version and traceable source references in the
existing research evidence journal. Validate the independent run IDs and authorizations.

Then make one update, drop an article from the listing, interrupt the job
after a checkpoint, exhaust a budget, and restart. Verify that the watch
delivers the update once, the bounded mission resumes its own remaining work
and research can explain what it could and could not establish. A second
research test should stop early when its narrower question is answered.
The watch must keep its place during both missions.

## Engineering review and cleanup

Run this work alongside coverage development through Milestone 13. Each
refactor should remove a specific source of inconsistency or make a
capability independently testable. Keep formatting, code movement and
behavior changes in separate commits. Preserve public names, wire formats,
configuration digests, checkpoint identities and the Python reference.

### Findings at d1c2443

| Observation | Risk and first change |
| --- | --- |
| The discovered site passes collection validation and fails research compilation. A site is translated and parsed again in [profile_reader.cpp](../native/src/profile_reader.cpp). | Make one component responsible for interpreting site settings. Test the effective policy at execution, including a source denied in only one mode. |
| [runner.cpp](../native/src/runner.cpp) is 3,186 lines and coordinates acquisition, candidate queues, publisher sitemaps and item emission. | Extract discovery and queue handling first. Preserve checkpoint order. Move evidence assembly next, keeping transaction boundaries explicit. Runner should coordinate the work. |
| [control.cpp](../native/src/control.cpp) is 2,562 lines, [main.cpp](../native/src/main.cpp) is 2,144 and [spec.cpp](../native/src/spec.cpp) is 1,673. | Separate command parsing, service construction, capability reporting, admission and scheduling. Share preflight checks with execution. Keep CLI and HTTP handlers thin. |
| 41 lines in 11 native implementation files compare `record_source` to string literals using equality or inequality. | Classify each as compatibility, protocol or misplaced behavior. Put protocol requirements on the reader and legacy name translation at configuration boundaries. Keep dedicated adapters when behavior genuinely differs. Test that adding a normal supported site changes configuration alone. |
| [test_control.py](../native/tests/test_control.py) spans 8,959 lines and 56 top-level test functions. | Split by catalog, admission, recovery, transport and delivery. Share synthetic server and process fixtures. Compare collected test names and assertions before and after each move. Keep the existing CTest entry point. |
| [loop.py](../src/ghimera/loop.py) and [research.py](../src/ghimera/research.py) exceed 2,500 lines each. | Review ownership of planning, acquisition, journaling and recovery. Preserve the supported Python runtime and use shared behavioral fixtures across languages. |
| The configured Python lint and format checks pass for the 402 files checked. The gate excludes native integration scripts. A separate Ruff scan of `native/tests` reported 1,304 findings, including 1,184 long lines and 108 possible loop variable captures. | Investigate closure lifetimes first. Reproduce real failures before correcting them. Review formatting separately, especially literal fixtures whose whitespace is evidence. Include integration scripts in the gate once clean. |

Line counts identify review targets. They do not measure maintainability
or set a maximum file size. Lint findings are review leads, not a defect count.

### Standards and automated checks

1. Set repository conventions for C++20, Python and the Rust tokenizer
   adapter. Pin formatter versions, document the build and test commands
   and enforce formatting on changed code first. Adopt a checked-in C++
   style based on the maintained native source. Separate generated code and
   binary fixtures from handwritten code and document regeneration.
2. Use explicit ownership for subprocesses, database transactions, sockets
   and files. Exercise cancellation and failure at each boundary. Audit
   captured references, lock order, timeouts, partial writes and swallowed
   exceptions. Preserve the original failure category through adapters and
   produce actionable diagnostics without secrets.
3. Remove dead paths only after checking callers, migrations, replay and
   compatibility obligations. Delete redundant wrappers, stale commentary,
   placeholder branches and repeated field translations. Keep comments that
   explain invariants, ordering, failure behavior and trade-offs. Use one
   vocabulary across code, CLI, API and operator documentation.
4. Extend the existing [architecture checks](../scripts/capabilities.py)
   beyond the current three operational modules. Verify dependencies between
   core acquisition, formats, execution profiles and delivery. Prevent new
   source-specific branching in generic orchestration. Test extension
   isolation with one small real reader change using the public registry.
5. Record current compiler warnings. Block newly introduced warnings in
   maintained code, then retire the baseline. Run targeted static analysis,
   ASan and UBSan, isolated concurrency tests and leak checks where supported.
   Include existing Python Ruff and strict mypy checks, Rust formatting and
   lint checks, optional native builds, and synthetic end-to-end suites.
6. Require the same fixture outcomes before and after a pure refactor.
   Compare evidence and state across interruption, upgrade and rollback.
   Benchmark the same inputs and resource limits. A change that gains
   coverage must identify the extra items and their costs. A structural
   cleanup must explain any changed result.

### First independently verifiable changes

- Freeze the current test inventory, policy behavior and performance baseline.
  Add a regression for the generated site rejected by research.
- Consolidate site policy translation and prove that the original site runs
  in all three modes. Validate both recorded defaults and explicit denials.
- Extract the shared discovery code from the trial CLI and add the coverage
  report. Prove that a new candidate never changes an active approval.
- Split the integration tests covering these paths, expand the quality
  checks and verify that the same cases still run.
- Move the next responsibility only when the tests protect it. Continue
  the source-specific branch review and infrastructure audit through each
  later stage.

## Expansion sequence

Within each milestone, prioritize work by the additional usable evidence it
recovers on held-out fixtures. Record proposed changes of scope separately
for review. Keep later milestones out of the current implementation.
When closing a milestone, record each recommended follow-up in the relevant
roadmap stage or implementation goal, with a way to verify completion.

| Stage | Work | Proof of improvement |
| --- | --- | --- |
| 8. Discovery depth and freshness | Add published HTTP link metadata, section and archive inference, nested sitemap coverage, numbered and cursor pagination, safe parameterized links, canonical and language alternatives. Rotate through excess feed and sitemap declarations across rounds. Adapt revisit times to observed change rates. Propose repairs for broken extraction rules and test them against retained samples. | Recover content absent from the home page. Traverse beyond today's eight-feed and eight-sitemap proposal limits without starving fresh items. Stop calendar and pagination loops. Detect a layout change and recover the missing items without widening scope. |
| 9. Dynamic applications and APIs | Prefer complete published feeds and structured responses. Use the existing Chromium engine for incomplete pages. Add bounded scrolling, load-more controls, virtualized lists, permitted frames and open shadow roots. Generalize authorized read-only API pagination, quotas and child records. | Compare extracted IDs against a synthetic application that recycles DOM rows and repeats results. Verify each step's cost, termination and recovery after interruption. |
| 10. Dedicated protocols and evidence | Give research an explicit way to request a finite slice from an approved collector for streams, channels, separate comment endpoints and metered APIs. Enforce both budgets, one admission per request and a verified evidence return. Add reusable protocol families where coverage data supports them. | Research cites stable item versions from a bounded time window. No unrestricted subscription, recursive launch, duplicated quota spend or watch cursor movement. |
| 11. Historical and non-HTML material | Add WARC and CDX ingestion, public bulk exports, spreadsheets, presentations and tables. Collect source audio and video, metadata and existing caption or transcript tracks. Keep heavy integrations optional. | Verify original bytes and observation times, archive provenance, cell or page coordinates, track language and timing. Distinguish missing tracks from failed downloads and historical observations from current ones. |
| 12. Resilience and scale | Verify recovery and rollback of approved changes under sustained load. Run mixed workloads on physical ARM64 and x86-64. Add distributed execution only for measured single-host limits. | Maintain coverage and freshness through redesigns, contention, restarts, storage pressure and delivery outages. Verify restored state and reconcile uncertain external outcomes. |
| 13. Efficient collection and portable delivery | Deliver verifiable evidence outside each installation. Reduce writes, retained space and historical rescans. | Validate deliveries from independent collectors without access to their state. Increase verified versions per GB written while protecting coverage, freshness and recovery. |
| 14. Sustained delivery on deployment hardware | Measure storage and collection limits on actual target systems. Verify cold recovery and receiver interoperability. | Complete the physical endurance and power interruption checks on each target. Require exact evidence and zero duplicate effects at every advertised operating rate. |

### Milestone 12 qualification after historical imports

Carry the following checks into the resilience and scale work. Keep the
[Milestone 11 inventory](../native/tests/fixtures/artifacts/inventory.json)
and all earlier qualification gates as controls.

1. **Recovery under storage pressure.** Exercise the SQLite databases,
   outbox, staged downloads, raw store and private content directory on a
   quota-limited filesystem. Force ENOSPC before and after each sync,
   checkpoint, publication, receipt and acknowledgment. Restore a consistent
   backup with pending and completed work, then roll back an upgrade.
   Compare every digest, cited version, grant, quota debit and delivery key
   against an uninterrupted control. Require no unexpected retry or loss.
   Move the private content store to a second host and verify sealed
   citations offline. Test stale backups against later revocations and
   external receipts. Hold uncertain outcomes until reconciled.
2. **Retention and capacity.** Run at least three cycles of 20 admitted
   studies plus overflow using one research worker. Race direct admissions
   against pending returns. Reclaim only inactive, verified state and
   unreferenced partial files. Verify that a full queue spends no additional
   units, accepted work drains, earlier keys cannot re-execute, and every
   retained reference still verifies offline. Report queue depth, oldest
   wait, disk use and time to completion per cycle. Reuse the same 20
   retained-job slots across cycles. For the unchanged metered fixture
   require 40 private records, 21 watch versions and 80 units per cycle.
   Retry old keys after cleanup and verify no new acquisition or delivery.
3. **Freshness and hardware.** Reproduce the blocked-host and 4,000-row
   tests, then sustain mixed collection for at least 24 hours on physical
   ARM64 and x86-64 hosts including a constrained board. Test independent
   and shared origins with long responses and expired validators. Require
   the independent scheduled watch to deliver before releasing the blocked
   origin and all eligible edits within three polls without violating
   per-host limits. Report CPU, memory, write traffic, retained bytes,
   open files and p95 lag by mode. Exercise approved configuration changes,
   rollback, worker failures and delivery outages during the run. Verify
   pinned jobs, bounded backlog and eventual delivery after recovery.
   Consider distributed work only if the
   measured single-host ceiling misses the approved workload.
4. **Large collections and format boundaries.** Measure repeated scanning
   of large approved indexes, gzip exports and manifests. Test cross-file
   revisit ordering, multiple releases, reused byte ranges and rolling
   caption corrections. Before expanding a format, freeze a new independent
   inventory, compare request and storage costs and verify every original,
   locator and parent through restart. Require explicit refusals for
   unsupported encodings, encrypted media and unavailable members.
   Compare restart costs with an uninterrupted scan. Reduce measured
   repeat work with version-bound checkpoints. Verify changed indexes,
   releases and validators invalidate incompatible progress.
5. **Disclosure and replay.** Exercise separate store and journal recipients
   through policy revocation, restoration and relocation of pinned files.
   Require zero hidden bytes outside approved stores. Any future excerpt-only
   route must pass the restricted-sheet test with no original or hidden
   text at the recipient, including logs, caches and replay files. Until
   then keep the full-container refusal.

Record the revision, hardware, resources, actual elapsed time, fault
boundaries, omissions and pass or failure for every qualification run.
Separate short runs and emulation from physical endurance results.
Write a local readiness assessment for each tested deployment class
with explicit blockers for unverified requirements.

### Milestone 13 — Collect efficiently and deliver portable evidence

The [assessment](MILESTONE-13.md) and [measurements](MILESTONE-13-RESULTS.json)
record the completed checks and estimates from the interrupted runs.
The [Milestone 13 goal](MILESTONE-13-GOAL.md) makes verified delivery
outside the collector part of the efficiency measurement. Keep the
three execution modes independent. Give each installation a distinct
producer identity so multiple installations can share a destination.

```text
Pi A   standing watches  ─┐
Pi B   bounded missions  ─┼─► verified, portable batches ─┐
Pi C   research evidence ─┘                               ├─► central platform
Independent external feeds ───────────────────────────────┘
```

The labels illustrate one deployment. Each Pi can run all three modes.
Ghimera owns collection, preservation, delivery and recovery through
the agreed handoff. The receiving platform owns ingestion, its database,
joins with other feeds and further enrichment. A complete delivery must
stand on its own when the Pi is offline. Local SQLite continues to support
scheduling, checkpoints, approvals, deduplication and reliable delivery.

The existing deployment sets the minimum for compatibility. Start with
[an upgrade trial](MILESTONE-13-GOAL.md#preserve-existing-collection-and-delivery)
that preserves mixed Python and native watches, their separate state,
parallel collection and pending deliveries. Then replace the external
shipping script with [native background delivery](MILESTONE-13-GOAL.md#provide-native-background-delivery).
Keep the local spool bounded so collection can continue during an outage.
Prove that a [clean installation without Python](MILESTONE-13-GOAL.md#prove-operation-without-python)
can operate all three modes, deliver, verify and recover. Keep existing
Python interfaces and optional integrations available.

| Priority | Implementation | Evidence required |
| --- | --- | --- |
| 1. Establish the handoff | Reuse [external-item/2](EXTERNAL-ITEM-2.md), deterministic gzip JSON Lines, media bindings and existing delivery contracts. Publish a versioned completion manifest for portable deliveries. | An independent reader can verify permitted originals, versions, occurrences, relationships and citations using the published material alone. [Three producers](MILESTONE-13-GOAL.md#verify-a-shared-destination) retain distinct observations through retries and out-of-order arrival. |
| 2. Reduce writes | Measure SQLite log and database writes, file syncs and checkpoint costs. Batch compatible state changes and avoid rewriting unchanged data. | Fewer bytes per distinct verified item on durable storage at equal work. Repeat process kills, full-volume tests and lost acknowledgments before accepting any change. |
| 3. Reduce retained bytes | Compare lossless compression of sealed research journals and results first. Measure active journal blocks, shared immutable data and internal encodings separately. | Identical evidence and offline replay after migration, corruption checks, restore and rollback. Count CPU, storage blocks, overhead and maintenance writes. |
| 4. Reclaim safely | Preview and bound archival, pruning and compaction. Verify acknowledged copies before retiring eligible local payloads. | No lost shared original, repeated delivery, charge or admission after interruption. Full database rebuilds must justify their extra writes and space. |
| 5. Increase useful collection | Avoid historical rescans, protect fresh work and measure sustained rates with a slow or unavailable receiver. | Recover all eligible evidence under sufficient limits. Deliver more distinct versions by the same deadline under overload at equal budgets. Report lag, backlog drain time and every omission by source and mode. |
| 6. Qualify installations | Carry forward hardware, relocation, recovery and long-term storage checks from [Milestone 12](MILESTONE-12.md). | Four-hour engineering comparisons with explicit projections. Separate physical 24-hour, power interruption and second-host checks before deployment sign-off. |

Track **distinct verified source versions delivered per GB written** and
per hour. Count publisher occurrences, producer observations and shared
bytes separately. Replaying a batch cannot improve the score. A
smaller queue achieved by delaying delivery, dropping work or moving
writes to an unmeasured process is a failed optimization.

The [measurement plan](MILESTONE-13-GOAL.md#measurement-and-targets)
distinguishes controller writes, Linux storage accounting and retained
bytes. The [qualification requirements](MILESTONE-13-GOAL.md#qualification-and-handoff)
retain every open physical gate. No central database design, distributed
scheduler or downstream processing is part of this milestone.

### Milestone 14 — Qualify sustained delivery on deployment hardware

Start with the [Milestone 13 measurements](MILESTONE-13-RESULTS.json)
and [assessment](MILESTONE-13.md). Keep each collector independently
deployable. The central platform owns ingestion, joins and enrichment.
Use disposable installations, synthetic fixtures and an independent
recipient for the 14A software measurements. Use short, paired runs
and explicit projections for development. The separately authorized
Pi installation check is outside that dataset. Reserve sustained
deployment qualification for 14B.

#### How to finish the modernization

Finish Milestone 14 in two parts. Use the checks below for both decisions.
Keep new source families, downstream processing and central database design
outside this work. After the feature freeze, limit changes to fixing
demonstrated failures against the agreed requirements.

**14A — Finish the software.** Follow the [engineering goal](MILESTONE-14A-GOAL.md).
Use short comparisons and label projections.

1. Implement [compressed storage and verified local deletion](#keep-local-storage-nearly-flat)
   across watches and both mission types. The [Parquet trial](#choose-the-record-format)
   measures file creation only. Prove bounded local space over ten retention
   windows and measure total writes through delivery and cleanup.
2. Address repeated SQLite and file writes and missed editions under load.
   Verify the write targets and determine the highest rate that passes
   the completeness and freshness checks for each workload.
3. Close the [original redesign checklist](../NEXT-STEPS.md#the-work-in-order).
   At `eaaab69` the `record_source` check still matched 47 lines in
   14 files. Some compare identities for authorization or migration.
   Preserve those checks with typed identities. Move source selection
   into registered readers and policies. Recheck the original criterion
   and add a supported site by configuration alone across all applicable
   modes. Test old recipes, state migration and rollback.
4. Freeze one candidate revision. Pass the complete software qualification
   on that revision, including the three-producer offline audit. Verify
   all 192 capabilities and the Python-free standard installation.
   Report [A15](../CHALLANGE-HANDOFF.md#what-remains-open) separately.
   Its existing Python recovery path remains supported. Full native parity
   remains open while that dependency exists.

**14B — Qualify RC1 live.** After 14A passes, designate the tested
packages Ghimera 1.0.0 RC1 locally. Run the approved live workload on
the selected hardware, with the controlled checks below. Record a verdict
for each hardware and destination combination. Keep unavailable
combinations unqualified.

Close the modernization when the software and all intended deployment
targets pass. Record the supported rates, resource limits, recovery
procedure and remaining compatibility dependencies with the exact
packages tested. Release and production cutover each require explicit
approval. Further enhancements belong in maintenance or a newly agreed
scope. There is no automatic follow-on milestone.

#### Live qualification of Ghimera 1.0.0 RC1

Follow the [14B trial procedure](MILESTONE-14B.md).
Use the [14A package hashes and build manifest](MILESTONE-14A-RC1.json).
Review the [measurements and limits](MILESTONE-14A.md) before setting the
target's approved workload and retention policy.
Keep the [article nickname regression](MILESTONE-14A.md#board-extraction-finding)
open until the corrected candidate delivers the original thread, opener
and reply once, preserves the original bytes, and accounts for earlier
refusals under the same approval.
Check [Unicode link boundaries](MILESTONE-14A.md#link-validation-finding)
against the intended receiver. Preserve each valid link and original.
Require a confirmed disposition for every previously rejected batch.
The live trial itself qualifies the candidate. Count its measured runtime
toward the physical endurance requirement when the target, load, monitoring
and final audit meet the checklist. Use one continuous qualifying window
per target. Validate the live record separately from the synthetic
workload log. Report missing coverage and keep unmet checks open.

- Before starting, agree the hosts, authorized live sources, operating
  limits, destination, retention policy and rollback plan. Use a separate
  installation, producer identity, state and recipient namespace. Avoid
  double collection, double billing and duplicate downstream imports.
  Leave the established installation and its delivery routes unchanged.
- Start with a bounded subset, verify the first delivery independently,
  then exercise the intended mix of watches, bounded missions and research.
  Measure freshness, backlog, disk and inode use, writes, extraction
  failures, service restarts and verified deliveries at the intended load.
  Reconcile live results against available publisher inventories and
  receiver records. Report unknown coverage explicitly.
- Pause affected work on a permission mismatch, evidence discrepancy,
  conflicting receipt, unexpected charge or breached recovery reserve.
  Preserve the ledger, reconcile pending work and demonstrate rollback.
  Use isolated disposable copies for power loss, disk exhaustion and
  destructive fault injection. Keep exact-inventory and repeatable
  performance comparisons on controlled fixtures.
- Require the final offline audit and a documented decision for each
  target. If RC1 needs a code change, prepare RC2, rerun affected software
  checks and qualify the updated build. Never combine hours from different
  builds. Stable 1.0.0 publication and production cutover remain separate
  explicit decisions after 14B.

#### Qualification checklist

| Priority | Work | Verification required |
| --- | --- | --- |
| 1. Close the physical gates | Exercise a physical x86-64 server, ARM64 server and 8 GB Pi 5 with separate ext4 system and data volumes. Test each intended storage medium, cooling arrangement, transport and optional library set. | Run the packaged systemd services for at least 86,400 continuous seconds per target at deployment load. Record power, temperatures, throttling, free space, inodes, memory, CPU, device and process counters. Verify startup, drain, automatic restart, every eligible original and relation, one delivery per identity and a complete final offline audit. No simulated result satisfies this gate. |
| 2. Close recovery and upgrade gaps | On disposable hardware interrupt power at writes, checkpoints, provider debits, manifest publication, receipts, conversion and cleanup. Move a fenced collector to a separate host. Exercise the last supported mixed installation and its rollback. | Restore from both backup formats. Recheck the receiver and every key, approval, cursor, debit, seal and citation. Reject a stale, missing, rolled-back or copied witness and every conflicting owner. Reconcile uncertain outcomes before retry. Require zero duplicate admissions, logical deliveries, unauthorized disclosures and unexplained charges. |
| 3. Reduce remaining write costs | Compare Btrfs and ext4 on equivalent physical storage at equal completed work. Attribute SQLite commits, directory syncs, durable file creation, backup, restore and publication separately. Test coalescing only where every acknowledged effect remains durable. | Repeat three alternating equal-work pairs, including a pinned reader, monitoring, 48 bounded missions and mixed studies. For formal qualification, run the uninterrupted four-hour comparison with identical inventories. Report through-exit producer and independent receiver costs and versions per GB. Recheck 5/25 GB per projected day and 3/10 stretch for logical/Linux counters. Explain any miss. Report p95 submit, drain, publication and sync latency. Fail any change that loses work, weakens sync, delays handoff or worsens the frozen freshness bound. |
| 4. Qualify changing sources at the boundary | Vary the delay between notification and availability of the original. Use versioned requests when the source provides them. Bound any approved recheck by the original deadline, host cap and remaining budget. Repeat with slow and offline recipients. | Repeat the independent and after-publication one-hour profiles, including 2 and 6 offers/s, then bracket the sustained limit on each device. Count early, current, late, repeated, refused and missed editions separately. At any advertised rate require every expected version, zero misses or refusals, both watches current within three polls, complete drain and zero new activity on replay. |
| 5. Establish long-term capacity | Complete the 17-hour constrained run with all nine fault cycles and a final audit. Repeat seeded turnover, segmented imports, private mission health checks and maintenance on deployment media with bounded working space. Price any additional codec, layout, checkpoint or pinned range index against the existing reader. | At 7,200 and 72,000 studies and 2,048, 20,480 and 72,000 missions compare actual file allocation with forecasts. Check every archived key after repeated interrupted maintenance. For 12,000 and 120,000 rows require byte-exact recovery, verified fallbacks on changed validators and no starvation. Demonstrate a repeatable reduction in total writes or retrieval cost before changing defaults. |
| 6. Verify interoperability | Test each selected directory or S3-compatible destination under its actual conditional-create, access, quota, object-size and readback constraints. Use the published schemas and consumer-side sequence anchors. | Three independently provisioned systems send overlapping synthetic originals. A fresh reader offline from the collectors must verify every authorized version, occurrence, relationship and citation through retries, gaps, conflicting bytes, explicit withdrawals and out-of-order arrivals. Preserve an unrelated feed. Reject unsupported schemas, swapped recipients and unauthorized original access. |

Preserve all 192 capabilities. On one pinned build require a complete
[software qualification](PRODUCTION.md#qualification), including native, optional,
Python, sanitizer, concurrency, recovery, pressure and negative checks.
Verify the full x86-64 guest schedule and replay each archived admission
with zero new debits or deliveries. Require exhaustive recovery of 4,688
eligible occurrences per mode, all source coordinates and cited originals.
Repeat the three overloaded pairs. Record per-publisher counts, deadline
misses and p95 lag, and require a timely-version gain in every pair with
no starved watch. Treat an unavailable hardware target or unqualified
destination as open. Keep scheduling local unless a measured, approved
load exceeds one optimized host.

#### Keep local storage nearly flat

The collector needs a bounded working set for all three execution modes.
The [M13 snapshots](MILESTONE-13-RESULTS.json) under
`early_stop.runs.aft.resources.storage` show allocated file space growing
from 176,128 to 122,744,832 bytes in about two hours. This works out to
**1.47 GB/day** at the same rate with no further cleanup. The **69.44 GB/day**
[controller write estimate](MILESTONE-13.md#what-ran-and-what-was-extrapolated)
measures repeated storage traffic. Deleting a file releases eligible
space without undoing those writes.

For a 4 TB collector, size recent history from the actual incoming byte
rate. For example, 30 days at the synthetic rate would add about 44 GB.
Treat the remaining usable capacity as headroom for large acquisitions,
delivery outages and recovery. Make the retention window, byte limit,
minimum free space and inode reserve configurable per volume. Apply the
first limit reached. Keep automatic deletion opt-in.

1. **Write less from the start.** Compress eligible records before their
   first durable write. Group small records in bounded, independently
   readable segments. Seal each segment once. Avoid recompressing media
   with no measured savings or rewriting an entire archive for new data.
   Batch compatible commits without delaying delivery or weakening
   synchronization. Skip unchanged updates. Reuse SQLite pages before
   any rewrite.
2. **Verify the replacement.** For a local format change, verify byte-exact
   reconstruction and switch the index atomically before retiring loose
   copies. For removal from the collector, require a durable, separately
   approved archive with verified readback and a tested restore path.
   A metadata delivery cannot replace an original. Keep private recovery
   material within its approved boundary. The existing
   [projection cleanup](PUBLICATION.md#reclaim-only-reproducible-projections)
   covers only reproducible copies.
3. **Retire eligible copies in bounded batches.** Preview bytes, affected
   references and blockers. Recheck approval, archive and local identity
   before removal. Preserve pending, uncertain, shared or held evidence,
   current authority, cursors, debits and exact replay identities. Account
   for long-lived indexes and receipt history in the same limit. Where a
   required lookup or archive is unavailable, defer affected work before
   consuming the recovery reserve. Resume after verification.

Test with a small synthetic volume and ten equal retention windows at
fixed demand. After warm-up, require total allocated space and file count
after each drain to stay within the configured bounds, including SQLite,
WAL, archives, spool, indexes and scratch. Deliver enough unique input
to exceed the local budget several times. Simulate a destination outage,
corrupt readback, revoked approval and termination during each transition.
Recover every eligible version, relationship and citation, replay all
keys without duplicate effects and return to the prior operating range
after drain. Report protected growth separately. Count all writes through
cleanup and shutdown against the existing daily targets at equal work.
Measure a quiet interval separately. With no work due, require zero
recurring application writes after startup and drain. With an unchanged
source, account for each necessary scheduling, observation or quota
update and verify that it creates no redundant payload.

#### Choose the record format

Use **Parquet with Zstandard** for the first structured archive candidate.
Keep SQLite for live transactions, queues, permissions and checkpoints.
Retain the [version 1 handoff](PORTABLE-EVIDENCE.md). Preserve original
responses, documents and media as byte-exact objects. Reference each by
digest within its approved scope, even when several records share it.

The [native trial](RESILIENCE.md#compare-completed-record-formats) used
the same 4,000 synthetic mission records in each layout. These are medians
of three short runs on the ARM64 laptop with Btrfs `compress=zstd:1`.
Each run started with 8,405,349 bytes of expanded item rows. The comparison
used gzip level 6, Zstandard level 3 and Arrow C++ 25.0.1 with one row
group per Parquet file, statistics enabled and dictionary encoding off.

| Rows per file, maximum | Files | gzip JSONL bytes | Zstandard JSONL bytes | Parquet Zstandard bytes | Parquet allocated bytes | Parquet Linux write bytes |
|---:|---:|---:|---:|---:|---:|---:|
| 64 | 63 | 436,775 | 382,172 | 1,400,106 | 1,544,192 | 10,244,096 |
| 512 | 8 | 376,326 | 316,889 | 384,028 | 389,120 | 1,568,768 |
| 1,000 | 4 | 371,363 | 317,078 | 312,649 | 327,680 | 933,888 |
| 2,000 | 2 | 369,145 | 321,322 | 300,771 | 307,200 | 618,496 |
| 4,000 | 1 | 367,954 | 323,233 | 266,583 | 270,336 | 434,176 |

At one file, gzip allocated 368,640 bytes and incurred 532,480 bytes of
Linux writes. Parquet reduced those figures by 26.7% and 18.5%. Batching
alone cut the Parquet write charge by 95.8% from 63 files to one. The
same change cut gzip charges from 9,146,368 to 532,480 bytes. These
figures isolate final file creation. The running collector already
batches records. Its separate median write charge during this import
with concurrent work was 82,587,648 bytes. Do not apply the file savings
to the entire service or to a Pi. The repeated structure of one dataset
also makes a poor forecast for other sources.

Before choosing defaults, verify the following on equivalent work.

- Keep each sealed file within one producer, destination, schema and
  approved disclosure scope. Bound rows, bytes, elapsed time and memory.
  Keep small deliveries prompt. Compare compact Zstandard JSON Lines for
  small batches and measure both direct writing and recipient-side packing.
  Include temporary files and any second copy in total write costs.
- Publish a versioned manifest last. Require an explicit schema and
  exact reconstruction of missing fields, nulls, numbers, identifiers,
  coordinates, relations, versions and provenance. Reject changed or
  incomplete files. Preserve original handoff bytes wherever a receipt
  commits to them. An archive must restore the complete approved evidence
  before it can replace a local copy.
- Use all three modes and three producers. Test short feeds, changing
  articles, nested records, sealed studies and large originals. On each
  target measure allocated space, total writes, CPU, peak memory and
  lookup cost per verified version. Require byte-exact offline recovery,
  unchanged delivery deadlines and no new mandatory runtime dependencies.

## How to measure the limit

- **Completeness.** Divide unique usable expected items recovered by all
  eligible expected items in a frozen fixture. Track discovery, acquisition,
  extraction, verified storage and delivery separately. Report false positives,
  missing fields, lost relationships and duplicate versions alongside recall.
- **Freshness and history.** Measure median and 95th percentile detection
  lag, oldest unfinished work, missed edits and archive gaps by source.
- **Operational cost.** Compare useful items per request, transferred byte,
  CPU-hour and storage unit. Report memory, queue depth and retry amplification.
  Compare at equal budgets, then raise budgets to distinguish scheduling
  limits from reader defects.
- **Uncertainty.** For sources without a complete inventory, compare
  independent listings, feeds, exports and archive windows. Report additional
  unique items per route and the last successful checkpoint. Keep estimated
  coverage distinct from measured recall.
- **Regression gates.** Freeze expected fixtures before development. Include
  unseen layouts, languages, incomplete responses and hostile input. Require
  no unexplained losses in existing capabilities, no permission expansion,
  no duplicate admissions or deliveries on recovery, and explicit accounting
  for every known omission. Run native, optional library, integration and
  Python regression suites before accepting a milestone.

Use synthetic fixtures for all 14A software measurements, controlled
regression and fault tests. The separately approved Pi replacement is
an installation check. Its ordinary collection history cannot be used to
backfill an [approved 14B window](#live-qualification-of-ghimera-100-rc1).
Report verified deployment results separately from exact recall on fixed
fixtures. Neither establishes universal coverage.
