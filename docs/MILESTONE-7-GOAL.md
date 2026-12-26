/goal Milestone 7 — Unify acquisition, measure collection completeness and simplify the shared engine

Implement Milestone 7 of Ghimera's approved roadmap. Read [NEXT-STEPS.md](../NEXT-STEPS.md)
and the [collection roadmap](COLLECTION-COVERAGE-PLAN.md) first. Review the
current implementation, regression results, compatibility matrix and
performance measurements before changing code.

## Outcome

One unchanged, versioned site definition must work across standing watches,
bounded collection missions and research missions wherever its readers and
abilities apply. Maximize the distinct, usable source evidence collected
within each caller's approved scope and budget. Explain every known omission.

## Implementation order

1. **Reproduce the existing failure.** Generate a site with `try --discover`
   from the synthetic harbour fixture. Reference that exact site from three
   profiles. Capture the research rejection of `robots.crawl_delay` in a
   regression test. Establish baseline coverage, runtime, resource use and
   test inventory before refactoring.
2. **Unify site interpretation.** Use one native interpretation of reader,
   navigation, extraction and ability settings. Apply each caller's policy
   and limits independently. Fix the research rejection and prove that
   pacing is enforced at runtime with a controlled clock. Reject incompatible
   settings before acquisition. Never discard a setting to make validation pass.
3. **Share acquisition and discovery.** Reuse the existing registry, source
   policy, transport, parsers, evidence and recovery mechanisms. Separate
   candidate discovery from the CLI's standing profile template. Let each
   caller discover leads from approved responses and reuse suitable retained
   evidence without redundant fetches. Preserve the current CLI defaults.
   Keep watch schedules, private mission state and research planning separate.
4. **Measure completeness.** Add a redacted CLI and API report that traces
   candidates from discovery to admission, acquisition, extraction, verified
   storage and applicable delivery. Distinguish duplicate and unchanged
   content, policy refusals, unsupported formats, deferred work, exhausted
   budgets, interrupted operations and failures. Preserve the original reason,
   evidence links and continuation state. Keep reporting bounded.
5. **Professionalize the affected code.** Consolidate duplicate policy and
   configuration logic. Move discovery responsibilities out of command
   handlers. Keep generic orchestration free of new site-specific branches.
   Separate relevant integration tests into focused modules with shared
   fixtures. Review loop-variable captures in touched tests. Establish
   consistent formatting, ownership, naming and error handling. Add automated
   checks for changed code, architecture boundaries and capability retention.
   Keep formatting, code movement and behavior changes in separate commits.

## Scope limits

- Work on existing readers and abilities. Cover every registered seed type
  and applicable ability in a three-mode test matrix. Document and test
  supported paths and specific refusals. Preserve existing working routes.
  Do not implement later milestones to fill matrix cells.
- Preserve all 192 capability IDs, Python functionality, configurations,
  public interfaces, saved state, evidence identities and recovery guarantees.
  Keep A15's Python integration available and its native classification accurate.
- Keep rude mode as the default wherever a recorded owner decision applies.
  Respect explicit exceptions and independent approvals. No discovery,
  configuration change or restart may expand access. Triggers remain opt-in.
- Collect and preserve source evidence in its original language. Retain
  existing extraction, OCR and research behavior. Exclude new content
  production, translation, transcription, summarization and media analysis.
  Defer new browser interactions, formats, protocols, distributed execution
  and unrelated rewrites to separate milestones.

## Acceptance tests

- Run the same five-article synthetic fixture through all three modes with
  sufficient budgets and an exhaustive objective. Recover all five unique
  articles per mode from HTML, RSS, Atom, JSON Feed and a sitemap. Verify
  identical source digests for identical bytes, the duplicate lead's two
  origins, parent links and one logical record per version within each run.
- Verify independent authorization, credentials, budgets, cursors and
  checkpoints. Run both missions while the watch remains active. Confirm a
  narrower research question can stop early and report why it stopped.
- Change one article, remove a listing entry, exhaust a budget and interrupt
  collection and delivery. Verify recovery, accurate counts and no duplicate
  admissions or deliveries. Reconcile uncertain external outcomes. Test
  source denials and missing research approvals before network access.
- Compare results against frozen fixture inventories. Report false positives,
  missing fields, lost relationships and unresolved work. Never claim complete
  coverage where the total eligible inventory is unknown.
- Run native, applicable optional-library, integration and Python regression
  suites, capability checks, lint, formatting and applicable sanitizers.
  Compare latency, throughput, requests, bytes, CPU and memory at equal
  budgets before and after significant changes. Resolve or justify regressions.

## Execution and handoff

Work autonomously in native C++ using synthetic fixtures exclusively.
Make incremental, independently verifiable local commits. Preserve existing
tests and add meaningful coverage. Update operator instructions, working
examples and the capability matrix. Record unrelated findings separately.
Continue until the acceptance tests pass or a genuine external dependency
blocks the remaining work.

Finish with a clean working tree and an engineering assessment covering
coverage by mode, measured improvements, test results, code quality changes,
remaining limitations and the next collection priority. Do not push, tag,
publish a release or deploy to production.
