# Standing watches: scheduled, targeted, incremental collection

This guide covers the Python compatibility command. The base wheel
includes the parsers for CSS and XPath. Run `ghimera-watch check examples/watch.toml`
offline before starting collection. For native deployments, see [reader
configuration](READERS.md) and [execution profiles](PROFILES.md).

A **watch** (`ghimera.watch/1`) is a recipe for coming back to the
same sources on a schedule and collecting only what is new or changed. It is
an addition: research, collection, the service, delivery and every other
capability are unchanged, and nothing existing is removed or reconfigured.

```bash
ghimera-watch check SPEC.toml...                                   # offline validation
ghimera-watch run   --state DIR --out DIR [--egress NAME] SPEC...   # once, now
ghimera-watch serve --state DIR --out DIR --specs DIR [--egress NAME]
```

`serve` fires each spec in `--specs` at its cron times, re-reads the directory
every minute (a watch is added, changed or removed without a restart), never
starts a watch while its previous run is still going, and writes one JSON line
per run receipt to stdout. SIGTERM finishes the runs in flight.

## The spec

See [examples/watch.toml](../examples/watch.toml).

- **Seeds** per site: `list` (an HTML page's anchors), `feed` (RSS 2.0, Atom, a
  sitemap or sitemap index; DTDs and entities refused), `item` (one page
  watched for change) and `index` (a pointer file such as GDELT's
  `lastupdate.txt`: the files it names that match `index_pointer_pattern`
  are fetched once each, zip or plain, and column `index_url_column` of each
  delimited row is a candidate URL), and `records` (0.4.19: one official JSON
  document, such as a published schedule or a meeting calendar, whose
  records each become an item with no further request; see below).
