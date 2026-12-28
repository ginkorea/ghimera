# Portable evidence, version 1

Use this contract to consume an approved handoff with every collector
offline. The [operator guide](PUBLICATION.md) covers production,
authorization and recovery. The recipient only needs a read-only copy
of a stream. No collector settings, model, SQLite database, source site
or live API are required.

The optional [archive extension](ARCHIVE.md) indexes sealed v1 deliveries
in Parquet or JSON Lines with Zstandard. Each edition still has a single v1
delivery identity. Archive tables never count as additional observations.

## First read

From the repository root, set `bin` to an installed native executable.

```sh
bin=/opt/ghimera/current/bin/ghimera-native
samples=examples/publication/portable/v1
"$bin" publish verify "$samples/a/news"
"$bin" publish verify "$samples/research1/results"
"$bin" publish verify "$samples/photographer/news"
```

Success is exit zero and one `ghimera.publication-verification/1` JSON
object. An error exits nonzero. Treat any partial window as uncommitted.
Do not open data from a failed window as verified evidence. The verifier
opens regular files without following links, streams object digests and
gzip decoding, bounds line and research record size, checks scope and
relationships, and replays research citations against the published
evidence. A remote recipient may first mirror **only** the keys described
below to a directory with the same two final path components.

The [sample tree](../examples/publication/portable/v1/) contains ten
streams and fifteen deliveries. It is synthetic and includes no authority
to operate a collector. A, B and C use names `a`, `b` and `c` in the tree.

| Stream | What to verify |
| --- | --- |
| `{a,b,c}/news` | Five observations of two publisher items. Four item versions and three different original bodies. |
| `primary/news`, `primary/private` | Independent standing and mission grants for the same source bytes. |
| `requests/responses` | A one-time request with its own binding. |
| `timeline/news` | Metadata for one new item, one edit and one explicit withdrawal. |
| `photographer/news` | Two image positions in the second delivery resolve to the same PNG. |
| `research1/results` | Delegated evidence, two original responses, one direct document, one relationship and three citations. |
| `research2/results` | One direct document and three citations. |

The [frozen inventory](../native/tests/fixtures/portable.json) explicitly
equates A and B's Article 1. C's Article 2 remains a different item even
when it has the same bytes. No such equivalence is implied between
unrelated incoming feeds.

## Discovery and receipts

A **stream** is `<approved prefix>portable/v1/<producer>/<destination>/`.
The prefix is exact, including any trailing slash. Discover producers from
an approved list or enumerate this namespace only. Do not recurse through
unrelated feeds, legacy spool keys or administrative markers. The following
keys are relative to a single stream.

| Key | Bytes |
| --- | --- |
| `producer.json` | One immutable `ghimera.producer/1` record. |
| `objects/ab/abcdef…` | One immutable object. The final component is the full lower-case SHA-256 of the transferred bytes. The directory is its first two digits. |
| `complete/00000000000000000001.json` | One immutable `ghimera.publication/1` manifest. Sequence starts at 1, decimal, left-padded to 20 digits. |

Only a completion key announces a delivery. A partial object upload, worker
response or producer marker never advances a cursor. Ignore unpublished
objects and private staging files. The first manifest has no predecessor.
Later ones have `previous_manifest_sha256` over the exact previous manifest
**including its final LF**. Completion order can differ from transfer,
observation or publication order.

1. Pin the owner tuple and expected namespace using a trusted deployment
   record. Pin the last accepted sequence and manifest digest per stream.
2. Fetch the next completion key and referenced objects. Verify all bytes
   and semantics. Advance only through the contiguous verified prefix.
   A gap can be temporary. Keep later arrivals pending and retry the exact
   missing sequence. Never jump to the largest key or a wall-clock time.
3. Retain accepted delivery IDs across windows. A repeated identical
   receipt is idempotent. Hold a conflicting owner, moved ID, broken link,
   missing object or differing bytes for investigation. A receipt identifies
   the completed external handoff. The recipient records its own import
   outcome separately.
