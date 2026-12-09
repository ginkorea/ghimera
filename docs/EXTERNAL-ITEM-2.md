# `taipan.external-item/2`: the one collector format

Decision D9 (owner, 9 Dec 2026): **one collector format.** Every item the Ghimera collector
hands the platform's feed is a `taipan.external-item/2` line. `ghimera.watch-item/1` is
retired as a wire format once the platform's parser reads `/2`; until then the Python watch
keeps writing it, and the native core runs in shadow beside it (ids compared, not lines).

`/2` is `taipan.external-item/1` (TAIPAN `src/taipan/contracts/external_item.py`) with
four additions and nothing removed or renamed:

1. `record_source` admits the standing-watch sources (`ptt`, `mnd_pla_activity`, `jso`,
   `prc_official`, `outlet_fetch`, `calendar`) beside the nine `/1` sources;
2. a `watch` block: the standing watch's provenance that `/1` had no home for;
3. `event` and `grounding` blocks, for records seeds and the grounding fallback;
4. `conversation` and `context` blocks, for forums (design: [FORUM-CONVERSATIONS.md](FORUM-CONVERSATIONS.md));
5. a `media_refs` list: every media position of the item and, where the collector captured it,
   the stored object (owner, 9 Dec ~11:25Z: media comes through the Ghimera watches too).

A `/1` reader that ignores unknown blocks reads a `/2` line as the same posting. TAIPAN's `/1`
parser is strict (unknown fields refuse), so the platform reads `/2` with a `/2` parser:
that parser, and the native ingest decoder after it, are TAIPAN-side steps (plan N1), not
this repository's.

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
| `schema` | `taipan.external-item/1` | `taipan.external-item/2` |
| `record_source` | nine sources | nine sources + six watch sources |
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

* `collector` `ghimera-native`; `version` the core's version (`0.5.0`).
* `fetched_at` an instant with its offset.
* `user_agent` the identity presented: `impersonate:chrome145` when the TLS/HTTP2/header
  fingerprint is a real browser's (curl-impersonate), else the literal User-Agent header.
* `rate` the per-host pace in force, requests per second: `2 / (min_delay + max_delay)`.
* `robots` `allowed`, `api_terms`, or `robots_override:<decision_id>:<decided_by>` (rude
  mode; the `/1` pattern). The full ledger string with the reason is `watch.robots_reason`.
* `terms_decision_id` the decision in the deployment's `ghimera.decisions/1` file that
  covers the host. **No decision, no fetch** (D4): the core refuses before any request.

### `provider_record` for a fetched page

A page has no provider JSON. The verbatim record is the response itself, bounded:

```json
{"http": {"status": 200, "content_type": "text/html", "charset": "Shift_JIS",
          "etag": "", "last_modified": "", "final_url": "https://…/", "hops": []},
 "raw": {"key": "platform-curated/external/raw/forum_web/2026/12/09/<sha256>.html.gz",
         "sha256": "<sha256 of the original bytes>", "bytes": 2104331}}
```

`raw` is present when the deployment keeps original bytes (`--raw-store`): the response
body, gzip, create-only under its own digest, so a better selector is a reprocessing run and
never a re-crawl (plan §3). Without it, `raw` is absent and `body_sha256` still names the bytes.

### `watch`

```json
{"watch_id": "fivech", "spec_sha256": "bd62…", "site_id": "5ch.army", "item_kind": "forum_thread",
 "run_id": "20261209T091901Z", "change": "new", "final_url": "https://…", "http_status": 200,
 "content_type": "text/html", "content_sha256": "…", "body_sha256": "…",
 "extraction": "selectors", "language_source": "declared",
 "published_raw": "2026-12-09T18:17:20.52+09:00", "published_precision": "second",
 "link_text": "…", "links": ["…"], "egress": "taipan-collect-hawaii-01",
 "robots_reason": "robots_override:2026-11-07-watch-rude-mode:owner:public-interest …",
 "content_signal": "search=yes,ai-train=no", "impersonation": "chrome145",
 "watch_item_id": "forum_web.fivech.6c08…"}
```

Every field of `ghimera.watch-item/1` that `/1` had no home for lives here, under the same
name. `watch_item_id` is present only when the `/2` `item_id` differs from the watch item id
(it never does for a thread or an article; a forum **post** item names its conversation's).

### `event` and `grounding`

`event` = `{"start": "…", "end": "…", "organiser": "…"}` (a records seed's calendar entry).
`grounding` = `{"from_site": "…", "query": "…", "citation_url": "…", "provider": "…"}` (a
page read because its site was blocked).

### `media_refs` (designed 9 Dec; built in the milestone after the 5ch/PTT roll)

One entry per media position, in the order the page shows them (images first, then video),
numbered as the media-capture station numbers them, so one vocabulary covers both routes:

```json
"media_refs": [
  {"ordinal": 0, "kind": "image", "kind_index": 0, "url": "https://i.imgur.com/AbC.jpg",
   "outcome": "stored", "sha256": "9f2c…", "content_type": "image/jpeg", "bytes": 183422,
   "key": "media/v1/pending/sha256/9f/2c/9f2c…"},
  {"ordinal": 1, "kind": "video", "kind_index": 0, "url": "https://video.twimg.com/…/x.mp4",
   "outcome": "over_duration_cap"}
]
```

* `kind` is `image | video | gif | audio`. `outcome` uses the closed vocabulary of
  `media.record_media.outcome` (TAIPAN migration 0151): `stored`, `stored_dedup`,
  `withheld_uspi`, `withheld_unreadable`, `expired_before_capture`, `too_large`,
  `over_duration_cap`, `not_media`, `fetch_failed`, `store_failed`, `url_refused`,
  `host_refusing`, `http_<nnn>`. `sha256`, `content_type`, `bytes` and `key` are present
  exactly when the outcome is `stored` or `stored_dedup`.
* A **withheld** position carries no `url` (as in the table: a withheld outcome has no URL).
* On a forum, the refs sit on the **post** items (the position is within the post). The
  conversation item's posts name their links; they do not repeat the capture.
* The same positions are written as `taipan.media-binding/1` lines to the shared manifest
  (`s3://taipan/media/v1/manifest/<day>/`), which loads into `media.blobs` and
  `media.record_media` unchanged: `source` = the record source, `occurrence_id` =
  `<record_source>:<item_id>` (the record path's id), `record_id` = 0 until the loader resolves it
  from `occurrence_id` (the collector runs before ingest assigns one), `filed_month` = the month
  of `published_at` (else of the fetch), and `station` = `ghimera-native/<version>@<egress>`.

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
not record), `uspi_held` (a source held by the owner's US-persons posture, without the ruling
named), `empty_item`. A provider's value never enters a refusal message.
