/goal Milestone 9 — Collect dynamic applications and authorized read-only APIs

Implement Milestone 9 of Ghimera's approved modernization roadmap. Read
[NEXT-STEPS.md](../NEXT-STEPS.md), the [collection roadmap](COLLECTION-COVERAGE-PLAN.md),
the [Milestone 8 assessment](MILESTONE-8.md) and this entire goal before
changing code. Treat this document as part of the instruction.

## Outcome

Recover distinct, usable source evidence from applications that publish
only part of their inventory in the initial HTML or a single response.
Preserve items that disappear as a page changes. Prove which acquisition
route added each original, how much it cost and why traversal stopped.

Use one versioned site definition across standing watches, bounded
collection missions and autonomous research wherever applicable. Share
native C++ acquisition and evidence handling. Keep scheduling, approvals,
budgets, credentials, progress, delivery and research decisions independent.

## Implementation order

1. **Freeze the baseline.** Review the existing browser, API, listing,
   mapped-record, research, quota and recovery implementations. Reproduce
   the limits of static HTML, published feeds, a single Chromium render
   and existing API pagination. Record actual results by mode. Before
   implementation, commit independently authored synthetic inventories,
   expected versions, parent links, refusals, budget ceilings, freshness
   targets and interruption points. Reserve an unseen layout and API
   response shape for final qualification. Preserve the five-article
   harbour and eleven-original discovery regressions.

2. **Choose the least expensive sufficient route.** Prefer approved HTML,
   feeds and structured responses when they supply the required evidence.
   Allow complementary routes when each adds unique material. A successful
   response or a nonempty first page alone cannot establish completeness.
   Make route selection, fallback criteria and termination configurable,
   explainable and deterministic. Verify that a complete structured source
   can finish without launching Chromium. Discovery of an endpoint, frame
   or link confers no authority to contact it.

3. **Generalize read-only API collection.** Reuse the existing API and
   record readers. Support published next links, page numbers, offsets
   and opaque cursors. Map stable source IDs, versions, nested child
   records and parent relationships. Preserve occurrences across overlapping
   responses. Handle changing page boundaries, empty intermediate pages,
   repeated results, cursor expiry, partial responses and schema drift.
   Honor retry instructions, quota windows and shared provider limits
   across concurrent callers. Account for actual attempts without charging
   an already committed page twice. Reconcile uncertain outcomes before
   replay. Validate endpoint, method, origin, parameter and credential
   scope before every request and redirect.

4. **Extend the existing Chromium collector.** Support bounded automatic
   scrolling of documents and nested containers, load-more controls,
   virtualized lists that reuse DOM nodes, permitted frames and open shadow
   roots. Capture each visible batch before advancing. Track progress by
   source identities and meaningful versions, including when row count
   and scroll height stay constant. Use bounded readiness conditions for
   delayed and out-of-order changes. Detect exhausted controls, repeated
   states, stalls and infinite growth. Expose typed collection actions
   through site configuration. Keep browser requests and subresources
   under the existing transport, access and accounting controls. Preserve
   sealed and attended browser behavior and existing verification holds.
   Do not introduce arbitrary operator scripts or state-changing actions.

5. **Unify evidence and recovery.** Preserve original responses, relevant
   rendered observations, action order, source and parent identities,
   timestamps, extraction settings, digests and configuration revisions.
   Distinguish observed DOM content from original response bytes. Bind
   extracted items to the evidence that actually contained them. Coalesce
   confirmed overlap while preserving edits, distinct editions, child
   records and publisher occurrences. Checkpoint durable evidence and
   pending work before advancing a cursor. Recover after browser loss
   using stable identities and bounded replay. Never rely solely on a
   scroll position or a transient DOM node. Report gaps when the original
   state can no longer be reconstructed.

6. **Bound cost and preserve freshness.** Enforce applicable site, host,
   workload, profile and global limits on requests, bytes, elapsed time,
   retries, pages, actions, child expansion, concurrent browsers, memory,
   queues and temporary storage. Count work initiated by browser scripts.
   Prevent an infinite source from starving fresh articles, due revisits,
   other sources or missions. Respect cancellation, pause and drain.
   Release browser contexts, handles and temporary files on every exit.
   A restart or fallback must never reset an exhausted allowance.

7. **Make the feature operable.** Extend catalog validation, preview,
   CLI and API coverage, examples and the reader and ability matrix.
   Explain selected routes, distinct yield, overlap, costs, last committed
   checkpoint, remaining work and stop reasons. Distinguish confirmed
   exhaustion, an answered question, lack of progress, refusal, failure
   and budget deferral. Mark unknown totals and truncated reports.
   Protect credentials, cookies, private cursors and source content in
   diagnostics. Reject incompatible settings before acquisition.

