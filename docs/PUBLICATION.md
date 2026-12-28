# Native background publication

The [portable evidence contract](PORTABLE-EVIDENCE.md) is the recipient
interface. Collectors keep independent local state. A selected source
uses the existing durable native feed or research result store and a
publication queue in its own state volume. A separately supervised native
publisher reads that queue, writes immutable objects, reads them back,
creates the completion last and verifies the result. The existing
[private result outbox](DELIVERY_OUTBOX.md), legacy file readers and
local-only configurations continue to work.

Optional [compressed archives and verified local retirement](ARCHIVE.md)
use the same recipients and publication grants. Explicitly select the
encoding, protected volume limits and permissions before enabling either.

## Provision once per installation

Use the [Linux package and readiness checks](PRODUCTION.md). The package
includes `deploy/ghimera@.service`, `deploy/ghimera-publisher@.service`,
a [closed publication configuration](../native/deploy/publication.json)
and the [configuration schema](schemas/publication-config-1.json).
The example instance is `edge01`. Provision its own service account,
private `/etc/ghimera/edge01` settings and specs, state and out directories
under `/var/lib/ghimera-edge01`, and the intended mounted recipient root
`/srv/ghimera/edge01`. Set private storage directories to 0700 and
settings to 0600, owned by the service account. Use a separate private
directory for research when selected. Check mounts before initial
provisioning. Point systemd's `RequiresMountsFor` and `ReadWritePaths`
at any secondary producer volumes. Allow the publisher write access to
the recipient. Keep a removable recipient independent of collector
startup so that short outages can be buffered.

Start each new installation from the executable image with a fresh,
unique operator-assigned producer name. Use one name per lifetime.
Provision state before enabling collection. Never clone the initialized
state, random installation marker or authorization files to start a second
writer. To move an installation follow [cold handover](RESILIENCE.md).
Retain its marker, approvals, receipt chain, replay keys and queue.
Distinct producers can share a destination root or bucket. Give them
separate authorized prefixes and writes only within their namespaces.
An unrelated external feed can share the destination outside those paths.

Run the following as the instance account. Replace paths and source
names with the reviewed settings. The package example has no grants and
the shipped decisions file permits no collection.

```sh
bin=/opt/ghimera/current/bin/ghimera-native
cfg=/etc/ghimera/edge01
store=/var/lib/ghimera-edge01
publication="$cfg/publication.json"
"$bin" publish watch "$cfg/specs/notices.toml"
"$bin" publish prepare "$publication"
"$bin" publish review "$publication"
```

`prepare` initializes the local identity, ledger and recipient volume
markers and returns a review. Provision once on known correct storage.
A missing marker or database on a live installation is a recovery event.
Do not use initialization to repair lost storage. Keep `.ghimera-producer`,
`.ghimera-recipient` and `.ghimera-grants` private. Do not include them in
the consumer export.

## Decide what can leave

Use the scope reported by `publish watch FILE`, `publish request FILE`,
`publish recipe FILE` or the research profile's `publication_revision`.
A standing grant has the following form. Replace the illustrative revision
with the actual reported digest. Append the grant to `grants` in the
instance configuration. Review the complete source, revision, mode,
subject, recipient, expiry and disclosure choices before approval.

```json
{
  "id": "notices-2027",
  "mode": "standing",
  "source": "web_news",
  "subject": "notices",
  "revision": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "destination": "archive",
  "expires_at": "2027-12-31T00:00:00Z",
  "originals": "required",
  "media": false,
  "protected_data": false
}
```

* Standing and request grants require an exact subject. A request subject
  begins with `req-`. A scheduled grant cannot stand in for its response.
* A mission uses the approved source and effective specification revision
  with mode `mission`. Its effective subject is `mission-<id>`. Research
  requires mode and source `research`, a configured research directory,
  an approved recipe or profile revision, `protected_data: true` and
  `originals: required`. Omit subject only to cover all runs of that
  exact mission or research scope. Grant IDs must be unique. Overlapping
  routes for the same scope are refused.
