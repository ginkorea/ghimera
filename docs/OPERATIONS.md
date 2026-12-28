# Operating the native collector

Use the [profile guide](PROFILES.md) for deployment prerequisites and separate
trigger approvals. All examples here use synthetic sources. Run commands from
the repository root with the Release build on PATH.

## Check an import without disturbing a live watch

Use the [artifact guide](ARTIFACTS.md) to review source, storage, recipient
and research permissions. A separate watch ID isolates historical state.
Enable `--parallel-standing` for eligible scheduled single-site HTTP watches
during private backfills. A busy host retains its own pacing constraint.
Use bounded transfers and allow room in the global and per-source limits.
A manual `run_now` may wait behind a running mission. Inspect scheduled,
queued, start and finish times separately.

Run `python scripts/benchmark_artifacts.py gate-work/build/ghimera-native --interrupt`
on a synthetic deployment to compare a stopped import with an uninterrupted
one and check both host arrangements. Use a private `TMPDIR` on the intended
storage class when measuring disk cost.

## Discover a site from one page

Use `try --discover NAME URL` to create a validated catalog with the
`monitor` profile disabled. The command uses the native standing reader
for one HTML landing page. It checks published links and robots.txt
declarations without fetching the proposed feeds or sitemaps. It never
installs a configuration, submits a job or grants access.

This example runs entirely against local fixtures.

```sh
work=$(mktemp -d)
root=https://harbour.example.test
printf '%s\n' '<link rel="alternate" type="application/rss+xml" href="/news.xml"><a href="/quay">Quay</a>' > "$work/home.html"
printf '%s\n' 'User-agent: *' 'Allow: /' "Sitemap: $root/map.xml" > "$work/robots.txt"
ghimera-native try --discover harbour "$root/" \
  --page "$root/=$work/home.html" --page "$root/robots.txt=$work/robots.txt" > "$work/draft.json"
ghimera-native profiles check "$work/draft.json"
```

For a live trial, replace the `--page` arguments with the deployment's
`--decisions FILE` arguments. The record source defaults to `web_news`.
Use `--record-source SOURCE` to match the intended collection decision.
A live trial requires an applicable decision. For an offline trial, supply
`--page` or `--replay DIR` and optionally the same decisions to reproduce
that deployment's policy.

**Rude mode is the standing default under a recorded owner decision.**
An explicit `obey` or `refuse` still takes precedence. Offline trials
without decision files use the existing local fixture policy. The draft
contains no override or credentials. Every subsequent run applies its
own decisions, request limits, pacing, access checks and approvals.

The proposal treats a page marked `og:type=article` as an item. Otherwise,
an eligible same-origin link to another page suggests a listing. Review
this heuristic and the follow pattern before activation. Discovery reads
HTML, HTTP Link and robots declarations from the same origin. Each draft
contains up to 64 feeds and 64 sitemaps. For larger sets review the next
window with `--window 2`, then 3 and so on. Overflowing sets are sorted
by address. Replay the same snapshot across windows to prevent drift.
Merge chosen seeds into a reviewed catalog and enable deep discovery for
bounded rotation. The draft respects the HTML base URL. The landing
page must return HTML directly on a standard port and fit under 4 MiB.
The command excludes user information, query strings and fragments from
seed choices. A query-bearing article link can indicate a listing without
copying its query into the draft.

To test the proposed readers, use `try "$work/draft.json" --profile monitor
--json` with saved responses for the declared sources and resulting pages.
Saved previews accept `--pages N` (1–200, default 3) and `--items N`
(1–50, default 3). Both remain bounded by the recipe. Review the returned
articles, refusals and omissions before enabling the profile through the
normal catalog review process.

## Follow older links without losing new articles

The [disabled example](../examples/deep-harbour.toml) shares one site
across all three modes. Use this offline trial to check the archive link.
Expect one item titled `Old pier` with version 1 and no refusals.

```sh
work=$(mktemp -d)
root=https://port.example.test
printf '%s\n' 'User-agent: *' 'Allow: /' > "$work/robots.txt"
printf '%s\n' '<a href="/archive?page=2">Older</a>' > "$work/home.html"
printf '%s\n' '<a href="/story/old">Pier 4</a>' > "$work/archive.html"
printf '%s\n' '<article><h1>Old pier</h1><p>The harbour opened Pier 4 to passengers on Tuesday morning.</p></article>' > "$work/story.html"
printf '%s\n' '<rss version="2.0"><channel><title>Port</title></channel></rss>' > "$work/news.xml"
printf '%s\n' '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"/>' > "$work/map.xml"
ghimera-native try examples/deep-harbour.toml --profile monitor --json --pages 4 \
  --page "$root/robots.txt=$work/robots.txt" --page "$root/=$work/home.html" \
  --page "$root/news.xml=$work/news.xml" --page "$root/map.xml=$work/map.xml" \
  --page "$root/archive?page=2=$work/archive.html" --page "$root/story/old=$work/story.html"
```

Set `discovery_depth` to 1–12 to opt in on an ordinary page site with
`list`, `feed`, `sitemap` or `item` seeds. Leave it unset for legacy
navigation. Publisher-specific collection and `backfill_pages_per_run`
use their own traversal. The compiler rejects mixing those with this option.
Use `follow` for articles and `stop` for exclusions. The collector follows
observed same-origin navigation such as sections, archives, categories,
calendar links, numbered pages and published next links. A URL that looks
like an archive may be a poor fit for an article route. Check the preview.

HTML links and HTTP Link fields can identify articles and language
alternatives. A canonical claim alone cannot suppress a distinct edition
in this mode. Only approved feeds and maps become roots. The query grammar
allows unique numeric `page`, `offset`, `p` and `start` values of up to ten
digits, and `cursor`, `after` or `before` with unreserved ASCII values.
The whole query is limited to 512 bytes. Keep secret-bearing cursors out
of these routes. Even public opaque values belong in protected evidence
and state. Coverage uses address digests.

