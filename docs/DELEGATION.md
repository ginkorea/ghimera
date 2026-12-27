# Request dedicated collection from research

Use a direct seed when the research reader and its access policy suffice.
Use a delegation when an approved question needs evidence from a separate
collector. A binding names one research caller and one bounded mission
template with one site and one fixed seed. A research run may select one
binding. Direct research still runs. Another profile can watch the same
site with independent delivery, deduplication and checkpoints.

## Configure and approve

Start with [the disabled example](../examples/delegation.toml). Use
`ghimera-native profiles check examples/delegation.toml` to inspect the
compiled shape. Follow [service setup](PROFILES.md#install-and-run) for the
private catalog, decisions, allowed record sources, service-level research
recipe, models and credentials. Use operator-owned files and private storage.

1. Choose the direct site, research objective and languages. Set the
   separate mission's source, site, reader, fields and resource limits.
   Configure access on the collector. For example, a metered API requires
   the site's API terms decision, header binding and shared quota scope.
   Keep secret values out of URLs, recipes, requests and model inputs.
2. Enable the two profiles. Keep the binding disabled with empty approval.
   To select it automatically on every manual launch of this study, put
   `delegation = "notices"` under `[profiles.study]` before approval.
   Otherwise supply the binding at launch. A triggered research profile
   cannot be configured to launch another mission.
3. [Preview and activate](OPERATIONS.md#activate-or-roll-back) the catalog.
   Inspect `ghimera-native profiles api "$socket" /v1/delegations`.
   Review the caller, question, template and site revisions, deployment,
   access decisions, research policy, operation, fields, window, disclosure
   and ceilings. The digest records the review target. Authority comes
   from control of the private catalog and service.
4. After independent approval, set the binding's `approval` to the reviewed
   `required_approval`, set `enabled = true`, preview and activate again.
   Changing a reviewed limit, policy or revision requires a new review.
   Disable the binding to revoke. In-flight work cannot adopt a new grant.
   Already transferred evidence remains in the approved stores.

**Review disclosure before enabling.** The private mission and research
journal retain full original response bodies for selected records. These
can include private pagination tokens or other rows outside the selected
window. Review any existing delivery destinations too. The research
projection uses title, text, language and a version-specific locator.
The collector's credential bindings and raw responses stay outside that
projection. Use this feature only when the full stored responses are
authorized in those locations.

For [artifact collection](ARTIFACTS.md), require independent storage,
delivery and research approval even for a single visible cell. A pinned
remote audio or video download has a separate private content store.
Its journal carries a verified reference, counts the file against the
byte allowance and requires the store for offline replay.

## Limits and time

- All times are integer UTC epoch seconds. The lower bound is included
  and the upper bound excluded. Choose `from` and `until`, or use
  `lookback_seconds` for an interval ending at admission. Preview resolves
  against its own clock. Retry of an admitted key retains the original window.
- `captured` selects the original WARC observation time. Use `observed` for
  a local import or a new acquisition of a published file. The two clocks
  can be years apart.
- `published` uses source publication time. `event` uses Jetstream
  `time_us`. `observed` uses collection time. For a future observation
  choose an absolute interval covering the intended run. A lookback
  ending now cannot include later observations. An unparseable source
  time produces an omission when that clock is required.
- Set `max_requests`, `max_units`, `max_bytes`, `max_records`,
  `max_seconds` and `expires_at`. The deadline respects expiry and
  continues through pause or restart. At least one research page must
  remain. The binding cannot exceed the mission request or time allowance.
  Each API attempt costs the configured units, including retries.
  Other operations use one unit. Actual attempts reduce the research
  page ceiling per round. Daily provider reserves remain independent.
- One binding permits 1–32 simultaneous pending jobs, default one.
  The service caps pending delegations at 256 and retains its existing
  worker limits and reserved capacity. Size research job retention and
  command input for the expected load. A held transfer occupies capacity.
  The controller reserves one research slot before starting each
  new delegated acquisition. Direct submissions honor these reservations.
  A full or draining service refuses a new delegated start with HTTP 409
  and `research_capacity` before provider spend. A staged return cannot
  launch research until its digest matches the committed acceptance. A
  modified request stays held. Revocation or expiry before acceptance
  prevents the launch. Use the original admission key for recovery.
- Completed jobs occupy slots until explicitly retired. Inspect
  `GET /v1/operations` on the private socket and `GET /health` on the
  research listener. Use [reviewed retirement](RESILIENCE.md#research-capacity)
  to release a slot while preserving the result, journal, delivery proof
  and key. Also [release the separate mission slot](RESILIENCE.md#release-a-delegated-mission-slot)
  after a settled handoff. A completed private mission still counts against
  `jobs.max_jobs` until that second operation. Budget disk for the whole
  retained history.
- The proof limit is 256 records per return. The maximum raw allowance
  is 16 MiB. Per-response allowance is at most the raw allowance divided
  by approved attempts, rounded down. Allow room for the largest page
  and the encoded journal. Command input separately limits encoded
  evidence. Source limits can further reduce yield.

## Preview, launch and follow

After reviewing the example binding, substitute the deployed private
socket. The preview below narrows to one record and starts no work.

```sh
socket=./state/collector.sock
revision=$(ghimera-native profiles api "$socket" /v1/profiles/study | jq -r .revision)
selection=$(jq -nc --arg revision "$revision" \
  '{revision:$revision,delegation:{binding:"notices",max_records:1}}')
ghimera-native profiles api "$socket" /v1/profiles/study/preview "$selection"
payload=$(printf '%s' "$selection" | jq -c '. + {idempotency_key:"study-port-001"}')
job=$(ghimera-native profiles api "$socket" /v1/profiles/study/start "$payload")
run=$(printf '%s' "$job" | jq -r .run_id)
collection=$(printf '%s' "$job" | jq -r .collection_id)
ghimera-native profiles api "$socket" "/v1/delegations/$run"
ghimera-native profiles api "$socket" "/v1/collections/$collection/runs"
ghimera-native profiles api "$socket" "/v1/profile-runs/$run"
```

Use the same body and key for retries. Reusing a key with changed parameters
is a conflict. A new operation needs a new key. The selection may narrow
the interval or any of the five request ceilings. URLs, scripts, alternate
identities, fields and credentials cannot be supplied here.

Inspect the private HTTP service at `/runs/RUN` and `/runs/RUN/coverage`
after acceptance. The start response is the stable admission, so poll
the delegation for current status. Pause, resume or cancel active collection
through the existing collection actions. After acceptance use research
controls. An accepted return proves transfer to the research service.
Check research completion, the answer's citations and any external
delivery acknowledgments independently.

| Observation | Operator action |
|---|---|
| Refused preview or start | Compare caller revision, binding, expiry, service policy, disabled settings and remaining capacity. |
| `partial` | Inspect omissions. A provider window does not establish historical completeness. A missing parent can be outside the window. A quota deferral recovers no proof of absence. |
| `exhausted` | The mapped API reached a terminal page with no known omission. This can include a verified empty selection. |
| `provider_outcome_unknown` | Compare the attempt with the provider ledger. Keep the charge. To continue, POST `{"action":"retain_charge","attempt":2,"request_sha256":"DIGEST"}` to `/v1/delegations/RUN/reconcile` using the actual attempt and request digest. Remaining budget and authorization still apply. |
| `handoff_held` | Inspect the reason and private mission. Address storage, conflicting files or research capacity first. For pending delivery use the collection's `retry_delivery` action. Then POST `{"request_sha256":"DIGEST"}` to `/v1/delegations/RUN/retry`. This rechecks the existing collection. Preserve suspect files for investigation. |

In the sealed result follow a citation's `document_sha256` to
`harvest.delegation.records[].citation_sha256`. Use the item's
`watch.body_sha256` to find the retained original in `originals` and
`batch_sha256` to match delivery readback. The request preserves the grant,
site, template, question and collection identities. Run
`ghimera-native research --bindings NAMES --check OUTPUT --with-records`
offline using the corresponding names file and sealed run directory.
Digests verify consistency against retained commitments. Protect the
original journal and authorization history separately.

## Extend a route

For another site using the same protocol, reuse the reader mapping and
change the approved catalog and decisions. For a new protocol, first
demonstrate a missing original in the [inventory](../native/tests/fixtures/delegation.json).
Implement transport and checkpoint handling in the dedicated adapter.
Expose its fixed scope in `delegation::validate`. Preserve source identity,
version, timestamp, raw bytes and relationships in ordinary collection
records. Exercise the three modes and offline return verification in
[the service tests](../native/tests/control_delegation.py). Keep provider
processing out of the dispatcher and planning loop.
