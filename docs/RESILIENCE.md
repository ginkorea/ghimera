# Operate under load and recover without replaying work

Use the service account, a private control socket and reviewed settings.
Keep automatic triggers and delegated acquisition off until independently
approved. Keep live watches, private missions and research in their own
namespaces. Preserve admission keys through retries, upgrades and restores.

## Research capacity

```sh
bin=/opt/ghimera/current/bin/ghimera-native
socket=/run/ghimera/api.sock
"$bin" profiles api "$socket" /v1/operations | jq '{scheduler, research}'
```

Inspect `research` there or the authenticated `GET /health` research
endpoint. Use `GET /runs/ID` to inspect one result even after retirement.

| Reading | Decision |
|---|---|
| `active_capacity`, `active`, `tasks` | Size workers for CPU, memory, the service scheduler and provider limits. A queued job can use a slot without a running worker. |
| `capacity`, `occupied`, `available` | `research.max_jobs` limits retained jobs plus reserved returns. Include completed jobs, holds and expected simultaneous admissions. New direct work cannot steal a reserved slot. |
| `pending_returns`, `awaiting_settlement` | The first includes reserved and staged returns. The second counts staged manifests awaiting a verified controller decision. These already count in `occupied`. |
| `states.completed`, `retired` | A completed job occupies a slot. Retirement preserves the archive and releases the slot. Retired archives still use disk. |
| `oldest_wait_seconds`, `admission` | Inspect queued age and the current blocker. A drain rejects new work. An uncertain manifest write can require restoring storage and restarting before admission. |

To turn over 20 retained slots with one worker, allow the 20 jobs to
finish, confirm delivery and retire them. Waiting for workers to go idle
alone leaves those slots occupied. A full queue refuses new admissions.
Inspect the same key again after releasing capacity.

```sh
action=/v1/operations/research/retire
preview=$(jq -nc --arg id "$run" '{run_id:$id}')
"$bin" profiles api "$socket" "$action" "$preview"
# After reviewing the run and its acknowledgments
"$bin" profiles api "$socket" "$action" "$(printf '%s' "$preview" | jq -c '.apply=true')"
```

A successful preview gives `retain_evidence_release_slot` and the result
size. Apply rechecks settlement and the manifest, then renames it within
the research directory and syncs the directory. Repeating a completed action
returns `retired:true` and `applied:false`. Keep the request, profile, journal,
result and delivery records. Keep `.prepared`, `.refused` and `.retired`
files under service control. A staged job cannot launch until the committed
return matches. Inspect HTTP 409 for pending or unsettled jobs, HTTP 503 for
archive or storage trouble. Recheck capacity and the original run ID after
an interrupted operation.

## Release a delegated mission slot

A delegated study consumes two independent slots. Inspect `missions.jobs`
and `missions.capacity` in `GET /v1/operations`. A null mission capacity
means no configured retention limit. The research count can be zero while
the private collection pool is still full. An operator can address
`mission_capacity_exhausted` without expanding either limit.

