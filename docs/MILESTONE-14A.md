# Milestone 14A · Ghimera 1.0.0 RC1

**RC1 is available for evaluation.** The [eight reproducible packages](MILESTONE-14A-RC1.json)
at `685ffbbedb970f2ad583a09a189602b407a3bce8` passed the pinned software
suite. Production and release clearance remain open. A separately
authorized Pi installation check uncovered [board extraction](#board-extraction-finding)
and [link validation](#link-validation-finding) issues that also affect
earlier versions. The local fixes are separate from RC1. Hold final
acceptance of affected workloads until corrected packages pass their
checks. The installation check cannot establish sustained performance.

| Question | Engineering result |
|---|---|
| Did the shared engine preserve evidence? | All 4,688 expected occurrences per mode. Offline verification covered originals, relationships, locations, research citations and every partition join. |
| Can a receiver work independently? | Three overlapping producers and an unrelated feed survived collector shutdown. A native reader and an independent consumer verified the compressed formats. |
| Did local storage stabilize? | Eligible local payload fell to zero after the approved drains. The final allocation fell from 33.92 MB to 1.10 MB. Protected operational records still grow. |
| Did writes meet the targets? | At equal work the Btrfs host projects 3.72 logical and 82.45 Linux-accounted GB/day. The ext4 ARM64 guest projects 3.76 and 8.12. The Linux target of 25 GB/day remains unmet on Btrfs. |
| Did acquisition recover more short-lived evidence? | Delayed publishers yielded 19 extra versions at two offers/s and 119 at six in the two-minute pilots. All eight pilots passed. |
| Does the collector need Python? | The native packages run independently. The inventory retains 191 native capabilities and the A15 compatibility exception. |
| Is the installation ready for unrestricted use? | No. Approve individual workloads, recipients, retention limits and physical targets after the deployment checks. |

Use the [measurements](MILESTONE-14A-RESULTS.json) for trial-level
inventories, counters, process boundaries, failure outcomes and input
digests. The [release notes](../CHANGELOG.md) describe compatibility.
See [the package list](#candidate-files) for the Raspberry Pi bundle.

## What was measured

The [frozen controls](MILESTONE-14A-BASELINE.md) start at
`c4a041a8f12d02496682963964711bb2025ebbeb`. A separate release build
reproduced the M13 binary. Commit `674388b` pinned expected evidence
and failure cases before implementation. The [results](MILESTONE-14A-RESULTS.json)
record the package, executable, source trees, fixture digests, resource
limits and ordering for comparisons. The code and test pin is 93 local
commits after the reference. The assessment is a separate change.

All software qualification inputs were synthetic. The native host ran ARM64 Linux
`7.4.0-rc6-glymur` with 18 logical CPUs, about 30 GiB RAM and an NVMe
Btrfs volume with Zstandard compression at level 1. Disk trials used
durable storage. CPU controls used tmpfs. Full-system emulation used
separate virtual disks. These distinctions affect write accounting
and latency. The host ran other qualification work during the campaign.
Use paired results to compare builds and use the ranges in the results
when setting margins.

Use decimal GB for traffic and binary MiB for configured capacities.
Counts, timings, byte totals and sample peaks refer to the stated tests.
Rates per hour, daily writes and the 4 TB model are extrapolations.
The tests cover all known eligible fixture editions where specified.
No extrapolation can establish ongoing integrity, physical throughput
or the number of editions a live source never revealed.

## Collection and independent readback

The exhaustive synthetic inventory was identical across modes. Counts
refer to eligible occurrences within the approved fixture. They cannot
estimate the size of an unknown live collection.

| Route | Standing | Bounded | Research |
|---|---:|---:|---:|
| WARC | 144 | 144 | 144 |
| CDX | 144 | 144 | 144 |
| CDXJ | 144 | 144 | 144 |
| Two partitioned exports | 4,098 | 4,098 | 4,098 |
| HLS | 146 | 146 | 146 |
| Published WebVTT cues | 12 | 12 | 12 |
| **Recovered / expected** | **4,688 / 4,688** | **4,688 / 4,688** | **4,688 / 4,688** |
| Distinct after overlapping archive routes | 4,400 | 4,400 | 4,400 |

The three archive routes describe the same captures. Research verified
727 direct links, including 510 in the exports. An individual export
study stopped at 256 rows, explaining the record and provider limits.
The approved partitions recovered 2,049 rows per release with 18 requests
and 18 units each. Offline verification checked 3,586 joins across
partitions. Core and archive guests repeated the inventory and read
the transferred evidence. The M13 exhaustive control was already complete.
The timing comparison below measures extra versions recovered by deadline.

### Shared destination

Three independent installations published to one synthetic destination.
Recipient-only readback retained five observations of two publisher items,
four distinct publisher versions, three original digests, five deliveries
and five links to originals. One digest may serve multiple observations
only within an approved boundary. An unrelated feed retained its bytes
and modification time. Checks included out-of-order arrival, duplicates,
gaps, conflicting ownership, withdrawals, expiry, restricted originals
and revoked scope.

In the archive integrations, each encoding independently restored 16
records with 15 original references, six citations, two bindings, one
media reference and one relationship across eleven cases. These fixtures
overlap. The counts cannot be added to the historical inventory. Separate
small-batch and bulk trials exercise both packing routes.

The [recipient contract](PORTABLE-EVIDENCE.md) defines how an external
system can discover complete batches, verify an authorized prefix and
resume from a checkpoint. Preserve producer identity and sequence when
deduplicating. Retain the original occurrence and version even when
another producer reports the same content. No receiving database is
required for this verification.

## One collection engine

The [original checklist](../NEXT-STEPS.md#the-work-in-order) covers
configuration, reader selection, optional abilities and compatibility.
The redesign separates the type of source from the name used for a
record or an authorization decision.

| Responsibility | Implementation | Verification |
|---|---|---|
| Select the reader and abilities | Typed reader registry, recipe policy and preflight | Compile the [reader catalog](../examples/readers.toml), reject incompatible settings and enforce mode boundaries |
| Read pages, rows and conversations | Shared frontier for ordinary and discovery-URL identity, grouped row commits and three forum layouts | Retain edition URLs, group originals and rollback, test numbering and comment order |
| Fetch optional material | Typed ability contexts, bounded comment batches, picture and revisit hooks | Independent budgets and checkpoints, omission and retry tests |
| Handle specialized transports | Owner/post, channel, stream, messaging and archive adapters own their cursors | Preserve access checks, prior state, exact request provenance and independent metering |
| Keep old data usable | Typed record, layout and owner checks with compatibility data | Verify 382 retained record shapes, old aliases and copied watch conversions |

The original search for direct `record_source` comparisons found 47
lines in 14 files. The final search found zero. The architecture checks
also reject reversed comparisons, literal output dispatch, misplaced
compatibility aliases and known site labels in production source and
developer scripts. Historic identifiers remain in data and test cases.
The runner fell from 2,671 to 2,068 lines and the control implementation
from 2,739 to 2,651. Reader selection, cursor ownership and retention
proofs can be tested independently.

### Adding a site

Choose a [reader by layout](READERS.md#write-a-watch-by-collector-type).
For example, Naver News illustrates the [owner and post layout](../examples/watches/owner-post.toml).
Use `owner_post` for that pattern. For a new publisher, specify its own
site ID, link captures, selectors and optional reply endpoint. Leave the
old record namespace in place when updating an existing watch.

Two synthetic sites used the same author and post number, one found by
feed and one by section. Their configured language, body, replies and
cursor keys stayed separate. The first pass wrote four records. Replay
wrote zero. Preflight refused an incompatible output, a host outside the
site and invalid mapping and discovery settings.

A synthetic harbour site reused its selectors in standing, bounded and
research collection. Each returned the same article. The private mission
used its own cursor, research retained the original response and the
standing job alone advanced to version two when its revisit came due.
For metered or dedicated protocols, research still needs an independently
approved [bounded collector](DELEGATION.md). A common reader confers no
additional permissions. Rude mode remains the recorded default, subject
to explicit source decisions, credentials and grants.

### Reader performance

The 18 reader and ability cases ran in nine alternating pairs after
one warm-up per binary. These are median wall milliseconds including
startup, relative to `210431e` before the reader refactoring. The
[results](MILESTONE-14A-RESULTS.json) include sample times, binary
digests and 30 development checkpoints. The final run used the build
from which the packaged core binary was stripped.

| Case | Before | RC1 |
|---|---:|---:|
| Pages | 15.06 | 11.39 |
| Publisher | 16.27 | 12.19 |
| Publisher comments | 10.42 | 6.29 |
| Rows | 14.42 | 11.97 |
| Ranked table | 17.31 | 12.87 |
| Board article | 14.38 | 11.06 |
| Numbered board | 14.43 | 10.85 |
| Owner posts | 17.55 | 13.98 |
| Article comments | 8.33 | 5.08 |
| Video channel | 12.94 | 9.42 |
| Video comments | 14.50 | 11.27 |
| Catalog | 11.02 | 7.59 |
| Private index | 10.48 | 7.32 |
| Messages | 470.59 | 470.52 |
| Hazard feed | 1,121.10 | 1,073.56 |
| Video details | 3,275.23 | 3,272.28 |
| AT Protocol stream | 1,178.88 | 1,094.18 |
| MTProto channels | 21,051.29 | 19,391.49 |

The small page and comment cases improved most in relative terms.
Message and video-detail times were effectively unchanged. These
figures include costs outside the readers, including process startup.
They describe whole cases and cannot isolate the cost of one function.

## What the archives preserve

[Portable v1](PORTABLE-EVIDENCE.md) remains the delivery interface.
The [archive contract](ARCHIVE.md) adds immutable row tables and an
independently anchored seal after publication. A recipient can import
them without a collector process, its state database or Python.
Each row carries its delivery identity, sequence and ordinal. Parquet also
projects the item ID and version when present. The exact UTF-8 record keeps
missing fields distinct from null, repeated values in order, nanosecond
timestamps, large integers and unrounded decimal text. The codec suite
includes a value above 2^53, signed zero and the minimum signed 64-bit integer.
Originals, media and published tracks remain byte-exact objects.

The core package handles uncompressed operation and existing gzip v1 streams.
It refuses unavailable archive configurations before collection. The archive
package adds Parquet and JSON Lines with Zstandard. Existing delivery continues
at its own pace. Small batches can wait to fill **after** v1 confirmation.
A seal covers one installation, producer, grant, destination, schema and
contiguous sequence range. Limits include 512 deliveries, 65,536 rows and
16 MiB per table, including the expanded JSON Lines ceiling. Operators
can lower these limits. A single oversized delivery stays available through
v1 and requires review before archiving. Read budgets include verification.
Time limits are cooperative at call boundaries.

### Compression and cost

These are separate synthetic imports of the same published dataset at
each size. Recipient packing reads the approved recipient. Direct packing
uses the local copy. Both verify the stored replacement independently.
The recipient column includes the original v1 stream, its exact original
links, the table and the seal. The table column excludes the seal.
Values are measured bytes.

| Rows | Format | Input | Expanded rows | v1 item gzip | Table | Seal(s) | Recipient allocation | Native packing CPU (s) |
|---:|---|---|---:|---:|---:|---:|---:|---:|
| 4,000 | v1 only | — | 7,869,349 | 364,689 | 0 | 0 | 385,024 | — |
| 4,000 | Parquet | recipient | 7,869,349 | 364,681 | 403,593 | 693 | 794,624 | 0.656 |
| 4,000 | Parquet | direct | 7,869,349 | 364,387 | 403,296 | 693 | 794,624 | 0.556 |
| 4,000 | JSONL | recipient | 7,869,349 | 364,906 | 325,571 | 693 | 716,800 | 0.609 |
| 4,000 | JSONL | direct | 7,869,349 | 364,556 | 324,924 | 693 | 716,800 | 0.500 |
| 12,000 | v1 only | — | 23,665,352 | 1,093,409 | 0 | 0 | 1,142,784 | — |
| 12,000 | Parquet | recipient | 23,665,352 | 1,093,905 | 1,193,941 | 1,521 | 2,351,104 | 1.725 |
| 12,000 | Parquet | direct | 23,665,352 | 1,094,820 | 1,195,525 | 1,521 | 2,351,104 | 2.698 |
| 12,000 | JSONL | recipient | 23,665,352 | 1,095,090 | 974,664 | 1,521 | 2,129,920 | 2.492 |
| 12,000 | JSONL | direct | 23,665,352 | 1,094,970 | 974,580 | 1,521 | 2,129,920 | 2.279 |

In the 4,000-row recipient test, Parquet saved 94.9% of expanded row
bytes and JSONL saved 95.9%. Parquet cost more space than the original
gzip here. Choose it for column access. Choose JSONL for compact small
batches. Keep v1 alone where a second representation has no value. Both
archive formats increase recipient storage for compatibility. Producer
savings come from retiring eligible local copies after proof.

A separate development sweep at levels 3, 6, 9, 12 and 16 found that
raising Zstandard from 3 to 16 reduced the Parquet table from 403,056
to 360,403 bytes and raised packing CPU from 0.520 to 1.672 seconds.
JSONL fell from 324,140 to 301,609 bytes at 0.493 to 1.682 seconds.
The production level stays at 3. No codec substitution is automatic.

The 12,000-row reader resumed publication across six deliveries. Each
encoding split at 8,000 and 4,000 rows. With the producer removed and
primary gzip item members absent, the receiver restored the two intervals
in reverse order, refused the incomplete chain and verified all 12,000
coordinates against the original bytes. The largest producer sample
was 116,616 KiB RSS for recipient Parquet. In the recipient Parquet run,
producer command totals through exit were 219,276,638 logical and
316,461,056 Linux-accounted bytes. Independent restore and verification
added 1,108,996 and 3,043,328 bytes respectively. These totals include
actual collection, storage and recovery work beyond table encoding.

A second reader used Polars 1.37.1 with PyArrow disabled and the Zstandard
1.6.0 CLI. Across both packing routes it compared the six columns, ordinal
order, original digests and reconstructed JSON bytes with the v1 members.
It read three-edition ARM64 and emulated x86-64 samples and an additional
4,000-row dataset with two references to the same original. This was a
test of independent consumption. The native offline verifier remains the
production tool for checking a seal against an independent trusted receipt.

### What may leave the producer

Retirement requires explicit approval. A verified receipt alone cannot
authorize it. The [review and apply commands](ARCHIVE.md#inspect-and-apply)
identify exactly which copies are eligible and which references block
removal. Before removal the publisher verifies restoration using fresh
recipient readback, persists intent, repeats the proof and rechecks
identity, the grant, local bytes and shared references. It synchronizes
the directory after removing the item and before removing an unshared
original. Restart can repeat an interrupted step. Stale reviews fail.

The [volume policy](ARCHIVE.md#capacity-and-recovery) reserves space
for admitted work and recovery. It counts allocated blocks and file
entries, includes SQLite and temporary files and avoids counting nested
roots twice. On dynamic inode filesystems, configure a file-count ceiling
and reserve. On a fixed pool, protect the free inode floor as well.
Pressure blocks affected acquisition while independent work and eligible
drains can proceed. Held, private, pending or uncertain records stay
protected. A publisher outage can consume the reserve eventually.
Alert before the oldest pending delivery reaches the planned outage limit.

## Keeping the local spool bounded

A single watch produced 55 large, distinct editions of one item. Each
run included five warm-up editions and ten more windows of five. The
[frozen inventory](../native/tests/fixtures/archive.json) allowed at most
8 MiB and 64 local files after each drain. Each run had 55 admissions,
55 observations, 55 receipts with original links, 55 unique delivery keys
and no paid operations. Two seeds, two encodings, both packing routes and
both clean and interrupted operation gave 16 trials. Trials repeat the
inventories. Counting repetitions as new coverage would inflate the result.

| Local observation | M13 control | RC1 with approved retirement |
|---|---:|---:|
| Allocated after warm-up, bytes | 3,874,816 | 921,600 |
| Allocated after final drain, bytes | 33,918,976 | 1,097,728 |
| Files after final drain | 116 | 8 |
| Added bytes over ten windows | 30,044,160 | 176,128 |
| Local payload files remaining after final drain | 110 | 0 |

Local allocation after each drain stayed within the limit in every trial.
The final allocation fell 96.8% against the control. **The retained payload
flattened. Protected state still grows.** The measured growth after warm-up
was 3,522.56 bytes per edition. The service keeps independent receipts,
approved identities, recovery and deduplication records. The limit has
to cover them too. Reuse free pages before considering a rebuild.

For the first seed with recipient Parquet, file lengths totaled 1,083,418
bytes at the end. SQLite reported 791,040 reusable bytes inside its files.
Counting that as newly returned disk space would overstate reclamation.
Each of the two isolated volume tests instead measured 2,990,080 bytes
returned per drain from the free-block counters, or 32,890,880 bytes across
11 drains. On the shared host the same figure is the allocation of files
unlinked. Background writers, snapshots and shared extents can affect the
actual free-space delta there.

The 16 runs peaked at 4,055,040 bytes immediately after collection.
During execution, sampled peaks were 2,781,184 bytes for state and
2,994,176 for normal output. The injected 8 MiB obstruction raised
the output peak to 11,382,784. These are separate high-water marks.
Across child processes the maximum was 48,468 KiB resident and 18 sampled
descriptors, below the 256 MiB and 128 descriptor limits. The representative
run left 33,214,464 bytes at the destination and needed another 33,120,256
for the independent restore. Recipient capacity is a separate requirement.

### Cost of a drain

These measured totals use the 55-edition recipient Parquet run on the
ARM64 host. The service writes the directory destination itself. Its
figures include that work. The offline verifier restored to an empty
directory after the collector tree was disconnected.

| Automatic operation | Logical bytes | Linux-accounted bytes | CPU (s) | Elapsed (s) |
|---|---:|---:|---:|---:|
| Acquisition, delivery, archive and retirement | 203,166,908 | 307,970,048 | 9.94 | 15.70 |
| Independent restore and verification | 32,709,947 | 60,792,832 | 1.43 | 2.30 |
| Combined | 235,876,855 | 368,762,880 | 11.37 | 18.00 |

A separate diagnostic repeated the same workload using explicit review
and apply commands. This isolates maintenance cost and includes process
startup, checks and output. Do not add it to the automatic totals.

| Explicit operation | Parquet logical | Parquet Linux | JSONL logical | JSONL Linux |
|---|---:|---:|---:|---:|
| Publish v1 | 32,999,312 | 72,982,528 | 32,999,315 | 73,601,024 |
| Review archive | 6,311 | 376,832 | 6,289 | 376,832 |
| Apply archive | 324,754 | 7,491,584 | 313,593 | 7,913,472 |
| Review retirement | 18,193 | 360,448 | 18,193 | 360,448 |
| Apply retirement | 117,182 | 11,890,688 | 117,182 | 11,608,064 |
| Producer total including setup and collection | 203,247,350 | 316,248,064 | 203,221,552 | 316,268,544 |
| Independent restore and verification | 32,709,938 | 59,973,632 | 32,709,920 | 58,892,288 |

### Sizing a 4 TB installation

These are capacity projections only. The sample rate is 55 editions
divided by 15.70 seconds of producer commands. It includes sealing and
retirement, excludes fixture generation and offline restore and works out
to 3.503 editions/s. Each edition had about 786.5 kB of source bytes
and 598,016 eligible allocated bytes. At that rate the payload entering
the collector would be about 238 GB/day. This is a deliberately large
synthetic workload. No measurement here uses the operational Pi.

Assume a decimal 4 TB disk, a 400 GB reserve, 32 MiB workspace, a year of
protected growth at the measured slope and capacity for one complete
outage. The last column is a lower bound on directory entries to inspect.

| Rate | Keep | Outage | Payload + outage | Protected growth | Total with reserve | Minimum entries |
|---|---:|---:|---:|---:|---:|---:|
| Sample | 1 h | 2 h | 22.63 GB | 389.16 GB | 811.82 GB | 75,670 |
| Sample | 7 d | 2 d | 1,629.03 GB | 389.16 GB | 2,418.22 GB | 5,448,124 |
| 1% of sample | 7 d | 2 d | 16.29 GB | 3.89 GB | 420.22 GB | 54,484 |

**Scan capacity can run out before disk space.** The seven-day full-rate
scenario exceeds the hard limit of one million reference entries. Reject
it for a single output root. The two smaller scenarios exceed the default
10,000 entries and need a reviewed `max_scan_files` with room for other
files and directories. Their projected expanded records are about 61 and
44 MB, within the default 256 MiB scan budget. Also size `max_scan_entries`
for volume traversal and allow for WAL peaks, unrelated stores, holds,
inodes and actual catch-up times. This model cannot establish sustained
inspection speed or recovery headroom. Test the selected settings on
disposable storage before enabling automatic retirement in 14B.

## Controller write cost on the ARM64 host

The [original schedule](RESILIENCE.md#estimate-writes-from-a-short-run)
allows six bounded missions and one study per wave, three active jobs
and one request at a time per host. Each run completed 20 waves, 120
bounded missions, 20 research jobs and four edits to the standing source.
It checked all six standing records, 240 mission records, 20 sealed
research archives and an empty outbox. Each service started twice, with
one forced termination and one concurrent fault cycle. After 180 seconds the
harness waited for the last scheduled observation before stopping.
Each installation used separate paths and a temporary local port.

The table shows measured service counters in chronological order. The
initial engineering control used the pinned M13 executable and the same
workload before write optimization. The six subsequent runs used the
same final harness, frozen inventory and admission limits in both arms.

| Run | Seconds | Logical bytes | Linux-accounted bytes | CPU seconds | Peak RSS KiB |
|---|---:|---:|---:|---:|---:|
| Initial M13 control | 238.996 | 10,471,345 | 235,040,768 | 2.02 | 33,468 |
| Pair 1 M13 | 239.018 | 10,405,517 | 305,287,168 | 2.12 | 39,620 |
| Pair 1 RC1 | 238.980 | 10,309,098 | 219,787,264 | 1.94 | 38,792 |
| Pair 2 RC1 | 239.014 | 10,406,199 | 229,019,648 | 1.86 | 30,504 |
| Pair 2 M13 | 239.005 | 10,447,577 | 244,371,456 | 2.08 | 28,400 |
| Pair 3 M13 | 239.053 | 10,463,961 | 236,007,424 | 1.92 | 28,572 |
| Pair 3 RC1 | 239.032 | 10,345,298 | 235,503,616 | 2.00 | 28,284 |

Each pair saw all four edits at the first poll. Median per-trial p95
detection remained about 60 seconds. Completion lag after the due time
fell from 114.3 to 76.1 ms, and p95 drain from 608.4 to 565.6 ms.
Queues peaked at six, controller descriptors at 15 and sampled private
temporary space at zero. Including the driver and fault exercises, RC1
used 9.45–9.75 CPU seconds, with peak summed RSS of 303,092 KiB and
proportional memory of 224,096 KiB across the process tree. A sum of
resident sizes can count shared pages more than once.

### Daily projections

These are **extrapolations**. Divide measured bytes by elapsed seconds
and multiply by 86,400 to estimate daily traffic at the observed pace.
Divide instead by completed waves and multiply by 7,200 to compare equal
work. Each entry gives logical and Linux-accounted decimal GB/day.

| Sample | At observed pace | At 7,200 waves |
|---|---:|---:|
| [Earlier M13 assessment](MILESTONE-13.md#what-ran-and-what-was-extrapolated) | 3.88 / 69.44 | 3.97 / 70.95 |
| Initial M13 control | 3.79 / 84.97 | 3.77 / 84.61 |
| M13 median of three | 3.78 / 88.34 | 3.76 / 87.97 |
| RC1 median of three | 3.74 / 82.79 | 3.72 / 82.45 |

At equal work RC1 used 1.0% fewer logical bytes and 6.3% fewer Linux
bytes than the paired M13 medians. The Linux reductions for individual
pairs ranged from 0.2% to 28.0%. The shorter tests assign startup and
recovery to fewer waves. The [older M13 run](MILESTONE-13.md) reached
646 waves in 7,921 seconds. RC1 still costs more on this filesystem than
that earlier Linux projection. Use the actual spread for planning.

**The logical target passed. The Btrfs Linux target missed by 57.45
GB/day at equal work.** Reaching 25 GB/day would require a further
69.7% reduction on this medium. The 3 and 10 GB stretch goals also
remain unmet here. The [guest comparison](#filesystem-cost-in-arm64-guests)
shows why the choice of state filesystem matters.

These controller samples end at the observation boundary, as in M13.
They exclude the independent recipient, post-exit audit and concurrent
fault programs. Separate mixed, mission, archive and changing-source
measurements include startup, publisher, recovery and receiver
costs where applicable.

### Where the writes come from

`wchar` counts bytes passed to write calls, including diagnostics and
pipes. `write_bytes` is the kernel's charge for storage writes. It can
include work for files the service later removes. Shared device counters
also include filesystem activity outside a collector's processes. None
of these counters measures free space or flash wear directly.

The development measurements in the results separate three effects.

* **Commit frequency.** With eight writers and 384 changes, joining
  compatible writers reduced the median number of durable commits from
  76 to 55. Linux charges went from 6,529,024 to 5,083,136 bytes and
  p95 latency from 5,398 to 4,340 µs. Without grouping the later build
  used 384 commits and 31,969,280 bytes. A single writer still commits
  immediately. There is no batch timer.
* **Page and record layout.** In the mixed layout trial, 4,096-byte
  pages with a row ID used 15,403,512 logical bytes. With 512-byte
  pages and a single primary key tree the cost was 4,635,922 bytes.
  The Linux charges were 110,702,592 and 100,216,832 bytes respectively.
  New watch databases use small pages by default. Existing ones keep
  their layout. A unique private original up to 256 bytes can share its
  queue row. Reuse promotes it to shared storage without duplicating
  the source or transferring a disclosure grant.
* **Filesystem cost.** On the host's compressed Btrfs volume, 96
  separately synchronized 1 KiB writes using `fdatasync` accounted for
  98,304 logical bytes and 6,651,904 Linux bytes on a new file. Rewriting
  an initialized file cost 11,534,336 Linux bytes. With 4 KiB writes the
  corresponding kernel figures were 7,241,728 and 27,295,744. Smaller
  payloads alone have limited leverage on this part of the bill.

The collector keeps WAL and full synchronization for watch state. It
commits compatible starts before dispatch, settles counters with receipts,
avoids unchanged updates and reads bounded queue groups. It also builds
ordered JSON arrays directly. The development serialization comparison
preserved an 834,838-byte sample exactly. These measurements explain
individual changes. They are separate from the complete cost of service
operation below.

### Receipt storage

Three alternating pairs used one core binary, 56 watch runs, 113
requests and 57 deliveries per sample. Packing receipts when the run
completes reduced their median stored size by 25.3% before maintenance.
The later compaction pass narrowed that difference to 1.8%. Readback
preserved the same decoded receipts.

| Median | Initially plain | Gzip on commit |
|---|---:|---:|
| Stored run bytes before maintenance | 163,611 | 122,220 |
| Stored run bytes after maintenance | 124,418 | 122,220 |
| Logical bytes before maintenance | 2,110,154 | 2,136,952 |
| Logical bytes through exit | 2,640,143 | 2,442,693 |
| Linux-accounted bytes through exit | 60,571,648 | 56,254,464 |
| Collection CPU seconds | 0.45 | 0.48 |
| Wall seconds through exit | 4.647 | 4.253 |
| Peak RSS in KiB | 21,472 | 21,640 |

Earlier compression added a little CPU and 26,798 logical bytes in
the initial phase. It avoided the later rewrite of those receipts.
Through exit it saved 7.5% of logical writes and 7.1% of Linux charges.

### Like-for-like mixed work

Three alternating pairs per profile used the M13 reference and RC1 on
the host Btrfs volume. Both used compressed journals and outboxes. Each
trial included eight cycles, 96 private records, eight studies, 117
requests and 98 items in the service counters. The changing profiles
delivered ten watch records and verified 14 distinct versions. The
unchanged profile delivered two watch records and verified six versions.
Both arms had matching inventories at every setting. All queues drained.

| Setting | Logical bytes M13 → RC1 | Linux bytes M13 → RC1 | Seconds through exit M13 → RC1 | RC1 p95 drain ms |
|---|---:|---:|---:|---:|
| Mixed | 4,611,983 → 4,670,131 | 106,037,248 → 102,109,184 | 4.574 → 4.254 | 552 |
| Reader pins WAL | 4,557,614 → 4,625,823 | 107,606,016 → 103,718,912 | 4.465 → 4.810 | 625 |
| Unchanged | 4,499,938 → 4,524,542 | 114,466,816 → 108,703,744 | 5.011 → 4.615 | 725 |
| Monitored | 4,606,585 → 4,676,455 | 110,120,960 → 108,941,312 | 4.773 → 5.145 | 681 |
| Native only | 4,509,439 → 4,502,985 | 115,134,464 → 109,375,488 | 4.751 → 4.303 | 559 |

Columns are medians across trials, including the median of per-trial
p95 values. Ordinary mixed work used 0.52 → 0.53 steady CPU seconds
and 28,348 → 30,064 KiB peak RSS. Time to ready was 162 → 118 ms.
Each RC1 profile had a median peak queue of six and 12–15 sampled open
descriptors. With the slow reader the median WAL peak rose from
2,985,016 to 3,070,776 bytes. Timings worsened by 7.7% with that reader
and 7.8% with monitoring. Monitoring used 0.54 CPU seconds and 38,704
KiB peak RSS on RC1. Keep sufficient disk margin for delayed checkpoints.
The [results](MILESTONE-14A-RESULTS.json) separate startup, steady
operation, drain and shutdown for every trial.

For the ordinary profile, dividing 14 versions by median through-exit
cost projects 11,018 → 11,848 versions/hour, 3,036 → 2,998 versions
per logical GB and 132 → 137 per Linux-accounted GB. The 1.3% logical
increase accompanies a 3.7% reduction in Linux charges. These short
batch rates include startup and shutdown. They cannot set a sustained
admission ceiling.

### Bounded work and synchronization

The 48-mission comparison used 98 requests and three pairs per setting.
It included startup, monitoring where specified, drain, checkpoint and
shutdown. RC1 recorded zero application writes in each post-drain idle
interval. Absolute timings reflect the local test device.

| Workers | Monitored | Items/s M13 → RC1 | Logical bytes M13 → RC1 | Linux bytes M13 → RC1 | RC1 p95 admission / completion ms |
|---:|---|---:|---:|---:|---:|
| 1 | No | 74.6 → 78.4 | 2,740,483 → 2,856,766 | 55,214,080 → 52,903,936 | 6.0 / 984.5 |
| 3 | No | 97.0 → 99.1 | 2,867,176 → 2,854,175 | 50,626,560 → 49,008,640 | 20.2 / 565.0 |
| 1 | Yes | 76.5 → 78.9 | 2,751,381 → 2,860,975 | 57,757,696 → 55,603,200 | 6.0 / 937.6 |
| 3 | Yes | 93.5 → 103.8 | 2,875,505 → 2,862,644 | 53,080,064 → 49,418,240 | 16.5 / 154.9 |

Separate system-call traces show where the changes took effect. The
monitored mixed run used 1,492 → 1,420 synchronizations, including
626 → 602 for WAL and 306 → 258 for delivery. The journal still
required 336 and research 104 in each arm. WAL writes accounted for
3,159,224 of RC1's 4,683,553 traced logical bytes, about 67%. M13
wrote 3,073,464 WAL bytes. This explains most of the logical increase
in that trace. Fewer flushes can coexist with more WAL frames.

Mixed p95 synchronization time moved from 3.625 to 2.940 ms. The bounded
trace used 733 → 682 synchronizations and 2.860 → 2.654 ms p95. Delivery
accounted for 49 of the 51 avoided calls there. Tracing affects timing.
These figures describe separate observations from the untraced medians.

### Throughput against the older control

The software gate uses an earlier M12 build, a temporary filesystem
and seven pairs of 72 missions. Its floor is 80% of the earlier build's
median at each width with matching options. Pooling the extra monitoring
and limit cases would give the wrong comparison.

| Workers | M12 items/s | RC1 items/s | Relative | M12 → RC1 logical bytes | RC1 CPU seconds |
|---:|---:|---:|---:|---:|---:|
| 1 | 733.7 | 600.1 | 81.8% | 9,705,349 → 4,533,889 | 0.23 |
| 3 | 986.0 | 854.6 | 86.7% | 9,796,218 → 4,487,095 | 0.22 |

Both passed, with little margin at width one. The earlier binary used
0.20 CPU seconds at both widths. Additional CPU work matters most when
disk latency is absent. The faster restart median of 267 ms versus
310 ms does not offset that cost during steady operation. Development
[repeats under different loads](#failures-found-during-qualification)
show material sensitivity to contention. Keep this control separate
from the durable M13 comparisons.

### Network traffic

A separate test created 24 isolated network namespaces with loopback
as the only interface. It measured traffic in both directions using one
side of the loopback counter. Adding received and sent bytes would count
each packet twice. The medians below include protocol overhead and failed
requests. These were synthetic in-host tests with disposable tmpfs stores.
No physical link or external service was involved.

| Exercise | M13 bytes | RC1 bytes | RC1 packets |
|---|---:|---:|---:|
| Mixed collection, eight cycles | 848,925 | 854,574 | 4,809 |
| S3 object reply lost | 39,386 | 39,402 | 264 |
| S3 completion reply lost | 41,571 | 41,591 | 276 |
| Remote Parquet archive and retirement | — | 131,413 | 776 |
| Remote JSONL archive and retirement | — | 124,128 | 776 |

The mixed inventory matched in all six samples. Traffic increased 0.7%.
Each version of the completion test made four successful uploads and
verified one original. RC1 sent 2,372 body bytes and read 8,126 success
bytes and 36 error bytes. Requests, headers and transport costs account
for the rest. The last two cases also interrupt sealing, retry after an
outage and prove retirement and restoration. They include the entire
scenario. They cannot establish a network cost per byte of large media.

## Filesystem cost in ARM64 guests

Each short controller comparison used the same earlier harness, a
Cortex-A76 CPU model under TCG and an independent virtual disk. The
controller restarted and recovered after termination. This comparison
isolates the controller. It omits concurrent fault suites, which ran
separately. All four entries below are **projections** in decimal GB/day.
A pair of numbers gives logical and Linux-accounted traffic respectively.

| Guest | Waves | Measured seconds | Projection at measured pace | Projection at 7,200 waves |
|---|---:|---:|---:|---:|
| ext4, M13 | 15 | 231.21 | 2.96 / 6.35 | 3.80 / 8.16 |
| ext4, RC1 | 15 | 231.58 | 2.92 / 6.31 | 3.76 / 8.12 |
| Btrfs, M13 | 14 | 230.93 | 2.79 / 56.28 | 3.84 / 77.36 |
| Btrfs, RC1 | 14 | 231.65 | 2.73 / 54.75 | 3.77 / 75.49 |

For RC1 the **observed** service totals were 7,824,716 and 16,908,288
bytes on ext4, and 7,326,175 and 146,780,160 on Btrfs. The writable
guest device recorded 89,833,472 and 291,246,080 bytes respectively,
including filesystem work and other writers. RC1 service CPU time was
38.26 and 38.33 guest seconds, with peaks of 40,268 and 40,616 KiB and
15 descriptors on both. M13 used 32.61 and 36.13 guest CPU seconds.
Emulated CPU and device figures cannot establish a physical Pi limit.

At equal work ext4 reached the Linux stretch target. Btrfs still cost
9.3 times as many Linux-accounted bytes per wave despite similar logical
totals. Packing alone cannot close that gap. For a new isolated trial
prefer ext4 for live SQLite state and measure device counters on the
target, including writes to both sides of any mirror. Preserve the
current recovery and synchronization guarantees. Keep the archive on
a separately approved durable destination and enforce retention only
after independent restore succeeds.

### Equal work on three virtual machines

The separate paired comparison used three alternating pairs in each
guest. Both arms processed eight cycles and the same inventory of
14 versions, ten watch records, 96 private records and eight studies.
An independent recipient retained five deliveries, four publisher
versions and three source digests. All results below are measured
medians. The Pi-class model had four cores and 8 GiB. The constrained
model had two cores and 2 GiB.

| Guest | Logical bytes M13 → RC1 | Linux bytes M13 → RC1 | Virtual device bytes M13 → RC1 | Seconds to exit M13 → RC1 |
|---|---:|---:|---:|---:|
| Pi-class ext4 | 4,459,704 → 4,383,323 | 9,515,008 → 9,314,304 | 46,080,000 → 44,011,520 | 44.85 → 44.21 |
| Pi-class Btrfs | 4,434,496 → 4,405,822 | 88,879,104 → 83,984,384 | 172,920,832 → 163,368,960 | 47.59 → 48.40 |
| Constrained ext4 | 4,474,992 → 4,422,579 | 9,510,912 → 9,388,032 | 45,895,680 → 45,064,192 | 46.50 → 48.65 |

Median RC1 peak memory was 40,520, 40,252 and 40,552 KiB respectively.
All three median queue and descriptor peaks were six and twelve.
Steady CPU increased from 19.16 to 20.62, 20.74 to 22.75 and 17.77 to
20.07 guest seconds. Lower write counts did not produce a uniform
latency improvement. The constrained run took 4.6% longer through exit.
Use [the physical comparison](MILESTONE-14B.md) to decide whether
storage, CPU or source timing limits each selected installation.

## Timely recovery of changing sources

Each [short pilot](RESILIENCE.md#measure-portable-delivery-under-a-changing-source)
lasted 120 seconds. One offer requested two pages from one of three
rotating publishers. The two scheduled watches added six versions.
A separate 4,000-record import and a restricted study stayed local.
Replay had to account for every admitted key with zero new requests
and zero new deliveries.

* **Independent** offers and changes used separate clocks. In the
  **after publication** profile the offer followed installation of
  both pages. Each used a 5 ms receiver delay and a 5 s outage.
* The **delayed** and **notified** profiles added 70 ms of publisher
  lag, a 30 ms receiver delay and an 11 s outage. Delayed offers became
  eligible after 95 ms. Notified offers used the after-publication
  schedule with no additional wait. The `source_ready_delay_ms` setting
  frees the worker until the configured time. It cannot extend
  the deadline, grant another read or expand authorization.

With no added publisher lag, M13 acquired the intended edition in all
480 and 1,440 reads at two and six offers/s on both schedules. With lag
and independent offers, M13 acquired the intended edition in only
29 and 155 reads. The remaining 451 and 1,285 reads observed a prior
edition before the change. Many of those observations still recovered
a distinct version from an earlier offer. After full drain M13 had
461 and 1,321 distinct bounded versions. The respective gaps were 19
and 119 versions. Keeping both measures prevents repeated older reads
from making a late collection appear current.

### Pilot results

All eight RC1 pilots passed at their requested rates. **Six offers/s**
was the highest tested passing rate for each profile. There were 3,840
admissions, 7,680 intended content reads and 36 separately identified
policy reads. Each job made exactly two content requests. There were
no client misses, refusals, wrong editions or repeated observations.
Each pilot delivered all six watch versions before the cutoff. The
longest observed watch detection time was 33.26 seconds and the largest
per-watch p95 lag after the due time was 144 ms.

In this table the first two counts cover bounded versions only. The
cutoff is measured from the original offer clock. The final column reports
the elapsed time to settle the receiver. The client sends the last offer
before the end of the 120-second interval, so a run can finish slightly
early.

| Schedule | Offers/s | By cutoff | After drain | p95 submission ms | p95 mission completion ms | p95 publication ms | Receiver settled s |
|---|---:|---:|---:|---:|---:|---:|---:|
| Independent | 2 | 480 | 480 | 65.7 | 92.4 | 1,265 | 119.887 |
| Independent | 6 | 1,432 | 1,440 | 87.0 | 116.1 | 1,129 | 120.488 |
| After publication | 2 | 478 | 480 | 52.2 | 78.8 | 1,196 | 120.601 |
| After publication | 6 | 1,434 | 1,440 | 85.7 | 116.6 | 1,191 | 120.653 |
| Delayed | 2 | 480 | 480 | 60.0 | 173.9 | 7,616 | 119.931 |
| Delayed | 6 | 1,436 | 1,440 | 42.3 | 189.9 | 7,305 | 121.023 |
| Notified | 2 | 478 | 480 | 49.4 | 83.3 | 7,888 | 120.110 |
| Notified | 6 | 1,432 | 1,440 | 96.6 | 125.5 | 6,950 | 120.700 |

On the delayed profile the gain after drain was **19 versions at two
offers/s and 119 at six**. At the original cutoff the gains were 21 and
121. With no added publisher lag, RC1 verified two fewer bounded versions
by cutoff at six independent offers/s and six fewer after publication.
Both builds reached full coverage after drain in those ordinary pilots.
The short comparisons demonstrate recovery where the delay was known.
They do not show a uniform improvement in time to publication.

### Delivery efficiency

The following **projected** rates use distinct verified versions within
each trial, including the six watch versions. The hourly figure uses
elapsed time through receiver drain. Each pair under GB gives versions
per logical and Linux-accounted decimal GB respectively. The last column
also charges the independent verifier and replay. The two builds served
the same number of offers and delivered the same number of batches.

| Delayed independent offers | Verified versions | Versions/hour | Per GB with publishing | Per GB with verification and replay |
|---|---:|---:|---:|---:|
| M13 at 6/s | 1,327 | 39,592 | 17,220 / 951 | 17,161 / 919 |
| RC1 at 6/s | 1,446 | 43,013 | 18,278 / 1,054 | 18,216 / 1,017 |

RC1 used the following resources at six offers/s with the 95 ms delay.

| Process | CPU seconds | Logical bytes | Linux-accounted bytes | Peak RSS KiB |
|---|---:|---:|---:|---:|
| Producer | 12.58 | 73,271,331 | 898,351,104 | 64,148 |
| Publisher | 2.67 | 5,841,310 | 473,174,016 | 17,380 |
| Receiver | 0.62 | 266,252 | 50,323,456 | 23,860 |
| Replay | 0.13 | 601 | 102,400 | 20,756 |
| Total | 16.00 | 79,379,494 | 1,421,950,976 | — |

Peak producer RSS across the eight pilots was 71,352 KiB. The largest
sampled queue was two and the largest sampled descriptor count was 15.
The delayed case consumed more CPU than the 11.48 seconds for M13.
At six offers/s on RC1 the delayed producer used 12.58 CPU seconds
against 7.61 for the notified producer. In particular, the [test
client](../scripts/benchmark_arrivals.py) asks for status every 2 ms
while waiting. The median queue wait increased from 13.7 to 95.9 ms.
Producer read calls rose from 742,283 to 5,977,941 with zero bytes
charged for storage reads in the delayed run. Source request counts
did not increase. Prefer a publication signal when available. Avoid
aggressive status polling during a known wait. The measured difference
includes the cost of the extra status work.

### Deliberate overload

The [fixed overload](../native/tests/fixtures/portable-load.json) supplies
60 offers/s for 30 seconds to four CPUs. Each publisher replaces both
pages every 50 ms. The three publishers together expose 3,600 eligible
versions. The receiver is unavailable for the first five seconds.
Ten additional editions from the standing watch were verified on time
in every arm. All publishers made progress. The table excludes those ten
editions and shows verified distinct versions by cutoff and after drain.

| Reference | Pair | Reference by cutoff | RC1 by cutoff | Difference | Reference after drain | RC1 after drain |
|---|---:|---:|---:|---:|---:|---:|
| Legacy | 1 | 1,518 | 1,731 | +213 | 1,579 | 1,745 |
| Legacy | 2 | 1,300 | 1,482 | +182 | 1,342 | 1,492 |
| Legacy | 3 | 1,102 | 1,333 | +231 | 1,146 | 1,345 |
| Native M13 | 1 | 1,534 | 1,432 | −102 | 1,548 | 1,444 |
| Native M13 | 2 | 1,258 | 1,479 | +221 | 1,280 | 1,493 |
| Native M13 | 3 | 1,398 | 1,376 | −22 | 1,409 | 1,388 |

RC1 gained 626 timely versions across the legacy comparisons and 97
across the native comparisons. **It improved on the legacy sender in
all three pairs and on native M13 in one of three.** The large swings
in admissions mean these runs cannot establish a consistent throughput
increase over M13. The extra trials repeat the same inventory. The
sums count outcomes for each trial independently.

The next table accounts for 5,400 offered missions per arm across three
runs. Each admission yielded two observations. Repeated observations
can have the same source version on distinct authorized runs. Each run
retained its own receipt. No logical delivery was repeated on replay.

| Arm | Client missed | Queue full | Mission capacity | Admitted | Repeated observations | First verified after cutoff |
|---|---:|---:|---:|---:|---:|---:|
| Legacy | 64 | 3,270 | 0 | 2,066 | 65 | 147 |
| RC1 vs legacy | 933 | 269 | 1,879 | 2,319 | 56 | 36 |
| M13 | 1,293 | 253 | 1,721 | 2,133 | 29 | 47 |
| RC1 vs M13 | 1,227 | 192 | 1,808 | 2,173 | 21 | 38 |

Each arm had 10,800 eligible bounded versions. A later read can still
recover the edition associated with a refused offer. The verifier
credits a version once by URL and original digest, then attributes
only **unrecovered** versions to the reason the intended read failed.

| Arm | Client missed | Queue full | Mission capacity | Replaced before read | Missing | Recovered |
|---|---:|---:|---:|---:|---:|---:|
| Legacy | 122 | 4,172 | 0 | 2,439 | 6,733 | 4,067 |
| RC1 vs legacy | 1,307 | 476 | 1,961 | 2,474 | 6,218 | 4,582 |
| M13 | 1,724 | 375 | 2,004 | 2,460 | 6,563 | 4,237 |
| RC1 vs M13 | 1,592 | 333 | 2,117 | 2,433 | 6,475 | 4,325 |

**Sixty offers/s exceeded the usable rate.** Six legacy reads matched
the offered edition. Every other read in the four arms observed a
later edition. No read returned an older one. Of RC1's 4,346 reads
against M13, 3,820 followed replacement before the client offered the
job, 140 followed replacement before the admission reply and 386
saw a change during acquisition. The [results](MILESTONE-14A-RESULTS.json)
give the corresponding timing categories for every arm. Recovering
a different valid version cannot satisfy an exact-edition request.

Across the three native pairs, the median projected rate including
the ten watch editions went from 162,041 to 173,109 versions/hour.
Median verified versions per logical GB went from 16,918 to 17,858,
and per Linux-accounted GB from 1,081 to 1,119. Charging the verifier
and replay as well gives 16,865 to 17,799 and 1,052 to 1,088 respectively.
These efficiency figures describe the surviving evidence under overload.
Do not use them to set a full-coverage operating rate.

## Faults, migration and rollback

The [upgrade procedure](PRODUCTION.md#upgrade-and-roll-back) assumes
one active owner. Stop admissions, drain and fence the old service, make
and verify a private backup and inspect both ends of the recipient
checkpoint. Use an empty installation for restore. Keep the old binary,
unit, decisions and configuration with the snapshot. Compare identities,
permissions, quotas, pending work and receipts before reopening service.
If the previous binary cannot read the new state, restore the compatible
snapshot and reconcile everything after its checkpoint. A successful
process start cannot settle an uncertain delivery.

* The M13 → RC1 → M13 test preserved watch state and quota. Both
  `watch/1` and `watch/2` worked without a rewrite. Conversion on copies
  preserved preflight and state reuse. The isolated mixed migration used
  one Python and three native producers on two volumes. It verified 14
  deliveries, including two that were deferred and later drained.
* A transfer preserved the 8 MiB resume point, two deliveries and one
  original. Native ARM64 and emulated x86-64 each checked two batches
  and one archive, followed both references and rejected substitution.
  A stale witness failed. Rollback replay made no acquisition requests.
  Relocation here used independent roots on one host.
* The restricted-workbook study retrieved the file once. Only the one
  approved cell entered the projection. Replay and execution after
  revocation made zero requests. Tests also preserved authorization
  after restore and refused mixed producers or grants in one seal.
* Directory and packed backups serve private recovery. The [portable
  archive](ARCHIVE.md) serves the receiver. A portable restore cannot
  authorize a replacement producer. Preserve the separate
  [one-use handover witness](RESILIENCE.md#cold-handover-with-a-one-use-witness)
  outside both copies. Keep the former owner fenced.

### Evidence under pressure

The 256 MiB filesystem test used real allocation failures and killed
the process immediately before and after 20 durable transitions. All 40
recovered. The metered interruptions returned two records each. A stop
after debit left one uncertain unit to reconcile. That case used three
units in total. The other five used two each. No unexplained debit
remained. Retrying an uncertain provider call blindly would have been
unsafe.

The [same fault harness](../scripts/check-pressure-cuts.sh) also
exercised the portable and private recovery paths. Each point below
has a matching before and after case. The counts describe transitions.

| Fault group | Recovered cuts |
|---|---:|
| Acquisition, delivery, metering and maintenance | 40 / 40 |
| Publication, transfer and database maintenance | 50 / 50 |
| Fenced handover | 16 / 16 |
| Processing handoff | 6 / 6 |
| Private archive and restore | 12 / 12 |
| Projection cleanup | 8 / 8 |

* Separate storage exercises filled the raw member, batch and WAL
  paths. The first two recovered without acquiring again. WAL recovery
  delivered both records without duplicates. Failed backup creation left
  no partial snapshot. Inode exhaustion with free bytes remaining was a
  distinct test. It ended with five original links, two verified snapshots,
  no pending delivery and no replay candidates.
* The new archive tests terminated processes 22 times, bracketing
  member, seal, manifest, recipient readback, acknowledgment, retirement
  intent, item removal, original removal, directory sync, settlement and
  restore. Both seeds of the separate 64 MiB exercise recovered all 55
  editions. Fault cases also cover lost grants, changed volumes, stale
  reviews, corrupted recipient data and unfinished delivery.
* Each isolated ARM64 image exercised a synthetic S3-compatible target.
  At the completion boundary it required four writes, 20 reads and zero
  repeated writes. A lost response and a failed read left the delivery
  uncertain until independent reconciliation. The [recovery instructions](PUBLICATION.md)
  explain when to hold a queue and how to verify the approved key.
  These fixtures establish behavior against the test service. Actual
  destination permissions, limits and conditional writes remain 14B gates.

## Software results at the candidate revision

All runs below used the [same source pin](#what-was-measured). Each row
is a complete build and test configuration. Counts overlap. CTest includes
the native test executable, CLI, service and integration checks.

| ARM64 build | Native cases | CTest entries | CTest wall time (s) |
|---|---:|---:|---:|
| Core | 604 | 20 | 255.55 |
| Zstandard only | 604 | 21 | 272.48 |
| Parquet and Zstandard | 604 | 26 | 335.89 |
| ONNX | 610 | 20 | 287.92 |
| Tokenizers | 605 | 20 | 237.85 |
| ONNX and tokenizers | 612 | 20 | 287.11 |
| ONNX, tokenizers and archive | 612 | 26 | 369.99 |

The offline Python regression suite passed 2,220 tests in 1,701.83 seconds.
It checked 382 record shapes. Type checks covered 249 files. The two
formatting checks covered 407 Python files and 114 collection files
respectively, with overlapping paths. Native formatting and architecture
checks also passed.

The instrumented core passed all 604 cases under AddressSanitizer,
LeakSanitizer and UndefinedBehaviorSanitizer. ThreadSanitizer passed
59 selected concurrency checks. Static analysis covered 88 files.
The candidate summary and the archived qualification inputs match
the source, tests and script trees of the frozen revision.

| Stress profile | Measured seconds | Bounded missions | Research | Restarts | Kills | CPU seconds | Peak RSS KiB |
|---|---:|---:|---:|---:|---:|---:|---:|
| Burst | 300.24 | 64,470 | 0 | 4 | 2 | 307.29 | 32,608 |
| Accelerated mixed | 540.66 | 7,770 | 105 | 2 | 1 | 46.05 | 37,176 |

The shortened setting was `GHIMERA_ENDURANCE_SECONDS=540`. Both stress
profiles peaked at 15 descriptors. The burst exercised 128,940 originals
and the mixed profile 15,540. A separate 220.079-second controller run
completed 18 waves and four edits with one concurrent fault cycle.
The p95 lag after a due time was 39.8 ms, the p95 detection delay was
59.93 seconds and p95 drain took 175.5 ms. The temporary filesystem used
for these controls makes its Linux disk charges unsuitable for sizing.

A separate archive build with address, leak and undefined behavior
sanitizers passed 15 publication cases and eight integration tests.
The integrations ran for 371.67 seconds, including the 12,000-row split.
The installed Arrow and Parquet libraries were external release builds.
The sanitizer result applies to the instrumented Ghimera code.

### Full-system x86-64 compatibility

Each emulated x86-64 guest booted the matching Fedora build and ran
13 scenarios. They exercised the packaged service under systemd, quota
and inode pressure, interruption, recovery, relocation, evidence transfer,
historical readback and [scheduled turnover](../native/tests/fixtures/resilience-scheduled.json).
The guest fixture driver uses Python. It is separate from the installed
service.

In each schedule the watch retained its initial version and 181 edits.
The two independently approved triggers processed 362 events, launched
180 collection missions and 180 studies and refused their final launches
at their configured limit. Twelve overlapping historical jobs added
12,000 rows. All 12,362 links to originals verified offline. The final
audit required zero pending events and zero pending delivery. Each
guest used 13 service starts and six forced terminations.

| Guest | Scheduled workload (s) | Collector CPU (s) | Peak RSS (KiB) | p95 due lag (ms) | p95 detection (s) | p95 settlement (s) |
|---|---:|---:|---:|---:|---:|---:|
| Core | 10,889.74 | 279.47 | 56,652 | 195.1 | 56.11 | 10.17 |
| Archive | 10,849.84 | 168.06 | 72,728 | 90.0 | 55.74 | 10.30 |

The timings describe emulated execution, including real scheduled waits.
Each edition required one poll. Controller storage in this trial returned
zero charged write bytes. Use the separate durable filesystem measurements
for traffic estimates. The two guests experienced different host loads.
Their CPU totals cannot establish the cost of enabling archival.

Two earlier preflight attempts on a previous revision exceeded the
ten-second export wait under concurrent compilation. The final runs
reserved CPU capacity and kept the original deadline. Only the two
complete runs contribute results. Readback verified the guest logs and
input hashes, transferred evidence and all 3,586 historical joins per
build against the ARM64 export.

### Native runtime and optional integrations

The [capability inventory](../NEXT-STEPS.md) contains all 192 entries.
191 have native implementations, counting explicitly enabled native
libraries. [A15](../CHALLANGE-HANDOFF.md#what-remains-open) remains
partial. The existing optional Python recovery integration remains
available separately. None of the six standard native packages requires
Python, a virtual environment, the compatibility worker or a Python
shipping process.

The main packages leave local inference libraries out. C41 supports
the configured native ONNX contract with `GHN_ONNX` and tokenizer JSON
with `GHN_TOKENIZERS`. C42 uses `GHN_TOKENIZERS` with supported native
safetensors layouts. The test matrix exercises these optional source
builds. It does not make arbitrary serialized application objects loadable.
Verify model identity, browser, OCR and document dependencies separately
for the intended site profiles. The [Python compatibility distribution](PRODUCTION.md#python-compatibility-distribution)
is version `1.0.0rc1`. Its wheel and source distribution were built twice.
Four entry points were checked. Python remains a development and legacy
runtime dependency for those workflows only.

### Failures found during qualification

* The first report reader rejected a longer recovery log after the suite
  added cuts around original sync and acknowledgment. It now checks the
  exact set of transitions in both storage modes and requires the reader
  rollback checks. Removing any one of the eleven outcomes fails validation.
* Two development x86-64 guest runs exceeded a ten-second acquisition
  deadline under concurrent builds. The final guest runs used separate
  CPU sets and retained the original deadlines. The service comparison
  failed its 0.80 floor twice at width one. The ratios were 0.764
  with up to sixteen concurrent compile jobs and 0.782 during another
  five-job build. A separate run of the same binary during a build pause
  measured 0.815 and 0.929 at widths one and three. These controls show
  sensitivity to other work. They cannot establish a single cause. The
  final check uses a fresh build and the original throughput floor.
* A temporary directory became a symlink during a 4,000-row test.
  Publication refused it. The relocated source matched the frozen bytes.
  A repeat of all 26 integrations in a private workspace passed. A
  subsequent clean build of the final revision encountered a truncated
  assembler temporary and failed to link the test binary. The failed
  build was set aside. A new build with a private compiler directory
  resolved all five missing local symbols. No output from the failed
  directory was packaged.
* A completed HTTP response could expose EOF before the service freed
  the connection slot. With a one-slot listener, 5,119 of 5,120 immediate
  sequential requests succeeded. The service now marks the handler done
  before closing and joins it before slot reuse. The final build completed
  all 32,768 requests and still refused a connection above capacity.
* In the isolated S3 test, killing the launcher could unblock a reply
  while the publisher was still active. The queue recorded an uncertain
  outcome and scheduled a retry. The harness now waits for the publisher
  pipe to close and proves its interrupted sending checkpoint before
  releasing the lost reply. It still requires a failed read, an explicit
  reconciliation, exact readback and no second upload.
* One sandboxed run lost permission to sample the child process's open
  files. The complete matrix was repeated with access to child counters.
  All nine earlier completed cases and the partial tenth are excluded.
* An additional unpack check used an empty environment and omitted
  `QEMU_GUEST_BASE`. User-mode emulation of the x86-64 archive binary
  on a high-address ARM64 host failed at startup. Repeating with the
  [build script's address setting](../native/tools/build-x86_64.sh)
  passed on the unchanged packages. This setting applies only to
  user-mode emulation.
* The additional Debian unpack check initially used a mount point
  directly under a read-only root. The container refused to start.
  Using a private temporary filesystem for the mount points allowed
  verification and restore with the system image still read-only.

Preflight attempts are retained as diagnostic evidence. Only the pinned
revision supplies the qualification totals.

## Candidate files

The full handoff is under `dist/ghimera-1.0.0-rc.1/`. A separate
`dist/ghimera-1.0.0-rc.1-pi-arm64/` contains the identical Debian 13 ARM64
archive tarball with its system requirements and optional compatibility
wheel. Keep the full directory with its `SHA256SUMS`, notices, build
input inventories, example streams, offline checkpoints and verification
material. Compare the full hashes with the [RC1 manifest](MILESTONE-14A-RC1.json)
from the separately retained assessment. The table uses prefixes for
identification only.

| Linux target or distribution | Variant | Package bytes | SHA-256 prefix |
|---|---|---:|---|
| ARM64 Fedora 45 | core | 7,154,412 | `6fabd445c7a3e5b6b9` |
| ARM64 Fedora 45 | archive | 28,655,983 | `8794627e94165c8458` |
| x86-64 Fedora 45 | core | 7,348,740 | `ed19adec9c61177336` |
| x86-64 Fedora 45 | archive | 30,207,944 | `2ec3ed9f6ba0ea3de8` |
| ARM64 Debian 13 | core | 7,369,085 | `f4ac3be9ffd51e6b84` |
| ARM64 Debian 13 | archive | 28,868,342 | `f58e546ce7c4d4e14c` |
| Python compatibility | wheel | 703,881 | `e821e52bcf09b233b0` |
| Python compatibility | source | 4,776,105 | `d3f945afb9916be18b` |

All eight files matched across two builds each. The [production guide](PRODUCTION.md)
covers build flags, preflight, system libraries, service accounts and
rollback. Read the [release notes](../CHANGELOG.md) before reusing a
store. Each native archive contains its own file inventory. Select the
matching distribution and architecture. Check the tarball before extraction,
then check the internal inventory and run `ghimera-native version`. Use
the archive variant when configuring compressed tables or retirement.

The four ARM64 image tests recorded 280 and 384 process starts on the
Fedora core and archive paths, and 280 and 385 on Debian. These counts
include upgrade controls. The images contained neither a Python interpreter
nor a Python library. Each archive image restored both encodings through
both packing routes. Each image refused 23 invalid private backup cases.
The x86-64 builds also ran 31 filters with 77 case executions per build
under user-mode emulation. Filters can overlap.

A separate fresh unpack of each archive package restored the two
[documented streams](ARCHIVE.md#try-the-receiver). All three packages
reproduced every original and completion byte and the same final checkpoint
for each stream. An independent consumer checked the supplied sample
seals and records. The native verifier uses the trusted seal supplied
by the operator. Keep that trust anchor outside the writable recipient.

The unpack checks also validated all three [example watches](../examples/watches/)
on each target. All six packages produced the same three effective
configuration digests and site lists, including the `owner_post` example.
The [manifest](MILESTONE-14A-RC1.json) lists the file digest separately
from the effective digest of each recipe.

## Deployment limits

* **The storage target depends on the filesystem.**
  On the tested Btrfs setup, deletion and compression do little to reduce
  the kernel cost of many small durable commits. Confirm the actual
  filesystem, checkpoint cost and device counters on each target.
  Reserve capacity for protected state, outage growth and verification
  workspace even when payload retirement is enabled.
* **A publisher can replace material between approved reads.**
  A scheduled request can also arrive before a new edition is
  visible. Use known publication times or an approved readiness delay
  where available. The passing short-run rates apply to the measured
  workload. They cannot guarantee recovery of unseen live editions.
* **Check the library list for each build.**
  Existing integrations may use a private sender, a legacy inbox or a Python
  worker. A package upgrade preserves those contracts. Moving the same
  spool to a new delivery format requires separate authorization and
  verification. A grant for one service cannot fill a gap in another.
* **A rejected batch stays pending.** Ambiguous effects, corrupted archives
  and missing authorization require investigation. Preserve the original
  receipt and the bytes it names. Keep a verified backup off the machine
  and reconcile all activity after its checkpoint before restoring service.
* **Physical qualification remains open.** The guest tests cannot establish
  flash wear, power-loss behavior, thermals, sustained rate or service life.

### Board extraction finding

An article with a valid account and a parenthesized nickname containing
only whitespace can cause the `bbs_article` reader to submit an empty
`author.name`. The sink correctly refuses the entire group before
committing its delivery and conversation state. This also affects the
legacy spelling of the same reader. An `extraction_failed` refusal
for this field can therefore exclude valid text and replies. Alert on
that condition even when the watch itself reports completion. Keep
the receipt and any retained originals. No count of affected live
editions is inferred from refusal counts.

A separate local correction, `a1c477305559eafaf03859e9e9da47f34df50422`,
omits only the absent optional display name in the external record.
It retains the ID, handle, account scope, post data and original bytes.
The same synthetic input yielded zero deliveries on RC1 and all three
expected records after correction. The directory sink returned the
original page byte for byte. A second request created no duplicate.
An explicit blank name still failed schema validation. The correction
passed 22 focused native cases, including seven checked with address,
leak and undefined behavior sanitizers. These checks used synthetic
fixtures and are outside the pinned RC1 results.

Keep RC1 unchanged. Before clearing this defect for deployment, verify
the separately identified corrected build, repeat the affected workload
checks, and reconcile previously refused material under the original
permissions and limits. Check both repeat discovery and recovery from
retained originals. Report any unavailable editions as gaps. A passing
synthetic reproduction cannot prove historical recovery.

### Link validation finding

A raw Unicode space immediately after the scheme and double slash can
make a published hostname invalid. RC1 filters ASCII spaces but may
include this malformed link in `watch.links`. A strict recipient can
reject an entire batch on that field. Preserve the batch, key, receipt
and backup. Check the recipient before any reconciliation. A new parser
cannot repair a previously sealed batch. Never change its bytes or
acknowledge an unconfirmed delivery.

The separate local correction `ccae6a3ad1a0d5c213e2fad102f77fbc08a2b96e`
filters malformed hostnames from link metadata, splits plain-text URLs
at Unicode whitespace and keeps the original label and body. A controlled
check covered ten whitespace characters, multilingual hosts and paths,
valid percent escapes and adjacent URLs. The shared decoder matched the
prior implementation on every valid Unicode scalar and 100,000 additional
deterministic byte sequences.

Both corrections are on `fix/collection-whitespace`. They are excluded
from the RC1 packages and results manifest. The combined ARM64 archive
test executable passed 607 native cases. The first run placed Chromium's
control sockets under a long build path and failed three browser cases.
The same binary passed the entire suite with `TMPDIR=/tmp`. Seven
focused sanitizer checks passed on the combined code. Before clearing
the link defect, check both HTML and plain-text assertions through the
intended recipient, confirm original-byte recovery and require an
explicit disposition for each pending batch.

## The 14B approval boundary

The [14B plan](MILESTONE-14B.md) and [monitoring contract](QUALIFICATION-WINDOW.md)
describe the next decision. The owner separately authorized a limited
Pi replacement and live installation check. Its approvals apply to that
installation only. Its operating records stay with the operator. They
are excluded from the synthetic software results, projections and
endurance evidence. No release or wider deployment follows from it.

The core and archive rehearsals each recorded 16 samples over 15.002
seconds. Maximum gaps were 1,002 and 1,005 ms respectively. Each verified
delivery from all three modes and checked three local records and one
receipt. The verifier refused 14 invalid core reports and 13 invalid archive
reports. The fixed inode pool had an additional reserve check. The cases
included joined runs, gaps, changed approval, a different build, counter
regression, missing local audit, insufficient load and recipient mismatch.
The reports record unobserved editions as unknown. Neither a physical
pass nor deployment approval can result from rehearsal.

1. Match the exact manifest, scope, permissions, hardware, filesystem,
   workload, quotas, retention floors and independent recipient checkpoints
   to a signed-off run card. Use separate identities, volumes, outputs,
   budgets and stop contacts. Keep established production traffic outside the trial.
2. Rehearse backup, fencing, receipt reconciliation, rollback and
   independent restore. Use isolated disposable targets for destructive
   tests, including actual power loss, second-host takeover and production-
   scale turnover. Qualify the selected destination and its readback.
3. Record continuous activity on the approved physical Linux server and
   Raspberry Pi. Retain the one-hour timing profiles, four-hour paired
   comparison, 17-hour constrained trial and at least 24 continuous hours
   on each target. Separate known inventories from unobservable changes.
   Confirm the minimum eligible work, polls, backlogs, end-to-end
   delivery and storage limits against the approved run card.
4. Stop and isolate on unsafe capacity, workload or authority drift,
   evidence mismatch or unprovable delivery. Keep logs and protected
   state, reconcile against trusted recipient checkpoints and restore
   only after confirming one owner. A changed package needs new software
   qualification. Do not join runs across a gap or count a short synthetic
   run as endurance evidence.
