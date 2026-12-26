# Native collection benchmarks

## Milestone 6

ARM64 Linux on an ASUS Zenbook A14, synthetic replay, system curl, Release.
The comparison used Milestone 5 commit `f0cdb33` and the Milestone 6
lightweight package built at `ef0d478`. Other qualification processes ran
on this development host. Each row gives the median of paired trials.
The service fixture checks two delivered items per bounded mission.

### Btrfs storage

Fresh state now initializes and upgrades the SQLite schema in one
transaction and uses 2 KiB pages. An identical control value skips the
update. Existing databases retain their page size. The four-pair selection
trial compared the baseline with fresh 1 KiB and 2 KiB files. At one slot,
1 KiB pages used 10,944 write calls and delivered 60.9 items/s. With 2 KiB
pages the process issued 8,964 calls and delivered 64.7 items/s. At three
slots the rates were 68.3 and 71.2 items/s respectively. The 1 KiB
alternative used less space but had more calls and lower throughput.

A separate seven-pair trial used the packaged build, 72 missions per
sample and a 0.5 second idle interval. Service readiness is polled every
50 ms. Peak memory and process I/O refer to the controller. State size
includes sidecars while the service is up.

| Slots | Build | Ready ms | Items/s | Submit p95 ms | CPU s | Peak KiB | State bytes | Startup writes in bytes | Workload writes in bytes |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | M5 | 151.0 | 66.89 | 6.16 | 0.83 | 27,652 | 4,931,681 | 4,313,088 | 106,582,016 |
| 1 | M6 | 50.7 | 68.26 | 5.96 | 0.82 | 27,732 | 2,773,195 | 446,464 | 98,643,968 |
| 3 | M5 | 151.0 | 75.31 | 26.96 | 0.63 | 35,880 | 5,042,368 | 4,329,472 | 108,769,280 |
| 3 | M6 | 50.6 | 75.48 | 26.31 | 0.61 | 30,920 | 2,785,423 | 479,232 | 95,121,408 |

At three slots the WAL fell from 4,148,872 to 2,082,392 bytes. Controller
write calls increased from 8,397 to 9,061. Process write bytes fell
12.5%. The results include filesystem and durability costs. Device-level
write amplification and SD-card lifetime remain unmeasured.

### Memory-backed storage

With 72 missions and nine pairs, one-slot throughput rose from 1,042 to
1,096 items/s. Three slots fell 4.6% from 1,440 to 1,375 items/s.
Polling operations on every admission gave 1,023 and 1,340 items/s.
Enabling shared limits gave 1,066 and 1,434 items/s. To investigate the
decrease, a second trial used 192 missions and 31 pairs with the same
CPU affinity. One slot went from 874.8 to 880.4 items/s. Three slots went
from 1,096.7 to 1,123.3 items/s, with p95 submission time falling from
2.455 to 2.308 ms. The slowdown did not persist on the larger workload.
Background load and job count affect these short trials.

Across 13 cold fixtures with 21 alternating pairs, median times ranged
from 6.9% faster for trigger transactions to 1.4% slower for catalog
composition. Research admission moved from 92.87 to 94.02 ms.
The [qualification report](MILESTONE-6.md) covers endurance and failure tests.

```sh
TMPDIR=/path/on/test/volume taskset -c 4-11 python scripts/benchmark_service.py \
  OLD/ghimera-native PACKAGE/bin/ghimera-native --count 72 --pairs 7 --idle .5 --min-relative .8
taskset -c 4-11 python scripts/benchmark_service.py OLD/ghimera-native PACKAGE/bin/ghimera-native \
  --count 72 --pairs 9 --monitor --limits --idle .25 --min-relative .8
taskset -c 4-11 python scripts/benchmark_service.py OLD/ghimera-native PACKAGE/bin/ghimera-native \
  --count 192 --pairs 31 --idle .1 --min-relative .8
taskset -c 4-11 python scripts/benchmark.py NEW/ghn_tests --baseline OLD/ghn_tests --runs 21
```

## Milestone 5

Native AArch64 Linux, GCC 16.2.1, Release, system curl. Compared Milestone 4
`49f476c` with `ceacec7` on the same host. Synthetic fixtures only. Other
qualification jobs ran concurrently. This is a development host measurement.
There are no physical Pi timings here.

