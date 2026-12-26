# Native collector architecture

`ghimera-native` runs scheduled standing watches and bounded missions. The
[collection API](COLLECTION-API.md) controls both modes. [Execution profiles](PROFILES.md)
can share site definitions with the research service and automate approved launches. See the
[item format](EXTERNAL-ITEM-2.md), [forum extraction](FORUM-CONVERSATIONS.md),
[worker protocol](WORKER-PROTOCOL.md), and [build guide](../native/BUILD.md).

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
 │ sink:      ghimera.external-item/2 · checks · person hold · selection · dedup ·   │
 │            daily cap (spilled, never lost) · gzip create-only · sha256 read-back│
 │            · raw bytes by digest · streamed per site                           │
 └───────────────┬───────────────────────────────────────────────────────────────┘
                 │ ghimera.worker/1 (pipe)
                 ▼
   Python workers: pdf_text, detect_language, and optional ground_search, render, read_document, Telethon
```

## Shared readers and site overrides

See [Adding a site or reader](READERS.md) for a working recipe and extension points.
The typed registry in `registry.hpp` and `reader.cpp` supplies seed names, reader
routes and ordered ability hooks. Existing configurations infer their abilities.
The native [ability list](READERS.md#choose-abilities) can make the selection explicit.
Mapped comments use a common delivery engine and separate adapters for article
pages, thread APIs and video replies. [Benchmarks](NATIVE-BENCHMARKS.md) cover each migration.

Standing watches and missions use the same C++ runner for policy checks, fetching,
pacing, checkpoints, and delivery. A reader supplies the navigation and parsing
behavior for a response format. Keep outlet hosts, seeds, URL rules, and selectors
in the deployment's private recipes.

For ordinary pages, `PageNavigation` compiles the site's link rules once per discovery pass.
It applies exclusions and scope before deciding which links are sections, articles or next
pages. `PageCollector` uses the configured parser for listings, feeds and individual articles
and returns the extracted article. `Revisit` checks scheduled ages for the runner and store.
A late article advances one visit at a time, while a complete comment scan covers all elapsed ages.
The runner retains the fetch, credentials, policy
decisions, budgets and atomic checkpoint writes. Mixed seeds still share those budgets.

The same extraction settings can be used with a standing watch, a bounded mission and
the research page source. Research supplies its own URL and scope. A private acquisition
has its own watch identity and page namespace. No collector carries a cursor between them.
The native test `one_page_collector_keeps_standing_mission_and_research_reads_independent`
exercises those paths and checks that the scheduled revisit emits version two.

Publishers can combine RSS or Atom, sitemaps, listing pages, and direct article
URLs. Outlets with similar markup or comment formats can use
[shared publisher profiles](COLLECTION-API.md#shared-publisher-extraction-profiles)
and override individual fields in their recipes. One outlet can share the article
profile with others and supply its own comment mapping.

Forums use the C++ `ForumAdapter` interface. 5ch provides the URL for a numbered
continuation and parses its post and reply structure. PTT supplies its full-article
and comment parser. When the transport truncates a response or an unconditional
forum read returns HTTP 304, the runner preserves the saved prefix and leaves the
revisit due for a later run.

When a numbered 5ch view returns HTTP 404 or 410, the next eligible run requests
the full thread within its usual request budget. The recovery stays pending
through restarts until the full response supplies posts. Later revisits can use
numbered continuation again.

Forum boards save newly discovered threads in the shared SQLite discovery queue.
An unread thread can survive a temporary fetch or extraction failure, a full
run, and a rolling board listing. Discovery keeps the original listing URL for
checkpoint transfer. The native adapter still fetches the canonical thread URL.
On rollback, the incumbent watch drains the transferred queue through its
durable spool.

## The two browsers

The collector can run a page's scripts in a sealed Chromium of its own (`--browser FILE`) and read
through the tab a person keeps open (`--attended-browser FILE`), without the Python worker. Without
these options the worker does both, as before. [NATIVE-BROWSER.md](NATIVE-BROWSER.md) has the settings.

## Watches from files, without the API

`check`, `run`, `serve` and `request` do what the Python `ghimera-watch` did, from the same files.

* `check SPEC...` prints one line per file: the digest, the record source, the site ids and the next
  run. `ok` is false when the file does not load, or when items can't be delivered under its
  `record_source`.
* `run SPEC...` reads the files at the same time and prints their receipts in the order given.
  `--run-id ID` names the run.
* `serve --specs DIR` looks at the folder every minute. A new file, or one with any change, gets its
  next time from its present schedule and a line that says so (`watch_id`, `spec_sha256`,
  `next_run`). A removed file stops. A running watch is never started twice. SIGTERM finishes the
  runs in flight.
* `serve --requests DIR` answers each `ghimera.watch-request/1` file (`*.json`) once and moves it to
  `DIR/done`. A file that can't be admitted is answered with `refused` and moved too. `request FILE`
  answers one file. A request may write the sources in `--watch-request-sources`, or else those in
  `--allow-sources`; with neither, none. A request that meets its deadline delivers what it has read
  and says `failed: "deadline"`. Four requests run at a time.
* `--watch-out DIR` also writes the older files,
  `<record_source>/<YYYY>/<MM>/<DD>/<watch_id>.<run_id>.items.jsonl` (`ghimera.watch-item/1`) and
  `.receipt.json` (`ghimera.watch-run/1`) beside it. The folder must exist. Items wait in the same
  state tables Python used, so a stopped run's items are written by the next one. Items that
  `ghimera.external-item/2` knows and the older format does not (forum threads and posts) are written
  with their text; records withdrawn at the source are left out.
* `--any-source` delivers under any valid `record_source` name. Without it, only the names in
  [the item format](EXTERNAL-ITEM-2.md) are delivered, and a watch with another name is refused
  before anything is fetched.

## Putting a site live

`golive` is for a person who has written a config; [GOLIVE.md](GOLIVE.md) walks through it, for both ways of running the
collector. It does what a careful owner would do by hand:

```
ghimera-native golive mysite.toml --specs DIR --decisions decisions.toml --decision mysite-decision.toml
```

DIR and `decisions.toml` are what `serve` was started with. The command checks the config and its decision, reads a few
pages of the site as `try` does, and prints for each site what came of it: items, comments, dates, and what was refused
and why. Then it says what would change, and changes nothing.

* `--yes` does it. The decision is added at the end of the first `--decisions` file, then the config is put into DIR, each
  file in one step. `serve` reads the folder every minute, and with `--reload-decisions` the decisions before each run.
  The collector is never stopped, restarted or signalled.
* `--dry-run` says only what would change and contacts no site.
* `--undo WATCH --yes` puts back what the last golive of that watch replaced, or takes the watch out. Its decision goes
  too, unless another live watch is read under it. What was replaced or taken out stays in `DIR/.golive/WATCH.json`.
* `--replace WATCH` is needed when the config would change a watch that is live already.
* `--anyway` is needed when the trial found nothing on one of the sites.

It refuses a config that does not load, a site with no decision to collect it, a decision that would change how another
live watch is read, a decision with a `[robots]` table (it would hold for every site), and a file that somebody changed
since golive wrote it.

A collector run as `api` must be handed the watch too: name its socket with `--api SOCKET`, or its port with
`--api http://ADDRESS:PORT --api-token VARIABLE`. After the same checks and the files, golive registers or changes the watch
through the [collection API](COLLECTION-API.md#configure-and-start), reads it back, and says when the site is read first.

* It compares `--specs`, `--decisions` and the record source with what the service was started with, where the service
  says it (`GET /manifest`; an older one does not, and golive says so).
* A new decision needs a service started with `--reload-decisions`. Without it golive changes nothing and says what to do.
* To change a live watch it pauses it, waits for a run in progress to end (`--wait SECONDS`, 300), stops the old version and
  starts the new one. A watch that was paused stays paused. A change of the outlets of a `web_news` outlet watch goes through
  the publisher refresh instead, with no pause.
* The service changes a watch only in what leaves its place in each site alone: schedule, pace, limits, title. Changed sites
  need a new `watch_id`, and golive says so before it changes anything.
* When the service refuses, or on Ctrl-C while it waits, the version from before goes on and the files are put back. After a
  `kill -9`, the same command again finishes the work.
* `--undo WATCH --api ...` takes the watch out of the service, or hands it the version from before.

## The language of a text

A site's `language` says it once for all its pages. Where it is left out, `[sites.extraction.detect_language]` has the
collector tell it: by the script where that settles it, and between languages that share one by their commonest words.

```toml
[sites.extraction.detect_language]
languages = ["zh", "ja", "en"]   # the candidates; left out: zh ja en ko ru vi id ms tl th fr de es
min_chars = 20                   # a shorter text is not judged
max_chars = 3000                 # how much of it is looked at
min_confidence = 0.9
min_margin = 0.5                 # how far the best candidate must lead the next
```

An empty table takes the defaults. Traditional and Simplified Chinese are told apart by the characters that only one of
them has. A text that shows too little, or looks like a language that was not asked for, stays undecided. With `--worker`
the Python worker (lingua) is then asked, and its answer counts when it is a candidate. `provider_record.language_check`
says what was found, how sure it is, what settled it (`script`, `words` or `worker`), and whether the language that the
recipe or the page itself declares disagrees. `--detect-languages` does this with the defaults for every site that names no
language and has no table. `tools/language_agreement.py` compares the answers with lingua's.

## Pages in a locked-down process

With `--sealed-pages FILE` the program parses pages in children of its own, each in bubblewrap with no network, no other
process, no file but the libraries it needs, and none of the collector's environment. `examples/native-sealed-pages.toml`
holds the settings. A page that crashes the parser, or uses up its time or memory, is refused and costs nothing else. The
child is told a site's reading rules, never its cookies or session. What is read is the same either way.

This covers articles, lists, feeds, sitemaps, forum threads, comments, ranked charts and the test for a human check. Naver,
YouTube and First Alert seeds are parsed inside the collector, so a site with those is refused under this option.
`sealed.hpp` is the sandbox and `pages.cpp` the reading.

## Every version of an address

`--source-versions FILE` keeps each version of chosen addresses, as the site sent it, in one owner-only file. FILE holds the
Python version's `[source_refresh]` table (`examples/source-refresh.toml`), and either version reads the other's store. An
address is kept when its answer is whole, came without a redirect, and differs from the version before; an answer marked
no-store leaves a mark without content. Nothing is deleted: when the store is full the page is refused as
`original_not_kept`. `ghimera-native source-versions --config FILE [--url URL] [--save DIR]` checks the whole chain, lists
it, and writes the originals out.

## A log of each run, and its pages as they came

`--records FILE` (run, serve, request, api) is off unless it is given. The file is `ghimera.records/1`:

```toml
schema = "ghimera.records/1"
[journal]                     # one owner-only folder per run: header.json, ledger.jsonl, summary.json
schema = "chimera.run-journal-config/1"
directory = "/var/lib/ghimera/run-logs"
max_record_bytes = 1000000
max_journal_bytes = 100000000
max_summary_bytes = 1000000
max_records = 100000
[source_work]                 # optional: every page is saved before it is read
schema = "ghimera.source-work/1"
max_operations = 5000
max_page_bytes = 10000000
max_result_bytes = 10000000
max_operation_bytes = 21000000
max_store_bytes = 2000000000
database_timeout_seconds = 5
```

The limits have no defaults. A run that reaches one stops asking sites, since what it does could no longer be
recorded, and nothing here deletes old logs. Each line of `ledger.jsonl` carries the digest of the line before it,
and `summary.json` seals the last one:

```
ghimera-native run-log       --records FILE --run-id ID    # 0 whole and sealed, 1 whole but never sealed, 2 changed or damaged
ghimera-native originals     --records FILE --run-id ID
ghimera-native model-calls   --records FILE --run-id ID    # calls with no known outcome; --observe ROW, then --give-up ROW
```

Watches that start together share a run id, so their logs are `ID`, `ID.2` and so on; the receipt's `run_log` names it.
After a crash the next run of the watch reads the saved item pages in place of the site. List pages are asked for again,
because they are out of date by then. The formats are the Python collector's, and `tests/test_records_python.py` holds
the two versions to each other. A watch's own log is the exception: its header names the recipe by digest, because the
recipe can hold cookies, so the Python reader does not take it.

`model_log.hpp`, `run_vectors.hpp` and `search_history.hpp` wrap a model, an encoder and the searcher: the call is
written before it is sent, a saved answer is used again, and a call whose outcome is unknown is held until a person decides.

## Research questions, from a job file to a sealed result

`research` does what the Python `ghimera` command did: it plans searches, reads and judges pages, writes an answer
with quotations, has it reviewed, and goes round until the answer is accepted, a limit is reached or nothing new
turns up. The recipe, request and job files are the Python version's, as TOML or JSON
([a job](../examples/collector-command.toml), [a recipe](../examples/collector.toml)).

```bash
ghimera-native research --job FILE --max-job-bytes N --decisions FILE [options]
ghimera-native research --check OUTPUT [--with-records]   # 0 sound, 1 not, 2 unreadable
```

| Option | Default | What it does |
|---|---|---|
| `--job FILE` | needed | `chimera.collector-command/1`, or `ghimera.collector-command/2` to `/9` |
| `--max-job-bytes N` | needed | the job file may be no longer |
| `--decisions FILE` | needed to read pages | which sites may be read, as for every other command; repeatable |
| `--source NAME` | `web_news` | the record source that those decisions name |
| `--go-on` | off | takes the job's own run up again where it was last saved |
| `--store FILE` | none | the store of kept pages, for searching it and answering from it |
| `--documents FILE` | none | this machine's `ghimera.native-documents/1` (bubblewrap, PDFium, Tesseract); needed with `[document_extraction]`, `[visuals]`, `[pdf_transcription]` and `[local_inputs]` |
| `--state DIR` | the run's own | pacing and robots rules shared with other runs |
| `--test-server ADDRESS:PORT` | none | a loopback server that tests read from |

It ends with 0 when the question is answered, 1 when the run ended without an answer, 2 when the job was refused,
3 when it is paused at a checkpoint and 130 when it was stopped. Standard output holds one JSON receipt. The first
line on standard error is the Python version's word for a failure and the second says why.

The output folder is made for this one job and holds `result.json` and `manifest.json` with its digests. `--check`
works the result out again from its own pages: digests, quotations, places in the text, counts, marks and the reason it
ended. `--with-records` also holds it to the run's log. A result that fails the check at the end of a run is still
sealed, so that a paid run is not lost, and the command ends with 2.

What a run may be told with its recipe:

* `[journal]`, `[model_work]` and `[source_work]` write every model call, encoding and page down before it is used.
* `[continuation]` with a job of `execution.suspend_after_rounds` pauses after that many rounds; `--go-on`, or a job with
  `operation = "resume"`, goes on.
* `[research_recovery]` lets a run that was cut off go on from its latest saved place (`checkpoint.json`,
  `research-control.json` or `source-control.json` in its log folder). Its forms `/1` to `/7` each take only their own
  settings, as in Python. A model call whose outcome nobody knows is never sent again by itself: a job with
  `operation = "observe_model_unknown"` shows it, and `"reconcile_model"` gives the one new attempt a person allows.
* `[research.retained_evidence]` answers from pages kept by earlier runs, and may do so before the first search.
* `[graph]`, `[semantics]`, `[identity_automation]` and `[graph_planning]` keep the research graph as the run goes.
  Its files are read back when a run goes on, so nothing is written twice.

* `query_control = "serial_acknowledged"` writes each search and each question to the store down before it is asked
  (`query_intent`) and the whole answer after it (`query_ack`). The store then needs its own `encoding_recovery`.

How pages are come by and read is in the same recipe, in the Python version's own sections:

| Section or setting | What it does here |
|---|---|
| `[browser]` | the sealed browser runs the scripts of a page that has no text without them |
| `[human_browser]` | the owner's own Chromium, for its `allowed_hosts` |
| `human_assistance` (job file) | how the owner is asked at a login in that browser: `ghimera.terminal-assistance/1` on the terminal, with command form `/3`, or `ghimera.assistance-directory/1`, a folder that other programs answer in, with every form |
| `[document_extraction]` | PDF and Word files, with these limits on top of those of `--documents`. Only `pdf_pipeline = "native"` without `do_ocr` and `do_table_structure` |
| `[pdf_transcription]`, `[visuals]` | scanned PDFs and pictures; what was read in them is in the page's record and in the graph |
| `[local_inputs]` and the request's `local_documents` | files of the owner's own, read before the first search; the log names a file by its digest, never its place |
| `[[source_feeds]]` | RSS, Atom and JSON lists as pages whose entries are followed |
| `[source_refresh]` | pages kept earlier are asked for with their `ETag` or date, and used again on a 304 |
| `[[source_sessions]]` | request headers for the pages that a session names, their values from `credentials_path` |
| `[transport]` | which hosts go through Tor; each row of the log says which way a page came |
| `[cadence]` | extra random wait up to `jitter_seconds`, and the growing wait after `throttle_statuses` |

| Setting | Limits here | The page reader's own setting |
|---|---|---|
| `user_agent` | one line | the `User-Agent` of every request, as written; nothing else about the request changes |
| `retry_budget` | 0 to 5 | `pace.max_retries` |
| `http.max_response_bytes` | from 1024 | `max_body_bytes`; a longer page is refused (`bound_exceeded`), not cut |
| `http.max_header_bytes` | 256 to 262144 | `max_header_bytes` |
| `http.max_redirects` | 0 to 20 | `max_redirects`; each hop waits its turn and has its own row |
| `[extraction]` `pruning_threshold`, `pruning_threshold_type`, `min_word_threshold` | as in Python | `strong_reader`, for every page |
| `[extraction.fast_reader]` `min_text_chars` | as in Python | `strong_reader.when = "thin"`: only for pages that gave less text |
| `[extraction.recovery]` `mode = "disabled"` | | a site with a profile is read by its profile alone; without its text the page is refused |

`per_host_concurrency` and `http.conditional_cache_entries` have no effect: a site is always asked for one page at a
time, and pages are kept for a second look only by `[source_refresh]`.

`challenges` is refused: a site that shows a human check is recorded as blocked and left alone. So are PDF models of
the `standard` pipeline and browsers other than the machine's own Chromium. Re-ranking needs a model runtime on the
machine, and is refused without one. A caller of the service names no files of this machine, so a run sent to
`POST /runs` cannot have `local_documents`.

`question` takes the same sections, with `--documents FILE`, `--local-documents FILE`, `--credentials FILE` for the
sessions and `--assistance FILE` for `[human_browser]`.

## The research graph

`graph.cpp` keeps what a research run saw: the question, its searches, the addresses, the pages with their words,
and what a recipe's own roles and relations say about them. The files are the Python core's, byte for byte:
`SINK_PATH/RUN_ID/000000000000.json` and up, each naming the digest of the one before. A file is written once, and
every read checks all of them again: digests, order, limits, and each claim's exact words on its page.

`graph_records.cpp` holds the shape of every record in one table, with the rules that tie fields together.
`graph_semantics.cpp` and `graph_identity.cpp` hold the AI jobs: what is asked, how a reply is held to the exact
words of a page, the second model's check, and what a refused call leaves behind. `graph_planning.cpp` makes the
view of the graph that the next plan is written from. The jobs see a server only as `AiModel` and `Encoder`.
The requests, instruction texts and reply schemas are those of the AI roles (`ai_role.hpp`, `ai_texts.inc`), and calls
go into the run's log through `ModelLog`; a changed word changes the digests in `tests/fixtures/graph_jobs.json`, which `tools/graph_fixtures.py` makes
by running the core.

A person reads a graph and decides about names with

    ghimera-native graph check RECIPE.toml RUN_ID                  digests, limits and evidence of every file
    ghimera-native graph show RECIPE.toml RUN_ID                   every node, relation and decision as JSON
    ghimera-native graph names --on 2024-05-01 RECIPE.toml RUN_ID  who is who on that day; without --on, only what holds always
    ghimera-native graph questions RECIPE.toml RUN_ID              names that may be one, and claims that conflict
    ghimera-native graph decide RECIPE.toml RUN_ID DECISION.toml   records one decision, never erasing an earlier one

`--log ROWS.jsonl` gives the run's log, which a graph with AI decisions needs. A decision file is

    operation = "merge"            # or split, or retract
    members = ["entity:…", "entity:…"]   # retract names none
    retracts = []                  # ids of earlier decisions that this one takes back
    authority = "who decided"
    reason = "why"
    valid_from = 2020-01-01        # both dates may be left out
    [[evidence]]
    page = "document:…"
    quote = "the exact words on that page"
    occurrence = 0                 # which one, when the words are there more than once

## Decisions taken in the build (and why)

| question | choice | why |
|---|---|---|
| HTML parser | **libxml2**, not lexbor | lxml *is* libxml2: the native core reads the same tree the Python core read, so selectors, text and ids agree (conformance below). lexbor parses HTML5 differently and would have moved every body and digest. libxml2 also has XPath, which half the live specs use |
| CSS selectors | translated to XPath (cssselect's rules) | one evaluator; the forms the live specs use are covered, unknown pseudo-classes refuse at load |
| regex | PCRE2 with UTF+UCP, Python `\Z` → `\z` | Python `re` semantics for every pattern in the specs |
| fingerprint | curl-impersonate 2.3.2 (`chrome145`), linked when built with `GHN_IMPERSONATE` | D2. It builds and runs on aarch64 (the prebuilt release; glibc 2.17 floor, BoringSSL inside); without it the core still runs (HTTP/2, a browser User-Agent) and every item says `impersonation: none` |
| state | the Python core's SQLite schema, unchanged | the cutover adopts the node's state: ids and versions continue, nothing is re-collected as "new", and items Python had staged in `archive_delivery_items` go out with the watch's next run |
| C++ standard | C++20 | `std::chrono` time zones use tzdata to interpret recipe time zones |
| Shift_JIS | read as CP932, the six JIS X 0208 code points put back to their JIS forms | 5ch writes CP932: Python's strict `shift_jis` turns ①, Ⅳ and the like into U+FFFD; the native core keeps them, and agrees with Python everywhere else (wave dash 〜 etc.) |
| memory | items stream to the sink per site and every 2,000 items | a busy 5ch board is ~10,000 posts on first sight; peak RSS 668 MB → 154 MB |
| capped items | spilled beside the state, counted on the receipt | a watch marks what it emits as seen; dropping over-cap items would lose them |
| robots.txt unreachable or throttled | "wait" (asked again in 5 minutes), never "no robots" | the collector kit's fix (INTEG-SRC); Python cached a deny-all for an hour |
| long cooldowns | refused at once as `deferred` | the kit's fix: a 30-minute Retry-After no longer holds a worker asleep |
| `records` seeds | JSON and CSV rows with stable source IDs, date mappings, event metadata, and conditional document reads | compare the same item with Python state, and retry a document when its per-run cap leaves work |
| `index` seeds | publisher pointers, historical windows, and delimited text or ZIP archives | per-seed file budgets and a durable SQLite frontier hold work across article caps, throttles, and restarts |
| grounded discovery | an installed search worker supplies bounded citations | the native core applies source decisions and fetches approved citations in both modes |
| one-time watch requests | the native API accepts the existing request schema | preserves the `req-<request_id>` identity, delivery source, deadline, and item reservations across restarts |
| JSON API seeds | environment-backed headers, nested typed fields, and private cursor checkpoints | the shared quota meter persists per account and local day, and a partial page resumes without another network request |
| YouTube Atom seeds | native channel discovery with platform video IDs, authored links and media references | a capped feed resumes from its saved page before the next conditional poll |
| YouTube comments | priority thread and reply visits with platform IDs and graph edges | SQLite keeps interrupted visits and an independent UTC comment delivery allowance |
| YouTube video enrichment | batched video and channel lookups with Atom fallback | SQLite retains pending video IDs and a shared channel cache while preserving the richer record version |
| Bluesky Jetstream | bounded WSS reads, server-side DID filters, AppView profile enrichment, reply and quote references, and authored links | one recipe can schedule multiple shards with independent cursors, outboxes, and standing caps, with offline state handoff per shard |

## Media through the watches

The native transport can write a bounded response to an unlinked file. It keeps a 4 KiB preview
available to the caller. The media code identifies the MIME type from the bytes and reads the
duration from the MP4 or QuickTime movie header when present. It caps images and audio at 32 MiB
and video at 512 MiB. A movie header duration over ten minutes yields
`over_duration_cap`. Oversized or rejected transfers leave no partial object.

Opt-in media recipes discover article attachments and attachments inside individual forum posts.
The `[sites.media]` block selects capture, media kinds, attachment hosts, and a per-item position
limit. The runner checks terms, pacing, and robots on each attachment hop. It reads a private,
expiring admission snapshot before fetching a position. The snapshot binds a decision to an
exact source item and content digest. Held decisions produce media references with the URL
omitted. Pending decisions appear as source item IDs and content digests in the run receipt.
5ch keeps incremental reads and rereads a thread when a new admission can affect its posts.

The object store uses streamed create-only writes and SHA-256 read-back under
`media/v1/pending/sha256/<ab>/<cd>/<sha256>`. SQLite remembers verified digests per destination.
When feed items carry bindable [media references](EXTERNAL-ITEM-2.md), their delivery writes
content-addressed manifest parts under `media/v1/unresolved/<day>/`. The existing resolver
links the positions to served record IDs before publishing to the shared manifest. Outbox
retries use the same feed and manifest object keys.

## Documents and pictures without Python

`--documents FILE` (`ghimera.native-documents/1`, see `examples/native-documents.toml`) reads PDF through PDFium, Word files
directly, and words in pictures through Tesseract. The two libraries are files the settings name; they are loaded when the
program runs, and a missing file or function is refused by its name. Every file from outside is opened by a fresh child of
the same program in bubblewrap: no network, no files but the libraries, limits on memory, time and output.

- A site uses this reader when its `document_config_sha256` is the file's digest (`ghimera-native document policy`). With the
  digest of a Python worker's policy it keeps using the worker, so recipes in use do not change.
- `ghimera-native document read|pages|check` reads files, draws their pages, and holds a setup against a document whose words,
  order, pages and tables are known.
- `[sites.media.pictures.reading]` (`ghimera.watch/2`) decodes PNG, JPEG and WebP pictures before they are stored and keeps
  their words, with place and confidence, in `provider_record.pictures_read`. A picture that is not what it says, moves, or is
  over `max_pixels` is not stored (`not_media`, with a refusal `unsafe_picture`).
- `ghimera-native question … --documents FILE` serves the recipe's `[visuals]`, `[pdf_transcription]` and `[local_inputs]`.
  There `visuals.tesseract` names the library of the documents file, and both package versions of a page renderer are
  `ghimera-native/1`.
- The optional CPU build reads pinned layout, TableFormer and RapidOCR graphs in the same sealed PDF process.

### Optional native inference

Install development files for ONNX Runtime, ONNX's C++ protobuf definitions
and their matching Protobuf library. Configure a separate build with
`cmake -S native -B build-models -G Ninja -DCMAKE_BUILD_TYPE=Release -DGHN_ONNX=ON`.
Build with `cmake --build build-models --parallel 2`. Use
`GHIMERA_NATIVE_BUILD=$PWD/build-models scripts/verify.sh native`, followed by
`python scripts/capabilities.py --onnx --test-log build-models/Testing/Temporary/LastTest.log`.
The default build needs none of these libraries. An unconfigured lightweight
deployment refuses model selection. Python document policies continue to use
their own worker and digest.

For `--documents`, add a `[[files]]` record for **every** library, trained
language file and model asset, including the labels, keys and table config.
Each record needs the absolute `path`, `size_bytes` and lowercase `sha256`.
Set `pdfium_library` and retain the normal worker limits. A layout-only
configuration needs just the first table below.

```toml
[page_models]
layout = "/opt/models/layout.onnx"
layout_config = "/opt/models/config.json"
images_scale = 2
layout_threshold = 0.3

[page_models.tables]
encoder = "/opt/models/encoder.onnx"
decoder = "/opt/models/decoder.onnx"
boxes = "/opt/models/boxes.onnx"
config = "/opt/models/table.json"

[page_models.rapidocr]
detection = "/opt/models/det.onnx"
turning = "/opt/models/cls.onnx"
recognition = "/opt/models/rec.onnx"
keys = "/opt/models/keys.txt"
mode = "pdf_aware_layout_regions"
```

Use either `[ocr]` for Tesseract or `[page_models.rapidocr]`. Both offer
`layout_regions` for detected text areas and `pdf_aware_layout_regions` to
skip regions containing native PDF text. Existing default and full-page
modes remain supported. Digital words take precedence in regional modes.

Use trusted, standalone ONNX exports. Inputs and outputs follow declaration
order. Layout receives a normalized 640×640 RGB image in NCHW order and
the rendered width and height. It returns label indices, pixel boxes and
scores. TableFormer takes a normalized table crop, decodes tokens from
memory and earlier tokens, then maps retained decoder marks to cell boxes.
RapidOCR expects a text probability map, two orientation scores and CTC
character scores. See `native/tools/make_page_fixtures.py` for exact synthetic
contracts. These test graphs implement tiny deterministic operations and
have no pretrained weights. The program never fetches assets. Model loading
occurs inside the worker memory and time limits. Every graph is checked for
external tensors and the evidence includes the runtime version and manifest
digest. Qualify the chosen exports on representative synthetic documents
before use. For the native research binding, see the next section.

### Pinning a research document reader

Run `ghimera-native document policy --documents FILE` on the target.
Use its `document_config_sha256` and its effective `settings.max_input_bytes`
in the research recipe. The example below shows the field names. Replace
the all-zero digest with the actual result.

```toml
[document_extraction]
schema = "ghimera.native-document-extraction/1"
reader_sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
max_input_bytes = 16777216
languages = ["en", "es"]
```

The native policy pins the entire reader including its limits, files,
reading order, OCR, tables and layout. If the reader declares media rules,
include the same `[document_extraction.media]` table. Pin all engine files
in the reader. Supply the same `--documents FILE` to the service. A site
can reference the reader digest across all three modes. The research
record keeps the recipe digest, which covers the reader digest, plus the
source, layout, artifact manifest and parser revision. A changed reader
requires fresh approval. Existing Python standard-pipeline policies keep
their original meaning. They cannot silently select native models.

## What matches the Python core, and how it is held there

`native/tools/conformance.py` compares the Python and native collectors on recipe digests,
item identifiers, canonical URLs, dates, content digests, and extraction. Supply your own
approved recipes when comparing a deployment. The native reader preserves CP932 characters
and records forum posts within their conversation. The extra context can change the content
digest while preserving the thread's existing identifier.

## Tests

* `ghn_tests` exercises stable identities, forum revisits, source-policy checks, persisted
  rate limits, and create-only delivery with readback against fixtures.
* `native/tests/test_control.py` exercises the local API and collection lifecycle.
* `ghn_tests` also plays three whole research runs recorded from the Python core (`tests/fixtures/research_golden.json`)
  and compares every logged row and the sealed result; each is cut off at every contact with a model, searcher or site
  and taken up again. `native/tests/test_records_python.py` has the Python core read what the native one wrote.
* `native/tools/mutants.py` checks that the native tests catch changes to collection invariants.
* `tests/test_native_worker.py` exercises the Python worker protocol.