* `required` needs original evidence and `--raw-store` for feeds.
  `available` includes originals when retained. `digest` exports the
  approved item, including provider fields and digest references, without
  its raw object. It still exposes item content. `metadata` exports only
  the [twelve defined fields](schemas/publication-rows-1.json). It cannot
  carry media, protected data, protected origin records or research.
* Media export needs its own `media: true`. Media acquisition still
  needs its independent admissions. Original access, retention, provider
  terms, disclosure of a complete container, research reuse and publication
  remain separate decisions. Never grant full delivery where a container
  includes unrelated protected rows. Signed locators, private contexts and
  credential fields can cause a hold. Review raw sources before approving
  them. No automated content scan can establish the right to disclose them.
* For a remote recipient replace `directory` with `bucket` and `region`.
  Optional `endpoint` is an HTTPS origin without a path, user information
  or query. Plain HTTP is limited to the synthetic IPv4 loopback endpoint.
  The native S3 client takes the provisioned publisher credentials via
  standard AWS environment variables or the selected shared credentials
  file and profile. Keep credentials out of the JSON, arguments, logs and
  collector process. Grant scoped readback and conditional creation.
  Require an immutable object store with those semantics. Verify the
  provider's object and single PUT limits for the chosen originals.
* Destination IDs and reviewed targets are pinned. A renamed prefix
  cannot redirect an old queue. A revision mismatch is refused. Existing
  local work created without an export grant stays local unless separately
  admitted by the transfer procedure below.

Run `publish review` after the final edits. Bind only the digest that
the operator reviewed. Stop both instance services for approval or a
routing change. The policy is checked again during publication. A
revocation stops subsequent publication boundaries but cannot retract a
remote operation already in flight.

```sh
"$bin" publish review "$publication"
"$bin" publish approve "$publication" "$reviewed_sha256"
"$bin" publish check "$publication"
"$bin" preflight --native-only --service "$cfg/service.toml" \
  --decisions "$cfg/decisions.toml" --allow-sources web_news --raw-store \
  --publication "$publication" --state "$store/state" --out "$store/out" \
  --specs "$cfg/specs"
```

## Run, inspect and recover

Use the installed instance units together, for example
`ghimera@edge01.service` and `ghimera-publisher@edge01.service`.
The first exposes a private Unix socket and keeps scheduled collection
running. The second runs `publish serve`. Use separate service accounts,
sockets and roots for other instances. There is one active collector
and one active publisher per state root. For a manual trial with both
units stopped, use the following commands with the approved recipe.

```sh
"$bin" run --native-only --allow-sources web_news --raw-store \
  --decisions "$cfg/decisions.toml" --state "$store/state" --out "$store/out" \
  --publication "$publication" "$cfg/specs/notices.toml"
"$bin" publish run "$publication"
"$bin" publish status "$publication"
```

### Compare checkpoints with the recipient

Read `GET /v1/operations/publication/checkpoints` on the collection API
for a read-only snapshot. It binds the approved review and installation
digests. Each stream key is the lowercase hexadecimal SHA-256 of the
UTF-8 producer name, a slash and the destination ID. `admitted` counts
sealed manifests. `through` stops at the first gap in independently
verified receipts, even if a later manifest has arrived. When it is zero
the digest is empty. Otherwise compare `last_manifest_sha256` with the
recipient's `publish verify STREAM --through N` result for that sequence.
An offline bundle audit also returns these stream heads under
`publication_checkpoints`. Hold a mismatch for reconciliation. A missing
approval or changed publisher configuration invalidates the online sample.

