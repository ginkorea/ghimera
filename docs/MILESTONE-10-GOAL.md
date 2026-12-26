/goal Milestone 10 — Collect and verify evidence from dedicated protocols

Implement Milestone 10 of Ghimera's approved modernization roadmap.
Read [NEXT-STEPS.md](../NEXT-STEPS.md), the
[collection roadmap](COLLECTION-COVERAGE-PLAN.md), the
[Milestone 9 assessment](MILESTONE-9.md) and this entire goal before
changing code. Treat this document as part of the instruction.

## Outcome

An autonomous research mission can request a finite set of original
records from a separately approved collector, verify the evidence it
receives and cite the exact item versions in its sealed journal. A
standing watch on the same source continues independently. An operator
can explain what was requested, authorized, spent, recovered and omitted.

Deliver working acquisition for streams, channels, separate comment
endpoints and metered read-only APIs. Reuse existing native readers,
abilities, site definitions, bounded missions and delivery infrastructure.
Keep direct research acquisition available for every previously supported
input. Keep protocol mechanics and credentials inside the collector.

## Implementation order

1. **Freeze the baseline.** Review the reader and ability matrix,
   service boundaries, admission and trigger ledgers, quota accounting,
   evidence storage, journal validation and recovery. Record the current
   direct, dedicated and unsupported paths for all 17 seed types and
   three abilities. Reproduce the research coverage gaps. Measure the
   existing dedicated collectors and direct research under identical
   workloads. Before implementation, commit independent synthetic
   inventories of IDs, versions, relationships, event times, refusals,
   interruption points, budgets and freshness targets. Reserve alternate
   fixtures for qualification.

2. **Define one bounded request contract.** Let an operator configure
   which research profiles may invoke which approved collection
   templates. Keep delegation disabled by default. Validate the caller,
   binding, pinned revisions, allowed sources, operations, fields,
   time window and resource ceilings before admission. Require a finite
   deadline and explicit result bounds. Resolve relative windows once
   against a recorded clock. Define boundary inclusion, event time,
   publication time and observation time. Preserve uncertainty when a
   provider cannot reconstruct a historical window.

   Allow research to select an approved binding and narrow its request.
   A model, a discovered URL or returned evidence cannot supply new
   authority, credentials, endpoints, scripts or arbitrary recipes.
   Reject unapproved, expired, revoked, recursive and out-of-scope work.
   Preserve existing revocation and verification holds through recovery.
   A delegated job cannot trigger another job or launch research.

3. **Prove one complete path first.** Start with a paginated metered
   API using the existing M9 mappings and provider quota controls.
   Exercise real admission, acquisition, evidence persistence, return,
   research verification, citation and journal replay. Prove recovery
   and accounting before extending the same contract to other families.
   Avoid adding a second scheduler, general workflow engine or mandatory
   external service.

4. **Extend dedicated acquisition.** Implement and qualify each family
   using existing adapters wherever possible.

   | Family | Required behavior |
   | --- | --- |
   | Streams | Bound a Jetstream-style subscription by time, events and bytes. Preserve stable identities, edits, withdrawals when exposed, reconnect overlap and cursor gaps. Stop even on a silent stream. |
   | Channels | Collect a finite channel window. Exercise a published channel feed and an authorized session-bound channel where supported. Preserve channel and post IDs, versions and reply links. |
   | Separate comments | Request approved threads for identified parents. Follow bounded pagination and replies, preserve edits and parent relationships, and explain missing or unavailable parents. |
   | Metered APIs | Preserve endpoint and credential scope, shared quotas, reserves, retry instructions, pagination, child limits and partial results. Charge actual provider attempts. |

   Support an additional reusable protocol family only when measured
   omissions justify it. Keep new sites on supported protocols
   configuration-only. Explain every remaining dedicated-only path.

5. **Enforce independent limits and fairness.** Enforce the intersection
   of research, template, site, provider and service policy. Bound requests,
   provider units, connections, elapsed time, retries, pages, records,
   child expansion, bytes, queue depth and concurrency as applicable.
   Reserve capacity atomically across concurrent callers. Attribute each
   operation to both applicable budgets while debiting shared provider
   spend once. Settle actual usage, release unused reservations and
   reconcile uncertain outcomes before retry. A restart, fallback or
   changed profile cannot replenish an exhausted allowance.

   Use private collection progress for each request. Never advance a
   watch cursor, consume another job's reservation or mutate another
   caller's delivery state. Preserve watch freshness and fair service
   under sustained demand. Propagate cancellation, pause, drain and
   deadlines. Release connections, workers and temporary resources on
   every exit.

6. **Return independently verifiable evidence.** Bind the originating
   research run and question, request, approval, template and site
   revisions, collection run, stable source IDs, versions, relationships,
   timestamps, original payloads and digests. Preserve publisher
   occurrences and distinguish edits from repeated observations. Keep
   sensitive material within approved storage and disclosure boundaries.

   Verify the returned scope, completeness status, identities, hashes and
   relationships before research uses the records. Reject tampered,
   mismatched or unauthorized returns. Enable an operator to follow a
   citation back to the exact permitted source bytes and authorization.
   Replay a sealed result offline after the source has changed. Distinguish
   verified handoff, research acceptance and external delivery receipt.
   A partial return must identify every known gap and unknown total.

