# Milestone 13 — Collect efficiently and deliver portable evidence

**Engineering assessment, 28 December 2026.** The native collector
can deliver approved evidence to a shared destination. A separate
consumer can verify it after every producer goes offline, without access
to any collector's SQLite databases. The mixed migration
and the Python-free image passed. In three overloaded comparisons the
replacement delivered **545 more distinct bounded versions by the
deadline** across the three independent trials. The sum counts a version
once per trial. At two offers per second on this host, both one-hour disk
runs recovered every intended version. At six per second the disk runs
missed transient editions.

**Decision.** The implementation is suitable for synthetic integration
and controlled evaluation. **Production and release remain unqualified.**
The daily logical write objective is met in the projection. The Linux
write objective is missed. Long runs were stopped for an early engineering
estimate. Power interruption, physical deployment and the full software
qualification remain open. [Milestone 14](COLLECTION-COVERAGE-PLAN.md#milestone-14--qualify-sustained-delivery-on-deployment-hardware)
lists the verification required for each decision.

See [delivery](#what-a-collector-delivers), [cutover](#installation-and-cutover),
[coverage](#what-the-inventories-prove), [throughput](#contended-collection-and-handoff),
[write and storage costs](#writing-less-and-keeping-less), [recovery](#failure-recovery),
[hardware](#hardware-and-deployment-limits) and [verification](#software-verification).

The [measurements](MILESTONE-13-RESULTS.json) identify the binaries,
fixtures, counters, inventory checks, failed demand levels and recovery
results. The [goal](MILESTONE-13-GOAL.md) and the
[frozen plan](../native/tests/fixtures/resilience.json) define the
original comparisons. The reference used the source at `fbbbebf` and
the previously qualified engine. The main sample used `6cb9ab5`.
`4cf2413` includes later publisher changes. `dab0312` includes grouped
projection cleanup and is the package in the final short comparison,
migration and Python-free verification. Each experiment identifies its
own build. All sources, providers and recipients were synthetic.

## What ran and what was extrapolated

The machine was a shared ARM64 Fedora laptop with 18 logical CPUs,
about 31 GiB RAM and an NVMe volume running Btrfs with `compress=zstd:1`.
The controller counters below use the frozen sampling method. A wave
consists of six bounded missions and one study. An edit is a change to
the watched publication. A wave may observe the same version repeatedly.

| Measured controller window | Seconds | Edits | Waves | Logical bytes | Linux-accounted bytes |
|---|---:|---:|---:|---:|---:|
| M12 archived four hours | 14,400 nominal | 240 | 1,180 | 1,822,156,484 | 12,529,512,448 |
| M12 reproduced, completed | 14,401.39 | 240 | 1,200 | 1,856,683,433 | 17,642,463,232 |
| M13 main, interrupted | 7,921.35 | 132 | 646 | 355,845,339 | 6,366,007,296 |
| M13 constrained, interrupted | 8,969.15 | 150 | 731 | 404,377,325 | 7,556,456,448 |
| M13 with result compression, interrupted | 4,021.36 | 67 | 328 | 168,226,212 | 3,135,533,056 |

| Model, decimal GB | Four hours logical | Four hours Linux | Daily logical | Daily Linux |
|---|---:|---:|---:|---:|
| M12 archived, measured then ×6 | 1.822 | 12.530 | 10.93 | 75.18 |
| M12 reproduced, measured then ×6 | 1.857 | 17.642 | 11.14 | 105.85 |
| M13 main, observed rate | 0.647 | 11.573 | **3.88** | **69.44** |
| M13 main, 1,200 waves per four hours | 0.661 | 11.825 | **3.97** | **70.95** |
| M13 constrained, observed rate | 0.649 | 12.132 | 3.90 | 72.79 |
| M13 with result compression, observed rate | 0.602 | 11.228 | 3.61 | 67.37 |

All M13 figures in the second table are **projections**. The [short-run report](RESILIENCE.md#estimate-writes-from-a-short-run)
scales measured bytes by 14,400 or 86,400 divided by observed
seconds. The work estimate scales by 1,200 or 7,200 divided by completed
waves. It assumes a constant average cost per wave, including associated
watch, startup and recovery work. At that rate logical writes fall 64.4%
and Linux charges fall 33.0% against the reproduction. Compared with
the original published day, the elapsed estimates are about 64.5% and
7.6% lower. Host load and changes in the work mix make these comparisons
sensitive to the chosen reference. Neither stretch objective of 3 and
10 GB/day is reached. Even at the observed rate the Linux estimate exceeds
25 GB/day by 44.44 GB.

**Direct equal-work check.** The first 31 edits of the main and reference
runs had identical completed counts at every edit, totaling 155 waves
in about 1,861 seconds each. Logical bytes fell from 232,420,273 to
84,171,545 (63.8%). Linux-accounted bytes fell from 2,190,249,984 to
1,631,567,872 (25.5%). These are samples during operation. The separate
through-exit comparisons include shutdown. Unequal full inventories
are never accepted by the strict comparison tool.

| Verified through the cutoff | Watch records | Private records | Distinct versions | Versions/h | Versions/logical GB | Versions/Linux GB |
|---|---:|---:|---:|---:|---:|---:|
| M12 reproduction | 242 | 14,400 | 246 | 61.49 | 132.49 | 13.94 |
| M13 main | 134 | 7,752 | 138 | 62.72 | 387.81 | 21.68 |
| M13 constrained | 152 | 8,772 | 156 | 62.62 | 385.78 | 20.65 |
| M13 with result compression | 69 | 3,936 | 73 | 65.35 | 433.94 | 23.28 |

These are local delivery inventories. An item and source digest pair
counts once across the two routes. Six initial versions give shorter
windows a small rate advantage. Independent readback found no missing
expected records. It excluded 24 private records beyond the last complete
sample in each interrupted trial. Retirement crossed each cutoff, including
646 studies in the main window. Those runs lack the closing archive audit
and shutdown accounting. The completed baseline audited all 1,200 archives.
The separate external tests below account for background publishing.

The main controller consumed 59.75 CPU seconds with peak RSS 38,924 KiB,
15 descriptors and six queued jobs. There were nine starts and two fault
cycles. All 132 edits appeared on the next poll. The p95 delay was 60.15 s
versus 60.04 s in the reproduction. The p95 delay beyond the scheduled
poll rose from 145 to 258 ms, below the 3,100 ms limit. The p95 drain
rose from 720 to 1,786 ms.
Fourteen fewer waves completed than at five per edit. The shared host
recorded substantial unrelated I/O. Controller efficiency and device wear
must be assessed separately.

The constrained group had two allowed cores, one CPU equivalent, 768 MiB
RAM, no swap and 128 tasks. Its measured memory peak was 538,374,144 bytes,
including the harness and file cache. It reached 24 tasks and recorded
60 memory-high events with no OOM kills. No conclusion about a complete
17-hour run or 24-hour deployment follows from this sample. See
`early_stop` for those partial observations. The `sustained` section
holds only completed windows.

## What a collector delivers

A watch, a bounded mission and an approved research export can now use one
native publisher. Each has its own admission, budget, state, approval and
evidence scope. A standing feed cannot absorb a private response by default.
The collector can continue with its existing local-only workflow.

1. The collector reserves queue capacity before dispatch and durably records
   an eligible delivery with its local evidence. Independent work can use
   the remaining capacity. A queue receipt proves local recovery only.
2. The separately supervised `publish serve` process reads that queue.
   It checks installation, source, revision, mode, recipient, disclosure and
   expiry. It transfers approved objects under the producer namespace and
   reads the bytes back. The immutable completion manifest appears last.
3. A lost acknowledgement triggers readback of that exact identity. A
   conflict or unverifiable result stays unresolved. New grants cannot
   redirect previously admitted work. Revocation limits future operations.
   It cannot recall an object already sent or cancel an in-flight transfer.
4. The recipient verifies a contiguous sequence per stream, checking lengths,
   digests, sequence links, source references and citations. It can keep
   later arrivals pending until a gap closes. A separately trusted owner
   and head are needed to detect impersonation or removal of a final suffix.
   Import status and enrichment belong to the external platform.

Existing gzip JSON Lines, media positions, configured names, prefixes,
receipts and Python watch files remain readable under their existing
contracts. The [wire specification](PORTABLE-EVIDENCE.md) documents
each format, identity and grant. The [ten synthetic streams](../examples/publication/portable/v1/)
contain 15 deliveries and 27 member links. Five observations may contribute
fewer than five unique versions.

```sh
bin=/opt/ghimera/current/bin/ghimera-native
streams=examples/publication/portable/v1
"$bin" publish verify "$streams/a/news"
"$bin" publish verify "$streams/photographer/news"
"$bin" publish verify "$streams/research1/results"
```

The [shared-destination fixture](../native/tests/fixtures/portable.json)
used independent process installations. A saw Article 1 as X then Y. B saw
the same article as X then Z. C saw Article 2 as X. Independent readback
returned **five observations, two items, four publisher versions and three
distinct original bodies** after retry and reordering. The unrelated feed
was untouched. An explicit withdrawal and a return to earlier bytes have
separate tests. This equivalence between A and B is supplied by the fixture.
Ghimera makes no identity decision for unrelated incoming feeds.

The [publication guide](PUBLICATION.md) covers conditional creation and
verified readback on directory and S3-compatible destinations, request
routing, count and byte caps, backlog age, pressure, retries and
reconciliation. Outage backoff is scoped to a destination. A source
allowlist grants no right to export. Only explicitly approved research
projections can leave, with the requested originals and exact citations.
Private replay journals stay local. Triggers and delegation remain off
by default. The recorded rude-mode default and individual source
exceptions still apply to acquisition. Neither grants disclosure rights.
A restricted workbook still requires
permission for the complete original if that container must travel.

## Installation and cutover

Use the [native package and service instructions](PRODUCTION.md) and
run `preflight --native-only` with the actual service, decision, store
and publication configuration. Preflight reports the selected operations,
model and worker dependencies, page size and storage formats. The installed
package includes single-instance and templated systemd units, the publisher,
example settings and schemas. Its example grants no access.

An isolated image of the packaged native executable and its declared
runtime dependencies ran 289 processes and loaded 43 libraries. It
contained no Python interpreter or library. It exercised native collection,
publication, backup, recovery and downgrade. The research example delivered
three approved originals, one relationship and three citations. The image
checks refused 23 private archive cases. Independent proof validation
rejected all 17 intentionally damaged reports. Python controlled the
synthetic infrastructure from outside the image.

All 192 capabilities remain inventoried. The classification stays at
191 native, counting optional libraries, and A15 partially native.
[The compatibility handoff](../CHALLANGE-HANDOFF.md) covers the optional
gateway boundary. Existing Python watches, compatibility workers, plugins
and model paths remain selectable. Choose those profiles only where their
runtime is available. The standard package requires no Python shipper.
The synthetic providers, tests, build helpers, benchmarks and legacy
comparison use development Python outside that deployment. Native-only
preflight refuses an incompatible selection.

| Operator choice | Native path or remaining dependency |
|---|---|
| Watch, one-time response, bounded mission or research | Native collector, approval and result handling. Existing Python commands and watch files still work in the compatibility installation. Drain or reconcile the previous shipper before switching ownership. |
| PDF, document extraction, OCR, language or search | Use the [native selections](WORKER-PROTOCOL.md#native-operation-selection) with the required document libraries, model assets or approved search service. The legacy Python extractor still needs its configured environment. |
| Rendering or an authorized attended page | Pin the native Chromium and isolation executables. Existing external browser workers remain optional. |
| Local model scoring | Use a supported [native model contract](OFFLINE_RERANKING.md#native-cpu-reranking) with its matching build and assets. The Python Transformers adapter requires its own environment. Unsupported artifacts are a migration blocker for that selection. |
| Supplied plugins | Protocols such as `telegram_poll` and `aisstream_window` need a separately supplied worker. A Python implementation requires Python in that deployment. An external worker cannot be selected with `--native-only`. |

The [mixed upgrade](PUBLICATION.md#migration-and-rollback) used three
native instances and one Python watch across two volumes. Readback
verified 14 deliveries, three legacy receipts and two deferred items after
drain. The trial enforced a single writer per source and a single publisher
per backlog. It exercised caps, parallel sources, one-time replies, failures
of individual services and an unavailable secondary volume. Ambiguous,
missing, replaced and read-only stores require intervention. The production
Pi was left untouched. Its deployment pattern informed the fixture.
Performance comparisons are against the pinned reference on synthetic
inputs.

For a move, stop both owners, verify a backup and run
`preflight --inspect-state` with the previous destination. Reconcile
uncertain entries under their existing grants. Adopt only unambiguous
native directory batches through a reviewed `publish transfer`. Drain
complex, protected, private or old remote routes under their prior
approvals or hold them. Transfer one source at a time. Verify the next
edit at the destination. Before a downgrade, drain or convert pending
encoded work, restore compatible settings and verify the old reader.
Keep current admissions, quota debits, receipts and cursors throughout.

## What the inventories prove

The historical test gave each execution mode its own approvals, cursor,
evidence and delivery state. It checked original bytes, visit and version
identity, source coordinates and links, including parent captures stored
later in another file. Research additionally verified the returned
evidence, archived joins and sealed citations without contacting a source.
For each route the numerator equals the eligible inventory.

| Native source | Standing | Bounded | Research |
|---|---:|---:|---:|
| Sequential WARC | 144 | 144 | 144 |
| CDX | 144 | 144 | 144 |
| CDXJ | 144 | 144 | 144 |
| Two partitioned releases | 4,098 | 4,098 | 4,098 |
| HLS playlist, initialization and segments | 146 | 146 | 146 |
| Published WebVTT cue editions | 12 | 12 | 12 |
| Occurrences across routes | **4,688** | **4,688** | **4,688** |
| Distinct occurrences across overlapping archives | **4,400** | **4,400** | **4,400** |

The three archive routes describe the same 144 captures. The 14,064
original links across three modes include that intentional overlap.
The two partitioned releases had 510 direct relationships and 3,586
joins verified across journals. All 3,586 substitutions using a member
of the wrong release were rejected. Cold transfer and replay required
zero network calls across all six routes. No duplicate logical item
appeared in the exhaustive inventories.
The sufficient-budget inventory already passed in Milestone 12. The
measured collection gain comes from meeting deadlines under load.
These controlled results give no percentage for an unknown site.

The [window tests](ARTIFACTS.md) compare the same preceding binary and
candidate builds at 12,000 and 120,000 input rows. The large runs use
30 windows. Transfer totals include index and selected member bodies.
A CDX row identifies a possible capture. The selection in this fixture
matches 120 requested records across those windows. It does not request
every capture from the archive.

| 120,000 input rows | Records verified | Transferred MB before → after | Linux writes MB before → after | Seconds before → after |
|---|---:|---:|---:|---:|
| CDX | 120 | 9.51 → 9.51 | 63.32 → 38.91 | 153.11 → 153.17 |
| CDXJ | 120 | 17.19 → 17.19 | 64.33 → 38.08 | 153.26 → 152.88 |
| Partitioned export | 120,030 | 0.58 → 0.58 | 4,561.44 → 722.67 | 102.97 → 93.58 |
| Compressed JSON Lines | 120,000 | 17.08 → 0.57 | 4,296.83 → 854.81 | 50.39 → 36.95 |

For repeated windows on the same compressed source, one full transfer
and 29 validated HTTP 304 responses avoided 16,510,599 transferred
bytes and 136,235,620 bytes of repeated expansion. Reuse remains opt-in.
Each window still requires its own approval, budget, request and
verification of pinned bytes. A new service or weak validator requires a
full read. The service preserves the earlier acquisition time and the
later validation. The 12,000-row case took 5.04 s versus 4.55 s despite
a smaller transfer. Building and checking the index costs time on short
inputs. No extra network savings were observed on the two archive indexes.

Separate interrupted imports resumed after 1,024 committed records per
window. Across 30 windows, the measured remainder fell from 32.82 to
18.49 seconds, with peak controller memory rising from 57,820 to 77,956
KiB. The [optional glibc experiment](OPERATIONS.md#bound-idle-memory-after-bulk-delivery)
reduced peak memory from 92,944 to 69,952 KiB on the uninterrupted
120,000-row trial with similar median elapsed time. These are different
experiments. Full counters for both sizes, including retained, scanned,
expanded, indexed and retransmitted bytes, are in `history`.

## Contended collection and handoff

The [overload workload](../native/tests/fixtures/portable-load.json)
offers 1,800 jobs across three changing publishers in 30 seconds, with
two original versions per offer. It also exercises ten live watch editions,
a 4,000-row private historical import and one private study. It uses
four CPUs, three active slots, a 12-entry waiting queue, 32 retained
mission slots, a slow reader and a five-second receiver outage. The
earlier pattern is the pinned reference with an independently scheduled
synthetic compatibility shipper. The replacement uses the C++ publisher.
Both sides pay for their shipper. Both have the same update schedule,
authorizations and deadline. The private import and study have no export
grant and contribute nothing to the delivered-version count.

| Trial | Earlier by deadline | Native by deadline | Gain | Native after drain | Missed of 3,600 |
|---|---:|---:|---:|---:|---:|
| 1 | 1,246 | 1,489 | 243 | 1,505 | 2,095 |
| 2 | 1,358 | 1,458 | 100 | 1,472 | 2,128 |
| 3 | 1,312 | 1,514 | 202 | 1,526 | 2,074 |

Both paths also delivered all ten watch editions on time in every trial.
The bounded gain was 545 over 3,916, or **13.9%**. Across the three
trials each publisher improved in aggregate. Publisher three fell by
five in the second trial. Median p95 publication lag increased from
4.24 to 4.54 s. The oldest outage cohort took 3.55–3.73 s to drain
in the native trials. Peak sampled RSS reached 79,088 KiB versus
52,180 KiB previously. The native process hit its 32 retained slots.

Every missing version has a counted cause. In trial one, 333 offers missed
the client deadline, 592 were refused for mission capacity and 117 for
a full queue. That accounts for 2,084 version opportunities. Eleven more
observations repeated an edition. Sixteen of the 1,505 distinct versions
arrived after the deadline. The other trials and per-source results are
in `handoff.burst_comparisons`. No admitted job was lost. Replay across
all six inventories caused zero new requests or deliveries.

Including watches and drain, the median verified rate rose from 154,590
to 179,734 versions/hour over these short bursts. Median yield rose from
6,364 to 17,161 versions per logical GB and from 898 to 1,066 per
Linux-accounted GB. Those counters include collector and shipper.
A brief overload rate cannot establish sustainable capacity.

### One hour at fixed demand

Two standing watches compete with a fixed arrival stream, historical
import and research. Each client interval is charged to its original
deadline. In the independent profile, a mission can observe the previous
edition if its read wins a race with the publisher. In the separate
after-publication profile the sender receives notice after both pages
change. The source continues to rotate independently of acquisition.
This isolates timing without extending the deadline. Neither profile
accepts a stale or repeated answer as the intended version.

| Volume and timing | Offers/s | Admitted | Distinct at cutoff | After drain | Eligible | Missed |
|---|---:|---:|---:|---:|---:|---:|
| Btrfs, independent | 2 | 7,200 | 14,400 | 14,400 | 14,400 | 0 |
| Btrfs, after publication | 2 | 7,200 | 14,398 | 14,400 | 14,400 | 0 |
| Btrfs, independent | 6 | 21,600 | 42,012 | 42,018 | 43,200 | 1,182 |
| Btrfs, after publication | 6 | 21,591 | 42,353 | 42,361 | 43,200 | 839 |
| tmpfs, independent | 6 | 21,600 | 43,060 | 43,060 | 43,200 | 140 |
| tmpfs, after publication | 6 | 21,600 | 43,192 | 43,200 | 43,200 | 0 |

These are bounded versions only. Each row also delivered all 122 standing
editions on time. No jobs were refused. The independent losses were
repeated observations. At six offers/s after publication on disk, nine
client misses cost 18 versions and 821 observations repeated versions.
Of 43,182 observed records, 41,776 matched the offered edition and 1,406
saw a later one. The receiver was unavailable for 6.38 s in that trial.
The other outages were about 5 s. All accepted work drained and offline
replay added no request or delivery. The tmpfs runs isolate storage
effects and provide no durable throughput claim.

**Two offers per second** passed both disk inventories after drain. The
independent run delivered every version by the cutoff. The other run
finished two after the cutoff. At that demand, the after-publication run
delivered 14,520 versions/hour including watches and shutdown, 22,981
versions per logical GB and 979 per Linux GB. Its p95 publication lag
was 1.20 s. The oldest outage cohort drained in 1.49 s. Neither watch
took longer than 34.21 s to observe a change.

For that run, collection and shipping used 122.81 CPU seconds, 631.92 MB
of logical writes and 14.84 GB of Linux writes, including 9.05 GB for
the producer and 5.79 GB for the publisher. The collector peaked at
53,404 KiB sampled RSS. The independent receiver used 10.57 CPU seconds,
27,936 KiB peak RSS and 381.76 MB of Linux writes. The destination held
22.44 MB. The separate store trials below measure request bodies and
readback traffic. The fixed-demand test has a much higher rate of new
publications than the one-edit-per-minute controller comparison. Its
cost must be budgeted separately.

The [arrival sweep](RESILIENCE.md#measure-a-single-host-under-steady-demand)
tests admission and service capacity separately from verified handoff.
A high admission rate does not establish that transient editions survived.

Two 60-second runs at each rate passed all 6 and 12 offers/s on disk.
At 18, they refused 11 and 9 offers. At 60 they completed 1,308 and
1,702 of 3,600 each. The memory control passed through 360 offers/s
and missed at 600. Every verified mission yielded two matching records.
The sweep alone gives no evidence for six complete new editions per
second on disk. The one-hour tests include the independent publisher,
receiver and ephemeral versions.

### Research, historical imports and watch fairness

With one research worker, three bursts each admitted 20 studies and
refused number 21 before acquisition. Each released 20 research and
20 mission slots, accounting for 80 provider units, 40 private records
and 21 watch versions. Drain took 99.62, 116.33 and 133.84 s against
a 240 s limit. The p95 waits were 85.31, 101.41 and 126.64 s. Watch
p95 detection stayed below 126 ms. The process tree reached 83,348 KiB
RSS and no sampled temporary bytes. Offline relocation verified all
183 cumulative links with zero network calls.

Another 105.18 s run retired and verified 16 studies on eight publishers
while importing 64,000 records. The process tree reached 124,028 KiB
RSS and 37 descriptors. Sampled temporary bytes remained zero. The p95
study duration was 11.08 s, the p95 detection lag was 5.08 s and the
longest recovery after an outage took 2.18 s. The longer turnover runs
stopped after 840 studies on disk and 4,440 on tmpfs in fully observed
blocks of 120. This leaves the 7,200-study seeded turnover audit open.

A saturated hourly source can defer an initial robots lookup. The controller
reports `hourly_cap` at `robots_lookup` with retry guidance and sends
no saturated-source request. The independent publisher progresses.
On renewed capacity the deferred source yields one eligible edition.
A policy denial, publisher failure and timeout remain different outcomes.

## Writing less and keeping less

New control databases use 512-byte pages by default. Existing databases
keep their page size. Short transactions can share a durable commit in
groups of up to eight. Per-caller savepoints preserve individual refusals.
An outer commit failure fails every member. Irreversible actions still
require durably recorded intent and settlement. The controller keeps
SQLite WAL with full synchronization, targets about 2 MiB for passive
checkpoints and defers admissions if a reader prevents checkpointing
under pressure. A journal size setting cannot bound an active transaction.

The engine also coalesces compatible pacing and budget updates, reduces
repeated expiration scans, bounds outbox expansion per batch and uses
borrowed views where ownership permits. Repeated full file hashing during
snapshot copies became a streaming check. Publication authorization,
verification, queueing, migration, retention and recovery have separate
owners. The same delivery and evidence code serves all three callers.
Existing native and Python readers recognize the new private formats.

### Equal-work costs through shutdown

The final short Btrfs comparison alternated package order for three
pairs. Each recovered the same 14 distinct versions across ten watch
and 96 private records, plus eight retired studies. Median totals
include startup, collection, drain and shutdown. Each phase is also a
median, so phase columns need not sum exactly.

| Controller metric | M12 | M13 |
|---|---:|---:|
| Startup logical / Linux MB | 0.272 / 1.511 | 0.098 / 0.602 |
| Steady logical / Linux MB | 12.151 / 120.734 | 4.369 / 98.009 |
| Drain logical / Linux MB | 0.109 / 0.238 | 0.145 / 0.307 |
| Total logical / Linux MB | 12.534 / 122.327 | 4.611 / 98.882 |
| Write calls | 10,251 | 13,666 |
| Seconds to ready / total | 0.135 / 5.023 | 0.117 / 4.475 |
| Steady CPU seconds / peak RSS KiB | 0.54 / 38,856 | 0.56 / 40,268 |
| Verified versions per logical / Linux GB | 1,117 / 114 | 3,036 / 142 |

Shorter writes improved byte counts while increasing call counts.
Submit and completion time depend on the workload and contention.
The separate three-pair matrix in `paired` tested the earlier candidate
under the same profile with monitoring, a slow reader, tracing and
native-only selection. With monitoring on disk, median time fell from
10.58 to 7.26 s. With a slow reader the WAL peak fell from 8.44 to
3.01 MB but elapsed time rose from 7.99 to 9.67 s. Ordinary tmpfs work
rose from 2.28 to 2.38 s. Its Linux storage denominator is zero.

The earlier 48-mission service samples in `writes.service` were taken
at different times. With three workers and monitoring off, median
disk throughput fell from 69.7 to 42.2 items/s while CPU time stayed
near 0.37 s. The corresponding memory control fell from 926 to 833
items/s. With monitoring it rose from 909 to 985 on tmpfs. Idle CPU
was below sample resolution in the quarter-second checks. The short
service results and the longer interleaved measurements show why
an unconditional speedup claim would be misleading.

### Why Linux charges remain high

`wchar` counts bytes submitted to write calls, including IPC.
`write_bytes` counts storage writes charged by Linux. It is sensitive
to filesystem allocation, metadata, repeat updates and synchronization.
The separately measured NVMe counters include all host traffic. They
cannot identify flash wear attributable to one service.

In the three traced reference trials, SQLite database and WAL writes
were 97.8% of logical bytes for bounded work and 75.9% for mixed work.
WAL synchronization took 63.1% and 41.4% of cumulative sync time
respectively. With the candidate the mixed WAL median fell from
8.68 to 3.09 MB. Total sync calls fell from 1,676 to 1,490. Journal
and delivery still needed 336 and 306 syncs. Cumulative median sync
time across threads rose from 3.40 to 5.61 s under shared load.
The separate publisher trace saw five recipient syncs exceed 250 ms
on the shared disk. The slowest took 554 ms, longer than three intervals
at six offers per second. A single long sync can outlast a source edition.
A separate Btrfs control submitted just 98,304 bytes in 96 synced
writes and incurred 6.86 MB of Linux charges. The measured filesystem
difference below also persists on isolated guest disks. Compressing
content alone cannot remove the cost of creating and committing files.

In three isolated eight-writer trials, 384 updates took a median 384
commits individually and 77 when grouped. Median elapsed time fell
from 621 to 152 ms and Linux charges from 31.51 to 6.63 MB. The median
of p95 caller delays fell from 8.40 to 5.38 ms. One writer still
needed 384 commits and took 618 versus 606 ms. No success is returned
before the group's durable commit. The remaining opportunity is in
safe transaction and file layout changes at equal completed work.

### Lossless representations

Three storage selections default to `plain`. The engineering pair enables
`GHIMERA_JOURNAL_STORAGE=gzip` and `GHIMERA_OUTBOX_STORAGE=gzip` only
on the candidate. The previous harness opens `result.json` by name.
The separate three-setting trial also enables `GHIMERA_RESULT_STORAGE=gzip`.
Review [storage options](OPERATIONS.md#choose-the-layout-for-a-new-installation)
and [conversion](RESILIENCE.md#convert-sealed-research-stores) before
changing an existing installation.

| Sealed corpus of 112 files | Stored bytes | Allocated bytes | Encode ms | Decode ms |
|---|---:|---:|---:|---:|
| Canonical JSON | 5,244,843 | 5,505,024 | 0.17 | 0.16 |
| gzip | 837,136 | 1,048,576 | 37.40 | 5.90 |
| Zstandard 3 | 850,981 | 1,114,112 | 14.09 | 2.69 |
| Zstandard 9 | 795,486 | 1,048,576 | 62.96 | 2.69 |

These are medians of three full encode, decode and byte comparison
passes. Level 3 was faster on this input. Level 9 saved another 41,650
bytes relative to gzip with the same allocation. Gzip works with the
existing native library and Python readers. On the 80-file metadata
subset, gzip JSON used 531,256 bytes and gzip MessagePack used 558,077.
Factoring out repeated metadata reduced the gzip payload to 392,291
bytes but raised allocation from 655,360 to 663,552 bytes. There is no
new mandatory codec or cross-installation store.

In active journals, independently decodable gzip members preserve the
canonical line and its digest chain. A torn final member of an open log
leaves an incomplete tail. A damaged sealed log fails verification.
The outbox codec applies only to eligible arrays when smaller. Recipient
bytes stay independent of local encoding. Offline conversion stages a new
tree, verifies its contents and leaves the source intact. Keep a compatible
reader and the current evidence when rolling back.

### Retained studies and capacity

A separate completed 7,200-study store contained 93,611 files.
Conversion preserved the original tree, verified the new tree and
restored an identical copy. The estimates simply multiply the measured
sizes by ten for the same study mix. They exclude active growth, copies
for recovery and temporary workspace.

| Studies | Original length | Converted length | Original allocation | Converted allocation |
|---|---:|---:|---:|---:|
| 7,200 measured | 1.255 GB | 0.287 GB | 1.506 GB | 0.503 GB |
| 72,000 estimated | 12.552 GB | 2.874 GB | 15.056 GB | 5.029 GB |

That saved 77.1% of file lengths and 66.6% of allocation for the
converted copy. Offline conversion itself took 461.94 s and 7.34 GB of
Linux writes. The preserved copy still consumes space. A separate
growth trial stopped after **43,440** studies in complete blocks, with
14.27 GB logical and 285.89 GB Linux writes at the block samples.
This was a restart-heavy empty-search workload. The extrapolation
does not establish queue latency, restore cost or audit success at
72,000 studies.

Private mission health ran separately on tmpfs at 2,048, 20,480 and
72,000 missions, including failures, retries, retirement, restart and
a subsequent admission. The checks compared 21 directory walks, verified
144,002 matching records and replayed 72,001 identities with no new
requests. At 72,000 readable missions the median repeated lookup took
0.186 ms and p95 was 0.269 ms. A failed store measurement is reported
as unavailable. No disk throughput claim follows from this memory test.

### Reuse and physical reclamation

Deleting a redundant projection requires a fresh read of the durable
recipient copy and verification of its retained source. The
[reviewed command](PUBLICATION.md#reclaim-only-reproducible-projections)
reserves two readback passes, including the producer marker and receipt.
It preserves original evidence, shared copies, pending work, approvals,
replay keys, receipts and unresolved outcomes. Cleanup is disabled until
explicitly configured and approved. A group of removals shares an intent
transaction, synchronizes affected directories and settles only afterward.
Interrupted work reconciles against both sides.

A synthetic S3-compatible store returned an outage before success.
The medians below cover three trials of 12 distinct editions per grant.
The sender includes collection, publication and reviewed maintenance.
The store and independent offline verifier are counted separately.
The network columns measure object bodies. Error bodies and headers
are outside those two columns.

| Grant | PUTs | Upload B | Readback B | Sender logical B | Sender Linux B | Reclaimed local copies |
|---|---:|---:|---:|---:|---:|---:|
| Required originals | 37 | 27,667 | 29,449 | 638,610 | 11,403,264 | 0 |
| Metadata only | 25 | 17,229 | 76,044 | 727,962 | 12,083,200 | 12 |

In the metadata trial, grouping the verified removals cut median cleanup
writes from 51,258 to 29,282 logical bytes and from 1,966,080 to 528,384
Linux-accounted bytes. Elapsed time fell from 202 to 71 ms. This includes
a fix to reserve both readback passes. The median application read
38,022 bytes. Removing 3,418 bytes of eligible projections released
49,152 bytes of file allocation. The remaining evidence and receipt
chain passed audit.

| Btrfs, three trials per layout | Free bytes before | Logical writes B | Linux writes B | File allocation returned B |
|---|---:|---:|---:|---:|
| Full rewrite | 516,096 | 136,761 | 421,888 | 516,096 |
| Incremental | 516,096 | 11,442 | 618,496 | 520,192 |
| Full rewrite | 29,696 | 504,341 | 5,836,800 | 32,768 |
| Incremental | 29,696 | 49,467 | 10,792,960 | 32,768 |

These are medians for completed operations on two synthetic layouts.
Separate trials interrupted the operation and repeated the eligibility
check. Fewer logical writes can still cost more at the filesystem.
Allocation is the file block count times 512. Shared extents, snapshots
and filesystem metadata affect device free space.

SQLite free pages are available for future admissions. Space reuse,
archived bytes and released filesystem blocks are reported independently.
Use the [compaction preview](RESILIENCE.md#choose-a-compaction-method)
after a verified backup with writers stopped. Incremental reclamation
requires a database configured for it. A full `VACUUM` can write more
than it releases. The preview checks minimum reclaimable space, available
workspace and a rewrite budget. Keep reusable pages when arrivals will
soon need them. The [capacity report](RESILIENCE.md#capacity-and-reclamation)
compares measurements per store and shared volume. A growth forecast
requires comparable samples.

## Failure recovery

The native package can reconstruct a verified installation from a
directory snapshot or a [packed backup](RESILIENCE.md#packed-private-backups).
A packed copy reduces the cost of creating many durable files at backup
time. Restoring still pays for the full tree. Keep trusted digests
separately. A completed external delivery does not grant permission to
destroy the private evidence used for replay.

A directory backup of the converted 7,200-study set took 469.01 s
and 7.20 GB of Linux writes. Three packed backups each produced the
same 221,219,864-byte file and verified against the same source tree.
Median backup time was 19.84 s and the median Linux charge was
221.67 MB. Rebuilding all files took 463.74 s and 7.03 GB. An operator
must still reserve enough time and space to reconstruct a working copy.

The isolated pressure and process interruption suite checked 92 cases
covering 50 publication, 16 recovery, 12 archive, eight projection and
six processing cases. It exercised actual termination and space failures.
Nine upgrade cut points covered transfer, queuing, archival, publication
intent, ownership, recipient payload, completion, exposure and verification.
Two grants were revoked during staging. A separate mixed recovery restored
4,004 original links after exhaustion, termination and relocation.
A lost acknowledgement required one PUT. Rechecking the receiver
avoided repeating that write. In completed recovery exercises there
was no observed loss of committed evidence, duplicate admission or
logical delivery, unexplained debit, unauthorized disclosure or expansion
of approved access. Unavailable source versions in the overloaded trials
were never counted as committed evidence.

[Cold handover](RESILIENCE.md#cold-handover-with-a-one-use-witness)
uses a separate, current, one-use record of a stopped installation and
fences the source. The tests introduced a later revocation, admission,
debit or delivery independently and rejected stale proof. They also
covered missing, conflicting and consumed proof, substituted bytes and
restart during transfer. A witness cannot record a decision made elsewhere
after sealing. A sudden loss without current independent proof requires
reconciliation. An old backup alone cannot safely authorize another writer.
An operator must also isolate legacy executables that predate fencing.

## Hardware and deployment limits

The native build ran on an ARM64 laptop. The following comparisons
used QEMU TCG and separate virtual disks. They each used three
alternating pairs of eight cycles, the same verified inventories and
the final package. Guest disk bytes include fixtures, harness and sync.
Values are medians. Timing under emulation cannot predict Pi latency.

| Virtual target | Controller Linux MB before → after | Guest data disk MB before → after | Full seconds before → after |
|---|---:|---:|---:|
| Cortex-A76, four CPUs, 8 GiB, ext4 | 17.98 → 9.55 | 52.63 → 46.80 | 35.36 → 33.21 |
| Cortex-A76, four CPUs, 8 GiB, Btrfs | 110.24 → 91.48 | 207.75 → 178.47 | 40.28 → 38.45 |
| Two CPUs, 2 GiB, ext4 | 18.08 → 9.55 | 52.82 → 47.06 | 34.55 → 35.63 |

The 2 GiB guest was slower despite writing fewer bytes. The 8 GiB
guest demonstrates that equivalent writes can incur very different
accounting on the two filesystems. These results support testing ext4
on the intended medium. They cannot justify a prediction of flash
lifespan or a filesystem conversion on a working installation. The
separate KVM runs stopped in the reference arm. They provide no
before-and-after result.

Two independent x86-64 cross-builds matched at package and executable
level. Each ran 70 tests under emulation. Transfers from the earlier
installation and M12 checked two batches and one archive apiece,
including substitution refusal. The system guest recorded two verified
deliveries, one restart of each service, zero pending batches, zero
republications and a clean shutdown. Fault trials included a real quota
limit, inode pressure, recovery and transferred stores. The guest was
stopped after 20 scheduled samples. Its full qualification is incomplete.

There was no disposable physical x86-64 server, ARM64 server or Pi 5
qualification. Physical power cuts and transfer between two physical
hosts remain open. The production Pi was excluded from testing. The
old installation supplied a compatibility pattern only. Measurements
against the frozen replacement baseline do not quantify acceleration
on that particular device.

## Software verification

| Check | Result |
|---|---|
| Standard ARM64 release configuration | 580 native tests, 15 of 15 CTest entries including the native suite, 247.59 s |
| Native optional builds | 581 with Tokenizers, 586 with ONNX, 588 with both. Each passed all 15 CTest entries. |
| Capability check | All 192 IDs, implementation paths and mapped tests verified. One partial capability, A15. |
| Python | 2,200 of 2,200 tests passed in ten disjoint groups after the recovery fix. Every collected case ran once in the repeat. |
| Address, undefined behavior and leak sanitizers | All 580 native tests, including identical case names across eight groups. The Python-created record handoff also passed. |
| ThreadSanitizer | 53 passing executions across 19 focused groups and 52 distinct cases |
| Clang static analysis | 52 translation units checked without diagnostics |
| Formatting, lint, type checking | Collection checks passed. Ruff checked the compatibility tree. Strict typing passed for 248 source files. |
| Report controls | 20 damaged sustained logs and 17 damaged portable reports rejected. A projection without a sample was refused. Partial logs cannot pass the physical check. |

The full regression run exposed a change in the exception returned
when a recovery snapshot was a symbolic link. The retained reader now
uses the established journal refusal. Both checkpoint writers check for
a compressed representation before replacing a snapshot. The new test
also reads a valid compressed snapshot and rejects a damaged one. All 70
focused recovery, checkpoint, journal and retention tests passed. The
native and sanitized readers then resumed Python records again.

Six document parameters now use stable test IDs. Previously a generated
DOCX with ZIP timestamps appeared in a test ID and changed it between
collection and execution. In an additional sandbox run, the PDF reader
exceeded its 30 s deadline and three checks failed. All 11 document
checks passed in 4.63 s under the standard fixture environment with the
same bounds.

The regression and sanitizer suites ran separately from the longer
qualification script. The recorded source revisions distinguish the
native package, the new projection option and the compatibility fix.
The results do not constitute a complete release qualification. No
production services, live sources or credentials were used.

### How to repeat the checks

Use the [build instructions](../native/BUILD.md), synthetic gate
prerequisites in [production verification](PRODUCTION.md#qualification) and separate
private scratch directories. The [mixed comparison](RESILIENCE.md#compare-mixed-writes)
defines the short pairs. The [scheduled comparison](RESILIENCE.md#compare-equal-four-hour-windows)
defines the stricter duration and readback requirements. The
[publication guide](PUBLICATION.md) describes per-instance services,
outage handling, transfers, grant changes and recovery. Keep a trusted
copy of the producer identity, stream head and backup proof outside
the store being verified.

The JSON file contains unrounded byte counts. Tables with `columns`
and `rows` retain individual measurements. `sustained` and `early_stop`
separate completed and interrupted windows. `writes`, `paired` and
`storage` cover short tests and lifecycle costs. `handoff` contains
per-source deadlines, refusals, readback and receiver counters.
`workloads` covers queues, `history` covers exact historical evidence
and `arm` identifies each virtual target. `qualification` covers
migration and recovery. `software` records the software checks actually
run. Neither a projected duration nor a successful individual suite
sets the complete qualification flag.

## What to qualify next

The [Milestone 14 plan](COLLECTION-COVERAGE-PLAN.md#milestone-14--qualify-sustained-delivery-on-deployment-hardware)
prioritizes a single pinned build, physical power and recovery tests,
fewer durable writes on deployment media and recovery of transient
versions at the sustained boundary. It also carries forward long-term
capacity, latency regressions and actual destination interoperability.
There is no measured requirement for a distributed scheduler or a
database inside Ghimera for downstream ingestion.
