# `ghimera.external-item/2`: the one collector format

For independent off-host delivery, use the [portable evidence contract](PORTABLE-EVIDENCE.md)
and its [row schema](schemas/publication-rows-1.json). The original feed layout remains available.

The native collector writes one `ghimera.external-item/2` JSON line per item. The legacy
Python watch can continue writing `ghimera.watch-item/1` during a migration. Compare item IDs
when checking parity between the two formats.

`/2` retains the fields of `ghimera.external-item/1` and adds the following fields and values.

1. `record_source` admits the standing-watch sources (`ptt`, `outlet_fetch`, `calendar`, and the
   `official_sources` of a [names file](NAMES.md)), `discord` and `web_ranking` beside the nine `/1`
   sources; a collector started with `--any-source` also writes any other name of the form
   `[a-z][a-z0-9_]{0,40}`;
2. a `watch` block: the standing watch's provenance that `/1` had no home for;
3. `event` and `grounding` blocks, for records seeds and the grounding fallback;
4. `conversation` and `context` blocks, for forums (design: [FORUM-CONVERSATIONS.md](FORUM-CONVERSATIONS.md));
5. a `media_refs` list: every media position of the item and, where the collector captured it,
   the stored object.

A `/1` reader that ignores unknown blocks reads a `/2` line as the same posting. Strict readers
need a `/2` parser before accepting native collector output.

## Wire rules (unchanged from `/1`)

One JSON object per line, UTF-8 as itself (`ensure_ascii=False`), `schema` first, null
fields and absent blocks left out, no NaN. A batch is gzip JSON Lines, byte-deterministic
(no file name, mtime 0, OS byte 255, level 6), written **create-only** to

    <prefix><record_source>/YYYY/MM/DD/<collector>.<sha256(batch)[:24]>.items.jsonl.gz

and read back by sha256 before the receipt says `written`. The same bytes are the same key,
so a retried batch can never become a second object. `item_id` is stable for a posting;
`version` counts content changes from 1, and a re-read whose content changed is the next
version of the **same** item, never a second posting.

## Fields, in wire order

| field | `/1` | `/2` |
|---|---|---|
| `schema` | `ghimera.external-item/1` | `ghimera.external-item/2` |
| `record_source` | nine sources | nine sources, the watch sources and `discord` |
| `item_id`, `version`, `url`, `title`, `text`, `language`, `published_at` | as `/1` | as `/1` |
| `author`, `thread`, `engagement`, `reach`, `place`, `community`, `collected_via`, `media` | as `/1` | as `/1` |
| `provenance` | collector, version, fetched_at, user_agent, rate, robots, terms_decision_id | as `/1` |
| `provider_record` | provider's record verbatim | as `/1`; for a fetched page see below |
| `watch` | — | standing-watch provenance |
| `event` | — | records seeds |
| `grounding` | — | grounding fallback |
| `conversation` | — | a forum thread read as one conversation |
| `context` | — | a forum post's place in its conversation |
| `media_refs` | — | the item's media positions and what was captured |

### `provenance` (as `/1`, filled by the collector)

* `collector` identifies `ghimera-native`. The producer records its own
  `version` (currently `1.0.0-rc.1`). Preserve this field on older records,
  including `0.6.0`, through replay, export and restore.
* `fetched_at` an instant with its offset.
* `user_agent` the identity presented: `impersonate:chrome145` when the TLS/HTTP2/header
  fingerprint is a real browser's (curl-impersonate), else the literal User-Agent header.
* `rate` the per-host pace in force, requests per second: `2 / (min_delay + max_delay)`.
* `robots` `allowed`, `api_terms`, or `robots_override:<decision_id>:<decided_by>` (rude
  mode; the `/1` pattern). The full ledger string with the reason is `watch.robots_reason`.
  An override a recipe states for one site, with no deployment decision, is
  `robots_override:recipe:<decided_by>`, with the recipe's reason in `watch.robots_reason`.
* `terms_decision_id` the decision in the deployment's `ghimera.decisions/1` file that
  covers the host. **No decision, no fetch** (D4): the core refuses before any request.

### `provider_record` for a fetched page

A page has no provider JSON. The verbatim record is the response itself, bounded:

```json
{"http": {"status": 200, "content_type": "text/html", "charset": "Shift_JIS",
          "etag": "", "last_modified": "", "final_url": "https://…/", "hops": []},
 "raw": {"key": "external/raw/forum_web/2026/12/09/<sha256>.html.gz",
         "sha256": "<sha256 of the original bytes>", "bytes": 2104331}}
```

`raw` is present when the deployment keeps original bytes (`--raw-store`): the response
body, gzip, create-only under its own digest, so a better selector is a reprocessing run and
never a re-crawl (plan §3). Without it, `raw` is absent and `body_sha256` still names the bytes.

### `watch`

