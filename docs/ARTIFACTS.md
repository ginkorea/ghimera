# Collect archives, datasets, documents and published media

Start with the [disabled catalog](../examples/artifacts.toml). Its
`monitor` watch and `collect` mission both select `cdx`. A separate
`study` profile can request that mission under the `history` binding.
The `files` mission shows the other formats. Copy only the relevant
entries into a private catalog. All hosts and approvals in the example
are synthetic.

```sh
ghimera-native profiles check examples/artifacts.toml
python native/tests/artifact_samples.py
python native/tests/control_artifacts.py "$PWD/gate-work/build/ghimera-native"
python native/tests/control_originals.py "$PWD/gate-work/build/ghimera-native" spreadsheet
```

## Review before collection

1. Use a version 2 watch or a catalog site with one fixed `kind = "artifact"`
   seed. Configure a credential-free HTTP(S) URL with a simple file name.
   Supply the collection decision for the host. For archives, specify a
   second exact `target` and allow its original host under the decision
   book too. Reading the archive never fetches that target. Use a different
   watch ID for the current live edition.
2. List every permitted sibling in `members`. Names consist of ASCII letters,
   digits, dots, underscores or hyphens, up to 255 characters, with no leading
   dot. Redirects, signed query strings, discovery, session headers, cookies,
   linked fetching and browser interaction are outside this route. Comments,
   document OCR and picture discovery remain on their existing readers.
3. Review **all bytes** of the selected file or response. A selected cell
   can share a container with private sheets, notes and other records.
   `retain_original` grants storage and `deliver_original` grants collection
   delivery. The reader requires both. Standing service operation also
   requires `--raw-store`. Private missions use their own evidence sink.
   Selectors limit the extracted text. They cannot remove hidden bytes from
   a stored original. If any recipient lacks permission, leave its grant off.
   The route will refuse to start. There is no excerpt-only fallback.
4. For research, add `research_original = true` only after approving the
   research store and journal. Follow [binding review](DELEGATION.md) for
   the separate caller, template, deployment digest, expiry and limits.
   Keep direct research seeds in the caller. One approved delegated site
   can supplement them per admission. The model projection uses the item
   title, text, language and version locator. Original binary responses
   stay outside prompts.
5. Check `profiles.<name>.routes` in the preview for the compiled settings,
   selection, store, delivery form and limits. Use [catalog preview and
   activation](PROFILES.md) and inspect the effective grant before enabling
   a binding. Use a fresh idempotency key for each new acquisition. Retrying
   an existing admission key returns the earlier job.

## Choose a source

| Format | Configuration and meaning of one delivered item |
|---|---|
| `warc` | Give a `target`. A response, resource or resolved revisit is one capture. Plain WARC and concatenated gzip members are accepted. Sequential revisits can refer forward or backward within the file, up to 16 links. |
| `cdx`, `cdxj` | Give `target` and `members`. Use the standard eleven-column CDX order or a CDX header naming at least `b a S V g`. CDXJ takes a key, 14-digit UTC time and JSON with `url`, `offset`, `length`, `filename` and optional `digest`. Each selected range must contain one record. A revisit can precede its parent or refer to another approved file in the selected index. The reader follows up to 16 links and reuses matching indexed ranges. An unresolved dependency remains an omission. |
| `csv`, `jsonl` | A UTF-8 row with a string or integer key. Set `key` if the field differs from `id`. Accept plain or gzip input. CSV row numbers count records after the header. JSON Lines counts physical lines. |
| `export` | A manifest and one row per distinct release key. Approve each part by name. Matching repeated rows collapse. A conflicting key, replacement under the same release ID or digest mismatch stops the scan. |
| `xlsx` | A stored worksheet cell. Select `sheets` by exact name. `Ports!B2` identifies a cell. Formula, cached value, type, merged range and supplied links remain separate metadata. Missing cells generate no record. Blank, error and uncached formula states are explicit. |
| `pptx` | A shape or table cell in presentation order. `1/8` identifies shape 8 on slide 1. Notes require `include_notes`. Both Office readers exclude hidden material by default and never execute macros or formulas. External hyperlinks can be retained as metadata. No relationship opens another resource. |
| `html_table` | A table cell with one-based table, row and column, header flag and spans. |
| `audio`, `video` | The original direct download, optionally pinned and streamed as described below. |
| `vtt`, `srt`, `transcript` | Timed cues or a supplied untimed text. Set `language`. Cue indices start at one. Supplied times are stored in milliseconds. |
| `hls` | A finite unencrypted media playlist, its initialization data and ordered parts. Every filename needs approval. Byte ranges require exact partial responses. The completed playlist item follows all the parts. Live, master, encrypted, gap and low-latency part playlists are refused. |
| `media` | A publisher descriptor plus the approved renditions, thumbnails and tracks. Limit `max_renditions` and `max_segments` separately. |

