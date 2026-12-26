# Milestone 10 engineering assessment

The [baseline](MILESTONE-10-BASELINE.md) was revision `2e20677`.
The [goal](MILESTONE-10-GOAL.md) and
[frozen inventory](../native/tests/fixtures/delegation.json) precede the
implementation. [Operator instructions](DELEGATION.md) cover approval,
preview, controls, disclosure, replay and extension. All inputs were synthetic.

## Results

Research recovered **16 of 16 eligible dedicated versions** across six
fixtures. The baseline could collect dedicated records outside research
but had no dedicated return path. The improvement is 16 verified versions
available to research. It does not count the same material again for each
mode. Each research study also acquired a direct M9 page.

| Fixture | Watch | Independent mission | Delegated research | Provider attempts / units per normal delegated run |
|---|---:|---:|---:|---:|
| Credentialed notices, nested child and edit | — | — | 4/4 | 2 / 4 |
| Alternate API shape and continuation | 2/2 | 2/2 | 2/2 | 2 / 2 |
| Jetstream | 4/4 | 4/4 | 4/4 | 3 / 3 |
| Channel Atom | 2/2 | 2/2 | 2/2 | 1 / 1 |
| Session channel | 2/2 | 2/2 | 2/2 | 1 / 1 |
| Separate discussion | 2/2 | 2/2 | 2/2 | 2 / 2 |
| Eligible versions checked | 12/12 | 12/12 | 16/16 | 11 / 13 |

The first fixture isolates delegation, citation and paid retry. The alternate
mapping tests the same family under all three modes with configuration alone.
The shared fixtures compare eligible records. An independent channel collector
can also keep an older post, and the ordinary forum reader produces a
transcript. Neither is part of the approved research window. The tests check
distinct identities, version numbers, delivery counts, parent links and
separate watch IDs. No duplicated eligible version, unauthorized admission,
extra provider debit or missing required parent was observed in these runs.

- Notices returned A, its child A1, B and the second version of A. The
  repeated B and the rows before and at the upper boundary were excluded.
  The assessment cited `A-edit` by its version-specific document digest.
  Narrowing to one record used one page and two units. The collector
  explicitly reported the limit. A complete empty window, HTTP 410 and
  HTTP 429 produced separate outcomes. A refused retry now reports the
  local allowance and throttling separately from daily provider exhaustion.
- Stream acquisition processed five events including one overlap and one
  late event. It kept an edit and a known post's withdrawal. A real
  loopback WebSocket exercised fragmentation, maximum message size and a
  silent deadline. Stream records in the service fixture used the replay
  transport. The stored cursor and equal-position overlap protect restart.
  Older events behind the persisted frontier may be unavailable.
- Feed records retained channel identity. The session adapter exercised
  native worker IPC and an approved synthetic Telegram poll. The worker
  asserted channel and grant scope. No live account was used. A two-page
  discussion retained the root, reply and source page of each post.
  The separate missing-parent case reported the gap.

## Architecture and scope

The original 17 seed types remain available under their existing collection
policies. Direct research continues to accept item, list, feed, sitemap,
records, public API and JSON links. A binding adds fixed API, Jetstream,
Telegram, bare YouTube Atom and item plus mapped separate discussion
routes. The original direct and dedicated paths remain independently
configurable. Revisit timing belongs to the executing profile. Inline
comments and image positions retain direct research support. Extra media
capture, channel enrichment, follow-on links and separate video comment
requests would add operations outside the reviewed read. They are excluded
from these bindings.

Index partitions, search, ranked HTML, Naver section, search and RSS
adapters, and first-alert protocols retain their specialized discovery,
ranking, alert or provider state in collection. Research search keeps its
own policy. No additional protocol family had a measured gap in the
frozen inventory after the four requested families were covered.

- `delegation` compiles a bounded read from an independently reviewed grant.
  The installed profile can select it automatically. An operator can also
  select and narrow it at admission. One caller, template, site and seed
  are pinned. A model or discovered link cannot extend the grant.
- `delegated_jobs` uses the controller, existing scheduler and durable
  admission ledger. The mission has private checkpoints and delivery.
  The provider debit and API attempt reservation share one transaction.
  Actual consumption reduces the caller's research allowance. No second
  scheduler or mandatory service was added.