`max_pages_per_run` bounds discovery work separately from
`max_items_per_run`. A mixed watch splits page slots with the sitemap
reader. With a single slot the two alternate. The landing page, other
approved roots and queued continuations rotate. Discovery saves up to
512 pending navigation pages, with their parent digest and path history.
The article queue keeps its first originating response until settlement.
A changed spec starts a new navigation walk. Repeated addresses, repeated
ancestor bytes and excessive depth terminate branches. Review
`depth_limit` and `frontier_limit` before changing budgets.

For an adaptive page schedule, configure `adaptive_revisit` with
`min_seconds` and `max_seconds` between 1 and 31,536,000. Defaults inside
the table are 300 and 86,400. Omit `revisit_after_seconds`. If the ability
list is explicit include `revisit`. New or changed pages start at the
minimum. Successful stable observations increase the interval toward
the maximum. A failed read cannot postpone a due check as if it succeeded.
This policy cannot wake a sleeping watch. The poll schedule, pacing,
server retry instructions and item budget can add delay. A fixed schedule
can suit short-lived edits. Compare observed costs and lag before switching.

Missions keep private progress and limits. Research uses its own depth,
score, link, content and stopping policies. Its site depth also bounds
acquisition. Confirm the research recipe authorizes the feed formats, MIME
types and sufficient link fan-out. No discovery result confers approval.

## Collect a dynamic listing or public API

Start with a feed, public structured endpoint or static listing if it covers
the required records. Check both identities and edits against a saved sample.
A nonempty response tells you only that some material was available. Use
complementary seeds when each contributes different material.

[application.toml](../examples/application.toml) shares a list and a feed
across three disabled profiles. The browser must be enabled separately.
Use a sealed `devtools` policy under `--browser`, exact hosts and an
independent public-site decision that honors robots. This browser contract
retains its existing access restrictions. It leaves the standing default
and recorded exceptions for other routes unchanged. Research also needs
its own browser policy, approved feed types and extraction profile.

```sh
ghimera-native profiles check examples/application.toml
ghimera-native profiles check examples/public-pages.toml
ghimera-native try examples/application.toml --profile monitor --json \
  --replay "$fixture" --browser "$policy" --items 32 --pages 2
```

A replay directory contains `index.jsonl` and `bodies/`. To generate the
synthetic application and run the entire preview, delivery and restart
check locally, set `CHIMERA_TEST_BROWSER` to an installed Chromium
executable and run the following command with bubblewrap installed.

```sh
python native/tests/control_application.py gate-work/build/ghimera-native
```

### Choose the browser action

Use one list seed. Other seeds on this site may be feeds. The configured
action applies only at the list address. Direct articles, feed responses
and other listing addresses do not inherit it. A `complete` selector
asserts that the original HTML is sufficient when the marker matches.
Choose a marker specific to a complete inventory. Omit it to always
traverse the listing. When a structured endpoint supplies everything,
use the API profile alone and omit the browser dependency.

| Dynamic setting | Meaning |
| --- | --- |
| `action = "load_more"` and `control` | Activate one visible button outside a form. A disabled button after settlement signals exhaustion. A missing or unsafe button leaves a gap. |
| `action = "scroll"` | Advance 85% of a document viewport, or specify `container` for an inner scroll area. |
| `rows` | CSS selector for anchors or rows containing a primary anchor. Defaults to `a[href]`. Keep `follow` and `stop` specific to the desired targets. |
| `frame` and `shadow` | Select one accessible inline `srcdoc` frame and one open shadow host. Their links go through normal admission. Network-loaded frame documents and closed roots are outside this contract. |
| `wait_ms` and `settle_ms` | Bound each wait and set the quiet period after changes. Settle must fit within the wait. A busy control can time out. |
| `max_actions`, `max_idle` and `max_rows` | Cap attempted actions, consecutive actions yielding no new link versions and retained versions. Defaults are 10, 2 and 1,000. Browser byte, resource and time limits still apply. |

A row version uses the resolved target and visible link text. The trace also
holds row HTML, context, action order and observation times. Rendered links
are projected into the listing for the shared reader. Original response
bytes and the projected observation have separate hashes. Article versions
use the article's own evidence. The engine can observe a label change
without treating it as a new article. Choose revisit settings for edits
that leave listing labels untouched.

### Configure an approved API walk

[public-pages.toml](../examples/public-pages.toml) maps records from
`results`, collects nested `replies` with the same mapping, and preserves
parent IDs. Set `max_children` for a per-response expansion cap. The
`cursor_path` names the **published next position**. The collector never
guesses a next page from a page length.

| `pagination` | Value at `cursor_path` |
| --- | --- |
| `cursor` | Opaque string, the existing default |
| `page` | Positive integer |
| `offset` | Nonnegative integer |
| `next` | Relative or absolute link at the configured HTTPS endpoint with the same fixed query and one appended `cursor_parameter` |

Keep the continuation parameter out of the seed URL. A missing, null
or empty string continuation ends a walk. An empty result set with a
valid continuation can be followed. Published URL parameters and public
tokens accept unreserved URL characters only. Treat `public_cursor = true`
as an explicit assertion that positions may appear in research evidence.
Leave this off for private tokens. Direct research rejects private pagination,
credentialed or metered API mappings and redirects from a public cursor
endpoint. Use an independently approved bounded or standing collector
for dedicated acquisition. It requires the API terms decision. Its
checkpoint can resume a saved page without another request. HTTP 410 or
a configured cursor expiry resets to the approved seed on a later poll.

