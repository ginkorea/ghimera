/goal Milestone 11 — Recover historical evidence and collect original documents and media

Implement Milestone 11 of Ghimera's approved modernization roadmap.
Read [NEXT-STEPS.md](../NEXT-STEPS.md), the
[collection roadmap](COLLECTION-COVERAGE-PLAN.md), the
[Milestone 10 assessment](MILESTONE-10.md), the
[delegation guide](DELEGATION.md) and this entire goal before changing code.
Treat this document as part of the instruction.

## Outcome

Recover source material that has disappeared from the live web or exists
only in archives, bulk exports, spreadsheets, presentations, tables or
published media. An operator must be able to retrieve the original bytes,
identify where and when they came from, verify an exact version and explain
every known gap. Research must be able to cite the precise source location
offline. A historical import must leave the current watch's view intact.

Share native acquisition across standing watches, bounded collection
missions and autonomous research. Keep their schedules, access decisions,
approvals, resource budgets, delivery and recovery state independent.

## Implementation order

1. **Freeze the baseline.** Review current readers, abilities, stored
   bodies, document helpers, media capture, delivery proofs, checkpoints
   and research journals. Reproduce the gaps on the Milestone 10 binary.
   Before implementation, commit independent synthetic inventories of
   expected bytes and hashes, versions, occurrences, times, relationships,
   coordinates, tracks, refusals and interruption points. Freeze eligibility,
   budgets and watch freshness targets. Reserve alternate layouts and
   encodings for qualification. Measure existing paths before each migration.

2. **Prove one archive recovery end to end.** Start with a watch that has
   already collected the current edition. Use a CDX index to locate an
   earlier WARC response for the same URL and recover an otherwise missing
   edition. Verify stored bytes, capture time, delivery readback and an
   exact research citation with the archive offline. Repeat the import,
   interrupt and resume it, then publish a new live edit. Compare the watch
   cursor, current version, validators, delivery and detection lag with an
   independent control. Complete this proof before adding other families.

3. **Expand archive and bulk acquisition.** Support sequential WARC,
   gzip members, indexed CDX and CDXJ lookup, approved local inputs and
   bounded remote retrieval. Validate offsets, lengths, range responses,
   available digests and record identities. Resolve revisit records to
   authorized payloads with cycle and depth limits. Preserve different
   captures of identical bytes. Explain unresolved references, truncated
   records, missing payloads and corrupt or stale indexes.

   Collect public bulk exports through versioned manifests and direct
   files. Cover CSV, JSON Lines and compressed or partitioned equivalents.
   Verify published checksums when available. Resume at verified boundaries
   and detect replaced files, reordered partitions and interrupted transfers.
   Never splice releases together. Keep row identities and source locations.
   Absence from an incomplete export cannot establish a withdrawal.

4. **Preserve structured documents.** Implement native acquisition and
   faithful extraction for XLSX spreadsheets, PPTX presentations and
   HTML tables. Reuse existing PDF, Word, layout, OCR and tabular readers
   wherever applicable. Preserve the original container and its digest.
   Retain sheet names, cell addresses, ranges, merged cells, headers,
   typed values, formula text and supplied cached values separately.
   Preserve slide order, shape or table location, source text and links.
   Bind table cells to their page, slide, sheet or HTML table and row
   and column coordinates. Distinguish absent, blank and unreadable values.
   Keep reported source content separate from existing OCR output.

   Never execute macros, formulas, embedded programs or external references.
   Respect approved field and visibility restrictions, including hidden
   content and notes. Explain unsupported variants and partial extraction.

5. **Acquire original media and existing tracks.** Collect approved audio
   and video files, publisher metadata, thumbnails, declared renditions,
   captions and supplied transcripts. Cover direct downloads and a finite
   unencrypted on-demand segmented example such as HLS. Preserve manifests,
   initialization data, segment order and byte ranges where applicable.
   Bound rendition selection and explain omissions. Verify completeness
   before declaring a media object recovered.

   Keep publisher-supplied tracks distinct by identity, language, role,
   version and timing. Exercise WebVTT, SRT and an untimed transcript.
   Preserve exact bytes and supplied cue times. Detect a corrected track
   even when the audio or video is unchanged. Distinguish verified absence,
   unknown availability, an advertised track that failed, a policy refusal
   and a budget deferral. Never invent missing text or timestamps.

6. **Make acquisition usable across all modes.** Let watches discover new
   releases, captures and revisions, bounded missions backfill finite
   selections, and research reuse applicable readers or a separately
   approved Milestone 10 binding. Reuse site definitions, admission,
   scheduling, provider accounting and delivery. Keep one fixed binding
   per delegated admission. No recursive launches or implicit grants.
   Keep binary payloads outside model prompts. Use bounded verified
   references to retained originals for large artifacts. Recheck access
   and integrity on retrieval. A partial projection must disclose its limits.

   Update configuration, compatibility validation, effective previews,
   CLI and API inspection, coverage reports, working examples and extension
   guidance. Explain supported routes, required permissions, selected
   versions, costs, outstanding work and recovery actions. Adding another
   supported source must require configuration alone.

## Evidence and operational guarantees

- Preserve publisher identity, original URI, archive or export source,
  capture and retrieval metadata, source version, byte length, digest and
  parent relationships. Keep publication, modification, archive observation
  and local acquisition times separate. Preserve unknown times. Deduplicate
  identical stored bytes without collapsing distinct publishers, editions,
  captures, tracks or stable source occurrences.
