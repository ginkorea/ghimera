# Adding a site or reader

## Start with a recipe

For an article site, save the following as `harbour.toml`. The hostname is synthetic.
Check it offline with `gate-work/build/ghimera-native check harbour.toml` after
[building the native collector](FINISHING.md).

```toml
schema = "ghimera.watch/2"
watch_id = "harbour"
title = "Harbour notices"
schedule = "0 * * * *"
record_source = "web_news"

[[sites]]
site_id = "harbour.notices"
hosts = ["harbour.example.test"]
seeds = [{ kind = "list", url = "https://harbour.example.test/news/" }]
follow = ["/story/"]
stop = ["/private/"]
revisit_after_seconds = [3600, 86400]

[sites.extraction]
title = ["h1"]
body = ["article"]
language = "en"
```

The listing supplies article URLs. Exclusions take precedence over matches.
The collector revisits each accepted article at ages of one hour and one day.
Use an `item` seed for a known URL. For a supported feed, use a `feed` seed.
For structured data, see [JSON APIs](COLLECTION-API.md#json-api-seeds).
For [dynamic listings and paginated API records](OPERATIONS.md#collect-a-dynamic-listing-or-public-api),
select one of the two shared routes below.

| Route | Watch | Bounded | Research | Scope |
| --- | --- | --- | --- | --- |
| `list` + `dynamic` | Yes | Yes | Yes | Approved sealed Chromium, one list, optional feed seeds, linked articles |
| `api` + public continuation | Yes | Yes | Yes | Fixed endpoint, read-only GET, declared public parameter and row mapping |
| `api` + private continuation, credentials or quota | Yes | Yes | Dedicated collector required | Preserve API terms, quota and credential isolation |

### Extend traversal

For a new site start with [the application](../examples/application.toml)
or [the notices API](../examples/public-pages.toml). Keep the endpoint,
navigation and mapping in the site. Give the three profiles separate
approvals and budgets. Try the saved preview before activation.

For another published position format, extend the typed API recipe and
`api_page.cpp`. Keep outbound addresses constructed from the approved
seed in `api.cpp`. Use `rows_reader.cpp` for persistent row commits and
`profile_reader.cpp` for reading the same bytes again from a research
journal. Test valid, repeated, altered, empty, expired and truncated
pages. Include parents and the source digest in the assertions.

For another read-only browser action, extend the fixed action set in
`spec.cpp` and the isolated collector in `dynamic.cpp`. Keep configuration
values as data arguments. The sealed transport owns request interception,
resource limits and cleanup. Add a real Chromium fixture which changes
the same nodes without changing their count, then interrupt after the
first saved observation. Verify evidence and delivery using
`native/tests/control_application.py`. A new site using an existing
action needs no changes to the engine.

## Write a watch by collector type

Start with [an article list](../examples/watches/harbour.toml) or
[a journal with separate comments](../examples/watches/journal.toml).
Both use `ghimera.watch/3`. Run the native checks against the files
before installing anything.

```sh
ghimera-native check examples/watches/harbour.toml
ghimera-native check examples/watches/journal.toml
ghimera-native profiles migrate examples/watches/journal.toml
```

`collector` checks that the seeds and mappings select the expected reader.
The reader still has to satisfy its output contract, host decisions, required
features and independent grants. `record_source` is the existing namespace
for records, delivery, ownership and authorization. Leave it unchanged when
converting a recipe. A change of notation alone preserves the effective
digest. The checker reports the canonical basis, normally `ghimera.watch/2`.
[Conversion and rollback](PROFILES.md#migration-and-verification) are optional.

| Collector | What to configure |
|---|---|
| `pages` | A list, item, index, feed, sitemap, search or JSON listing. Map fields in `[sites.pages]`. |
| `forum` | Define thread and post selectors in `[sites.thread]`. |
| `numbered_board`, `bbs_article` | Choose the corresponding `[sites.conversation]` dialect for numbered posts or an article followed by short replies. |
| `rows` | A record file, API, ranked table or event source. For public message rows use `public_paths` and `[sites.message_rows]` with an explicit terms decision. |
| `owner_post` | Capture `owner` and `post` in the link pattern. Choose `section`, `search` or `feed` for discovery. |
| `video_channel` | Map the feed and publisher identifiers in a `video_channel` seed. An `atom_channel` seed selects the existing fixed feed and optional quota-bound API contract. |
| `atproto_stream`, `mtproto_channels` | Use a seed with the same name and the protocol's configuration. Keep credentials and worker settings outside the site file. |
| `artifact` | Supply the approved index, document, dataset or media mapping. See [artifacts](ARTIFACTS.md). |
| `mixed` | Combine different reader families only where the existing inputs and output policy allow it. |

For example, [Naver News](../examples/watches/owner-post.toml) uses the
`owner_post` collector with the established `news` layout. The spelling
`naver` in `record_source` preserves existing approvals and downstream
identities. The example uses synthetic URLs. A new site with the same
address pattern and different HTML can use the [journal recipe](../examples/watches/journal.toml).
Leave `kind` out of `[sites.owner_post]`, set the selectors, hosts, link
pattern and URL templates, and configure the optional comment endpoint.
The site ID separates posts with the same owner and number on different sites.
The [fixture catalog](../examples/readers.toml) also shows old spellings for
upgrades. Examples illustrate supported layouts and confer no live access.

For edition-sensitive article sources set `page_identity = "discovery_url"`
on the site. This preserves the address that led to the article, including
distinct query strings. Existing `publisher_articles` recipes apply that
choice to the whole watch. Both use the same frontier and reader. Sites
with ordinary identity continue to use their item pattern or canonical URL.
Use `--raw-store` where required for originals. Check changes to identity
against a separate copy of saved state before activation.

## Choose how to run it

Check the [three-mode matrix](MILESTONE-7.md#compatibility-matrix) for
supported seed types, ability differences and required approvals. The
[artifact guide](ARTIFACTS.md) adds fixed archives, files and media.
For another instance of a supported format use a new catalog site.
For another file format, add its settings to `artifact_policy.cpp`,
dispatch in `artifact_reader.cpp`, then use `Session::fetch` and
`Session::emit` in the adapter for approved file access, provenance and
staging. Give it an independent fixture and extend the three-mode
readback and refusal cases.

- **Standing watch.** Use the schedule in the recipe. Follow [the deployment guide](GOLIVE.md)
  for a trial, approvals and rollback.
- **Private collection.** Register the same installed recipe in mission mode with
  `max_requests` and `max_seconds`. Start the pinned revision. A planner can supply
  scoped leads or resume the recipe in a later round. See [mission setup](COLLECTION-API.md#configure-and-start).
- **Research.** Send an intent and optional seed URLs through [the research service](COLLECTION-API.md#research-questions-through-the-port).
  The research recipe supplies its own authorized scope and extraction profiles.
  It can use the same selectors. It does not automatically inherit a watch's host permissions,
  account, schedule or checkpoints.

Promotion of a discovered origin requires an approved standing configuration.
See [site promotion](COLLECTION-API.md#promote-a-mission-site). The [profile guide](PROFILES.md) covers site reuse,
optional watch triggers and separate approvals for each template.

## Choose abilities

Existing watch files keep their settings and saved state. Native `ghimera.watch/2`
also accepts an optional `abilities` array on each site. If present, it must name
exactly the configured members of the three rows below. Other settings such as
sessions and rendering still use their existing tables. Omit the array to infer
the three abilities. The engine normalizes a supplied array to execution order.

| Ability | Required input | When it runs |
|---|---|---|
| `revisit` | Fixed `revisit_after_seconds` ages or [adaptive page timing](OPERATIONS.md#follow-older-links-without-losing-new-articles) | Merge due URLs with discoveries |
| `pictures` | `media.capture = true`, plus post items on forums or `records.links_path` on mapped rows | After the parent identity and digest are known |
| `comments` | An inline HTML mapping, publisher mapping, thread endpoint or video comment recipe | After accepting a parent, including an unchanged parent with a pending scan |

In watch/3 use `[sites.revisit]` with `after_seconds` or `adaptive`,
`[sites.pictures]` for capture and `[sites.comments]` with `id` for
the row attribute. For a custom media policy keep `[sites.media]`.
Use one spelling per setting. Ordinary comments come from the item HTML.
For a publisher mapping with a next page use discovery URL identity and
the publisher rules. A separate owner or channel endpoint belongs to the
corresponding reader's settings.

`[duplicates]` applies to the whole watch so copies can be matched across
sites. In watch/3 you can instead include the same `[sites.duplicates]`
on every site and list `duplicates` when specifying `abilities`.
Conflicting or partial per-site policies fail preflight.

For example, add `abilities = ["comments", "revisit"]` beside `site_id` in the
recipe above and append the following table. It reads a discussion from the
same HTML response. No additional comment endpoint is contacted.

```toml
[sites.comments]
row = ".comment"
id_attribute = "data-id"
parent_attribute = "data-parent"
body = "p"
author = ".byline"
items_per_run = 40
```

Use stable IDs for comments and replies. Duplicate IDs in a response are counted
as ambiguous and skipped. An interrupted or capped scan saves the parent URL
with its checkpoint. The next round can finish the discussion even after the
article leaves its listing. It requests the complete page before resuming the
cursor. A changed reply can acquire a new version while its article stays at
version one. For a forum, use its existing post mapping. For linked comment
pages or JSON feeds use the [publisher mappings](COLLECTION-API.md#shared-publisher-extraction-profiles).

To capture pictures independently, use `[sites.media]` with `capture = true`
and optionally `kinds = ["image"]`. Include `"pictures"` if the site lists its
abilities. Capture still requires the configured store and an admission for
the parent version. For JSON documents and API rows, set `links_path` under
`[sites.seeds.records]` to a field such as `"attachments.urls"` containing an
array of public HTTP URLs. The reader recognizes media by URL extension and
rechecks admissions even when the document bytes have stayed the same. CSV
rows have no array field.

Run `ghimera-native check FILE` before a trial. Both `check` and `try` reject
unknown or repeated names, missing settings and incompatible inputs during
recipe loading. A recipe with mixed seeds can use an ability on the inputs
that supply its prerequisites.

### Research profiles

An ordinary research page uses the same inline mapping under its host's
extraction profile. In a native research recipe the entry looks like this.

```toml
[[extraction.profiles]]
profile_id = "harbour"
host = "harbour.example.test"
body = "article"
title = "h1"

[extraction.profiles.comments]
row = ".comment"
id_attribute = "data-id"
parent_attribute = "data-parent"
body = "p"
items_per_run = 40
```

Research keeps the bounded rows in `extracted.comments`, separately from the
article text. Each carries its source digest. Replaying retained bytes works
offline. Research uses its own source refresh and visual evidence settings.
It does not start a standing schedule or follow a discussion endpoint.
A private mission retains its existing deadlines, item and request budgets.
A mission round reads its own leads and never consumes a standing revisit.

The new ability list, inline mappings and research comment fields are native
extensions. Keep the existing syntax for files shared with older Python tools.

See the [discovery matrix](MILESTONE-8.md#reader-and-mode-compatibility) for shared navigation settings and limits.

## When a format needs code

| Change | Starting point in `native/src` |
|---|---|
| Interpret a listing, feed or article | `PageCollector` and the parser in `pages.hpp` |
| Decide which links to follow | `PageNavigation` and `PageFrontier` |
| Validate a whole recipe against service requirements | `recipe_policy.cpp` |
| Define record ownership and delivery compatibility | `record_contract.cpp` and `delivery_plan.cpp` |
| Compute item identity, version and request provenance | `item_evidence.cpp` |
| Read a structured file or API | `rows_reader.cpp` |
| Read threads or project posts | `forum_reader.cpp` and `ForumAdapter` |
| Change request rules or historical identity handling | `reader_policy.cpp` |
| Change the schedule or recovery of direct reads | `revisit.hpp` and `page_revisits.cpp` |
| Capture and inspect admitted media | `picture_ability.cpp` |
| Process comments | `comments.cpp` and the article, thread and video adapters |

### Add a reader

Implement `SiteReader::read(Visit&, const Seed&)`. Add a descriptor in
`reader.cpp` with the seed spelling, reader family, route and any factory.
The same table supplies seed validation, native admission and routing.
A dedicated reader has one instance per seed kind in a site run. A whole-site
reader handles the site once. Listing and discovery routes share the page
frontier. Register a new translation unit in `native/CMakeLists.txt`.

The registry also declares `ResearchInput`. A new entry defaults to
`dedicated_only`. Select `html`, `feed` or `structured` only when a saved response
can be interpreted under the research service limits. For example, compare
`records` in `reader.cpp`, `read_rows` in `profile_reader.cpp` and the shared
`records_of` and `read_record` functions. The adapter may produce text and
candidate links. It cannot initiate a transfer. Keep identity checks in
`research_check.cpp` reproducible without a site or model. Test an incompatible
policy, a first read and replay against the same bytes using the `Pages`
fixture in `test_sources.cpp`. Add a synthetic example to
[readers.toml](../examples/readers.toml). The profile catalog test compares
those examples with the registry on every fast verification run.

Use `Visit::get` or `Visit::ask` for policy and pacing. Use `Visit::keep`
with its transaction callback when a cursor must advance with a row.
Record a document validator only after its projection completes. Name the reader for the format or protocol. Put site examples in
TOML. Keep fixed legacy spellings and state labels in
[`native/compatibility`](../native/compatibility), where CMake checks
and compiles them into read-only constants. Test a second synthetic site
with a different host and identifiers. Avoid routing by output string.
The architecture check covers the native engine, Python packages and
development tools. Historical benchmark selectors live in
[the test inventory](../native/tests/fixtures/reader-cases.json).

For changes to the shared record models, use the locked development
environment to regenerate `native/compatibility/record_shapes.jsonl`.
Each line contains one model and its ordered fields. The native build
embeds those bytes. The regression gate regenerates the file and compares
it with the checkout to catch missing or reordered fields.

```sh
PYTHONPATH=src python native/tools/generate-record-shapes.py > gate-work/record_shapes.jsonl
diff -u native/compatibility/record_shapes.jsonl gate-work/record_shapes.jsonl
```

Review any schema change against historical journals and approval digests
before updating the compatibility file.

### Add an ability

1. Define the settings and validation in the site parser. Omit new default
   fields from existing canonical recipes so their digests stay stable.
2. Implement a function in its own translation unit with a context from
   `ability_context.hpp`. The hook type selects discovery, before request,
   received response, item read or related items. Source bytes remain immutable.
3. Add an `Ability` ID and an `AbilityRule` in the registry. Supply its name,
   hook, supported families, activation predicate, corrective guidance and
   any per-seed input check. The table is checked for stage order at compile
   time. Functions at the same stage run in registration order.
4. Test inference, explicit selection, missing inputs, incompatible readers,
   capped delivery and restart. Reuse the existing evidence writer and
   admission checks. A hook using an existing context needs no Runner branch.

The comment engine's `Batch` stops on cancellation, counts delivered versions,
keeps raw evidence and respects staged delivery. Mapped pages can continue
observing unchanged rows at the limit. Their delivery reservation stops at the
next changed row. Each adapter owns its cursor shape, retry timing and reply
pagination, preserving saved progress across the refactor.

## Prove the change

Use synthetic pages and a controlled clock. Verify the first read, unchanged response,
changed version, refusal and interrupted restart. Exercise mixed seeds under a shared
allowance. For page changes, start with the three-workflow case in `test_sources.cpp`.
Check that a mission leaves the next standing revisit due.

Run `scripts/verify.sh fast` during development and `scripts/verify.sh native` before
merging. Compare `scripts/verify.sh bench` on the same hardware with no other builds
running. See [Milestone 2 measurements](NATIVE-BENCHMARKS.md). Update the [capability inventory](../NEXT-STEPS.md#the-192-capabilities)
when adding or moving behavior.


### Add a profile or delivery destination

Copy a small profile from [the catalog](../examples/profiles.toml), select
existing sites of one record source, and supply the mode-specific limits.
Validate and preview as described in [operations](OPERATIONS.md).
Only configure a trigger if the destination has its own approval.

For a new destination, first try the existing private directory or HTTP
delivery protocol. See `test_collected_files_cross_to_another_collector`
in `native/tests/test_service_command.py` for a runnable sender and receiver
using two temporary stores. For a new receiver, keep the delivery ID stable,
verify the content digest before acknowledging a write and return the original
acknowledgment on an identical retry. Reject reuse of the ID for different
bytes. Keep the receiver separate from the reader and use the existing
outbox and settlement transaction. Test crashes on both sides of the
acknowledgment and a conflicting retry. See [the collection API](COLLECTION-API.md).