The export contract uses a new release ID for any manifest change. Each
part needs its exact published lowercase SHA-256 over the transferred bytes,
including compression. The [generator](../native/tests/artifact_samples.py)
builds a working two-part release. Its shape is

```json
{"release":"R1","parts":[{"path":"ports.csv","format":"csv","sha256":"REPLACE_WITH_64_HEX_DIGITS"}]}
```

A publisher descriptor can take the following form. Each entry may add
a `sha256` pin. Give each entry a distinct ID. Omit `tracks` for unknown
availability or supply an empty array to declare absence.

```json
{
  "id": "station",
  "title": "Port",
  "renditions": [
    {"id":"broadcast","format":"video","path":"video.mp4"},
    {"id":"cover","format":"thumbnail","path":"poster.gif"}
  ],
  "tracks": [
    {"id":"ko","format":"vtt","language":"ko","role":"caption","path":"ko.vtt"},
    {"id":"text","format":"transcript","language":"en","role":"transcript","path":"transcript.txt"}
  ]
}
```

## Pinned JSON Lines windows

For a large release, select one inclusive range of physical lines per
approved site in the seed's artifact table. This example selects the
middle window of the [12,000-line fixture](../native/tests/fixtures/resilience.json).
Set the site's `max_items_per_run` to at least 4,000 for this selection.

```toml
format = "jsonl"
retain_original = true
deliver_original = true
first_line = 4001
last_line = 8000
source_sha256 = "9c704e680ce73678d19ea45fbd6d7a822cf3cdea07615a313ba97eb0146ecb62"
max_objects = 4000
```

Use one-based lines in the expanded input. Blank lines count toward the
window. Pin the **entire original**, including compression if present.
Both line bounds and the pin are required together. Keep the span within
`max_objects` and `max_items_per_run`. Keep all other byte, item, proof and
disclosure limits in force. Give each new selection its own admission key.
A truncated window or changed pin refuses completion. Treat committed
batches as evidence of the rows already acquired.

Set `revalidate_pinned = true` on remote JSONL windows or checksummed
`export` parts to reuse the service's 8 MiB working set. Each read
still needs permission, a request, the full byte budgets and a fresh
response. The original and its expansion can serve another window only
after an exact strong ETag match on HTTP 304. The reader verifies the
pinned original again and records the original acquisition time in
`provider_record.artifact.validated_from` alongside the fresh 304.
The manifest itself always comes from a full read. A new service, an
eviction, a weak validator or an ineligible response requires a full
read. If a 304 is ambiguous, the reader can spend another approved
request on a full read. A changed checksum refuses that file.

Compare the same windows with and without reuse using
`python scripts/benchmark_windows.py BINARY --rows 120000 [--reuse]`.
The test counts transferred, expanded, indexed, scanned and retained bytes
separately and opens every delivered original. A sparse index covers
physical lines including blanks. The verified recovery cursor takes
precedence over this in-memory index.

Private single-file JSONL imports save the byte offset, line, count and
key history in the same transaction as each completed batch of up to 64 rows.
After restart the reader rechecks the full input, expands gzip again, verifies
the checkpoint and skips parsing the committed prefix. An unpinned source
change restarts the scan under the new source digest. The live watch retains
its separate version history. Multi-file exports and CSV restart at their
existing boundaries.

## Storage and recovery