7. **Make interruption and replay safe.** Persist a stable request
   identity and canonical parameters before dispatch. Concurrent identical
   submissions must converge on one admission. Reject conflicting reuse
   of an idempotency key. Recover pending work across process and service
   restarts without duplicate admission, logical evidence, quota debits
   or delivery. Preserve legitimate retries as distinct attempts. When
   an external outcome is uncertain, hold it for explicit reconciliation.
   Avoid claiming exactly-once behavior from an uncooperative provider.

8. **Make delegation operable.** Extend configuration validation,
   effective previews, CLI and API inspection, coverage reports, examples
   and extension guidance. Show the selected route, approved window,
   remaining budgets, request status, checkpoint, verified yield,
   outstanding work, refusals and recovery actions. Distinguish an
   answered question, confirmed exhaustion, budget deferral, source
   limitations and failure. Keep credentials, private cursors, session
   details and protected content out of diagnostics.

## Acceptance demonstration

Use synthetic fixtures exclusively. Exercise production native services,
real protocol adapters, local protocol servers, persistent databases,
delivery readback and sealed research journals. Synthetic external
services may simulate providers and failures. Test doubles alone cannot
qualify the internal execution path.

- Run a standing watch, an independent bounded mission and research
  against shared approved site definitions. Combine direct M9 acquisition
  with requests from all four dedicated families. Prove the same policy
  contract works on held-out inputs using configuration changes alone.
- With sufficient approved budgets and an exhaustive objective, recover
  **100% of eligible expected originals, versions and required relationships**
  in each applicable mode. Require zero false positives, duplicate logical
  versions, duplicate deliveries, unauthorized requests or unexplained
  omissions. Freeze eligibility before the run. Report inaccessible and
  unsupported material separately.
- Verify a narrow question can stop early. Test exact window boundaries,
  late and out-of-order events, duplicate and changed records, withdrawals,
  empty windows, missing parents, cursor expiry, disconnects, provider
  throttling, quota exhaustion and stale evidence. Show the difference
  between no eligible records and a window the provider cannot supply.
- Race duplicate submissions, distinct callers and a busy watch against
  a shared quota. Verify request logs, provider charges, budget settlement,
  reserved capacity and the frozen freshness targets. Compare watch state
  with an independent control under the same inputs and clock.
- Interrupt before and after admission, quota reservation, provider
  response, evidence commit, cursor advancement, return acceptance,
  citation persistence and delivery acknowledgment. Include an actual
  process termination and restart. Compare recovery with uninterrupted
  execution. Reconcile an uncertain external outcome safely.
- Change configuration during acquisition. Prove pinned work cannot
  inherit expanded permissions. Attempt unauthorized, expired, revoked,
  recursive and conflicting requests. Tamper with evidence and substitute
  a different request's return. Require refusal before use or citation.
- Inspect the full chain from the research question to original evidence,
  exact cited version and delivery status. Verify the sealed journal
  offline with no provider access or additional quota spend.

## Engineering and qualification

Native C++ is primary. Preserve all 192 capabilities, Python functionality,
A15's existing integration, public interfaces, existing configurations,
saved state and evidence identities. Keep rude mode as the standing
default under recorded owner decisions. Respect explicit exceptions,
authentication, subscriptions and independent approvals. Keep automatic
triggers disabled by default.

Prioritize collection completeness and professional, maintainable code.
Keep protocol-specific behavior outside Runner, Control and research
planning. Consolidate duplicated policy and recovery logic. Review
ownership, locking, cancellation and error handling in touched components.
Extend architecture checks and preserve lightweight deployments.

Measure before and after significant changes. Compare equal budgets first,
then sufficient budgets. Report distinct additional evidence, overlap,
missed versions, request and retry counts, provider units, median and
p95 request-to-evidence latency, watch detection lag, throughput, CPU,
peak memory, storage and queue depth. Separate startup from steady state.
Investigate material regressions and distinguish physical measurements
from emulation or projections.

Run native, optional-library, real-browser, integration, Python regression,
inventory, compatibility, formatting, lint and applicable sanitizer and
concurrency checks. Preserve the earlier harbour, discovery, dynamic
application and API regressions. Verify upgrades and rollback against
existing state. Document measured results and explain every skipped check.

Ghimera collects original source evidence. Preserve existing OCR,
extraction, research and synthesis. Add no downstream content processing,
translation, transcription or media production. Leave archive ingestion,
new document and media families and distributed operation to later
milestones.

Work autonomously through implementation, testing, optimization and
documentation. Make incremental, independently verifiable local commits.
Resolve in-scope defects. Do not substitute scaffolding, mock production
paths, weakened tests or documentation for working functionality.
Continue until acceptance passes or a genuine external dependency blocks
progress. Complete all independent work and identify unverified paths.

Finish with a clean working tree and a Milestone 10 engineering assessment
covering results by protocol and mode, evidence and citation integrity,
approvals, quotas, fairness, recovery, performance, code quality,
qualification, limitations and recommended Milestone 11 priorities.
Do not push, tag, release or deploy without explicit authorization.