For an accepted return, first [retire the completed research job](#research-capacity).
For a cancelled or failed mission or a terminal authorization refusal,
check the disposition and any outstanding delivery or provider outcome.
Inspect the correlation between `run_id`, `collection_id`, `request_sha256`
and the original approval. The following examples use the same private socket.

```sh
route=/v1/delegations/$run
review=$("$bin" profiles api "$socket" "$route" | jq -ec '{request_sha256}')
"$bin" profiles api "$socket" "$route/retire" "$review"
# After confirming the request and reviewing the preview
"$bin" profiles api "$socket" "$route/retire" "$(printf '%s' "$review" | jq -c '.apply=true')"
"$bin" profiles api "$socket" "$route"
```

A successful apply moves only
the scheduler entry into the archive, in one database transaction. The
delegation now shows `collection_retired:true`. The entry leaves the live
collection list. Read the original `/v1/collections/ID`, run receipts,
coverage and `/v1/operations/ID` by ID. The charge ledger, original request,
approval, evidence, status, journal and replay keys remain available.
Repeating an applied request is safe. A restart between the two retirements
can leave only the mission slot occupied. Recheck the same run and complete
the outstanding step.

HTTP 409 means a stale request, unsettled work, missing proof or an
unretired study. Restore and check storage on HTTP 503. Keep a pending
handoff or unknown debit held until resolved. Check `archived_delegations`
and `checked_archived_returns` in the bundle audit. The second counts only
accepted returns. Older builds cannot inspect these archived missions.
Use a compatible recovery point for a downgrade.

## Release bounded mission capacity

Use `forget` only after a mission is terminal and its evidence and receipts
have been checked. The action removes run history but keeps the evidence
files and original admission and action keys. Pending private evidence
returns HTTP 409 with `delivery_pending`. Restore the delivery destination,
submit `retry_delivery` and verify the receipt before trying `forget` again.

An automatically launched mission can release its concurrency slot even
when the operator forgot it before the next watch observation. The trigger
checks the saved `forget` receipt against the original launch and approval.
This includes older installations. A missing job without matching proof
still occupies the slot. Inspect the trigger event, its original job ID
and the action history before reconciling such a gap. Retirement or
forgetting does not replenish a launch allowance or reset the cooldown.

## Uncertain outcomes

1. Stop further sends if the receiver outcome is unknown. Preserve the
   original key, payload, attempt history and current authority. Inspect
   `/v1/operations/ID`, `/v1/delegations/RUN` or the delivery queue as applicable.
2. For a local or HTTP delivery queue, check the destination and wait for
   any active sender lease to expire. Use the same queue and destination.
   The native command looks up an existing receipt without sending a payload.

   ```sh
   "$bin" delivery status "$id" --config "$config"
   "$bin" delivery reconcile "$id" --config "$config"
   "$bin" delivery status "$id" --config "$config"
   ```

3. Reconciliation accepts a matching receipt even when attempts are exhausted.
   A conflicting or absent receipt, active lease, changed attempt or unreachable
   receiver leaves the delivery unsettled. Keep it fenced if confirmation is
   unavailable. Never create a new key to work around a hold. Use the collector
   `retry_delivery` action for pending local batches after restoring the
   destination. This replays the saved outbox without reacquiring the source.
4. For a metered operation follow the [delegation procedure](DELEGATION.md#preview-launch-and-follow).
   Compare with the provider ledger and retain the debit on uncertainty.
   Recheck authorization, expiry, request digest and remaining budget before
   resuming. For a damaged or changed request, preserve both versions and
   recover the reviewed bytes from a verified copy. Never edit a digest.

## Backup and restore

A recovery bundle has a strict layout. Place all directories below one
private root or use private mounts that preserve this layout. Keep the root
and each top-level store owned by the service account and mode 0700. Use
regular owned files, private subdirectories and no symlinks, sockets or
other special files. Keep logs, audit reports, keys, tokens and the backup
destination outside the tree. The following directories must exist even
when unused, except for the last two.

| Directory | Contents |
|---|---|
| `state/` | `watch-state.sqlite3`, SQLite sidecars, mission outputs, checkpoints, counters, trigger ledger, delivery reservations, local outbox, catalog and pinned profiles. |
| `out/` | Standing feed, batches and raw evidence. If output is under `state/out` keep that tree in place and include an empty `out/`. |
| `originals/` | Private `GHIMERA_ARTIFACT_STORE`, including transfer prefixes. |
| `research/` | Research service manifests, requests, frozen profiles, results and proofs. |
| `runs/` | Research journals and checkpoints. |
| `authority/` | Current nonsecret grants, revisions and revocations. Include `bindings.json` using `chimera.command-credentials/1` with credential names for recipes that use bindings. Keep values in the separate credential store. |
| `delivery/` and `corpus/` | Optional colocated stores. Their bytes are covered by the digest. Check remote effects and application-specific invariants independently. |

Before backup, drain and stop all writers, including the delivery process,
research and external tools. Preserve every needed external store. Verify
the authority tree actually contains current decisions. The tool checks
that it is nonempty and validates credential bindings. Only the operator
can establish that the decisions are current. The collector lease and
research directory lock cannot exclude arbitrary writers.

```sh
umask 077
root=/var/lib/ghimera-installation
snap=/backup/ghimera/point-001
report=/backup/ghimera/report-001
"$bin" maintenance bundle audit "$root" > "$report.audit"
"$bin" maintenance bundle backup "$root" "$snap"
"$bin" maintenance bundle backup "$root" "$snap" --apply > "$report.backup"
digest=$(jq -er '.sha256' "$report.backup")
"$bin" maintenance bundle verify "$snap" "$digest"
```

Keep the digest independently in a trusted location. Check the audit counts
against your expected stores, including `pending_deliveries`, `external_batches`,
`checked_batches`, `checked_raw_links`, `original_references`,
`checked_research_archives` and `partial_transfers`. Local directory receipts
must map to `out`, `state/out` or `state/missions/ID`. Verify external receipts
at their destinations. An existing authorization or a complete digest alone
cannot prove the absence of a later side effect.

Use a separate, new destination on a filesystem with atomic no-replace
directory rename. Keep the original writer fenced. Fetch the trusted snapshot
digest again and use the **current installation** as a witness.

```sh
dest=/var/lib/ghimera-rehearsal
"$bin" maintenance bundle restore "$snap" "$dest" "$digest" --current "$root" \
    > "$report.review"
jq '.review.checks, .current_matches, .refusal' "$report.review"
```

Stop if the current tree differs, the witness is missing or any authority,
admission, debit, receipt or later outcome is unresolved. A diverged tree
gives `current_state_diverged` and no review digest. Do not use a second
copy of the backup as the witness. Leave the stopped databases and SQLite
sidecars untouched. Even opening a database for queries in read-write mode
can checkpoint its WAL on close and invalidate a byte-for-byte comparison.
Use a separate disposable copy for investigation. Preserve the newer state, reconcile
external outcomes and obtain a fresh verified snapshot. There is no
automatic merge or unattended disaster recovery after loss of the witness.

After independent reconciliation and confirmation of all review checks,
apply exactly the previewed request. The review binds the destination,
snapshot digest and witness path. The copy is verified before publication.

```sh
review=$(jq -er '.review_digest' "$report.review")
"$bin" maintenance bundle restore "$snap" "$dest" "$digest" \
  --current "$root" --reconciled "$review" --apply
"$bin" maintenance bundle audit "$dest"
GHIMERA_ARTIFACT_STORE="$dest/originals" "$bin" research \
  --bindings "$dest/authority/bindings.json" \
  --check "$dest/research/$run.output" --with-records --journal-directory "$dest/runs"
```

Omit `--bindings` only for a recipe that has none. The offline check uses
absolute paths and needs no provider access. Stored references retain their
original paths. For a live cutover mount the verified trees at the reviewed
paths, validate permissions and settings again, and keep exactly one writer.
Use the [upgrade procedure](PRODUCTION.md#upgrade-and-roll-back). Older
builds that do not understand pending returns, retired manifests or newer
checkpoints must stay off the current state. Revert only to a compatible,
verified recovery point after accounting for later approvals and effects.

### Packed private backups

Use `archive` to avoid creating a second tree of individually synchronized
small files on the backup volume. It produces a new private directory with
one `snapshot.gz` file. It contains **all local stores including private
evidence and approvals**. Keep it under the same protection as the
installation. Only the [approved publication stream](PORTABLE-EVIDENCE.md)
belongs at a data recipient.

Start with the same stop, audit, ownership and isolation checks as a
directory backup. Review the workspace estimate and free capacity on the
backup volume. Give the backup and report separate, new paths.

```sh
umask 077
packed=/backup/ghimera/packed-001
report=/backup/ghimera/packed-001-report
"$bin" maintenance bundle archive "$root" "$packed" > "$report.plan"
"$bin" maintenance bundle archive "$root" "$packed" --apply > "$report.created"
tree=$(jq -er '.sha256' "$report.created")
stream=$(jq -er '.archive.sha256' "$report.created")
"$bin" maintenance bundle verify "$packed" "$tree" --archive "$stream"
```

Retain **both** hashes in a trusted location independent of the backup.
The tree hash is the ordinary directory snapshot identity. The stream
hash pins every stored byte. Verification checks the pin before expansion
and again during bounded, sequential decoding. It recomputes the tree
identity without unpacking to disk. Creation audits the original stores,
checks the staged stream, rechecks the source and publishes atomically.
Verification of a stream alone cannot establish that its authority remains
current.

Use the two trusted hashes, a fresh destination and the standard fenced
restore procedure. Preview the exact command before approving it.

```sh
"$bin" maintenance bundle restore "$packed" "$dest" "$tree" --archive "$stream" \
  --current "$root" > "$report.review"
```

Check `current_matches`, review outstanding operations as above and confirm
adequate space and inodes. `archive.estimated_restore_bytes` rounds each
file and directory to 4 KiB. Allow filesystem overhead and any later
writes. After reconciling the review, run

```sh
review=$(jq -er '.review_digest' "$report.review")
"$bin" maintenance bundle restore "$packed" "$dest" "$tree" --archive "$stream" \
  --current "$root" --reconciled "$review" --apply
"$bin" maintenance bundle audit "$dest"
```

For [cold handover](#cold-handover-with-a-one-use-witness), replace
`--current "$root"` with the same `--witness "$vault" "$witness"` in
both calls. The review binds the stream digest too. The restore writes a
new staged tree and rechecks its database, originals, receipts and sealed
research before activation. After a lost reply inspect the target and
witness before retrying. Keep an interrupted staging directory isolated
until pending restoration and witness claims have been reconciled. Never
serve an unverified staging directory. Restore with a build supporting
this encoding before rehearsing rollback to an older compatible build.

The private format `ghimera.private-archive/1` uses one gzip member.
The decompressed stream begins with the format name and LF. Entries
follow in byte-sorted order within each directory. `D` and a NUL-terminated
component enter a directory and `E` closes it. `F`, a NUL-terminated
component, a NUL-terminated canonical decimal length and exactly that
many bytes encode a regular file. `Z` closes the root. Duplicate names,
special files, path separators, dot components, trailing data and extra
gzip members are refused. Maximums are 255 bytes per name, 64 nested
directories and 1 PiB for each of the stored and expanded streams. A
directory backup remains available for larger installations. No private
archive format changes the recipient's wire contract.

For an isolated synthetic drill, from the configured development checkout run

```sh
python native/tests/control_upgrade.py STAGE/bin/ghimera-native PREVIOUS/ghimera-native --isolated
```

This interrupts a Milestone 11 transfer, finishes it under the new build
and checks a restored installation under both versions. The isolated restore
mounts the fenced source read-only except for the writer lock. Replay runs
in a new mount and network namespace with the source and backup absent.
The drill verifies a sealed citation, corrupts one byte of a temporary
original, checks the expected evidence refusal and restores the byte for
another verification. Add `--alternate CLI QEMU SYSROOT` with a compatible
cross-build, static user-mode emulator and runtime tree to repeat verification
in a second architecture. This measures portability on the test machine.
Record a separate result for any physical second host.

To exercise the larger historical inventory, use an installed package
from the same checkout. Set `GHIMERA_QUALIFICATION_STRACE` to the absolute
path of a compatible `strace` when running `scripts/qualify.sh` to add a
network system call count. For a standalone run with the count enabled use

```sh
python scripts/benchmark_history.py STAGE/bin/ghimera-native \
  --forward --research --relocate --strace "$(command -v strace)"
```

Each source family uses a separate disposable installation. The provider
stops before backup. Bubblewrap isolates the network for preview, restore,
audit and each journal check. The last two steps have no mount of the
source or backup. The optional trace collects system call totals without
arguments and requires zero network calls. If tracing is unavailable,
omit `--strace` and record the count as unmeasured.

Compare all three sets of deliveries by original digest and exact location.
The same archive capture can occur via WARC, CDX and CDXJ. Count that capture
once for unique coverage and once on each route for route coverage. Match
partition windows to their original sealed manifests by digest, format,
release and path. A part from a different release with the same filename
must fail that comparison. The [frozen inventory](../native/tests/fixtures/resilience-relocation.json)
distinguishes native relationship proofs from joins verified across journals.

For a complete transfer use `--export-relocation` followed by a new
private directory in the history command. Keep its contents private
and transfer them by a trusted channel with their digests. The test
copies the actual stopped installation separately from its backup.
On a second Linux test host with bubblewrap and the same test revision,
run the following with its own staged binary.

```sh
python native/tests/relocated_history.py STAGE/bin/ghimera-native TRANSFER
```

This compares the archived identity, version, location, original and
text for each mode with the producer's reviewed inventory. Use only
synthetic test data. This exercise cannot establish current authority
for a production restore.

## Cold handover with a one-use witness

Use this procedure to move an **already stopped** collector if the source
will be unavailable during restore. Make and verify the backup above while
all writers are stopped. Keep the reviewed producer ID. A second collector
running alongside the first must have its own identity.

Provide one independent, private directory on durable storage. Its owner
must preserve exclusive access, its absolute mount path, its inode and the
current contents across the handover. Use a filesystem with working locks,
atomic rename and file and directory sync. Keep the directory outside all
installation trees and backups. Never copy it, roll it back, substitute an
empty mount or use separate replicas as independent witnesses. Keep the
expected digest and the issued witness ID with a trusted operator.

The tool binds the entire stopped installation, including local approvals,
admissions, provider debits, uncertain requests, delivery outcomes and
journals. It cannot see a later decision made elsewhere. Independently
check the current authority and destination receipts, stop supervisors and
legacy writers, and physically isolate the old writer. Keep those controls
in effect through activation. Store markers give additional protection
against reopening with a compatible build.

```sh
umask 077
vault=/handover/point-001
mkdir -m 700 "$vault"
"$bin" maintenance bundle fence "$root" "$vault" > "$report.fence"
test "$(jq -er '.sha256' "$report.fence")" = "$digest" || exit 1
jq .review "$report.fence"
```

After reviewing the checks, seal the point. On success all covered stores
are held and a second full inventory has matched the first.

```sh
review=$(jq -er '.review_digest' "$report.fence")
"$bin" maintenance bundle fence "$root" "$vault" "$review" --apply > "$report.sealed"
witness=$(jq -er '.witness | select(.state=="sealed") | .witness_sha256' "$report.sealed")
"$bin" maintenance bundle witness-status "$vault"
```

At the new host mount the same independent directory and the verified
snapshot. Retrieve the two trusted digests independently. Select an absent
destination. Stop if any approval, revocation, charge or receipt differs.
A stale point cannot authorize a partial rollback.

```sh
"$bin" maintenance bundle restore "$snap" "$dest" "$digest" \
  --witness "$vault" "$witness" > "$report.review"
jq .review "$report.review"
```

After reconciling every item in the preview, publish the verified copy.

```sh
review=$(jq -er '.review_digest' "$report.review")
"$bin" maintenance bundle restore "$snap" "$dest" "$digest" \
  --witness "$vault" "$witness" --reconciled "$review" --apply
"$bin" maintenance bundle witness-status "$vault"
"$bin" maintenance bundle audit "$dest"
```

Require `consumed`, the reviewed destination and an audit matching the
trusted snapshot. Repeat the original and citation checks above. Recheck
recipient access and producer identity before starting any service. Retain
the closed witness with its decision. Never start the original installation
after a transfer.

| Observed state | Safe next step |
| --- | --- |
| `empty` or `preparing` | Keep all writers stopped. Retry the original reviewed fence with the same stores. No restoration is authorized. |
| `sealed` | Transfer once after reconciliation, or revoke. Staged directories from failures before claim are unpublished. |
| `revoking` or `revoked` | Finish revocation. If returning to the original writer, use the release operation below. |
| `claimed` | Repeat the exact reviewed restore with unchanged paths and media. Only the same staged or renamed directory can finish. An absent, replaced or damaged copy requires investigation. |
| `consumed` | Audit the published destination, including after a lost acknowledgment. All further activations and releases are refused. |

If authority changes, a later external effect is discovered, or handover
is abandoned **before claim**, invalidate the witness immediately. The
first operation only revokes. The second also releases the old stores
after the revocation is durable. Omit `--apply` for a preview.

```sh
"$bin" maintenance bundle revoke "$vault" "$witness" --apply
"$bin" maintenance bundle release "$root" "$vault" "$witness" --apply
```

If the source is lost without a current sealed witness, or the independent
record is missing or disputed, keep the collector offline. Investigate
against independent records. A backup by itself cannot establish whether
new work was accepted after it. The handover protocol assumes trusted
storage and physical exclusion of other writers. It cannot recover a
deliberately reverted witness or grant simultaneous active replicas.

## Convert sealed research stores

For new runs, `GHIMERA_JOURNAL_STORAGE=gzip` writes a compressed header,
checkpoints, controls and summary. Each complete line in the active
`ledger.jsonl.bgz` is an independently decodable gzip member. The
canonical bytes still determine the digest chain and byte limits.
Resume uses the original ledger format. A partial member in an unsealed
log leaves a readable prefix and an incomplete tail. Preserve the file
for review. A damaged sealed ledger fails verification.
`GHIMERA_RESULT_STORAGE=gzip` independently selects `result.json.gz`.
The native and current Python readers recognize these representations
and reject competing files for the same record.

For an existing bundle, stop and fence both services, retain a verified
backup and select an absent destination under a private directory.
Keep enough free space and inodes for both installations, the workspace
and operating reserves. The first command previews the conversion.

```sh
"$bin" maintenance bundle repack "$root" "$next" gzip
"$bin" maintenance bundle repack "$root" "$next" gzip "$review_digest" --apply
"$bin" maintenance bundle audit "$next"
```

Review `eligible_files`, `eligible_bytes`, `estimated_workspace_bytes`,
the bound source and destination and `available_bytes`. Supply the exact
`review_digest` from the preview. The converter changes only recognized
records with both a journal summary and an archive receipt. A newly
compressed sealed ledger uses one gzip stream in `ledger.jsonl.gz`.
Existing compressed files and unfinished jobs keep their encoding.
The command checks reconstructed bytes and the staged bundle, checks
the input again and publishes the complete tree atomically. Match
`converted_sha256` against the new audit. Keep the original fenced.
Relocation or restoration still requires the current authority checks
in [cold handover](#cold-handover-with-a-one-use-witness).

After interruption preserve the hidden conversion directory and repeat
the same reviewed command. It checks each existing member before reuse.
If a completed destination exists without its staging seal, verify it
independently. Never merge trees. For rollback, finish active compressed
jobs with compatible software first, then repeat into a fresh destination
with `plain` in both commands. Check for any remaining compressed files,
[unpack pending outbox entries](OPERATIONS.md#reduce-local-queue-writes)
and test the older executable against a fenced copy before cutover.
Switching environment settings alone leaves existing records unchanged.

## Choose a compaction method

After [receipt compaction](OPERATIONS.md#maintain-history), SQLite can
reuse free pages. A smaller logical history can occupy the same file.
Leave those pages available to recurring arrivals unless an installation
needs to return space. Stop writers and readers, fence the installation
and check a current backup before physical compaction.

```sh
"$bin" maintenance bundle compact "$root" reuse 1048576 67108864
"$bin" maintenance bundle compact "$root" incremental 1048576 67108864
"$bin" maintenance bundle compact "$root" full 1048576 67108864
```

The last two arguments set the minimum reclaimable bytes and estimated
rewrite budget. These examples use 1 MiB and 64 MiB. A `reuse` preview
keeps all pages. An `incremental` pass requires an existing incremental
database and handles at most 4,096 pages. A `full` pass rewrites the
database with SQLite `VACUUM`. Review the free pages, workspace,
temporary space, write estimate and eligibility reason. Budget estimates
exclude filesystem metadata and unrelated processes.

For an eligible plan only, repeat the chosen command with
`"$review_digest" --apply` appended. Audit the bundle after every pass or
interruption and obtain a fresh preview before another pass. Require a
matching record digest, including receipts and replay keys. Compare file
lengths and allocated blocks for the database **and** WAL separately.
Snapshots and shared extents can further reduce the space actually freed.

## Capacity and reclamation

In the collection HTTP `GET /health` response, `retained_archive_bytes`
counts logical bytes in regular files under `state/missions`. Releasing
a retained slot leaves these bytes intact. The first check after startup
scans the existing private archive. Later checks reuse the settled total
and measure the active directories. A retry removes its old contribution
before writing and adds the final size on exit, including after failure.
An unavailable measurement returns `-1`. During acquisition the reading
can include an incomplete file.

The count assumes that the service is the only writer. Stop it before
external maintenance. A restart also rebuilds the total after relocation
or restoration. Use a stopped bundle audit for verification and check
the filesystem for actual free space. Run
`python scripts/benchmark_health.py STAGE/bin/ghimera-native` to compare
the reported size against the files at 0, 256 and 2,048 missions, after
restart and after one more admission. It checks every archived original
and repeats all 2,049 admission keys.

Check free bytes and inodes on each volume. Reserve space separately for
the WAL, worker temporaries, partial downloads, feed output and the complete
staged backup. The scheduler floor on the state volume cannot reserve space
on other volumes. On storage pressure stop new admissions, restore capacity,
check the last good backup, audit offline, restart and inspect held jobs and
outboxes before retrying. Never truncate SQLite sidecars or delete private
originals, checkpoints, unknown staging files or admission records to make space.

For `artifact_storage_quota`, check the service account's quota even if
the volume has free blocks. Restore headroom on the original store and
retry the existing operation with its approved input. Expect a new request
for the first uncommitted range. Include that retry in the provider budget.
A published original can also serve as a read-only comparison for another
job. Two directory entries may refer to the same blocks, so logical bytes
alone can overstate the space that removing a name would release.

```sh
"$bin" maintenance bundle audit "$root" "$report.audit" > "$report.later"
jq '{store_bytes,available_bytes,bytes_per_second,estimated_seconds_to_full}' "$report.later"
"$bin" maintenance bundle reclaim "$root" > "$report.reclaim"
jq '{retained_partial_files,redundant_partial_files,reclaimable_logical_bytes}' "$report.reclaim"
```

Forecasts use logical growth between samples on the same root. They ignore
other writers, compression and future rate changes. A flat or shrinking
sample has no predicted exhaustion time. Reclaim considers only redundant
partial files with an identical verified published object. It protects
checkpointed transfers, checks locks, retains shared objects and excludes
hard links from its space estimate. With all writers still stopped, after
reviewing the preview, apply against its exact tree digest.

```sh
reviewed=$(jq -er '.sha256' "$report.reclaim")
"$bin" maintenance bundle reclaim "$root" "$reviewed" --apply
"$bin" maintenance bundle audit "$root"
```

Rerun the preview after interruption or any tree change. Use
[receipt compaction](OPERATIONS.md#maintain-history) for old standing history
and verified backups for archival. Neither action expires deduplication or
approval history. Budget long-term storage for retained evidence.

## Recovery on full storage

On a Linux development host, build the test-only GNU link and use
the packaged native executable for recovery. Supply the prior executable
for receipt and queue compatibility checks.

```sh
cmake --build BUILD --target ghn_fault_cli
scripts/check-pressure-cuts.sh STAGE BUILD/ghn_fault_cli PREVIOUS/ghimera-native
```

This runs the [40 frozen cases](../native/tests/fixtures/resilience-pressure.json)
without external networking. Each case reaches a boundary in the actual
collector, fills a private 256 MiB tmpfs, verifies a failed write with
`ENOSPC` and zero available blocks, records the point on a separate
mount and terminates with `SIGKILL`. The kernel releases the anonymous
file at exit. Recovery begins with space available. Each proof must be
unique, and the original checks on items, receipts and charges still
apply. A post-debit interruption must produce a hold and account for
the retained unit on reconciliation.

Run the additional 72 boundaries with the same three arguments and
`--publication` (50), `--recovery` (16) or `--processing` (6). The last set
covers sealed result handoff, queue conversion and immutable local batch
publication without anonymous temporary files. The image and pressure
gate in `scripts/check-portable.sh` runs all three.

A new immutable object normally has no visible staging name. The named
fallback uses a no-replace rename where supported. A cut before the rename
can leave a hidden file. While stopped, run `maintenance audit` on the
installation. If present, `staging_files` and `staging_bytes` count regular
files beginning with `.ghimera-object-` or `.pending-` inside that inventory.
These totals are already included in the backup and snapshot digest.
Leave them in place through recovery. Review the exact paths and compare
against verified originals and receipts before considering removal. A name
alone supplies no proof that the file is disposable.

The separate `check-storage-pressure.sh`, `check-evidence-pressure.sh`
and `check-recovery.sh` trials keep the service or command alive through
failed writes and check its response. Use the guest trial for actual
user quota exhaustion and interruption of the entire guest. None of
these tests fills the host volume.

A filesystem can have free blocks and no remaining file entries. Run
`scripts/check-inode-pressure.sh STAGE` on a test host with bubblewrap,
unprivileged user namespaces and util-linux (`unshare`, `mount` and
`setpriv`). The test creates two tiny tmpfs mounts inside a nested
user namespace and drops all capabilities before starting the service.
It exhausts the output volume's 64 inodes, checks the independent mission
still finishes, kills the service and removes the edited source. A delivery
retry must recover the original version chain without acquisition. The
second mount has 192 inodes. The test leaves two for backup staging,
requires refusal without a published copy, frees the reservations and
verifies both the previous snapshot and the retry.

Set `min_free_inodes` and `min_temp_free_inodes` alongside the byte
reserves. Check `df -i` on output and backup volumes separately. These
can be on different mounts from the collector database and scratch space.
Use the [inventory](../native/tests/fixtures/resilience-inodes.json) to
compare the watch, private deliveries and pending counts.

## Confirming an existing original

Run `python native/tests/control_ranges.py STAGE/bin/ghimera-native` on
Linux to check both file-size limit paths. With a 4 MiB limit, confirming
an existing original still reads all three ranges. Holding a shared lock
on the published file forces independent staging. The first 8 MiB range
must then stop at 4 MiB with a storage refusal. The original and its
receipt must survive. This exercises `EFBIG` separately from a full
filesystem or a user quota.

The interrupted confirmation trial covers both a local restart and a
verified move. The latter also admits a separate bounded mission in a
second installation while the first holds the original. All three ranges
must arrive for that mission. The interrupted watch must keep its verified
prefix through backup and restore. Provision space for both names in the
backup and restoration destinations. The byte copy can separate hard links.

```sh
python native/tests/control_confirmation.py STAGE/bin/ghimera-native
python scripts/benchmark_confirmation.py STAGE/bin/ghimera-native \
    PREVIOUS/ghimera-native --pairs 9
```

Run the benchmark with `TMPDIR` set to a short private path on each test
volume. It measures the service from independent mission submission to
completion, after a watch has published the same 16,778,478-byte original.
It checks the response ranges, versions, original inode and bytes on each
trial. The process high-water mark includes startup and the initial watch.
Compare logical write characters separately from Linux write accounting
and device traffic. A successful optimization still requires all approved
requests and independent checks of the bytes.

## Verify retired research and private missions

Run three bursts using the same 20 research and 20 private mission slots.
The complete trial repeats every prior admission key, stops writers, takes
a new backup and restores it in a private namespace after each cycle.

```sh
python scripts/benchmark_delegation.py PREVIOUS/ghimera-native STAGE/bin/ghimera-native \
    --count 20 --cycles 3 --relocate --strace "$(command -v strace)"
```

The [frozen inventory](../native/tests/fixtures/resilience-burst-restore.json)
requires 20, 40 and 60 archived research jobs after successive bursts.
The reader must verify each sealed return against the original approval,
request and mission delivery, including both source bodies. Check 61, 122
and 183 cumulative raw references and 80, 160 and 240 provider units.
The isolated reader sees no publisher or original installation. Omit
`--strace` only when unavailable and report network calls as unmeasured.
Allow space for all three snapshots. The ordinary single-burst timing
comparison retains its original destination settings.

## Research retention trial

Run `python scripts/benchmark_audit.py STAGE/bin/ghimera-native` for a
20-study offline audit comparison. Its loopback search returns no hits.
Use `--seeded` for a short one-publisher check. A seeded study makes two
requests to that publisher, including its robots policy. The default
240-request rolling hour allows 120 such studies. A saturated ledger can
appear in research coverage as a deferred `robots_wait`. Inspect the local
request count and the publisher's own ledger before diagnosing a policy
or network failure. Never clear pacing state to retry.

For the retention trial run

```sh
scripts/check-retention.sh STAGE --short
scripts/check-retention.sh STAGE > "$TMPDIR/turnover.jsonl"
```

Both commands isolate networking, host names and a 6 GiB temporary filesystem
with bubblewrap. Budget RAM and swap accordingly. A disposable control
fills the synthetic pacing ledger and requires deferral without a request.
The measured trial starts from an empty installation with eight independent
publishers, each with its own loopback server and approval. It checks one
edition per publisher in the short run and 900 each in the full run.
It verifies each original's digest, checks the same slot becomes available
after every retirement and looks up the first result across restarts.
With all providers stopped it verifies every sealed archive twice. Keep
the individual 120-study interval samples and final summary.

For a durable comparison, set `scratch` to a private directory on
the test device and keep the logs outside the scratch subdirectory.
Use the same staged binary and compression settings on both media.

```sh
scripts/check-retention.sh STAGE --scratch-root "$scratch" --compressed --short
scripts/check-retention.sh STAGE --scratch-root "$scratch" --compressed > turnover-disk.jsonl
scripts/check-retention.sh STAGE --scratch-root "$scratch" --concurrent > concurrent-disk.jsonl
```

The launcher binds a fresh private subdirectory into the isolated
processes. The directory shares the host volume's free space.
Monitor capacity while the test runs. Only an empty subdirectory is
removed on exit. Investigate any remaining files after interruption.
The disk trial samples process memory, descriptors and private temporary
files throughout the run. It counts regular files, logical length and
allocation within the trial directory every five minutes and at the end
of acquisition. Treat these samples as lower bounds on peak usage. The
default tmpfs control samples its entire private volume instead.
`--concurrent` adds 16 compressed imports, scheduled observations and
two receiver outages during eight-source turnover.

The synthetic model leaves the question unresolved, so the research
status is `partial` even after a successful one-document acquisition.
Study latency includes deliberate pacing. This trial measures retention
and audit cost separately from scheduled freshness.

## Scheduled watches and automatic missions

Run one service with a minutely watch, distinct grants for its two triggers,
a two-slot mission pool and one retained study. A manual import holds a
worker on a blocked input at each restart interval. The test releases
the input only after observing the scheduled delivery. It checks both
launch decisions and the actual results, releases occupied slots, and
alternates graceful and forced restarts. The last edit must be refused
by each launch limit. The final check reads back the watch, private
batches, every import coordinate and each research archive with the
publisher offline.

```sh
python scripts/benchmark_scheduled.py STAGE/bin/ghimera-native --short
python scripts/benchmark_scheduled.py STAGE/bin/ghimera-native > "$TMPDIR/three-hours.jsonl"
python scripts/benchmark_scheduled.py STAGE/bin/ghimera-native --extended > "$TMPDIR/extended.jsonl"
```

The [frozen inventory](../native/tests/fixtures/resilience-scheduled.json)
specifies 3, 181 and 1,081 scheduled changes. The longer tests use
the same 12,000 unique historical rows and block 12 times. Allow
about three and 18 hours respectively. `lag_ms` measures lateness
relative to the scheduled poll, `detection_ms` starts at the edit,
`events_ms` includes the paginated decision lookup and any wait for it,
and `settlement_ms` also includes completion and slot release.
This exercise complements the full physical gate below.

## Preserve research and watch progress at the admission limit

An open research recipe counts against every host. With a per-host limit
of one, two missions on different hosts can keep research waiting even
when a research worker is reserved. While the other scheduler has a live
waiter, the last scheduler to start work now leaves the final overlapping
host, source or profile slots free as they drain. Unrelated work can still
start while that waiter is blocked. A pending handoff reports
`scheduler_turn`. The waiter expires after two seconds unless the
scheduler renews it. No running transfer is preempted.

Exercise this case on a disposable disk volume with a short `TMPDIR`
path. Allow 128 KiB per offer, plus headroom for other workloads. On a
filesystem with a fixed inode pool allow 16 entries per offer.

```sh
python scripts/benchmark_contention.py "$binary"
python scripts/benchmark_contention.py "$binary" --extended
```

Both trials offer 120 bounded missions per second across three sites,
with a standing watch sharing the first site and an independent research
job for each edit. The short trial lasts three minutes and covers two
edits. The extended trial runs 15 minutes with 14 edits. A study must
complete and its retained slot must be released within 60 seconds.
Each edit must settle during the offer window, within three polls.
Every site must have at least one admitted and verified job from each
minute. Inspect `period_counts`, the client misses and service refusals
alongside throughput. They distinguish backpressure from lost work.
The trial repeats every admitted key after restart. It opens both originals
per mission and verifies the published bytes, title, text and hashes
against the [frozen pages](../native/tests/fixtures/resilience-arrival-evidence.json).
Each edition must appear in the watch and at least one private mission.
The final offline audit checks raw links and sealed research archives.

## Measure a single host under steady demand

The service benchmark measures how quickly the engine drains a burst.
The arrivals benchmark offers new bounded missions at fixed intervals
while a second client checks receipts and releases the retained slots.
Each offer rotates across three replay sites. Each admission has its
own key and two expected originals. The fixture uses an accelerated
hourly allowance only for those synthetic sites.

Set `TMPDIR` to a short private directory on the volume being measured.
The profile chooses the offered rates and duration. It never chooses
or formats a device. Budget storage for feeds, raw responses and the
database and monitor free space during the trial. Use the short profile
before longer runs. These commands use a previous and a candidate binary.

```sh
export TMPDIR=/mnt/test/gh
python scripts/benchmark_arrivals.py "$previous" "$binary" --profile short
python scripts/benchmark_arrivals.py "$previous" "$binary" --profile disk --pairs 2
python scripts/benchmark_arrivals.py "$previous" "$binary" --profile verification_disk
```

For a longer comparison run the `disk_hour` profile on durable storage
and `memory_equal` on a sufficiently large tmpfs. Use one pair. Each
binary receives 21,600 offers over an hour at six per second on disk or
six minutes at 60 per second in memory. Both runs sample resident memory,
descriptors and cumulative progress 60 times, then restart the service
and replay every accepted key. Require the original IDs, no new request
and no occupied slot. Verify each delivery after replay. The short
profile also checks replay. Timed throughput excludes restart, replay
and the final audit. Compare the two binaries within each profile.
The two volumes receive different rates.

Use a private filesystem for each large trial. A replay mission can
consume around 14 directory and file entries for just two tiny originals.
The driver checks for 16 available inodes per possible admission on
filesystems with a reported limit. Concurrent runs need separate budgets.

```sh
scripts/check-memory-arrivals.sh STAGE "$previous" memory 2
scripts/check-memory-arrivals.sh STAGE "$previous" verification_memory 1
scripts/check-memory-arrivals.sh STAGE "$previous" memory_equal 1
```

These commands use an isolated loopback network and a private 4 GiB tmpfs.
The optional fifth argument is a block device name for host counters.
Budget RAM and swap for temporary data and the filesystem metadata.

The [workloads](../native/tests/fixtures/resilience-arrivals.json) use
60-second steps and 180-second confirmation runs. Run each step on
fresh state. The script alternates execution order across pairs. A client
more than 12 offer intervals late skips excess offers and counts them in
`client_missed`. No refused request is retried. A queue refusal and a
retained-job refusal appear separately. The accounting must balance after
drain and offline readback.

Use `full_rate` to identify samples where every offer was sent, accepted
and verified. `completion_ms` measures queue entry through native completion.
`offer_to_release_ms` also includes client delay, receipt inspection and
slot release. Peak jobs, queued and active counts are sampled at most
four times a second. Actual write traffic and CPU are controller counters.
The test includes admission and receipt handling costs on a local socket.
Report its operating range separately from a burst, a 24-hour run or a
remote provider workload.

For Linux storage measurements, add `--block-device nvme0n1` to either
`benchmark_arrivals.py` or `profile_target.py`. Substitute the actual
device name, for example `mmcblk0`. The tools read Linux block statistics
from sysfs. The arrivals test records the change from first offer through
drain, while the host sampler returns cumulative readings. The device totals
include unrelated writers, filesystem metadata and writeback from earlier
work. Keep a control window and report them separately from per-process
logical writes and kernel write accounting. They cannot measure physical
flash wear.

### Measure portable delivery under a changing source

Use a private scratch volume with the packaged reference and candidate
executables. The benchmark starts synthetic providers and a recipient on
the test host. Use development Python for the driver. Keep the publisher
and collector native in the candidate arm.

```sh
export GHIMERA_JOURNAL_STORAGE=gzip GHIMERA_OUTBOX_STORAGE=gzip
python scripts/benchmark_handoff.py "$old" "$new" --pairs 3
python scripts/benchmark_handoff.py "$old" "$new" --hour full --scoped
python scripts/benchmark_handoff.py "$old" "$new" --hour full --scoped --after-publication
```

The first command measures both routes under oversubscription. The
hourly trials run six missions per second, two scheduled watches,
one import, one restricted study and a receiver outage. The default
schedule releases offers and fixture edits independently on the same
tick. `--after-publication` sends an offer only once the publisher has
replaced both pages. The source still advances at the original rate
and waits, refusals and completion times count against the same deadlines.
Use `--hour pilot` for a two-minute diagnostic or add `--additional-rate 2`
for a separate two-per-second profile. Keep the six-per-second result.

Use the following short engineering checks for collectors that report
separate policy requests. Set `old` to the earlier delivery route. For the
additional overload comparison against the native Milestone 13 reference,
use `--pairs 3 --compare-native` with that reference in the first position.

```sh
for rate in 6 2; do
    set -- --hour pilot --scoped --audit-requests
    if [ "$rate" = 2 ]; then set -- "$@" --additional-rate 2; fi
    python scripts/benchmark_handoff.py "$old" "$new" "$@"
    python scripts/benchmark_handoff.py "$old" "$new" "$@" --after-publication
    python scripts/benchmark_handoff.py "$old" "$new" "$@" --delayed --wait-for-source
    python scripts/benchmark_handoff.py "$old" "$new" "$@" --delayed --after-publication
done
```

The [lag fixture](../native/tests/fixtures/portable-latency.json) changes
the publisher delay to 70 ms, receiver delay to 30 ms and outage to 11 s.
`--wait-for-source` sets a 95 ms eligibility delay for independent offers.
The delivery cutoff and acquisition deadline stay fixed. Run the same
independent test without the wait to expose early readings. The request
audit requires one acquisition per page and reports `robots_requests`
separately. The synthetic pacing clock advances during simulated waits.
A cache refresh can therefore occur within a two-minute pilot. Audit
support requires a current build. Older receipts only give request totals.

Inspect `evidence.offer_editions` alongside unique versions. An older
edition from an early request, an older one after publication and a later
edition from an overloaded queue need different investigations.
`mismatched_reads` separates offers from admission replies and later
source turnover. `mismatch_sample` records the first twelve mismatches
with synthetic edition numbers and millisecond offsets from publication.
A reply can lag the actual durable commit. Use `scripts/profile_publication.py`
with a native binary, a local strace executable and the same `--delayed`,
`--wait-for-source` or `--after-publication` options for a separate sync
diagnostic. Keep traced rates out of the capacity results. A clean
admission count alone cannot prove capture of every edition. Independent
and publication-triggered trials both require each intended edition,
zero client misses, no refusals, complete receiver verification and
request-free replay. Compare the `combined` process counters to the
separate `receiver` and `offline_replay.cost` counters. Report rates and
storage use per fixture, including the effects of the source schedule.

## Offline x86-64 compatibility and interruption

On an ARM64 Fedora 45 test host, use a regular account. Supply the
[lightweight cross-build](../native/tools/build-x86_64.sh), a staged ARM64
candidate and the archived Milestone 11 ARM64 executable. The preparation
step uses the upgraded collector and loopback publishers to create
two synthetic snapshots and the current stopped installation. Keep
the checkout and cross-build fixed throughout the test.

```sh
# Supply absolute paths. Each new work directory must be absent.
native/tools/build-x86_64.sh "$cross"
native/tools/build-test-guest.sh "$machine" "$cross" "$binary" "$previous"
python scripts/qualify_guest.py "$machine" --scheduled
python scripts/qualify_guest.py "$machine" --scheduled --readback
```

The image builder uses DNF downloads, RPM signature verification, cpio,
GNU tar, user namespaces and `mkfs.ext4`. The host needs the shared
libraries for Fedora's QEMU system emulator. The script unpacks packages
locally. It creates a 768 MiB ordinary disk image, never mounts it on the
host and never installs system services there. Keep the work directory
private. To use an existing verified set, pass `"$first_machine/rpms"` as
the fifth argument to the builder. Review and retain its `SHA256SUMS`
independently. The cross-build has its own package cache.

Set `GHIMERA_TRANSFER_HISTORY=1` for the image builder to include
all six historical families from ARM64 in a 1.5 GiB image. This adds
the isolated host restore before the image is built. The guest must
refuse a CDX restore with the CDXJ witness before verifying every
transferred journal. The result includes separate hashes of the
producer log and the guest console. The guest also runs its own
acquisitions independently. The inode trial runs with either image size.

The isolated x86-64 guest runs with three emulated CPUs, 2,304 MiB RAM
and only loopback networking. Each case starts with its own copy of the
disk except the interrupted service. The host kills that VM after the
first receipt and while a second job is blocked. It boots the same disk
again and compares both admissions, the original receipt and every stored
record. Other cases exercise the unmodified service unit with systemd
as PID 1, a real ext4 user quota, full temporary and output filesystems,
sealed offline replay after transfer, and the historical inventory
in all three modes. The test boot uses a minimal target with SELinux
disabled in the guest. It supplies its own synthetic users and no approved
hosts to the systemd unit.

The ext4 trial imposes a 24 MiB hard limit with spare filesystem blocks.
It tests delivery under quota and interrupts a range transfer after the
first committed 8 MiB. On restart the watch must finish, an independently
approved study must confirm all three ranges under the same quota, and an
offline audit must find two references, one original and no pending delivery.

`--scheduled` adds roughly three hours for 181 scheduled changes, both
triggers and 12 blocked imports. Use the same option for readback.
Inspect `trials/summary.json` and the individual serial logs. A clean
emulator exit alone does not establish guest success. Keep these results
separate from physical runtime, power-interruption and hardware tests.

## Offline ARM64 filesystem comparison

Run these **simulations** as an ordinary user on a separate ARM64 Linux
test host. Use two trusted native packages and a local kernel with
virtio PCI, devtmpfs and ext4 built in. The short Btrfs test also needs
built-in Btrfs. On Fedora 45 use an uncompressed ARM64 Image or zstd
zboot kernel, QEMU system emulation, e2fsprogs, btrfs-progs, zstd,
Python, ldd, mount, umount and ip. Use a new private directory for each
trial. No host device is mounted or passed through. QEMU has no external
network interface. The guest enables loopback for synthetic fixtures.

Set `old_pkg` and `new_pkg` to the two staged package roots, `kernel`
to a readable kernel image and `work` to an empty private workspace.
In Bash, from the project root, run the short comparisons first.

```bash
set -euo pipefail
umask 077
test_arm=(python scripts/qualify_arm64.py)
inputs=(--kernel "$kernel" --before "$old_pkg" --after "$new_pkg")
"${test_arm[@]}" "$work/pi-ext4" "${inputs[@]}"
"${test_arm[@]}" "$work/pi-btrfs" "${inputs[@]}" --filesystem btrfs
"${test_arm[@]}" "$work/small" "${inputs[@]}" --profile constrained
"${test_arm[@]}" "$work/pi-ext4" --verify
```

The default profile uses four emulated Cortex-A76 cores, 8 GiB memory
and separate system and data images. The constrained profile uses two
cores and 2 GiB. Each short test runs three alternating pairs of eight
cycles with native-only selection, followed by shared delivery readback.
`results.json` includes Linux process counters and virtual disk traffic
through sync. Guest disk writes include fixture activity. Neither counter
measures flash wear on physical media.

The separate [three-minute controller estimate](../native/tests/fixtures/archive-arm-estimate.json)
uses the pinned Milestone 13 executable as `old_pkg`. It requires the same
4-core guest, an 8 GiB virtual data disk and the original Git tree. It
keeps actual restarts, a forced kill, watch deadlines, six private
missions and one study per wave, evidence checks and a final audit.
Run with both filesystems, then extract and verify the sealed output
from each stopped guest.

```bash
for fs in ext4 btrfs; do
    for role in before after; do
        trial="$work/controller-$fs-$role"
        "${test_arm[@]}" "$trial" "${inputs[@]}" --filesystem "$fs" \
            --estimate "$role" --isolate-controller
        "${test_arm[@]}" "$trial" --verify
    done
done
```

`--isolate-controller` measures the continuously running controller
separately from the concurrent independent fault installations. Omit
this option to require the additional fault suite in the emulated
guest. Report any missed deadlines separately. Neither mode can
satisfy a formal window. Inspect `estimate.write_projection` in
`results.json` for observed rates and bytes per completed wave.
Compare total bytes only at equal work. Multiply measured bytes per
wave by the **same** daily wave count for a rate-normalized estimate.
Keep the two guest disk counters separate from the controller totals.
The guest must write nothing to its system disk.

For the independent four-hour windows use the original reference
package recorded in [portable.json](../native/tests/fixtures/portable.json).
The [guest plan](../native/tests/fixtures/portable-arm-window.json) pins
the harness to the local Milestone 12 Git object. The guest has a
read-only ext4 system image and a separate 8 GiB data image.
The [filesystem comparison](../native/tests/fixtures/portable-arm-pair.json)
uses KVM with the host CPU model and four virtual cores. An emulated
CPU can exceed the original watch deadlines during the interrupt tests.
Keep the original time limits. Use a local test host with access to
`/dev/kvm` for this comparison. Allow 20 GiB free per arm. The host
also needs Git, Bash, env, realpath, dirname, pgrep, bwrap and debugfs.
The fixture drivers and fault injection tools run outside the installed
collector. Use the short pilot to check the image first. Pilot results
cannot qualify a four-hour window.

```bash
for fs in ext4 btrfs; do
    profile=(--accel kvm --filesystem "$fs")
    "${test_arm[@]}" "$work/$fs-pilot" "${inputs[@]}" "${profile[@]}" --window before --pilot
    for role in before after; do
        trial="$work/$fs-$role"
        "${test_arm[@]}" "$trial" "${inputs[@]}" "${profile[@]}" --window "$role"
        "${test_arm[@]}" "$trial" --verify
    done
    python scripts/compare_sustained.py "$work/$fs-before/root/frozen" \
        "$work/$fs-before/window" "$old_pkg/bin/ghimera-native" \
        "$work/$fs-after/window" "$new_pkg/bin/ghimera-native" > "$work/$fs-pair.json"
done
```

Keep `plan.json`, `serial.log`, the disk images, both staged roots and
`window/` together for verification. Readback uses debugfs or
`btrfs restore` on the stopped guest. It checks file hashes against
the final console record and rechecks the measured workload. If either arm fails
or completed work differs, report the individual trials and retain the
logs. Use only an equivalent pair for a direct comparison. These runs
cannot satisfy the physical deployment gate below.

## Continuous qualification

This test uses a controlled synthetic workload. For a separately approved
service trial use the [native window recorder and offline verifier](QUALIFICATION-WINDOW.md).

Use only the synthetic development environment. Prepare a staged native
package and isolate the test volume from live data. Use a short absolute
scratch path with enough free space and inodes. Run a complete trial on each
physical target with a stable executable and fixture checkout. Keep the raw
log, package, trusted digests and a hardware record together.
Check both `df -h` and `df -i`. Allow at least one million free inodes
per simultaneous day-long mixed trial on a volume with a file-count
limit. Each study and its six missions used about 100 entries on the
ARM64 test host. At five studies per minute that is roughly 720,000
entries per day before transient work, logs and overhead. A shared
tmpfs can run out of inodes while many GiB remain available.

```sh
export TMPDIR=/mnt/test/gh
binary=/opt/test-stage/bin/ghimera-native
python scripts/sustained.py "$binary" --seconds 86400 --restart 900 --with-faults \
  > "$TMPDIR/mixed.jsonl"
python scripts/sustained_report.py "$TMPDIR/mixed.jsonl" --binary "$binary" \
  --physical --require-24h > "$TMPDIR/mixed-report.json"
```

A live report without `--require-24h` can show partial progress. Use
`--physical` only when the machine is known to be physical. The verifier
checks the binary, inputs, timing, counters, fault cycles, freshness and
final evidence counts. It rejects joined logs and never adds time across
runs. The 24-hour threshold excludes the final offline audit. Fault
installations run separately on the same host so the timed watch continues
through saturation, provider failure and recovery drills. The continuous
service itself alternates live resource limits, graceful restarts and
forced termination.

For a supplemental process-tree measurement on Linux, use
`python scripts/profile_sustained.py "$binary" NEW_LOG --seconds 3600`.
This samples worker and controller memory and descriptors. Its CPU total also
includes the fixture driver. CPU affinity on a server does not qualify a Pi.

To record the full fault-inclusive run and process-tree readings together
use the following in place of the direct `sustained.py` command. Supply new
log and trace paths. Run the same `sustained_report.py` check on `mixed.jsonl`.

```sh
python scripts/profile_sustained.py "$binary" "$TMPDIR/mixed.jsonl" \
  --seconds 86400 --restart 900 --with-faults --interval 1 --storage-interval 1800 \
  --trace "$TMPDIR/usage.jsonl" > "$TMPDIR/tree.json"
```

The trace includes isolated trial processes while they are active.
Summed resident memory double counts shared pages. Use proportional set
size (PSS) to estimate the tree's share of memory. Check `unreadable`
before interpreting peaks. File samples group regular files by store
and count logical lengths and allocated blocks in bytes. Live scans
can overlap file replacement. These estimates do not account for
shared extents, compression, metadata or write traffic at the device.
The final offline audit is authoritative for the checked evidence.

For host-wide Linux readings run
`python scripts/profile_target.py "$TMPDIR" --seconds 86400 > "$TMPDIR/cooling.jsonl"`
alongside the test in a separate terminal. It reports scratch headroom,
the hottest exposed CPU sensor, CPU cooling state and maximum frequency
settings where available. Empty lists or nulls indicate unavailable
telemetry. Host-wide readings include concurrent work.
Use the [full workflow](PRODUCTION.md#qualification) for the regression,
installation, upgrade, failure injection and sanitizer gates.

## Price publication and cleanup

On Linux run `python scripts/benchmark_reclamation.py "$binary"` with
`TMPDIR` on the trial volume. The [fixed inventory](../native/tests/fixtures/portable-reclamation.json)
uses three repetitions each of original and metadata grants. Each starts
a loopback object store, queues twelve editions, returns a 503, recovers
the sender and verifies the handoff with the sender and store service
stopped. Each run also rereads twelve private originals after cleanup.

The report separates cold native commands by phase, receiver counters,
offline verification, transferred object bodies, logical projection size
and released file allocations. Native command costs include capturing
their JSON responses. Sum `native` once for producer cost. Count network
bodies in each direction separately. Headers, connection setup and test
generation are outside those body counts. Use the concurrent handoff
trial for long-lived operation. Both cleanup passes include the cost
of checking producer ownership and every object. No real credentials
or remote endpoints are needed.

## Compare mixed writes

With `TMPDIR` on the trial volume, use the same frozen replay inputs and
alternate execution order for each pair. The first command measures a
short, mixed workload. The next two isolate a pinned SQLite reader and
monitoring overhead. The final command attributes syscall bytes and sync
time under tracing. Keep traced durations separate from throughput.

```sh
python scripts/benchmark_writes.py "$new" --against "$old" --pairs 3 --cycles 8
python scripts/benchmark_writes.py "$new" --against "$old" --slow-reader
python scripts/benchmark_writes.py "$new" --against "$old" --monitor
python scripts/benchmark_writes.py "$new" --against "$old" --tracer "$(command -v strace)"
```

Each arm starts with new state. The reference uses plain storage. The
candidate uses gzip for its journal and outbox. Both retain plain sealed
results. Each cycle adds one watch edition, six private missions and one
retired study. The driver checks every URL, source digest and observation
count against the generator, then checks the archives and pending queue
offline. It records separate startup, steady and final drain counters.
For the native-only static fixture add `--native-only` to both arms by
passing it once to the paired command. Repeat on tmpfs as a control.
Neither this burst nor the larger fixed-rate run replaces the scheduled
four-hour comparison.

### Estimate writes from a short run

Use the matching build and workload checkout with a complete log through
the last sampled edit. To estimate the cost of the observed pace, run

```sh
python scripts/sustained_report.py "$trial/log" --binary "$binary" --project-writes
```

Each counter in `write_projection` gives the measured bytes, average
bytes per completed wave, and estimated totals at four and 24 hours.
For an equal-work estimate, multiply bytes per wave by the target wave
count. For example, the reproduced reference completed 1,200 waves in
four hours. Changing the job mix, number of restarts, queue pressure
or storage medium can change these rates. The controller counters omit
independent publishers and receivers. Measure those separately.

The command requires at least one validated sample. It preserves the
measured status and any missing audit. A partial log cannot satisfy
`--require-24h` or the equal-window comparison. Never add durations
from independent runs or project successful recovery or evidence counts.

### Compare completed record formats

The optional Linux [native trial](../native/tests/parquet_trial.cpp)
compares identical records at several batch sizes. It uses Arrow C++
with JSON support, Parquet with Zstandard support, and libzstd. These
trial dependencies are confined to the test executable when the separate
production [archive option](ARCHIVE.md) is off. The existing Python
test harness drives the synthetic service. It needs no Python Arrow
package. Use the development build prerequisites in [NATIVE.md](NATIVE.md).

From the repository root, set `TMPDIR` to an existing, writable directory
on the volume to measure. A memory filesystem can show zero storage writes.

```sh
build=build/record-formats
cmake -S native -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=ON -DGHN_PARQUET_TRIAL=ON
cmake --build "$build" --target ghimera-native ghn_parquet_trial
ctest --test-dir "$build" -V -R '^ghn_parquet_trial$'
```

The first JSON result measures the original collection. The next five
compare encodings **after** collection. The service imports the frozen
4,000-row ports dataset beside a changing watch and a second mission.
Only the backfill's item rows enter the comparison. The harness checks
their keys, coordinates, version and source digest and orders the original
lines by source row. Each format gets the same file boundaries, including
the final short file. Each file is created once, synced and read back.
The trial reconstructs the exact original lines including nested fields
and their ordering. A difference fails the trial. A separate negative
check removes one publication date field and requires rejection if
reading the file would introduce a null in its place.

Each comparison reports total file lengths (`bytes`), allocated blocks
in bytes (`allocated`) and Linux output accounting (`linux_writes`, the
change in `ru_oublock` times 512 during file creation and sync). Compare
the same field across formats. Directory metadata is outside the allocated
file total. The fixture directory is temporary. Its removal, the original
source objects, controller commits and destination traffic are outside
the encoding measurements. See the [batch measurements and limits](COLLECTION-COVERAGE-PLAN.md#choose-the-record-format).

## Compare equal four-hour windows

For the Milestone 13 engineering trial use a separate, unchanged checkout
of `fbbbebf` for **both** drivers. The reference package digest and
acceptance limits are in [portable.json](../native/tests/fixtures/portable.json).
Use absolute paths, the same host, filesystem, CPU set and synthetic
environment and a new private trial directory for each arm. Start both
at the same phase of the UTC minute. The watch uses a calendar schedule.
Run from the current checkout with `frozen`, `binary` and `trial` set.

```sh
umask 077
mkdir "$trial"
export TMPDIR="$trial"
(
  cd "$frozen" || exit 1
  exec python scripts/profile_sustained.py "$binary" "$trial/log" \
    --seconds 14400 --restart 900 --with-faults --interval 1 --storage-interval 1800 \
    --trace "$trial/trace" > "$trial/resources"
) &
driver=$!
while test ! -f "$trial/log" && kill -0 "$driver" 2>/dev/null; do sleep 1; done
python scripts/verify_sustained_inventory.py "$trial" > "$trial/inventory"
wait "$driver"
python "$frozen/scripts/sustained_report.py" "$trial/log" --binary "$binary" > "$trial/report"
```

Use default storage for the baseline. For the candidate set
`GHIMERA_JOURNAL_STORAGE=gzip` and `GHIMERA_OUTBOX_STORAGE=gzip`.
Keep `result.json` plain in both trials because the frozen reader opens it
directly. Run the inventory reader during the same trial. It checks
delivered URLs and original body digests while the normal final audit
still holds the installation. Record mounts, free space, hardware, block
device activity and concurrent loads alongside the trial.

```sh
python scripts/compare_sustained.py "$frozen" "$before" "$old" "$after" "$new" > "$pair"
```

The comparison rechecks both binaries, traces and reports. It requires
equal completed work, identical evidence and the same interruption counts.
Retain any unmatched trial and repeat instead of scaling away missing
work. The daily projection multiplies each measured controller counter
by six. The separate portable handoff trial includes the independent
publisher, receiver and retry costs.

## Constrained ARM64 comparison

This supplemental Linux cgroup v2 trial caps the complete test group.
Run it in a fresh user scope with CPU, memory, swap, I/O and task accounting
available. Choose two CPUs allowed for the test user in place of `4,5`.
Use separate paths on a disk volume. A 256 MiB temporary filesystem is
deliberately filled in each isolated recovery trial. The group limit
includes that allocation, the test drivers, page cache and kernel memory.

```sh
systemd-run --user --scope --quiet --collect \
  -p CPUQuota=100% -p MemoryHigh=512M -p MemoryMax=768M \
  -p MemorySwapMax=0 -p TasksMax=128 -p IOAccounting=yes \
  taskset --cpu-list 4,5 "$(command -v python)" scripts/profile_sustained.py \
  "$binary" "$TMPDIR/constrained.jsonl" --with-faults --constrained \
  --seconds 61200 --restart 900 --interval 1 --storage-interval 1800 \
  --trace "$TMPDIR/group-trace.jsonl" > "$TMPDIR/group.json"
python scripts/sustained_report.py "$TMPDIR/constrained.jsonl" \
  --binary "$binary" > "$TMPDIR/group-verified.json"
jq -e '.cgroup.full_trial' "$TMPDIR/group.json"
```

The two CPUs share one CPU of compute per 100 ms period. A different
group configuration fails before admission. The trace records aggregate
counters about once a minute, alongside the separate process-tree samples.
Inspect `memory_events`, `pids_events`, `cpu` and per-device `io` before
and after the run. Report throttling and cache reclaim separately from
process memory. Short checks with `--seconds 180 --restart 60` must
return `full_trial=false`. Only the complete
[17-hour profile](../native/tests/fixtures/resilience-scope.json) with
nine fault cycles qualifies this comparison. The independent physical
24-hour gate remains required.

To measure admission rates under the same ceiling, run the disk profiles
in [the fixed-rate trial](#measure-a-single-host-under-steady-demand) with
the same `systemd-run` and `taskset` prefix. Add `--constrained` to
`benchmark_arrivals.py`. Initial and final cgroup counters include setup,
readback, optional key replay and teardown. Use their differences for CPU
and I/O. Kernel peaks are cumulative within each scope. Give each binary
its own fresh scope when comparing those peaks. Limit comparisons to disk
profiles because a memory filesystem also counts against the memory cap.