Set `max_stale_pages` to stop successive empty or repeated result sets.
The comparison uses up to 100 recent page signatures within the current
walk. Unchanged results from an earlier poll can lead to a changed record
farther down the next walk. Size API pages to fit extraction, child,
item and journal limits. A research page that cannot fit its public
record set is refused. Research also applies independent depth, scoring,
link and round limits. Ensure `scoring.max_links` and `max_links_per_page`
both cover the intended fan-out.

### Inspect progress

Use the [coverage endpoints](#inspect-acquisition-coverage) and the
saved preview. `route_static` identifies marker-based completion and
`route_chromium` identifies rendered acquisition. Inspect
`dynamic_exhausted` separately from `dynamic_no_progress`,
`dynamic_missing_control`, `dynamic_busy`, `dynamic_action_limit` and
`dynamic_row_limit`. Only the first records a positive end signal.
An observed end signal cannot establish total site size.

Watch and mission reports expose applicable counts under
`acquisition.<site>`, including browser actions, retained versions, API
pages and pending rows. Inspect `api_cursor_reset`, `api_cursor_exhausted`,
`api_no_progress` and `api_page_unreadable` before resuming. A research
`scoring_limit` identifies a link omitted before ranking. A
`record_link_limit` identifies a structured document with omitted links.
A sealed answer can leave eligible material unexplored.

The private watch database contains dynamic checkpoints and original
and rendered evidence. Keep it with the rest of the deployment backup.
Protect it like the source content. A browser restart charges replay
against the action ceiling. A changed original at a pinned checkpoint
is refused. A later poll can report `dynamic_source_changed`.
`dynamic_replay_changed` records a different initial rendered state.
Use a new approved run for additional budget. Avoid deleting progress
rows to force a retry.

## Check a layout repair offline

Inspect `missing_body`, other `missing_*` fields, `empty_body` and
`repeated_body` in coverage. Repeated text can be genuine. Use saved
originals and independent expected excerpts to test the proposed change.

```sh
ghimera-native profiles repair examples/readers.toml news examples/layout-samples.json
ghimera-native profiles repair examples/readers.toml news examples/layout-samples.json --selector aside
```

The [sample set](../examples/layout-samples.json) contains one good page
and two failed ones. Supply 2–32 local HTML samples in a JSON array up
to 8 MiB. Use a site `url`, retained `html`, `role` of `good` or `failed`,
expected `contains` and optional `excludes` and `content_type`. Protect
the file as original content. Verify each reported `source_sha256` against
the retained bytes. The command evaluates body selectors offline, reports
sample outcomes and affected revisions, and changes no configuration.
The first command recovers two pages. The second changes a good extraction
and withholds the patch.

Merge only the proposed `body` list into the site's `extraction` table
after checking `before_revision`. Keep other extraction settings. Use
[preview and activation](#activate-or-roll-back), including any renewed
approvals. Compare the activated revision to the preview. For missing
items, approve a private bounded run containing just the affected item
URLs and corrected settings. Check original hashes, identities and
delivery receipts before repeating a run. An independent fetch can see
new bytes. Keep that observation separate from the retained sample.
Use the same job for retries and reconcile uncertain delivery first.
Rollback uses a separately reviewed snapshot and preserves collected records.

## Inspect acquisition coverage

The [harbour catalog](../examples/harbour.toml) has one site and three
disabled profiles. The following commands run entirely on local files.
They do not install the catalog or start a service.

```sh
work=$(mktemp -d)
root=https://harbour.example.test
ghimera-native profiles check examples/harbour.toml
cat > "$work/home.html" <<'HTML'
<html><head><title>Harbour</title>
<link rel="alternate" type="application/rss+xml" href="/news.xml">
<link rel="alternate" type="application/atom+xml" href="/updates.xml">
<link rel="alternate" type="application/feed+json" href="/news.json">
</head><body><a href="/quay">Quay</a></body></html>
HTML
printf 'User-agent: *\nAllow: /\nSitemap: %s/map.xml\n' "$root" > "$work/robots.txt"
cat > "$work/news.xml" <<XML
<rss version="2.0"><channel><title>Port</title>
<item><link>$root/bridge</link></item>
<item><link>$root/quay</link></item></channel></rss>
XML
cat > "$work/updates.xml" <<XML
<feed xmlns="http://www.w3.org/2005/Atom"><entry><link href="$root/rail"/></entry></feed>
XML
cat > "$work/news.json" <<'JSON'
{"version":"https://jsonfeed.org/version/1.1","title":"Ferries","items":[{"id":"1","url":"/ferry"}]}
JSON
cat > "$work/map.xml" <<XML
<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>$root/dock</loc></url></urlset>
XML
set -- --page "$root/=$work/home.html"
for name in robots.txt news.xml updates.xml news.json map.xml; do
  set -- "$@" --page "$root/$name=$work/$name"
done
for name in quay bridge rail ferry dock; do
  printf '<title>Port %s</title><article>The %s opens tomorrow morning after a year of work.</article>' \
    "$name" "$name" > "$work/$name.html"
  set -- "$@" --page "$root/$name=$work/$name.html"
done
ghimera-native try examples/harbour.toml --profile monitor --json --pages 8 --items 5 "$@" > "$work/preview.json"
```

Expect five distinct items. The quay row in `coverage.candidates` has two
parents. To locate it, compute `printf %s "$root/quay" | sha256sum` and
match the digest against `candidate_sha256`. The report uses the exact
address after removing its fragment. Never forward the entire preview
as a redacted report. Its sibling fields contain source content and URLs.

For service runs, use the existing authenticated API client. Substitute
the collection and run identifiers from the service. The research run
identifier belongs to the research service.

```sh
ghimera-native profiles api "$socket" "/v1/collections/$collection/runs/$run/coverage"
ghimera-native profiles api "$socket" "/runs/$research_run/coverage"
```

Both GET routes return `ghimera.coverage/1`. They do not contact sources.
A saved checkpoint can provide interim collection results. A research
report requires a sealed archive for document inspection. An older receipt
without coverage or a run with no saved results returns `observed=false`.
No eligible inventory size is inferred from these reports.

| Field | How to use it |
| --- | --- |
| `routes` | Count extracted candidates linked by each observed parent reader. `only_observed_route` excludes overlap. Research can also retain navigation documents. |
| `frontiers` | Per site digest, inspect remaining listing work, oldest queued continuation in seconds and navigation checkpoint sequence. A receipt describes the proposed checkpoint. Confirm commitment in run state. The sitemap and item queues are separate. |
| `adaptive_due`, `revisit_in_seconds` | Inspect the last schedule decision on a known item. Due work can still encounter limits. |
| `stages`, `outcomes` | Count observed addresses. Stage totals can overlap. Each displayed candidate has one outcome. Review its reasons even after a successful retry. |
| `parents` | Connect an address to the digest of a listing, feed or sitemap. A published address with no acquisition decision remains a proposal. |
| `records` | Match identity digest, version and source digest. Research verifies retained bytes. A collection record with `batch_sha256` matched a verified batch readback. Absence of proof is inconclusive. |
| `delivery` | Check pending work and batch digests when present. Research queue admission establishes handoff only. Use delivery receipts for final destination status. |
| `stop`, `collection_stop` | Distinguish the research objective's stopping reason from the acquisition stop. Check approved limits and minimum link score before diagnosing missing pages. |
| `truncated` | Inspect the original, access-controlled run records for further detail. Reports retain up to 256 address rows, 24 parents, eight versions and eight reasons per address. |

Treat address hashes as sensitive correlation data. They remove raw
addresses from the report but can be matched against known inputs.
Never use these diagnostics to authorize a fetch or replay an uncertain
delivery. See [trace and reconcile](#trace-and-reconcile).

## Create a site and inspect the output

Run `ghimera-native profiles init` for prompts. The equivalent noninteractive
example writes a catalog to a scratch directory. It starts no jobs.

```sh
work=$(mktemp -d)
ghimera-native profiles init harbour https://port.example.test/start item web_news > "$work/catalog.json"
ghimera-native profiles check "$work/catalog.json"
printf '%s\n' '<article><h1>Harbour</h1><p>Pier 4 reopened.</p><a href="/report">Report</a></article>' > "$work/page.html"
ghimera-native try "$work/catalog.json" --profile monitor --json \
  --page "https://port.example.test/start=$work/page.html"
```

For a listing, feed or sitemap change the reader argument, review the generated
follow pattern and supply additional responses with repeated `--page` arguments
or a saved `--replay` directory. The JSON view includes item text, identities,
comment relationships, available picture counts, HTML links and refusal codes.
It strips query strings and fragments from displayed addresses. Treat local
content previews as private evidence. The human view includes troubleshooting
hints. A trial uses temporary state and collection extraction only. It cannot
test a language model, grant access or approve media capture.

[readers.toml](../examples/readers.toml) demonstrates all 17 seed types and three
abilities. Run `ghimera-native profiles check examples/readers.toml` to validate
the whole file offline. Split it by the record sources and service features
you operate before deployment. The synthetic decisions and provider bindings
do not confer access.

- Share extraction defaults with `[templates.NAME.extraction]` and select
  `template = "NAME"` in each site. Site fields replace corresponding template
  fields. Hosts, sessions, credentials, route and navigation remain explicit.
- Use `[defaults]` for upper bounds on `max_items_per_run` and
  `max_pages_per_run`. A site can lower either ceiling. An override in a
  standing or bounded profile can only lower a site's effective values.
- Set `enabled = false` on a site to disable every profile that selects it.
  Set it on a profile to disable only that plan. Disable affected triggers in
  the same change. Disabled definitions still undergo validation.
- Remove unused definitions and their references to retire them. Emptying
  the entire catalog requires `retire_all = true` and empty `[sites]` and
  `[profiles]` tables. Removing the file does not retire a managed service.

## Research coverage

The research service enforces its own source decisions, configured hosts and
ports, response types, per-round limits, worker restrictions and model budgets.
For direct research each host must be exact and belong to one site.
The registry rejects dedicated protocols in the direct seed list. Service
preflight checks the actual recipe. An [approved delegation](DELEGATION.md)
can add evidence from a separately scoped collection template to that run.

| Input | Research contract |
|---|---|
| HTML item and list | Body, title, author and publication selectors. Lists also consider same-site anchors outside the article selector. Follow and pagination select leads from listings. Stop patterns exclude links and direct requests. |
| RSS, Atom, JSON Feed, sitemap | Enable the format and MIME type in `source_feeds` and authorize that type in `research.content_types`. The source record binds the parser policy and bytes. |
| JSON link mapping | Use `kind = "json"` with `links` and authorize `application/json`. Row identities include the relation and JSON pointer. |
| Records and public APIs | Authorize `text/csv` or `application/json`. Mapped rows keep stable keys, source hashes and available parent IDs. Direct APIs must be public and unmetered. Public continuation tokens require explicit approval. Use delegation for metered or credentialed endpoints. |
| Conversations | Use a thread mapping or the built-in conversation dialect. Each response retains post keys and reply references. A separate comments endpoint or restricted origin metadata needs a dedicated collector. |
| PDF and Word | Authorize the MIME types in the service and supply `document_extraction`. A site pin must match its validated policy digest. |
| Comments and pictures | Inline replies retain their parent and source digest. HTML, forum and mapped row media positions are evidence. Image analysis requires independent research visuals permission. Collection blob capture still requires admission. |
| Revisit | Scheduled due times belong to standing watches. Mission rounds and research revalidation use their own budgets, checkpoints and source refresh policy. |
| Dedicated collectors | Research can request a fixed API, Jetstream, bare video feed, Telegram poll or mapped separate discussion through a binding. Index windows, search seeds, ranked charts and alerts remain collection-only. Research keeps its own search policy. |

Use the bounded collector when a source needs explicit API authentication,
cursor accounting, quotas, custom site cookies or site rendering. Research
uses service-level transport and access. A research row cap applies to the
individual response. Research scheduling uses the research budget.

## Activate or roll back

Install a complete candidate as `profiles/catalog.toml` or
`profiles/catalog.json` below the service's `--specs` directory. Keep the
directory private, use a same-filesystem rename and install only one format.
The running API accepts no arbitrary file paths or replacement credentials.
Run the [deployment preflight](PROFILES.md#install-and-run) on the candidate.

```sh
socket=./state/collector.sock
ghimera-native profiles api "$socket" /v1/catalog
ghimera-native profiles api "$socket" /v1/catalog/preview '{}' > "$work/review.json"
jq '{base,revision,changes,profiles,renew_approval,triggers}' "$work/review.json"
```

Review the effective routes, budgets and affected plans. A source or target
revision change invalidates its old trigger approval. Check `renew_approval`,
obtain a separate decision for each affected target and repeat preview after
changing any approval. The review hash binds the base, candidate, deployment,
research policy and trigger bindings. Submit the reviewed pair to activate.

```sh
ghimera-native profiles api "$socket" /v1/catalog/activate \
  "$(jq -c '{base,review}' "$work/review.json")"
ghimera-native profiles api "$socket" /v1/catalog/history
```

Activation revalidates the candidate and rejects stale reviews. It commits the
active revision, private snapshots, history and watch changes together. A queued
or running watch keeps its original revision until settlement. The next run
adopts compatible changes and refreshes discovery after selector changes.
An existing mission retains its original configuration. An observation cannot
inherit a trigger enabled after queueing. Removed or disabled watches stop
scheduling. New and re-enabled watches need an explicit start.

For `backfill_required`, plan an independent watch identity and review its
historical coverage. A `fresh_identity_required` change needs a new profile
name. The service refuses incompatible in-place changes to active watches.
Before first activation a service loads the installed catalog on restart.
After activation it reads the committed snapshot. `GET /v1/catalog` reports
drift if the installed candidate is missing, damaged or different.

To restore a retained revision, preview the saved snapshot against the *current*
deployment and approve the rollback separately. The example uses the previous
base revision. Changed triggers are paused on restore. Verify the required
authorization before resuming one. Rollback leaves collected evidence intact.

```sh
ghimera-native profiles api "$socket" /v1/catalog/preview \
  "$(jq -c '{restore:.base}' "$work/review.json")" > "$work/restore.json"
jq . "$work/restore.json"
ghimera-native profiles api "$socket" /v1/catalog/rollback \
  "$(jq -c '{base,review,restore:.revision}' "$work/restore.json")"
```

## Shared admission and live limits

See [the installation guide](PRODUCTION.md) for the socket-only service and
hardware profiles. To coordinate both pools add this table to a reviewed HTTP
service file with research configured. The table is optional for legacy services.

```toml
[resources]
max_active = 4
max_standing = 2
max_mission = 2
max_research = 2
max_per_source = 3
max_per_profile = 2
max_per_host = 2
reserved_research = 1
reserved_collection = 1
min_free_bytes = 536870912
min_free_inodes = 4096
min_temp_free_bytes = 16777216
min_temp_free_inodes = 1024
max_process_rss_bytes = 268435456
standing_priority_seconds = 5
```

A slot covers a running job including synchronous helper work and handoff.
The controller and research scheduler share one ledger. Workers keep their own
process and request limits. The per-host setting counts overlapping configured
host sets across active jobs. Research reserves its base recipe's host set.
Open discovery counts against every host. Continue to enforce individual
request pacing, delegated service limits, destination quotas and cgroup limits.
Standalone delivery processes and other service instances have separate budgets.

When the other scheduler needs several of the same slots, `scheduler_turn`
can reserve the last free slot on each shared host, source or profile while
current transfers finish. See [the mixed pressure test](RESILIENCE.md#preserve-research-and-watch-progress-at-the-admission-limit).
The [retained byte count](RESILIENCE.md#capacity-and-reclamation) in the
collection HTTP health response includes evidence from forgotten missions.

The optional floors apply to the state volume and service temporary directory
separately. `available_inodes` and `temp_available_inodes` are null on filesystems
with no fixed inode count, such as Btrfs. A failed check returns -1 and defers
work when the corresponding floor is set. `inode_pressure` and
`temporary_inode_pressure` indicate a shortage of file entries. Check `df -i`.
Check `df -h` for `storage_pressure` or `temporary_storage_pressure`.
The optional RSS limit reads the parent service's resident pages from
`/proc/self/statm`. It holds new jobs on `memory_pressure`. Children and active
work can still allocate. Enforce hard limits for the whole service through
systemd and monitor external evidence and delivery volumes separately.

With `--delivery-queue` add `max_delivery_backlog` to the table to defer standing
collection when pending plus in-flight deliveries reach the limit. The default
omits this setting. Native enqueue checks capacity in the transaction and
accepts existing identities. `delivery_backpressure` signals the backlog limit,
`delivery_capacity` the store limit and `delivery_unavailable` a queue read
failure. Reconcile `delivery_exhausted` with destination receipts before retry.
Status can lag by 250 ms. Private missions retain independent destinations.
Native senders sharing a queue and matching `dispatch_concurrency` count
outstanding unexpired leases together. Keep separate processes on consistent
settings. Python senders have their own policies.

Capacity reserved for the opposite pool is unavailable even when idle.
For one shared slot use zero reservations. On contention an eligible waiting
pool gets first opportunity at the next available slot. The preference
expires after two seconds without a fresh wait. Standing priority shifts
the ordering of eligible collection work by up to one hour in either direction.
Positive values favor watches. Queued timestamps and mission deadlines stay
unchanged. Profile grouping uses profile or configuration ID for collection
and recipe digest for research.

The operations report contains a scheduler section when this table is active.
Use the current revision and send the **complete** effective limits object.
The following example uses jq for the administrative edit.

```sh
snapshot=$(ghimera-native profiles api "$socket" /v1/operations)
change=$(printf '%s' "$snapshot" | jq -c '.scheduler | {revision, limits} | .limits.max_active = 3')
ghimera-native profiles api "$socket" /v1/operations/limits "$change"
```

The live endpoint adjusts admission ceilings, reservations, ordering and storage floors.
Optional thresholds must remain present if installed.
Live ceilings cannot exceed the installed configuration. Reserved slots and
disk floors cannot fall below installed minima. Active permits run to completion.
The new values persist before acknowledgment. A stale revision yields
`limits_changed`. Reload and inspect before retrying. Submit the installed
`ceiling` as the new limits to revert. An incompatible saved policy refuses
startup. Restore the compatible service file and review its limits first.
Changing process pool size or enabling new integrations requires restart.

Watch the `alerts` array for queue pressure, storage, recovery holds, failed
missions, drift, worker recovery and pending deliveries. A backlog alert
reports outstanding work even during normal delivery. For sustained stalls
alert externally on repeated samples with increasing queue age, zero progress
or a growing backlog. View `waiting_for` on a queued collection to distinguish
capacity, scheduler turns and worker recovery. Use the scheduler's
`research_wait` for a current research deferral.

The `activity` member of `GET /v1/operations` counts committed standing
and mission runs since the current process started. Check the process
start time before subtracting samples. Each mode reports completed,
failed and cancelled runs, individual extraction failures, the latest
successful completion in Unix milliseconds and the longest queue wait
in milliseconds. Delivery-only runs do not count as new observations.
A completed poll can find unchanged material. Use the recipient's
verified versions to measure new evidence.

For individual collections inspect `GET /v1/operations/ID`. Its `alerts` flag
an active watch more than a minute past its next schedule (`watch_overdue`).
Long runs and an intentional drain can explain a late watch. Look for
`repeated_run_failure` or `repeated_extraction_failure` after two consecutive
affected runs of the same revision. A delivery-only run breaks the sequence.
These indicators never change admission or retry policy.

A collector configured with `--publication FILE` also reports its
[queued and reserved deliveries](COLLECTION-API.md#portable-publication)
at `GET /v1/operations`. Check both the collector and the independently
supervised publisher before moving an installation.

## Allocate work and drain

Example service settings for a small installation with a separate research pool

```toml
[jobs]
max_jobs = 50
max_active_jobs = 2
max_active_collections = 3
max_active_per_source = 2
max_active_per_profile = 1
max_queued = 16
shutdown_grace_seconds = 30
```

The new collection limits are opt-in. They limit simultaneous jobs, independent
of the existing per-site pacing and safe parallelism controls. Source means
record source. Profile falls back to configuration ID. `max_jobs` counts retained
missions. `max_queued` bounds waiting collection runs. In a busy installation
set `jobs.reserved_watch_queue = 1` to keep a waiting slot available to
standing watches. This reservation fits inside `max_queued` and must leave
at least one slot for other work. It defaults to zero. One-time requests
share the unreserved slots with missions. The operations report shows
`queued_watches` and a `reserved_watch_capacity` alert when only reserved
slots remain. Capacity checks skip busy
groups and keep the oldest eligible run first. Due watches remain due if the
queue is full. A manual submission can receive `queue_full`. Investigate
sustained saturation before increasing any limit. Research retains separate
`max_jobs`, `max_active_jobs`, host concurrency and per-stage budgets. Size
the sum of both pools for the machine, including helper processes. For
delegated work [retire each slot separately](RESILIENCE.md#release-a-delegated-mission-slot).
Changing service pool sizes still requires a restart.

```sh
ghimera-native profiles api "$socket" /v1/operations/drain '{}'
ghimera-native profiles api "$socket" /v1/operations
ghimera-native profiles api "$socket" /v1/operations/resume '{}'
```

Drain persists across restart. It stops new admissions, timed scheduling and
trigger dispatch while already queued and running work can finish. Review
active slots, research states, queued counts and delivery reservations before
shutting down. A paused or uncertain operation can require separate attention.

## Trace and reconcile

Use `ghimera-native profiles api SOCKET PATH` for GET. Append a JSON argument
for POST. Inspect research jobs through the authenticated HTTP listener.

| Question | Inspection or remedy |
|---|---|
| Is the process healthy? | `GET /v1/operations` gives active slots, worker state, queue totals, resource counters, limits and catalog drift. CPU and peak RSS refer to the controller process. |
| Why did work wait? | `GET /v1/operations/ID` reports capacity, worker recovery, queue time, checkpoint presence and remaining mission requests and time. |
| Why was nothing collected? | Inspect the latest run's site counters and refusal categories. Check saved responses for changed selectors, type, access denial or empty content before changing a site. Preview and activate the correction. |
| What launched it? | Follow `/v1/profile-runs/JOB` to `/v1/events/EVENT` for the policy, observation digest, item version and originating watch run. |
| What was delivered? | Follow the collection ID to `/v1/collections/ID/runs` and the individual run. Compare batch digests and delivered counts with the original receipt. For research use `/runs/JOB`, the sealed result, source hashes, citations and handoff receipt. |
| How should an interruption be resolved? | Inspect the hold and saved boundary. Use collection `recover` or the research recovery route after reviewing unknown outcomes. Use `retry_delivery` to retry only the outbox. Never resubmit an uncertain mission with a fresh admission key. |

See [collection actions](COLLECTION-API.md) for the state transitions for pause,
resume, cancellation, stop and recovery. Raw receipts and sealed results are
private evidence. The operations summary omits free-form response bodies,
header values, paths, selectors and failure details.

## Maintain history

For research job slots, uncertain deliveries, multi-store verification
and recovery, use the [resilience runbook](RESILIENCE.md). For a standalone
collector see [offline audit, backups and recovery](PRODUCTION.md#offline-audit-and-backup).

Keep the SQLite database and its journal, private profile snapshots, research
directory, delivery spool and evidence stores together. Back up a quiescent
installation. Keep catalog history, trigger ledgers, usage counters, admission
keys and unresolved checkpoints for the lifetime of their recovery and
deduplication obligations. There is no automatic expiry of this state.

```sh
ghimera-native profiles api "$socket" "/v1/operations/$watch/compact" '{"keep":20}'
ghimera-native profiles api "$socket" "/v1/operations/$watch/compact" '{"keep":20,"apply":true}'
```

The default is a dry run. Keep at least one current run. A pass considers up to
25 history rows with a soft 4 MiB input limit. For more, repeat with the
returned `next` in the JSON field `after`. Only completed standing receipts
which shrink are packed. Each receipt is verified before commit and checked
again when fetched. Byte savings describe logical row size. SQLite can reuse
freed space without reducing the database file. A rollback to software predating
packed receipts requires a compatible backup. Catalog rollback needs no file
format change.

### Choose the layout for a new installation

The native collector uses 512-byte pages by default when creating
`watch-state.sqlite3`. This limits write amplification for short admissions.
For installations dedicated to bulk imports, compare the smaller retained
index and higher write volume with `GHIMERA_STATE_PAGE_BYTES=2048`. Allowed
values are 512, 1024, 2048 and 4096. Check `runtime.new_state_page_bytes`
in preflight. A restart or change to this setting never rebuilds an existing
store. Passive checkpointing targets approximately 2 MiB of pages at
every size. SQLite runs in WAL mode with full synchronization. The
2 MiB journal size limit controls reuse after a reset. It cannot cap an
active transaction. At 8 MiB the controller tries a passive checkpoint
and reports `checkpoint_pressure` if it cannot finish. End long readers,
check free space and inspect operations again. Preserve the WAL. See
[offline compaction](RESILIENCE.md#choose-a-compaction-method) for the
separate decision to return unused database pages to the filesystem.

### Bound idle memory after bulk delivery

A service that imports large row groups can retain unused allocator
arenas between jobs. On glibc Linux, try the following systemd drop-in
on a constrained collector with limited concurrency.

```ini
[Service]
Environment=MALLOC_ARENA_MAX=2
Environment=MALLOC_MMAP_THRESHOLD_=131072
```

In three alternating ARM64 trials at 120,000 rows, the median peak
fell from 92,944 to 69,952 KiB. Median elapsed times were 34.54 and
34.52 seconds. The same compressed outbox, 512-byte pages, pinned
original and 30 windows were used throughout. This is an optional
allocator choice. Keep the service memory limit, queue limits and
disk reserves. Check concurrency and request latency on the intended
machine before keeping it. Remove the drop-in and restart to undo it.
No stored encoding or record identity changes.

### Recover a finished acquisition

The first delivery reservation after normal acquisition saves the reader's
counts, coverage and source identity with the reservation. This checkpoint
has no independent commit. Partial spool batches sent while a reader is
still working do not indicate completion. Inspect `acquisition_complete`
in the collection status and `acquisition_checkpoints` in the offline
audit. A restart still checks the pinned scope and delivery decisions.
It can finish delivery from the saved result without fetching a newer
version in the old run. The checkpoint leaves active state in the same
transaction that records the run and attaches its delivery receipts.
Watch files and conditional captures keep their own recovery boundaries.

For `acquisition_checkpoint_invalid`, stop writers and audit the state.
Reconcile published objects and restore the matching verified state before
resuming a watch or recovering a mission. Run the audit again. Preserve
pending runs when updating. Before downgrading to an older controller,
drain or reconcile these runs on the current build so an old reader cannot
issue a second acquisition.

### Reduce standing receipt writes

Set `GHIMERA_RECEIPT_STORAGE=gzip` on the service to pack completed
standing receipts at first commit when that saves space. The default
`plain` retains the original standing layout. Conditional response
captures and delegated missions keep their individually addressable
fields. Ordinary private missions already pack eligible receipts.
Preflight reports the configured standing policy as `receipt_storage`.

The existing run history decoder verifies the original SHA-256 and
expands a packed receipt on read. Both settings preserve existing rows,
action keys, request counts and delivery identities. An offline bundle
audit also checks packed receipts. Reverting the setting changes future
writes only. Continue to use the compaction preview for older plain rows.

### Reduce local queue writes

Set `GHIMERA_OUTBOX_STORAGE=gzip` in the collector environment to compress
new staged delivery arrays of 1 KiB through 2 MiB when doing so saves space.
The setting defaults to `plain`. The native reader accepts a mix of both.
The stored BLOB starts with `ghimera.outbox/1` and a newline, followed by the
64 lowercase hexadecimal characters of the original array's SHA-256 and
one gzip member. The decoder bounds expansion, refuses trailing bytes and
checks the digest before delivering. The destination still receives the
usual gzip JSON Lines and original objects. No recipient changes are needed.

A single compressed private item can carry its original inline up to 256
bytes. A second owner promotes those bytes to one shared copy before
either row is settled. Larger bodies, standing collection and multi-item
batches use the shared digest store. This uses the existing inline and
shared representations. New databases with the default 512-byte pages
use the composite control key directly (`WITHOUT ROWID`). Existing
databases retain their layout. Do not copy keys or rebuild tables by
hand.

Before rolling back to a binary without this codec, turn off the setting.
Drain pending work if possible, stop the collector and publisher, and back
up the complete fenced installation. Check `compressed_outbox_entries` in
the offline audit. If any remain, convert just those private queue entries.

```sh
ghimera-native maintenance bundle unpack-outbox "$root"
ghimera-native maintenance bundle unpack-outbox "$root" "$review_digest" --apply
ghimera-native maintenance bundle audit "$root"
```

For a state-only installation omit `bundle` and give the state directory.
Review available space, entry counts, expanded bytes and the current record
digest. Supply the first command's `review_digest` for the commit. The
command checks all decoded records and reservation fields in an exclusive
transaction and rechecks the installation after commit. After an interruption
audit again and refresh the preview. Zero compressed entries means the queue
has compatible payloads. Check the reader tables below as well. Keep all evidence, receipts and current
permissions through the [rollback procedure](PRODUCTION.md). Never submit a
replacement job to clear an existing reservation.

## Upgrade an existing installation with private delivery

Verify the service account, the actual command and its recorded approval
digests. Keep the prior executable and service file. Use a versioned
installation directory and a reversible service override per writer.
Preflight every existing watch with the same names, source allowlist,
worker binding and private origin policy. Preserve source names in saved
state even when the [reader type](READERS.md) has a more general name.

A receiver that validates a private record schema may still require its
existing shipper. Preserve that contract and its current receipt locations
until an independently approved [migration](PUBLICATION.md) succeeds.
Do not run a second sender on that spool. Keep rejected batches under
their original keys with the refusal and receipt available for review.
An individual rejected batch and a healthy controller can coexist.
Check sender outcomes as well as controller health.

On RC1 also inspect extraction refusals on completed runs. For board
articles, a whitespace-only nickname may cause an entire conversation
to be refused at `author.name`. Preserve the refusal for recovery under
the existing approvals. See the [board extraction finding](MILESTONE-14A.md#board-extraction-finding).
For a recipient refusal at `watch.links`, check for [Unicode whitespace](MILESTONE-14A.md#link-validation-finding)
in the hostname. Do not modify a sealed batch to make it validate.

For a file-based inbox, compare the configured allowlist, recorded terms
and host coverage for on-demand requests. A robots decision alone cannot
supply native terms coverage. If the deployment relies on a Python
interface, install its matching [compatibility distribution](PRODUCTION.md#python-compatibility-distribution)
separately. Compare worker operations before activation. Do not import
neighboring collector grants to make a preflight pass.

Follow [upgrade and rollback](PRODUCTION.md#upgrade-and-roll-back) one
service at a time. Rehearse on an isolated copy. Drain and pause the
matching sender, checkpoint the old writer, verify the quiescent backup
and start a single writer. Verify the executable digest, watch states,
revisions and any resumed job IDs. Use the service's private socket.

```sh
curl -q --noproxy '*' -fsS --unix-socket "$socket" http://localhost/health
ghimera-native profiles api "$socket" /v1/operations
```

Restore the original sender schedule. Match the next receipt, byte count
and digest to a confirmed delivery. Verify restart settings and ownership
before switching another service. On rollback, account for every effect
since the snapshot. Keep the older writer fenced through the checks below.

## Roll back reader state

The native writer upgrades the five owner-post and channel queue tables in
a transaction on first open. It preserves indexes, due times, identifiers
and row data. The old names are read-only views for existing inspection
tools. A previous writer needs its original tables.

1. Stop admission, drain where possible, stop all writers and follow the
   backup and fencing steps for the installation. Record the current
   approvals, outstanding operations and recipient checkpoint. Test on a
   restored copy before changing a deployment.
2. If the target lacks queue compression, run the outbox procedure above
   first. Confirm that the destination can still read already delivered
   evidence. If the older build cannot resolve retired originals, restore
   and verify those originals first or keep the current build.
3. Use the current native binary for the following preview. For a state-only
   installation omit `bundle` and supply the state directory. Check the
   counts and save the new `review_digest`. Apply only if `review.required`
   is true and the review matches the intended installation.

```sh
ghimera-native maintenance bundle reader-rollback "$root"
ghimera-native maintenance bundle reader-rollback "$root" "$review_digest" --apply
ghimera-native maintenance bundle reader-rollback "$root"
```

The last preview must show `review.required` false. A successful change
reports `records_verified` and `applied`. After interruption repeat the
preview. Stop on a conflicting layout or failed verification. Leave the
installation fenced until its recovery checks pass. Make this the final
state conversion before selecting the older executable and configuration.
Opening it with the newer writer upgrades the tables again. Preserve the
current witness, holds, disclosure rules and recipient history across the
handoff. See [production rollback](PRODUCTION.md).

## Reproduce the demonstration

Run `scripts/verify.sh native` after [setup](FINISHING.md). The service suite
uses temporary stores, replay responses and loopback fixtures. The guided
trial, live catalog and operations tests cover onboarding, selector failure,
pinned updates, rollback, compaction and restart. The research service test
changes a watch, launches two independently approved templates, verifies the
RSS, HTML and comment sources, changes an allowance during acquisition,
checks that a stale approval is refused, interrupts a mission and promotes a discovered
source. Registry and trigger tests cover the remaining reader examples,
unapproved actions, duplicate observations and crash adoption.
