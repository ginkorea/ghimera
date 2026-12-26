# Milestone 9 — Dynamic applications and read-only API collection

All three modes collected the 16 eligible article originals, the later
edit to article 3 and the seven API records in the
[frozen inventory](../native/tests/fixtures/application.json). The
alternative scrolling layout and nested API shape also passed. These
measurements apply to the known synthetic inventories. An end control,
a quiet page or an answered question cannot establish the total size
of an open site.

## Results by route

The [application](../native/tests/fixtures/application.html) reuses
two anchors, briefly disables its button during updates and repeats
one batch. The reference binary was built at `991f64f` before changing
the collector. The one-render Chromium test and a replay through that
binary establish the baseline.

| Capture | New distinct articles | Cumulative |
| --- | ---: | ---: |
| Original list, `front` | 1 | 1 |
| Feed, `feed-only` and one overlap | 1 | 2 |
| Single rendered main document, slots 1 and 2 | 2 | 4 |
| Selected open shadow root and inline frame, Korean and French editions | 2 | 6 |
| First two actions, including a duplicate batch | 2 | 8 |
| Remaining four actions | 8 | 16 |

The two-page saved preview used the same 32-item allowance and
browser policy in each run. The old binary received the equivalent
single-render watch without the new table. With a ceiling of two
actions the new binary recovered **four additional articles**. With
six actions it recovered **12 additional articles**. The initial HTML,
feed and rendered observation remain distinguishable. The observation
is a projection including a trace of the transient rows. It is never
the HTTP response body.

| Synthetic inventory | Watch | Bounded | Research |
| --- | ---: | ---: | ---: |
| Application article originals | 16/16 | 16/16 | 16/16 |
| Required later article version | 1/1 | 1/1 | 1/1 |
| Alternative nested scrolling layout with feed | 5/5 | 5/5 | 5/5 |
| API parent and child records | 7/7 | 7/7 | 7/7 |
| API child-to-parent relationships | 3/3 | 3/3 | 3/3 |
| Alternative `data.entries` mapping | 3/3 | 3/3 | 3/3 |

Each full application pass used 19 requests including robots, listing
and feed, one browser and six actions. The watch and bounded fixtures
returned 7,002 response body bytes apiece. The alternate layout took
eight requests and 2,205 bytes. The server-side click target for POST
and the unapproved frame were absent from the transport log. The
nested and document scroll tests reused a fixed-height layout. Both
reported no progress after two quiet actions. This is a weaker end
signal than the disabled button on the main fixture.

The two collection profiles produced one second version and no other
changes on their next observation. The research checks read back the
original and amended article digests from separate sealed jobs. Each
exhaustive research pass recorded 18 documents including the listing
and feed. A narrower scoring budget of five stopped at an answered
question after nine requests, with six articles acquired and the
unscored links reported. Research records a journal handoff. External
receipt is verified separately for the two delivery destinations.

The published API walk used four responses including an empty
intermediate page and a repeated B. An uninterrupted walk yields seven
logical records from eight occurrences. Both collection profiles also
resumed across four two-item polls with four total requests. Each
committed response was available locally across the row cut. The
research journal retained each source response and its mapped rows.
M8 supported a private cursor in the dedicated reader and a single
public response in research. It had no equivalent nested-child or
published-next-link contract. It would be misleading to attribute all
seven records to the new pagination code.

## Recovery and limits

- When the test interrupted the third reserved action, seven link
  versions were already durable. A fresh browser reconstructed all 15
  listing links in nine charged actions including replay. An exhausted
  two-action checkpoint stayed at two after restart. A different scope
  received no saved state. Changing the original under the same run
  was refused.
- A watch limited to two discovery pages, two browser actions and
  four items per poll saw a new article in one poll and an edit in
  two. The frozen maximum was three. For these two events, the median
  was 1.5 polls and nearest-rank p95 was two polls. This controlled clock
  exercise used 120-second advances and only two events.
  The complete marker then suppressed Chromium. The earlier single-slot
  history, revisit and fresh-work fairness test also passed.
- The changing-cursor test stops on successive empty pages. Cursor
  expiry resets the walk and still reaches an edit behind unchanged
  pages. Comparing against lifetime output initially lost that edit.
  Progress now compares result sets within the active traversal.
  Tuple binding protects the saved cursor and response. Malformed JSON,
  partial bytes, invalid child arrays, unexpected origins, parameters
  and methods are rejected or bounded. The existing shared quota, Retry-After,
  credential redirect and midnight rollover tests remain in the suite.
- The native service test starts two independent collections, verifies
  their delivery proofs and compressed output, restarts and requires
  zero additional deliveries. It reads back source and rendered hashes,
  action order and versions from private state for all three runs.
  Existing integration suites cover local HTTP, interrupted delivery,
  reconciliation, idempotent admission and pinned profile changes.
  The dynamic service scenario uses controlled replay transport and
  real isolated Chromium. It injects an interruption at the browser
  checkpoint boundary in the native test. This isolates the recovery boundary from the
  timing of a process crash.

## Implementation and operation

