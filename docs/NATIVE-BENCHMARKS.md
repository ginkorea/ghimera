# Native collection benchmarks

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
