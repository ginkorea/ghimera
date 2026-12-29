# Next steps

For Codex, and for the owner of this repository.

## Rule 1: remove no capability

**Codex: do not remove, disable or narrow any capability, in the C++ or in the Python.** This is the owner's first rule.

- All 192 capabilities are listed [at the end of this file](#the-192-capabilities), each with its code and its test. Every one must still be there, and still work, after each step below.
- Python code is not deleted because a C++ version exists. Both stay.
- That includes `src/ghimera/challenges.py`, `challenge_config.py` and `challenge_types.py` (FlareSolverr and Byparr). The Python recovery path remains available. The native gateway integration checks status and retains verification holds. See the [A15 runtime decision and remaining work](CHALLANGE-HANDOFF.md).
- Before each step, run the tests that cover what you touch. After it, run them again. A row marked "no test" gets one before its code moves.

More rules:

- This is a standalone project. No user of ghimera is named in code, format names, tests, docs or commit messages.
- No real site configuration goes in: no real boards, schedules, approvals or sample pages. Examples use made-up sites such as `example.test`. Docs may name well-known sites as examples of when to use a type.
- No new code for one particular site, unless the format can't be read any other way.

## Collection coverage

Follow the [collection roadmap](docs/COLLECTION-COVERAGE-PLAN.md) and
its [next qualification priorities](docs/COLLECTION-COVERAGE-PLAN.md#milestone-14--qualify-sustained-delivery-on-deployment-hardware).
Share acquisition across standing watches, bounded collection missions
and research missions.

Keep new work focused on collecting and preserving source evidence.
For media, collect the original and any published captions or transcripts.
Leave translation, new transcription and other content production to
downstream tools. Preserve existing extraction and research functionality.

Prioritize the number of distinct, usable items collected from eligible
sources. Measure omissions against known fixtures, including articles
that appear only in feeds, sitemaps or older listings. Preserve decisions,
evidence and deduplication as coverage grows. Standing discovery uses
rude mode by default under the recorded owner decision. Explicit source
exceptions still apply.

[Discover a site from one page](docs/OPERATIONS.md#discover-a-site-from-one-page)
creates a disabled catalog for review. The native regression fixture checks
five distinct articles across HTML, RSS, Atom, JSON Feed and a sitemap,
including one article shared by two inputs. See the
[three-mode compatibility matrix and coverage report](docs/MILESTONE-7.md)
for direct reader support and required approvals. See the
[Milestone 8 results](docs/MILESTONE-8.md) for deep discovery, freshness,
layout repair and recovery measurements. The
[Milestone 9 report](docs/MILESTONE-9.md) covers dynamic listings and
read-only API traversal across the same three modes. See the
[Milestone 10 assessment](docs/MILESTONE-10.md) and
[operator instructions](docs/DELEGATION.md) for independently approved
research requests to dedicated collectors. The [Milestone 11 assessment](docs/MILESTONE-11.md)
and [artifact guide](docs/ARTIFACTS.md) cover historical captures, datasets,
structured documents, original media and publisher tracks. All use the
same reader in watches and missions. Research requests a fixed, separately
approved mission. These extensions preserve the original inventory of 192.

The [Milestone 12 assessment](docs/MILESTONE-12.md) records measured
limits, four-hour results, daily projections and hardware status. Use the
[resilience runbook](docs/RESILIENCE.md) for research slot turnover,
uncertain delivery, verified multi-store backups and safe reclamation.
The [Milestone 13 assessment](docs/MILESTONE-13.md) covers native
background delivery, mixed migration and a standard installation verified
without Python. Use the [portable evidence contract](docs/PORTABLE-EVIDENCE.md)
and [publication guide](docs/PUBLICATION.md) for independent producers.
A receiving system can verify approved batches offline without collector
SQLite files. Database design and enrichment belong to that platform.

[Milestone 14](docs/COLLECTION-COVERAGE-PLAN.md#milestone-14--qualify-sustained-delivery-on-deployment-hardware)
is the last stage of the current roadmap. The
[14A assessment](docs/MILESTONE-14A.md) records the engineering checks
for **Ghimera 1.0.0 RC1**. Verify the [GitHub prerelease packages](docs/RELEASE_100_RC1.md)
against the [engineering manifest](docs/MILESTONE-14A-RC1.json). Only the tested bytes
are candidates for [live qualification in 14B](docs/MILESTONE-14B.md).
That trial requires separate approval.
Use the [archive runbook](docs/ARCHIVE.md) to configure native Zstandard
JSON Lines or Parquet and verified local deletion. Keep
original files byte-exact. Bound the working set on every collector and
measure write traffic separately. Preserve recovery and exact replay
across archival and cleanup.
Use [short estimates](docs/RESILIENCE.md#estimate-writes-from-a-short-run)
for engineering comparisons. Keep deployment approval open until the
physical recovery and endurance requirements pass.

## What is here

| Part | Where | State |
|---|---|---|
| Python library and commands | `src/ghimera/` | complete: all 192 capabilities |
| C++ collector | `native/src/` | 191 of the 192 with optional native libraries, 1 partial (A15) |
| Tests | `tests/` (Python), `native/tests/` (C++, and Python scripts that drive it) | see [verification](#verification) |
| Docs | `docs/`; for the C++ start with [NATIVE.md](docs/NATIVE.md) | |

How to build and test both parts on a new machine, and what is left to bring into C++ with the file for each piece:
[docs/FINISHING.md](docs/FINISHING.md).

The native suite also runs on ARM64 Linux with local PDFium and Tesseract libraries.
Synthetic fixtures cover most sources. Live-site and sustained hardware qualification remain separate work.

## Native collection and missions

Develop the native engine around observable results. Preserve wire formats, identity, policy,
evidence integrity and recovery. Allow small numeric differences wherever the value does not
enter persisted identity or affect a decision. Python remains a library and compatibility reference.

| Caller | Owns |
|---|---|
| Standing watch | Schedule, changes, revisits, checkpoints and delivery |
| Private collection mission | Explicit leads or recipe rounds, deadline, request allowance and private evidence |
| Research | Intent, discovery, evidence gaps, citations and completion criteria |

The first shared page implementation uses existing site settings and execution contexts.
See [shared readers](docs/NATIVE.md#shared-readers-and-site-overrides).

## Milestone 5 qualification

The native service now shares resource limits across execution modes. Operators can adjust
admission limits online, inspect pressure, review evidence and restore verified offline copies.
See [deployment and qualification](docs/PRODUCTION.md) for the scope of each guarantee.
A29, B18 and B19 now have native implementations covering browser capture provenance and
the full language candidate list. The language detector is heuristic. Classification here
means the function is available and tested, with no claim of identical decisions to Lingua.
Model runtimes, optional Python operations and physical-device tests remain explicit gates.

## Milestone 4 implementation

Use [the operations guide](docs/OPERATIONS.md) for live changes, approvals,
capacity, diagnostics, reconciliation and history maintenance. The
[reader catalog](examples/readers.toml) is compiled against the registry in
the fast gate. It covers all 17 seed types and all three abilities.
The registry declares which inputs can become bounded, replayable research pages.
Research can now start with lists, sitemaps, feeds, JSON links, CSV, mapped
records, public APIs and conversations. Document and media processing still
require their own service permissions. Dedicated protocols keep their own
collection and recovery boundaries.

The verification gate still inventories 192 capabilities. No Python capability
was retired or reclassified. The [benchmark report](docs/NATIVE-BENCHMARKS.md)
separates cold process fixtures from sustained service throughput.
Prioritize deployment qualification and native gaps with existing evidence
contracts when planning the next milestone.

## Milestone 3 implementation

The [profile guide](docs/PROFILES.md) and [synthetic catalog](examples/profiles.toml)
show how to reuse sites in the three modes. A site revision names its collection settings.
A profile revision pins the selected sites, their order, the applicable limits and the objective.
The service validates research against its own recipe and restricts source hosts.

Standing observations can launch separately approved bounded and research templates.
Triggers default to disabled. Each decision records the observation, authorization and
outcome. Bounded admission shares a transaction with the audit record. Research can
adopt an already admitted job after interruption. A proposed watch needs delivered
or sealed evidence and a separate standing revision with fresh state.

## Milestone 2 implementation

Native collection now uses the [reader and ability registry](docs/READERS.md#when-a-format-needs-code).
The original watch, mission and research entry points remain separate. No state conversion
is required. Existing recipes infer the three abilities. Native watch/2 can list them explicitly.

- `reader.cpp` routes seeds and declares dependencies and ordering. Typed hook functions
  handle discovery, request, response, item and related evidence stages.
- `page_revisits.cpp` merges due addresses and retains retry state. `picture_ability.cpp`
  handles admissions, reuse, capture and OCR. JSON records can map an array of media links.
- `comments.cpp` supplies one batch engine for mapped article pages, thread endpoints and
  video replies. The three adapters preserve format-specific cursors and quotas. Ordinary
  HTML pages and research profiles can also map an inline discussion.
- Protocol and forum readers, source access rules and evidence formatting have moved out
  of Runner. The native runner file went from 6,923 to 3,234 lines in this milestone.
  It still coordinates requests, scheduling, item versions, policy enforcement and delivery.

See [measurements](docs/NATIVE-BENCHMARKS.md) and the [configuration guide](docs/READERS.md).
The optional catalog uses `ghimera.profiles/1`. Existing source labels,
saved state and import and export formats remain supported.

## The target

**A site defines how to collect. A watch or mission decides when and
within which limits.** The native service can reuse the same site in
standing, bounded and research profiles. Each execution keeps its own
state and approvals. Protocols with their own budgets or sessions use
[bounded delegation](docs/DELEGATION.md) for research.

- `reader.cpp` registers seed families, routes, dependencies and research
  inputs. `Visit` provides access to the requests and durable item writer.
  `PageCollector` and `PageFrontier` coordinate listings and article editions.
  `SiteReader` adapters handle individual seeds or the site as a whole.
- `registry.hpp` defines typed hooks for discovery, requests, responses,
  items and related evidence. `plan_abilities` validates explicit choices.
  Other validated options, including access and copy policy, keep their
  own settings and scopes.
- `reader_policy.cpp` applies acquisition constraints. `recipe_policy.cpp`
  checks service dependencies. `item_evidence.cpp` produces persisted
  fingerprints, request provenance and event fields. `record_contract.cpp`
  describes output requirements. Typed source and watch identities bind
  state, approvals and delivery.
- Name readers for layouts and protocols. Put site examples in configuration.
  Keep previous wire spellings, output labels and storage names in
  [compatibility data](native/compatibility). The [extension guide](docs/READERS.md)
  explains how to add readers and abilities and check their limits.

### A site config

The following [working watch](examples/watches/harbour.toml) reads an
article list, revisits known articles, reads inline comments, admits
pictures and marks copies. To test its settings without making requests,
run `ghimera-native check examples/watches/harbour.toml`.

```toml
schema = "ghimera.watch/3"
watch_id = "harbour_news"
title = "Harbour news"
record_source = "web_news"
schedule = "*/20 * * * *"

[pace]
min_delay_seconds = 3.0
max_delay_seconds = 8.0

[[sites]]
site_id = "harbour.daily"
hosts = ["www.example.test"]
collector = "pages"
abilities = ["revisit", "comments", "pictures", "duplicates"]
seeds = [{ url = "https://www.example.test/news/", kind = "list" }]
follow = ['^https://www\.example\.test/news/\d+$']

[sites.pages]
title = ["h1"]
body = ["article"]
published = ["time[datetime]"]
timezone = "UTC"

[sites.revisit]
after_seconds = [3600, 86400]

[sites.comments]
row = "li.comment"
id = "data-id"
body = "p.text"
author = "span.name"

[sites.pictures]
wanted_words = ["harbour", "ship"]

[sites.duplicates]
copies = "mark"
```

Use [watch/3 conversion](docs/PROFILES.md#migration-and-verification) to work on a
copy of an older watch. Keep the original for Python or an older installation.

### The abilities

| Ability | What it adds | Fits | Today |
|---|---|---|---|
| `session` | an account the owner already has | pages, forum, rows | `[sites.session]` |
| `tor` | reads through Tor | pages, forum, rows | `route = "tor"` |
| `scripts` | runs the page's scripts first | pages, forum, tables | `render_html` |
| `person_browser` | reads through a browser a person keeps open | pages, forum | `attended_browser` |
| `search_when_blocked` | finds the subject on other sites | pages | `[sites.grounding]` |
| `follow_links` | section pages, to a set depth | pages | `explore` |
| `linked_documents` | pages and files an item links to | pages, forum, rows | `read_linked` |
| `citations` | what it cites, and what cites it | pages | `[sites.references]` |
| `revisit` | checks items at fixed ages or adapts page checks to observed changes | pages, forum, comments | `revisit_after_seconds` or `adaptive_revisit` on eligible pages |
| `growth` | reads a thread again when its list shows more posts | forum | `follow_growth_seconds` |
| `documents` | PDF and Word | pages, rows | `--documents` |
| `clean_text` | strips clutter, keeps headings and tables | pages | `strong_reader` |
| `redact` | removes set words or addresses from the text | all | `body_redact` |
| `language` | tells the language, flags mismatches | all | `detect_language` |
| `pictures` | picks, stores and reads pictures | pages, forum, rows | `picture_ability.cpp`, `[sites.media]` |
| `keep_only` | by keyword or language | all | `[sites.keep]` |
| `duplicates` | marks or holds copies | pages | `[duplicates]` |
| `comments` | comments under an item, with replies | pages, rows | `comments.cpp` and three adapters |
| `details` | a second call for more facts, like views | rows, stream | `video_reader.cpp` and `owner_post_reader.cpp` |
| `spikes` | raises an item when counts jump | rows, stream | in `first_alert.cpp` |
| `movement` | raises an item when a ship or aircraft changes | rows, stream | `movement.cpp` |

A recipe can list `revisit`, `pictures` and `comments` in any order. The
registry orders them by stage. Watch/3 can also name the shared
`duplicates` policy. Configure the other options through their fields
and service settings. They are descriptive labels in this table, outside
the per-site `abilities` array.

## Where each reader should go

Choose the layout that describes the material. Site names in this table
are examples. The fixtures exercise synthetic publishers only.

| Source layout | Collector or shared route | Examples |
|---|---|---|
| Lists, feeds, sitemaps, indexes, search, article editions | `pages` and optional `page_identity = "discovery_url"` | Newsrooms, publisher sites |
| Mapped threads | `forum` with `[sites.thread]` | phpBB-style threads |
| Numbered posts and incremental reads | `numbered_board` | 5ch |
| Article followed by short replies | `bbs_article` | PTT |
| JSON, CSV, API and table rows | `rows` | Open data, charts |
| Public posts with exact host and path rules | `rows` with `message_rows` | Public chat archives, Discord directories under their own restrictions |
| Event feeds, counts and movement | `rows` with an event mapping | Warnings, page views, transport feeds |
| Owner and post number, optional thread endpoint | `owner_post` | [Journal](examples/watches/journal.toml), [Naver News](examples/watches/owner-post.toml), blogs and cafés |
| Channel feed, optional quota-bound records | `video_channel` | Channel Atom feeds, YouTube |
| AT Protocol change stream | `atproto_stream` | Bluesky |
| Signed-in channel session | `mtproto_channels` | Telegram |
| WARC, datasets, Office files, tables and published media | `artifact` | [Archive catalog](examples/artifacts.toml) |

## The work, in order

Every extraction must preserve the authorized items, versions, relationships,
omissions, saved state and public contract. Compare the same workloads with
`scripts/benchmark_readers.py`. These are the implementation and verification
points for the original checklist.

1. **Rows.** `rows_reader.cpp` handles documents and paged APIs. A row group
   and its single original share delivery and rollback boundaries.
2. **Shared collection.** The catalog tests compile the registered inputs
   and check compatible routes in standing, bounded and research modes.
3. **Abilities.** Revisit, picture and comment hooks use typed contexts.
   The comment adapters share a bounded batch engine.
4. **Preflight.** `check`, `try` and service admission validate the active
   mapping and its requirements. Failures identify the offending settings.
5. **Forums.** `forum_reader.cpp` uses mapped, numbered and article layouts.
   Conversations and posts share the effective request provenance.
6. **Rows, owner posts and channel feeds.** The site and protocol adapters
   own their cursors. `reader_layout.cpp` preserves queue identities and
   old read-only aliases. [Roll back](docs/OPERATIONS.md#roll-back-reader-state)
   before an older writer takes over.
7. **Streams and sessions.** AT Protocol and MTProto keep independent
   transports, checkpoints, credentials and limits.
8. **Pages.** One frontier and reader handle ordinary and edition-sensitive
   sites. `publisher_articles` remains an input spelling for the latter.
9. **Watch files.** `profiles convert-watch` verifies a new watch/3 copy
   against its canonical watch/1 or watch/2 settings. Existing files still run.
10. **Coverage.** Preserve the 192 entries below and the [A15 decision](CHALLANGE-HANDOFF.md).
    Standard native operation requires no Python.

`grep -rnE 'record_source *(==|!=)' native/src` must find nothing.
`scripts/check-collection.sh` also checks reversed comparisons, named
dispatch, known site identifiers and the capability inventory. A new site of
a supported type needs only configuration.

## Verification

Run `scripts/verify.sh fast` for focused regressions, `scripts/verify.sh native` for all native
suites, and `scripts/verify.sh release` before release. See [setup](docs/FINISHING.md).
Use `scripts/verify.sh bench` on the same host and build settings before and after a change.

The inventory below is the source of `gate-work/build/capabilities.json`. Run
`python3 scripts/capabilities.py` to export it separately. The check verifies the original 192
IDs, paths and named native cases. The full native workflow also verifies that mapped cases
passed. See the [qualification procedure](docs/PRODUCTION.md#qualification) for the packaged
service, endurance tests, recovery, regression budgets and sanitizers. The
[Milestone 6 assessment](docs/MILESTONE-6.md) explains the optional native integrations.
The [Milestone 12 reference](docs/MILESTONE-12-RESULTS.json) and
[Milestone 13 measurements](docs/MILESTONE-13-RESULTS.json) pin the tested
binaries and inventories. The [14A results](docs/MILESTONE-14A-RESULTS.json)
identify the candidate and report short trials separately from projections.

## The 192 capabilities

"C++ file" is under `native/src/`, "Python file" under `src/ghimera/`. A C++ test is named by its file in `native/tests/` and its `TEST` name; a Python test by its file in `tests/`. The files are the main ones, not every one. The tests were matched to the capabilities by name and by what they import, so read a test before you rely on it.

**C++** includes optional native builds. B28–B31 use the [pinned PDF integration](docs/NATIVE.md#optional-native-inference) for model-based modes. C41 supports WordPiece and serialized Tokenizers models. C42 directly loads [supported safetensors classifiers](docs/OFFLINE_RERANKING.md#native-cpu-reranking). **Partly** covers a mixed or restricted implementation. **Python only** means the native collector has no equivalent. **Needs a library** covers a native interface with a missing execution backend.

### A. Reaching and finding pages

| | Capability | State | C++ file | C++ test | Python file | Python test |
|---|---|---|---|---|---|---|
| A1 | Fetch a page with a real browser's connection fingerprint | C++ | fetch.cpp | test_fetching.cpp: `an_unknown_impersonation_profile_is_refused` | http.py, fetch.py | test_http_fetch.py, test_fetch_route_conformance.py |
| A2 | Send a user agent of your own choosing | C++ | fetch.cpp, spec_fetch.inc | test_fetching.cpp: `a_site_can_choose_its_own_user_agent` | http.py | test_http_fetch.py, test_browser_downloads.py |
| A3 | Limits on page size, headers, redirects, time and kinds of file | C++ | fetch.cpp, spec_fetch.inc | test_fetching.cpp: `headers_kinds_of_file_and_ports_have_limits` | http.py, fetch.py, loop.py | test_http_fetch.py, test_fetch_route_conformance.py |
| A4 | Never contact a private or internal address, except a declared test server | C++ | fetch.cpp, url.cpp | test_core.cpp: `public_address_guard`; test_fetching.cpp: `a_declared_test_server_is_the_only_private_address_and_then_the_only_address` | http.py, transport.py | test_http_fetch.py, test_tor_transport.py |
| A5 | Check scope, robots and terms again at every redirect, before following it | C++ | runner.cpp, reader_policy.cpp | test_fetching.cpp: `a_redirect_off_the_list_is_never_contacted`; test_fetching.cpp: `a_redirect_to_another_listed_host_reads_that_hosts_robots_first` | fetch.py, transport.py | test_fetch_route_conformance.py, test_http_fetch.py |
| A6 | Retry a page after a passing failure, with a growing random wait | C++ | runner.cpp, pace.cpp | test_fetching.cpp: `a_failed_request_waits_longer_each_time` | fetch.py | test_fetch_route_conformance.py, test_http_fetch.py |
| A7 | Let another program ask for one exact page and get the original answer | C++ | runner.cpp, control.cpp | test_runner.cpp: `original_capture_sends_validators_only_to_the_requested_hop` | http.py | test_http_fetch.py, test_browser_downloads.py |
| A8 | Space out requests to one site and vary the gap at random | C++ | pace.cpp | test_core.cpp: `pace_caps_cools_persists_and_defers` | politeness.py, cadence_config.py | test_browsing_cadence.py, test_http_fetch.py |
| A9 | Set how many requests and jobs run at once, and an overall rate | C++ | pace.cpp | test_fetching.cpp: `a_host_can_be_asked_for_several_pages_at_once`; test_fetching.cpp: `an_overall_rate_spaces_requests_to_different_hosts` | politeness.py, loop.py | test_browsing_cadence.py, test_http_fetch.py |
| A10 | Slow down when a site says so, and obey its Retry-After | C++ | pace.cpp | test_fetching.cpp: `a_throttled_host_backs_off_by_the_chosen_factor`; test_runner.cpp: `a_throttle_cools_the_host_and_the_run_moves_on` | politeness.py, cadence_config.py | test_browsing_cadence.py, test_http_fetch.py |
| A11 | Obey the delay a site asks for in robots.txt | C++ | runner.cpp, policy.cpp, profile_reader.cpp, runner_pages.cpp | test_reach.cpp: `the_sites_crawl_delay_is_obeyed_when_asked_for`; test_sources.cpp: `research_site_pacing_applies_to_items_and_followed_links` | politeness.py | test_browsing_cadence.py, test_http_fetch.py |
| A12 | Follow robots.txt, or read past it under a recorded decision | C++ | policy.cpp, reader_policy.cpp | test_core.cpp: `robots_longest_match_allow_wins_and_content_signal`; test_core.cpp: `decisions_gate_every_fetch`; test_reach.cpp: `try_discovery_inherits_recorded_rude_mode_and_preserves_explicit_denials` | politeness.py | test_browsing_cadence.py, test_http_fetch.py |
| A13 | Recognise a login, paywall or human-check page and leave the site alone | C++ | html.cpp, runner.cpp | test_runner.cpp: `a_block_is_recorded_and_held_never_bypassed` | http.py | test_http_fetch.py, test_browser_downloads.py |
| A14 | Recognise such a page when it appears only after scripts have run | C++ | runner.cpp, sealed_browser.cpp | test_fetching.cpp: `a_login_that_appears_after_rendering_is_a_block_not_an_article` | fetch.py | test_fetch_route_conformance.py, test_http_fetch.py |
| A15 | FlareSolverr and Byparr challenge gateways | Partly | gateway.cpp, runner.cpp | test_runner.cpp: `local_gateway_status_respects_scope_limits_and_human_verification` | challenges.py, challenge_config.py, challenge_types.py, http.py | test_challenges.py, test_http_fetch.py |
| A16 | Read sites through Tor, onion addresses included | C++ | tor.cpp, fetch.cpp | test_reach.cpp: `a_tor_site_goes_through_the_proxy_and_never_direct` | transport.py, transport_types.py | test_tor_transport.py |
| A17 | Tor safety rules: onion address check, ports, what kinds of site, where redirects may lead | C++ | tor.cpp | test_fetching.cpp: `an_onion_address_carries_its_own_check`; test_fetching.cpp: `tor_rules_say_what_is_read_and_where_a_redirect_may_lead` | transport.py, transport_types.py | test_tor_transport.py |
| A18 | Fresh Tor circuit for each request, and a public-address check done through Tor | C++ | tor.cpp | test_fetching.cpp: `a_fresh_circuit_is_a_new_name_for_every_request`; test_fetching.cpp: `a_name_is_looked_up_through_tor_and_a_private_answer_is_refused` | transport.py, transport_types.py | test_tor_transport.py |
| A19 | Use an account you already have, with the secret kept in the environment | C++ | runner.cpp, source_rules.cpp | test_reach.cpp: `a_session_comes_from_the_environment_and_stays_on_its_paths` | source_sessions.py, source_session_types.py, http.py | test_source_sessions.py, test_http_fetch.py |
| A20 | Run a page's scripts in a sealed browser and read the result | C++ | sealed_browser.cpp, devtools.cpp, dynamic.cpp | test_browser_real.cpp: `chromium_runs_a_pages_scripts_with_no_network_of_its_own`; test_browser.cpp: `a_watch_renders_with_its_own_browser_and_no_worker`; test_browser_real.cpp: `application_chromium_scroll_holdout_limits_and_checkpoint_recovery` | browser.py, browser_config.py, browser_types.py, browser_worker.py | test_browser_render.py, test_browser_redirects.py |
| A21 | Render only pages that say they need scripts | C++ | runner.cpp, item_evidence.cpp | test_browser.cpp: `a_watch_renders_with_its_own_browser_and_no_worker`; test_sources.cpp: `application_chromium_constrained_freshness_and_static_completion` | http.py, fetch.py | test_http_fetch.py, test_fetch_route_conformance.py |
| A22 | Sealed browser over Tor | C++ | sealed_browser.cpp, tor.cpp | test_browser.cpp: `a_page_and_its_scripts_all_go_through_tor` | browser.py, transport.py | test_browser_redirects.py, test_browser_render.py |
| A23 | Read a page through a browser a person keeps open | C++ | attended.cpp | test_browser.cpp: `a_watch_reads_through_the_persons_browser_and_its_log_can_be_checked`; test_browser_real.cpp: `page_ready_waits_in_one_chromium_tab_and_preserves_access_checks` | human_browser.py, human_browser_route.py, human_browser_types.py, human_browser_errors.py | test_human_browser_collection.py, test_human_browser.py |
| A24 | Ask a person to deal with a login or check, wait, then carry on | C++ | assistance.cpp, attended.cpp | test_browser.cpp: `a_login_goes_to_the_person_and_only_their_word_goes_on`; test_browser.cpp: `a_person_answers_at_the_terminal_for_exactly_one_request` | terminal_assistance.py, human_browser.py | test_terminal_assistance.py, test_human_browser_command.py |
| A25 | Download a file in the person's browser: by a click, by its address, or a PDF shown in the page | C++ | attended.cpp | test_browser.cpp: `files_come_through_the_persons_browser_by_a_click_by_address_or_as_shown` | browser_download_stream.py, browser_inline_stream.py, human_browser.py | test_human_browser.py, test_human_browser_collection.py |
| A26 | Turn pages by clicking in the person's browser | C++ | attended.cpp | test_browser.cpp: `a_next_page_is_reached_by_the_click_its_settings_name` | browser_pagination_types.py, human_browser.py | test_human_browser.py, test_human_browser_collection.py |
| A27 | Check every move of the person's browser before it leaves the page | C++ | attended.cpp | test_browser.cpp: `every_move_of_the_persons_browser_is_asked_about_before_it_is_made` | browser_navigation.py, browser_navigation_types.py, browser_operation.py, browser_operation_types.py | test_browser_navigation_guard.py, test_browser_pagination_tor.py |
| A28 | Prove that the person's browser really goes through Tor | C++ | attended.cpp | test_browser.cpp: `a_browser_that_does_not_prove_tor_reads_nothing` | browser_tor.py, human_browser.py | test_human_browser.py, test_human_browser_collection.py |
| A29 | Record and re-check how a browser page was obtained | C++ | browser_records.cpp, browser_log.cpp, source_check.cpp, graph_records.cpp | test_browser.cpp: `browser_records_of_the_python_version_hold_here_and_a_changed_one_does_not`; test_sources.cpp: `a_research_run_reads_through_the_persons_browser_and_asks_them_at_a_login` | human_browser_validation.py, human_browser_types.py, browser_types.py | test_attended_browser.py, test_browser_downloads.py |
| A30 | Search with your own SearXNG, JSON or HTML answers | C++ | search.cpp | test_search.cpp: `a_searxng_server_answers_in_json_or_in_its_own_page` | search.py, searxng.py, search_config.py, search_html_types.py | test_intent_research.py, test_search_conformance.py |
| A31 | Search an Ahmia onion index that you run | C++ | search.cpp | test_search.cpp: `an_ahmia_index_is_asked_exactly_and_partly_answered_is_not_answered` | onion_index.py, onion_index_config.py, onion_index_wire.py | test_ahmia.py |
| A32 | Search through an MCP tool | C++ | search.cpp | test_search.cpp: `a_search_tool_is_called_through_its_route_or_an_mcp_session` | mcp_leads.py, mcp_lead_config.py, watch_grounding.py | test_mcp_leads.py, test_watch.py |
| A33 | Search with Gemini and Google grounding | C++ | search.cpp | test_search.cpp: `gemini_is_asked_with_google_search_and_its_links_are_read_not_followed` | watch_grounding.py | test_native_worker.py, test_watch.py |
| A34 | Search your own kept documents for leads | C++ | search.cpp, recall.cpp | test_store.cpp: `a_store_is_one_of_the_search_engines` | search.py | test_intent_research.py, test_search_conformance.py |
| A35 | Use several search engines, with fallback or all at once | C++ | search.cpp | test_search.cpp: `engines_take_turns_or_answer_together` | discovery.py, discovery_config.py, search_history.py | test_discovery_router.py, test_research_reranking.py |
| A36 | Search the open web and read whatever sites come back, within allow and deny lists | C++ | runner_search.inc | test_reach.cpp: `an_open_web_search_reads_decided_hosts_and_names_the_others_once` | loop.py, discovery.py | test_discovery_router.py, test_browser_downloads.py |
| A37 | When a site blocks us, search for its subject and read other sites | C++ | runner.cpp | test_reach.cpp: `a_blocked_site_is_searched_for_without_the_worker` | watch_grounding.py | test_native_worker.py, test_watch.py |
| A38 | Read the pages and documents an article links to | C++ | runner.cpp | test_reach.cpp: `documents_an_article_links_to_are_read_one_step_away`; test_fetching.cpp: `linked_documents_can_be_followed_further` | references.py, reference_types.py, reference_config.py, loop.py | test_reference_expansion.py, test_run_spend.py |
| A39 | Follow a cited document to a site that isn't on the list | C++ | runner_search.inc, references.cpp | test_reach.cpp: `a_cited_document_is_followed_off_the_list_under_the_same_rule` | references.py | test_reference_expansion.py |
| A40 | Search for documents that cite a page | C++ | runner_search.inc, references.cpp | test_reach.cpp: `pages_that_cite_a_new_page_are_searched_for` | references.py, search_history.py | test_discovery_router.py, test_research_reranking.py |
| A41 | Follow links from page to page, to a set depth | C++ | runner.cpp | test_reach.cpp: `sections_are_explored_to_a_depth_and_take_turns` | loop.py, session_state.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| A42 | Read the most promising links first, by likeness to the question or the model's advice | C++ | collect.cpp, scoring.cpp | test_question.cpp: `a_question_is_followed_through_a_site_within_its_rules` | loop.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| A43 | Stop when new pages stop adding anything, or the goal is met | C++ | collect.cpp | test_question.cpp: `rounds_that_bring_nothing_new_end_a_question` | loop.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| A44 | Find pages from RSS, Atom, sitemaps and JSON feeds | C++ | html.cpp, sitemap.cpp, listing.cpp, site_discovery.cpp, pages.cpp, source_feeds.cpp, runner_discovery.cpp, discovery_links.cpp | test_core.cpp: `html_selectors_text_barriers_and_feeds`; test_reach.cpp: `an_ordinary_site_can_start_from_its_sitemap`; test_reach.cpp: `try_discovery_extracts_unique_articles_from_one_page_three_feeds_and_a_sitemap`; test_sources.cpp: `harbour_originals_across_profiles`; test_reach.cpp: `try_discovery_pages_through_excess_declarations_in_stable_order`; test_sources.cpp: `depth_originals_across_profiles` | source_feeds.py, source_feed_config.py, source_feed_parse.py, source_feed_types.py | test_source_feeds.py, test_source_api.py |
| A45 | Keep the feed itself as a document, and follow its attached files | C++ | listing.cpp, runner.cpp, runner_discovery.cpp | test_fetching.cpp: `a_feed_can_be_kept_and_its_files_followed` | source_feeds.py, source_feed_parse.py, source_feed_types.py | test_source_feeds.py, test_source_api.py |
| A46 | Find pages through a site's JSON API, including who cites whom | C++ | listing.cpp, api_page.cpp, rows_reader.cpp, profile_reader.cpp, api.cpp | test_fetching.cpp: `an_api_names_pages_by_id_says_who_cites_whom_and_where_it_goes_on`; test_sources.cpp: `application_api_walks_public_rows_and_replays_children_in_all_profiles`; test_sources.cpp: `application_api_holdout_continuations_failure_and_recovery`; test_profiles.cpp: `delegation_cost_and_evidence_remain_bound_after_rollback_and_substitution` | source_api.py | test_source_api.py |
| A47 | Ask again only if a page changed | C++ | runner.cpp | test_fetching.cpp: `validators_end_with_their_age_their_session_and_no_store` | fetch.py, source_refresh.py, source_refresh_types.py, source_refresh_config.py | test_fetch_route_conformance.py, test_http_fetch.py |
| A48 | Keep every version of a page's original bytes on this machine | C++ | source_versions.cpp | test_records.cpp: `every_version_of_a_chosen_address_is_kept_and_a_changed_store_is_refused` | source_refresh.py | test_source_refresh.py, test_collector.py |
| A49 | Carry on after a crash without losing the queue | C++ | source_work.cpp, state.cpp | test_records.cpp: `a_page_is_kept_before_it_is_worked_on_and_a_crash_leaves_it_there` | session_state.py, source_acquisition.py, source_acquisition_types.py | test_source_frontier.py |
| A50 | Read PDF and Word files from your own disk | C++ | local_inputs.cpp, document_command.cpp | test_documents.cpp: `files_from_this_disk_are_read_only_as_named_and_only_where_allowed` | local_inputs.py, local_input_types.py | test_local_inputs.py, test_local_batch_frontier.py |
| A51 | Turn PDF pages into pictures for a reading model | C++ | raster.cpp, pdfium.cpp | test_vision.cpp: `a_scanned_pdf_is_written_out_by_one_model_and_checked_by_another` | page_renderer.py, page_render_worker.py | test_model_work.py, test_page_transcription.py |

### B. Reading pages, documents and pictures

| | Capability | State | C++ file | C++ test | Python file | Python test |
|---|---|---|---|---|---|---|
| B1 | Read title, date, author and body from a page with your own CSS or XPath selectors, falling back to page metadata and the main article | C++ | html.cpp, page_collector.cpp, article_comments.cpp, comments.cpp, extraction_review.cpp, page_reader.cpp | test_core.cpp: `html_selectors_text_barriers_and_feeds`; test_sources.cpp: `inline_comments_resume_and_revisit_independently_of_article_versions`; test_sources.cpp: `layout_repair_preserves_good_samples_rejects_regressions_and_recovers_in_private_state` | watch_extract.py, html_worker.py, fast_reader.py, extraction.py | test_html_extraction.py, test_fast_reader.py |
| B2 | Clean up what was read: drop parts, strip title endings, find author or date by pattern, redact words | C++ | html.cpp | test_core.cpp: `html_selectors_text_barriers_and_feeds` | watch_extract.py | test_watch.py |
| B3 | Use any CSS selector lxml accepts | C++ | html.cpp | test_read.cpp: `every_css_selector_the_python_reader_takes` | watch_extract.py, html_worker.py | test_watch.py, test_html_extraction.py |
| B4 | Read pages in any declared text encoding | C++ | html.cpp | test_read.cpp: `body_selectors_dropped_tags_and_encodings_are_the_owners_choice`; test_core.cpp: `shift_jis_decodes_as_cp932_with_the_jis_forms` | watch_extract.py, fast_reader.py | test_fast_reader.py, test_watch.py |
| B5 | Read dates as publishers write them (ISO, Chinese, Republic of China, Japanese eras, English, RFC 2822) and dates in addresses | C++ | dates.cpp | test_core.cpp: `dates_read_as_publishers_write_them`; test_read.cpp: `dates_in_squared_and_circled_signs_are_read_when_asked` | watch_dates.py | test_watch.py |
| B6 | Read links from list pages, feeds and sitemaps, and addresses from pointer and zipped index files | C++ | html.cpp, index.cpp, sitemap.cpp, runner_discovery.cpp, discovery_frontier.cpp, discovery_links.cpp, page_frontier.cpp | test_runner.cpp: `index_windows_include_named_archives_before_older_days`; test_sources.cpp: `depth_rotates_approved_heads_while_recovering_archive_and_new_articles`; test_sources.cpp: `depth_rejects_traps_and_keeps_disallowed_targets_off_the_wire` | watch_extract.py | test_watch.py |
| B7 | Read an official JSON or CSV file as one item per record | C++ | records.cpp, rows_reader.cpp, reader.cpp, bulk.cpp, artifact_reader.cpp | test_artifacts.cpp: `artifact_release_conflicts_checksums_and_stable_keys`; test_artifacts.cpp: `artifact_windows_use_physical_lines_and_pin_the_whole_file`; test_runner.cpp: `records_parse_a_bom_and_quoted_multiline_csv_fields`; test_sources.cpp: `mapped_row_pictures_wait_for_admission_and_recheck_an_unchanged_document` | watch_records.py | test_watch.py |
| B8 | Keep the links found inside the body, with their link words | C++ | html.cpp, item_evidence.cpp | test_core.cpp: `article_evidence_links_follow_the_extracted_body_sections` | watch_extract.py, html_worker.py, fast_reader.py, extraction_types.py | test_fast_reader.py, test_watch.py |
| B9 | Strip menus, link blocks and other clutter by scoring each block, and keep headings, lists and tables as Markdown | C++ | reading.cpp | test_read.cpp: `the_strong_reader_scores_clutter_away_and_keeps_structure` | html_worker.py, extraction.py | test_html_extraction.py, test_extraction_recovery.py |
| B10 | Choose the general body selectors and the tags to drop | C++ | html.cpp | test_read.cpp: `body_selectors_dropped_tags_and_encodings_are_the_owners_choice` | html_worker.py, extraction_config.py, fast_reader.py | test_fast_reader.py, test_html_extraction.py |
| B11 | Read each page with a quick reader first and send thin or untitled pages to the stronger one | C++ | reading.cpp | test_read.cpp: `the_quick_reader_goes_first_and_thin_pages_go_on` | fast_reader.py, extraction.py | test_fast_reader.py, test_extraction_recovery.py |
| B12 | Find a field again after a redesign by looking for the most similar element | C++ | html.cpp | test_read.cpp: `a_field_is_found_again_after_a_redesign` | html_worker.py, extraction_config.py | test_html_extraction.py, test_locator_health.py |
| B13 | Notice when a site's selectors stop matching | C++ | runner.cpp | test_read.cpp: `a_site_whose_selectors_keep_missing_is_read_by_the_general_reader`; test_reach.cpp: `selectors_that_stop_matching_are_reported` | locator_health.py, locator_types.py | test_locator_health.py |
| B14 | Keep a page when its own selectors or the strong reader fail | C++ | reading.cpp, html.cpp | test_read.cpp: `a_slow_reading_stops_at_its_limit_and_keeps_the_plain_text` | extraction.py, extraction_attempts.py | test_extraction_recovery.py, test_html_extraction.py |
| B15 | Set size and time limits for reading a page, cutting long pages and saying how much was cut | C++ | reading.cpp | test_read.cpp: `limits_cut_a_page_and_say_how_much` | extraction.py, extraction_config.py | test_html_extraction.py, test_extraction_recovery.py |
| B16 | Parse untrusted pages in a separate process that has no network and can be killed | C++ | sealed.cpp, pages.cpp | test_pages.cpp: `a_page_that_breaks_the_reader_costs_only_itself`; test_pages.cpp: `nothing_is_in_reach_from_inside_the_sandbox` | html_worker.py, extraction.py, passive_worker.py, persistent_worker.py | test_html_extraction.py, test_extraction_recovery.py |
| B17 | Record how each page was read: source and text digests, config, encoding, method, missed fields | C++ | reading.cpp | test_read.cpp: `limits_cut_a_page_and_say_how_much` | extraction_types.py, extraction_attempts.py, extraction.py | test_extraction_recovery.py, test_html_extraction.py |
| B18 | Tell the language of a text when the site config does not say, and Traditional from Simplified Chinese | C++ | language.cpp | test_language.cpp: `short_news_is_told_apart_in_the_languages_the_python_version_knows`; test_language.cpp: `all_candidate_languages_are_selectable_and_low_evidence_is_inconclusive` | watch_extract.py, native_worker.py | test_native_worker.py, test_watch.py |
| B19 | Choose the candidate languages and how sure the detector must be, and flag pages whose declared language disagrees | C++ | language.cpp | test_language.cpp: `how_sure_it_must_be_is_a_setting`; test_language.cpp: `a_declared_language_disagrees_only_when_it_is_another_language` | html_worker.py, fast_reader.py, document_worker.py, extraction_config.py | test_fast_reader.py, test_html_extraction.py |
| B20 | Read the text layer of a PDF and the web links written into it | C++ | pdfium.cpp, documents.cpp | test_documents.cpp: `a_watch_reads_pdf_and_word_files_without_python` | watch_extract.py, native_worker.py | test_native_worker.py, test_watch.py |
| B21 | Convert a PDF to structured text (headings, lists, page count) with no AI models | C++ | pdf_layout.cpp | test_documents.cpp: `a_pdf_becomes_headings_columns_tables_and_captions` | documents.py, document_worker.py, document_types.py, native_document.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| B22 | Convert a Word (.docx) file to text with headings, lists, tables and links | C++ | docx.cpp | test_documents.cpp: `word_files_become_headings_lists_tables_and_links` | documents.py, document_worker.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| B23 | Refuse unsafe or oversized documents (zip bombs, odd paths, XML entities, too many pages) | C++ | docx.cpp, documents.cpp, structured.cpp | test_artifacts.cpp: `artifact_policy_rejects_unapproved_transfers_before_reading`; test_documents.cpp: `unsafe_word_files_are_refused_before_they_are_read` | document_worker.py, document_config.py | test_document_extraction.py, test_document_media.py |
| B24 | Read a PDF a site serves as a plain download | C++ | documents.cpp | test_documents.cpp: `a_plain_download_is_taken_as_a_pdf_only_where_the_settings_say_so` | document_media.py | test_document_media.py, test_browser_downloads.py |
| B25 | Keep the converted document's full structure and where each link stood in it | C++ | doc_tree.cpp, documents.cpp | test_documents.cpp: `word_files_become_headings_lists_tables_and_links` | document_types.py, document_worker.py, documents.py, native_document.py | test_pdf_figures.py, test_browser_downloads.py |
| B26 | Convert several documents at once and set threads and time limits | C++ | documents.cpp, document_helper.cpp | test_documents.cpp: `documents_are_opened_in_a_locked_down_child` | documents.py, document_config.py, passive_worker.py | test_document_extraction.py, test_document_media.py |
| B27 | Check a PDF setup against a known document: words that must appear, their order, pages and tables | C++ | document_command.cpp | test_documents.cpp: `a_known_pdf_is_checked_against_what_it_must_hold` | document_acceptance.py | test_document_acceptance.py |
| B28 | Find the parts of a PDF page (text, title, table, picture, caption) with a layout model | C++ | page_models.cpp, page_inference.cpp, document_helper.cpp | test_page_models.cpp: `the_parts_a_layout_model_names_decide_what_a_page_says` | document_pipeline.py, document_models.py | test_document_models.py, test_document_pdf_ocr.py |
| B29 | Rebuild tables from a PDF page into rows and columns | C++ | page_models.cpp, page_inference.cpp, document_helper.cpp | test_page_models.cpp: `a_table_s_tags_become_rows_and_columns` | document_pipeline.py, document_models.py | test_document_models.py, test_document_pdf_ocr.py |
| B30 | Read scanned PDF pages with RapidOCR | C++ | page_models.cpp, page_inference.cpp, document_helper.cpp | test_page_models.cpp: `a_map_of_the_text_becomes_lines` | document_pipeline.py, document_models.py | test_document_models.py, test_document_pdf_ocr.py |
| B31 | Read scanned PDF pages with Tesseract, with page turning and boxes kept | C++ | ocr.cpp, page_models.cpp, document_helper.cpp | test_documents.cpp: `scanned_pages_are_read_with_their_boxes_whichever_way_up_they_are` | document_ocr.py, document_pipeline.py, document_models.py | test_document_models.py, test_document_pdf_ocr.py |
| B32 | Put PDF columns and blocks in reading order (right to left too), join PDF text with OCR and write out Markdown | C++ | pdf_layout.cpp | test_documents.cpp: `columns_are_read_whole_with_bands_across_the_page_in_place`; test_documents.cpp: `text_read_by_ocr_joins_the_pages_own` | document_order.py, document_pipeline.py | test_document_order.py, test_document_pdf_ocr.py |
| B33 | Pin the exact model files and package versions and run offline | C++ | documents.cpp | test_documents.cpp: `engine_files_are_the_ones_pinned` | documents.py, document_config.py, document_models.py | test_document_models.py, test_document_extraction.py |
| B34 | Turn PDF pages into pictures within size limits | C++ | raster.cpp, page_transcriber.cpp | test_vision.cpp: `a_scanned_pdf_is_written_out_by_one_model_and_checked_by_another` | page_renderer.py, page_render_worker.py, page_transcription_config.py | test_page_transcription.py, test_pdf_transcription_stage.py |
| B35 | Have a vision model write out each PDF page line by line, and a second model check every line | C++ | page_transcriber.cpp, vision.cpp | test_vision.cpp: `a_scanned_pdf_is_written_out_by_one_model_and_checked_by_another` | page_transcriber.py, page_transcription_types.py, page_transcription_config.py | test_page_transcription.py, test_pdf_transcription_stage.py |
| B36 | Use transcription always, or only when normal PDF reading fails, and keep both readings | C++ | question_documents.cpp | test_question.cpp: `a_question_reads_documents_scanned_pages_and_files_of_ones_own` | pdf_transcription.py, collector.py, loop.py | test_pdf_transcription_stage.py, test_pdf_transcription_corpus.py |
| B37 | Find the pictures and other media in an article or post | C++ | media.cpp, pictures.cpp, picture_ability.cpp, forum_reader.cpp | test_read.cpp: `srcset_is_read_as_browsers_read_it`; test_read.cpp: `the_best_declared_picture_is_taken_with_its_caption` | image_candidates.py, visual_config.py | test_responsive_visuals.py, test_visuals.py |
| B38 | Skip logos and icons and keep pictures whose caption or address holds wanted words | C++ | pictures.cpp | test_read.cpp: `logos_icons_and_page_furniture_are_left_out` | image_candidates.py, visual_config.py, visual_stage.py | test_responsive_visuals.py, test_visuals.py |
| B39 | Pick the best size from srcset, picture and lazy-loading attributes | C++ | pictures.cpp | test_read.cpp: `the_best_declared_picture_is_taken_with_its_caption` | responsive_images.py, responsive_config.py, image_candidates.py | test_responsive_visuals.py, test_visuals.py |
| B40 | Download the chosen pictures and store them once by content | C++ | media.cpp, picture_ability.cpp | test_media.cpp: `media_checks_actor_before_fetch_and_stores_from_magic_bytes` | visual_stage.py, fetch.py | test_fetch_route_conformance.py, test_http_fetch.py |
| B41 | Check a picture by decoding it: real type, size, animation and oversized-pixel bombs | C++ | raster.cpp, picture_words.cpp, picture_ability.cpp | test_fetching.cpp: `pictures_are_decoded_and_read_before_they_are_stored`; test_documents.cpp: `pictures_are_known_by_their_own_header` | image_worker.py, image_ocr.py | test_visuals.py, test_corpus_evidence.py |
| B42 | Read the words in a picture, with position and confidence, choosing OCR languages from the page's language | C++ | ocr.cpp, picture_words.cpp, picture_ability.cpp | test_vision.cpp: `the_words_of_a_picture_keep_their_place_and_follow_its_page_s_language` | image_ocr.py, visual_types.py | test_corpus_evidence.py, test_evidence_corpus.py |
| B43 | Keep only pictures that matter to the question, and have a vision model state what each shows by region, checked by a second model | C++ | picture_stage.cpp, vision.cpp | test_vision.cpp: `pictures_that_matter_are_read_stated_by_region_and_checked` | visual_model.py, visual_stage.py, visual_types.py, visual_config.py | test_corpus_evidence.py, test_visuals.py |
| B44 | Pass what was read in pictures on to answers and the research graph, tied to the picture region | C++ | picture_stage.cpp, graph_semantics.cpp | test_sources.cpp: `a_research_run_shows_the_words_of_a_picture_in_its_graph` | visual_evidence.py, visual_types.py | test_visual_evidence_graph.py, test_visual_collector_binding.py |
| B45 | Cut figures out of PDFs by their captions | C++ | picture_stage.cpp | test_vision.cpp: `figures_of_a_pdf_are_chosen_by_their_captions` | pdf_figures.py, pdf_figure_worker.py, pdf_figure_config.py | test_pdf_figures.py |
| B46 | Treat the same page under different tracking links as one address | C++ | copies.cpp, url.cpp | test_read.cpp: `tracking_links_are_one_address` | content_dedup.py, dedup_config.py | test_content_dedup.py |
| B47 | Spot the same text published at a different address, keep one main copy and list the others | C++ | copies.cpp | test_read.cpp: `one_main_copy_is_kept_and_the_others_are_named` | content_dedup.py, dedup_types.py, loop.py | test_content_dedup.py, test_browser_downloads.py |
| B48 | Spot near-identical text (reprints and light edits), but not when a number changed | C++ | copies.cpp | test_read.cpp: `near_copies_are_found_as_python_finds_them` | content_dedup.py | test_content_dedup.py |
| B49 | Notice when a page changed since it was last read | C++ | runner.cpp, state.cpp | test_runner.cpp: `changed_feed_dates_refresh_articles_with_unchanged_etags` | content_dedup.py, dedup_types.py | test_content_dedup.py |

### C. AI, research, graph and store

| | Capability | State | C++ file | C++ test | Python file | Python test |
|---|---|---|---|---|---|---|
| C1 | Call a private model server, or your own gateway on an approved HTTPS address, with pinned addresses, size and time limits and a bearer token | C++ | ai_client.cpp, service.cpp | test_search.cpp: `a_service_call_stays_within_its_addresses_sizes_and_time_and_follows_nothing`; test_ai.cpp: `a_model_service_is_read_strictly` | model_http.py, private_json.py, model_gateway_config.py, model_config.py | test_collector_model_http.py, test_private_json_methods.py |
| C2 | Bind four AI roles (planner, analyst, reviewer, judge) to separately configured servers and models, and insist that the reviewer differs | C++ | model_config.cpp, ai_role.cpp | test_ai.cpp: `the_four_roles_are_bound_to_servers_named_in_the_recipe` | model_config.py, model_client.py, collector.py | test_collector_model_http.py, test_visual_collector_binding.py |
| C3 | Build chat requests (temperature, output length, reasoning control, JSON mode or JSON schema) and check the reply envelope | C++ | ai_client.cpp, ai_prompt.cpp | test_ai.cpp: `every_kind_of_ai_call_is_the_call_the_python_core_makes` | model_client.py, model_types.py | test_completion_diagnostics.py, test_identity_automation.py |
| C4 | Hold the instruction texts for each AI job and pick the right version and add-ons | C++ | ai_texts.cpp, ai_prompt.cpp | test_ai.cpp: `instruction_texts_and_reply_shapes_are_the_python_cores_own` | model_client.py, judgment_types.py, semantic_types.py | test_document_reading.py, test_judgment_context.py |
| C5 | Force AI replies into strict shapes and refuse anything else | C++ | reply_shape.cpp, reply_rules.cpp | test_ai.cpp: `replies_are_held_to_their_shape_and_to_themselves` | model_client.py, model_types.py, research_types.py, semantic_types.py | test_identity_automation.py, test_served_models.py |
| C6 | Choose which bounded pieces of the kept pages the AI sees, and report what was left out | C++ | evidence.cpp | test_ai.cpp: `the_passages_shown_and_left_out_are_chosen_as_the_python_core_chooses` | evidence_context.py | test_content_dedup.py, test_pdf_transcription_stage.py |
| C7 | Turn citation numbers chosen by the AI into exact quotes from the page, and refuse a quote that isn't there | C++ | evidence.cpp, delegated_evidence.cpp, research_check.cpp | test_ai.cpp: `citation_numbers_become_the_pages_words_and_invented_ones_are_refused` | model_citations.py, research_types.py, research.py | test_intent_research.py, test_research_continuation.py |
| C8 | Retry a model or embedding server that is briefly busy | C++ | ai_client.cpp, service.cpp | test_ai.cpp: `a_busy_model_server_is_asked_again_until_the_wait_is_used_up` | model_retry.py | test_model_retry.py, test_fast_reader.py |
| C9 | Keep a full record of every AI call: request and reply digests, tokens, time, spans shown, spans left out, why refused | C++ | model_log.cpp, ai_role.cpp | test_ai.cpp: `a_dropped_call_and_a_cancelled_one_leave_their_record` | model_types.py, model_client.py, embedding_types.py | test_completion_diagnostics.py, test_identity_automation.py |
| C10 | Count what a run has used and log every step in order | C++ | run_journal.cpp, run_steps.cpp | test_collect.cpp: `a_run_by_the_questions_own_vector_is_the_python_cores_row_by_row` | spend.py, ledger.py, models.py | test_run_spend.py, test_served_models.py |
| C11 | Start from a question and starting pages, then follow the most promising links first, within a depth and host limit | C++ | collect.cpp, question.cpp | test_question.cpp: `a_question_is_followed_through_a_site_within_its_rules` | loop.py, models.py | test_served_models.py, test_browser_downloads.py |
| C12 | Rank a page's links by words shared with the question and by meaning | C++ | scoring.cpp | test_collect.cpp: `a_run_by_the_questions_own_vector_is_the_python_cores_row_by_row`; test_collect.cpp: `sums_are_exact_and_links_match_by_any_word` | semantic_scoring.py, scoring.py, scoring_types.py, scoring_config.py | test_embedding_scoring.py, test_run_encoding.py |
| C13 | Stop by itself when nothing new turns up, or when the judge says the pages are enough | C++ | collect.cpp | test_collect.cpp: `a_run_by_pinned_vectors_stops_when_nothing_new_turns_up_like_python` | loop.py, research.py, research_config.py, model_client.py | test_research_languages.py, test_research_reuse.py |
| C14 | Have an AI read each page: grade it, say what it adds, name who is in it, and suggest links and searches to follow | C++ | judgment.cpp, ai_role.cpp | test_collect.cpp: `a_run_judged_on_passages_is_the_python_cores_row_by_row` | loop.py, model_client.py, models.py, research_types.py | test_served_models.py, test_document_reading.py |
| C15 | Judge a long page on its best-matching passages instead of its beginning | C++ | judgment.cpp | test_collect.cpp: `passages_are_chosen_best_first_and_a_reading_never_drops_a_page` | judgment_context.py, judgment_layout.py, judgment_types.py, judgment_validation.py | test_judgment_context.py, test_source_first_judgment.py |
| C16 | Turn text into vectors through an embedding server, in batches, with checks on size, count, order and dimensions | C++ | ai_client.cpp | test_ai.cpp: `texts_become_vectors_in_their_own_order_or_the_batch_is_refused` | embedding.py, embedding_types.py, model_config.py | test_embedding_scoring.py, test_encoding_reconciliation.py |
| C17 | Score each page by comparing its passage vectors with the question, or with a fixed set of reference vectors | C++ | scoring.cpp | test_collect.cpp: `a_run_by_pinned_vectors_stops_when_nothing_new_turns_up_like_python` | semantic_scoring.py, scoring.py, scoring_types.py, scoring_config.py | test_embedding_scoring.py, test_run_encoding.py |
| C18 | Pick up scoring after a stop without paying for the same vectors again | C++ | run_vectors.cpp | test_collect.cpp: `a_run_with_kept_vectors_is_the_python_cores_and_reads_them_after_a_stop` | semantic_scoring.py, run_encoding.py, run_encoding_types.py | test_run_encoding.py, test_embedding_scoring.py |
| C19 | Read one recipe and wire up every part of a research run, refusing combinations that don't work | C++ | research_recipe.cpp, research_command.cpp, profiles.cpp | test_research_command.cpp: `a_job_whose_parts_do_not_fit_is_refused_before_anything_is_asked`; test_profiles.cpp: `profile_catalog_composes_and_versions_sites_across_three_modes` | collector.py, config.py, research_config.py | test_collector.py, test_collector_command.py |
| C20 | Break a question into sub-questions and searches, in each language you ask for, and re-plan each round | C++ | research.cpp | test_research.cpp: `a_research_run_whose_answer_is_refused_once_is_the_python_cores_row_by_row` | research.py, research_types.py, model_client.py | test_research_languages.py, test_research_reuse.py |
| C21 | Admit new sites found by search within allowed, denied and maximum-host rules | C++ | research.cpp, collect_scope.cpp | test_research_command.cpp: `a_run_reads_only_the_configured_sites_when_told_to_and_ends_when_its_planner_fails` | research.py, research_config.py | test_intent_research.py, test_research_continuation.py |
| C22 | Run rounds of plan, search, collect and check until answered or nothing new turns up, and return one full result | C++ | research.cpp | test_research_command.cpp: `a_research_job_runs_from_its_files_to_a_sealed_answer` | research.py, research_types.py | test_intent_research.py, test_research_continuation.py |
| C23 | Search for pages that cite a page already kept | C++ | research.cpp, references.cpp | test_research.cpp: `a_research_run_that_looks_for_citing_pages_and_keeps_a_graph_is_the_python_cores` | research.py, query_work.py | test_intent_research.py, test_research_continuation.py |
| C24 | Decide which sub-questions are answered, then write an answer in which every claim has a quote | C++ | research.cpp, ai_role.cpp | test_research.cpp: `a_research_run_whose_answer_is_refused_once_is_the_python_cores_row_by_row` | research.py, research_types.py, model_client.py | test_research_languages.py, test_research_reuse.py |
| C25 | Have a second AI check every claim before the answer is accepted | C++ | research.cpp, ai_role.cpp | test_research_command.cpp: `a_research_run_whose_answers_are_always_refused_still_ends` | research.py, research_types.py, model_client.py | test_research_languages.py, test_research_reuse.py |
| C26 | Re-check a finished run from its own records | C++ | research_check.cpp | test_research.cpp: `the_check_of_a_result_notices_all_that_follows_from_its_pages_and_log` | models.py, research_types.py, judgment_validation.py, scoring_validation.py | test_served_models.py, test_embedding_scoring.py |
| C27 | Pause after a round and carry on later | C++ | research_command.cpp | test_research_command.cpp: `a_research_job_that_pauses_after_a_round_goes_on_from_its_checkpoint` | continuation.py, continuation_config.py, session_state.py | test_research_continuation.py, test_command_continuation.py |
| C28 | Record each search before sending it, so a crash never loses or repeats one unnoticed | C++ | search_history.cpp | test_records.cpp: `a_search_whose_answer_never_came_is_asked_again_under_its_first_number` | query_work.py, query_work_types.py | test_query_boundary_repairs.py, test_query_control_recovery.py |
| C29 | Write and save a graph of the question, searches, sources and pages, with your own roles and relations | C++ | graph.cpp, graph_records.cpp | test_graph.cpp: `a_graph_is_saved_byte_for_byte_as_the_python_core_saves_it` | graph.py, graph_types.py, research.py, loop.py | test_pdf_transcription_graph.py, test_research_graph.py |
| C30 | Put scanned-PDF text and image findings in the graph with their page or region | C++ | graph.cpp, picture_stage.cpp | test_sources.cpp: `a_research_run_shows_the_words_of_a_picture_in_its_graph` | graph_types.py, graph.py, visual_evidence.py | test_visual_evidence_graph.py, test_pdf_transcription_graph.py |
| C31 | Have an AI pull named people, bodies, places and stated relations from each page, tied to the exact words | C++ | graph_jobs.cpp, graph_semantics.cpp | test_graph.cpp: `graph_jobs_match_the_python_core` | semantic_graph.py, semantic_types.py, semantic_contract.py, model_client.py | test_semantic_graph.py, test_graph_bound_semantics.py |
| C32 | Spend extraction only on the passages closest to the question, and record gaps when a passage fails | C++ | graph_semantics.cpp | test_graph.cpp: `extraction_goes_to_the_passages_closest_to_the_question` | semantic_selection.py, semantic_selection_types.py, judgment_context.py, semantic_recovery.py | test_semantic_selection.py, test_judgment_context.py |
| C33 | Have a second AI check each extracted name and relation, and list what was missed | C++ | graph_semantics.cpp | test_graph.cpp: `every_review_request_is_measured_before_the_first_is_sent` | semantic_verification.py, semantic_grounding.py, semantic_batching.py, semantic_quotes.py | test_compact_semantic_quotes.py, test_semantic_quote_selection.py |
| C34 | Let the next plan use the graph: known names, relations and gaps | C++ | graph_planning.cpp | test_research.cpp: `a_research_run_that_begins_from_kept_pages_and_reads_names_from_them_is_the_python_cores` | graph_planning.py, graph_planning_types.py | test_graph_planning.py, test_identity_automation.py |
| C35 | Point out names that may be the same, and claims that conflict, as questions to research | C++ | graph_planning.cpp | test_graph.cpp: `logs_and_planning_views_that_were_changed_are_refused` | identity_planning.py, identity_planning_types.py, identity_selection.py | test_identity_planning.py |
| C36 | Record a reviewed decision that two names are the same or not, reversible and valid for given dates | C++ | graph_identity.cpp | test_graph.cpp: `a_decision_about_names_needs_its_evidence_and_never_contradicts_another` | identity_resolution.py, graph.py, graph_types.py | test_identity_resolution.py, test_pdf_transcription_graph.py |
| C37 | Have AIs propose and separately review same-person decisions | C++ | graph_identity.cpp | test_graph.cpp: `an_ai_decision_about_names_needs_the_log_of_its_calls` | identity_automation.py, identity_automation_types.py, model_client.py | test_identity_automation.py, test_run_spend.py |
| C38 | Keep collected pages, their passages and vectors in a store that survives between runs, without paying twice for a vector | C++ | corpus.cpp, corpus_records.cpp | test_store.cpp: `pages_are_kept_here_byte_for_byte_as_python_keeps_them`; test_store.cpp: `what_was_paid_for_before_a_failure_is_not_paid_for_again` | corpus.py, corpus_storage.py, corpus_types.py, corpus_config.py | test_evidence_corpus.py, test_pdf_transcription_corpus.py |
| C39 | Find stored passages by meaning | C++ | retrieval.cpp, corpus.cpp | test_store.cpp: `a_store_made_in_python_gives_the_same_answers_here` | corpus_index.py, corpus.py | test_command_corpus.py, test_evidence_corpus.py |
| C40 | Find stored passages by words in any script, and merge that ranking with the meaning ranking | C++ | retrieval.cpp, corpus.cpp | test_store.cpp: `words_are_split_for_search_as_in_python` | retrieval.py, corpus.py | test_hybrid_retrieval.py, test_command_corpus.py |
| C41 | Re-rank passages with a local relevance model (ONNX) | C++ | rerank.cpp, local_rerank.cpp, store_command.cpp | test_store.cpp: `native_rank_policy_preview_preserves_files_and_budgets_and_requires_approval`; test_store.cpp: `a_store_that_re_ranks_says_which_library_it_lacks_and_spends_nothing` | onnx_reranking.py, reranking_worker.py, offline_reranking.py, reranking_types.py | test_onnx_reranking.py, test_offline_reranking.py |
| C42 | Re-rank passages with a local relevance model (PyTorch files) | C++ | rerank.cpp, local_rerank.cpp, safetensors.cpp, store_command.cpp | test_store.cpp: `native_rank_policy_preview_preserves_files_and_budgets_and_requires_approval`; test_store.cpp: `a_store_that_re_ranks_says_which_library_it_lacks_and_spends_nothing` | reranking_worker.py, offline_reranking.py, reranking_config.py | test_offline_reranking.py, test_onnx_reranking.py |
| C43 | Tie each re-ranking to the run's log and limits, and never repeat one with an unknown outcome | C++ | rerank_run.cpp, local_rerank.cpp | test_store.cpp: `a_re_ranking_is_in_the_runs_log_before_the_model_is_asked` | research_reranking.py, research_reranking_types.py | test_research_reranking.py, test_run_spend.py |
| C44 | Answer from pages kept in earlier runs before looking for new ones | C++ | recall.cpp | test_store.cpp: `a_question_is_answered_from_whole_kept_pages_of_unknown_age` | research_reuse.py, research_reuse_config.py, research.py, retained_graph.py | test_research_reuse.py, test_research_reranking.py |
| C45 | Use the store as a search service that suggests pages to fetch again | C++ | recall.cpp, search.cpp | test_store.cpp: `kept_pages_are_suggested_as_the_python_store_search_does` | corpus_search.py, corpus_search_config.py, corpus_search_wire.py | test_corpus_search.py, test_hybrid_retrieval.py |

### D. Watches, service, delivery and records

| | Capability | State | C++ file | C++ test | Python file | Python test |
|---|---|---|---|---|---|---|
| D1 | Check watch files offline before using them | C++ | main.cpp, spec.cpp, registry.hpp, reader.cpp, profiles.cpp, try.cpp, recipe_policy.cpp, watch_format.cpp | test_core.cpp: `spec_refuses_what_the_python_core_refuses`; test_core.cpp: `ability_plans_check_requirements_and_use_engine_order`; test_profiles.cpp: `profile_catalog_migration_preserves_existing_watch_digest`; test_profiles.cpp: `profile_catalog_examples_cover_every_registered_reader_and_ability`; test_profiles.cpp: `reader_matrix_reports_registered_dependencies_and_native_worker_fallback` | watch_command.py, watch_types.py | test_watch.py |
| D2 | Run named watches once, now | C++ | main.cpp, runner.cpp | test_watch.cpp: `a_run_s_files_survive_a_stop_and_a_reused_run_id` | watch_command.py, watch.py | test_watch.py |
| D3 | Keep running every watch in a folder on its schedule, picking up added, changed and removed files | C++ | standing.cpp, main.cpp | test_watch.cpp: `serve_takes_up_a_changed_file_at_its_next_look` | watch_command.py, watch.py | test_watch.py |
| D4 | Five-field schedule times in any time zone | C++ | schedule.cpp | test_core.cpp: `cron_fires_like_the_python_schedule` | watch_schedule.py | test_watch.py |
| D5 | Read the watch file format, with the same fields, defaults, checks and digest | C++ | spec.cpp, registry.hpp, watch_format.cpp, reader.cpp | test_core.cpp: `spec_digest_is_the_python_digest`; test_profiles.cpp: `reader_matrix_watch_three_preserves_reader_settings_and_policies` | watch_types.py, identifiers.py | test_watch.py, test_refusal_detail.py |
| D6 | Write items under any record source name | C++ | item.cpp, record_contract.cpp, item_evidence.cpp | test_watch.cpp: `only_known_source_names_are_delivered_unless_asked` | watch_types.py | test_watch.py |
| D7 | Find new items from list pages, feeds, single pages, index files and records documents, with catch-up and backfill | C++ | runner.cpp, page_collector.cpp, index.cpp, rows_reader.cpp, reader.cpp, reader_policy.cpp, profiles.cpp, runner_discovery.cpp, page_frontier.cpp, owner_post_reader.cpp, video_reader.cpp | test_runner.cpp: `discovery_checkpoints_wait_until_capped_candidates_are_processed`; test_profiles.cpp: `reader_matrix_preserves_mode_boundaries` | watch.py | test_watch.py |
| D8 | Collect only what is new or changed: stable ids, versions, conditional requests, timed re-reads | C++ | runner.cpp, revisit.hpp, state.cpp, page_revisits.cpp, comments.cpp, thread_comments.cpp, video_comments.cpp, article_comments.cpp, item_evidence.cpp | test_runner.cpp: `records_revisit_completed_bytes_after_a_partial_change_and_after_a_recipe_change`; test_sources.cpp: `one_page_collector_keeps_standing_mission_and_research_reads_independent`; test_runner.cpp: `revisit_distinguishes_late_items_from_completed_comment_scans`; test_runner.cpp: `youtube_comment_visits_use_channel_priority_and_oldest_due_before_spending_delivery_room`; test_core.cpp: `retained_publisher_comment_scans_have_independent_due_times`; test_core.cpp: `naver_html_comments_keep_links_to_distinct_sections`; test_sources.cpp: `adaptive_revisit_tracks_successful_observations_and_resets_on_edits`; test_sources.cpp: `depth_single_slot_revisits_an_edit_while_draining_backlog_and_fresh_articles` | watch.py, watch_state.py | test_watch.py |
| D9 | Remember state across runs in one private file, and take over the Python file | C++ | state.cpp, reader_layout.cpp, state_handoff.cpp | test_core.cpp: `a_corrupt_state_database_refuses_during_initialization`; test_core.cpp: `reader_layout_preflight_reads_old_post_and_video_queues_without_changing_the_file` | watch_state.py, private_database.py | test_private_database.py, test_watch.py |
| D10 | Pace each host: random gaps, one request at a time, hourly limit, back-off, Retry-After | C++ | pace.cpp | test_core.cpp: `pace_caps_cools_persists_and_defers` | watch_pace.py | test_watch.py |
| D11 | Obey robots rules, or read past them under a recorded owner decision | C++ | policy.cpp, reader_policy.cpp | test_watch.cpp: `a_recipe_s_own_robots_override_is_recorded_on_the_item`; test_runner.cpp: `robots_are_obeyed_where_the_decision_says_obey`; test_runner.cpp: `board_conversation_and_posts_record_the_user_agent_that_was_sent` | watch.py, watch_types.py, watch_command.py | test_watch.py |
| D12 | Record blocks, logins and paywalls, and leave the host alone for a set time | C++ | runner.cpp, pace.cpp | test_runner.cpp: `a_block_is_recorded_and_held_never_bypassed` | watch.py, watch_pace.py | test_watch.py |
| D13 | Fetch with a browser's TLS and headers, public addresses only, size and redirect limits, declared cookies | C++ | fetch.cpp | test_fetching.cpp: `headers_kinds_of_file_and_ports_have_limits`; test_core.cpp: `public_address_guard` | watch_fetch.py | test_watch.py |
| D14 | When a site is blocked, ask a grounded search and read the other sites it cites | C++ | runner.cpp | test_reach.cpp: `a_blocked_site_is_searched_for_without_the_worker` | watch.py, watch_command.py | test_watch.py |
| D15 | Ask for one bounded read of named pages or lists right now | C++ | control.cpp, main.cpp, article_comments.cpp, recipe_policy.cpp, service_capabilities.cpp | test_runner.cpp: `watch_request_keeps_its_item_budget_when_the_process_reopens_state`; test_sources.cpp: `inline_comments_resume_and_revisit_independently_of_article_versions` | watch_request.py | test_watch.py |
| D16 | Drop a request file in a folder, or run one request file from the command line | C++ | watch_files.cpp | test_watch.cpp: `a_folder_is_read_by_watch_and_a_file_that_does_not_load_is_named` | watch_command.py, watch_request.py | test_watch.py |
| D17 | Per-run receipts: counts by site and host, refusals with reasons, robots overrides | C++ | runner.cpp, run_context.hpp, coverage.cpp, sink.cpp, run_reports.cpp, delegated_evidence.cpp, item_evidence.cpp, messages_reader.cpp | test_watch.cpp: `a_recipe_s_own_robots_override_is_recorded_on_the_item`; test_profiles.cpp: `coverage_bounds_redaction_and_checkpoint_merge`; test_profiles.cpp: `coverage_uses_recorded_research_limits_without_exposing_ledger_text`; test_sources.cpp: `depth_interrupted_walk_matches_control_and_sitemap_cycles_end`; test_sources.cpp: `application_chromium_recycled_originals_across_profiles`; test_runner.cpp: `public_archive_diagnostics_identify_the_configured_reader` | watch_types.py, watch_sink.py | test_watch.py |
| D18 | Write results as plain JSON lines, one file per watch and run (ghimera.watch-item/1) | C++ | watch_files.cpp | test_watch.cpp: `a_watch_item_and_an_external_item_hold_the_same_record` | watch_sink.py, watch_types.py | test_watch.py |
| D19 | Run parser helpers in a pool of locked-down child processes | C++ | worker.cpp | test_service.cpp: `helper_processes_run_side_by_side_from_a_pinned_copy_and_without_the_collectors_secrets` | passive_worker.py, persistent_worker.py, owned_worker.py, worker_package.py | test_worker_package.py, test_fast_reader.py |
| D20 | The Python helper that C++ calls: PDF text, language, grounded search, page rendering, documents, a person's open browser | C++ | documents.cpp, language.cpp, search.cpp, sealed_browser.cpp, attended.cpp, run_tools.cpp, worker.cpp | test_documents.cpp: `a_watch_reads_pdf_and_word_files_without_python`; test_language.cpp: `all_candidate_languages_are_selectable_and_low_evidence_is_inconclusive`; test_reach.cpp: `search_goes_straight_to_the_engines_when_they_are_given`; test_browser_real.cpp: `chromium_runs_a_pages_scripts_with_no_network_of_its_own`; test_browser_real.cpp: `chromium_kept_open_gives_pages_files_and_next_pages`; test_stream.cpp: `worker_waiting_calls_expire_without_interrupting_the_active_worker` | native_worker.py | test_native_worker.py, test_release_metadata.py |
| D21 | One fixed list of refusal reasons with safe detail text, and refusal of old removed settings by name | C++ | refusals.cpp | test_service.cpp: `refusals_come_from_one_list_and_removed_settings_are_named` | refusals.py, removed_ceilings.py, response.py | test_ahmia.py, test_attended_browser.py |
| D22 | Swap in your own judge, encoder, extractor or test doubles | C++ | ai.hpp, scoring.hpp, stages.hpp | test_collect.cpp: `pages_are_read_side_by_side_within_the_set_numbers_and_each_only_once` | ports.py, doubles.py | test_browser_downloads.py, test_browser_guarded_collection.py |
| D23 | Run one research question from a job file and seal the full result (ghimera --job) | C++ | research_command.cpp, runner_pages.cpp, research_check.cpp, delegated_evidence.cpp | test_research_command.cpp: `a_research_job_runs_from_its_files_to_a_sealed_answer`; test_sources.cpp: `research_job_persists_inline_comments_in_the_verified_document` | command.py, identifiers.py, result_archive.py | test_collector_command.py, test_command_continuation.py |
| D24 | Add a finished run to the evidence library, retry only that step, and search the library through the service (POST /corpus/query) | C++ | result_archive.cpp, research_service.cpp | test_research_command.cpp: `a_finished_run_is_added_to_a_store_and_only_that_step_is_tried_again` | command_corpus.py, persistent_collector.py, delivery_collector.py, collection_service.py | test_command_corpus.py, test_collection_service.py |
| D25 | Run several research jobs at once, with limits on jobs and on each stage's parallel work | C++ | research_service.cpp, control.cpp | test_service.cpp: `each_kind_of_step_has_its_own_places`; test_research_service.cpp: `profile_research_admission_is_bounded_and_replayable_after_restart` | collection_service.py, execution.py | test_collection_service.py, test_execution.py |
| D26 | Give each model, encoder and signed-in source its secret by environment variable name | C++ | credentials.cpp | test_service.cpp: `secrets_are_bound_by_the_name_of_their_variable` | command.py | test_collector_command.py, test_command_continuation.py |
| D27 | A private local API to start and watch collection | C++ | private_api.cpp, control.cpp, operations.cpp, triggers.cpp, delegation.cpp, delegated_jobs.cpp | test_service.cpp: `the_private_listener_answers_only_its_own_token`; test_profiles.cpp: `profile_trigger_refusals_and_slot_accounting`; test_profiles.cpp: `profile_trigger_release_needs_a_matching_forget_receipt`; test_profiles.cpp: `delegation_requires_independent_review_and_only_narrows`; test_profiles.cpp: `delegation_retirement_requires_a_terminal_decision_and_bound_run` | service_command.py, collection_service.py | test_collection_service.py, test_interface_recovery_composition.py |
| D28 | Submit a research question to the service (POST /runs) | C++ | research_service.cpp, profiles.cpp, profile_reader.cpp, delegation.cpp, delegated_evidence.cpp | test_research_service.cpp: `a_question_sent_to_the_service_is_run_round_by_round_and_its_result_sealed`; test_research_service.cpp: `profile_research_admission_is_bounded_and_replayable_after_restart`; test_profiles.cpp: `delegation_requires_independent_review_and_only_narrows` | collection_service.py, service_command.py | test_collection_service.py, test_interface_recovery_composition.py |
| D29 | See one run's status and cancel it (GET /runs/{id}, POST /runs/{id}/cancel) | C++ | research_service.cpp | test_research_service.cpp: `a_run_in_the_service_pauses_resumes_and_is_cancelled` | collection_service.py, service_command.py | test_collection_service.py, test_interface_recovery_composition.py |
| D30 | Pause and resume a run (POST /runs/{id}/pause, /resume) | C++ | research_service.cpp | test_research_service.cpp: `a_run_in_the_service_pauses_resumes_and_is_cancelled` | collection_service.py | test_collection_service.py, test_acquisition_interfaces.py |
| D31 | Health and full settings report (GET /health, GET /manifest) | C++ | service_settings.cpp, main.cpp, research_service.cpp, service_capabilities.cpp | test_research_service.cpp: `settings_of_the_research_service_that_do_not_fit_are_refused`; test_research_service.cpp: `profile_research_admission_is_bounded_and_replayable_after_restart` | collection_service.py, service_command.py | test_collection_service.py, test_interface_recovery_composition.py |
| D32 | After a crash, hold interrupted jobs or continue them from saved evidence | C++ | research_service.cpp, triggers.cpp, delegated_jobs.cpp, rows_reader.cpp, bulk.cpp, artifact_store.cpp, transfer_prefix.hpp, maintenance.cpp, recovery_bundle.cpp, publication_retirement.cpp, reader_layout.cpp | test_artifacts.cpp: `artifact_bulk_commits_verified_prefix_and_resumes_without_duplicates`; test_research_service.cpp: `a_run_cut_off_with_the_service_goes_on_by_itself_while_attempts_and_settings_allow`; test_profiles.cpp: `profile_trigger_transactions_deduplicate_and_adopt_a_research_manifest`; test_profiles.cpp: `delegation_cost_and_evidence_remain_bound_after_rollback_and_substitution` | collection_service.py | test_collection_service.py, test_acquisition_interfaces.py |
| D33 | Durable delivery queue that survives restarts | C++ | delivery.cpp, publication_queue.cpp, publication_worker.cpp, delivery_checkpoint.cpp | test_delivery.cpp: `a_queued_result_survives_a_restart_and_is_dropped_only_after_a_fresh_look_at_its_copy`; test_publication.cpp: `publication_atomic_queue_admission_pressure_and_reconciliation` | delivery_outbox.py, delivery_storage.py, delivery_config.py, delivery_types.py | test_delivery_outbox.py, test_delivery_retention.py |
| D34 | Retry rules for failed deliveries | C++ | delivery.cpp | test_delivery.cpp: `a_failed_delivery_waits_and_stops_at_its_limit_of_tries` | delivery_outbox.py, delivery_config.py, delivery_storage.py | test_delivery_retention.py, test_collection_service.py |
| D35 | A separate delivery program that works on its own and reports health lines (ghimera-delivery) | C++ | delivery_command.cpp, delivery_worker.cpp, publication_worker.cpp, publication_command.cpp | test_delivery.cpp: `the_delivery_program_makes_its_stores_delivers_and_reports`; test_publication.cpp: `publication_worker_readback_is_idempotent_and_refuses_lost_or_damaged_receipts` | delivery_command.py, delivery_worker.py | test_delivery_worker.py, test_delivery_retention.py |
| D36 | Remove delivered results by age and shrink the store | C++ | delivery.cpp, publication_retention.cpp, publication_archive.cpp, publication_retirement.cpp | test_delivery.cpp: `removal_by_age_counts_from_the_acknowledgement_and_keeps_the_record`; test_publication.cpp: `publication_archive_requires_separate_explicit_scope` | delivery_worker.py, delivery_outbox.py, delivery_storage.py | test_delivery_retention.py, test_collection_service.py |
| D37 | Deliver into a private results store on this machine | C++ | delivery_sinks.cpp, private_store.cpp | test_delivery.cpp: `a_destination_is_believed_only_when_it_shows_the_exact_result` | directory_delivery.py | test_collection_service.py, test_delivery_retention.py |
| D38 | Deliver to another machine over HTTP (PUT and GET /<delivery id>) | C++ | delivery_sinks.cpp, delivery.cpp, delivery_command.cpp | test_delivery.cpp: `remote_delivery_reads_the_destinations_answer_as_the_python_version_does`; test_delivery.cpp: `delivery_reconciliation_reads_an_independent_ledger_without_resending` | remote_delivery.py, private_json.py, private_service_config.py | test_private_json_methods.py, test_model_gateway.py |
| D39 | Receive deliveries from another collector (GET and PUT /deliveries/{id}) | C++ | private_api.cpp, delivery_command.cpp | test_delivery.cpp: `a_result_crosses_to_another_collector_over_http_and_only_with_its_token` | service_command.py, directory_delivery.py | test_collection_service.py, test_interface_recovery_composition.py |
| D40 | Tamper-evident log of every step of a run, with a check command | C++ | run_journal.cpp, run_log.cpp | test_records.cpp: `a_run_log_is_chained_sealed_and_checked` | journal.py, journal_config.py, journal_types.py | test_run_journal.py, test_embedding_scoring.py |
| D41 | Keep every fetched original before processing, and never fetch it twice after a crash | C++ | source_work.cpp, publication_archive.cpp, publication_audit.cpp | test_records.cpp: `a_page_that_came_before_a_crash_is_not_asked_for_again`; test_publication.cpp: `publication_codec_restores_precise_original_records` | source_work.py, source_work_config.py, source_work_types.py, source_frontier.py | test_local_source_work.py, test_retained_source_work.py |
| D42 | Continue a stopped research run at a model or search answer already received | C++ | research.cpp, model_log.cpp, search_history.cpp | test_research.cpp: `a_research_run_cut_off_at_any_contact_goes_on_and_ends_the_same` | research_recovery_store.py, research_recovery_types.py, research_recovery_config.py | test_research_recovery_store.py, test_query_control_recovery.py |
| D43 | Continue a stopped run inside one source: after fetch, during reading, or after it finished | C++ | source_work.cpp, runner_pages.cpp, profile_reader.cpp, research_check.cpp | test_sources.cpp: `a_page_that_came_before_a_stop_is_read_from_its_bytes`; test_sources.cpp: `research_keeps_mapped_comments_separate_and_replays_without_network`; test_sources.cpp: `shared_research_readers_parse_and_replay_original_bytes`; test_sources.cpp: `shared_research_readers_keep_verified_record_relationships` | source_completion.py, source_processing.py, source_processing_work.py, source_processing_validation.py | test_source_processing_interfaces.py, test_source_processing_recovery.py |
| D44 | Log every model call before it is sent, hold when the outcome is unknown, and reuse saved answers | C++ | model_log.cpp | test_records.cpp: `a_model_call_is_on_disk_before_it_is_sent_and_its_answer_is_read_not_asked_again` | model_work.py, model_work_types.py | test_model_work.py, test_command_corpus.py |
| D45 | Let a person decide what to do about a model call with an unknown outcome | C++ | model_log.cpp | test_records.cpp: `a_person_gives_an_unknown_call_up_and_allows_one_new_attempt` | model_reconciliation.py, model_reconciliation_types.py, collection_service.py, service_command.py | test_service_model_reconciliation.py, test_collection_service.py |
| D46 | Log text-encoding calls, replay saved vectors, and let a person release an uncertain call | C++ | run_vectors.cpp | test_records.cpp: `a_runs_vectors_are_paid_for_once` | run_encoding.py, run_encoding_types.py, encoding_reconciliation.py | test_run_encoding.py, test_encoding_reconciliation.py |
| D47 | Keep search answers per run, count calls per provider, and change provider order when a search stops finding new pages | C++ | search_history.cpp | test_records.cpp: `search_answers_are_kept_and_read_again_and_calls_are_counted_by_engine`; test_search.cpp: `a_question_whose_answers_dry_up_starts_with_another_engine` | search_history.py | test_discovery_router.py, test_research_reranking.py |