## Acceptance demonstration

Use synthetic fixtures exclusively. Exercise the production native
service, actual Chromium engine, local HTTP fixtures, persistent state
and delivery readback. Use controlled clocks for scheduling and quotas.
Test doubles alone cannot qualify browser behavior.

- Build an application with substantially more known records than visible
  rows. Recycle the same DOM nodes while updating their contents. Include
  a nested scroll area, delayed load-more results, duplicate batches,
  a permitted frame, an open shadow root, multilingual editions and edits.
  Give each applicable route at least one unique original. Include an API
  with overlapping pages, child records and an expiring cursor.
- Run an unchanged approved site revision in all three modes. With an
  exhaustive objective and sufficient budgets, recover **100% of eligible
  expected originals and versions** in each applicable mode. Require zero
  false positives, lost required relationships, duplicate logical versions,
  duplicate deliveries or unexplained omissions. Verify content, required
  fields, hashes, provenance and delivery batches on readback. Verify the
  sealed research journal and distinguish handoff from external receipt.
  Repeat against the held-out fixtures using configuration changes alone.
- Demonstrate a narrow research question stopping early with the remaining
  gaps explained. Prove research can use applicable public read-only
  pagination directly. Keep dedicated or metered acquisition requiring
  cross-service delegation within its existing supported modes. Refuse
  unsupported combinations explicitly and report them separately.
- At identical constrained budgets, measure the additional evidence
  recovered over Milestone 8. Introduce new items and edits while history
  is draining. Meet the frozen freshness and fairness targets. Verify
  that one caller cannot advance another's cursor, consume reserved
  capacity or inherit another's approval.
- Exercise an endless list, changing cursors with no new records, malformed
  and incomplete responses, HTTP 429, quota exhaustion, browser crashes,
  missing controls, denied redirects and unauthorized frames. Verify
  bounded termination or explicit resumption. Inspect server request logs
  to prove no unauthorized request or mutation reached the fixture.
- Interrupt acquisition before and after evidence persistence, cursor
  advancement and delivery acknowledgment. Restart and compare with an
  uninterrupted control. Require no lost committed progress, duplicate
  admission or duplicate delivery. Demonstrate safe reconciliation for
  uncertain outcomes and a pinned job surviving a configuration change.

## Engineering and qualification

Preserve all 192 capability IDs, Python functionality, public interfaces,
existing configurations, saved state, evidence identities and recovery
contracts. Retain A15's Python integration and accurate classification.
Keep rude mode as the standing default under recorded owner decisions.
Honor explicit exceptions, authentication and subscription boundaries,
independent approvals and disabled-by-default triggers.

Prefer configuration and composition over site-specific code. Keep
browser mechanics, API pagination and evidence verification independently
testable. Reuse the registry, native navigation, policy and resource
components. Keep site logic out of Runner, Control and research planning.
Simplify touched C++ and Python components without unrelated rewrites.
Keep heavyweight integrations optional for static collection.

Measure before and after significant changes. Compare equal budgets first,
then sufficient budgets. Report completeness, incremental yield by route,
missed edits, median and p95 detection lag, requests, bytes, browser
launches and actions, quota use, retry amplification, CPU, peak memory,
storage, queue depth and throughput. Separate startup from steady state.
Investigate material regressions and distinguish hardware measurements
from projections.

Run native, optional-library, real-browser, integration, Python regression,
inventory, compatibility, lint, formatting and applicable sanitizer checks.
Exercise repeated browser sessions and failure cleanup. Preserve existing
tests and explain every skipped or externally blocked check. Update the
operator guide, working synthetic examples and extension guidance.

## Scope and execution

Ghimera collects and preserves original source material. Preserve existing
extraction, OCR and research. Exclude new translation, transcription,
summarization, media production and downstream analysis. Leave dedicated
protocol delegation, external archive ingestion and distributed operation
to their assigned milestones.

Work autonomously through review, implementation, testing, optimization
and documentation. Make incremental, independently verifiable local
commits. Resolve in-scope defects. Do not substitute scaffolding,
documentation, weakened tests or future recommendations for functionality.
Continue until acceptance passes or a genuine external dependency blocks
progress. Complete all independent work and identify unverified paths.

Finish with a clean working tree and a Milestone 9 engineering assessment
covering results by mode and route, measured gains and costs, access and
recovery evidence, architectural improvements, qualification results,
limitations and recommended Milestone 10 priorities. Limit completeness
claims to known inventories. Do not push, tag, release or deploy without
explicit authorization.