```json
{"watch_id": "discussion", "spec_sha256": "bd62…", "site_id": "fixture.board", "item_kind": "forum_thread",
 "run_id": "20261209T091901Z", "change": "new", "final_url": "https://…", "http_status": 200,
 "content_type": "text/html", "content_sha256": "…", "body_sha256": "…",
 "extraction": "selectors", "language_source": "declared",
 "published_raw": "2026-12-09T18:17:20.52+09:00", "published_precision": "second",
 "link_text": "…", "links": ["https://citation.example.test/source"], "egress": "fixture-collector",
 "content_signal": "search=yes,ai-train=no", "impersonation": "chrome145",
 "watch_item_id": "forum_web.discussion.6c08…"}
```

Every field of `ghimera.watch-item/1` that `/1` had no home for lives here, under the same
name. `watch_item_id` is present only when the `/2` `item_id` differs from the watch item id
(it never does for a thread or an article; a forum **post** item names its conversation's).

For HTML extraction that selects body elements, `links` takes HTTP(S) markup links from all
the selected elements in document order. Literal URLs in the extracted text can add
links. Discovery still reads listing and pagination links under the recipe's source
rules. Authored link evidence does not schedule a fetch by itself.

Discord public HTML messages use `watch.extraction = "html_messages"`. The provider block keeps the page's public message ID as `public_message_id`, and collection provenance gives the page fetched. The item's URL is the admitted permalink or the public page. An explicit publication time comes from the message row.

A native structured Discord replay item with `change = "withdrawn"` represents a confirmed provider deletion. It carries the original item ID, permalink and publication date, the next observed version, and a neutral title. The event contains only lifecycle and collection metadata.

### `event` and `grounding`

Native index discovery is recorded in `provider_record.index_discovery` with
`pointer_url`, `file_url`, `file_sha256`, and `discovered_at` for the pointing
document, index file, original index bytes, and discovery time.

`event` = `{"start": "…", "end": "…", "organiser": "…"}` (structured calendar or API
entry). A change to this block advances the version under the same item ID. A correction
to seconds or a UTC offset can produce a new version with the same display text. A
records seed performs a fresh read when upgrading an earlier document checkpoint. An
existing event can advance once when the collector first includes its exact fields in
the version digest.
`grounding` = `{"from_site": "…", "query": "…", "citation_url": "…", "provider": "…"}` (a
page read because its site was blocked).

### `media_refs`

One entry per media position, in the order the page shows them (images first, then video),
numbered as the media-capture station numbers them, so one vocabulary covers both routes:

```json
"media_refs": [
  {"ordinal": 0, "kind": "image", "kind_index": 0, "url": "https://media.example.test/image.jpg",
   "outcome": "stored", "sha256": "9f2c…", "content_type": "image/jpeg", "bytes": 183422,
   "key": "media/v1/pending/sha256/9f/2c/9f2c…"},
  {"ordinal": 1, "kind": "video", "kind_index": 0, "url": "https://media.example.test/video.mp4",
   "outcome": "over_duration_cap"}
]
```

* `kind` is `image | video | gif | audio`. `outcome` is one of `stored`, `stored_dedup`,
  `withheld_person`, `withheld_unreadable`, `expired_before_capture`, `too_large`,
  `over_duration_cap`, `not_media`, `fetch_failed`, `store_failed`, `url_refused`,
  `host_refusing`, `http_<nnn>`. `sha256`, `content_type`, `bytes` and `key` are present
  exactly when the outcome is `stored` or `stored_dedup`.
* A **withheld** position carries no `url` (as in the table: a withheld outcome has no URL).
* On a forum, the refs sit on the **post** items (the position is within the post). The
  conversation item's posts name their links; they do not repeat the capture.
* The feed sink writes complete positions as `ghimera.media-binding/1` lines under
  `media/v1/unresolved/<day>/`. Each line carries its source, `<record_source>:<item_id>`
  occurrence ID, `record_id: 0`, the UTC month of publication or the fetch, and
  `ghimera-native/<version>@<egress>` station when an egress is configured. The existing
  resolver assigns the served record ID before publication under `media/v1/manifest/<day>/`
  and insertion into `media.blobs` and `media.record_media`. Older feed references with only
  a hash still pass through the feed.

## Identity: the same ids as the Python watch

The `/2` `item_id` of a page **is** the `ghimera.watch-item/1` `item_id`:
`<record_source>.<watch_id>.<sha256("<watch_id>\n<site_id>:<key>")[:32]>`, where `key` is
the `item_id_pattern`'s `id` group or the canonical URL. The native core computes it
byte-for-byte (conformance: `tools/conformance.py`), and it reads the Python watch's
SQLite state file as its own, so versions continue across the cutover instead of restarting.
A forum post's id is derived from its conversation's (see the forum design).

## Refusals

The writer refuses a line, by code, before anything is stored: `wrong_schema`,
`unknown_field`, `missing_field`, `invalid_item`, `terms_undecided` (no decision covers the
host), `terms_refused` (a `refuse` decision covers it, or a robots claim the decision does
not record), `person_held` (a source full of posts by private persons, with no `--person-ruling`), `empty_item`. A provider's value never enters a refusal message.
