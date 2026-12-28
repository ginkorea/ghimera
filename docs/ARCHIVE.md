# Compressed archives and local retention

Each archive adds a table and a seal to an approved [portable v1
stream](PORTABLE-EVIDENCE.md). Old consumers can still read every v1
completion. A receiver can read the rows in bulk, follow the same links to
originals and check the entire stream while every producer is offline.
Count each delivery once, even if it also occurs in an archive table.
Keep the v1 manifests, objects, tables and seals together at the recipient.

## Try the receiver

Use an archive-enabled native binary. These independent [synthetic
streams](../examples/archives/) contain three editions apiece. Each
has its own installation identity. Never merge their directory trees.

```sh
bin=/opt/ghimera/current/bin/ghimera-native
src=examples/archives/parquet-zstd/a/news
seal=47758f07494c6a29a963baf7d06b1316e927657393c59b0a6fb6f46b1a1acb57
"$bin" publish archive-verify "$src" "$seal"
scratch=$(mktemp -d)
mkdir -m 700 "$scratch/a"
"$bin" publish archive-verify "$src" "$seal" --restore "$scratch/a/news"
"$bin" publish verify "$scratch/a/news"
"$bin" publish archive-verify examples/archives/jsonl-zstd/a/news \
  8853665568041909c37d194b2e3b274fbbe57d62f653652b1223e0a3f48462f5
```

For a real restore, retain the exact `archive_sha256` values from trusted
producer receipts or an independently verified checkpoint. A filename
alone proves no authority. Mirror the approved directory or object-store
prefix read-only. Restore into a private, distinct tree ending in the same
producer and destination. The reader validates the seal, table, owner,
ordered completion digests, grant, rows, original members and relationships.
It reproduces each primary gzip from the exact rows when possible. If a
historical compressor produced different bytes, the original gzip is
required. A present but damaged member fails verification. Existing valid
objects can be reused. Conflicts stop the restore.

Each completion becomes visible after its objects are durable. Retry the
same command after interruption. Restore every interval, then verify the
complete v1 chain against the expected end sequence and digest. A gap or
an unexpected tail requires reconciliation. One seal proves only its own
interval. This recovers recipient evidence. Use a [private backup and
fenced handover](RESILIENCE.md) to recover a producer and its authorities.

Run `maintenance bundle audit` on the restored producer before reopening
its queues. Compare `publication_checkpoints` and `publication.archive`
with the original audit. The publication counters include in-progress
and completed retirements. On a packed backup or restore, the separate
`archive` object identifies the private snapshot and its stored bytes.
The replacement volume needs a fresh policy review even at the same
mount path. Keep the old writer fenced and check the receiver for any
unreconciled handoffs before resuming.

## Select a policy

The [example](../examples/archives/publication.json) models a 4 TB local
volume. Replace its paths, capacity limits, producer identity, subject,
revision and approval with independently reviewed values. Provision the
recipient on independent durable storage. Verify retention, access and
restore there before authorizing any local deletion.

Build with `-DGHN_PARQUET=ON` for Parquet and JSON Lines, or
`-DGHN_ZSTD=ON` for compressed JSON Lines alone. A missing selected codec
is a configuration error. A lightweight build continues to handle v1.
The standard example ships without archival or automatic deletion.

Follow [provisioning and approval](PUBLICATION.md). For an existing
installation, stop writers, take a verified backup and check identities
and mounts first. Run `publish prepare` to add the archive tables, then
review and approve the exact digest. Keep the effective configuration and
review with the backup. Changing volumes, grants, limits, encoding, holds
or automatic operation requires a new review. Never reinitialize missing
identity files to make a check pass.

- `archive.grants` selects exact publication grant IDs. Each batch has
  one producer, installation, destination, format, grant and contiguous
  sequence interval. `input: recipient` packs from the verified destination.
  `input: direct` uses a local copy of the approved v1 rows. Both require
  independent recipient readback. Neither bypasses normal v1 delivery.
- Choose `jsonl-zstd` for compact small batches and `parquet-zstd` for
  column access. The latter duplicates several lookup columns. Measure
  both on representative data. No automatic conversion changes a receipt.
