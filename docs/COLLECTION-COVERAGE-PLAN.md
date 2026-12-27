# Ghimera collection roadmap

Approved direction for Milestones 7–12, based on revision `d1c2443`.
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
[recovery runbook](RESILIENCE.md). Milestone 13 below is a proposal.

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

Run this work alongside coverage development across Milestones 7–12. Each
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
| 13. Installation qualification and efficiency (proposed) | Prove deployment, relocation and storage lifecycle on target hardware. Reduce repeated reads and receipt writes while preserving proof. | Pass the physical, verification, retention and performance checks below with every outstanding hold accounted for. |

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

### Milestone 13 — Qualify installations and reduce repeated work

Proposed priorities from the [Milestone 12 assessment](MILESTONE-12.md).
Keep unfinished Milestone 12 checks open until the original gate passes.
Preserve the [frozen inputs](MILESTONE-12-BASELINE.md), all 192 capabilities
and all three independent callers. Continue to use synthetic sources only.

1. **Close the hardware gates first.** Run the [physical workload](RESILIENCE.md#continuous-qualification)
   for at least 86,400 continuous seconds on each intended physical x86-64,
   server ARM64 and Raspberry Pi Linux target. Record the actual package,
   installation, worker selection, medium, power, cooling and cgroup limits.
   Require a complete final audit, at most three polls per eligible edit,
   no unexplained loss or duplicate, and the frozen queue, descriptor and
   memory limits. Repeat with the installed systemd unit on a disposable
   host, including boot, drain and automatic recovery. Interrupt power at
   write, checkpoint, publication, provider and receipt boundaries on
   expendable test storage. Verify all committed versions, charges, holds
   and receipts against an independent receiver after each recovery.
   Check optional library combinations separately on the intended target,
   including any selected transport, with zero skipped required tests.
2. **Prove relocation and loss of the current installation.** Move a real
   synthetic bundle between two physical hosts. Fence the old writer.
   Verify every citation and original offline with the old paths absent,
   then replay old admission keys and verify no new provider or delivery
   effects. Exercise both upgrade directions with pending work. For total
   loss, evaluate a separately retained, current record of authority,
   admissions, debits and receipts. Require refusal on missing, conflicting
   or stale proof. Test a revocation, debit and accepted delivery newer than
   the backup in separate trials. Keep unknown outcomes held through restart.
   Preserve independent decisions for full-container storage, delivery and
   research. Repeat the restricted workbook and same-length substitution tests.
3. **Control long-term storage.** Measure cold startup, queue lookup,
   compaction, full verification and restore at 7,200 and 72,000 retained
   studies. Also repeat the 2,048-mission health comparison at 20,480
   and 72,000 missions. Time the first read after restart separately.
   Compare every reported total with an independent directory walk
   before, during and after retry, retirement and a fresh admission.
   Report a measurement failure for an unreadable store. Keep repeated
   read latency independent of the settled population and verify every
   retained key and original after a restart. Exercise multiple rounds of
   archival and interruption. Require a preview identifying protected
   references and forecasting space by store.
   After each round, re-audit the retained and archived sets, replay every
   prior key and account for every byte removed. Keep shared originals,
   incomplete work, proofs and suppression identities until independently
   verified safe. Reopening a retired result must never spend a provider
   unit. Preserve a full offline check even if an incremental audit is added.
4. **Explain pressure and prove fair service.** Distinguish an hourly
   pacing limit during a robots lookup from a policy denial, timeout or
   unreachable publisher. With a saturated ledger require zero outbound
   requests to that source, a redacted cause and retry indication, continued
   independent collection and one eligible acquisition when capacity
   returns. Repeat the three 20-study bursts and eight-publisher turnover
   during archive imports and a receiver outage. Keep the existing per-cycle
   charges and 240-second drain limit. Report p95 queue age, delay and
   throughput by workload, whole-process-tree memory and temporary bytes.
5. **Reduce write cost without weakening receipts.** Compare paired
   durable-volume and tmpfs trials at the same concurrency, including
   queued bursts, idle service and monitoring. Measure WAL, logical writes,
   device writes and syncs per distinct delivered item. Accept a new
   batching or checkpoint strategy only after repeatable improvement under
   sustained load, unchanged visibility of acknowledged batches, all crash
   and exhaustion boundaries passing and no regression in watch freshness.
   Repeat the fixed-rate tests on the target storage with the selected
   worker limits, a slow receiver and an active competing watch. Confirm
   the proposed rate for an hour and the deployment rate for a full day.
   Require zero client misses, refusals, unexplained deliveries or replay
   requests at the proposed rate. Above it, report refusals separately
   from client misses and verify that every admitted job drains.
   Publish a tested operating range per profile before increasing limits.
   Reconsider distribution only after a specified, approved workload
   repeatedly misses an agreed target on an optimized single host.
6. **Avoid rescanning immutable historical material.** Compare indexed,
   compressed and partitioned sources at 12,000 and 120,000 rows. Measure
   bytes read, inflated, retransmitted and retained. Test safe range
   continuation only with a pinned identity and a verifiable restart
   boundary. Keep a verified full-read fallback. Test changed validators,
   reordered parts, repeated ranges, deep or missing revisits and multiple
   research returns. Require 100% of expected occurrences, exact locations
   and relationships without overlapping admissions. Verify cross-journal
   joins offline against the sealed manifest and reject a mismatched member.
   No change may widen a previously approved byte, recipient or source limit.

These checks stay within acquisition, integrity, delivery and operation.
No new content generation or external coordination service is implied.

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

Use synthetic fixtures exclusively during development and testing.
Keep hardware and external provider qualification separate from functional
coverage claims. Publish neither a universal percentage nor a production
readiness claim from synthetic evidence alone.
