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

## Choose how to run it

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
See [site promotion](COLLECTION-API.md#promote-a-mission-site). Watch-triggered missions
and standalone site profiles are planned extensions.

## When a format needs code

| Change | Starting point |
|---|---|
| Interpret a listing, feed or article | `PageCollector` and the parser in `pages.hpp` |
| Change how a listing link becomes a candidate | `PageNavigation` |
| Interpret a structured file or API | `RowsReader`, `DocumentReader` or `ApiReader` |
| Determine whether an item is due | `Revisit` |

A new structured reader implements `SiteReader::read(Visit&, const Seed&)` and registers
its factory in `reader.cpp`. The runner reuses one instance per seed kind within a site run.
Use `Visit::get` or `Visit::ask` so policy and pacing still apply. Use `Visit::keep` with
its transaction callback for progress that must be saved with a row. Record a document
validator only after the corresponding projection completes.

A new seed kind also needs schema validation, canonical serialization, native capability
admission and routing. Check both the listing queue in `Runner::candidates` and the
reader dispatch in `Runner::site` to keep each seed on exactly one path. Add new translation
units to the native build. Keep format names independent of the deployment.

## Prove the change

Use synthetic pages and a controlled clock. Verify the first read, unchanged response,
changed version, refusal and interrupted restart. Exercise mixed seeds under a shared
allowance. For page changes, start with the three-workflow case in `test_sources.cpp`.
Check that a mission leaves the next standing revisit due.

Run `scripts/verify.sh fast` during development and `scripts/verify.sh native` before
merging. Compare `scripts/verify.sh bench` on the same hardware with no other builds
running. Update the [capability inventory](../NEXT-STEPS.md#the-192-capabilities)
when adding or moving behavior.