- **Link rules**: `follow` (regexes a candidate URL must match), `stop`
  (regexes that exclude it), `hosts` (exact hosts; `.example.org` admits the
  domain and its subdomains). `paginate` names list pages; `paginate_order`
  says which way older pages lie (`ascending`: `/list/2` after `/list/1`;
  `descending`: PTT's `index39121.html` before `index.html`).
- **Catch-up and backfill**: when every link on a list page is new, the run
  reads the next older page (up to `max_pages_per_run`), so a gap closes by
  itself. `backfill_pages_per_run` walks a persistent cursor further back each
  run until the list ends.
- **Extraction** per site: CSS selectors, or XPath written `xpath:...`, for
  `title`, `published`, `body` and `author`; `drop` removes chrome from the body
  after title, date and author are read; `title_strip`, `published_pattern`,
  `author_pattern`; `body_redact` with `redact_with` replaces matches in the
  body; `timezone` for zone-less dates; `language` declares the original
  language (otherwise lingua detects it, with Traditional and Simplified
  Chinese told apart by script). When no selector yields text the generic
  reading (page metadata, `article`/`main`/`body`) is used and the item says
  `extraction = "generic"`. PDFs are read with pypdfium2 when installed; else
  the item keeps the list's title and date (`link_only`). Dates are read as
  publishers write them: ISO 8601, `YYYY/MM/DD`, `YYYY年M月D日`, the ROC
  calendar (`民國115年`, `115.11.07`), Japanese eras (`令和8年`), RFC 2822,
  `ctime`, English month names; full-width digits are read as ASCII.
- **Schedule**: five-field cron in `schedule_timezone` (UTC by default).
- **Revisits**: `revisit_after_seconds = [3600, 21600]` re-reads an item at
  those ages (for example, a forum post's replies); a changed page is the next
  version of the same item. Revisits come from the state, so an unchanged
  list page still revisits what is due.

### Records seeds (official JSON calendars, 0.4.19)

A `records` seed carries a `records` mapping:

```toml
[[sites.seeds]]
url = "https://calendar.example.test/public/schedule.json"
kind = "records"
[sites.seeds.records]
path = ""                      # dotted path to the list; empty: the document is the list
id = "{sDate}"                 # stable key of a record (template)
title = "市政廳每日活動行程 {Sch_Date}"
body = "市長：{Sch_Content1}\n副市長：{Sch_Content2}"
event_start = "sDate"          # field holding the start date (required)
event_end = ""                 # field holding the end date
published = ""                 # field holding a publication date
url = ""                       # template; default: the seed URL + "#" + the id
organiser = "海港市政廳"
date_zone = ""                 # default: the site's extraction timezone
format = "json"                # or "csv": the file's rows are the records
require = []                   # fields that must be filled, else the row is skipped
```

A `path` segment written `name[]` joins the lists of its members
(`data.bulletinList[].articleList`). At least one of `event_start` and `published` is
named; an announcement dated only by `published` has no event fields and its body
opens with that date. Templates are plain `{field}` placeholders over a record's top-level fields; a
missing field refuses that record (`record_unreadable`), as does a start date
that does not read (ISO, `YYYYMMDD`, `YYYYMMDDHHMMSS`, or any form above). Each
item's body opens with the date line (`2026-11-28 港務委員會：115年港區年度大會`,
with ` – end` for a span), and the item carries `event_start`, `event_end` and
`organiser`. The document is read conditionally; an unchanged document emits
nothing, and a record whose content or date changes is the next version of its
item. A document capped by `max_items_per_run` is read again next run for the rest.
The fields added in 0.4.19 are left out of a spec's canonical form and of an
item's line when unused, so specs approved under 0.4.18 keep their digests.

## Change detection and stable ids

The state directory (owner-only, 0700) is one SQLite file. List pages and items
are asked for with `If-None-Match`/`If-Modified-Since` when a validator is
held; a 304, or an unchanged content digest (title, date and body,
whitespace-normalised), is `unchanged` and emits nothing. `item_id` is
`<record_source>.<watch_id>.<sha256(watch_id, site_id, key)[:32]>`, where the
key is the `item_id_pattern`'s `id` group or the canonical URL: the same
document keeps its id across runs and URL spellings, and `version` counts its
changes (`change = "new"` or `"changed"`).

## A fast human pace

One request at a time per host, across every watch in the process; a uniform
jittered gap between `min_delay_seconds` and `max_delay_seconds` after each
request to the same host; a rolling `hourly_cap` per host kept in the state
(it holds across runs and restarts); a global bound on simultaneous requests.
Throttle statuses (429/503 by default) cool the host for the backoff (doubling,
capped) or the server's `Retry-After` when longer. A cooled host waits without
holding a global slot, so other hosts keep moving: fast overall comes from many
hosts in parallel, never from hammering one.

Requests use curl_cffi's browser impersonation (`impersonation_profile`,
`chrome145` by default: a real browser's TLS, HTTP/2 and headers) with an
optional `Accept-Language`; redirects are followed hop by hop and every hop
must resolve only to public addresses; bodies are cut at `max_body_bytes`.

## Blocks are recorded, never bypassed

Robots are read once per origin per hour and honored (a 4xx on `/robots.txt` itself
means no robots file, RFC 9309 §2.3.1.3, and is not a block), unless the site records
an exact override with its `reason` and `decided_by`; every item admitted by an
override carries both. The `Content-Signal` of the `User-agent: *` group is
kept on every item. A challenge, login or paywall page (the core's
`html_barrier`), or a 401/403/407/451, is recorded as `blocked` with its reason;
the host is held for `blocked_retry_seconds` (6 h by default) and then asked
again at the same pace. Nothing is solved, no other route is tried and no
CAPTCHA is touched. Cookies are sent only where a site declares them with a
`cookie_reason` (for example a site's own age gate).

### Rude mode: the deployment's recorded robots decision (0.4.19)

`ghimera-watch serve|run --robots-decision FILE` reads a `ghimera.watch-robots/1`
decision (`mode = "recorded_override"`, `decision_id`, `decided_by`, `reason`,
`rulings`), the counterpart of the mission collector's recorded override. Under it
the hosts of every standing spec (and of a site's grounding fallback) are read past
robots rules; robots.txt is still read, for its `Content-Signal`. Every item it
admits says `robots = "overridden"` and `robots_reason =
"robots_override:<decision_id>:<decided_by>:<reason>"`; the receipt carries
`robots_decision` and `robots_overridden` (per host, the fetches it let past a robots
rule). It never applies to on-demand requests, and it changes nothing about blocks,
logins, cookies or the pace.

### Grounding fallback for a blocked site (0.4.19)

A site may declare what it is for, in words:

```toml
[sites.grounding]
query = "12th Harbour Forum 2026 dates venue"
max_hosts = 3     # cited hosts read, other than the site's own
max_pages = 6     # pages read from them
results = 8       # leads asked for (the mission collector's results_per_query)
```

When the site is blocked in a run (a block or challenge, an unavailable answer other
than 404/410 such as a 307 challenge or a 412, a throttle, a failed fetch), the watch
asks the grounded search that `--grounding FILE` binds (`ghimera.mcp-leads/1`, the
mission collector's `[search]`: a search tool with Google Search
grounding, for one), once per blocked site per run, with the mission collector's 300 s
deadline and 8 MiB bound. It reads the cited pages of the top `max_hosts` hosts that
are not the site's own, at the same pace, under the same robots decision, blocks and
change detection. Each item carries `grounded_from` (the blocked site),
`grounding_query`, `citation_url` and `grounding_provider`, and its `site_id` is
`<site>.grounded`; the receipt's `grounded` list says, per blocked site, what
triggered it, how many leads came back, which hosts and how many pages were read, or
why the grounding refused (`grounding_unavailable` when the node has no binding or
bearer, the provider's refusal code otherwise). The bearer comes from the environment
variable `--grounding-bearer-env` names and is never printed or written. Nothing
here touches the blocked site again by another route.

### Grounding with a Gemini key (0.4.20)

`--grounding` may name a `ghimera.gemini-grounding/1` binding instead (`model`,
default `gemini-3.6-flash`; `endpoint`; `key_env`, default `GEMINI_API_KEY` then
`GOOGLE_API_KEY`; `resolve_timeout_seconds`, 8). The node then asks Gemini with
Google Search grounding directly, with the key from its
environment, and turns each grounding chunk into a lead, reading Google's redirect
link's `Location` without following it. The budget is unchanged: one question per
blocked site per run, three hosts, six pages. On-demand requests run under the robots
decision only with `serve --requests-under-decision`; they never ground.

## Output

`DirectoryWatchSink` writes `<out>/<record_source>/YYYY/MM/DD/<watch_id>.<run_id>.items.jsonl`
(one `ghimera.watch-item/1` per line) and `….receipt.json` (`ghimera.watch-run/1`:
list pages, candidates, new/changed/unchanged/skipped counts per site, per-host
requests, 304s, throttles, blocks and caps, and every refusal with its reason).
Files are 0600, written to a temporary name and renamed. The original text is
kept in its language and script; translation is a consumer's step.

## Acceptance

`tests/test_watch.py` covers spec validation, cron, dates, extraction
(selectors, generic, feeds, encodings, redaction), catch-up and backfill,
304/unchanged/changed versions with stable ids, revisits, per-host
serialization and jitter, hourly caps, `Retry-After`, block recording and
holding, robots honor and override, index seeds and the sink. A bounded live
run against real publishers is an operator's acceptance, not a unit test.

## On-demand targeted runs

`ghimera.watch-request/1` (`WatchRequest`) names `urls` (read once each),
`lists` (list or feed pages, with optional `follow` patterns), `terms` (keep only
list and feed links whose text or URL contains one; terms do not search the
web), `hosts`, and bounds: `max_items`, `max_pages_per_site`,
`deadline_seconds`. It also names `request_id`, `record_source`, `requested_by`
and `reason`. It becomes a one-time spec (`watch_id = "req-<request_id>"`, one
site per host, generic extraction) run once by the same runner: same pace,
change detection, block recording and sink. A request never overrides robots
and never sends cookies.

    ghimera-watch request REQUEST.json --state DIR --out DIR --allow-sources a,b
    ghimera-watch serve ... --requests DIR --allow-sources a,b

`serve` runs each `*.json` in `--requests` once and moves it to `done/`. A
request whose `record_source` is not in `--allow-sources` is refused by name.