See [the operator guide](OPERATIONS.md#collect-a-dynamic-listing-or-public-api),
[extension instructions](READERS.md#extend-traversal),
[the reader matrix](MILESTONE-7.md#compatibility-matrix) and the disabled
[application](../examples/application.toml) and [API](../examples/public-pages.toml)
catalogs. The engine continues to select readers through its registry.

- `dynamic.cpp` owns fixed actions, observation, identity, projection,
  checkpoint validation and replay. Sealed Chromium retains isolation,
  transport admission, resource accounting, deadlines and cleanup.
  No site-provided configuration string executes as a program.
- `api_page.cpp` owns response parsing, nested parent binding,
  position validation and bounded recent-page history. The standing
  and bounded readers keep their durable row boundaries. Question
  readers use independent limits and revisit original bytes during
  journal verification.
- Preview and coverage expose route, stop, actions, observed versions
  and pending API rows. Diagnostic keys are bounded. Original responses
  and private cursors belong in protected state. Service activation
  requires the native browser capability for dynamic watches.
- The inventory still contains 192 IDs, 191 C++ and one partial
  integration, A15. The optional Python gateway, attended verification
  behavior, owner decisions, explicit exceptions and disabled triggers
  retain their existing contracts.

## Performance

The measurements below are local Linux ARM64 results. They include
synthetic storage and process costs. No remote latency or Raspberry Pi
throughput is inferred. Three saved-preview comparisons measured
1.495–1.573 seconds for four articles on M8, 1.535–1.567 seconds for
eight under the two-action limit and 2.256–2.262 seconds for all 16.
The second complete service, restart and three-preview command took
12.33 seconds, 0.84 user and 0.34 system CPU seconds, with 27,728 KiB
peak process RSS reported by GNU time. Chromium descendants are
isolated. The measurement excludes aggregate browser-tree memory.
Streaming the executable digest in the native test harness removed
a full-file allocation. The early single-snapshot test reached
603,188 KiB, while the expanded application test group reached
49,976 KiB. Production already streamed this digest.

Seven alternating pairs per concurrency level, 120 missions per run,
shared limits on both builds, 242 requests and 13,320 fixture page
bytes per run. Each cell gives the median M8 and M9 values.

| Workers | Items/s | CPU seconds | Peak RSS KiB | State bytes | Submission p95 ms |
| --- | --- | --- | --- | --- | --- |
| 1 | 855.7 → 867.8 | 0.32 → 0.32 | 29,132 → 29,760 | 3,316,753 → 3,318,825 | 1.249 → 1.233 |
| 3 | 1,161.0 → 1,184.7 | 0.30 → 0.29 | 37,780 → 37,624 | 3,312,628 → 3,312,683 | 1.915 → 1.888 |

The 13 cold-process cases used 21 paired samples each. Single-page
collection stayed at 14.32 ms. Capped record recovery went from
14.40 to 14.47 ms and research admission from 89.94 to 90.56 ms.
Picture decoding initially increased 7.7%, from 145.07 to 156.25 ms.
A further 35 alternating pairs gave 144.15 to 139.41 ms. Trigger
transactions and inline comment recovery also moved by less than
0.4% on repeat. No repeatable material slowdown was found.

## Qualification

| Check | Result |
| --- | --- |
| Lightweight native | 531 cases, all six CTest entries passed |
| ONNX and native tokenizers | 539 cases, all six CTest entries passed |
| Native service delivery, restart and preview | Passed on both builds |
| Address, undefined behavior and leak checks | 531 cases passed across four shards, Python record check passed |
| Python | 2,194 passed, Ruff and formatting passed, 247 files type checked |
| Developer checks | Inventory and referenced tests, architecture boundaries, scoped formatting, Rust formatting and Clippy passed |

The expanded second-observation assertion was also rerun individually
against both Release builds and the sanitizer build. The full native
test suite includes the five-article and eleven-original prior
regressions. The optional build produced a truncated assembly file
during parallel compilation. A serial retry completed successfully.

To reproduce the comparisons, retain the two baseline executables
from `991f64f` and set the browser executable as described in the
operator guide. Substitute the actual build directories.

```sh
scripts/verify.sh fast
scripts/verify.sh native
GHIMERA_NATIVE_BUILD="$optional" scripts/verify.sh native
scripts/gate.sh
scripts/check-collection.sh 991f64f
python native/tests/control_application.py "$build/ghimera-native" "$baseline/ghimera-native"
python scripts/benchmark_service.py "$baseline/ghimera-native" "$build/ghimera-native" \
  --count 120 --pairs 7 --all-limits --min-relative 0.85
python scripts/benchmark.py "$build/ghn_tests" --baseline "$baseline/ghn_tests" --runs 21
```

## Limits and next priority

Coverage depends on published stable links, correctly mapped identities
and sufficient observation budgets. The collector cannot recover a
transient version it never observed. Fixed buttons, one scroll surface,
one accessible inline frame and one open shadow host cover the tested
contract. Arbitrary widget scripts, remote frame traversal and
credentialed research pagination remain outside it. Dynamic observation
storage grows with retained distinct renders. Include private SQLite
state in capacity plans and backups. The synthetic exercise cannot
establish real-world coverage or long-duration storage requirements.

Milestone 10 should address bounded delegation to dedicated collectors
for metered endpoints, streams, channels and separate comment services.
Require a finite window, independent approval, both budget checks, one
admission and a verifiable return of stable evidence without moving
watch state.
