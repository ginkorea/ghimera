# Changelog

## [1.0.0 RC1](https://github.com/ginkorea/ghimera/releases/tag/v1.0.0-rc.1) (prerelease)

Native `1.0.0-rc.1` and Python `1.0.0rc1` retain existing wire schemas.
Each new observation records the producing version. Upgrading leaves
existing evidence and producer identities intact.

Use the [package verification guide](docs/RELEASE_100_RC1.md) before
installation. Review the [known issues](docs/MILESTONE-14A.md#deployment-limits)
with blank author names and malformed links before evaluating a workload.

- Configure a supported source using a reusable reader and independent
  abilities. Validate legacy watches or convert a copy with
  [the migration command](docs/READERS.md).
- [Archive sealed deliveries](docs/ARCHIVE.md) with native Parquet and
  Zstandard or compressed JSON Lines. Verify them offline. Local
  retirement needs explicit approval and a fresh independent restore check.
- Resume pending 0.6.0 artifact publications using the verified source
  length without changing the staged delivery or its digest.
- [Monitor operations](docs/OPERATIONS.md) and reconcile contiguous
  publication checkpoints with an [independent recipient](docs/QUALIFICATION-WINDOW.md).
- Follow the [upgrade and rollback instructions](docs/PRODUCTION.md).
  Do not run an earlier binary against a new store before completing
  the rollback checks.

### Included changes from the 0.6.0 development line

- The native collector validates browser evidence against the capture, recognizes
  all 75 configured language candidates and supports optional, pinned CPU ONNX
  inference for documents and local reranking. Existing Python model settings
  retain their original behavior.
- Operators can review [resource limits and alerts](docs/OPERATIONS.md#shared-admission-and-live-limits),
  change admission limits live and run offline evidence audits and verified
  backups. Restore requires explicit reconciliation before use.
- The [Linux package and rehearsal tools](docs/PRODUCTION.md) support a native-only
  service. The optional Python worker can restrict its published operations
  with repeated `--only` flags.

- A deployment gives its own names for formats, folders and a few words in one file, `--names FILE` ([NAMES.md](docs/NAMES.md)).
  Without it the collector uses its own: `ghimera.external-item/2`, `external/`.
- Sources full of posts by private persons (`bluesky`, `reddit`, `youtube`) are written to a live store only with
  `--person-ruling TEXT`, which says what was decided about them.
- A research run whose answer the reviewer keeps refusing now ends as `saturated`, in both versions. It went on for good.
- A PTT article that answers 404 or 410 on a scheduled second look waits for the next one, and new articles go on meanwhile.
- `GET configurations/ID/revisions/N/preflight` says whether the running service would take a saved recipe.
- A ranked chart is asked for again when its item was changed under another recipe.
- The native collector reaches what only the Python collector could, each from a `ghimera.watch/2` site: a Tor route (`route = "tor"`, `--tor-proxy`), a session whose value stays in the environment (`[sites.session]`), search seeds (`kind = "search"`), JSON feeds, sitemaps for ordinary sites, section pages (`explore`), linked documents (`read_linked`), pages read through a browser a person keeps open (`attended_browser`), rendering only when a page asks for JavaScript (`render_when`), `Crawl-delay` (`robots.crawl_delay`) and a choice of what to keep (`keep`). Recipes without these settings keep their digest.
- `[sites.thread]` reads any forum or comment page described by selectors, or by dotted paths into JSON, as one conversation: numbers or ids, times written as words, replies, votes, paging and growth. No code per site.
- `ghimera-native try FILE` reads a few live or saved pages and says in plain words what a config would collect and what is wrong with it. It stores and sends nothing.
- A recipe selector that finds nothing on ten pages in a row is reported as `selector_stopped_matching`.
- `ghimera.native_worker` accepts a Ghimera configuration with a `[search]` table (SearXNG or an Ahmia index) for `--grounding`, and a `[human_browser]` table for `--attended-browser`. A login, paywall or human check is reported and left to the person.
- The older watch command is whole in the native collector: `run` reads several files at once and takes `--run-id`, `serve` picks up a changed schedule or recipe at its next look at the folder, `serve --requests DIR` and `request FILE` answer request files, `--watch-out DIR` writes the `ghimera.watch-item/1` lines and receipt files, `--any-source` allows any record source name, and items the Python watch had staged when it stopped are delivered.
- A site can have its own `schedule` (`ghimera.watch/2`).
- `--reload-decisions` works together with `--standing-slots 3` and `--parallel-ptt-standing`. A run keeps the decisions it started with. Decisions files that do not load leave the ones in force and are named on the receipt (`decisions_kept`); before, each run failed.
- An item read under a recipe's own robots override says so (`robots_override:recipe:<decided_by>`) when no deployment decision covers it. It said `allowed`.
- A 5ch recipe can follow threads after their scheduled revisits with `follow_growth_seconds`. The board's own post counts say which threads grew. Recipes without the setting behave as before and keep their digest.

## 0.5.0

- Add a C++20 collector for standing watches and bounded missions, with a versioned local API for configuration, start, status, and control.
- Persist acquisition checkpoints and delivery reservations, and carry authored links, replies, and provenance in the versioned item format. Keep source recipes and access policy in deployment configuration.
- Support ARM64 packaging for Raspberry Pi. Keep Python workers available for browser and document acquisition and existing integrations.

## 0.4.20 — 2026-11-07

- The grounding fallback can call the platform's own grounding provider directly:
  a `ghimera.gemini-grounding/1` binding (`GeminiGroundedSearch`: Gemini with Google
  Search grounding over REST, the platform's default model `gemini-3.6-flash`), keyed
  by the platform's provider key from `GEMINI_API_KEY` or `GOOGLE_API_KEY`, the
  variables the platform's `web.search` reads. Google's redirect links are resolved by
  reading one `HEAD`'s `Location`, never followed; non-public destinations are left
  out. The key travels only in the `x-goog-api-key` header. The 0.4.19 REST binding
  (`ghimera.mcp-leads/1` with a bearer) still works.
- On-demand requests run under the deployment's recorded robots decision when the
  node says so (`serve --requests-under-decision`, `request --robots-decision`),
  recorded and counted as for standing watches. They never ground.

## 0.4.19 — 2026-11-07

Records seeds for official JSON calendars. Added; nothing is removed, and specs
approved under 0.4.18 keep their digests.

- A `records` seed kind with a `RecordsMapping` (`path`, `id`, `title`, `body`,
  `url` templates; `event_start`, `event_end`, `published` fields; `organiser`;
  `date_zone`): one watch item per record of an official JSON document, no
  request per record, the same change detection and versions as pages.
- Records seeds also read CSV calendars (`format = "csv"`), join nested lists
  (`path = "data.bulletinList[].articleList"`), skip rows whose `require`d fields are
  empty (counted `records_skipped`), and take announcements dated by `published` alone.
- Items gain optional `event_start`, `event_end` and `organiser`, and the
  `records` extraction tier; the body opens with the event date line.
- Robots (RFC 9309 §2.3.1.3): a 4xx on the robots.txt path itself means the file
  is unavailable, so the site is read; it is no longer recorded as a host block.
  A challenge served there, and a 401/403/451 or a challenge on any page, are
  still blocks.
- Rude mode for standing watches: `--robots-decision FILE` (`ghimera.watch-robots/1`)
  names the deployment's recorded owner decision, the watch-mode counterpart of the
  mission collector's `[http.robots] recorded_override`. Under it every standing
  spec's hosts are read past robots rules; each item it admits says
  `robots = "overridden"` with `robots_override:<id>:<by>:<reason>`, and the receipt
  carries `robots_decision` and `robots_overridden` (fetches by host). On-demand
  requests never run under it. Blocks, challenges, logins and the pace are unchanged;
  a site's own reasoned override still takes precedence.
- Grounding fallback for blocked watch sites: a site may declare `grounding`
  (`query`, `max_hosts` 3, `max_pages` 6, `results` 8). When the site is blocked in a
  run (a block or challenge, a non-404 unavailable answer such as 307 or 412, a
  throttle or a failed fetch), the watch asks the grounded search named by
  `--grounding` (a `ghimera.mcp-leads/1` binding, the mission collector's `[search]`;
  `RestLeadClient` calls its REST route with the bearer named by
  `--grounding-bearer-env`, never printed) and reads the top cited hosts other than
  the site's own, at the same pace, under the same robots decision and blocks. Items
  carry `grounded_from`, `grounding_query`, `citation_url` and `grounding_provider`;
  the receipt carries one `grounded` report per blocked site. Standing watches only.
- An `item` seed is asked again every run (conditionally), as documented: in 0.4.18 a
  known item seed was skipped unless a revisit was due, so a watched page was read once.
- Fields added after 0.4.18 are left out of `WatchSpec.canonical()` and of
  `WatchItem.line()` when unused (`None`).

## 0.4.18 — 2026-11-07

Standing watches: scheduled, targeted, incremental collection. Added; nothing
is removed or changed for existing recipes, research or the service.

- `ghimera.watch/1` specs (`WatchSpec`) and the `ghimera-watch` command
  (`check`, `run`, `serve`): seeds (list pages, RSS/Atom/sitemaps, single
  items, index pointer files such as GDELT's `lastupdate.txt`), `follow`/`stop`
  link patterns, exact or `.domain` hosts, numbered pagination with catch-up
  and a persistent backfill cursor, per-site selector extraction (title, date,
  body, author; CSS or XPath) with a generic fallback, PDF text, the original
  language declared or detected, and a five-field cron schedule.
- Change detection across runs in an owner-only SQLite state: conditional
  requests (ETag, Last-Modified) and content digests; only new or changed
  documents are emitted, as `ghimera.watch-item/1` with a stable `item_id`
  and a `version`; timed revisits (`revisit_after_seconds`).
- A fast human pace: one request at a time per host across all watches,
  jittered gaps, per-host hourly caps kept across restarts, 429/503 backoff
  honoring a longer `Retry-After`, a global concurrency bound; browser
  impersonation through curl_cffi; public-address-only redirect hops.
- Robots honored unless a site records an exact, reasoned, attributed
  override; the robots `Content-Signal` kept on every item. Challenges,
  logins, paywalls and 401/403/407/451 are recorded as `blocked` and the host
  is held; nothing is solved or routed around.
- On-demand targeted runs (`ghimera.watch-request/1`, `ghimera-watch request`, and
  `serve --requests DIR`): urls, list or feed pages and filter terms with bounds
  (items, pages per site, deadline), run once by the same machinery; robots
  never overridden, no cookies, only sources the node allows (`--allow-sources`).
- Index seeds whose files carry a 14-digit stamp (GDELT GKG) can be read backwards
  (`index_window_minutes`, `index_backfill_windows`, `index_files_per_run`); each file once.
- `DirectoryWatchSink`: one atomic 0600 JSON Lines batch and receipt per run.
  See [standing watches](docs/WATCH.md).

## 0.4.17 — 2026-10-14

- One page's HTML worker answering an invalid result is a page fault, not a
  core contract fault. It is refused as `extraction_failed`
  with a detail naming what failed validation (not JSON, locator events, no
  result, or which evidence fields do not bind the page). The page gets its
  generic retry and then the plain fallback reader, its bytes are archived if
  nothing is readable, and the round continues. `adapter_contract` is reserved
  for the core's own invariants and an injected adapter's wiring. Journals
  that recorded `invalid_response` as `adapter_contract` still load.
- Semantic window refusals say what was checked and found:
  the window span, the phase and page size, and which mention or relation
  failed and why (surface text not in the window, wrong citation, role or rule
  not configured, review verdict), or which proposal bound was exceeded, or
  the first line of a model-answer shape error. Reviewer refusals keep their
  detail. A page whose semantic windows are refused keeps its document, graph
  node and reading.

## 0.4.16 — 2026-10-14

- The saturation window (`saturation_window`/`saturation_min_new`) counts only
  page fetches. A grounded or provider search still reserves a fetch on the
  receipt but no longer advances the window, so a round that runs many
  searches (a three-language plan with language copies) is not stopped
  `saturated` before it fetches its first page. Rounds report
  `searches_made`. The stopping rule is otherwise unchanged.

## 0.4.15 — 2026-10-14

- A fitted plan completes. When fitting cuts or truncates a plan, the `plan`
  row keeps the model's raw response digest as evidence and a `policy` row
  `plan_fitted: raw=<digest> fitted=<digest> omitted=N truncated=M` binds it to
  the fitted plan the round runs. `ResearchResult.complete_status` accepts a
  round's queries bound to either digest, so graph-aware rounds
  (`[research.graph_context]`) whose plan was fitted no longer fail with
  "research queries must bind the observed graph-aware planning response".

## 0.4.14 — 2026-10-14

- A compliant research plan is never refused for its size. Queries over
  `max_queries_per_round` are cut to the bound, balanced round-robin over
  languages and then questions (plan order kept within each), and the
  language-routed copies count against the same bound. A query over
  `max_query_chars` is cut at a word boundary. Rounds record
  `omitted_queries` and `truncated_queries`, and each is journaled as a
  `policy` row (`query_omitted …`, `query_truncated …`). Contract checks
  (question ids, blanks, duplicates, graph references, resume equality) still
  refuse with `research_contract`.

## 0.4.13 — 2026-10-14

The judge guides and never discards.

- The document judge guides the collection and never discards a page. Its
  output is a **reading** (`DocumentReading`; `Verdict` is the same record and
  old ledgers load unchanged): a `relevance` grade (`direct`, `supporting`,
  `background`, `unrelated`; `unjudged` when no reading was possible), the
  `subject` it graded against, the plan sub-questions it `informs`, a one-line
  `contribution`, up to 8 `follow` leads (a query, or a link that is on the
  page) and up to 16 `names` for the graph. Every fetched and extracted page is
  kept in the corpus and graph input whatever its grade.
- **Changed:** `decision` now carries only `accept` (read and graded) or
  `hold` (needs the wider second look) for new readings; the served schema
  offers no `reject`. A `reject` still loads from old ledgers and from legacy
  judges, and the page is kept with grade `unrelated`. A hold after the second
  look is kept as `background`. A served judge that fails or is unavailable
  leaves the page kept as `unjudged` (replacing 0.4.12's synthetic
  `kind="unjudged"` verdict, which now also carries the grade), and the round
  continues.
- Similarity floor `document_judgment.keep_at_or_above` (default 0.80): a
  model `unrelated` grade on a page whose intent cosine is at or above it is
  recorded as `background` ("kept by similarity floor … (model said: …)"). The
  model's reply stays verbatim in the ledger's verdict row and ACK; the
  client's grade, cosine and floor are on the judgment evidence.
- Research uses the grade, it does not filter by it: assessment and answers
  read `direct`, then `supporting`, `background`, `unjudged`, and leave out
  `unrelated`. Plans receive the readings (`PlanningRequest.readings`); a
  reading's link leads are queued on the frontier. Rounds report
  `pages_by_grade`, `informed_questions` and `followed_leads`. See
  [relevance judgment](docs/RELEVANCE_JUDGMENT.md).

## 0.4.12 — 2026-10-14

- **Run ceilings are removed.** `page_budget`, `byte_budget`, `judge_budget`,
  `wall_seconds`, research `max_rounds`/`query_budget`, scoring
  `encoding_call_budget`/`encoding_char_budget`, discovery provider
  `max_calls`/`byte_budget`/`call_seconds_budget` and references
  `cited_by_query_budget` no longer exist, and neither do the per-run feature
  caps: `semantics`/`semantics.verification` `max_calls_per_run`,
  `identity_automation` `max_proposal_calls`/`max_review_calls`,
  `research.reranking` `max_calls`, `local_inputs`
  `max_files_per_run`/`max_total_bytes`, `model_work`
  `max_input_bytes`/`max_unanswered_calls`, and `max_total_result_bytes` of
  `model_work.results` and `run_encoding_recovery`. A recipe carrying one is refused at
  load by name ("recipe key 'page_budget' is refused: the core no longer has run
  ceilings (removed in 0.4.12); delete the key"). `RunBudget` became `RunSpend`
  (`ghimera.spend`): fetches, bytes, judge/encoder/search/rerank calls are still
  counted on receipts, rounds and ledger rows, with no limit. Runs end on the
  mission's own rules; research saturates after `saturation_rounds` (default 2)
  rounds without new evidence. Per-call deadlines are the services' timeouts.
- `BUDGET_EXHAUSTED`, `BudgetExhausted` and the `budget_exhausted` stop reason
  are gone. Input bounds that were misnamed as budgets either **cut** (a page
  over `extraction.max_input_bytes` is read as its first bytes,
  `ExtractionEvidence.omitted_bytes`; evidence contexts take the windows that
  fit; dedup simhashes the bounded prefix, `ContentFingerprint.omitted_chars`)
  or **refuse one input** with the new `BOUND_EXCEEDED`, naming the bound,
  used/limit and "an input bound, not a spend limit" (an image bomb, a stream
  over its bound, a reader that never answers). A per-input refusal never ends
  a round.
- **Results are not thrown away.** A rich-tier HTML extraction failure keeps
  the page as plain body text (`tier = "fallback_plain"`, failed attempt kept);
  only a page with no text is refused, its bytes kept under the run journal's
  `.refused-pages/<run id>/`. A served judge outage keeps the page unjudged
  and the round continues; a skipped grade never stops a run. A `failed` stop
  row carries the detail of what failed.
- Acceptance is one live collection on the platform from a wheel built at this HEAD;
  see [release acceptance](docs/RELEASE_0412.md).
- Schema identities are unchanged (new fields are optional). Journals,
  receipts or checkpoints from earlier releases that recorded
  `budget_exhausted` or carry a removed recipe key no longer restore.
- Overlong link texts are cut to the encoder bound (URL head kept, anchor
  truncated, `omitted_chars` recorded); whitespace-only windows are skipped.
- Transient model/encoder refusals (HTTP 408/409/425/429/5xx, dropped
  connections) retry with bounded backoff (`model_retry`, default 180 s).
  Every try is a counted call; durable model-work calls are not retried.
- Opt-in in-process first-pass HTML reader (`extraction.fast_reader`) reads a
  1 MB page in under 100 ms; thin, script-only and profiled pages use the
  unchanged rich tier. Opt-in `worker_mode = "persistent"` parser interpreters
  import the vendor stack once. A page's encoder batches are sent concurrently.
- Every refusal carries a bounded `detail` sentence, also on refusal ledger
  rows. Run ids accept `.` (`ghimera.identifiers`).
- `ResearchRequest.languages` asks for at least one query per question per
  language; `SearchQuery.language` reaches SearXNG; rounds report
  `language_queries` and `pages_by_language`. Bare-host cited-by leads score
  on URL path words. See [throughput and limits](docs/THROUGHPUT_AND_LIMITS.md)
  and [release acceptance](docs/RELEASE_0412.md).

## 0.4.11 — 2026-10-09

- Add bounded native recovery at retained research-model phase boundaries,
  with original request, writer, budget and output-reservation checks. Retained
  acknowledged returns replay locally; unknown outcomes remain held.
- Extend native corpus encoding accounting with explicit caller-attributed
  unknown-outcome decisions. One separately charged replacement attempt may
  be authorized; the original uncertain attempt remains visible and charged.
- Add explicitly selected completed-source recovery through native Collector,
  command and service owners. Atomic source/control acknowledgement preserves
  original frontier, deduplication, reference history, round cursor and spend.
  This mode is serial only; ordinary concurrent collection is unchanged.
- Add explicit same-origin model-gateway configuration, including configured
  shared-address scope, without changing legacy model-facing schema identities.
- Add exact acquired-source and retained-query recovery, bounded native parser,
  scoring and verdict recovery through command/service interfaces, and preserved
  original encoding/model acknowledgements. Unsupported semantic/visual/frontier
  cuts remain held; completed work is not recollected to finish a handoff.
- Add artifact-pinned offline learned reranking with original run-bound score
  reservations, identity proposal and independent review, contribution-aware
  document judgment and intent-ranked semantic windows. Recipes select these
  behaviors explicitly; models and operational choices are not bundled.
- Add compact native quote review and closed semantic client diagnostics without
  retaining raw refused responses or weakening evidence validation.
- Frozen source gate: 2,071 passed without failures/skips under Python 3.11.16.
  Real native Chinese PDF extraction and retained-corpus/reader checks preserve
  original evidence. One learned reranker improved an English query but worsened
  its Chinese counterpart; it is not a recommended multilingual default.
- Source, installed-artifact, publication and real-model quality acceptance remain
  separate; see [release acceptance](docs/RELEASE_0411.md). Whole-session
  interruption recovery, representative multilingual organization/vision quality,
  off-host deployment and validated scanned-PDF OCR remain open.

## 0.4.10 — 2026-10-08

- Add a configured authenticated collection service with durable run manifests,
  bounded active work, native completed-round pause/resume and archive-only
  corpus/outbox retries. Interrupted external work stays held, not blindly rerun.
- Add hybrid native-script lexical/vector retrieval with explicit weighted
  reciprocal-rank fusion and exact evidence-reader policy binding.
- Add configured JSON API result/reference/cited-by/pagination mappings, guarded
  same-page browser pagination and explicit uncached browser Tor route proofs.
- Carry accepted image OCR and reviewed visual claims into graph observations
  and answer citation templates, preserving distinct basis and region anchors.
  Native-layout PDF figure selection precedes bounded rendering and existing
  OCR/vision admission; absent observed figures produce an explicit gap.
- Add append-only source-backed merge/split/retract decisions and dated identity
  views without rewriting original observations or silently merging equal names.
- Retain bounded original model outputs and replay an exact acknowledged call
  locally without contacting a model again or resetting original spend.
- Add guarded remote delivery/readback, acknowledgement-age retention, bounded
  audit rotation and optional SQLite compaction; uncertain payloads are retained.
- Frozen source gate: 1,318 passed without failures/skips under Python 3.11.16.
  Independently installed-wheel native acceptance: 46 passed. An actual
  browser-over-Tor public-source capture retained exact page/proof evidence.
  Real multilingual vision/organization and onion quality remain unaccepted;
  independently hosted Ahmia index deployment remains intentionally deferred.

## 0.4.9 — 2026-10-08

- Explicit typed model-work policy requires the run's exactly bound durable
  journal. Phase reservation and native intent precede model contact; one
  invocation cannot be reused. Linked acknowledgements distinguish observed
  returns and known rejected completions from unanswered failures or cancellation.
- Native journal inspection exposes original uncertain sequences. Budget restore
  holds them rather than inventing zero spend or automatically retrying. Existing
  disabled-policy config and ledger identities remain unchanged.
- Frozen source gate: 1,239 passed with no failures/skips under Python 3.11.16.
  Installed-package and artifact/publication acceptance are tracked separately in
  [release acceptance](docs/RELEASE_049.md).
- Whole-session adoption, acknowledged-result replay, explicit reconciliation,
  graph uncertainty and embedding-call intents remain open. This increment does
  not establish served-model accuracy or validated Chinese scanned-PDF OCR.

## 0.4.8 — 2026-10-08

- Typed private cross-run source refresh retains immutable native HTTP versions
  and exact request/credential partitions. Guarded conditional 304 reuse carries
  original-version provenance through documents, journals, corpus and graph.
  Expiry, cache prohibitions and refusals do not silently serve stale content or
  delete historical originals. Capacity and bootstrap are explicit configuration.
- Repeated cancellation drains native graph writes and preserves exact
  acknowledgement/application before propagating cancellation. The regression
  includes a committed native file and a fresh replay, not just a mocked sink.
- Exact frozen-source gate: 1,217 passed, no failures/skips under Python 3.11.16.
  Installed-build and publication evidence are separate requirements in
  [release acceptance](docs/RELEASE_048.md).
- Whole-session recovery, uncertain model requests and representative
  multilingual quality remain open. The Chinese OCR control is still unvalidated;
  a configurable vision-transcription interface is not a Qwen quality result.

## 0.4.7 — 2026-10-08

- Explicit private source-operation storage captures fresh web/owned-file
  originals before processing and preserves acknowledged results or unresolved
  failures. Retained corpus admission stays distinct from new acquisition;
  historical model/OCR spend is not replayed as current work.
- Durable web frontier and atomic local batches preserve never-started intent
  before I/O. Exact pending local order/pins survive quiescent continuation
  without reopening handled inputs. Cancellation drains bounded owned reads;
  lost acknowledgement does not become a fabricated zero-byte completion.
- Full frozen-source gate: 1,186 passed, zero failures/skips under Python 3.11.16.
  Installed-artifact and publication checks are recorded separately in
  [release acceptance](docs/RELEASE_047.md). Whole-research crash adoption,
  uncertain model/graph reconciliation and multilingual quality remain open.
- On unchanged Chinese control bytes, RapidOCR scales 2 and 4 still misread
  `部门` as `部内`. Chinese transcription quality remains unvalidated; neither
  a successful parser nor this release claims otherwise.

## 0.4.6 — 2026-10-08

- Explicit RSS 2.0, Atom, sitemap/index and JSON Feed intake through the normal
  guarded collector and bounded passive parser. Native declarations, original
  bytes, dates/ids, links, omissions and parser policy replay through the graph,
  journal and corpus. Linked articles still require their own scope and evidence.
- Configured retained-original context and research reuse: reassess stored
  native/PDF evidence for the current intent, preserve exact citations and
  project it into the current graph with separately accounted model work.
  Completed-round resume and acknowledged delivery retain the original capsules.
  Old source age remains unknown; this is not automatic fresh-cache behavior.
- Full frozen-source gate: 1,105 passed, zero failures/skips under Python 3.11.16.
  A real public RSS source passed direct HTTPS/conditional-304 and native Tor
  capture with identical original bytes. These checks do not establish browser
  Tor routing, multilingual model accuracy or full infrastructure acceptance.
  Installed-artifact and publication evidence are recorded separately in
  [release acceptance](docs/RELEASE_046.md).

## 0.4.5 — 2026-10-07

- Explicit scanned-PDF transcription recipe with bounded offline page rendering,
  caller-selected private transcription and independent review services, pinned
  model/configuration identities and original-page retention. Uncertain or
  truncated pages cannot promote a partial PDF. Native readings remain separate.
- Reviewed machine text carries its exact source pages through answer citations,
  durable corpus retrieval, semantic graph extraction/replay and graph-aware
  planning. Compact graph references bind the full retained page/model evidence;
  different reading recipes create distinct generated representations. Native
  citation, passage and graph serialization identities remain unchanged.
- Complete frozen-source gate: 1,031 passed, zero failures/skips under Python
  3.11.16. Installed-artifact and publication readback remain separate checks.
- This is model integration, not a validated multilingual OCR claim. Qwen-VL is
  a configurable candidate, not bundled weights or an automatic fallback. The
  Simplified Chinese character-quality control remains unaccepted. Publication
  and complete gate evidence are tracked in [release acceptance](docs/RELEASE_045.md).

## 0.4.4 — 2026-10-07

- Explicit caller-Page navigation policy admits each main-frame redirect before
  contact, reusing run scope, robots, cadence and request budgets. Redirected
  HTML/PDF/DOCX, inline originals and mapped landing downloads retain native
  chains through extraction, citations, graph, journal and archives. Cancellation
  leaves borrowed tabs open; human assistance releases owned interception, then
  re-admits collector navigation with separate evidence.
- Configurable `DeliveryWorker` and `ghimera-delivery` command provide bounded
  background retries, JSONL health, graceful shutdown and optional payload pruning
  only after exact destination readback. A local destination is not off-host backup.
- An explicit Chinese RapidOCR profile passes unchanged required-term controls;
  full transcription, representative Pacific quality and Qwen-assisted OCR remain
  unaccepted. No weights or implicit model service are included.
- Complete frozen-source gate: 999 passed, zero failures/skips. Independent
  installed-package archive acceptance and a robots-aware public PDF capture
  passed; these are not representative publisher, Tor or model-quality claims.
  Final publication evidence is tracked in [release acceptance](docs/RELEASE_044.md).

## 0.4.3 — 2026-10-07

- Explicit, bounded inline-document body collection in the caller's existing
  browser session. An admitted inline navigation permits one separate same-origin
  browser request, with redirects refused. Original bytes and actual response
  observations use a distinct evidence type through the existing parser/citation/
  graph/journal/archive path; cookies are never exported. Native regressions
  passed, including provenance replay. The full gate passed 950 tests with
  no failures or skips; installed-wheel readback and a robots-aware public
  W3C sample capture passed. Publication evidence and the limits of these
  observations are recorded in [release acceptance](docs/RELEASE_043.md).

## 0.4.2 — 2026-10-07

- Caller-bound Chromium PDF/DOCX downloads reuse the existing bounded native
  extraction, scoring, citation, graph, journal and archive path. The original
  file and exact session/target/policy provenance remain distinct from HTTP
  responses and PDF-viewer HTML. Cleanup removes only this operation's download;
  caller tabs and browser lifetime remain untouched, including cancellation.
- Explicit navigation-format admission lets the existing scored native-link
  frontier collect initially unknown attachment URLs, without a static URL
  list or ordinary-HTML download waits. Format admission uses actual file bytes,
  not URL suffixes or filenames. Explicit action recipes keep their identities.
- Application-supplied browser session injection through `Collector` and
  `Collector.from_toml`. CDP DOM capture remains unchanged; working downloads
  require the caller's actual Page/driver connection. Browser egress/storage
  quota is operator-owned and unobserved network bytes are never reported as zero.

The complete release gate passed 943 tests with no failures or skips; the
independently installed candidate reads the native PDF/DOCX archives and exact
citations. Final artifact and publication evidence is recorded in
[release acceptance](docs/RELEASE_042.md).
Inline PDFs, redirected file URLs, autonomous publisher-specific download
controls, pagination, verified browser Tor networking and representative
publisher/multilingual quality remain explicit infrastructure requirements.

## 0.4.1 — 2026-10-07

- Explicit completed-result delivery outbox with durable claims, bounded
  concurrent dispatch, retry/audit budgets and immutable destination readback.
  Existing collector/corpus facades can queue before returning without waiting
  for publication. Explicit acknowledged-payload pruning preserves deduplication
  tombstones. A real local destination is included; off-host storage, automatic
  age retention/compaction and unattended service deployment remain separate.

- An explicitly bound retained-corpus discovery provider through the existing
  grounded search/routing interface. Native query/model observations, selected
  original documents and deterministic source leads survive archive validation.
  Corpus/model pins and size/language/threshold omissions are explicit; source
  leads still undergo normal fetching and citation verification. This is not
  cached-source answer reuse or measured cross-language retrieval quality.

- Explicit, bounded passive responsive-image selection: lazy `srcset` and
  `<picture>` alternatives retain source descriptors, media conditions and
  markup/policy bindings. Existing logo admission precedes download; retained
  selection must replay against archived markup. This is a configured collection
  policy, not browser-layout emulation or representative Pacific OCR acceptance.

- Add an explicitly composed persistent collector: collection/research/resume
  automatically appends accepted evidence and returns a digest-bound corpus
  acknowledgement beside the unchanged original result. Failed/cancelled handoff
  retains completed source work for persistence-only retry; it is not yet a
  crash-recovery service or outbox.

- A standalone owner-private native evidence corpus: transactional originals,
  complete text/OCR/reviewed-visual passages, exact model-bound vectors and
  durable encoding audit. Optional compiled FAISS cosine queries preserve
  source spans and image anchors; fresh processes rebuild the view without
  re-embedding. Operator capacity/transport/ANN tuning stays distinct from the
  immutable passage recipe. Corpus/service wiring, retention, operation-level
  recovery and representative cross-language retrieval quality remain open.

- Explicit `ghimera.execution/1` source concurrency and independent parser,
  scoring, judge, semantic and visual capacities. Reuse the existing frontier,
  spend boundaries, origin scheduler and graph writer; do not dispatch batches
  serially or checkpoint in-flight work. Temporary byte reservations produce
  bounded backpressure, not false exhaustion; cancellation drains owned tasks.
- Native Pacific scanned-PDF candidate using one Tesseract recognition for text
  and source boxes, with explicit packs and orientation settings. Legacy PDF
  recipes retain their identities. Controlled term checks pass Traditional
  Chinese/Japanese/Korean/Tagalog; a Simplified Chinese title error and broader
  representative quality acceptance remain open.

## 0.4.0 — 2026-10-07

- Typed browsing-cadence recipe with nonnegative spacing jitter, shared-origin
  exponential throttle backoff and `Retry-After`. Cooldown waits do not consume
  a global request slot; exhausted throttles cannot escalate to another route.
- Selective HTML infographic admission, bounded offline raster decode and local
  Tesseract OCR with native language routing, pack/executable hashes and region
  provenance. Optional local vision proposals require a separately configured
  source-bound review. Only accepted images enter document sidecars; rejected
  images are evicted from conditional cache and no image vectors are generated.
  Pacific pack examples are explicit configuration, not multilingual quality
  claims. Embedded PDF figures and visual graph/answer/index integration remain
  tracked gaps.

- Configurable MCP discovery with compatible `web_search` lead envelopes;
  multi-provider open-web/onion routing, concurrent fan-out or ordered fallback,
  per-provider budgets and bounded discovery switching after research stalls.
- Read-only Ahmia index adapter with configured index identity, freshness,
  query fields, bounded transport and explicit credential injection. Its
  application-callable `onion_search` payload does not deploy an MCP server or
  supply an index corpus; snippets remain leads, not collected source evidence.
- Explicit same-target Chromium human assistance, including a configured
  terminal command. Login/challenge interaction remains in the operator's
  browser; native DOM provenance, target continuity, shared capture budgets,
  archive validation and caller-browser lifetime stay distinct from HTTP fetches.
- Independent semantic verification and explicit failure/gap records;
  configurable batched review, native-quote grounding, date assertion review
  and identity-first graph research planning. Bounded real-model failures are
  retained, not relabeled as organizational extraction accuracy.

- Explicit version-2 local model-service generation controls: typed reasoning
  effort or thinking-template selection, exact wire/request-hash provenance,
  pre-I/O refusal of ambiguous controls and unchanged legacy recipes. No hidden
  budget increases, server reconfiguration or provider fallback; real-model
  compliance and extraction accuracy still require acceptance.

- Explicit version-3 native-span semantic prompt: per-name zero-based occurrence
  indices, literal native whitespace and strict selected-window evidence.
  Existing prompt profiles remain unchanged; invalid native spans still refuse
  rather than being normalized or silently repaired.

- Explicit version-2 semantic prompt profile for unique mention keys and
  closed relationship endpoints. Policy/call/graph provenance bind the selected
  revision, while version-1 recipe identities and validation remain unchanged.
  Invalid endpoints still refuse; stronger instructions are not model accuracy
  or successful real-world extraction evidence.

- Explicit version-2 binary-PDF download policy for publishers serving PDFs
  as generic binary MIME types. Header admission requires both configured
  media types and collection scope, followed by the real bounded parser.
  Original MIME/bytes remain intact; versioned evidence binds the resolution,
  source hash and effective policy. Legacy document recipe/digests stay unchanged.

- Configurable Byparr challenge gateway beside FlareSolverr and the existing
  Patchright renderer. Version-2 policy explicitly selects the seconds-based
  Camoufox-backed 2.x wire or the newer millisecond/cookies-only wire; provider
  revisions and evidence stay distinct. Invalid dialects and blocked/missing
  source statuses refuse before clearance reuse. Browser gateways remain
  independently deployed services, not vendored dependencies or a universal
  CAPTCHA success claim. Legacy challenge policy/digests remain unchanged.

- Versioned resumable intent commands over the existing concrete Collector,
  with explicit run/resume/pause policy, digest-pinned original requests,
  private exact-output reservations and exclusive writers. A pause emits a
  checkpoint receipt/exit 3, never a completed archive. One-shot `/1` behavior
  remains unchanged; uncertain external-call replay remains refused.

- Durable completed-round research checkpoints and explicit Collector
  suspend/resume. Native documents, acknowledged graph, priority frontier,
  discovery/assessment history and prior spend survive process restart without
  repeating completed work. Private bounded files, a journal writer lock and
  exact recipe/model/graph/prefix checks refuse ambiguous replay; downtime and
  cumulative limits remain charged. Fine-grained interrupted-call reconciliation
  and changed-recipe continuation remain open.

- Configured graph-aware intent planning over acknowledged native semantic
  observations, with closed endpoints, exact omissions, retained query references
  and ledger/archive replay; no extra model phase or automatic identity merging.

- Configured native entity/relationship extraction through the existing
  self-hosted completion client and graph owner. Exact source-local mentions,
  model-asserted edges, held low-confidence relations, sequential window/tail
  coverage and shared model-budget accounting survive validated archive replay.
  Alias resolution and real-model organization quality
  acceptance remain open; fixture checks are not accuracy results.
- Explicit owned local PDF/DOCX seeds for the configured intent API and command,
  admitted before planning under a versioned root/file/byte policy and pinned
  original hash. Content-addressed source identities and path-free source
  provenance retain originals, parser results and native citations through the
  shared document pipeline, graph, journal and complete archive.
- Local intake consumes shared byte/deadline and downstream parser/model
  budgets, rejects symlinks and changed bytes, and drains its own bounded reader
  on cancellation. Actual PDF/DOCX and controlled command composition checks
  are not semantic organization-graph or real-model quality acceptance.
- Opt-in local FlareSolverr challenge recovery alongside the isolated Patchright
  renderer. Versioned configuration declares exact source origins, provider
  revision, clearance-cookie names, request/response limits, retry budget and
  private cache lifetime. Recovery acquires only clearance metadata/cookies,
  then verifies content through the ordinary guarded source fetch.
- Private origin-scoped clearance and matching User-Agent reuse, with expiry,
  cross-origin isolation and non-secret harvest/journal provenance. Challenge
  work consumes the shared request, byte, deadline and politeness budget.
- Explicit direct-route, public-source gateway boundary; account credentials
  are never forwarded or merged. Unresolved challenges, robots denial and
  login/paywall walls remain refusals. Real gateway/site acceptance and
  route-preserving Tor recovery remain open; this is not universal CAPTCHA
  solving and is not included in the immutable 0.3.0 artifacts.

## 0.3.0 — 2026-10-06

- Consolidated project naming as `ghimera`: distribution, Python package,
  command and GitHub repository. The primary configuration class is
  `GhimeraConfig`. A narrow legacy `chimera` root facade and module command
  reuse the same implementation; nested imports migrate to `ghimera.*`.
  Existing `chimera.*` data schemas, prompt revisions and saved-result
  identities are unchanged. The old `go-spider` releases remain unchanged.

- Concrete live intent research acceptance joined real discovery, laptop
  HTTP/HTML extraction, a pinned semantic encoder, self-hosted model judgment,
  answer/review, incremental graph and sealed archive readback. This English,
  same-model-review diagnostic does not establish representative accuracy or
  close the remaining browser/publisher/document/runtime acceptance gates.

- Explicit SearXNG ordinary-HTML search beside unchanged JSON mode. Version-2
  search configuration selects the dialect; the Collector assembles the owning
  adapter. The HTML adapter parses observed simple-theme results with pinned
  Scrapling in the existing bounded passive worker, shares direct/Tor accounting,
  and refuses unknown layouts or access barriers without format fallback.

- Completed intent results now retain successful search responses, exact queries,
  parsed hits and transport in `chimera.research-result/2`. Readback binds each
  response to its accounted fetch and refuses missing, substituted or duplicate
  discovery evidence. Citing-source candidates must be actual observed hits.
  Legacy `/1` results remain readable without claiming raw-search retention;
  snippets still cannot serve as answer citations.

- Collection grading now explicitly evaluates retained evidence sufficiency,
  not the presence of an answer draft, with a distinct recorded prompt revision.
  A real self-hosted-model follow-up accepted sufficient native documentation
  and rejected irrelevant, absent, and model-memory-only evidence. These bounded
  controls do not establish representative accuracy or independent calibration.

- Explicit `citation_format = "template_ids"` for assessment and drafting:
  the model selects supplied context IDs and the client restores exact native
  quotations, offsets and hashes. Unknown/out-of-context IDs refuse without
  similarity repair; full-citation mode remains the compatibility default.
  Document judges' second looks now expand native context to the configured
  character ceiling while retaining the first span. A real self-hosted-model
  trial confirms these paths; its original grader failure, subsequent repair,
  and independent-evaluation gaps remain recorded rather than being described
  as complete acceptance.

- An explicit configuration-driven intent command (`python -m chimera`) with
  bounded input reads, separately named environment credential bindings and
  private no-overwrite complete-result archives. Originals, citations, graph,
  ledger and model/extraction provenance survive revalidated checksum readback.
  Partial outcomes and interrupted/unsealed archives never become answered runs.

- A configuration-driven `Collector` facade assembles actual search, HTTP,
  HTML/document, optional browser, embedding and completion adapters. It supports
  intent research and seeded collection with fresh per-run state, retains the
  effective search recipe, and offers an explicitly bounded TOML read. Graph,
  journal and source-session settings use their existing owning contracts.
  Controlled-server composition acceptance is not real-model accuracy.

- Explicit intent-reference semantic scoring alongside unchanged pinned-shelf
  scoring. The original intent's embedding spends the shared run budget once;
  prepared vectors, call linkage, failure/cancellation and concurrent run
  isolation are auditable through harvest and journal readers.

- Configured owner-private per-run JSONL observations, fsync-before-ack storage,
  hash-chain replay checks, completion summaries and read-only run inspection.
  Interrupted runs remain explicitly unsealed; no automatic refetch or resume.

- Configurable single generic HTML reparse over retained source bytes, without
  a second fetch or renewed deadline. Success, refusal and cancellation attempts
  retain typed source/configuration-bound provenance and round-trip ledger checks.

- Persistent exact-publisher/profile locator health with a configured miss bar,
  generic extraction recovery, restart-safe/concurrent state, read-only doctor
  output and source/config-bound harvest ledger findings. No publisher-redesign
  accuracy claim follows from the regression fixtures.

- Explicit offline PDF layout/table/OCR recipe, pinned worker dependencies and
  artifacts, configurable column-aware reading order and reproducible local PDF
  acceptance with source-bound receipts. Representative-corpus and Marker
  acceptance remain open.

- Authorized source sessions with caller-supplied cookies/headers, exact origin
  and path scope, protected browser resource support, non-secret audit metadata,
  and separation from discovery/model-control credentials.
- Configurable document-reference depth and citing-source discovery through the
  injected search provider, using native parent context and the existing scorer.
- Source-bound reference decisions and native Docling URL/hyperlink locators;
  saved-harvest validation of source hashes, query/provider binding and budgets.
- Shared reference/discovery host, parent, per-parent candidate and query limits
  across follow-up rounds, with versioned configuration and an example.

## 0.2.0 — 2026-10-06

Rebuild of go-spider as a typed, configured standalone library. Distribution
identity stays `go-spider`; the implementation package is `chimera`.

### Added

- Goal collection and intent-driven planning/discovery/coverage/answer-review
  orchestration with exact native-text citations and explicit partial results.
- Direct/Tor HTTP, native v3 onion support, bounded robots/redirect/retry/cache
  policies and source-network separation from private model-control traffic.
- Isolated Patchright rendering with parent-owned HTTP resource/redirect handling.
- Native HTML fit-Markdown/adaptive locator extraction and language detection;
  offline DOCX tables and native PDF text extraction with retained layout.
- Self-hosted completion and embedding clients with declared model binding,
  bounded native evidence, token/encoding observations and recorded failure.
- Reference-vector relevance scoring, semantic/keyword link ranking, canonical
  and near-duplicate grouping with independently retained source occurrences.
- Configurable research graph, immutable typed harvest/ledger/receipt contracts,
  conformance tests, deliberate mutation witnesses and full package gate.
- Public README, package metadata, MIT licence text and migration guidance.

### Breaking changes

- Requires Python 3.11 or newer; v0.1.0 required 3.10.
- `chimera` replaces the prototype `spider_core` imports. No compatibility shim
  or legacy `spider` command is included.
- No cloud LLM client, automatic model-server launch, VPN manager or silent
  external-model/direct-network fallback.
- Operational policy is explicit validated configuration and injected ports.

### Not claimed complete

Public publisher/locator and real-model quality acceptance; full PDF/OCR/Marker;
Camoufox/nodriver; calibrated judge policy; one-hop references/cited-by expansion;
production runtime/egress acceptance. Publication
is not deployment or proof of completion of those planned features.

## 0.1.0

Original prototype release with `spider_core` and the `spider` CLI. Existing
users may pin that version while migrating to the explicit v0.2.0 library API.
