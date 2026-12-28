# One site, three execution modes

A site describes how to read a source. A profile selects sites and defines when
or why to run. A trigger connects one standing observation to one approved
mission. The [example catalog](../examples/profiles.toml) uses the same port
notice and comment mapping for all three modes. Its triggers are disabled.

| Mode | Execution | State and evidence |
|---|---|---|
| `standing` | Cron schedule, optional immediate run | Stable watch identity, item versions, revisits and normal delivery |
| `mission` | One bounded acquisition over configured seeds | Private collection ID, deadline, request counter and private delivery |
| `research` | A fixed question, seeds, planning, discovery and synthesis | Research job, journal, checkpoints, verified result and configured handoff |

The [operations guide](OPERATIONS.md) covers guided setup, previews, live
activation and rollback. The [reader examples](../examples/readers.toml)
cover each registered seed type.

## Define and check

```sh
ghimera-native profiles check examples/profiles.toml
ghimera-native profiles preview examples/profiles.toml
```

Both commands validate offline and print the effective routes, limits and
revisions. They do not fetch pages. The service checks deployment policy too.

- Set `schema = "ghimera.profiles/1"`. Use one `[sites.NAME]` table per site.
  Its name supplies `site_id`. The other fields use the [native reader
  format](READERS.md), including hosts, seeds, navigation, extraction, access
  requirements and optional abilities. Each site must appear in a profile.
- Under `[profiles.NAME]`, set `mode`, `record_source` and an ordered
  `sites` list. Each profile has one record source. Use separate profiles
  for sources that require different delivery or authorization rules.
  The profile name supplies defaults for `title` and `watch_id`.
- A standing profile needs a five-field `schedule`. Use
  `options.schedule_timezone` to change the UTC default. Watch and bounded
  profiles can put other native root settings under `options`. Route, Tor and
  user-agent settings belong on the site. Each override may only reduce
  `max_items_per_run` or `max_pages_per_run` for a selected site.
- Bounded profiles require `limits.max_requests` from 1 to 10,000 and
  `limits.max_seconds` from 1 to 86,400. Scheduled revisits stay with watches.
  If a notification reliably precedes the public update, set
  `limits.source_ready_delay_ms` to the measured lag plus a small margin.
  A value of `95` holds the initial acquisition for 95 ms from admission.
  The field is optional, defaults to zero, cannot exceed 60,000 and must
  leave time in the original deadline. A waiting mission occupies queue
  capacity and uses no worker or request. Check `waiting_for` and
  `source_ready_at` at `GET /v1/operations/JOB`. Restart retains the
  original time. Direct mission configurations accept the same field
  beside `max_seconds`. For notices sent after publication leave it unset.
  A fixed offset cannot guarantee that an unpredictable source has changed.
- Research requires `intent` and limits for `max_questions`,
  `max_queries_per_round` and `max_pages_per_round`. Set `languages` as
  needed. Each ceiling must fit the operator's research recipe. Its model,
  search, transport, recovery, source decisions and other limits remain in force.
  Research uses its own round budgets. A mapped research response also
  observes the site item cap.

