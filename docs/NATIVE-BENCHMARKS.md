# Native collection benchmarks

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
