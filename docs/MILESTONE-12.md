# Milestone 12 engineering assessment

**The four-hour workload passed its evidence checks.** On a physical
ARM64 laptop, the main disk trial confirmed 240 watch edits, 7,080
bounded missions and 1,180 research studies in the first four hours.
Every scheduled edit arrived on its first eligible poll. The second disk
trial returned the same counts. The separate exhaustive inventory
recovered **4,688 of 4,688 eligible occurrences per mode**.

**Production and release remain on hold.** At the owner's request the
longer runs ended early on December 27, 2026 UTC. This assessment uses four
hours for measurement and a separate 24-hour projection. The
[original physical gate](MILESTONE-12-GOAL.md) remains open. The
[measurement file](MILESTONE-12-RESULTS.json) retains the original
completion flags, software checks, telemetry, independent readback,
build identities and log digests.

## Four hours of continuous collection

The main run began at 13:22:41 UTC. The three disk installations ran
concurrently with separate state and authority. Each scheduled a watch
every minute and alternated live limits. Each work group included six
bounded missions across three sources and one research study. Every
mission had two expected original records. Work groups paused for 12
seconds between submissions. A dedicated trial on tmpfs completed its
own full 14,401.098-second schedule and final audit.

| ARM64 profile | Edits | Missions | Records | Studies | p95 lag past due | Peak controller RSS |
|---|---:|---:|---:|---:|---:|---:|
| NVMe, Btrfs | 240 | 7,080 | 14,160 | 1,180 | 166 ms | 39.0 MiB |
| Btrfs repeat | 240 | 7,080 | 14,160 | 1,180 | 145 ms | 39.0 MiB |
| Btrfs, one CPU quota | 240 | 7,062 | 14,124 | 1,177 | 142 ms | 40.8 MiB |
| tmpfs, four cores | 240 | 7,200 | 14,400 | 1,200 | 52 ms | 38.8 MiB |

The disk counts include only complete groups recorded by the 240th
scheduled observation. On the main run that was 14,358.44 seconds
after startup. The next observation was after four hours. Additional
work between ticks is excluded from the table. Counts are per
installation. Concurrent runs on one computer do not extend the
duration or provide independent hardware samples.

**Freshness and pressure.** With edits published just after a poll, the
main watch took 59.97 s median and 60.05 s p95 from publication. It
completed 74 ms median, 166 ms p95 and 494 ms maximum past its due
time. The observed queue peaked at six jobs. The last work group sampled
per poll drained in 686 ms median and 1.54 s p95. No sampled controller
temporary files occupied space at those checks. Transient writes between
checks are possible.

**Recovery.** Each disk run had 16 starts and two complete concurrent
fault exercises inside the four-hour window. The services alternated
graceful and forced stops. The controller restarted every 15 minutes.
Separate disposable installations of the same executable exercised
dependency timeout, worker exit, database contention, storage pressure,
delivery backpressure, approved configuration changes, rollback and
recovery. The tmpfs trial used eight forced stops and verified all
14,400 records and 1,200 archives. It omitted the concurrent fault
exercises.

**Early shutdown.** The last main disk observation was at 17:41:00 UTC,
15,498.4 seconds after startup. A third fault cycle had finished.
The three load drivers were stopped, the native services exited with
status zero, and their installations were checked offline before fixture
cleanup. Each had 259 delivered edits plus two initial watch items and
four more completed work groups after its final scheduled observation.
Those additional groups belong only to the shutdown audit.

| Disk installation at shutdown | Unique bounded admissions | Records with matching bytes | Sealed archives verified | Pending deliveries |
|---|---:|---:|---:|---:|
| Main | 7,668 | 15,336 | 1,278 | 0 |
| Repeat | 7,668 | 15,336 | 1,278 | 0 |
| One CPU quota | 7,650 | 15,300 | 1,275 | 0 |

Readback matched the original admission and retirement key for each
mission, the two expected URLs, version, text, raw bytes and digests
for its exact edition. The native audit checked the databases, outboxes,
private raw references and sealed archives. The stopped drivers report
an interruption. Their logs have no synthetic completion event.
The interrupted trials contribute neither a full-day pass nor a
completed 17-hour comparison.

## What a day at this pace would look like