- `automatic` under `archive` allows background packing. A separate
  `archive.retire.automatic` allows deletion only for the narrower set
  in `archive.retire.grants`. Both default to false. An intentional
  manual `--apply` still requires an approved policy and fresh plan.
  `publish serve` maintains the selected grants in a separate worker.
  `publish run` makes one bounded maintenance pass after a delivery pass.
- `max_entries` counts deliveries and `max_rows` counts evidence records.
  `max_file_bytes` limits a primary gzip, expanded batch and encoded table.
  `max_read_bytes` bounds evidence payload reads for packing and remote
  verification per pass, including repeated checks and probes. Local
  reference scans have separate limits. `flush_seconds` allows a small
  batch to fill after verification. Ordinary v1 publication proceeds
  immediately. `max_seconds` sets a cooperative deadline per operation.
  A kernel call in progress or local transaction can extend elapsed time.
- A delivery cannot be split across batches. If one delivery exceeds a
  limit, keep its v1 bytes, inspect the reason and approve adequate limits
  within the [schema bounds](schemas/publication-config-1.json). Reduce
  future feed batch sizes if necessary. A reservation interrupted mid-write
  retains its exact interval and table digest. Finish it with the matching
  configuration and codec before upgrading. A mismatch requires review.

## Inspect and apply

Use the instance account and the same configuration supplied to the
collector and publisher. Stop automatic work for the route while applying
a manual review. The final numeric argument is an exclusive sequence
cursor. Zero starts at the beginning. Use the last returned `through` to
inspect later batches and revisit deferred entries separately.

```sh
cfg=/etc/ghimera/edge01/publication.json
"$bin" publish status "$cfg"
"$bin" publish archive "$cfg" news 0
"$bin" publish archive "$cfg" news 0 --apply "$packing_review_sha256"
"$bin" publish archive-receipts "$cfg" news 0
"$bin" publish retire "$cfg" news 0
"$bin" publish retire "$cfg" news 0 --apply "$retirement_review_sha256"
```

Review the exact plan before setting each shell variable. A packing plan
shows the encoding, expanded and encoded sizes, interval and digest. A
retirement plan lists per-delivery exclusions, shared members, scanned
bytes and candidate file lengths and allocated bytes. A changed preview
requires fresh review. `GET /v1/operations` includes pressure and archive
status. `POST /v1/operations/publication/archive`, `/retire` and `/receipts`
under the same publication prefix take `{"destination":"news","after":0}`.
Add `"apply_sha256"` only to apply an approved packing or retirement plan.