### Service throughput and overhead

```sh
python scripts/benchmark_service.py OLD/ghimera-native NEW/ghimera-native \
  --count 72 --pairs 7 --idle 0.5 --limits --monitor --min-relative 0.8
python scripts/benchmark_service.py BEFORE_CACHE/ghimera-native NEW/ghimera-native \
  --count 72 --pairs 9 --all-limits
python scripts/benchmark.py NEW/ghn_tests --baseline OLD/ghn_tests
```

Each service trial warms up with one mission and admits 72 missions yielding
144 items. Alternate trial order. Each cell below is a median over seven
trials. Submission includes a synchronous operations poll in monitoring rows.
CPU and peak RSS measure the parent controller. The ready signal uses a
50 ms polling interval. Idle sampling over half a second has limited resolution.
State occupied about 4.9–5.1 MB per trial. The temporary filesystem reported
zero block writes. Those results cannot estimate persistent storage wear.

| Slots | Build and option | Items/s | Submit median ms | Submit p95 ms | CPU seconds | Peak KiB |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | M4 | 921.9 | 0.449 | 0.951 | 0.17 | 28760 |
| 1 | M5 default | 943.9 | 0.473 | 0.937 | 0.16 | 28964 |
| 1 | M5 shared limits | 893.9 | 0.492 | 1.004 | 0.17 | 28920 |
| 1 | M5 monitoring | 1003.4 | 0.844 | 1.359 | 0.17 | 29104 |
| 3 | M4 | 1216.1 | 0.558 | 1.325 | 0.17 | 37040 |
| 3 | M5 default | 1199.6 | 0.553 | 1.568 | 0.17 | 36868 |
| 3 | M5 shared limits | 1228.6 | 0.809 | 1.802 | 0.17 | 36616 |
| 3 | M5 monitoring | 1101.1 | 1.329 | 2.589 | 0.17 | 37128 |

Median readiness was 50.5–50.6 ms using the 50 ms poll. Each group recorded
a median 0.00 CPU seconds idle at the sampling resolution. Default throughput
changed by +2.4% with one slot and −1.4% with three. The three-slot p95
submission time increased by 0.243 ms in this sample.

A full operations poll per submission roughly doubled median submission
latency. Poll at a fixed interval. Shared admission added work on the
controller, including active scope checks. Nine interleaved comparisons with
the pre-cache build `b9dc6ff` measured 642 to 784 items/s for one slot and
1088 to 1110 for three. Median controller CPU fell from 0.25 to 0.20 seconds
for one slot and remained at 0.19 seconds for three. Only the immutable
revision footprint is cached. Every admission still checks current limits.
The 80% throughput floor is a coarse regression signal. Differences between
experiments show why small speedups should be treated as provisional.

The combined workflow at `523dc37` repeated the 72-mission trials with
a one-second idle interval and the staged runtime. Default medians at one
slot went from 717.9 to 731.9 items/s and at three from 1,018.7 to 981.5
items/s. The three-slot p95 went from 2.372 to 2.444 ms. Parent CPU medians
were unchanged at 0.21 and 0.19 seconds respectively. Both widths passed
the 80% gate. Compare pairs within a run. The absolute rates vary across
runs on this host.

### Larger queue and persistent storage

With 192 missions per trial and CPU affinity 4–11, an 11-pair run during
the Btrfs measurement showed three-slot throughput down 12.0% (1,296.3 to
1,140.7 items/s). The p95 submission time improved from 2.323 to 2.169 ms.
After the Btrfs test finished, 31 alternating pairs with the same affinity,
default settings and 0.1 s idle measured 1,312.4 to 1,303.5 items/s (−0.7%).
The p95 was 2.227 to 2.224 ms. One-slot medians were 817.8 to 864.0 items/s.
Other qualification processes continued. The larger drop did not reproduce
consistently. The throughput gate compares uninstrumented defaults at both
widths. Monitoring and limits are separate measurements.

The seven-pair Btrfs trial used the same 72-mission recipe with `TMPDIR`
on the workspace volume. Each row is the median of seven trials. The
pre-replacement binary predates the atomic writer consolidation.