The projection repeats the observed four-hour workload six times with
the same evidence sizes, timing, storage and restart policy. It assumes
no change in source availability or service mix. **Only the four-hour
column is measured.** MB and GB are decimal. Memory limits use MiB.

| Main Btrfs run | Four hours | Projected 24 hours |
|---|---:|---:|
| Scheduled edits | 240 | 1,440 |
| Bounded missions | 7,080 | 42,480 |
| Bounded original records | 14,160 | 84,960 |
| Research studies | 1,180 | 7,080 |
| Controller CPU | 98.08 s | 588.48 s |
| Controller logical writes | 1.82 GB | 10.93 GB |
| Writes charged by Linux | 12.53 GB | 75.18 GB |
| Evidence, results and journals retained | 255.85 MB | 1.53 GB |
| Control and remaining files | 29.51 MB | 176 MB |
| File lengths, total | 285.37 MB | 1.71 GB |
| Allocated file blocks | 404.36 MB | 2.42 GB |
| Files | 36,976 | about 222,000 |

The main run recorded 286, 300, 296 and 298 studies in successive
60-edit periods. Sustaining the slowest or fastest period all day would
give **6,864–7,200 studies** and **41,184–43,200 missions**. This is
sensitivity to observed rates. It provides no statistical confidence
bound. The capped profile projects 42,372 missions and 7,062 studies.
The tmpfs profile projects 43,200 and 7,200. The replay pages are tiny.
Use measured payload sizes and account separately for backups, temporary
files, directories, filesystem metadata and operational headroom.

Storage uses the change between scans at 1.01 and 14,405.18 seconds,
scaled to a day from the initial size. The 196.59 MB of journals and
50.32 MB of research files dominated retained length. Writes include
repeated updates and sync work. Kernel accounting, file allocation and
net growth measure different things. The shared NVMe recorded 603.75 GB
written across **all** host activity during a concurrent four-hour
sample. Device totals include the other qualification workloads and
cannot establish collector-specific media wear.

The controller averaged 0.68% of one CPU and reached 15 descriptors.
Across 14,372 process-tree samples, median proportional memory was
24,948 KiB and peak was 191,265 KiB including fault processes. The tree
peaked at 80 descriptors. Median proportional memory rose from 19,230 KiB
in hour one to 29,368 KiB in hour four. The descriptor median stayed at
17. This window cannot rule out later growth. The hottest CPU sensor
reached 79.9 degrees Celsius. The maximum observed cooling state was zero.

The limited run used two eligible CPUs, one CPU of aggregate quota,
512 MiB memory high, 768 MiB maximum, no swap and 128 tasks. Its group
used 309 CPU seconds including the driver and drills by the last
in-window reading. The kernel recorded 41 memory pressure events
at the soft limit. The group peaked at 512.5 MiB and 24 tasks with zero
hard memory limit events, out-of-memory kills or task refusals. The
projection excludes peak memory, latency and the probability of failure. Physical Raspberry Pi behavior
requires measurement on the board.

## What changed

- The scheduler protects overlapping host and source capacity for an
  eligible competing workload. A blocked multi-host study can make
  progress while unrelated collections continue. The service distinguishes
  reserved returns, runnable work, retained jobs and archived identities.
- The shared artifact readers handle forward references in approved
  indexes, resume committed JSONL batches and reuse verified range data.
  A transfer prefix and validator protect version identity. Each mode
  retains its own approvals, budget, checkpoint and evidence store.
- Receipt settlement, verified retirement, bundle inventory, transfer
  validation and mission usage accounting live in their respective
  components. The controller coordinates the operations. The collection
  loop uses the shared readers across modes.
- The Python qualification tools exercise the installed native services
  through real control, storage, worker and delivery paths. They validate
  independent frozen inventories and detect changed logs and inputs.
  Existing Python collection and optional integrations remain available.

## What the three modes collected

The [scaled inventory](../native/tests/fixtures/resilience-scale.json)
counts each occurrence at its source location. A release manifest, capture,
caption revision and segment are each one occurrence. The three archive
routes describe the same 144 captures. The last row removes that overlap.
These results cover the frozen inputs, with sufficient grants and budgets.
A percentage here cannot predict coverage of an unknown publisher.