Only verified standing or request batches with required originals and
without protected data can qualify for deletion. `min_age_seconds` runs
from verified delivery. Place delivery IDs in `holds` to protect them.
The publisher verifies a restore from the recipient, records intent,
rechecks the proof, revalidates the local files, then removes each item
before its last unshared original. A local-only or pending reference
protects shared bytes. An unexpected hard link, a changed volume, an
unfinished local delivery or an ambiguous scan stops that removal.
Restart with the same policy to resolve persisted intent. Investigate a
held delivery before using `publish reconcile`. Keep mission replay state,
research journals, protected originals, media and linked evidence.
[Projection reclaim](PUBLICATION.md#reclaim-only-reproducible-projections)
has separate prerequisites.

## Capacity and recovery

Assign every configured producer store to one volume. Put nested roots
in the same entry. Include additional private cache, journal or scratch
roots in `extra` as an object mapping unique labels to absolute paths.
Keep each volume on one filesystem. Review pins the roots by path, device
and inode. A replacement mount requires explicit verification and approval.

`max_bytes` and `max_files` are admission thresholds. Zero disables that
threshold. Reserve enough bytes and files for work already admitted, a
drain and recovery. Leave `workspace_bytes` and `min_free_bytes` available
in addition to the byte reserve. Apply the same principle to free inodes.
Check `fixed_inode_pool` in volume status. Filesystems such as Btrfs that
allocate inodes dynamically report false and omit `free_inodes`. Set
`max_files` and `reserve_files` to limit file count there. Free capacity
and the configured byte limits still apply. Nested or identical roots in
the same volume count once.

Size `max_scan_entries` and retirement's `max_scan_files` for all directory
entries. `max_scan_bytes` bounds expanded records per reference scan.
An exceeded scan limit or ambiguous tree blocks unsafe cleanup. The
thresholds cannot enforce a filesystem quota against unrelated writers.

On pressure, inspect `publication.volumes`, pending deliveries, holds,
unconfirmed archives and the oldest issue per affected grant and operation.
Restore the approved recipient first, drain and verify, then release
eligible copies. Both automatic modes, including repeated one-shot
`publish run` calls, skip explicit holds and remember the sequence of
failed work. Each grant can process one batch per operation per pass.
After a failure, the publisher visits the rest of the existing backlog
and retries the oldest eligible batch before continuing with new arrivals.
Manual review uses the operator's cursor and always rechecks holds.

Preserve room for WAL and outstanding delivery. Use
allocated blocks and filesystem free capacity to measure reclamation.
Logical length, reusable SQLite pages and bytes written are separate
measurements. Receipts, manifests, authorization history, quotas and
deduplication keys remain local. They grow with distinct work even after
payloads leave. Forecast these separately and expand storage before
protected history reaches a limit. Routine full-database rewrites cost
additional writes.

## Wire format

The [seal](schemas/archive-1.json) is sorted compact UTF-8 JSON plus one
LF. Its SHA-256 names `archive/v1/complete/<digest>.json`. Publish it
last. `manifest_sha256` commits in order to the exact v1 completion bytes
starting at `first`. Resolve only digest-derived keys under that stream.
`bytes` and `sha256` bind the encoded member in `archive/v1/tables/`.
`expanded_bytes` counts the uncompressed rows, including one LF per row.
A research envelope contributes one row. Its wire representation omits
that added LF. JSON Lines uses a single Zstandard frame. Parquet uses one
row group, Zstandard on every column and creator `ghimera.archive-rows/1`.

| Column | Type | Meaning |
|---|---|---|
| `delivery_id` | required UTF-8 | Original v1 logical delivery |
| `sequence` | required int64 | Destination sequence |
| `ordinal` | required int64 | Zero-based position in that delivery |
| `item_id` | nullable UTF-8 | String item identity when present |
| `version` | nullable int64 | Integer version when present |
| `record_json` | required UTF-8 | Exact original JSON row without LF |

Use `record_json` for complete source values, including absent fields,
explicit nulls, precision, timestamps and repeated coordinates. The other
columns are checked projections. Do not construct source values from
them. Media, documents, tracks and original responses keep their exact
v1 objects. The table adds no permission to access a different stream,
even if the same object digest appears there.

## Check a bulk import

A source file shared by thousands of records has one original digest.
Verify its byte count after removing only the outer storage gzip. An
input published as gzip keeps its own header, compressed bytes and trailer.
The row locator and key identify each occurrence inside the source file.

An interrupted 0.6.0 publication can report `expanded_limit` when a
stored artifact has zero in `provider_record.raw.bytes`. On upgrade,
retry with the same approved watch, grant, outbox and local originals.
For that producer version, the native verifier uses the recorded
`artifact.source_bytes` to bound readback, checks both source digests
and retains the exact staged JSON. The portable raw member records the
verified original length. A wrong length, digest or missing source
still stops delivery. Keep the original outbox until verification succeeds.

For a synthetic rehearsal, set `bin` to the native archive executable and
`previous` to the 0.6.0 publisher. Use a private scratch directory for
`TMPDIR` on the filesystem being measured.

```sh
python3 scripts/benchmark_archive_import.py "$bin" --rows 3 --previous "$previous"
python3 scripts/benchmark_archive_import.py "$bin" --archive parquet-zstd
python3 scripts/benchmark_archive_import.py "$bin" --rows 12000 --archive jsonl-zstd --input direct
```

The drill removes the disposable producer and the item gzip copies in the
temporary recipient. It restores the sealed intervals in reverse order,
checks that a gap prevents full verification, then verifies every original,
record, version and location. The reported recipient usage includes the
portable objects and the added archive. Measure the table, portable
representation and total retained storage separately.