| Slots | Build | Items/s | Submit p95 ms | CPU s | Parent write bytes |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | M4 | 63.0 | 6.49 | 0.78 | 106,352,640 |
| 1 | M5 before writer change | 61.8 | 6.11 | 0.77 | 103,608,320 |
| 1 | M5 | 63.2 | 6.61 | 0.78 | 105,328,640 |
| 3 | M4 | 69.6 | 22.50 | 0.66 | 107,335,680 |
| 3 | M5 before writer change | 68.3 | 28.80 | 0.67 | 107,679,744 |
| 3 | M5 | 67.7 | 20.37 | 0.68 | 105,787,392 |

The host's Linux process I/O counters show about 105 MB written to retain
about 5 MB of state for 72 very small jobs. SQLite journaling, metadata,
staging and durability boundaries matter on this workload. The counters
cannot establish device-level write amplification. Preserve synchronization
and measure physical storage wear before setting an SD-card workload budget.

```sh
taskset -c 4-11 python scripts/benchmark_service.py OLD/ghimera-native NEW/ghimera-native \
  --count 192 --pairs 31 --idle 0.1 --min-relative 0.8
TMPDIR=/path/on/test/volume python scripts/benchmark_service.py \
  OLD/ghimera-native PREVIOUS/ghimera-native NEW/ghimera-native \
  --count 72 --pairs 7 --idle 0.5 --min-relative 0.8
```

### Cold synthetic tests

Each trial launches a new process with fixture setup and SQLite where used.
The table gives medians in milliseconds across 21 pairs after warmup.

| Test filter | M4 | M5 |
| --- | ---: | ---: |
| `one_page_collector` | 15.53 | 15.57 |
| `records_resume_capped` | 15.54 | 15.35 |
| `mixed_index_and_listing` | 20.33 | 20.36 |
| `pictures_are_decoded` | 156.95 | 152.10 |
| `youtube_comment_visits` | 14.93 | 14.86 |
| `retained_publisher_comment_scans` | 8.95 | 8.95 |
| `naver_html_comments` | 6.08 | 5.70 |
| `a_revisit_reads_only_new_posts` | 15.46 | 14.73 |
| `inline_comments_resume` | 17.11 | 17.14 |
| `research_keeps_mapped_comments` | 14.83 | 14.93 |
| `profile_catalog_composes` | 10.49 | 10.35 |
| `profile_trigger_transactions` | 13.46 | 13.15 |
| `profile_research_admission` | 89.33 | 90.12 |

An earlier comparison against the first cache implementation found a
10.1% increase in the inline comment median. A 61-pair
repeat reversed the sign, while Naver comments rose 12.6% on that repeat.
A further 101 pairs pinned to the same CPU measured 11.874 to 11.909 ms
for inline comments and 3.996 to 4.015 ms for Naver. Neither slowdown
reproduced under fixed placement. Keep monitoring on target hardware.

### Forum growth

A two-pass synthetic forum watch with 1,503 candidates exercises growth
selection across multiple database batches. Both binaries used the same
fixture. Across 21 alternating pairs on CPU 5, `forum_growth_retains`
fell from 152.21 to 115.54 ms median wall time (24.1%). Median process CPU
fell from 151.32 to 114.74 ms. Peak RSS was similar at 23,672 and 23,784 KiB.
The implementation in `9aec4cc` replaces repeated candidate lookups and
sorting the full eligible set with indexed batches and a bounded heap.

## Milestone 4

ARM64 Linux, Release builds. The baseline is Milestone 3 at `18f1086`.
The final native build is `b3494be`. The trials use synthetic data and local
temporary storage, with other tests running during some samples.

### Long-lived service

Run from the repository root after [setup](FINISHING.md). Use paths to
separately built executables. The optional middle build here is `bb70f96`,
immediately before the scheduler change.

```sh
python scripts/benchmark_service.py "$baseline" "$before_wake" "$current" --count 36 --pairs 5 --monitor
python scripts/benchmark.py "$current_tests" --baseline "$baseline_tests" --runs 21
```

Each service sample starts a fresh collector with three fixture workers.
Following a warm-up mission it submits 36 two-item replay missions and
waits for all 72 items to settle. The script checks every delivery count.
It alternates binary order and reports startup separately. The numbers
below are medians of five samples. Submit latency includes HTTP and, in
monitored rows, an extra request for the entire operations report.

