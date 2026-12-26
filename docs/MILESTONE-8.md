# Milestone 8 — Discovery, history and freshness

The [frozen inventory](../native/tests/fixtures/depth.json) contains 11
distinct synthetic originals. Each mode recovered all 11 with sufficient
budget. The earlier [five-article harbour exercise](MILESTONE-7.md) remains
in the regression suite. Neither exercise establishes the size or
completeness of an open site.

## What changed

- The [link parser](../native/src/discovery_links.cpp) handles HTML and
  HTTP declarations, relative links, quoted header parameters, language
  alternatives and restricted pagination queries. Discovery drafts remain
  disabled. Approval of roots is separate from URL discovery.
- [Discovery state](../native/src/discovery_frontier.cpp) separates the
  approved landing page, rotating remaining heads and older continuations.
  It revalidates saved continuations, carries parent evidence, and rotates
  newly observed links with outstanding work. The existing SQLite sitemap
  passes and item queues remain authoritative. The first parent and
  deferred article are written together. Finishing an article removes its
  pending origin in the same transaction.
- [Page revisits](../native/src/page_revisits.cpp) interleave due
  observations with acquisition. [Adaptive timing](../native/src/revisit.hpp)
  uses existing successful observation and change times. No new database
  migration or mandatory timing setting is needed.
- [Research](../native/src/profile_reader.cpp) applies the site's exclusion,
  host, link and depth rules alongside the question's own limits. The
  journal records bounded omission reasons for deep discovery. Legacy
  journal sequences remain compatible. [Coverage](../native/src/coverage.cpp)
  reports route overlap, pending discovery, due decisions and original
  response relationships. Counts describe the observed candidate set.
- [Repair review](../native/src/extraction_review.cpp) reruns the native
  extractor on retained samples. It proposes a body selector change, lists
  affected profiles and withholds the patch on a regression. It cannot
  activate a site or start a recovery job.