`run` keeps the existing local delivery receipt. Its batch
`publication_id` is the handle for an external delivery.
`publish run` processes a bounded pass of up to 64 due entries.
`publish serve` repeats and waits when idle. A successful worker exit
alone does not prove an empty queue. Check `pending`, `pending_bytes`,
`pressure`, `oldest_seconds`, `oldest`, `retry_at`, `states` and
`last_verified` in `publish status` or the `publication` member of
`GET /v1/operations`. Both interfaces expose the same `publication`
object. Each snapshot lists up to 32 open deliveries in `oldest`.
`oldest_seconds` measures age. `retry_at` is the earliest scheduled
retry in Unix seconds, or zero when none is scheduled.
`last_verified` appears after the first verified delivery and carries
its `delivery_id` and verification time `at` in Unix seconds. Confirm
the exact delivery against the recipient before retiring a local copy.

`pending` counts admitted publications. A reserved item can still be in
the collector's outbox when a grant changes or an original contains
protected material. Check `staged_outbox` for publication-bound entries,
unsettled records, reservations and the earliest reservation time.
`payload_bytes` counts the stored outbox encoding plus original bodies
per entry, including shared bytes each time. It excludes delivery
overhead and local-only work. `queues_empty` covers both of these
queues in one snapshot. Check running jobs and research handoffs
separately before a transfer. For `inspect_collector_receipts`, check
the collection run's `feed.batches[].refused` before retrying. The
publisher cannot reconcile an item with no delivery ID.

The full-original route checks for recognizable credential fields,
signed links and private locators in metadata and scans original bytes
for common exposed credentials. A refusal leaves the source unchanged
and local. Require an independent review of the complete content before
granting access. A scanner cannot determine the sensitivity of arbitrary
binary, encoded or compressed content. Use a separate metadata-only
approval for future records when originals must stay private.

| State | Operator action |
| --- | --- |
| `queued` | Waiting for a publisher. Check the unit and destination availability. |
| `sending`, `published`, `uncertain` | Allow readback and reconciliation with the exact pinned identity. Inspect the indicated reason and retry time. |
| `held` | Resolve the specific conflict, missing original, permission, volume or disclosure decision. Never create a replacement delivery ID to bypass a hold. |
| `verified` | The recipient bytes and completion were checked. Preserve the receipt even after reclaiming eligible local projections. |

With the publisher stopped use
`publish reconcile CONFIG DELIVERY_ID` for one explicit recheck. This
command can complete a previously interrupted upload under the existing
approval. It will not overwrite a conflicting object. Restore the
correct volume or known-good bytes first. Protect both the queued local
material and remote objects while an outcome is unresolved.

Bound backlog with `max_pending` and `max_bytes`. Count each delivery's
manifest and member lengths conservatively even when objects are shared.
Choose capacity from observed publication rate, outage duration and
workspace. Preserve separate free byte, inode and temporary reserves.
A full queue defers affected work. Verify that single deliveries fit.

For isolation on one producer, set smaller `max_pending` and `max_bytes`
inside each destination that could consume the shared allowance. For
example, with 256 deliveries and 1 GiB overall, the following destination
can occupy at most 64 deliveries and 256 MiB. A long outage there leaves
space for other approved work.

```json
{
  "id": "news",
  "directory": "/srv/ghimera/edge01",
  "max_pending": 64,
  "max_bytes": 268435456
}
```

Omitted fields inherit the producer limits. A destination cannot exceed
either producer limit. For hard partitions keep the sum of all destination
limits within both producer limits. Check `by_destination` on the CLI or
in the API for destinations with tighter limits. Each reports its counts,
bytes and effective pressure. Top-level `pressure` reports the shared
limit. The controller accounts for active runs before dispatch. Final
admission checks the exact member and manifest sizes in the settlement
transaction. A batch that cannot fit remains recoverable locally. Inspect
`staged_outbox` and the run receipt. Keep the original approval when
resizing the queue. Limits cannot reroute a delivery. A held reservation
at the head of the same local source queue still preserves source order.
Use separate producer roots when independent quotas and outage recovery
are required for that source.