| Collection slots | Build | Ready ms | Submit ms | Items/s | CPU s | Peak KiB | State bytes |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1 | M3 | 50.73 | 0.573 | 184.9 | 0.12 | 28,268 | 4,773,195 |
| 1 | Before wake | 51.13 | 0.585 | 184.5 | 0.13 | 28,832 | 4,777,317 |
| 1 | M4 | 51.59 | 0.600 | 764.7 | 0.08 | 29,052 | 4,744,348 |
| 1 | M4 monitored | 50.65 | 1.116 | 763.4 | 0.09 | 27,628 | 4,773,200 |
| 3 | M3 | 51.13 | 0.848 | 501.4 | 0.10 | 35,652 | 4,769,031 |
| 3 | Before wake | 50.67 | 0.842 | 541.5 | 0.10 | 35,828 | 4,769,062 |
| 3 | M4 | 50.74 | 0.794 | 980.5 | 0.09 | 36,676 | 4,752,558 |
| 3 | M4 monitored | 52.34 | 1.592 | 910.1 | 0.09 | 37,060 | 4,769,077 |

The controller used to learn of completion at the next incoming request
or after a 100 ms poll timeout. The benchmark polls health at 10 ms
intervals, which already shortens that delay. A completed task now makes
its future ready and signals an event descriptor. The controller settles
the receipt and can immediately run another job. The existing concurrency,
pacing and recovery rules still apply. Throughput rose 4.14 times at one
slot and 1.96 times at three slots. Aggressive monitoring cost about 7%
at three slots. Poll at operational intervals instead of once per admission.

Ready time includes the fixture's 50 ms polling interval. CPU and peak
memory cover the collector process only. CPU uses Linux clock ticks. State
bytes include the warm-up and files in the state directory at settlement.
The temporary filesystem did not record physical writes in process counters.
These numbers do not establish flash endurance, network throughput or
Raspberry Pi performance. Repeat on the intended machine and storage.

### Cold fixture medians in milliseconds

The first four measurements are seven-run snapshots at the start, after
live activation, after reader integration and after operations controls.
The fifth includes onboarding. The last columns use alternating binaries
after warm-up with 21 measured runs each. Each invocation checks that a
single test passed. Timing includes startup, fixtures and temporary databases.

| Fixture | Start | Live | Readers | Controls | CLI | Paired M3 | Paired M4 | Delta |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `one_page_collector` | 16.53 | 11.22 | 14.95 | 12.58 | 15.27 | 12.42 | 12.26 | -0.16 |
| `records_resume_capped` | 12.60 | 12.96 | 12.32 | 12.33 | 15.29 | 12.02 | 11.81 | -0.20 |
| `mixed_index_and_listing` | 18.19 | 20.28 | 15.13 | 16.27 | 19.29 | 15.54 | 15.82 | +0.28 |
| `pictures_are_decoded` | 162.68 | 179.23 | 149.30 | 139.61 | 150.52 | 145.80 | 141.63 | -4.17 |
| `youtube_comment_visits` | 10.94 | 11.02 | 11.92 | 11.00 | 11.54 | 11.82 | 11.18 | -0.63 |
| `retained_publisher_comment_scans` | 7.26 | 6.87 | 6.75 | 7.16 | 6.65 | 7.33 | 7.04 | -0.29 |
| `naver_html_comments` | 4.68 | 4.47 | 4.38 | 4.81 | 4.33 | 4.18 | 4.94 | +0.76 |
| `a_revisit_reads_only_new_posts` | 15.95 | 12.15 | 11.96 | 11.73 | 12.59 | 11.93 | 11.84 | -0.10 |
| `inline_comments_resume` | 14.14 | 13.58 | 12.68 | 13.47 | 13.54 | 13.20 | 13.65 | +0.45 |
| `research_keeps_mapped_comments` | 14.44 | 11.45 | 11.23 | 12.63 | 11.20 | 10.38 | 10.28 | -0.10 |
| `profile_catalog_composes` | 9.16 | 7.30 | 7.61 | 7.22 | 7.66 | 7.11 | 7.20 | +0.09 |
| `profile_trigger_transactions` | 13.22 | 9.38 | 13.98 | 9.39 | 9.42 | 9.25 | 9.53 | +0.28 |
| `profile_research_admission` | 98.71 | 88.05 | 88.23 | 95.82 | 85.07 | 90.23 | 92.30 | +2.07 |