See the [operator walkthrough](OPERATIONS.md#follow-older-links-without-losing-new-articles)
and [disabled shared catalog](../examples/deep-harbour.toml).

## Reader and mode compatibility

The [full reader and ability matrix](MILESTONE-7.md#compatibility-matrix)
still applies. These are the additional settings and paths.

| Path | Standing | Bounded | Research |
| --- | --- | --- | --- |
| HTML list, section, archive, next, numbered and cursor links | Persistent rotation | Private collection state | Ranked links under site and question depth |
| RSS, Atom, JSON Feed | Approved roots | Approved roots | Approved source feed formats and MIME types |
| Sitemap and nested index | Saved sitemap pass | Private sitemap pass | Approved XML reader and permitted links |
| HTML item, canonical and language claims | Distinct eligible pages | Same identity rules | Original bytes and document relationships |
| Adaptive page revisit | Opt-in cadence | Own rounds and deadlines | Question revalidation and retained-source policy |
| Selector comparison | Offline samples | Offline samples | Offline samples from the same site |

Deep traversal is opt-in for ordinary lists, items, feeds and maps.
The compiler refuses legacy backfill combined with this setting. Other
readers retain their existing paths. Standing requests still use the
recorded rude default where applicable. Explicit denials, independent
approvals and opt-in triggers retain priority.

## Evidence recovered

Baseline `b07a00b` generated eight feed and eight map proposals.
Commit `facc17d` fixed the expected URLs, originating paths, traps, budgets
and holdout before implementation. The source published nine of each kind.
The old draft never proposed the ninth roots. The new draft proposed both
and the exercise explicitly authorized them. Discovery alone authorizes
nothing. A separate test partitions 67 feeds and 67 maps across two draft
windows without overlap.

The [acquisition exercise](../native/tests/test_sources.cpp) uses the
same site revision across modes, separate callers, a 64-page allowance,
32 collection items and a 96-request test ceiling. The mission also has
a 120-second bound. Research uses a depth of six and room for 48
documents. Model input headroom was increased for the larger evidence set.
Request counts include the robots policy read.

| Caller | M7 originals | M8 originals | Added | Requests before → after | Admitted and acquired before → after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Standing | 3/11 | 11/11 | 8 | 22 → 36 | 21 → 35 |
| Bounded | 3/11 | 11/11 | 8 | 22 → 36 | 21 → 35 |
| Research, four links per page | 2/11 | 10/11 | 8 | 20 → 35 | 19 → 34 |
| Research, eight links per page | — | 11/11 | 9 over the four-link baseline | 36 | 35 |

All modes gained the ninth feed, ninth map, section, historical archive,
numbered page, cursor, HTTP-only item and Korean-tagged alternate. Standing and
bounded already reached the nested map. Research recovered that article
when index children could pass independently of the article URL pattern.
At four links research omitted the edition under `link_limit`. At eight
it retained both the edition and its asserted canonical target. The narrow
harbour question still stops after one original with `answered`.

Standing and bounded parsed 24 discovery pages and extracted 11 items,
with 11,950 response body bytes per run. Research retained 29 distinct
documents after collapsing six identical navigation responses, including
all 11 expected articles. Its ledger reported 12,131 bytes at eight links
and 11,500 at four. Navigation documents are excluded from article recall.
The tests compare required text, titles, exact hashes and expected parent
hashes. The separate French layout used a `main` selector and a language
alternate in HTTP metadata. Its original digest and expected text matched.

The [service test](../native/tests/control_depth.py) independently constructs
the publication routes, reads the two gzip destinations, and matches all
11 source hashes in each to verified delivery batches. Both sets contain
exactly one version per expected article, with no extra article. Restart
and a repeated watch poll produced no new delivery. Research verifies the
sealed journal and document bytes. External destination acceptance cannot
be inferred from a queued research handoff.

## Freshness and recovery

The constrained replay used 32 rounds per caller with four discovery
pages and two item slots per round. It reopened SQLite between rounds,
reordered, duplicated and dropped declarations and introduced a new
unapproved root. Neither caller fetched that root. Both read all 18
approved declarations, all 11 earlier items and four new publications.
Each used 175 requests, including policy checks. The reported navigation
queue peaked at 12, with oldest queued continuation age 592.903 seconds.
New-item lags were 2, 1, 1 and 1 polls in each mode. Median was one and
nearest-rank p95 two, within the frozen three-poll target. The clock
advanced 120 seconds between polls in addition to request pacing.

| Controlled observation | Fixed 60-second polling | Adaptive 60–240 seconds |
| --- | --- | --- |
| Stable page over 17 ticks | 17 article requests | 6 requests, 65% fewer |
| Change every tick | 17 versions, no missed edits | 17 versions, no missed edits |
| One edit at tick second 240 | Next scheduled poll | Observed at 420, lag 180 seconds |
| Failed observation at 180 | — | Retry detected the edit at 240 |

Times are scheduled tick offsets. A successful change reset the interval.
An additional one-slot watch detected an edit within three polls while
draining old work and continuing to accept new articles. These small
samples cannot predict production latency. Transient edits can disappear
between observations. The configured interval does not override pacing,
resource exhaustion or a slower poll schedule.

A walk cancelled twice and restarted produced the same URL-to-digest
mapping as its uninterrupted control, without a second version. A cyclic
sitemap pair was read once each per pass. Tests also cover repeated bytes,
truncated lists, a 410 cursor, cursor cycles, an expanding calendar,
malformed queries, excluded paths and out-of-scope hosts. Existing service
tests cover checkpoints, delivery interruption and reconciliation.
Keep uncertain external acknowledgments pending until reconciled.

In the [repair example](../examples/layout-samples.json), prioritizing
`main` ahead of `article` recovered two failed samples with zero changes
to the good sample. `aside` caused one regression and produced no patch.
A separately scoped private replay of the two missed URLs produced two
version-one items with matching original hashes and no repeat output.
The old compiled plan and unaffected site stayed intact. The live catalog
suite independently checks revision pinning, approval and rollback.

## Resource cost and throughput

Measurements used local synthetic replay on Linux aarch64 and Release
binaries, with no production contacts. Seven alternating pairs of the
service delivery exercise compared the original eight-plus-eight draft
and the newly approved nine-plus-nine draft under the same request and
page ceilings. The earlier binary was given its own compatible syntax.
The measurement includes two service starts, a standing run, a private
mission and another watch poll. State includes private mission output.

| Median | M7 | M8 |
| --- | ---: | ---: |
| Originals per destination | 3 | 11 |
| Child process CPU | 41.05 ms | 52.38 ms |
| Peak child RSS | 26,016 KiB | 26,496 KiB |
| State after shutdown | 208,403 B | 260,062 B |
| Standing output | 1,155 B | 2,425 B |
| Wall time including client checks | 266.15 ms | 266.68 ms |

The deeper workload did more work and retained more articles across
the two independent destinations. Child CPU per delivered article fell
from 6.84 ms to 2.38 ms, including startup. Client polling dominates
elapsed time here. The following unchanged workload isolates service
throughput. Each cell is the median across seven paired runs with shared
limits, 120 missions, 242 requests and 13,320 fixture page bytes per run.

| Workers | Items/s M7 → M8 | CPU s | Peak RSS KiB | State B | Submission p95 ms |
| --- | --- | --- | --- | --- | --- |
| 1 | 763.2 → 767.2 | 0.36 → 0.36 | 29,072 → 29,164 | 3,320,906 → 3,318,804 | 1.455 → 1.571 |
| 3 | 1,047.1 → 1,033.8 | 0.32 → 0.32 | 37,900 → 37,984 | 3,312,647 → 3,312,637 | 2.534 → 2.461 |

One-worker p95 varied from 1.300 to 1.888 ms at baseline and 1.271
to 1.982 ms in the final build. An earlier seven-pair comparison yielded
1.799 ms for both. The small median increase did not consistently repeat.
Three-worker throughput fell 1.3% in both comparisons. Track that cost
as further reporting is added. The 13 cold process tests used 21 runs
each. Median times changed by −5.35% to +2.74%, including mixed index
and listing 15.74 → 15.13 ms, revisit 11.98 → 11.64 ms and research
admission 85.21 → 84.22 ms. These results do not establish performance
on other hardware or under sustained network load.

## Qualification

| Check | Result |
| --- | --- |
| Lightweight Release | 523 passing native tests, 6/6 CTest entries |
| ONNX and native tokenizers | 531 passing native tests, 6/6 CTest entries |
| Additional delivery and restart test | Passed against both Release builds |
| Address, undefined behavior and leak checks | 523 passing cases across four shards, Python record check passed |
| Python gate | 2,194 passed, lint and format passed, 247 files type checked |
| Extension checks | All 192 IDs and their referenced tests validated, shared C++ formatting, scoped Ruff, Rust formatting and Clippy passed |

The initial full regression run exposed changes to legacy journal
sequences. Restricting the new omission events to opt-in depth preserved
those sequences. AddressSanitizer then found invalidated parent storage in
the report builder. It now reads the immutable source while annotating a
separate row. The complete sanitizer rerun passed. As in Milestone 7,
address-limited helper processes use the Release helper. Optional model
libraries were exercised by the optional Release build.

The capability mix remains 191 native with optional libraries and A15
partial with its existing Python integration. There is no new runtime
dependency. Python remains supported. Use native profiles for these new
options. The integration harness uses Python to exercise the actual
native service and read delivered evidence.

Reproduce with [configured build directories](FINISHING.md) and
the optional libraries in the loader path. Preserve the comparison
binaries outside the candidate build directory first.

```sh
scripts/check-collection.sh b07a00b
scripts/verify.sh fast
scripts/verify.sh native
GHIMERA_NATIVE_BUILD="$optional_build" scripts/verify.sh native
bash scripts/gate.sh
python scripts/benchmark_service.py "$previous/ghimera-native" gate-work/build/ghimera-native \
  --count 120 --pairs 7 --all-limits --min-relative 0.85
python scripts/benchmark.py gate-work/build/ghn_tests --baseline "$previous/ghn_tests" --runs 21
```

## Remaining limits and next priority

- Discovery depends on published links and reviewed roots. A draft
  window is a manual review boundary. A missing, unauthorized, or
  ephemeral declaration can still leave history unknown.
- A public continuation must fit the query grammar. URL heuristics can
  miss custom archives. Saturated queues, depth, time and link budgets
  can leave gaps. Report truncation is independent of recovery state.
  Cross-round article checkpoints retain the first parent. Use previous
  receipts for other observed occurrences. Reports retain up to 24 parents.
- Adaptive scheduling uses successful article observations. It cannot
  reconstruct overwritten versions or guarantee a deadline under overload.
  Research can answer early. Its retained documents include route pages.
- Repair proposals cover body selectors and the samples provided. They
  require operator review. Recovery of missing items uses an independently
  authorized bounded collection. A changed or vanished original may
  prevent fresh recovery. Keep historical evidence separate.
- Milestone 9 should first measure unique IDs missed by ordinary HTML
  and published feeds on synthetic dynamic applications. Prioritize
  authorized read-only API pagination, bounded load-more and scrolling,
  virtualized lists, permitted frames and open shadow roots. Check
  interruption and duplicate suppression per action. Keep downstream
  content processing outside collection.