- A citation must resolve to the exact retained version and relevant
  record, row, cell, slide, table, segment or cue. Verify the original bytes,
  locator and relationship chain during offline journal replay. Detect
  missing, modified or substituted evidence before use. A successful fetch,
  verified storage, delivery acknowledgment and research answer are separate
  outcomes.
- Authorize archive access, original source scope, local roots, redirects,
  linked files, media hosts and disclosure separately as applicable. Archive
  records and manifests cannot grant network or filesystem access. Offline
  replay must issue zero network requests. Preserve authentication,
  subscription, encryption and access restrictions. Do not expose credentials,
  signed URLs or protected content through operational diagnostics.
- Preview which stores and recipients would receive a full response, file
  or selected excerpt. Test a permitted cell in a workbook containing an
  unrelated restricted sheet. Permission to cite the cell must never grant
  permission to transfer the whole workbook. Require independent approval
  for full originals at each destination. Refuse the route if its required
  storage or disclosure exceeds the grant.
- Bound requests, retries, provider units, elapsed time, transfer and
  expanded bytes, object counts, nesting, memory, temporary storage and
  concurrency. Stream large objects. Reject unsafe paths, external entity
  resolution and excessive expansion. Isolate malformed input. Apply
  backpressure before resource exhaustion. Keep heavy integrations optional.
- Checkpoint only verified progress. Bind partial downloads to the correct
  source version. Handle changed validators, ignored ranges and stale
  manifests without mixing bytes. Resume without duplicate admission,
  logical evidence, quota debits or delivery. Account for legitimate retries.
  Hold uncertain external outcomes for explicit reconciliation.

## Acceptance demonstration

Use synthetic fixtures exclusively. Exercise actual native services,
production adapters, local protocol servers, valid binary files, persistent
databases, delivery readback and sealed journals. Simulate external systems
and failures only. Test doubles alone cannot qualify the acquisition path.

1. Run each applicable family in all three modes from shared definitions.
   Demonstrate configuration-only reuse on held-out inputs. Document and
   refuse incompatible combinations before collection.
2. With sufficient approved budgets and an exhaustive objective, recover
   **100% of eligible expected originals, distinct versions, occurrences
   and required relationships** in each applicable mode. Verify every
   required locator and digest after readback. Count original files,
   captures, extracted records and tracks separately. Report overlap,
   false positives, unsupported material and inaccessible evidence.
3. Exercise historical and current editions, repeat captures, missing
   revisits, duplicate rows, revised exports, multilingual tables,
   merged cells, slide revisions, missing segments and changed captions.
   Require zero unexplained omissions, fabricated values, duplicate logical
   records, duplicate deliveries or unauthorized requests.
4. Prove bounded selection, cancellation, pause, drain, revocation and
   recovery. Interrupt during transfer, parsing, checkpoint commit,
   evidence return and delivery. Include actual process termination and
   restart. Compare with uninterrupted controls. Substitute a file, index,
   range, locator and track from another version and require detection.
5. Run a large backfill alongside changing live sources and independent
   missions. Prove the frozen freshness targets, fair progress, independent
   cursors and bounded resource use. Test unavailable storage, temporary
   space exhaustion and malformed containers without losing prior evidence.
   Repeat the Milestone 10 burst of 20 studies with one research worker,
   then exceed the configured queue capacity. Measure queue depth, oldest
   wait and drain time through research completion. Verify backpressure
   and recovery without repeated acquisition or extra provider charges.
   Document capacity settings justified by those measurements.
6. Verify upgrades and rollback against existing configurations, saved
   state and evidence. Keep the Milestone 7–10 regression fixtures passing.

## Engineering and execution

Native C++ is primary. Preserve all 192 capabilities, Python functionality,
A15's existing integration, public interfaces, saved state, evidence
identities and previously approved boundaries. Keep rude mode as the
standing default under recorded owner decisions. Respect explicit exceptions.
Keep delegation and automated triggers disabled by default.

Keep format-specific behavior in cohesive readers and adapters. Reuse
existing infrastructure. Simplify touched native and Python components
where it improves correctness and maintainability. Extend automated
architecture checks and the capability inventory. Avoid speculative
frameworks and mandatory heavyweight dependencies.

Compare equal budgets first, then sufficient budgets. Measure additional
unique evidence, gaps, retries, request and byte efficiency, CPU, peak
memory, temporary and retained storage, queue depth, throughput, median
and p95 acquisition latency and live detection lag. Separate startup
from steady state. Investigate and resolve or justify material regressions.
Distinguish physical measurements from emulation and projections.

Run native, optional-library, integration, real-browser, Python regression,
inventory, compatibility, formatting, lint and applicable sanitizer and
concurrency checks. Record every skipped check and its reason.

Ghimera collects original source material. Preserve existing extraction,
OCR, research and synthesis. Add no translation, generated transcription,
summarization, transcoding, media production or downstream analysis.
Leave distributed execution and Milestone 12 work outside this milestone.

Work autonomously through implementation, testing, optimization and
documentation. Make incremental, independently verifiable local commits.
Resolve in-scope defects. Do not substitute proposals, scaffolding, mock
production paths or weaker tests for functionality. Continue until acceptance
passes or genuine external dependencies prevent further progress. Complete
all independent work and identify unverified paths.

Finish with a clean working tree and a Milestone 11 engineering assessment
covering results by family and mode, additional evidence, provenance and
citation integrity, authorization, recovery, freshness, resource use,
before-and-after performance, test results, architectural improvements,
limitations and recommended Milestone 12 priorities. Do not push, tag,
publish a release or deploy without explicit authorization.
Record each recommendation in the relevant roadmap stage or next goal
with a concrete verification criterion.