The two Milestone 3 regressions, picture decode and capped record recovery,
did not recur consistently. The first Milestone 4 comparison showed deltas
of −1.80 ms and +0.46 ms. The final comparison above shows both lower.
There is no evidence here to justify changing media arithmetic or recovery
semantics. A 61-pair follow-up on the short Naver and trigger cases produced
4.28 versus 4.23 ms and 9.46 versus 9.45 ms respectively.

Research profile admission initially rose from 88.93 to 95.83 ms. Inspection
found repeated plan derivation, snapshot parsing and base recipe hashing.
The service now retains one prepared recipe and its exact serialized snapshot,
and computes the immutable base digest once. It rereads access decisions,
credential bindings and saved request bytes on each authorization check.
A further 41 pairs measured 86.60 versus 84.68 ms. The changes across runs
show why a few milliseconds on a process fixture are a poor basis for
predicting service throughput.

## Milestone 3

Measurements used the same ARM64 Linux Release build, including program startup,
temporary state and fixtures. The first four columns give seven-run medians
in milliseconds before the changes (`4066960`), after profile compilation and
research admission (`4ac26e2`), after trigger processing and preflight
(`bb0c38e`), and with the final access checks (`372f6c9`). Other tests ran
concurrently during parts of the measurements.

For the comparison on the right we warmed up both binaries and alternated
which ran first over 21 pairs per fixture. Each invocation ran one passing
test. Delta is the final median minus the baseline median, in milliseconds,
calculated before rounding.

| Fixture filter | Before | Profiles | Triggers | Final | Paired before | Paired final | Delta |
|---|---:|---:|---:|---:|---:|---:|---:|
| `one_page_collector` | 12.58 | 12.85 | 12.57 | 12.18 | 11.48 | 11.74 | +0.25 |
| `records_resume_capped` | 11.91 | 11.42 | 11.43 | 11.83 | 11.03 | 12.03 | +1.00 |
| `mixed_index_and_listing` | 15.33 | 16.06 | 16.16 | 15.96 | 15.85 | 15.84 | -0.01 |
| `pictures_are_decoded` | 142.70 | 149.53 | 147.53 | 153.86 | 151.73 | 157.61 | +5.88 |
| `youtube_comment_visits` | 10.96 | 10.57 | 11.12 | 12.68 | 10.38 | 10.87 | +0.49 |
| `retained_publisher_comment_scans` | 7.03 | 6.29 | 7.17 | 7.28 | 6.45 | 6.61 | +0.16 |
| `naver_html_comments` | 4.57 | 3.91 | 4.48 | 4.36 | 4.19 | 4.30 | +0.10 |
| `a_revisit_reads_only_new_posts` | 12.36 | 12.38 | 11.72 | 11.87 | 12.00 | 12.20 | +0.20 |
| `inline_comments_resume` | 13.61 | 12.44 | 13.67 | 13.14 | 13.34 | 13.54 | +0.21 |
| `research_keeps_mapped_comments` | 10.86 | 10.48 | 10.95 | 10.90 | 11.25 | 10.86 | -0.38 |

The final paired run measured a 5.88 ms increase for isolated picture decoding
(3.9%) and a 1.00 ms increase for capped records recovery (9.1%). The one-page
case rose by 0.25 ms. An earlier paired run at `bb0c38e` measured increases of
0.94, 0.53 and 0.62 ms respectively. The fixtures include process launch and
do not exercise the trigger queue. The differences warrant a controlled
throughput test on deployment hardware before making capacity decisions.

Three new cases have no earlier implementation to compare. The seven-run medians
from `scripts/verify.sh bench` were as follows. The final research case also
checks an invalid port and a change in the decision file.

| Scenario | Triggers (ms) | Final (ms) |
|---|---:|---:|
| Compile shared sites for all three modes, then recompile after a change | 7.28 | 7.42 |
| Roll back an observation, adopt a research job and refuse a duplicate | 9.41 | 9.54 |
| Run a synthetic restricted investigation, restart and replay its admission | 84.19 | 91.61 |