- `delegated_evidence` stages rows and originals with the item transaction,
  matches delivery proofs, verifies the request, window, identities,
  relationships, budgets and source hashes, then projects citable pages.
  The private mission and research request own the bytes after acceptance.
  Temporary evidence staging is cleared at settlement. Operator summaries
  expose digests, budgets and gaps. Model context excludes original response
  bodies. The private stores can contain entire provider responses.
- The checker revalidates the exact return against the journal commitment
  offline. Altering a title, usage or substituting another request's
  return was refused. A synthetic model can end with a partial answer
  even when every eligible source record was acquired. Verified delivery,
  research acceptance, sufficient evidence and an answered question are
  separate outcomes.

## Authorization, continuity and recovery

Four simultaneous identical submissions converged on one admission.
Conflicting keys, unknown or disabled bindings, wrong callers, stale grants,
expired grants and widened windows, limits or fields were refused.
Revocation while page two was blocked cancelled the mission. Restart
retained cancellation and the old ceiling. Two independent research
callers using the same operator key and a watch shared six usable units
without consuming the two-unit reserve. Another quota test confirmed a
subsequent denied poll consumed zero units.

A forced process termination during the second paid attempt left the
first page's three versions committed. Restart held the uncertain attempt.
Stale and repeated reconciliation failed. Retaining the charge allowed one
fresh attempt, giving four versions, three attempts and six units versus
four versions, two attempts and four units uninterrupted. A separate
termination after delivery with a conflicting staged request preserved
the handoff hold. Quarantining the conflict and retrying the matching
digest produced one mission run and two total units. The same sealed
study remained verifiable after restart.

Transaction rollback, cursor persistence, admission replay, sealed result
checks and existing checkpoint and delivery acknowledgment regressions
exercise the other boundaries. The two process kills are specific to the
provider and handoff boundaries. There was no separate process kill at
every internal instruction or live external receiver. Provider outcomes
can remain uncertain. Recovery deliberately requires operator resolution
in that case.

A pre-delegation watch ran on M9, M10 and M9 again using one SQLite store.
Each pass consumed two units. Exactly two distinct notices were delivered
across all three passes. For rollback, drain new jobs and restore the old
catalog and matching state backup. Older binaries do not understand
new bindings or their pending work.

## Performance

Native ARM64 Linux Release builds on the same 18-core Qualcomm host.
All timings are observations of synthetic local workloads. The baseline
executable was saved before implementation. No hardware extrapolation.

Seven alternating pairs of 120 missions used 242 requests and 13,320
fixture body bytes each. Medians below use M9 followed by M10.

| Workers | Items/s | CPU s | Peak KiB | p95 submit ms | State bytes |
|---|---:|---:|---:|---:|---:|
| 1 | 718.7 → 707.5 | 0.36 → 0.37 | 29,140 → 29,916 | 1.88 → 2.00 | 3,320,833 → 3,324,975 |
| 3 | 1,019.9 → 1,050.4 | 0.31 → 0.32 | 36,544 → 37,504 | 2.73 → 2.59 | 3,310,586 → 3,312,683 |

Throughput changed by −1.6% and +3.0%. The 13 cold fixtures used 21
alternating pairs each. Research admission moved from 85.12 to 82.86 ms.
The largest initial increase was HTML comments, 4.22 to 4.61 ms. Across
81 further pairs the medians were 5.91 and 5.90 ms. The initial difference
did not reproduce.

The mixed burst used 20 two-page requests alongside 20 explicit watch polls
on the same changing source. Each row delivered all 40 private records
and all 21 watch versions, spending 80 units including the watch. No edit
required a second poll. The frozen target was at most three. Times include
local polling at approximately 3 ms and exclude service startup.

| Route | Acquisition median / p95 ms | Watch median / p95 ms | Private records/s | Collector CPU s | Peak KiB | State bytes |
|---|---:|---:|---:|---:|---:|---:|
| M9 bounded | 4.68 / 5.17 | 4.42 / 7.45 | 239.2 | 0.10 | 30,576 | 2,586,770 |
| M10 bounded | 4.61 / 5.22 | 4.52 / 7.88 | 223.6 | 0.10 | 32,088 | 2,586,769 |
| M10 delegated | 6.95 / 8.31 | 9.50 / 10.67 | 146.3 | 0.18 | 35,048 | 2,691,692 |

