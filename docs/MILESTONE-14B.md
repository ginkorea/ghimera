# Milestone 14B · Live qualification of Ghimera 1.0.0 RC1

**Status — formal qualification pending.** This plan grants no access or
permission to deploy. Use the exact packages from the [14A manifest](MILESTONE-14A-RC1.json).
A separately authorized installation check on an existing Pi does not meet
the workload, monitoring or duration requirements below. Keep that
installation and its delivery route separate from the formal trial.
Use disposable targets for storage exhaustion, power loss and takeover.
Each additional deployment and any publication need their own approval.

Review the [board extraction finding](MILESTONE-14A.md#board-extraction-finding)
before setting the run card. Include a valid account with a blank nickname,
a named account, a reply and an unchanged revisit in the controlled checks.
Require exact original readback, valid author fields, complete threads
and no duplicate after revisit. RC1 cannot clear that case. A corrected
candidate needs its own recorded package hashes and fresh windows.
Also check [link validation](MILESTONE-14A.md#link-validation-finding)
with a Unicode hostname, a malformed hostname and two URLs separated
by non-ASCII whitespace. Verify every valid reference, the source text
and the recipient receipt. Reconcile rejected batches individually.

## 1. Freeze the trial record

The deployment owner and recipient operator should sign off on a private
record per target. Replace every placeholder before starting.

| Record | Required details |
| --- | --- |
| Target | `<asset>`, x86-64 server, ARM64 server or 8 GB Pi 5, kernel, OS libraries, CPU, memory, cooling, power meter, intended system and data devices, filesystems, mount options, device identifiers and initial free blocks and inodes |
| Software | `<14A source revision>`, `<package SHA-256>`, executable and installed manifest hashes, optional libraries, browser or model assets, service units and effective settings |
| Authority | `<owner>`, `<approver>`, `<start and expiry>`, approved sites, modes, access decisions, credentials by reference, permitted actions, disclosure and retention grants, explicit exclusions and stop contacts |
| Work | `<normal load by mode>`, per-period verified delivery minimums, source publication inventories where available, polling windows, time and byte limits, host and provider caps, total spend, worker limits and maximum backlog age |
| Evidence | `<producer>`, `<installation>`, `<recipient and prefix>`, known starting heads, archive format, holds, reserves, retention, protected locations, independent verifier and anchor custodian |
| Recovery | `<known good package and policy>`, `<verified backup and witness>`, latest external high-water marks, drain deadline, rollback operator and incident log |

Run each intended hardware, storage, transport and library combination.
Use separate ext4 system and data volumes for the reference deployment,
including the 4 TB data configuration when intended. Compare Btrfs only
on separate test media. Use physical targets for all physical claims.
No projection, emulator, joined window or quiet period satisfies that gate.

Allocate one fenced trial installation, private service account, producer
identity, control socket, state, output, journals and recipient namespace
per target. Keep credentials, grants, billing and downstream import isolated.
Exclude overlapping active work. If overlap is essential, plan a handoff
of ownership before the trial. Never submit real paid work twice to
test deduplication. Keep triggers and automatic deletion off unless separately
reviewed. The optional A15 recovery integration belongs only in a separately
approved compatibility installation.

## 2. Check admission and baseline recovery

1. Independently compare the retained tarball hash to the 14A manifest.
   Extract into an empty, administrator-owned directory on the compatible
   target. Verify the complete `SHA256SUMS` and `bin/ghimera-native version`.
   Record target library paths and hashes. Stop for a new qualification
   decision if a binary, dependency, platform or build has changed.
2. Follow [installation and preflight](PRODUCTION.md) and
   [publisher provisioning](PUBLICATION.md). Use the real service accounts,
   approved native research configuration and least required access.
   Check effective settings and resource, host and provider limits before
   enabling any workload. Bind `<approved equipment record>` and all
   configuration inputs in the [observation profile](QUALIFICATION-WINDOW.md).
   Keep secrets and sensitive paths out of shared reports.
3. Exercise a bounded subset and read the first delivery from the recipient.
   Verify owner, grant, version, original bytes, relationships and counters.
   Verify distinct approvals on a watch, bounded mission and research run.
   Use [archive inspection](ARCHIVE.md) to measure eligible copies and
   exclusions. Prove a restore away from the producer before approving
   retirement. Check an independent restore from a fenced backup.
4. Drain the subset. Rehearse service startup, automatic restart and clean
   shutdown separately. Reconcile uncertain outcomes before any retry.
   Establish the new starting heads with queues empty. Preserve these
   manifests, balances and counters independently. Do not count the subset
   toward the qualifying window.

## 3. Observe one continuous day per target

Use the packaged collector and publisher systemd services. Obtain explicit
approval of the final workload and plan digest before starting it.
Use the [native recorder and verifier](QUALIFICATION-WINDOW.md) in `live`
mode. The shipped example is a short synthetic rehearsal. Set at least
86,400 continuous seconds per target. A working schedule uses 30-second
samples, a 60-second maximum gap, 3,600-second load periods and 600 seconds
for final drain. Set positive, representative delivery minimums for **each**
mode in **every** period. If the intended mix cannot establish a minimum,
keep that qualification open.

With `bin`, `profile`, `work` and `socket` set to the approved physical
paths, use a new private workspace. Retain each approved digest independently.

```sh
umask 077
"$bin" qualification plan "$profile" >"$work/plan.json"
# Review the plan, then run the observer in a separate terminal.
"$bin" qualification record "$profile" "$approved_plan_sha256" "$work/activity.jsonl" \
    >"$work/record.json"
```

Begin admissions after the first sample. Run the approved schedules,
manual work and independently approved templates at deployment load.
Compare publisher inventories and an independent clock to acquisition
times. Watch for stalled queues, source errors, health changes, retries and
deadline pressure. At the end of the workload window, request drain from
the control terminal and leave both services running until recording seals.

```sh
"$bin" profiles api "$socket" /v1/operations/drain '{}'
"$bin" profiles api "$socket" /v1/operations
"$bin" profiles api "$socket" /v1/operations/publication/checkpoints
```

Record through drain, checkpoint and shutdown. Stop both services and
fence writers before the offline audit. Place the receiver's own read-only
copy at the approved stream paths. Preserve the sealed log digest off-host.

```sh
"$bin" qualification verify "$profile" "$approved_plan_sha256" \
    "$work/activity.jsonl" "$retained_log_sha256" >"$work/verified.json"
```

Report time to detection, independent verification and drain at p50, p95,
maximum and by source. Count eligible, unavailable, late, repeated, refused,
withdrawn and missing editions separately. Distinguish known omissions
from unknown publisher inventory. A successful delivery can establish
the bytes collected. It cannot demonstrate that an unseen publication
never existed. Require all known eligible evidence under sufficient
approved budgets and explain each exclusion.

Record logical bytes, Linux charges and device writes separately. Measure
producer, worker, recorder and receiver costs through exit. Avoid adding
overlapping process, cgroup and device counters. Record CPU, RSS, queue,
file descriptors, network bytes, allocated blocks, free inodes, WAL peaks,
reusable pages, retained growth, reclamation and forecast reserve exhaustion.
Capture power, temperature, throttling and device health on an independent
timeline. A missing sensor reading remains unknown. Provide external
measurements to close any required gaps.

## 4. Run the controlled comparisons separately

Use disposable installations with synthetic inputs and the same frozen
binaries. Keep fault injection and comparison traffic away from live sources,
trial queues and recipient namespaces. Preserve raw counters and inventories.

| Exercise | Required proof |
| --- | --- |
| [Changing sources](RESILIENCE.md#measure-portable-delivery-under-a-changing-source) | Complete independent and after-publication one-hour profiles at 2 and 6 offers/s. Vary source delay and destination speed, including outages. Bracket the passing rate with repeat runs. At a claimed rate require every edition, zero client misses or refusals, both watches current within three polls, complete drain and request-free replay. |
| [Mixed writes](RESILIENCE.md#compare-mixed-writes) and [four-hour run](RESILIENCE.md#compare-equal-four-hour-windows) | Run at least three alternating equal-work pairs on matched ext4 and Btrfs storage. Include idle, unchanged, monitored, pinned-reader, 48-mission and study profiles and a continuous four-hour comparison. Count commits, syncs, publisher, backup, restore and cleanup. Report versions per hour and per GB, p95 latency and separate observed-rate and equal-work daily estimates against 5/25 GB and 3/10 GB stretch. Explain any miss and its operational impact. |
| [Constrained capacity](RESILIENCE.md#constrained-arm64-comparison) | Complete 17 hours, all nine fault cycles and offline audit. Measure 7,200 and 72,000 studies and 2,048, 20,480 and 72,000 missions. Verify every retained key, compare actual allocation to forecasts and repeat ten post-warm-up retention windows with interrupted maintenance. Verify 12,000 and 120,000 row segmented imports, changed validators, bounded workspace and continued fresh work. |
| Recovery and upgrade | Interrupt actual power **only on disposable hardware** at acquisition, write, checkpoint, debit, publication, receipt, conversion and cleanup. Recover both backup formats, transfer a fenced copy to a second physical host, reject stale, copied, missing and reused witnesses. Rehearse mixed Python/native migration and rollback. Preserve approvals, ledgers, cursors, receipts, citations and byte-exact evidence. |
| Receiver interoperability | Qualify every intended directory and S3-compatible endpoint against its real permissions, conditional creation, quotas, maximum objects and readback. Use three independent producers with overlapping synthetic observations and an unrelated feed. Test lost replies, retry, gaps, reordering, conflicting owners, expiration, withdrawal and revocation. Take producers and SQLite offline. Require every authorized occurrence, version, link, coordinate, original and citation. Refuse unsupported schemas, substitutions and unauthorized originals. |

## 5. Stop, reconcile and decide

Immediately pause affected work for any authorization or disclosure mismatch,
unexplained charge, lost or conflicting evidence, duplicate admission or
delivery, recovery reserve breach, runaway backlog, thermal or device alarm.
Stop qualification on missing samples, restart, changed builds, scope or
mounts, load shortfall or failed final verification. Keep logs, partial
runs, trusted anchors and destination objects. Preserve uncertain outcomes
for operator review. Never fill a gap by joining runs or extrapolating.

Drain eligible work if safe. Stop and fence all writers. Reconcile each
pending identity with independent provider and recipient records. Follow
[backup and restore](RESILIENCE.md#backup-and-restore),
[cold transfer](RESILIENCE.md#cold-handover-with-a-one-use-witness),
[reader rollback](OPERATIONS.md) and [publisher rollback](PUBLICATION.md#migration-and-rollback).
Restore into a fresh directory only after verifying the package, backup,
witness and latest state. Reject any downgrade that would forget new
authority changes, debits, admissions or completions. Keep service stopped
if the prior reader cannot represent current state. Verify one owner,
recheck agreements and only resume with explicit approval.

Retain one signed decision per target and recipient. Include artifact hashes,
approvals, observed inventory, measured limits, unknowns, failure records,
reconciliation, recovery timings and the complete offline audit. Require
zero lost committed evidence, duplicate logical records or deliveries,
unexplained debits, unauthorized activity or expansion of authority.
Keep unmet [roadmap checks](COLLECTION-COVERAGE-PLAN.md#qualification-checklist)
open. A code correction requires a new candidate, affected software checks
and fresh qualifying windows. Never pool time across binaries.