Use `poll_seconds` and `retry_seconds` to bound service intervals.
If a directory is unavailable or an S3 read or write fails, the
publisher backs off that destination until the recorded retry time.
Other destinations can progress. Already running transfers can finish.
A restarted publisher honors the same deadline. One explicit
reconciliation of the failed delivery can clear the delay after recovery.
`unresolved` counts failed attempts in this invocation. The current
`publication.pending` includes work still queued behind the delay.
Set `wake_on_write: true` in the publication JSON to wake an idle
publisher early on local Linux WAL activity. The publisher reads the
durable queue again after a short debounce. Notifications carry no
authority and cannot make retries eligible early. Timed polling covers
missed or unavailable notifications. The default is false. Early wakeups
can improve latency for intermittent feeds but reduce batching and
increase filesystem writes under sustained load.
`directory_workers` ranges from 1 to 4 for directory-only publication.
S3 uses one. Unrelated producer installations use their own queues.

## Migration and rollback

1. Back up the stopped installation and its exact executable, grants,
   source prefixes and settings. Verify the bundle. Compare the two
   versions on separate replay copies with candidate publication disabled.
   Do not run old and new collectors on the same live state.
2. Use the read-only preview below. Supply `--watch-out` for legacy
   Python watch outputs and the correct previous recipient tree for
   `--prior-out`. Retain the original spool, including `.shipped/`.
   The preview checks actual destination bytes. Resolve holds and drain
   the old queue under its own authority. Verify all private media and
   originals alongside item counts. Keep existing Python files and
   receipts under their original contract.
3. Fence both old processes. Prepare and approve the new route. Preview
   one source using `publish transfer`. Direct adoption is limited to
   unambiguous native batches with matching directory grants. Finish
   legacy S3, private, protected and complex batches under the old
   route or hold them for individual review. A prior receipt is checked
   against the authorized recipient bytes. Review the proposed adoptions,
   verified exclusions, archive moves, space and conflicts. Supply the
   exact review digest to apply. A held or changed preview cannot be
   silently approved. Repeat preview after interruption. Reopen only
   the owner of the remaining work.
4. Start one instance, check the first new edit and read back from the
   remote stream. Before a compatible rollback, stop admission, drain
   and reconcile, preserve the current state, archive any portable keys
   from legacy discovery and verify that the prior executable reads the
   selected encoding. Follow [recovery procedures](RESILIENCE.md).
   Never roll the ledger, quotas, approvals or a source cursor back
   behind confirmed external effects.

```sh
"$bin" preflight --inspect-state "$store/state" --out "$store/out" \
  --prior-out "$prior_receiver" --decisions "$cfg/decisions.toml" \
  --allow-sources web_news --raw-store "$cfg/specs/notices.toml"
"$bin" publish transfer "$publication" web_news
"$bin" publish transfer "$publication" web_news --apply "$transfer_review_sha256"
```

## Reclaim only reproducible projections

Destruction is off by default. Adding `retention` requires review.
Its default minimum age is 604,800 seconds, maximum 64 entries and
64 MiB of remote object reads per invocation. The preview reserves the
entire apply cost in `readback_budget_used`. This includes the producer
record, manifest and each member twice, once to check the reviewed plan
and again immediately before removal. Preview alone reads one pass.
Protocol headers and error replies are separate. An entry too large for
both checks stays local with reason `readback_limit`. Review any increase
in `retention.max_bytes` before retrying. With writers stopped, preview
`publish reclaim CONFIG DESTINATION AFTER_SEQUENCE`. For sealed studies
use `--bindings FILE` as needed for offline replay. Apply the reviewed
plan by appending `--apply SHA256`. Page through subsequent windows.
A retained feed or sealed study, destination bytes, current approval
and absence of protected references are all required. Only a reproducible
metadata or research projection can be removed here. Original evidence,
unsettled work and identity and receipt history stay intact.

One bounded page commits its removal intents together. Each unlink still
requires fresh authorization, source checks and remote proof. The
collector synchronizes each affected directory before settling the page.
An interrupted page may contain both missing and present projections
marked `removing`. Restore access to the same source and destination,
then repeat the preview at the original sequence and apply the new review.
A completed page has no eligible copies on replay.

See [storage maintenance](RESILIENCE.md) for independent bundle, archive,
capacity and SQLite procedures.