Delegation adds private staging, proof readback, verification and research
admission. Median acceptance cost rose by 2.34 ms over same-build bounded
collection. The controller wrote 7.66 MB in 6,938 calls versus 5.50 MB in
5,195 calls. These are process write counters. The fixture filesystem
reported zero physical write bytes. Startup readiness took 50.5–50.7 ms
including the readiness poll. One research worker left 19 studies queued
at burst end. All 20 completed. Acquisition timing ends at acceptance
and CPU and RSS cover the collector process. Model work, child processes
and final journal storage are outside those measurements. A second burst
measured bounded throughput of 256.2 and 259.6 records/s respectively,
and delegated p95 acceptance of 7.17 ms. Use the longer paired test for
the comparison of unchanged workloads.

## Qualification and reproduction

| Check | Result |
|---|---|
| Lightweight Release | 534 native tests and 6/6 CTest suites passed |
| Optional ONNX and tokenizer Release | 542 native tests and 6/6 CTest suites passed |
| Additional depth, dynamic and delegated service fixtures | Passed on both builds, including Chromium, persistent state, delivery files and sealed research replay |
| Python regression | 2,194 passed in 1,281.21 s |
| Address and undefined behavior sanitizers, leak detection enabled | 534 native cases passed across four shards, plus the records compatibility suite |
| ThreadSanitizer | 13 focused tests passed, covering delegation, research admission and pause, resource reservations, workers and delivery |
| Quality | Fast gate, capability and dependency checks, scoped Ruff and clang-format, locked offline tokenizer Clippy and formatting passed. Clang analysis of the three new components found no diagnostics. |

The optional suite exposed a race between publishing a paused research job
and releasing the worker. Both transitions now share the service lock.
Thirty consecutive pause and resume runs passed on each Release build.
ThreadSanitizer then found the test callback writing the polling thread's
response status. The callback now checks its own reply. The changed case
was rerun on both builds and under sanitizers.

The [inventory](../NEXT-STEPS.md#the-192-capabilities) still accounts for
all 192 capabilities. It lists 191 C++ with applicable optional libraries
and [one partial A15 integration](../CHALLANGE-HANDOFF.md). The existing
Python functionality remains in place. New protocol orchestration and
verification are C++. No new dependency is required for ordinary collection.

Keep the Release executables from the baseline together in `$old` before
building the new release locally. Set `$new` to that build directory and
use the repository's development environment.

```sh
GHIMERA_NATIVE_BUILD="$new" scripts/verify.sh fast
GHIMERA_NATIVE_BUILD="$new" scripts/verify.sh native
scripts/check-collection.sh 2e20677
python scripts/benchmark_service.py "$old/ghimera-native" "$new/ghimera-native" \
  --count 120 --pairs 7 --all-limits --min-relative 0.85
python scripts/benchmark.py "$new/ghn_tests" --baseline "$old/ghn_tests" --runs 21
python scripts/benchmark_delegation.py "$old/ghimera-native" "$new/ghimera-native"
python scripts/benchmark_delegation.py "$old/ghimera-native" "$new/ghimera-native" --upgrade
```

## Boundaries and next priority

These results qualify the frozen synthetic workloads. They cannot establish
completeness on an arbitrary source, unrestricted real-time history, delivery
to an uncooperative remote system or sustained throughput on other hardware.
No live credentials, production servers, external messaging sessions or
real publishers were used. Most provider responses used the production
replay transport. The full delegated chain was exercised with local
delivery readback. Provider-side idempotence and live rate policies remain
external dependencies. The checks establish consistency with preserved
commitments and do not authenticate a publisher independently.

Keep the single fixed binding per admission, the explicit input and record
limits and the default-off authorization model. Operators should provision
research capacity for the measured backlog and review whole-response
storage permissions before enabling a binding. No global enablement or
release is implied.

For Milestone 11, start with WARC and CDX replay and public bulk exports.
Reuse source and version proofs while preserving archive observation time
separately from publication time. Then qualify spreadsheet, presentation
and table coordinates and optional acquisition of original media and
published tracks. Keep downstream media processing outside the collector.