4. To resume, retain the preceding manifest plus its independently saved
   digest. A complete audit starts at sequence 1. The verifier accepts up
   to 100,000 new completions per window. Without `--through` it checks
   through the largest completion present and refuses gaps. A trusted
   expected head also detects disappearance of the final suffix.

```sh
stream="$samples/a/news"
"$bin" publish verify "$stream" --through 1
# Use the last_manifest_sha256 from that accepted result on the next pass.
"$bin" publish verify "$stream" --after 1 --anchor "$saved_sha256" --through 2
```

The report identifies `producer`, `installation_sha256`, `destination`,
exclusive `after`, inclusive `through`, `last_manifest_sha256`, and integer
totals for `deliveries`, `records`, `originals`, `media`, `bindings`,
`citations` and `relationships`. Totals are per verified window. An original
referenced by two deliveries can count twice. Calculate distinct publisher
versions and byte digests separately. A result record counts as one record
even when it includes several documents.

## Wire contract

The public JSON Schemas use Draft 2020-12. Copies ship in
`deploy/schemas/`. They describe the structure. The native verifier also
enforces byte limits, identities, allowed disclosures, dates, evidence
links and cross-file consistency.

* [Owner and manifest](schemas/publication-1.json)
* [Feed, media and restricted metadata lines](schemas/publication-rows-1.json)
* [Research evidence](schemas/research-evidence-1.json)

Use strict UTF-8 JSON with unique member names, no BOM and no non-finite
numbers. Lines end with one LF. Lengths count octets. Digests are 64
lower-case hexadecimal digits. Integer fields are whole JSON numbers.
Preserve signed 64-bit integers without floating-point conversion. Instants
are ISO 8601 with a UTC offset or `Z`. A publisher date can instead be a
day (`YYYY-MM-DD`) or an empty string where the schema permits it.
Preserve supplied precision and source spelling. Never turn a publication
day into a guessed observation time. Delegation windows and counters that
refer to the internal clock use integer Unix seconds in UTC.

Owner and completion records use sorted compact JSON plus one LF. Sort
object member names recursively in Unicode code-point order. Emit Unicode
as UTF-8, no slash escaping, JSON escapes for quotes, reverse solidus and
controls, and no insignificant whitespace. Arrays keep their order.
`delivery_id` is the lower-case SHA-256 of this representation **without
LF**, omitting only the top-level `delivery_id`, `sequence` and
`previous_manifest_sha256`. No floats occur in that input. On retry,
preserve the original manifest and object bytes exactly.

| Field | Meaning |
| --- | --- |
| `schema`, `producer`, `installation_sha256`, `destination` | Format and immutable stream owner. The installation field commits to an independent random installation identity. Only these four keys occur in the owner record. |
| `mode`, `source`, `subject`, `revision` | Standing watch, one-time request, private mission or research. Subject is the effective watch, request, mission or research run ID. Revision is the approved effective specification or research policy digest. |
| `approval` | Grant ID, commitment to normalized grant, producer and target, expiry, original policy and independent media and protected-data decisions. The local settings, credential bindings and paths remain private. |
| `format`, `records`, `objects` | Format of the leading member, number of its records and complete ordered inventory. Names must be unique within the manifest. |
| `source_batch_sha256` | Present only on metadata projections. Commits to the withheld local batch. |
| `delivery_id`, `sequence`, `previous_manifest_sha256` | Delivery identity, per-stream sequence and predecessor commitment. |

A digest checks integrity relative to a trusted receipt. **A hash alone
cannot authenticate a producer or prove that consent was granted.** Protect
the destination namespace and independently retain the approved owner,
grant commitments and receipt anchors. A recipient can check the advertised
grant against those commitments without possessing secrets. A later grant
expiry blocks new publication under it. It does not invalidate the byte
integrity of an already received package.

### Members