Use explicit, nonoverlapping hosts for research. One site may name multiple
hosts. Shared readers accept selectors for body, title, author and published
date, plus drop, language and timezone. Inline comments, media positions and
navigation rules are optional. The [compatibility table](OPERATIONS.md#research-coverage)
describes additional formats and their service requirements.
The service builds a `configured_only` policy for the selected hosts, checks
the existing host policy, installs the extraction mappings and seeds the question
with the configured URLs. An event supplies no new URLs, instructions or credentials.
The ordinary research service continues to support its existing recipes.
For a separate comments endpoint, metered API, channel or stream, add an
[approved delegation](DELEGATION.md) between a research profile and a
bounded collection template. The [disabled example](../examples/delegation.toml)
also shows how a standing watch uses the same site independently.

## Historical and file profiles

Use [artifacts.toml](../examples/artifacts.toml) for an independent live
site, historical watch, bounded backfill and disabled research binding.
Review the [storage and disclosure requirements](ARTIFACTS.md) before
installing the catalog. The collection route reports its original store,
delivery form and selection policy in the profile preview.

## Install and run

When you run `api --specs DIR`, the service looks for one operator-owned file
at startup, either `DIR/profiles/catalog.toml` or `DIR/profiles/catalog.json`. Keep it private alongside the rest of the recipes.
Use the [live activation sequence](OPERATIONS.md#activate-or-roll-back) to change it. A catalog
does not start a watch by itself. Deployments without a catalog continue to work.

For the complete example, supply [research service settings](COLLECTION-API.md#research-questions-through-the-port)
and source decisions for the deployment. The example names synthetic hosts.
To exercise it entirely offline, use the fixture below.

```sh
ghimera-native preflight --specs ./recipes --allow-sources web_news \
  --decisions ./decisions.toml --service ./service.toml
ghimera-native api --specs ./recipes --allow-sources web_news \
  --decisions ./decisions.toml --service ./service.toml \
  --state ./state --out ./out --socket ./state/collector.sock
```

The CLI takes the private Unix socket or the service's private HTTP URL.
For HTTP set `GHIMERA_API_TOKEN` in the environment. Pass a JSON argument to
POST. Omit it to GET. The following example uses `jq` only to read the revision.

```sh
socket=./state/collector.sock
ghimera-native profiles api "$socket" /v1/sites/port
revision=$(ghimera-native profiles api "$socket" /v1/profiles/monitor | jq -r .revision)
ghimera-native profiles api "$socket" /v1/profiles/monitor/start \
  "{\"revision\":\"$revision\",\"idempotency_key\":\"port-001\",\"run_now\":true}"
ghimera-native profiles api "$socket" /v1/triggers
ghimera-native profiles api "$socket" /v1/events
```

Use a fresh key for a new execution. Reuse the same request and key for retries.
A manual start is an operator action through the trusted API. It requires no
automatic trigger. Keep write access to the catalog separate from API access.

| Operation | Request |
|---|---|
| Inspect installed sites and their consumers | `GET /v1/sites` or `/v1/sites/NAME` |
| Inspect plans and current revisions | `GET /v1/profiles` or `/v1/profiles/NAME` |
| Register a watch or bounded configuration without running it | `POST /v1/profiles/NAME/register` with `revision` |
| Start any mode | `POST /v1/profiles/NAME/start` with `revision`, `idempotency_key` and optional standing-only `run_now` |
| Inspect a start or its originating event | `GET /v1/profile-runs/JOB_ID` |
| Inspect or control collection | [Collection and action routes](COLLECTION-API.md) under `/v1/collections/ID` |
| Inspect or control research | `/runs/ID` and its action routes on the authenticated HTTP listener |
| Review automation | `GET /v1/triggers` |
| Suspend or restore a rule | `POST /v1/triggers/TARGET/pause` or `/resume` with `authorization` set to its current `required_approval` |
| Inspect decisions and policy | `GET /v1/events`, `/v1/events?after=NEXT` or `/v1/events/ID` |

## Approve a trigger

1. Set `[triggers.TARGET]` for the destination mission profile. Choose a
   standing `watch`, a `site` in that watch and a `change` of `new`, `changed`
   (default) or `withdrawn`. Significance is an emitted item version transition.
   Each target currently accepts one source rule.
2. Choose `max_launches` and an absolute `expires_at` in Unix seconds.
   Set `max_active` (default 1) and `cooldown_seconds` (default 0).
   Start disabled and inspect the service's `GET /v1/triggers` response.
3. Review both plans, scope, source decision files, budgets, expiry and predicate.
   Copy **that target's** `required_approval` into its `approval` field,
   set `enabled = true`, preview and activate the change. Repeat independently for the other mission.
   Check that `refusal` is empty. Never have deployment tooling approve a new
   digest automatically.
4. Pause takes effect on future admissions and survives restart. Resume cannot
   approve, renew, or enable a rule. Expiry stops new admissions. Already
   admitted jobs use the original job's limits and recovery policy.

The approval fingerprint binds the reviewed settings. Anyone who can replace
the catalog can grant approval. Restrict that write permission to trusted operators. Changing a site, source or target plan,
predicate, budget, expiry, deployment policy or research binding can invalidate it.
Recheck approvals after changes. Running work retains its pinned
configuration. A standing collection adopts a compatible update after its active run finishes.

A version and target pair can launch once. A duplicate increments the refusal
counter on the existing event. An unapproved, expired, paused, out-of-scope or
over-limit event remains refused. Disabled rules create no events. The launch
allowance belongs to the reviewed authorization. Concurrency and cooldown
continue across revisions of the same target. Held and paused jobs occupy slots.
An event that meets a full slot or cooldown is refused immediately.

## Evidence, restart and promotion

The outbox, item version and pending observation commit together. Decisions
retain the watch collection, run, site, item, version, content digest,
profile revisions, authorization and job ID. Use the observation ID to join
the two missions. Follow the job ID to collection receipts or the research
archive. Existing evidence formats stay intact.

Bounded admission and its audit decision share a transaction. Research uses
a deterministic admission key and writes the request and derived private
recipe before publishing the job manifest. A retry can adopt that job without
running or delivering it again. Keep the SQLite state, private research
directory and evidence stores together across restarts. Use the existing
recovery policies for interruption inside a job. A model call with an unknown
outcome can still require an operator decision. Preserve the event ledger for
deduplication. There is no automatic pruning of this history.

For a bounded mission, POST `run_id` and `url` to
`/v1/collections/ID/proposals`. For completed research use
`/v1/profile-runs/ID/proposals` with the research ID as `run_id`. The proposal
checks the origin against delivered evidence or sealed documents and returns
the provenance without starting a watch. Review the site, install a standing
profile with a fresh watch ID and register its revision. POST to the corresponding
`/promotions` route with the same proof and the returned **configuration**
ID and revision as `configuration_id` and `revision`, plus an `idempotency_key`.
All seeds of that single-site watch must match the proved origin. The new
watch has its own checkpoints, versions and schedule.

## Migration and verification

Keep original watch files when updating an existing deployment. Native
collectors read watch/1, watch/2 and [watch/3](READERS.md#write-a-watch-by-collector-type)
directly. The Python compatibility collector accepts the original formats.
To make a separate, editable watch/3 file, run the following against a
local copy no larger than 1 MB.

```sh
ghimera-native profiles convert-watch original.toml --out candidate.toml
ghimera-native check original.toml
ghimera-native check candidate.toml
```

The converter refuses to overwrite a file. It parses the output again
and compares canonical settings and the effective digest before writing.
Compare its `digest` with both checks. The receipt's `sha256` covers
the new TOML bytes. `basis = "ghimera.watch/1"` preserves older defaults.
Watch/3 names the reader separately from its output. A site in a
`ghimera.profiles/1` catalog can also declare `collector` and use the
same settings. Reuse it by ID in each profile. Grants, limits, revisions
and state remain independent. A syntax conversion grants no additional
access. Before using a previous executable, restore its compatible recipe
and follow the [reader rollback steps](OPERATIONS.md#roll-back-reader-state).

```sh
umask 077
ghimera-native profiles migrate old-watch.toml > candidate.json
ghimera-native profiles check candidate.json
scripts/verify.sh fast
scripts/verify.sh native
```

`profiles migrate` reads a supported watch file and emits a candidate standing
profile named `watch` only after verifying the same canonical recipe digest.
It does not mutate the original file, register a configuration or transfer an
active watch lease. Existing API configurations retain their ownership. Leave
live watches on their existing configuration IDs unless planning a separate
handoff. Existing mission and research files need no conversion.

The [service demo](../native/tests/test_service_command.py) uses replay
responses and loopback-only search, model and source servers. It validates a
catalog deployment, changes one article, reads a related RSS feed, checks that only two approved
missions start, and exercises expired, unapproved and out-of-scope rules.
It verifies comment relationships and evidence, interrupts bounded collection,
checks restart and promotion, then starts both modes manually through the CLI.
For this fixture the local resolver needs a loopback mapping for
`localhost.localdomain`. The
[trigger tests](../native/tests/test_profiles.cpp) also simulate interruption
between research manifest publication and audit commit, and exercise refusal
and replay cases.
