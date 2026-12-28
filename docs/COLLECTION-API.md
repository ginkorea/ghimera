# Native collection API

See [profiles and triggers](PROFILES.md) for the optional catalog, revision checks,
watch events, research jobs and evidence-backed promotion proposals.

The local API runs the same native collector used by the command-line watch. Deploy it with a private state directory, a directory of operator-installed recipes, an explicit source allowlist, and the existing source decisions. Keep service identities and credentials in deployment configuration.

```sh
ghimera-native api --state ./state --out ./out --specs ./recipes \
  --decisions ./decisions.toml --allow-sources forum_web --socket ./state/collector.sock
curl --unix-socket ./state/collector.sock http://localhost/v1/capabilities
```

The owner-only Unix socket accepts the daemon's Unix user. The API is suitable for a standalone operator or a trusted local broker adapter. Multi-user callers go through the broker's authorization before reaching the socket. The daemon takes an exclusive writer lease before opening or migrating SQLite and holds it until SQLite closes. Native state handoff commands take the same lease. Existing `run`, `serve`, Python service, and Python watch commands retain their interfaces.

The capabilities response reports `worker_state` as `unconfigured`, `recovering`, or `ready`. The API gives a configured worker three seconds for its initial handshake. If the handshake fails, the daemon starts and retries in the background. Later attempts allow up to the normal 120-second worker limit so slow workers can finish loading. Recipes that require the worker keep their scheduled or queued work during recovery. Ordinary collection, delivery retries, mission deadlines, and cancellation continue to operate. The API advertises the worker's capabilities when its handshake succeeds.

Run the candidate binary's deployment preflight with the same source decisions, source allowlist, and optional worker settings that the API service will use.

```sh
ghimera-native preflight --specs ./recipes --decisions ./decisions.toml \
  --allow-sources forum_web
```

Pass individual recipe files to check a selected set. The report includes canonical recipe digests, capability refusals for standing and mission mode, and decision refusals for the initial seeds and configured Bluesky profile or YouTube API endpoints. The check also verifies that credentialed endpoints have the required API terms. A null mode refusal means the recipe passed that mode's capability check. Use the result for the intended mode and keep the report private.

Run preflight in the service environment to check header credentials for native API seeds, Cloudflare First Alert, and YouTube comments and enrichment. The `credential_refusals` list reports the site, seed position, affected operation, and reason. It omits environment names and secret values. Missing or invalid credentials, refused source decisions, a configured worker that cannot start, or a recipe that is ineligible in both modes make preflight exit with a failure. Provider authentication is verified during live acquisition.

For a standing PTT recipe that requests protected origin evidence, check that `standing_refusal` is empty. A service without protected local spool output or the existing `--raw-store` option reports `recipe_requires_ptt_origin_evidence` for that mode. The capabilities response exposes `standing_ptt_origin_evidence`. Private missions use their own evidence directory.

Use the preflight report to check a planned downstream standing delivery. When run with local `--out`, it reports the configured `standing_spool_prefix`. Each recipe and saved revision reports `protected_destination_required` when standing delivery may contain protected PTT originals. Saved one-time requests have `watch_request = true` and use the standing destination. The report includes the canonical watch pin and omits the output directory path.

Use `--source-prefixes ./prefixes.json` with local `--out` to select standing output prefixes by record source. The JSON document is an object such as `{"forum_web":"archive/forums/"}`. A prefix ends with `/` or is empty for the spool root. Sources omitted from the object use `--prefix`. The recipe hash remains the same, even when its standing destination changes. Private missions continue to write evidence within their own directories. Preflight reports the configured overrides in `standing_spool_source_prefixes`.

Keep the previous default prefix when first adding overrides to a state directory written by an older collector. Settle the source's standing outbox and ship its local batches under the previous configuration before changing the prefix. This includes deliveries from one-time watch requests. Pending standing outbox entries or unshipped batches under the previous prefix produce `standing_prefix_change_pending` during a standing run and in preflight with `--inspect-state`. The shipper archives local batches under `.shipped/` after verifying the stored bytes. Private mission deliveries use their own destinations and recovery. Drain older outbox entries whose output scope was not recorded before moving the source. Unrelated sources can continue on their configured paths.

For an upgrade or rollback to a release that supports `--inspect-state`, pass the state directory to check the revisions pinned by the existing daemon. This reads a consistent SQLite snapshot in read-only mode. The report includes active and paused watches, pending publisher revisions, outstanding missions, and queued one-time requests. Each saved recipe is checked in its actual collection mode. Use `--watch-request-sources` to pass the candidate service's one-time request allowlist. You can also use `--inspect-state` in place of recipe inputs. The preflight checks configuration and worker capabilities before acquisition. A live shadow trial verifies reachability, robots, redirects, dynamic navigation, and delivery.

For an outstanding mission round with accepted leads, preflight also checks their scope and the candidate's source decisions. The saved collection row reports `active_run_id` and lists any failures in `lead_refusals` by lead position and, when available, site ID. The report omits lead URLs. A refused active lead makes preflight fail. Completed rounds remain in the mission's history.

## Configure and start

`ghimera-native golive CONFIG --api SOCKET` does this section for one site, with a trial and a way back: see [GOLIVE.md](GOLIVE.md).

`POST /v1/configurations` accepts an ID, mode, and the basename of an installed watch recipe. A mission requires `max_requests` and `max_seconds`. The response contains a revision digest. The daemon privately snapshots the recipe and keeps running collections pinned to it. A standing revision may change schedule or run settings while keeping site navigation and cursor identity consistent.

```json
{"id":"discussion","mode":"standing","recipe":"demo"}
```

`POST /v1/collections` accepts `configuration_id`, `revision`, and `idempotency_key`. A standing collector accepts `run_now`. A mission begins with the configured seeds and writes its evidence into its own private directory. Set `await_rounds` for a mission driven by an external planner. A start returns a collection ID and the original acknowledgment is replayable with the same key and payload.

If a start reply is lost, the caller can inspect the collection with `GET /v1/collections/{id}`. For `POST /v1/collections`, the ID is the first 32 lowercase hex characters of the SHA-256 digest of the UTF-8 string `collection:` followed by the original `idempotency_key`. Verify the returned mode, configuration ID, and revision against the original start request before using the collection. An absent collection returns `404 unknown_resource`.

Set both `await_rounds` and `defer_initial_run` when the planner supplies the first leads. The mission starts in `awaiting_round` with an empty run history and its original time and request budgets. The first round uses the same scoped leads operation as subsequent rounds. The capabilities response advertises `deferred_mission_start` before clients can use it.

## Read and control