For every member, use `key` for retrieval. `name` is a logical join key
from the producer, never a local path to follow. Verify `bytes` and
`sha256` before interpreting data. They always describe the transferred
object, including any encoding. A member can have an empty body only where
permitted by the reader. Each stored member is at most 1 TiB. A completion
is at most 16 MiB and 16,384 members. One expanded gzip stream is bounded
at 2 GiB, a JSON line or expanded research projection at 64 MiB. Reject
truncation, trailing data and concatenated gzip members. These ceilings
do not supersede lower approved resource limits.

| Role | Representation and join |
| --- | --- |
| `items` | First member of a full feed. Deterministic gzip [external item v2](EXTERNAL-ITEM-2.md) JSON Lines, 1–100,000 rows. Preserve a configured schema prefix. |
| `raw` | Gzip response. Verify expanded `original_bytes` and `original_sha256` against the row's `provider_record.raw` length and digest, `watch.body_sha256` and logical key. |
| `original` | An unwrapped referenced original. Its transfer digest and length are the original digest and length. Resolve `originals/<sha256>` within this approved inventory. |
| `media` | Unmodified bytes. Resolve a stored position by `media_refs[].key` and verify length and digest. Preserve each position, including repeats. |
| `bindings` | Uncompressed UTF-8 JSON Lines of media bindings. Reconstruct positions from the item, occurrence ID, kind, ordinal, capture time and station. `record_id` is zero at this boundary. |
| `metadata` | Sole member for a metadata grant. Deterministic gzip JSON Lines of `ghimera.publication-metadata/1`. Only the twelve fields in the schema are permitted. |
| `result` | First member for a protected research grant. Gzip of one compact JSON object. Expanded length and SHA-256 cover the projection bytes, with no added LF. |

An item ID and version are native to a producer's collection scope.
Associate a recorded occurrence with that scope, the site, run, item and
version. Within one accepted delivery the row position is also stable.
Keep publisher identifiers, revision, content and body digests, parent and
thread links, locators and timestamps. A reappearance of X after Y is a
new observation even if the X bytes can be shared. A withdrawal is an
explicit change, never an inference from a missing batch. See the
[artifact guide](ARTIFACTS.md) for capture times, page, table, cell, slide,
record, original track, segment and cue coordinates. Keep these locations
on the source relationship. Preserve both ends even when the referenced
parent is outside the permitted window.

### Research evidence

The [result projection](schemas/research-evidence-1.json) carries the run,
profile flag, recipe, policy and request commitments, private archive seal,
goal, documents, questions, assessment rounds, supported claims, status
and stop reason. It may include retained source documents and their origin
proofs, and a [delegated acquisition](DELEGATION.md) including its own
request, usage, original map, record, relationship and omission inventories.
Source bytes use URL-safe base64 in JSON. Decode to bytes before comparing
a source digest. Referenced large originals ship as separate members.

The projection's `sha256` covers compact sorted JSON without the top-level
`sha256` or a final LF. Floating values in that digest use the shortest
round-trippable binary64 decimal with the native JSON writer's Python-style
exponent spelling. Use the packaged verifier for canonical replay. The
seal's `result_sha256` commits to the **private** complete archive. It
cannot be recomputed from a deliberately limited projection. The collector
verifies that archive and journal before publication. The independent
recipient can verify the projection, source bytes, exact quoted spans and
delegated joins without receiving either private file.

Each assessment links to the published questions exactly once. Answers
must cover those questions. Preserve document and text digests, URL, quote,
zero-based start and exclusive end in Unicode characters. Where present,
preserve basis, page indices and visual anchor. Verify against the indicated
reading of the exact document version. A quote on a delegated record
uses its returned citation digest and item binding. Preserve the original
publisher response digest separately.

### Compatibility

Only consume a supported complete version. Hold an unknown required schema,
role, projection or required relationship for a compatible verifier.
Do not silently omit unrecognized data. New incompatible fields require a
new contract version. Source-specific `provider_record` fields remain
opaque to a generic receiver. Keep their original spelling and values.

Developers can exercise all the samples and JSON Schemas with
`python native/tests/portable_examples.py "$bin" --schemas`. To generate a
second independent sample under an absent path, add `--generate PATH`.
The generator uses synthetic loopback providers. Production verification
uses only the native command above.