| Family | Standing | Bounded | Research | What the verifier matched |
|---|---:|---:|---:|---|
| Sequential WARC | 144/144 | 144/144 | 144/144 | 120 payloads and 24 revisit links |
| CDX | 144/144 | 144/144 | 144/144 | Selected members, including parents in a later file |
| CDXJ | 144/144 | 144/144 | 144/144 | Same captures with a different index |
| Two releases | 4,098/4,098 | 4,098/4,098 | 4,098/4,098 | Two manifests, 16 partitions per release, 128 rows per partition |
| Finite HLS | 146/146 | 146/146 | 146/146 | Playlist, initialization and 144 ordered segments |
| WebVTT | 12/12 | 12/12 | 12/12 | Twelve revisions of one English cue at 1,000–2,500 ms |
| All routes | **4,688/4,688** | **4,688/4,688** | **4,688/4,688** | Independent state and delivery |
| Distinct occurrences | **4,400** | **4,400** | **4,400** | Count each archived capture once |

The [original Milestone 11 fixtures](MILESTONE-11.md#what-was-recovered)
also passed in each mode. They cover 25 occurrences, 18 original bodies,
12 explicit links and a separate four-item byte-range playlist. They include
workbook cells, tables, slides, audio, video and supplied tracks. No new
content transformation was added.

**Additional reach.** On the same forward-ordered indexes, the preserved
Milestone 11 executable returned zero records with
`archive_unresolved_revisit` in all six mode/index combinations.
Both indexed readers now recover all 144 captures and 24 links per mode.
That adds a route to 144 distinct captures when the forward index is the
available input. An operator already holding the sequential WARC has the
same captures. Repeated index lines add no delivery. The limit is 16 links
through approved selected members. Missing or deeper dependencies remain
explicit omissions.

**Readback.** After relocation the verifier matched 14,064 raw links,
195 distinct original digests and 49 sealed journals in six source trees.
It verified 727 direct research relationships and 3,586 joins between
journals. It refused all 3,586 mismatched members. Replay made zero network
system calls under tracing. The number of digests differs from the number
of occurrences because several records refer to the same body.

**Constrained collection.** A 256-record research return includes the
manifest and 255 rows. Both releases reported `record_limit` and
`provider_window`. The trial used 15 further approved, pinned selections
per edition. Each edition took 16 studies and 18 provider units. Offline
checks bound the remaining 1,793 rows to the exact manifest, partition
and line. The first HLS return was empty. Its 16 MiB allowance divided
among 180 requests could not verify the entire local file. The service
refused the read without spending a unit. A new request limited to 12
requests under the same total allowance recovered 146 items locally. The
empty journal remains in the audit count.

**Changed inputs.** Changed CDX and CDXJ indexes each retained three
records and one parent link per mode with no inferred withdrawals.
Replacing an unpinned export after the first 64 commits retained those
64 and acquired all 4,000 changed rows. A changed pinned source or a
damaged checkpoint left the same 64 intact and refused continuation.
A new version never completed an old prefix.

## Recovery, disclosure and storage

The [full-storage drill](RESILIENCE.md#recovery-on-full-storage) used a
changing watch, a 4,000-row import, a ranged original and an approved
research return. The uninterrupted and recovered snapshots each verified
20 batches, 4,004 raw links, two references to one private object and
one stored research archive. Physical file sizes can vary across runs.
The checks compare evidence, authorization and receipts within the
installation.

| Failure or change | Observed result |
|---|---|
| Full filesystems | The service preserved admissions under WAL and research-directory exhaustion. A failed raw write or batch publication left one pending delivery. Each settled once after space returned, with no reacquisition. WAL recovery delivered both records with zero duplicates. |
| Full temporary volume or inode pool | Temporary and state pressure had separate diagnostics. Inode-limited delivery recovered three watch items and two independent items. A failed snapshot published nothing. |
| Exhaustion plus process death | Each of 40 before/after boundaries filled a private 256 MiB filesystem and terminated the process. The anonymous filler was released on exit. Separate trials held the volume full across failed writes. |
| Range interruption | Checkpoints retained the flushed prefix and validator. Ignored ranges, changed validators and same-length substitutions were refused. A reader holding the published file forced a fresh stage. A 4 MiB file-size limit stopped the first 8 MiB write at exactly 4 MiB and preserved the original. |
| Lost acknowledgment | The independent receiver counted one PUT, five read checks and one acknowledgment. The native reconcile command checks the existing receipt. A conflict or an outcome that cannot be confirmed stays held. |
| Interrupted provider debit | A crash immediately after a debit left a hold. Reconciliation counted the retained unit plus two for the approved retry. The other five debit, return and release boundaries used two each. No automatic refund or new key was assumed. |
| Corrupt storage | All 22 damaged cases were refused. A legitimate pending batch survived a verified restore, and two records and both sealed results were recovered. |
| Compaction | Killing before the first commit or after 25 receipts gave the same final 53 compacted and three recent receipts across 56 runs. Savings were 38,684 and 38,710 bytes. The 57 deliveries and 113 source requests did not increase. |

The native service reserves capacity for accepted research returns and
holds an unacknowledged handoff outside the runnable set. Retiring a
completed study frees a slot while preserving its archived result,
request key and audit history. Retiring the corresponding private mission
requires a verified settlement or settled refusal. Conflicting proofs,
unresolved debits and outstanding deliveries block retirement. Tests
also exercised expiry, cancellation, pause, drain and a racing submission.
The [runbook](RESILIENCE.md) gives inspection commands and recovery actions.
Admission, worker concurrency and retained history have separate limits.

Backup and restore cover fenced databases and sidecars, external originals,
partial transfers, authority files, outboxes, private results and journals.
The recovery bundle requires an independently retained digest and a current
witness. A newer receipt, debit or revocation invalidates an old snapshot.
Restore previews bind the paths and digest. Applying one requires explicit
reconciliation and a fresh destination. The verified tree is published
atomically. Loss of the current witness still prevents unattended recovery.
Do not use another copy of the snapshot as authority.

The Milestone 11 → 12 → 11 trial resumed a legacy 8 MiB checkpoint, verified
two deliveries against one original, refused stale state and made zero
requests on rollback replay. Rollback uses compatible state or the matching
verified recovery point. Newer ledgers and approvals must be reconciled.
The older executable cannot be assumed to understand a newer active store.
Reclamation remains opt-in and protects the last good original, active or
uncertain transfers, shared references, evidence and suppression keys.
See [capacity and reclamation](RESILIENCE.md#capacity-and-reclamation).

The restricted workbook retained separate storage, delivery and research
decisions. The authorized case fetched the workbook once and projected
one cell. Checks covered nine model inputs, retained files, diagnostics
and replay. Any missing full-container grant blocked that route. Replay
and post-revocation requests both counted zero. No excerpt-only permission
was introduced. The recorded default remains rude mode. Explicit decisions
and grants still apply. Automated triggers and delegation remain opt-in.

## Recovery cost and freshness

The comparisons below use the [preserved release build](MILESTONE-12-BASELINE.md)
of `28e498a` and the candidate on the same ARM64 host. Five to nine
alternating pairs per configuration measure medians unless indicated.
The host also ran endurance trials. Timings include scheduler and fixture
overhead. Small differences should be treated as variability.

| Measurement | Milestone 11 | Candidate |
|---|---:|---:|
| 4,000-row import, tmpfs | 0.413 s | 0.419 s |
| Same import, Btrfs | 1.144 s | 1.145 s |
| Btrfs logical writes | 76.71 MB | 79.33 MB |
| Btrfs state retained | 15.98 MB | 16.35 MB |
| Btrfs restart after row 3,008 | 895 ms | 706 ms |
| Btrfs restart CPU | 0.41 s | 0.37 s |
| Btrfs restart peak RSS | 35.5 MiB | 41.5 MiB |
| tmpfs restart after row 3,008 | 308 ms | 307 ms |
| 146-item local HLS mission, tmpfs | 203 ms | 52 ms |
| Same playlist through a watch | 152 ms | 52 ms |
| Confirm the same 16,778,478 bytes, Btrfs | 3.042 s | 3.054 s |
| Logical bytes written on confirmation | 16,892,772 | 122,591 |
| Linux write accounting on confirmation | 18,456,576 | 1,507,328 |

The single-file private JSONL reader commits a cursor, byte position and
key history with each batch of up to 64 rows. Every restart pair stopped
after 3,008 commits. The candidate skipped parsing that prefix and recovered
the same rows as the uninterrupted control. The additional checkpoint
and delivery proofs cost state, writes and memory. Restart memory includes
the key history and pending deliveries. The reader still reacquires the
input and expands gzip. CSV and multi-file exports keep their existing
restart boundaries. The held-out 12,000-row trial used three pinned
4,000-line windows and matched uninterrupted delivery after both commit
and delivery interruptions.

One manual edit during an import waited about 1.13 s on Btrfs. Raising
the number of job slots from one to three alone still left 1.08 s of
delay. **Enable `--parallel-standing` for overlapping scheduled work.**
In six paired trials per medium the independent scheduled watch always
delivered before the blocked publisher was released.

| Scheduled delay past due, median / p95 | Milestone 11 | Candidate |
|---|---:|---:|
| Independent host, tmpfs | 21 / 26 ms | 22 / 26 ms |
| Shared host, tmpfs | 89 / 101 ms | 89 / 96 ms |
| Independent host, Btrfs | 61 / 88 ms | 55 / 80 ms |
| Shared host, Btrfs | 136 / 196 ms | 137 / 162 ms |

The shared host waited for the blocked response. Its pacing and concurrency
limit still applied. In these tests a synthetic FIFO held the archive
until the independent response or the shared-host wait was observed.
The elapsed delays are from the scheduled time. Edits immediately after
a poll can also wait almost one full polling interval.

The HLS reader reused pinned local bytes 144 times while preserving the
segment occurrences. Parent-first indexed reads fell from 157 to 145 per
CDX or CDXJ run. Confirmation of a published large original compares
each new authorized response against the immutable file, checks its
digest and retains the interrupted transfer boundary. All three requests
still occurred. Request pacing dominated latency. Avoiding a second
complete copy reduced logical writes by 99.3% and Linux-accounted writes
by 91.8%. A concurrent reader can still require separate staging space.

### Audit and monitoring overhead

| Read at 2,048 retained private missions | Milestone 11 | Candidate |
|---|---:|---:|
| Repeated `/health`, tmpfs | 70.53 ms | 0.123 ms |
| Repeated `/health`, Btrfs | 111.48 ms | 0.156 ms |
| First read after restart, tmpfs | 71.68 ms | 84.09 ms |
| First read after restart, Btrfs | 111.46 ms | 136.27 ms |

The old handler walked every mission directory on every request.
The new process keeps settled totals and measures the directories being
written. Retries remove and replace the measured size. The first read
rebuilds totals after a restart. That one-time scan was slower. The
median end-to-end disk trial fell from 86.91 to 75.37 s. Across six
orderings per volume, each of three builds matched the independent byte
count at 0, 256 and 2,048 jobs, after restart and after a new admission.
Replaying 2,049 keys made zero new requests. Readback verified 4,098
originals per trial. A running collector must have exclusive ownership
of its store. The live total is for operations. Verify integrity offline.

Full offline verification got more expensive. Milestone 11 had no
equivalent multi-store audit. Against the earlier Milestone 12 checker at
`6db4a00`, the median of nine pairs on Btrfs rose from 10.8 to 49.0 ms for
20 empty-search studies and from 41.2 to 400.2 ms for 120 studies with
source documents. The files and snapshot digest were identical for each
comparison. The newer audit checks the retained originals, pending
bodies and sealed results before trusting a backup. The corruption
controls justify that cost. Reserve time for a complete offline audit
when planning maintenance.

### Research slots and trigger turnover

In three consecutive cycles the same service used one research worker,
20 retained research slots and 20 private mission slots. At full capacity
request 21 returned HTTP 409 before a fetch or debit. Each burst produced
40 private records, 21 watch versions and exactly 80 metered units.
Each cycle released all 20 slots of both types. Restart and resubmission
of earlier keys caused no new study, acquisition, charge or delivery.

| Cycle | Queued | Longest wait | Drain | Research files | Cumulative references verified |
|---|---:|---:|---:|---:|---:|
| 1 | 19 | 108.4 s | 112.8 s | 2.17 MB | 61 |
| 2 | 19 | 116.7 s | 123.4 s | 4.20 MB | 122 |
| 3 | 19 | 108.4 s | 110.7 s | 6.21 MB | 183 |

Every cycle finished within 240 seconds. With publishers stopped, the
third relocated installation confirmed 60 sealed studies, 120 private
records, 63 watch versions and 240 units with zero network calls.
Capacity was reusable while history grew. Size workers for the acceptable
queue delay. Size retained slots for active jobs, reserved returns,
unretired completions and holds. Disk space must also cover the archives.

In five further pairs with 20 studies, median drain was 111.5 s on
Milestone 11 and 106.9 s on the candidate. Median delegated acquisition
rose from 6.87 to 7.94 ms and the direct mission went from 4.61 to
4.77 ms. The extra work includes durable handoff and receipt state.
The dispersion in provider delay was larger than the difference in drain.

A separate 10,839-second service trial scheduled 181 edits. The watch
delivered all on the first poll. Median time from publication to detection
was 54.0 s, with 57.0 s p95 at a one-minute interval. Median lag past due
was 87 ms with 260 ms p95. The service launched 180 approved collection
missions and 180 independently approved studies. The final edit produced
two launch-limit refusals. Twelve blocked backfills contributed 12,000
rows. Delivery and journal readback verified 12,362 raw links through
13 starts and six forced stops. The queue ended empty. Peak controller
RSS was 45,968 KiB.

## Single-host measurements

### Work admitted in a burst

These figures count delivered **items**. Each mission delivers two. The
[service benchmark](../scripts/benchmark_service.py) admits 240 missions
as fast as the local client can send them. Five alternating pairs use
the same service and global concurrency settings. Each trial warms up
once, samples completion from queue entry and checks the 240 receipts.
The four-core run uses CPU affinity on the same ARM64 machine.

| Storage | Slots | Milestone 11 items/s | Candidate items/s | Candidate completion median / p95 |
|---|---:|---:|---:|---:|
| tmpfs | 1 | 624 | 600 | 368 / 562 ms |
| tmpfs | 3 | 931 | 891 | 103 / 165 ms |
| tmpfs | 12 | 1,103 | 1,164 | 29 / 49 ms |
| tmpfs | 16 | 1,254 | 1,154 | 37 / 53 ms |
| tmpfs, four cores | 4 | 1,005 | 970 | 29 / 44 ms |
| Btrfs | 3 | 64.4 | 64.6 | 3.03 / 5.29 s |
| Btrfs | 16 | 61.4 | 66.3 | 2.79 / 4.68 s |

Startup to ready was 50.6 ms on the baseline and 50.7 ms on the
candidate. Each used 0.1 CPU seconds during 600 idle seconds. In seven
further pairs, reading `/v1/operations` after each admission reduced
candidate throughput at three slots from 1,017 to 960 items/s. That
slower submission also left fewer jobs waiting. These numbers come
from independent 120-mission trials on tmpfs.

**Cost of settlement.** To isolate a regression, the same workload ran
on both sides of the receipt change, `8184765` and `4f7fbce`. Persisting
the receipt with the acknowledgment increased logical writes by 6.0–8.2%.
On tmpfs the throughput cost was 4.8%, 4.6% and 10.5% at one, three and
eight slots across 11 pairs. On Btrfs it was 1.6% and 0.8% at three and
six slots across seven pairs. This closes a crash window where a
delivered batch could lack its resumable receipt. The assessment retains
that durability cost. The roadmap requires the same interrupted-batch
proof for any future reduction in writes.

**Storage limit.** An additional 120 missions in three paired system-call
traces cost about 11.13 SQLite WAL syncs per mission on the candidate,
against 11.12 on the baseline. Another six syncs protect the feed, raw
files and directories. WAL accounted for 66.8% of measured candidate
sync time in the larger runs. The untraced three-slot disk trial wrote
36.7 MB logically, with 337 MB charged to the process by Linux. Both
numbers include the database, receipts and delivery overhead on tiny
payloads. The benchmark uses synthetic replay. These ratios cannot
predict flash wear or write amplification for a different payload mix.
Increasing concurrency on this volume gave little additional throughput.

### Mixed service demand

With a five-second pause between batches over half an hour on Btrfs,
the baseline completed 1,980 missions and 320 studies. The candidate
completed 1,962 and 317. Both recovered from five forced stops and five
graceful restarts. When offered work continuously, three five-minute
pairs delivered median rates of 15.99 and 16.00 missions/s with about
0.19 studies/s. The baseline ranged from 15.8 to 19.4 missions/s and
the candidate from 15.5 to 16.0. These runs include an audit of every
mission original.

The separate accelerated gate verified 51,738 missions, 103,476 originals
and 695 studies in 3,600.5 s, with six forced stops, 15 open descriptors
at peak and 40,608 KiB peak controller RSS. A five-minute burst without
research verified 66,732 missions and 133,464 originals. The workloads
have different pacing, storage and evidence demands. None of the burst
rates is an admission guarantee.

### Backpressure and the observed operating range

At six and twelve offers per second, each of two 60-second disk trials
per rate and build accepted every offer. At twelve, the candidate
accepted 720 of 720 per trial and verified 1,440 records each time.
The higher steps were interrupted and the fixed-rate hour and further
contention pairs were cancelled before they started. These samples demonstrate
short-window capacity. They cannot establish a guaranteed hourly rate.

In the [concurrent pressure trial](RESILIENCE.md#preserve-research-and-watch-progress-at-the-admission-limit)
the client offered 120 bounded missions/s, a watch shared a source, and
research had one retained slot. A miss means the client fell behind and
never sent the offer. The service refused excess submissions before
admission. All accepted missions drained, all raw bytes matched and
replaying every key after restart produced no new requests or occupied
slots. Each row balances independently.

| Profile | Seconds | Offered | Verified | Queue refused | Client missed | Edits / studies |
|---|---:|---:|---:|---:|---:|---:|
| tmpfs | 180 | 21,600 | 21,600 | 0 | 0 | 2 / 2 |
| Btrfs | 900 | 108,000 | 17,441 | 80,975 | 9,584 | 14 / 14 |
| Btrfs, one CPU quota | 900 | 108,000 | 18,314 | 83,204 | 6,482 | 14 / 14 |

Every edit arrived on the first poll. Worst delay past due was 3.08 s
on disk. Each disk publisher contributed at least 278 verified admissions
in every minute, and the slowest concurrent study took 870 ms or less.
The two disk trials verified 19.4 and 20.3 missions/s under overload.
The constrained trial ran at a different time. The difference does
not establish any benefit from a tighter quota.

Before the mission accounting change, `29d3afb` verified 5,815 admissions
in the same capped scenario. The candidate verified 18,314. Total
group CPU fell from about 810 to 200 seconds. The comparable tmpfs
trial improved from 7,525 to 21,600 verified admissions. Costly health
queries had been delaying the clients. The independent measurements at
2,048 missions above confirm the change in query cost.

**Operating decision.** Keep execution on one host. The observed disk
limits depend heavily on receipt durability, storage and admission
pattern. The four-hour watch workload sustained roughly 0.49 bounded
missions/s alongside research, restarts and other work. The higher rates
require confirmation on the deployment volume. The current evidence
does not justify adding a distributed scheduler.

The separate eight-publisher retention workload completed 22 of 60
phases, retiring 2,640 of 7,200 planned studies. Its last phase reached
27,780 KiB controller RSS. The end-of-run audit and replay at 7,200
remain unverified. The smaller complete runs, including the three
20-study bursts, stand separately. In the saturation control a local
hourly limit could produce `robots_wait` with zero publisher requests.
Check pacing counters before diagnosing a remote refusal.

## Software and hardware verification

The preserved build is `28e498a`. The tested native code is `55674f0`.
The full software gate ran from the clean `a1fd15d` checkout with the same
native tree. Intervening changes strengthened qualification, including
concurrent range readback under a file-size limit. The staged ARM64 binary
has SHA-256 `fd73c94ebb1dacd8beef076f8a862f2e160d0a008fd36084688863aaaf6df531`.
Two normalized packages matched byte for byte. See the
[measurement file](MILESTONE-12-RESULTS.json) for complete revisions,
package digests, build flags, fixture hashes and software logs by digest.

| Check | Outcome |
|---|---|
| ARM64 Release, GCC 16.2.1 | 551 native cases and all six integration suites passed. Includes actual Chromium with synthetic sources. |
| Optional builds | Tokenizers 552, ONNX 557 and the combined build with PDFium 559 native cases passed. Six integration suites passed per build. |
| Python 3.11.18 | 2,194 regression tests passed. |
| Sanitizers and analysis | 551 address, undefined behavior and leak checks, four additional integration suites, 33 targeted ThreadSanitizer cases and analysis of 24 files passed. Release helpers run separately where sanitizer shadow memory exceeds the sandbox limit. |
| Inventory and quality | 192 entries preserved. 191 classified native, A15 partly native with existing Python integration. The all-native check correctly refuses that last gap. Formatting, lint and architectural checks passed. |
| Log validation | Rejected 20 damaged or inconsistent workload cases and 15 pressure-report mutations. A prefix could not pass the duration gate. |
| Install and restore | Fresh install, isolated restore, upgrade and downgrade trials passed. The optional `GHN_IMPERSONATE` transport build was unavailable. |

The physical machine was an ASUS Zenbook A14 UX3407NA, Qualcomm ARM64,
18 logical CPUs, 33.16 GB RAM, Fedora Linux 45, kernel
`7.4.0-rc6-glymur`, Samsung MZVL81T0HFLB-00BTW NVMe with Btrfs. Other
trials shared its CPU and device. This is one physical laptop.

**x86-64 compatibility.** Two cross-builds passed 51 checks each.
The [isolated x86-64 guest](RESILIENCE.md#offline-x86-64-compatibility-and-interruption)
passed 13 stages with three emulated CPUs and 2,304 MiB RAM. These
included systemd startup, restart and shutdown, 181 scheduled changes,
both trigger types, history acquisition and transfer from ARM64. Killing
the virtual machine during the second job preserved the first receipt
and recovered the two jobs with four records. The guest used a minimal
boot target with SELinux disabled.

With a real 8 MiB ext4 user quota and spare filesystem space, a WAL
write refused admission with HTTP 503. Freeing capacity allowed HTTP 201
without changing the earlier admission or receipt. With a 24 MiB quota,
an incomplete 10 MiB file resumed at its verified 8 MiB checkpoint. Two
references resolved to one original with no pending delivery. These were
`EDQUOT` trials. The physical ARM64 trials used private full volumes
for `ENOSPC`. No test exhausted the host.

## Reproduce and decide

Use the [software gate](PRODUCTION.md#qualification) with the
[preserved baseline](MILESTONE-12-BASELINE.md), then the
[resilience runbook](RESILIENCE.md) for isolation, turnover, storage,
reconciliation, contention and hardware measurements. For a new
four-hour disk run with a normal final audit, use a short, private
scratch path on a disposable test volume. Supply a staged binary, a
clean fixed checkout and the documented synthetic fixture dependencies.

```sh
umask 077
export TMPDIR=/mnt/test/gh
binary=/opt/test-stage/bin/ghimera-native
python scripts/profile_sustained.py "$binary" "$TMPDIR/four-hour.jsonl" \
  --seconds 14400 --restart 900 --interval 1 --storage-interval 1800 \
  --with-faults --trace "$TMPDIR/four-hour-tree.jsonl" > "$TMPDIR/four-hour-resources.json"
python scripts/sustained_report.py "$TMPDIR/four-hour.jsonl" --binary "$binary" \
  > "$TMPDIR/four-hour-report.json"
```

Keep the raw logs private. The measurement file separates
`four_hours.*.confirmed`, `projection_24h`, `full_log` and
`offline_end_readback`. The logs for the three disk runs retain
their incomplete status. The four-core run has its normal terminal receipt.
All profiles retain `physical_24h_passed=false`.

**Production decision.** The candidate is suitable for isolated
qualification. Continuous unattended operation remains unqualified.
Physical x86-64, Raspberry Pi, a second independent physical host,
power interruption and a full day on the intended hardware are open.
A current authority and outcome witness is still required for restore.

**Release decision.** Hold publication. No release, tag, push or deployment
was made. The [proposed Milestone 13 gates](COLLECTION-COVERAGE-PLAN.md#milestone-13--collect-efficiently-and-deliver-portable-evidence)
carry forward physical qualification, longer retention and rate trials,
verification after relocation, pressure diagnostics, write costs and
historical rescans. Keep the original hardware gate intact.