| HTTP operation | Behavior |
|---|---|
| `GET /v1/capabilities` | Discover available recipe schemas, seed types, navigation features and worker operations. |
| `GET /v1/configurations` | List configurations with their current revisions. |
| `GET /v1/metrics` | Sample the daemon's process identity, active run counts, and delivery backlog. |
| `GET /v1/configurations/{id}/revisions/{revision}` | Inspect metadata for an exact revision. |
| `GET /v1/configurations/{id}/revisions/{revision}/preflight` | Check whether the exact revision passes the daemon’s current source allowlist and recipe capability checks. |
| `POST /v1/configurations/{id}/revisions/{revision}/resolve-mission-site` | Compare a URL against the pinned mission's listed `site_ids` without opening a run. |
| `GET /v1/collections` | List standing collectors and bounded missions. |
| `GET /v1/collections/{id}` | Inspect status, schedule, and active run. |
| `GET /v1/collections/{id}/runs` | List runs. Use the returned `next` value as `?after=…` to continue. |
| `GET /v1/collections/{id}/runs/{run_id}` | Read run coverage, refusal outcomes, and delivery receipts. |
| `POST /v1/collections/{id}/rounds` | Submit one round to a mission awaiting a round. Send `round_id` with scoped `leads` or `resume_recipe: true`. The daemon uses the pinned recipe and applies the original request and time budgets. |
| `POST /v1/collections/{id}/runs/{run_id}/observed` | Acknowledge a settled recoverable original response capture with an empty JSON object. |
| `POST /v1/collections/{id}/actions` | Send `action` and `idempotency_key`. Standing collectors support `run_now`, `pause`, `resume` and `stop`. Missions support `complete`, `cancel`, `pause`, `resume`, `recover` (one held after a crash) and `forget` (removes a finished mission's run records and keeps its evidence files, returning HTTP 409 `delivery_pending` if private delivery still needs settlement). Both support `retry_delivery` without source requests. |
| `POST /v1/collections/{id}/publisher-refresh-preview` | Return the effective recipe digest for a Web News standing collector. Send `recipe` and `expected_revision`. |
| `POST /v1/collections/{id}/publisher-refresh` | Update the outlet manifest of an existing Web News standing collector. Send `recipe`, `expected_revision`, and `idempotency_key`. To apply a previewed digest, also send `expected_spec_sha256`. |
| `POST /v1/collections/{id}/promotions` | Start an approved standing revision for an origin delivered by a completed mission run. |

Daemons advertising `configuration_preflight` return the revision's usual metadata when it passes the check. A disallowed source returns HTTP 403 with `source_not_allowed`. A recipe that needs an unavailable capability returns HTTP 409 with the corresponding reason. The check opens no collection and makes no source requests. The normal start and acquisition paths still check collection state and source access.

A standing collector shares a single active run across scheduled and manual starts. General recipe changes require stopping the activation before starting another revision. Use the publisher refresh operation for scheduled updates to an outlet manifest. A mission that completes its budget provides acquisition results for its caller to assess and publish. Cancellation retains private evidence under the existing custody boundary. Cancellation interrupts active native HTTP transfers. An interrupted response produces an acquisition-stopped outcome without retrying the request.

Run records include `queued_at`, `started_at`, and `finished_at` as each stage occurs. Cron-triggered runs also include `scheduled_at`, the original UTC due time in Unix seconds. Subtract `scheduled_at` from `started_at` for standing schedule lag, or `queued_at` from `started_at` for queue time in either mode. The daemon indexes pending runs and timers in SQLite, including when opening older state databases. It queues due standing work and retires expired missions that are waiting for a planner round while another collection is acquiring. By default one round executes at a time. If the current round belongs to the due standing watch, its timer remains due until the current round finishes. A queued delivery retry also preserves the timer. Once the retry settles, the daemon can queue acquisition with the original due time.

Start the API with `--parallel-standing` to let one scheduled single-site HTTP watch run during a private mission or a native standing stream. Standing recipes dedicated to Wikimedia edits or Bluesky Jetstream are eligible. If the HTTP watch outlasts the primary run, the next eligible private round can use the freed slot. The extra slot accepts scheduled item, list and feed seeds on the ordinary HTTP path. Routes configured for browser rendering, offline document conversion, grounding, publisher processing, forum conversations, cookies, media capture or platform-specific acquisition use the normal queue. Manual standing runs, one-time watch requests and delivery retries also use the normal queue. Both slots share host pacing, the source gates and the specialist worker, so a page that calls language detection or PDF extraction may still wait for that process. Standing and mission state and deliveries retain their existing scopes. The capabilities response reports whether `parallel_standing` is enabled.

The `read_document` capability enables sites pinned with `document_config_sha256` in either collection mode. The offline worker validates this policy pin before converting acquired PDFs or DOCX files. The item carries the document parser evidence and its authored links. [Worker protocol](WORKER-PROTOCOL.md#offline-document-conversion)

When `capabilities` includes `document_policy_digests`, every pinned policy
in the resulting recipe must appear in that list. Configuration registration,
collection start and publisher refresh return `409 document_policy_unavailable`
for a missing pin.

The `workload_metrics` capability advertises `GET /v1/metrics`. Its `ghimera.collection-metrics/1` response provides `sampled_at`, `process.pid`, `process.started_at`, and `runs.queued` and `runs.running`. The `outbox` object gives `entries`, remaining `items`, and entries with unsettled delivery `reservations` across standing and mission output. Scheduled watches count as queued once the scheduler admits a run. A scheduled watch delayed before enqueue appears in that run's `scheduled_at` time. For service-wide CPU and memory, sample the daemon's cgroup to include its child workers.

The `mission_site_resolution` capability lets the broker resolve a host shared by several approved site profiles. The daemon checks the URL against each supplied profile's seeds and follow rules. It returns `resolved` with the single matching site ID, `unmatched` when none match, or `ambiguous` when several match. The site's capture restrictions still apply. The broker submits the resulting site ID through the ordinary scoped mission round API.

### Render HTML

Both collection modes support `render_html = true` on a native `ghimera.watch/2` site with exact public hosts, `item`, `list` or `feed` seeds, and honored robots rules. Publisher sites can also use sitemap seeds on a daemon advertising `publisher_render_html`. Register other render recipes on a daemon advertising `render_html`. Keep the browser configuration and selected hosts in the private deployment. Sites with cookies and forum conversations use their own acquisition routes.

The collector checks both the original HTTP response and the rendered HTML for access barriers. A rendered login wall, paywall, or verification page records a `blocked` outcome and uses the existing host cooldown. Pending discoveries and comment pages remain eligible for retry, and other hosts continue under their own schedules and budgets.

C++ acquires each eligible HTML page and passes it to the configured isolated renderer. The rendered document supplies list links and item fields. `provider_record.raw` describes the original response. `provider_record.render` binds the source digest, DOM digest and browser configuration and records resource counts. HTML render routes reread the document so script changes can affect its extracted content even if the source validator stays the same. Feed parsing and explicitly bounded single-hop captures use the original response. The worker uses `http.max_redirects` from its private configuration for browser subresources. A configuration without an `[http]` table permits zero resource redirects. Each permitted hop still passes through the native source, robots, pacing, and request budget checks.

Collection run receipts and completed run listings report `worker_calls` by operation. `answered` counts successful worker protocol responses and `failed` counts refusals, cancellations, and transport failures. The native site outcomes still record whether a response yielded usable content. `wait_seconds` sums time spent waiting for the worker slot. `occupied_seconds` sums time holding the slot, including resource requests serviced by the collector and cleanup after a failed call. These per-call sums can overlap across operations and with other site activity. Runs without worker calls report an empty object. Original-response captures, delivery-only runs, and older receipts may omit the field.

### Paginate an HTML listing by query string

On a native `ghimera.watch/2` site, set `paginate_query_parameter = "page"` when its listing links carry page numbers as `?page=2`. Name the actual numeric parameter in the private recipe. Keep the existing `paginate` URL patterns to admit only the intended listing URLs, and set `paginate_order` to the listing's direction. Ghimera picks the nearest page in that direction and preserves the complete admitted URL, including its other query parameters. The chosen parameter must appear once and contain a literal nonnegative decimal integer. Ghimera uses the fetched page's effective URL to determine its position after a redirect. Omit the setting to keep pagination by numbers in the path.

The setting applies to HTML `list` seeds, including rendered listings. Set `backfill_pages_per_run` to let standing watches and repeatable mission rounds continue through the saved archive cursor. When a publisher's discovery budget is tight, the listing head and saved archive share the available turns. A failed archive attempt keeps its cursor eligible and leaves a subsequent turn for current listings. The daemon advertises `list_query_pagination`.

For a native site with a `stop` rule, the collector checks each redirect destination and caller-submitted mission lead before requesting it. A refusal leaves the mission available for another scoped round when the lead was rejected at submission. The allowed destination enters through the site's source decision, robots rules, and pacing. A stop rule governs navigation. An authored citation to that URL can still be retained in the item.

### Promote a mission site

A daemon advertising `mission_site_promotion` records the original and final public origins of acknowledged items in private mission batch receipts. Use the run's `evidence_origins` to choose a site. Install a standing recipe for the approved site and register it through `POST /v1/configurations`. The standing recipe defines what can be fetched, the source binding, and the schedule.

Send `run_id` and `url` for the discovered site, `configuration_id` and `revision` for the standing recipe, and an `idempotency_key`. The target must be a single-site standing configuration whose seeds all use the delivered scheme and host. `run_now` optionally queues its first run. The response returns the standing collection and its origin and mission references under `promoted_from`. The standing watch starts with its own checkpoints, delivery scope, and quota. Mission items and their delivery receipts stay private. Use a fresh mission run when an older receipt lacks origin metadata.

When the daemon advertises `mission_recipe_rounds`, send `{"round_id":"continue-collection","resume_recipe":true}` to continue from the mission's recipe checkpoints. This round takes no caller-supplied URLs or capture limits. It uses the original mission request budget, deadline, private state, and output directory. Use a new round ID for each requested continuation.

A run receipt lists acknowledged batch keys and digests under `feed.batches`. The colocated broker reads mission objects under the collection's private evidence directory. When a delivered item names an original object in `provider_record.raw`, the broker can verify and recover the response bytes by that reference. The accompanying `provider_record.http` records the request URL, final URL, status and content type.

On a daemon advertising `single_hop_capture`, a mission round may send one public lead and a `capture` object with positive `max_bytes` and `max_seconds`. The run uses the smaller of the requested and configured limits, starts its allowance when queued, and disables redirects, transport retries, and grounding for that source request. The selected site must have no configured cookies. The existing route can continue a response that needs a session, a redirect, or browser handling.

A capture still in the queue when its allowance expires settles as a failed run with a `capture_deadline_exceeded` receipt. It spends zero source requests. The mission can accept another round if its own deadline has time remaining. A mission whose deadline has also elapsed completes with reason `deadline`.

On a daemon advertising `private_original_response`, include `"response_only": true` in `capture` to request the exact HTTP hop. The collector checks the configured terms, robots rules, public address and mission allowance before fetching it. The completed `ghimera.capture-run/1` receipt binds the response URL, status, selected ordered headers, length and SHA-256 to an object under that mission's private directory. The broker verifies the object before applying its own redirect, rendering or source-session policy. The custody path also handles interstitials and errors as private mission evidence. Responses requiring the existing HTTP adapter carry `needs_incumbent_http` and the receipt carries only approved header fields.

A daemon advertising `conditional_original_response` accepts `if_none_match` and `if_modified_since` in a `response_only` capture. Each supplied value must contain 1 to 4096 printable ASCII characters. Validators apply only to the lead URL. Use a fresh round ID for each new observation and reuse that ID and its exact payload to recover a submitted round. For a bodyless 304 response, the receipt records the origin status and the digest of the empty response. The caller can then reuse its separately verified original evidence.

When the daemon advertises `capture_revalidation_history`, `POST /v1/collections/{id}/capture-revalidation` takes the exact `site_id` and `url` and reports `revalidated` as a boolean. This read-only operation checks the mission's saved response-only rounds for a conditional 200 or 304 response eligible for direct use. A restarted caller can use the result to request a fresh observation when a later fetch carries no validators. The lookup spends no acquisition requests and returns no response bytes.

When the daemon advertises `recover_unobserved_captures`, an original-response round may also set top-level `recover_unobserved` to `true`. A matching request in the same mission reuses the unacknowledged run for that site, URL, and validators, even if the broker lost its original round ID. The accepted run keeps its original acquisition limits. The caller still applies its current evidence read limits. Once the caller has consumed the outcome, acknowledge the run through `/observed` before requesting another observation with the same site, URL, and validators. The acknowledgment is idempotent, and previously accepted round IDs continue to replay their original run.

The native API runs `item`, `list`, `feed`, structured `records`, pointer `index`, `api`, `ranked_html`, and `youtube_atom` seeds. A records document can contain JSON rows, nested JSON lists, or CSV rows. The collector reads the document through the source policy and emits one item for each mapped row. Conditional reads for a records seed resume after a complete projection under the pinned recipe and use validators from the seed's direct response. A changed recipe, a partial projection, or a legacy checkpoint without that binding requires a fresh body. This lets the collector restore earlier values if the source returns to a previous document while newer rows are deferred. Advanced browser and challenge integrations retain their Python service interfaces.

The optional `--parallel-standing-sources` setting allows two standing runs from different record sources to overlap in one daemon. An additional run needs ordinary HTTP routes and shares the existing host pacing and request limits. Two distinct ordinary HTTP outlet watches can also overlap when they use a local spool. The capability `parallel_outlet_standing` reports this support. Outlet delivery keeps one ordered queue and one daily source allowance. New batches group rows from the same acquisition, and receipts attach to the owning active run even when another outlet watch drains the queue. Earlier reservations keep their original membership on retry. Other same-source runs use the existing scheduling rules.

With a local spool and `--parallel-standing-sources`, `--parallel-ptt-standing` also allows two ordinary PTT watches to overlap when their pacing settings match and their seed URLs are disjoint. Both watches use the same host pacing, ordered delivery queue and daily source allowance. Each acquisition keeps its own delivery receipts. The capabilities response reports `parallel_ptt_standing`.

With `--parallel-standing-sources` and a local output spool, `--standing-slots 3` adds one slot for eligible standing HTTP runs. When a standing run needs the primary slot, the scheduler can assign the ordinary HTTP run already there to an available additional slot. The HTTP run continues with the same identity and request state. The default is two slots. At most two distinct outlet watches can share the same source, and all watches share the existing host pacing and limits. The capabilities response reports the configured `standing_slots` value.

With `--reload-decisions`, the daemon reads its decisions files again at the start of each run, also while other runs are reading. A run keeps the decisions it started with until it ends. The next run gets the new ones, so a new host needs no restart. Runs with different decisions can share a delivery queue: an item is checked at delivery against the decisions of the run that read it while that run is active, and against the latest ones after it. When the files do not load, the decisions in force stay, the reason goes to standard error, and each run's receipt carries it as `decisions_kept`. Replace a decisions file with a rename, so that no run reads half of it. A run continued after a restart gets the decisions the daemon loads then.

A site of a `ghimera.watch/2` recipe can have its own `schedule`, in the recipe's `schedule_timezone`. The collection's `next_run_at` is the earliest time any site is due, and a scheduled run reads the sites whose time has come. The recipe's `schedule` stays the time of every site without its own. A run started with `run_now` reads every site.

When a scheduled PTT article revisit returns a direct HTTP 404 or 410, the collector keeps the article checkpoint and delays the next attempt by the first `revisit_after_seconds` interval. The delay survives a restart and leaves the revisit outstanding. New discoveries can proceed during the delay. Run receipts report deferred articles as `ptt_revisits_deferred`.

With `--parallel-standing-sources` and a local output spool, an active standing run can publish up to one committed batch per output queue every 30 seconds. The same SQLite transaction settles delivery and saves the batch reference for the run. After a restart the run resumes acquisition and includes its previously delivered batches in the final receipt.

With those settings, `--checkpoint-standing-on-stop` allows SIGTERM and SIGINT to interrupt standing acquisition at its normal cancellation points and settle its committed local batches. When acquisition observes the stop, the next daemon resumes the active run with its original ID and start time. The final receipt combines request, item and worker counts and observed refusals from each saved acquisition segment. Delivery batches still settle independently in the outbox. Private missions, one-time requests, and delivery retries drain using the normal shutdown behavior. The capabilities response reports `checkpoint_standing_on_stop`. On systemd, use `KillMode=mixed` so the collector receives the initial signal and can close its specialist worker.

Enable both `--parallel-standing` and `--parallel-standing-sources` to allow one private mission to acquire while the standing slots are in use. The capabilities response reports `parallel_private_mission`. The mission uses its own deadlines, request budget, state, and private output. Host pacing and specialist workers remain shared. One-time watch requests and delivery retries continue to use the normal queue.

A queued index archive can follow an HTTP-to-HTTPS upgrade for the same host, path, and query on standard ports. Article stop rules still govern discovered articles and other redirect destinations. Each archive hop uses the existing source, robots, and pacing checks.

## Public ranking charts

The `ranked_html` capability reads a pinned HTTPS chart with the native HTML parser. A `ghimera.watch/2` recipe with `record_source = "web_ranking"` configures one ranked seed per site and uses the site ID as the chart ID. Set the exact host, source decision and chart time zone in the private recipe. The same recipe runs in standing and mission mode. To run another observation in a mission, resume the recipe or select one of its exact chart URLs as a mission lead.

`[sites.seeds.ranked_chart]` requires a `name`, a `rows` selector, and relative `rank` and `headline` selectors. The last selector identifies the anchor that supplies both the headline text and URL. `kind` is `board` or `aggregate`. Optional `platform` and `heat` selectors read one value per row. An optional `date` selector supplies a provider date in YYYY-MM-DD form. Otherwise the collector uses the local date at fetch time. `min_rows` defaults to one. The collector validates the entire response, sorts rows by explicit positive rank, and preserves rank gaps. Duplicate ranks and malformed or partial responses leave the previous chart and validators intact.

The output includes one versioned external item per watch, chart and chart date. `provider_record.ranking` contains the chart ID, name, kind, date, time zone, date basis, observed UTC time, snapshot digest, and rows with rank, headline, URL and optional platform and heat. Chart items leave publication time empty. The structured rows retain their links and the item also carries a bounded list of links in `watch.links`. A new complete read takes a new version when the ranking changes. Repeated reads use the same version. Each successful check in the `ranked_charts` run receipt carries the chart date, snapshot digest, and response body digest, including HTTP 304s. A provider chart date can differ from the observation date. The collector reads a fresh response after the local clock rolls over or when an older checkpoint lacks a snapshot binding. Standing and mission evidence use their respective existing delivery paths.

The HTTP routes distinguish literal examples inside an article's code blocks from live challenge markup. The collector can deliver a public article that discusses CAPTCHA mechanisms. An active challenge records a host hold under the recipe's pacing policy. Later eligible requests can continue through the original route once the hold expires.

When the capabilities response reports `grounding: true`, both modes accept recipes with a grounding fallback. An unavailable primary route can trigger a bounded search after the ordinary source reads. Citation reads need approval for the cited host and the configured record source. They use the citation host's robots policy and allow redirects within that origin. Each delivered citation includes the original site, query, citation URL, and provider under `grounding`. Run receipts list search outcomes under `grounded`. Nodes without a search worker return `recipe_requires_grounding_worker` when registering a grounding recipe.

The shared HTML reader resolves relative links and preserves query parameters and fragments in authored evidence. Grounded citation fetches use fragment-free URLs and retain their existing item identities.

An index recipe follows publisher pointers to delimited text files or ZIP archives, then fetches the scoped article URLs from the configured column. Pending archives and article links survive collector restarts and item caps. Output includes the pointer URL and archive checksum under `provider_record.index_discovery`.

## First Alert HTTP providers

When the daemon advertises `first_alert_http`, both collection modes accept a `ghimera.watch/2` recipe with `record_source = "first_alert"`, one site, one `first_alert` seed, and a `[sites.first_alert]` table. Set `provider` to `usgs`, `gdacs`, `jma`, `jtwc`, `ioda`, or `cloudflare`. Daemons advertising `first_alert_pageviews`, `first_alert_wikimedia_edits`, `first_alert_aircraft`, or `first_alert_maritime` also accept `wikimedia_views`, `wikimedia_edits`, `adsblol`, or `aisstream`, respectively. Keep provider URLs, selection filters, schedules, and credential environment bindings in the private recipe. Each provider has its own standing allowance and delivery queue. Mission output is private and uses its own allowance within the mission's request and time budgets.

IODA fills the configured lookback window when the round starts. Cloudflare stages events only when all pages are validated. Its token stays in the request header on the configured origin. Output includes normalized event evidence, stable event IDs, versions, and source links. Provider response digests remain in item provenance. First Alert keeps the parsed evidence and discards complete response bodies.

RSS and Atom hazard bulletins retain authored summary links, including section fragments. Relative destinations use the summary's inherited XML base or the effective feed URL. A link correction can advance the event version even when its summary text stays the same. The rollback checkpoint keeps the incumbent event fingerprint.

Pageview recipes use `%Y`, `%m`, `%d`, and `%H` in the dump URL. The `[sites.first_alert.pageviews]` table supplies `hourly_start` as a UTC hour, `max_uncompressed_bytes`, `baseline_windows`, `absolute_floor`, `multiplier`, and `article_url` with `{language}` and `{title}` fields. Each entry under `[[sites.first_alert.pageviews.pages]]` pins a language and title. The collector uses its declared User-Agent and the source's robots decision. The download streams through gzip verification with separate compressed and expanded byte limits. The collector combines desktop and mobile counts for pinned pages and keeps bounded hourly totals in SQLite. Raw dumps are discarded during acquisition.

Standing collection reads one completed hour per run. A mission can acquire the hours needed for a baseline and one scoring window within its configured budgets. Ghimera keeps the hour eligible for retry when the file is missing, truncated, or unreadable. The hour advances after all selected alerts are staged with their versions. The rollback command requires a fully staged hour and a settled outbox. It returns the next hour and acknowledged versions in the incumbent checkpoint format. The native baseline is stored separately from that format.

Wikimedia edit recipes use `[sites.first_alert.wikimedia_edits]` with `stream_seconds`, `window_seconds`, `max_window_events`, the spike thresholds, and the article template. Each entry under `[[sites.first_alert.wikimedia_edits.pages]]` pins a language and title. `timeout_seconds` bounds connection setup and idle gaps. The collector uses the source's robots decision and its declared User-Agent. Each observation must include an uninterrupted window long enough to align to UTC, build a baseline, and score a complete window. A mission's remaining time must cover that observation, plus setup and any robots requests.

The edit stream delivers aggregate counts and article links. Duplicate edit IDs use transient hashes, and editing accounts, edit content, raw frames, and partial windows are discarded. An early disconnect, idle gap, cancellation, or exceeded stream bound leaves the observation unpublished. Edit checkpoints carry event versions and UTC allowance through writer handoff and rollback. Every observation establishes its own baseline.

Aircraft recipes use `reference_url` for attribution and `[sites.first_alert.movement]` for `stale_seconds`, `state_retention_seconds`, `max_entities`, and an optional provider ID `watchlist`. Each `[[sites.first_alert.movement.regions]]` entry defines a named region with `south`, `west`, `north`, `east`, and an optional `country`. A west boundary east of the east boundary describes an antimeridian crossing. The collector polls the declared HTTPS endpoint with its identified User-Agent through the source decision and pacing rules.

Aircraft alerts carry a named region, observation time, provider identity, attribution, and event type. Coordinate samples and full snapshots are discarded after each poll. Region membership, reported signal, and sample time stay in process memory. A first observation following startup or expiry can establish presence. Entry and exit require consecutive observations in the same watch or mission. The writer handoff carries event versions and UTC allowance, and startup establishes a fresh membership baseline.

Maritime recipes reuse the movement region and watchlist format. Set `provider = "aisstream"` and supply `stream_seconds` and `max_reports` in `[sites.first_alert.aisstream]`. An enrolled `aisstream_window` worker reads its endpoint, region pins, watchlist, and terms decision from private configuration. It handles WebSocket compression and the subscription credential. The C++ core authorizes and accounts for the connection, processes the bounded reports, and delivers named-region alerts with incumbent identities and attribution. Interrupted windows are discarded. Mission and standing membership use separate in-memory scopes, and their handoff uses the same writer checkpoint format as aircraft.

Stop the incumbent provider writer before snapshotting its checkpoint for handoff. Check the snapshot first, then apply the idempotent import to private native state. For rollback, stop the native watch, settle the provider outbox, and export using the original recipe and snapshot. Export verifies acknowledged versions and the UTC delivery count.

```bash
ghimera-native import-first-alert-state --dry-run private.toml legacy.json
ghimera-native import-first-alert-state --state ./state private.toml legacy.json
ghimera-native export-first-alert-state --state ./state --out rollback.json private.toml legacy.json
```

## Native Naver routes

When the daemon advertises `naver`, a `naver` watch/2 recipe can define one site per content kind (`blog`, `cafe`, or `news`). Use `naver_search` with its private `naver_query`, `naver_rss` for blog feeds, and `naver_section` for news sections. In each site's `[sites.naver]` table, configure the lead pattern with named `owner` and `post` groups, the article and public URL templates, and the author scope. An optional next-page pattern names its URL in a `next` group. Each acquisition origin must appear in the site's host list and have a recorded source decision.

The blog route can extend its RSS watchlist from public search results and authored links when `rss_url` is configured. `rss_owners`, `rss_refresh_seconds`, `rss_per_run`, and `max_watch_blogs` control that schedule. RSS and news-section discovery use HTTP validators after leads from a direct response have been queued durably. A redirect or a legacy checkpoint without a URL binding requires an unconditional read on the next poll. `naver_max_items` limits article attempts across the whole run, and pending leads stay in SQLite. Optional reaction reads are batched. An article-specific Café membership response may produce a public search preview already discovered by the collector. Items retain stable platform IDs, author and community scopes, publication dates, and links from the article body.

Standing collection and pinned mission recipe rounds use these routes. The source retains its configured pacing, redirect admission, and request allowances. Missions have private discovery and output state. A lead-only mission round still uses its separately scoped URL capture flow.

### Collect comments and replies

Daemons advertising `naver_comments` accept an optional `[sites.naver.comments]` block. Provision an approved public comment route in private configuration and add its exact origins to the site's host list. Collection uses the ordinary terms and robots gate. A Café membership preview never starts a comment read.

```toml
[sites.naver.comments]
list_url = "https://comments.example.test/articles/{owner}/{post}?cursor={cursor}"
replies_url = "https://comments.example.test/articles/{owner}/{post}/replies/{parent}?cursor={cursor}"
rows = "result.comments"
id = "id"
body = "body"
parent = "parentId"
published = "postedAt"
author_id = "author.publicId"
author_name = "author.displayName"
next = "result.nextCursor"
reply_count = "replyCount"
inline_replies = "replies"
revisit_after_seconds = [3600, 86400]
```

Field names are dotted paths in the approved response. Configure `next` for cursor pagination or `total_pages` for numbered pages. `first` supplies the initial token and defaults to `1`. `body_format` accepts `text` or `html`. Supply `permalink` with `{comment}` when the provider offers a comment-specific URL. Otherwise the article URL is used. A JSONP response is parsed as JSON data inside its wrapper.

The collector schedules public articles, including a bounded recent backfill when upgrading a standing revision. Older Café articles need an acknowledged full-text observation. `pages_per_run`, `items_per_run`, `visits_per_run`, `max_page_bytes`, and `backfill_seconds` bound the work. A saved page resumes after a run cap or restart. Each comment carries its stable ID, article root, parent, and authored links. A display name can be recorded when no stable public actor ID is available. Comment delivery shares the source's daily allowance.

Stop the incumbent writer and use a SQLite backup of its collector database with the corresponding writer checkpoint for handoff. The dry run validates inputs and reports counts. The actual import requires a private native state directory and is replayable.

```bash
ghimera-native import-naver-state --dry-run private.toml legacy.sqlite writer.json
ghimera-native import-naver-state --state ./state private.toml legacy.sqlite writer.json
```

The import preserves the incumbent's active suppression window, pending leads and their attempt counts, scheduled blog watches, Café ID cache, and today's delivery spend. Use the incumbent daily cap on the native writer.

For rollback, settle the standing outbox and stop the native writer. Export with the original recipe and import snapshots. The command checks each acquired record against an acknowledged delivery checkpoint and reconciles the per-watch delivery count. It refuses export if a checkpoint is missing or the counters disagree.

```bash
ghimera-native export-naver-state --state ./state --out ./rollback private.toml legacy.sqlite writer.json
```

The command creates a new private directory with `collector.sqlite`, `writer.json`, and a checksum receipt. Restore the database and writer checkpoint to the incumbent's configured paths as a pair. The export carries forward acknowledged article identities, pending leads and retry counts, blog schedules, Café IDs, and UTC delivery usage. Comment deliveries count toward that usage. Ghimera retains the comment version history and visit queue in its native state directory for the next native activation. Hold production cutover pending an end-to-end delivery comparison and a live rollback drill.

## Publisher articles

Set `publisher_articles = true` on a new `ghimera.watch/2` recipe for `official_media` or `web_news`. Both modes accept `list`, `feed`, `sitemap`, and `item` seeds. The collector applies the recipe's hosts, follow patterns, and source decisions. Publisher feed and sitemap seeds can use their declared hosts without a follow pattern. Each publisher redirect passes through the site's stop rules, admission, robots, pacing, and the request budget. The collector refuses an excluded destination before fetching it. The collector keeps the discovery URL as the item ID used by the existing feed binding. The HTTP block records the effective URL after redirects. Original responses use the content-addressed raw store. HTML articles use the native reader, configured selectors, authored links, and discovery dates when the page omits a usable publication date.

The collector queues discovered URLs, titles, and dates in SQLite before committing list or feed validators. Pending articles survive a run cap, restart, and a changed feed. The local scheduler shares this path between standing runs and missions. Source cooldowns and all normal mission budgets apply.

Set `render_html = true` on a specific publisher site when its HTML listings or articles require JavaScript. The shared browser worker renders the HTML, then the native publisher reader extracts the article from the DOM and retains the original HTTP response separately. The provider record includes both digests and the renderer lineage. Changes to the article, its authored links, or the renderer identity advance the item version. Feed and sitemap XML still use the native discovery parsers, and configured document workers still read PDFs and DOCX from the acquired bytes.

Sitemap indexes add child documents to a durable discovery queue. URL sets add scoped article links. The collector accepts gzip documents within an 8 MiB expanded limit and parses XML without DTDs. It tracks visited documents until a pass finishes, retries failed documents in the next pass, and uses cached child links to continue discovery after a conditional `304` on an index. Sitemap `lastmod` is a modification date. Explicit publication dates can supplement article metadata. `max_pages_per_run` bounds discovery on each site. A site with both sitemap and ordinary seeds shares that budget, alternating when it has room for one discovery request per run.

A deployment can generate its recipe from its own outlet lists. Keep their order when it decides which of two outlets with one host is read. Check the generated recipe with `ghimera-native check` before installing it as a mission or standing configuration.

### Shared publisher extraction profiles

On a daemon advertising `publisher_extraction_profiles`, define a named extraction table in the private recipe and reference it from outlets that share a layout. An outlet can override any of its fields through `[sites.extraction]`. Overrides replace the whole field, so an empty list clears an inherited selector list. Each outlet still declares its hosts, seeds, navigation scope, and any comment mapping.

```toml
[publisher_extraction_profiles.newsroom]
title = ["article h1"]
body = ["article .story"]
drop = [".promotion"]

[[sites]]
site_id = "fixture-news"
hosts = ["news.example.test"]
seeds = [{kind = "item", url = "https://news.example.test/story"}]
publisher_extraction_profile = "newsroom"

[[sites]]
site_id = "fixture-feature"
hosts = ["feature.example.test"]
seeds = [{kind = "sitemap", url = "https://feature.example.test/sitemap.xml"}]
publisher_extraction_profile = "newsroom"

[sites.extraction]
body = ["article .feature"]
published = ["time.article-date"]
timezone = "Asia/Manila"
```

Choose discovery and comment handling independently for each outlet. A shared profile can be used with direct articles, feeds, or sitemaps, and with separate HTML or structured comment layouts. Use private site fields for selector and field changes. A different traversal protocol or response format can use a small family adapter that shares the collector's request, checkpoint, and delivery services.

A configured publication selector can read an ISO date-time without an offset using the outlet's timezone. An explicit offset takes precedence. Date-only values keep their day precision.

For dates printed as text, `published_pattern` can match the date when selectors and structured page metadata supply none. It uses the outlet's timezone and takes precedence over a discovery date. `author_pattern` can read a printed byline when the author selector is empty. It checks the extracted article first, then the page after configured exclusions, and uses a named `author` group when provided.

Both modes pin the expanded per-outlet rules in the configuration revision. An equivalent recipe with inline rules has the same digest. Saving changes to the private template takes effect when a new revision is applied. Existing missions keep their pinned rules.

### Inline publisher comments

On a daemon advertising `publisher_html_comments`, enable a `[sites.publisher_comments]` mapping for an outlet that has admitted comments in the article's public HTML or rendered DOM. Configure the row, stable ID attribute, and comment body. Optional selectors supply a public author, a machine-readable publication time, and an article fragment permalink. An explicit parent attribute on the comment row can supply a reply target. Use `id_pattern` with a named `id` capture when the attribute needs normalization. Comments keep the article root, their own stable ID and versions, explicit replies, and authored links. The native collector excludes the mapped rows from article extraction and resolves a comment permalink within the acquired article.

```toml
[sites.publisher_comments]
row = ".comment"
id_attribute = "data-comment-id"
body = ".comment-body"
parent_attribute = "data-parent-id"
author = ".comment-author"
author_id_attribute = "data-public-author-id"
permalink = ".comment-link"
published = "time"
items_per_run = 60
```

Both modes share the parser. The HTML reader for publisher comments and public Discord messages resolves relative authored links against the page's HTML base URL and retains their fragments. Each site has a per-run allowance for new and changed comments. If a page runs out of room, a later run continues under the same article ID and existing acquisition budgets. Standing comments share the source delivery allowance. A missing row leaves the last observation in place.

On a daemon advertising `publisher_comment_profiles`, share the comment layout across outlets that use the same markup or response schema. Define `[publisher_comment_profiles.<name>]` and select it with `publisher_comment_profile = "<name>"` in each site. Site fields in `[sites.publisher_comments]` override the profile. For structured layouts, define `[publisher_comment_profiles.<name>.json]` with the common response mappings. The site's `[sites.publisher_comments.json]` overrides individual fields, including a changed author or body path. Declare HTML continuation selectors, URL patterns, request limits, JSON hosts, and source decisions on the site. A site may set `publisher_comments = false` to turn off a selected profile. Both modes pin the resolved mapping.

On a daemon advertising `publisher_comment_pagination`, add `next` and `page_pattern` to the comment mapping when the article or a comment page links to an HTML continuation. Set `next` to the private CSS selector for the link, and `page_pattern` to the private URL expression for eligible comment pages. The collector applies that expression, the site's stop patterns, and the article's origin to the selected link and every redirect. Each continuation uses the standard source decisions, pacing, robots rules, and network budget. The next page and partial progress survive restart.

A corrected explicit permalink on the same document advances the comment version under the same ID. The collector prefers an explicit article permalink over one on a continuation. A duplicate with an alternate continuation link keeps the previously observed permalink while that URL stays in scope.

```toml
[sites.publisher_comments]
row = ".comment"
id_attribute = "data-comment-id"
body = ".comment-body"
next = "a.next"
page_pattern = '\Ahttps://publisher\.example\.test/comments\?page=[0-9]+\z'
pages_per_run = 2
max_pages_per_thread = 32
```

Continuation reads count toward the publisher's shared article request budget. Eligible articles and saved comment pages alternate when a site has room for one request. Cycles and ambiguous next links end the traversal at the last eligible page. The collector can discover the thread again when the article is reread through standing discovery or its revisit schedule.

On a daemon advertising `publisher_comment_revisits`, a standing recipe can set positive, increasing `revisit_after_seconds` offsets in the publisher comment mapping. For example, `[3600, 86400]` revisits the linked thread one hour and one day after the article was first observed. The comment frontier schedules the linked page independently of article validators and consolidates elapsed offsets when a scan finishes late. When the acquired article advertises a different admitted comment entry, the next scan starts there and retains the article's original schedule anchor and comment identities. An unchanged entry keeps its continuation and due time. Visits use the existing source decisions, pacing, and acquisition budgets. Missions follow their pinned recipe and can continue unfinished page work within the mission lifetime.

### Structured publisher comments

On a daemon advertising `publisher_json_comments`, put a `[sites.publisher_comments.json]` mapping under the parent pagination settings. The parent `next` selector identifies the public endpoint exposed by the article. Set `next_attribute` if the endpoint appears in an attribute other than `href`. An outlet can also supply the inline HTML row mapping if the article carries comments alongside the endpoint.

```toml
[sites.publisher_comments]
next = "section[data-comments]"
next_attribute = "data-comments"
page_pattern = '\Ahttps://comments\.publisher\.example\.test/thread\?'
pages_per_run = 2

[sites.publisher_comments.json]
host = "comments.publisher.example.test"
terms_decision = "publisher-public-comments"
rows = "result.posts"
id = "id"
body = "content.html"
parent = "parentId"
author_id = "author.id"
author_name = "author.name"
published = "postedAt"
permalink = "permalink"
links = "content.references"
inline_replies = "replies"
next = "result.after"
cursor_parameter = "cursor"
body_format = "html"
```

JSON field names are dotted paths. Omit `rows` for a top-level array. A `next` value can supply a continuation URL. If `cursor_parameter` is configured, it supplies a token for that query parameter instead. Set `format = "jsonp"` for documented JSONP responses. Ghimera parses the wrapper as data. The comment route uses the article origin by default. A delegated `host` names an exact HTTPS destination for comment pages. Set `terms_decision` when comment access has its own recorded decision. The collector applies the decision and page URL expression on each request, including redirects. It reads public responses anonymously. These requests use the same standing or mission budgets and saved frontier as linked HTML pages.

### Refresh a standing outlet manifest

Run the daemon with `--reload-decisions` to advertise `publisher_refresh`. Install the new recipe in the daemon's private recipes directory with the existing watch ID and exact outlet hosts. Update the deployment's recorded decisions before requesting the refresh. The daemon loads the configured decisions at the start of each run.

`publisher_refresh_preview` advertises the preview operation. It applies the same outlet identity and pacing rules as a refresh and returns `current_spec_sha256`, the proposed `spec_sha256`, and `changed` without adopting a revision. Use the returned proposed digest as `expected_spec_sha256` when applying an approved revision. If the resulting digest changed after preview, the refresh returns `409 publisher_spec_digest_changed` and leaves the collection at its prior revision.

```json
{"recipe":"new-outlet-manifest","expected_revision":"current-revision-id","idempotency_key":"outlet-update-1","expected_spec_sha256":"0000000000000000000000000000000000000000000000000000000000000000"}
```

Use `pending_revision` as the expected revision when a change is already staged. Otherwise use `revision`. Concurrent changes made against an older revision return `409 revision_conflict`. A queued or running round keeps its pinned revision, which is recorded on the run. The collection adopts a staged revision when that round finishes or is cancelled, including after a daemon restart.

The update changes outlet hosts, seeds, follow patterns and language. It preserves the schedule, run budgets, per-site settings for known outlets and any stricter pacing. An outlet that keeps an established host also keeps its site ID, even if its manifest name changes. A host assignment that would merge independently tracked outlets is refused. Removed outlets leave the schedule. Their checkpoints remain available if they return. Saved work within the active outlet's scope keeps its place in the frontier.

Include `document_config_sha256` on an outlet to set or rotate its pinned
document policy. A generated manifest can omit the pin and retain the
outlet's existing policy. A changed pin refreshes that outlet's discovery
validators so its current feeds and sitemap can expose articles for another
parse. Article IDs and pending work carry forward. The daemon requires the
document worker before accepting a revision with a pin.

An explicit `render_html` value enables or disables rendering on an existing outlet. An incoming manifest that omits the field keeps the outlet's saved setting. Changing that setting refreshes discovery and retains existing article identity and pending work.

When the daemon advertises `publisher_extraction_refresh`, set `apply_extraction` to `true` in both the preview and apply requests to update extraction rules for existing outlets. The fields supplied by the referenced profile and the outlet's `[sites.extraction]` table replace their saved values. An empty selector list clears that field. Omitting a field from both tables keeps its saved value. A change refreshes the affected outlet's discovery and clears HTTP validators for its saved articles. Articles are reread when they next enter the normal frontier or revisit schedule. Their IDs, version history, and pending work carry forward.

When applying extraction changes, supply the full comment mapping, either inline or through a profile with its site overrides. Set `publisher_comments = false` on that site to disable collection. An omitted mapping keeps the saved selection.

To change an outlet's pagination through a refresh, include `paginate_query_parameter`, `paginate`, and `paginate_order` in the private incoming site. Set the parameter to an empty string to return to path-based ordering. If the parameter is omitted, the refresh keeps that outlet's saved pagination. A change resets the discovery cursor and retains article identities and pending articles.

### Publisher run limits

Set `[publisher_limits]` on a publisher recipe to share budgets across all of its sites. The converter defaults to the incumbent web-news limits of 200 discovery requests and 500 article requests per run.

```toml
[publisher_limits]
max_discovery_requests = 200
max_articles = 500
```

Discovery and article reads have separate budgets and resume positions. Sites get allowances in recipe order from the saved position. Concurrent workers can use their own allowances, and unused requests go back to the shared budget. Each admitted discovery document or article attempt spends one request, including conditional reads. Robots requests, redirects, retries, and bounded browser subresource requests use normal pacing and count against a mission's separate network budget. The daemon checkpoints spent allowances before starting each primary attempt so restarting the same API run preserves its limit. Reaching a run limit retains saved discovery and article work for later runs.

Runs using these limits delay acquisition when the delivery allowance is already committed. The run receipt reports the logical request counts and deferrals under `publisher_budget`. A recipe without `[publisher_limits]` keeps its existing per-site limits.

A deployment with its own publisher PDF reader names it with `--worker 'python -m your_package.publisher_pdf'`. The capability endpoint reports `publisher_pdf` when the installed worker advertises it. A failed PDF extraction leaves an explicit error and retains the article for retry. Native HTML collection runs without the worker.

### Publisher writer handoff

After stopping the incumbent poller, take a copy of its committed `ghimera.external-collector-state/1` writer file. Pass the complete set of private standing recipes for that source, keeping the incumbent's site IDs and host deduplication. A pending feed or list document must still be a declared seed. Pending child sitemaps can resume on a publisher site with a declared sitemap seed. Use a clean native standing watch for the transfer.

```sh
ghimera-native import-publisher-state --dry-run writer.snapshot.json recipe-a.toml recipe-b.toml
ghimera-native import-publisher-state --state ./state writer.snapshot.json recipe-a.toml recipe-b.toml
ghimera-native export-publisher-state --state ./state --out writer.rollback.json \
  writer.snapshot.json recipe-a.toml recipe-b.toml
```

The import carries versions, HTTP validators, pending sitemaps, pending article URLs and source dates, active host cooldowns, and the incumbent's spend for the current UTC day. Run the native collector with the incumbent's `--daily-cap` value so both use that allowance. The declared seeds resume ordinary feed and list discovery. An exact import can be replayed.

When an imported article comes up for collection, the native collector obtains a full response to check for authored links. It delivers the first native link evidence under the existing article ID at the next version. An unchanged article with no links keeps its imported version. Later reads can use the saved HTTP validators, and article edits continue to advance the version.

With `document_config_sha256` set, the first pinned parse of an imported
PDF or DOCX advances the existing article ID even when the text is unchanged.
The new version carries the parse evidence and any authored links. Repeating
the same parse suppresses another delivery.

For rollback, settle pending deliveries, stop the native daemon, and export with the original snapshot and recipes. Export requires each new version to have an acknowledgment and the acknowledged counts to agree with version history. The command creates a new private file. The incumbent can use that file as its writer state, including pending sitemaps, articles still waiting to be read, and today's delivery count.

After a standing outlet refresh, the export includes acknowledged versions from newly added or subsequently retired outlets. It maps active frontiers to the current manifest's site IDs. Resume the incumbent with the matching manifest and terms files.

## HTTP port, limits and crash holds

`api --service FILE` reads a `ghimera.native-service/1` table; [the example](../examples/native-service.toml)
shows every setting. The Unix socket keeps working beside it.

The port takes the same `/v1/` routes, with `Authorization: Bearer` and the token from the named environment
variable. It listens on loopback. A private address, Tailscale's range included, needs
`allow_private_address = true`; a public address or every address is refused. The first line on standard
output gives the health report and the address in use. Beside the `/v1/` routes there are:

| Route | Answer |
|---|---|
| `GET /health` | Missions by state, running now and at most, holds, disk space, bytes kept |
| `GET /manifest` | The settings and options in force and the capabilities; variable names, never values |
| `GET` and `PUT /deliveries/{id}` | Results from another collector, with `[delivery_destination]` |

`[jobs]` limits saved missions (`max_jobs`) and private missions run side by side (`max_active_jobs`), and
lets a stop cut missions short after `shutdown_grace_seconds`. A paused mission keeps its run, its request
count and the time it had left.

With `[recovery]`, a mission that a crash or a stop cut off is `held` until `recover`, or goes on by itself
with `on_restart = "continue"`, at most `max_attempts` times. One whose recipe or program options changed is
held either way (`policy_changed`, `recipe_changed`). Standing watches go on by themselves as before.

### Research questions through the port

A `[research]` table in the same file is the Python service's own `[service]` table, pasted under that name
(`ghimera.collection-service/1`, or `/2` with `[research.recovery]`); [the example](../examples/native-service.toml)
has one to uncomment. `research_source` above the tables is the record source for the site decisions (`web_news`). The
decisions are the ones given to `api --decisions`. These routes are on the token-protected port only.

| Route | Does |
|---|---|
| `POST /runs` | takes a `ResearchRequest` such as `{"intent": "What happened?"}` and answers 202 with its `run_id`; `local_documents` is refused, since a caller names no files of the machine |
| `GET /runs/{id}` | the job: its phase, last checkpoint, sealed result, and what became of the handing over |
| `POST /runs/{id}/pause`, `resume`, `cancel` | a pause takes effect at the next checkpoint |
| `POST /runs/{id}/recover` | lets a held job go on; the body names what it goes on from when the recovery form needs that |
| `GET /runs/{id}/model-attempts` | model calls whose outcome nobody knows |
| `POST /runs/{id}/observe-model-unknown` | all that is known about that call |
| `POST /runs/{id}/reconcile-model` | a person's decision about exactly that observation: one new attempt |
| `POST /corpus/query` | searches the store of kept pages |

Every job runs as its own process of this program, `rounds_per_checkpoint` rounds at a time. A finished run goes into
the store of kept pages (`[research.corpus]`) and the delivery queue (`[research.outbox]`).
If that fails only that step is tried again, at most `max_handoff_attempts` times; the run is not repeated.

`directory` holds, for each run, its job file, `RUN.output` and `RUN.log` with whatever it complained of. The folder is
made at the first start. After a crash a job that was running is held for `recover`, or goes on by itself with
`on_restart = "adopt_acknowledged"`, at most `max_adoption_attempts` times. A job whose recipe or settings changed is
held either way. A stop of the service lets runs reach a checkpoint for `shutdown_grace_seconds`; those go on at the
next start. `GET /health` and `GET /manifest` have a `research` part.

## Portable publication

For a standing watch, one-time request, bounded mission or research run,
use [native publication](PUBLICATION.md) to send explicitly approved
evidence to an independent recipient. Start the API with `--out` and
`--publication FILE` and run the publisher against the same policy. Each
recipient can verify the [portable format](PORTABLE-EVIDENCE.md) offline.
The API leaves existing local and direct routes available.

Read `GET /v1/operations` on the private socket. With publication enabled,
the `publication` field matches the corresponding field of
`ghimera-native publish status FILE`. During collection the run receipt's
`feed.batches[].publication_id` identifies the queued delivery. Local feed
completion can precede recipient verification. Use that ID for readback.

| Observation | How to proceed |
| --- | --- |
| `publication.staged_outbox.entries > 0` | Inspect the collector receipts for unsettled records. A reservation can precede admission to the publisher. |
| `publication.pressure` | Check pending bytes and count against their limits. Affected collections can report `waiting_for` equal to `publication_backpressure` at `GET /v1/operations/ID`. |
| `publication.oldest[].status` is `held` | Check the reason and grant, preserve the copy and follow [reconciliation](PUBLICATION.md#run-inspect-and-recover). |
| `publication.queues_empty` | Both local queues were empty at the snapshot. Check in-flight runs, research handoffs and the intended recipient before a transfer. |

Reconciliation for this route uses `publish reconcile`. It may finish an
interrupted publication. The separate result delivery command below has a
readback-only reconcile operation.

## Durable delivery queue

`ghimera-native delivery` keeps the files and records of the Python `ghimera-delivery`, so either can take
over from the other. [Its settings file](../examples/delivery-command.toml) names the queue, one destination
([a local store](../examples/directory-delivery.toml) or [another machine](../examples/remote-delivery.toml)),
the retry rules and what is removed when.

```bash
ghimera-native delivery create --config delivery.toml    # once: make the queue and the local store
ghimera-native delivery run --config delivery.toml       # until SIGTERM; one status line every status_seconds
ghimera-native delivery enqueue --config delivery.toml RESULT.json
ghimera-native delivery status --config delivery.toml [ID]
ghimera-native delivery reconcile ID --config delivery.toml
```

`run`, `serve` and `api` take `--delivery-queue delivery.toml` in place of `--out` or `--s3-bucket`. Each file
they would have written becomes one `ghimera.feed-object/1` entry, which the Python version does not know. On the
receiving side `delivery unpack --config FILE --out DIR` writes the files out again under their own names.

The native `reconcile` command reads the existing receiver receipt and
checks its identity and payload before acknowledging an expired attempt.
It never sends a new payload. See [uncertain outcomes](RESILIENCE.md#uncertain-outcomes).

The collector socket also exposes
`POST /v1/operations/research/retire`. Supply `{"run_id":"ID"}` to preview.
Add `"apply":true` to release a settled slot. Only verified completed jobs
with acknowledged handoffs are eligible. The [capacity guide](RESILIENCE.md#research-capacity)
lists retained data, status codes and inspection routes.

For the private mission associated with a delegated study, use
`POST /v1/delegations/RUN/retire` with `{"request_sha256":"DIGEST"}`
to preview. Obtain the digest from `GET /v1/delegations/RUN`. Adding
`"apply":true` archives a settled mission without dropping its receipts
or allowing resubmission. Follow the [two independent retention limits](RESILIENCE.md#release-a-delegated-mission-slot).
This operation leaves ordinary mission `forget` behavior unchanged.

## One-time watch requests

Enable `POST /v1/watch-requests` with `--watch-request-sources` listing the sources approved for one-time requests. Those sources also need to appear in `--allow-sources`. The capabilities response reports `watch_requests: true` when enabled. Submit the existing `ghimera.watch-request/1` JSON object, up to 200,000 bytes.

```json
{"schema":"ghimera.watch-request/1","request_id":"example","record_source":"outlet_fetch","requested_by":"operator","reason":"Read the original notice","urls":["https://example.test/notice"]}
```

A request queues one run under its incumbent `req-<request_id>` watch identity. The collector derives the recipe from the URLs and optional list or feed seeds. Search terms filter discovered links. Fetches use public HTTP(S) on standard ports. Each redirect destination must be in the request's site scope and pass its own host approval, robots rules, and pacing. An operator can pass `--requests-under-decision` to apply a recorded robots override. The caller cannot supply cookies or a robots override.

The daemon records the deadline when acquisition starts and persists it with the run. It reserves distinct item identities against `max_items` before fetching. Repeating the same request ID and JSON returns the original queue acknowledgment. Changing the payload for an existing ID returns `idempotency_conflict`. Use `GET /v1/watch-requests/{request_id}` for current status and collection routes for run receipts. An accepted request delivers to the collector's configured feed destination under its named source.

## Watch media

Enable `[sites.media]` in a `ghimera.watch/2` recipe and provision `--media-admissions` on the daemon to use attachment capture in standing and mission runs. The capabilities endpoint advertises `watch_media` when the admissions path is configured. For example, a site can opt into image and video positions and name a separate attachment origin.

```toml
[sites.media]
capture = true
kinds = ["image", "video"]
hosts = ["media.example.test"]
max_positions = 24
```

Host scope includes the site's existing hosts. Each requested origin also needs its own recorded terms decision. Forum positions belong to the post items. Single-hop broker captures remain scoped to the original fetch.

The collector reads an owner-only `ghimera.media-admissions/1` snapshot per run. It contains `expires_at` and an `entries` array. Each entry contains `source`, `item_id`, `content_sha256`, and a `decision` of `allow`, `withheld_person`, or `withheld_unreadable`. The trusted authority resolves entries from `media_pending` in the run receipt. Once a matching approval is available, the next eligible source read can capture the media. Configure revisits for discovered pages that need an admission after first delivery. A mission can submit a second round for the admitted page. Missing or expired decisions defer acquisition and preserve the source's ordinary content path.

Start the daemon with `--mission-media-admissions` to use a separate snapshot for each private mission. The capability response reports `mission_media_admissions` for this mode and `watch_media` for the standing snapshot. The mission's authority includes a top-level `collection_id` equal to the mission collection's ID and installs the file at `<state>/missions/<collection_id>/media-admissions.json`. A missing, expired, or mismatched mission snapshot defers media while the mission continues ordinary acquisition. Standing runs and watch requests still use `--media-admissions` when configured. Without the mission flag, mission runs continue to use the shared `--media-admissions` file.

## JSON API seeds

See [approved read-only pagination](OPERATIONS.md#configure-an-approved-api-walk)
for published next links, numeric page and offset positions, nested replies
and public research continuations. The application example and
[coverage guide](OPERATIONS.md#inspect-progress) describe the optional
`acquisition` counters on the run coverage route.

An `api` seed in a `ghimera.watch/2` recipe polls a documented HTTPS API in a standing run or an initial mission run. Its endpoint needs a source decision with `robots = "api_terms"`. Configure the endpoint and field mapping in the private recipe. For example, a page of replies can carry its publisher, thread IDs, and links into the ordinary feed record.

```toml
[[sites.seeds]]
kind = "api"
url = "https://records.example.test/replies"

[sites.seeds.api]
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
credential_env = "EXAMPLE_API_KEY"
credential_header = "X-Api-Key"
quota_scope = "example-project"
quota_timezone = "America/Los_Angeles"
daily_units = 200
request_units = 1
reserve_units = 20
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
cursor_error_path = "error.errors[].reason"
cursor_errors = ["invalidPageToken"]

[sites.seeds.records]
path = "data.items"
id = "{id}"
title = "{snippet.title}"
body = "{snippet.text}"
published = "snippet.publishedAt"
url = "https://publisher.example.test/reply/{id}"
author_id = "{snippet.authorId}"
author_scope = "example.test"
post_id = "{id}"
parent_id = "{snippet.parentId}"
root_id = "{snippet.rootId}"
post_kind = "reply"
links_path = "snippet.links"
```

The transport reads an optional credential from its environment and sends it only in the configured header. It disables redirects and transport recording for API requests. Use `credential_prefix = "Bearer "` for an Authorization bearer. Items and refusals use the seed URL for transport provenance. Pagination tokens and unfinished page bodies stay in private state. An explicit raw-body destination can also retain original API responses under the ordinary evidence rules.

Set `parent_record_key` when `id` and `post_id` use different identifiers. For example, a recipe with `id = "message:{rowId}"` can use `parent_record_key = "message:{snippet.parentRowId}"`. The rendered value is the parent row's `id` in the same site and watch. Keep `parent_id` mapped to the provider's post ID. The collector records the row key when all its fields are present, and the feed graph checks the candidate against `parent_id`. A change to the mapped row key advances the record version under the existing item ID.

### Discord public pages

Use `record_source = "discord"` with public HTML `item` or `list` seeds. Put exact HTTPS hosts, the site-specific `terms_decision`, and allowed `discord_public_paths` in the operator recipe. A path includes its slash-separated descendants. Discord-operated pages use the public `/servers/` surface. The site's `stop` rules exclude URLs within that scope, including pinned seeds, mission leads, saved continuations, and redirect targets. Each admitted fetch also checks robots rules. Both modes use a declared collector user agent and require anonymous HTML responses. Authored URLs remain evidence under the regular link rules.

When an approved page exposes individual messages and a stable public identifier, set the site's `item_kind = "channel_message"` and supply an HTML mapping. The capabilities response advertises `discord_public_messages`.

```toml
[sites.discord_messages]
row = ".example-message"
id_attribute = "data-message-id"
body = ".example-message-body"
permalink = ".example-message-permalink"
published = "time[datetime]"
```

The selectors are CSS and each field is read within its message row. Read a stable ID from the row's attribute or an optional child `id_selector`. Use `id_pattern` with a named `id` capture when the attribute includes other data. IDs allow up to 128 ASCII letters, digits, dots, underscores, tildes, or hyphens. The optional permalink reads an `href` within the admitted public paths and subject to the same `stop` rules. A row without a current admitted permalink keeps its previously observed public permalink if it still passes those rules, or uses the fetched page URL. The optional publication selector reads the published `datetime` value. Each occurrence retains its message body and authored links. Use a separate site profile with `item_kind = "channel_summary"` and the ordinary extraction rules for summaries.

When the written authorization covers public reply references, add `reply` and `reply_id_attribute` to the same mapping. `reply` selects one explicitly labeled link inside the message row. The target ID is read from the selected element using `reply_id_attribute` and normalized by the message ID rules. The target `href` must resolve to the same public host, remain in the configured page scope, and pass the robots and `stop` rules. The item retains the message identifiers and the observed public reply URL. A reply change advances the message version independently of its body. The collector preserves the reference without following the reply URL or assigning an author. The capabilities response advertises `discord_public_replies`.

The collector versions each public message independently and keeps a position in a page when the item budget interrupts the traversal. It saves HTTP validators after a complete scan of a directly fetched public page. Discovery listings and summaries also bind their validators to the direct response. Redirect destinations are fetched unconditionally, and HTTP 304 resumes a saved traversal only when the request used a matching validator at the requested URL. A message missing from a later page retains its prior observation.

For messages spread across public pages, use pinned `item` seeds and set `next` inside `[sites.discord_messages]` to a CSS selector for the next page's link. The capabilities response advertises `discord_public_pagination`. A next link must stay inside the admitted public paths and satisfy the site's `stop` and robots rules. Ghimera remembers the next page across runs and on HTTP 304 responses, rotates its pinned starting points, and stops a traversal when a page repeats. Each starting page keeps the cycle history for its current traversal through restarts. The collector clears that history when the traversal ends or restarts from the beginning. `max_pages_per_run` bounds page visits, `max_items_per_run` bounds emitted messages, and mission request and time budgets apply to the entire traversal.

Offline `--replay` also accepts synthetic structured Discord messages. Set `withdrawal_field = "state.deleted"` to exercise confirmed deletion in these fixtures. A withdrawal requires the original row ID, permalink and publication date. Only a boolean `true` emits a withdrawal. The collector stages the event with the same item ID and stops emitting later copies within the same watch.

Seeds that share a provider account use the same quota scope, time zone, and daily unit budget. A seed can leave units in reserve for higher-priority routes. The daemon persists its spend and a configured provider quota refusal until local midnight. Unrelated routes continue. Each site applies its API page and item limits to the run. The saved page resumes after the last committed row. The collector commits the row position with its item version and outbox entry, so a staging failure on a later row leaves earlier revisions settled. An expired cursor discards the cursor, and the next run starts at the seed. Independent HTTP fetch budgets still apply to missions.

## Telegram MTProto

A `ghimera.watch/2` recipe with `record_source = "telegram"` can use a `telegram` seed when the daemon advertises the `telegram` capability. The seed URL is the HTTPS policy origin for the configured MTProto session, and the site's terms decision uses `api_terms`. The recipe's `telegram.binding` selects an installed private worker binding. Use `telegram.channels` for the approved public usernames and `telegram.canonical_origin` for the post links. Session paths and application credentials come from the worker's private configuration.

`telegram.duration_seconds` bounds the poll and `telegram.rpc_per_run` limits its provider operations. Every permitted operation also uses the mission's shared request budget. Ghimera stages accepted messages and commits numeric channel checkpoints with their item versions. Items preserve the post URL, channel, forwarded-message identity, reply references, and engagement. Link evidence includes URLs in the message text, inline link entities, and the preview URL in a public post. Local runs and missions carry message media references. A standing deployment can use the existing audio writer with `telegram.audio = true` and a matching worker storage and terms binding.

For standing handoff, keep the incumbent's Telethon session and peer database with their authorized account. Stop the writer and use its `ghimera.external-collector-state/1` snapshot with the dedicated native watch.

```sh
ghimera-native import-telegram-state --dry-run telegram.toml incumbent.state.json
ghimera-native import-telegram-state --state ./state telegram.toml incumbent.state.json
```

Import carries forward channel progress, item versions, and that UTC day's delivery count. Set the native daemon's `--daily-cap` to the intended standing allowance. The native service uses a separate progress scope for each mission.

For rollback, settle the standing outbox with `retry_delivery`, stop the native daemon, and export using the original import snapshot. The result carries channel positions, acknowledged item versions, and the current UTC delivery count. An item awaiting audio retains its previous channel position. The exporter checks the full delivery count against the version history, so any delivery from a build without the ledger requires reconciliation before rollback.

```sh
ghimera-native export-telegram-state --state ./state --out rollback.state.json \
  telegram.toml incumbent.state.json
```

Install the private export as the incumbent writer's state file while that writer is stopped. The Telethon session and peer cache stay with the same authorized account.

## Bluesky Jetstream

A `ghimera.watch/2` recipe with `record_source = "bluesky"` can use a `jetstream` seed. Set `jetstream_shards = true` at the recipe root to put several shards under one schedule. Each `[[sites]]` entry names a stable shard ID and has one Jetstream seed with its own `daily_cap`. The daemon runs at most `--workers` sites at a time and shares host pacing across them. The capabilities endpoint advertises `jetstream` and `jetstream_shards` when the running build can open WebSockets. Missions use the same shard definitions and have separate output queues under the mission's shared budgets.

Keep the subscription URL, AppView profile endpoint, canonical post origin, selectors, and terms decisions in an operator-installed recipe. Set the seed's `url` to the HTTPS form of the subscription endpoint. Ghimera checks that endpoint with a paced HTTPS request, then upgrades over WSS. Both endpoint hosts belong in `sites.hosts`. The site's `terms_decision` covers the stream and `jetstream.profile_terms_decision` covers the profile endpoint. Both decisions use `api_terms`.

When `jetstream_shared_preflight` is advertised, shards in the same run can reuse a successful HTTPS check for the same endpoint URL and terms decision. Each shard still checks source admission and opens its own paced WSS connection through the public-address guard. Failed checks remain eligible for retry. Every new run checks its endpoints again.

`jetstream.actors` accepts DIDs and handles. Resolved DIDs narrow the upstream subscription, and Ghimera checks the author DID or handle again after profile lookup. `languages` compares the primary subtag of the first declared language. `keywords` matches literal substrings using Unicode full case folding. `body_patterns` matches a regular expression against the post text. When more than one selector is set, the post must match each selector type. A post subscription without selectors requires `allow_unfiltered = true`. Ghimera checks the post selectors before looking up the author.

Use `require_reported_place` to carry forward a place requirement from an incumbent configuration. Jetstream posts lack a reliable place observation, so the cursor continues through that stream while the selector excludes the posts.

The first run starts at `lookback_seconds` before the current time. Each connection reads up to `events_per_run` newly encountered events within `duration_seconds`, and closes after `idle_seconds` without a message. The defaults are 300, 1,000, 20 and 5 respectively. The site's `max_items_per_run` limits deliveries, and the watch's response limit also bounds message size up to 256 KiB. The stream connection and each HTTP lookup count against a mission's request budget.

The SQLite cursor advances with each staged record and across intentionally filtered events. A restart resumes with a one-microsecond overlap and recognizes events already handled at the same timestamp. A provider error during profile lookup leaves the affected event eligible for retry. A provider response identifying a missing or deactivated profile lets the shard continue. Records keep the post's AT URI, canonical URL, author DID, reply and quote references, and authored links from facets, external cards, and post text. The collector uses the existing Bluesky delivery binding.

Malformed JSON, missing or invalid event timestamps, and invalid identities on admitted post frames count toward `events_per_run` and appear as `jetstream_malformed_events` in the site receipt. The shard can still collect later frames. A malformed post with a valid timestamp advances the cursor and records that frame's digest for restart. A frame with no usable timestamp leaves the cursor at its last valid position. Malformed frames carry no output item or stored original.

### Standing shard handoff

Set `jetstream.daily_cap` to the incumbent shard's allowance. Each standing shard has its own outbox, UTC delivery counter, cursor, and version history. Configure its selectors and canonical post origin to match the incumbent before importing. In a grouped watch, pass `--shard SITE_ID` to the offline commands and use the snapshot for that shard. Use one stable ID per shard throughout the migration.

Stop the incumbent shard and copy its `ghimera.external-collector-state/1` writer file. Keep that snapshot for rollback. The commands below validate it without opening native storage and then import it into a fresh native watch with the native daemon stopped.

```sh
ghimera-native import-bluesky-state --dry-run shard.toml incumbent.state.json
ghimera-native import-bluesky-state --state ./state shard.toml incumbent.state.json
```

Import installs the microsecond cursor, post versions, and the UTC count for the snapshot day in one transaction. Repeating the same import leaves the count intact. An unchanged overlapping observation retains its version. Each genuine edit uses the same post ID and the next version. At the cap, the standing shard yields before making source requests.

For rollback, settle that watch's pending deliveries and stop native acquisition before exporting. The export requires the original snapshot and writes a fresh incumbent state file. It preserves current UTC spend and only advances item versions with acknowledged deliveries. Install the exported file at the incumbent's state path while its writer is stopped.

```sh
ghimera-native export-bluesky-state --state ./state --out rollback.state.json \
  shard.toml incumbent.state.json
```

## YouTube channel feeds

For `record_source = "youtube"`, a `youtube_atom` seed in a `ghimera.watch/2` recipe collects the channel's public video feed in either mode. Keep feed URLs, canonical origin, and channel IDs in the operator's private recipe. Use one site per channel for per-channel item budgets and run reporting. Pacing is shared per host. The example uses a fictional origin.

```toml
[[sites]]
site_id = "channel-demo"
hosts = ["video.example.test"]
max_items_per_run = 20

[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/feeds/videos.xml?channel_id=channel-demo"

[sites.seeds.youtube_atom]
channel_id = "channel-demo"
canonical_origin = "https://video.example.test"
```

The feed endpoint uses the configured source decision and pacing. The collector records the platform video ID, channel and author, source URL, description links, and media reference for the downstream audio family. A saved page survives restart and an item cap. Once all rows from a direct response have been handled, the next poll can send that response's HTTP validators to the configured feed URL. Completed redirects and legacy checkpoints without a URL binding require an unconditional read on the next poll. A change to the view counter alone leaves the item version unchanged.

### Comment and reply visits

When the capabilities response reports `youtube_comment_visits`, add a `comments` block to a channel's Atom seed. Add the API host to `sites.hosts` and use its separate `api_terms` decision. Keep channel IDs, API endpoints, and quota scope in the private recipe. Shared provider accounts use the same quota scope as their other API seeds. Header credentials come from the environment.

```toml
[sites.seeds.youtube_atom.comments]
threads_url = "https://api.example.test/commentThreads"
replies_url = "https://api.example.test/comments"
terms_decision = "example.youtube-api"
offsets_seconds = [3600, 21600, 86400]
pages_per_visit = 5
reply_pages_per_visit = 5
videos_per_run = 10
backfill_seconds = 172800
items_per_run = 500
priority = false

[sites.seeds.youtube_atom.comments.api]
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
cursor_error_path = "error.errors[].reason"
cursor_errors = ["invalidPageToken"]
credential_env = "EXAMPLE_VIDEO_API_KEY"
credential_header = "X-Goog-Api-Key"
quota_scope = "example-video-project"
quota_timezone = "America/Los_Angeles"
daily_units = 10000
reserve_units = 1500
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
```

A standing collector schedules visits from publication or discovery, consolidates elapsed offsets into one catch-up visit, and keeps future offsets. A mission schedules one immediate visit and can continue a capped page in another recipe round. Each comment keeps its platform ID, comment URL, authored links, and author. A top-level comment's parent is the video. A reply's parent is its top-level comment and its root is the video. If a thread provides only some replies inline, the collector follows the reply endpoint within the configured page budget. SQLite retains pending pages and quota holds across restarts.

On daemons advertising `youtube_priority_comment_visits`, set `priority = true` for the channels that should poll first. The scheduler runs due priority visits before other channels and visits the oldest due videos first within each group. Priority channels default to 20 thread pages and 20 reply pages per visit. Other channels default to five of each. Explicit page limits take precedence.

Standing delivery uses `--daily-cap` for video items and `--youtube-comment-daily-cap` for comment items. The comment cap defaults to 50,000 items per UTC day. When the comment allowance is used or already committed to pending deliveries, comment visits keep their checkpoints and video delivery continues. The remaining comment allowance becomes available after the UTC reset. Missions continue to use their private output and existing collection budgets. Both types of items keep `record_source = "youtube"` and use the same feed binding.

### Video and channel enrichment

When the daemon advertises `youtube_video_enrichment`, a channel's Atom seed can use the documented video and channel APIs. List both API hosts in `sites.hosts` and record an `api_terms` decision for them. Use the same quota scope for enrichment and comments if they share a provider account.

```toml
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://api.example.test/videos"
channels_url = "https://api.example.test/channels"
terms_decision = "example.youtube-api"
channel_cache_seconds = 86400
batches_per_run = 4

[sites.seeds.youtube_atom.enrichment.api]
credential_env = "EXAMPLE_VIDEO_API_KEY"
credential_header = "X-Goog-Api-Key"
quota_scope = "example-video-project"
quota_timezone = "America/Los_Angeles"
daily_units = 10000
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
```

The collector batches up to 50 video IDs per channel request. It fills a shared channel cache in batches of up to 50 compatible channels. A successful video lookup adds declared language, engagement, visible subscriber reach, stated channel country, published recording coordinates, and video duration and audio status when available. Hidden subscriber counts are withheld. Live and upcoming broadcasts carry `has_audio = false` for the downstream audio family.

When enrichment is unavailable, the collector delivers the Atom item and queues its video ID in SQLite. A later eligible run can enrich that item even after it has aged out of the feed. The enriched item keeps the platform and media IDs and increments the item version. Later Atom reads preserve the richer observation while changed feed metadata can queue a new lookup. Pending IDs and the channel cache stay in private collector state. Source cutover still requires importing the incumbent writer's state and verifying live parity.

### Importing a stopped YouTube writer

Use `import-youtube-state` on an offline copy of the incumbent writer's video state, quota ledger, and comment state when available. Keep the files private. Use the pinned standing recipe with the matching channels, canonical origin, and shared Pacific quota account. The writer name must match the original ledger owner so that two imports of the same ledger do not spend its units twice.

```sh
ghimera-native import-youtube-state --writer youtube-rss --dry-run \
  youtube.toml video.state.json youtube.quota.json comment.state.json
ghimera-native import-youtube-state --writer youtube-rss --state /path/to/native-state \
  youtube.toml video.state.json youtube.quota.json comment.state.json
```

The preview validates the files and reports imported counts without opening SQLite. The apply command takes the native writer lease and commits in one transaction. It imports saved video and comment versions, pending video IDs, scheduled comment visits, cached channel profiles, quota charges, and quota holds. Matching incumbent observations keep their versions. A changed observation advances the same platform ID. The command replays an identical snapshot and refuses a different snapshot for the same watch ID or a watch with native acquisitions. Use a fresh native watch state for a cutover rehearsal from another snapshot.

The receipt reports the incumbent's video and comment rows delivered that UTC day. Those counts are carried into their respective delivery limits, and API quota carryover takes effect immediately. The legacy comment cursor only contains version history it still retains for scheduled videos.

### Handing a native watch back to the incumbent

Finish any partially read Atom page or in-flight comment visit and settle the outbox before stopping the native writer. `retry_delivery` can settle the outbox without collecting new items. Use the original import snapshots and the pinned recipe again when exporting.

```sh
ghimera-native export-youtube-state --writer youtube-rss --state /path/to/native-state \
  --out /path/to/new-rollback-directory youtube.toml video.state.json youtube.quota.json comment.state.json
```

The command takes the native writer lease and writes a new owner-only directory with the incumbent's state and quota filenames. The receipt contains a SHA-256 digest for each file. The export includes acknowledged versions, feed windows, unfinished enrichment, remaining comment visits, cached channel profiles, combined API usage, quota holds, and the separate UTC delivery counts. The incumbent can use the emitted files as its state directory after the receipt and cutover are verified.

The exporter refuses to hand back items whose delivery it cannot verify, unsettled batches, and partially consumed pages or visits. Keep the original native database for retry or reconciliation. State from builds that did not record delivery acknowledgments can require reconciliation against the stored batches before it is eligible for export.
