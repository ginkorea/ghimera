# Milestone 11 baseline

Revision `aa6b90c` on ARM64 Linux. The [M10 assessment](MILESTONE-10.md)
covers service costs and the existing direct and delegated routes.
The unchanged Release executable refused the new artifact seed at
`sites[0][history].seeds[0].kind` and enumerated 17 readers.
Existing CSV mapping, Word/PDF, OCR and picture handling remain separate
regression paths. None returns an addressed archive capture, workbook cell,
slide shape, timed cue or finite segment inventory through a binding.

Before implementation, 15 focused native tests passed. Elapsed seconds
were 0.257 for three delegation cases, 0.096 for profile admission, 0.013
for capped records, 0.088 for the reader matrix, 0.234 for three dynamic
API cases and 0.042 for six delivery cases. The service metered fixture
also passed including crash and reconciliation. Saved binaries serve as
paired benchmark controls.

[Independent expectations](../native/tests/fixtures/artifacts/inventory.json)
and [source bytes](../native/tests/artifact_samples.py) freeze the eligible
inventory. Run the Python file to check the hashes. The CDXJ, gzip revisit,
multilingual and revised cases are held out from the initial CDX proof.
Count a row once per stable key and version within a release. Count the
same payload captured twice as two observations. A missing cell, hidden
sheet, repeated row and synthesized transcript are ineligible. An explicit
blank is eligible. Include all supplied tracks and segment dependencies.
Check recovery against independent runs at the same budgets. A live edit
must arrive within three polls.

The binary AV1 fixtures were generated once with FFmpeg in the fixture
directory and verified with ffprobe. No encoder is needed by Ghimera.

```sh
ffmpeg -f lavfi -i 'color=c=blue:s=64x48:r=2:d=2' -pix_fmt yuv420p -g 2 \
  -c:v libaom-av1 -threads 1 -flags +bitexact -fflags +bitexact -f hls \
  -hls_segment_type fmp4 -hls_time 1 -hls_playlist_type vod \
  -hls_segment_filename 'part%d.m4s' movie.m3u8
```