## Milestone 2

These ARM64 Linux measurements use the same machine, GCC 16.2 and CMake Release
settings. The baseline is the Milestone 1 executable at `9120d1e`. The final
comparison uses `4acca3c`. Measurements include process startup, fixtures and
temporary state. They do not measure sustained production throughput.

### Paired comparison

After one warmup per executable, the two versions alternated first position
over 21 pairs per case. Each invocation had to run exactly one passing test.
Times are medians in milliseconds. A negative difference means less elapsed time.

| Fixture filter | Baseline | Final | Difference |
|---|---:|---:|---:|
| `one_page_collector` | 11.16 | 11.01 | -0.15 |
| `records_resume_capped` | 11.03 | 11.26 | +0.23 |
| `mixed_index_and_listing` | 15.28 | 15.65 | +0.37 |
| `pictures_are_decoded` | 146.25 | 143.50 | -2.75 |
| `youtube_comment_visits` | 10.59 | 10.68 | +0.09 |
| `retained_publisher_comment_scans` | 6.51 | 6.63 | +0.13 |
| `naver_html_comments` | 4.28 | 4.38 | +0.10 |
| `a_revisit_reads_only_new_posts` | 11.83 | 12.01 | +0.18 |

Six medians increased by less than 0.4 ms each. The shared page fixture and
picture decode took less time. These small differences warrant remeasurement
on deployment hardware before making capacity decisions.

### Migration history

Each row shows the median of seven runs of each fixture. The preceding row
is the prior implementation. The columns follow the same order as the eight
filters above. These independent samples include variation in host load.
The row-link sample overlapped the integration suites. Use the paired comparison
above for a lower-noise estimate of the total change.

| Revision | Pages | Records | Mixed | Pictures | Video | Publisher | Thread HTML | Revisit |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Baseline | 11.74 | 12.17 | 14.56 | 141.10 | 10.71 | 6.62 | 3.77 | 11.18 |
| Registry | 12.80 | 12.89 | 16.92 | 143.06 | 11.59 | 6.81 | 4.37 | 12.60 |
| Pictures | 12.48 | 11.34 | 14.50 | 148.01 | 11.03 | 6.79 | 4.51 | 11.57 |
| Revisit queue | 12.11 | 10.86 | 15.23 | 144.93 | 11.20 | 6.55 | 4.83 | 11.49 |
| Comment engine | 12.62 | 12.32 | 14.66 | 137.97 | 11.20 | 6.80 | 4.46 | 11.67 |
| Inline mapping | 12.74 | 10.87 | 15.04 | 155.76 | 10.55 | 7.38 | 4.45 | 11.83 |
| Research profiles | 12.81 | 11.37 | 14.65 | 153.89 | 10.41 | 6.91 | 4.41 | 11.60 |
| Protocol readers | 12.35 | 12.29 | 16.97 | 150.59 | 10.15 | 6.87 | 4.46 | 11.95 |
| Typed hooks | 12.78 | 11.23 | 14.87 | 141.56 | 11.13 | 7.23 | 4.35 | 10.74 |
| Forum reader | 12.21 | 11.08 | 14.86 | 142.66 | 11.73 | 6.92 | 4.45 | 11.83 |
| Request policy | 12.38 | 11.40 | 15.88 | 149.24 | 9.80 | 6.73 | 4.40 | 11.03 |
| Row links | 15.18 | 12.57 | 18.59 | 163.58 | 11.94 | 7.47 | 5.02 | 11.94 |
| Final validation | 11.98 | 11.90 | 18.94 | 138.38 | 11.11 | 6.63 | 3.92 | 12.50 |

The final run also measured the new cases. They have no Milestone 1 baseline.

- `inline_comments_resume` took 14.12 ms.
- `research_keeps_mapped_comments` took 10.67 ms.

### Repeat the measurement

Build with [the native prerequisites](FINISHING.md) and run `scripts/verify.sh bench`
on an idle machine. It emits one JSON line per case including every sample.
The picture fixture uses an isolated local worker and requires the OCR test
inputs. Use the same runner, dependency versions and hardware on both builds.
For an older binary, compare only filters available in both revisions.