For local imports set `GHIMERA_ARTIFACT_ROOT` to an absolute operator-owned
directory. Supply a `local_sha256` table mapping every input basename to its
lowercase digest. The URL remains the source identity. Local mode reads
regular files directly under this directory and refuses symlinks. A missing
pin has no network fallback. A range session verifies the complete local
file before serving its first range. Repeated slices reuse that pinned file during this acquisition.
Remote media ranges for the same resource require a consistent strong
ETag when reading multiple ranges. A refused or incomplete scan does
not establish that a missing item was withdrawn.

For large HTTP audio or video add `size`, `sha256` and optionally `chunk_bytes`
(256 bytes to 8 MiB, default 1 MiB). Provision an absolute private directory
owned by the service with mode 0700 and set `GHIMERA_ARTIFACT_STORE` for
the collector and offline verifier. Allow space for the published file
and a partial file per concurrent job. The origin must return HTTP 206,
the exact interval and total, and a consistent strong ETag. Each completed
chunk is synced before recording progress. The file becomes addressable by
digest only after full SHA-256 verification. A changed validator or failed
digest invalidates the partial download. Retain the store in backups and
restore it before verification. Recovery checks the saved prefix before
appending. A crash around publication can repeat the final chunk while the
verified prefix remains available.

An independent job with the same approved digest and size can verify
each incoming range against the existing file through a locked hard
link. Its checkpoint, authority, network requests and charges remain
independent. No job can overwrite the published bytes. If the object is in
use or the store cannot create the link, allow for an independent temporary
copy. Never edit or remove either name by hand.
See [verified reclamation](RESILIENCE.md#capacity-and-reclamation).

The delivered raw object for this route is a small `ghimera.original/1`
JSON reference. Its hash identifies the reference. The embedded `sha256`
and `size` identify the actual original in the private directory. Check file
size and digest with the approved account. Research replay reopens this
file without network access and refuses missing, public or modified evidence.

Allow `max_pages_per_run` for all requests, including indexes and parts,
and `max_items_per_run` for all projected rows. Default artifact limits are
16 MiB transferred, 16 MiB expanded and 4,096 objects. Set `max_bytes`,
`max_expanded_bytes` and `max_objects` within the configuration bounds.
The ordinary response cap still applies. A delegation divides its byte
allowance across maximum requests. Budget at least one full chunk per
request and room for the reference. Include at least one direct research
page beyond the delegated request limit. Local reads consume no HTTP units.

Inspect `GET /v1/collections/ID/runs/RUN` for the receipt, site counts
(`artifact_objects`, `artifact_bytes`, `artifact_records`, `artifact_resumed`,
`artifact_resumed_rows`, `artifact_import_changed`),
refusals and delivery status. Use `GET /v1/delegations/RUN` for the independent
grant, return hash, omissions and usage. A completed scan alone cannot
prove delivery or complete coverage. For example, `tracks_incomplete` calls
for inspecting the member refusal or remaining budget. Treat a missing row
in a partial release as unknown. Restore the pinned inputs before retrying.
A new release, changed grant or corrected index needs review. Follow the
[reconciliation guide](DELEGATION.md) for held returns.

For offline verification run
`ghimera-native research --bindings NAMES --check OUTPUT --with-records`.
Match the sealed citation and delivery proof to the row. Read
`provider_record.artifact` for its locator and source digest. For archives,
use the independent target, record ID, capture time, payload digest and
selected index line or sequential offset. Retrieval time and any supplied
modification date are separate. An archive timestamp never fills in an
unknown publication date.

### Reproduce forward revisit coverage

From the synthetic test checkout, run

```sh
python scripts/benchmark_history.py STAGE/bin/ghimera-native cdx cdxj \
  --forward --research --index-baseline PREVIOUS_BUILD/ghimera-native
```

Use the preserved Milestone 11 executable for `--index-baseline`. It must
report `archive_unresolved_revisit` for the same six cases. The candidate
checks 120 payloads, 24 revisits and their links in each index for each
mode. Both indexes refer to the same captures. Omit the baseline option
to exercise just the new executable. Omit the two format names as well
to include sequential archives, releases, segmented media and captions.
