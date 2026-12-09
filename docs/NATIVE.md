# The native core: one collector, in C++

Owner, 9 Dec 2026 (TAIPAN #509, plan `plan/design/ONE-COLLECTOR-PLAN-20261209.md` in TAIPAN):
*"we have one collector ... converge in c++ from the start ... keep it the one pi for now. if we
go native, it can handle it ... forums need to look at how to read it because you need the full
conversation to make sense of it ... yes one collector format."*

This document is the design of `native/` (the `ghimera-native` daemon) as built on branch
`native-core-20261209`. The wire format is [EXTERNAL-ITEM-2.md](EXTERNAL-ITEM-2.md), forums are
[FORUM-CONVERSATIONS.md](FORUM-CONVERSATIONS.md), Python plugins are
[WORKER-PROTOCOL.md](WORKER-PROTOCOL.md), building is [../native/BUILD.md](../native/BUILD.md).

## Shape

```
 specs (ghimera.watch/1 and /2, TOML) ─┐
 decisions (ghimera.decisions/1) ──────┤
                                       ▼
 ┌──────────────────────── ghimera-native (one process) ─────────────────────────┐
 │ scheduler: cron per spec, re-read every minute, never overlaps a watch,        │
 │            revisits and backfill cursors from state, SIGTERM finishes runs     │
 │ policy:    terms gate before ANY request (no decision, no fetch) · robots      │
 │            RFC 9309, rude mode under the recorded owner decision, recorded on  │
 │            every item · blocks recorded and held, never bypassed               │
 │ pace:      one request per host at a time across all watches · jitter ·        │
 │            hourly cap in state · Retry-After persisted · deferral, not sleep   │
 │ fetch:     libcurl HTTP/2 + curl-impersonate (chrome145) · public addresses    │
 │            only, pinned per request · redirects hop by hop · bounded bodies    │
 │ extract:   libxml2 (the parser lxml wraps) · CSS→XPath · dates · forums as     │
 │            conversations (5ch, PTT)                                            │
 │ state:     the Python core's SQLite file, same schema (+ native tables)        │
 │ sink:      taipan.external-item/2 · checks · USPI hold · selection · dedup ·   │
 │            daily cap (spilled, never lost) · gzip create-only · sha256 read-back│
 │            · raw bytes by digest · streamed per site                           │
 └───────────────┬───────────────────────────────────────────────────────────────┘
                 │ ghimera.worker/1 (pipe)
                 ▼
   Python workers: pdf_text, detect_language (today); render, docling/OCR, Telethon, planner (next)
```

## Decisions taken in the build (and why)

| question | choice | why |
|---|---|---|
| HTML parser | **libxml2**, not lexbor | lxml *is* libxml2: the native core reads the same tree the Python core read, so selectors, text and ids agree (conformance below). lexbor parses HTML5 differently and would have moved every body and digest. libxml2 also has XPath, which half the live specs use |
| CSS selectors | translated to XPath (cssselect's rules) | one evaluator; the forms the live specs use are covered, unknown pseudo-classes refuse at load |
| regex | PCRE2 with UTF+UCP, Python `\Z` → `\z` | Python `re` semantics for every pattern in the specs |
| fingerprint | curl-impersonate 2.3.2 (`chrome145`), linked when built with `GHN_IMPERSONATE` | D2. It builds and runs on aarch64 (the prebuilt release; glibc 2.17 floor, BoringSSL inside); without it the core still runs (HTTP/2, a browser User-Agent) and every item says `impersonation: none` |
| state | the Python core's SQLite schema, unchanged | the cutover adopts the node's state: ids and versions continue, nothing is re-collected as "new" |
| C++ standard | C++20 | `std::chrono` time zones (tzdata) for spec zones; TAIPAN's stations are C++17, everything else follows their conventions (CMake ≥ 3.20, Ninja, `-Wall -Wextra`, sanitizer option, ctest) |
| Shift_JIS | read as CP932, the six JIS X 0208 code points put back to their JIS forms | 5ch writes CP932: Python's strict `shift_jis` turns ①, Ⅳ and the like into U+FFFD; the native core keeps them, and agrees with Python everywhere else (wave dash 〜 etc.) |
| memory | items stream to the sink per site and every 2,000 items | a busy 5ch board is ~10,000 posts on first sight; peak RSS 668 MB → 154 MB |
| capped items | spilled beside the state, counted on the receipt | a watch marks what it emits as seen; dropping over-cap items would lose them |
| robots.txt unreachable or throttled | "wait" (asked again in 5 minutes), never "no robots" | the collector kit's fix (INTEG-SRC); Python cached a deny-all for an hour |
| long cooldowns | refused at once as `deferred` | the kit's fix: a 30-minute Retry-After no longer holds a worker asleep |
| on-demand requests, grounding fallback, `records` and `index` seeds | **not ported yet**; refused by name (`seed_kind_not_native`) | the first sources (5ch, PTT) need list, feed and item seeds; the others stay on the Python core until their turn |

## Media through the watches (designed 9 Dec; next milestone after the 5ch/PTT roll)

Owner, 9 Dec ~11:25Z: media must also come "through Ghimera watches", and non-API collectors stay
off GovCloud. The design is fixed here and in the format ([EXTERNAL-ITEM-2.md](EXTERNAL-ITEM-2.md),
`media_refs`), so the 5ch/PTT roll does not wait for it.

* **Where:** the collector on the Pi fetches the media itself, through the same fetch layer (terms
  gate, pace per host, public addresses pinned, redirects re-checked), after the page it came from.
* **USPI first:** a position whose author or account is held is never fetched, and its link is not
  kept (`withheld_uspi`). The check is the media-capture station's.
* **Store:** content-addressed and create-only at
  `s3://taipan/media/v1/pending/sha256/<ab>/<cd>/<sha256>` (`If-None-Match: *`, payload hash =
  content hash, read back). The S3 sink already does create-only and read-back; media adds
  streaming SHA-256 and typing by magic number (never the server's header; an HTML error page is
  `not_media`).
* **Dedup** by SHA-256: a hash seen before (state table `native_media_blobs`) is bound
  `stored_dedup` without a second upload; a 412 means the same thing across nodes and restarts.
* **Bind:** every position goes to the item's `media_refs` and to a `taipan.media-binding/1` line in
  the shared manifest (`s3://taipan/media/v1/manifest/<day>/`), the same lines the media-capture
  station writes. They load into `media.blobs` / `media.record_media` (migration 0151, applied
  9 Dec 11:15:53Z) through one loader, and `record_id` is resolved from `occurrence_id`.
* **Caps (approved):** images 32 MiB; video 512 MiB and 10 minutes (MP4 `mvhd`). Over the cap:
  `too_large` / `over_duration_cap`, with no partial object kept.
* **Recipe switch:** `[sites.media] capture = true` (watch/2, default on for forums and outlets),
  plus optional `kinds` and `hosts` (where media may come from, beyond the site's hosts: imgur,
  twimg and so on, each under a terms decision like any host).
* **Size:** port the station's streaming SHA-256, sniffing, MP4 duration and binding writer
  (≈ 4 h); manifest shipping and the dedup table (≈ 2 h); tests and mutants (≈ 2 h). **≈ 8 agent
  hours**, after the roll.

## What matches the Python core, and how it is held there

`native/tools/conformance.py` runs the Python core (0.4.20) and the native core side by side.

* **408 / 408** on x86_64 and on aarch64 (under qemu, with the Pi's own Debian libraries):
  the canonical digest of all 13 live TAIPAN specs (the pinned `ptt` digest `8668a646…`
  included), 362 item keys and ids, canonical URLs, 15 date forms, content digests, and
  extraction (title, author, date, body, links) on a live 5ch thread (Shift_JIS) and a live
  PTT article.
* **Live id parity:** the same subset specs run by both cores against 5ch and PTT on
  9 Dec 2026 produced the same 60 item ids (36 5ch threads, 24 PTT articles), titles and dates.
* **Known differences, by design:** a CP932-only character in Shift_JIS text (Python: U+FFFD;
  native: the character); a 5ch thread is read whole instead of `/l50`, and PTT pushes are posts,
  so a conversation's text and digest differ from the Python thread item's — the first native
  read of a thread the Python watch already holds is its next **version** (same id), never a new
  item.

## Tests

* `ghn_tests`: 38 unit and integration tests (fake transport for the runner: ids, revisits,
  incremental 5ch reads, whole snapshots, post items once, terms gate before any request,
  robots obeyed/overridden, blocks held, throttles persisted; sink: create-only, read-back,
  dedup, cap and spill, USPI hold, terms, selection, raw bytes). ASan + UBSan clean (clang).
* `native/tools/mutants.py`: 32 mutants, each breaking one rule (id formula, terms gate,
  create-only, read-back, cap, USPI hold, robots tie, IP never kept, push keys, float repr, …):
  **32 killed, 0 survived**.
* `tests/test_native_worker.py`: the Python worker (4 tests).

## Size, in agent hours

| piece | done in this lane | remaining |
|---|---|---|
| format, forum design, docs | 3 | — |
| core (spec, dates, HTML, state, policy, fetch, pace, runner, sink, CLI) | 9 | records/index seeds 3; on-demand requests 2; serve-mode soak 2 |
| tests, conformance, mutants | 3 | — |
| aarch64 + curl-impersonate | 1.5 | first build on the Pi itself (optional) 0.5 |
| forums (5ch, PTT) | 2 | more forum dialects as recipes, ~1 each |
| worker protocol + Python worker | 1 | browser render worker 3; docling/OCR worker 2; protocol plugins with the social sources (in each source's estimate) |
| TAIPAN side | — | `/2` parser (Python) 4; native ingest decoder (N1) 8; Data page and arrivals for `/2` 2 |
| sources onto the core | 5ch and PTT (shadow) | the four other watch sources 4; official_media 4; web_news 10; Naver 8; YouTube 8; Telegram 6; Bluesky 6; first_alert 8 (plan §5, unchanged by going native first, since there is no Python convergence step) |
