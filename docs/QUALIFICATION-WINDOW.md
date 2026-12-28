# Verify a continuous service window

The native `qualification` command observes a separately approved pair
of processes. It uses the local collection API and Linux counters. It
cannot start a mission, enable a trigger, grant access, acknowledge
a delivery, clear a hold or declare a hardware pass. Keep the
[continuous synthetic benchmark](RESILIENCE.md#continuous-qualification)
separate. Its known inventory, timed faults and deadlines remain required.

## Rehearse without live traffic

From a development checkout, run the test with an isolated, unpacked
package and its original `.tar.gz` sibling. It creates its own disposable
installation. The test driver uses Python. Both services, the observer
and the offline verifier use the packaged native executable.

```sh
python native/tests/qualification_window.py "$stage"
```

The test fills in the [profile example](../examples/qualification-window.json)
with private paths and a publisher PID. It exercises three modes and an
intermediate recipient checkpoint. The short first run must refuse a
delivery that lands after its workload window. The second verifies a
complete window and rejects changed packages, spliced or gapped logs,
damaged recipients, conflicting checkpoints and a changed approval.

## Prepare a separate trial after approval

Use a new installation and producer namespace. Leave the established
deployment untouched. Prepare the [recovery bundle](RESILIENCE.md#backup-and-restore)
and [publisher](PUBLICATION.md) under their real service accounts.
Retain the release manifest, executable, original tarball and installed
`SHA256SUMS`. Set private configuration and log directories to mode 0700
and the profile to 0600. Keep trial files outside the bundle.

1. Use absolute, physical paths. Select the unpacked package directory
   containing `bin`, `lib`, `deploy` and `SHA256SUMS`. Run the exact
   installed `ghimera-native` for every command. Use a service account
   that can read the Unix socket, process counters and relevant stores.
2. Start the native collector with `api --native-only` and the native
   publisher with `publish serve`, both using the approved publication
   configuration. Enable the research service and check each dependency
   before admitting work. Set `publisher_pid` from the publisher unit's
   `MainPID`. Add the decisions, service file, site definitions, catalog,
   research recipe, target equipment description and any other approved
   input files to `inputs`. Keep secrets in their separate credential
   store. The profile and publication policy are included automatically.
3. Map each approved destination ID in `recipients` to its independent
   `portable/v1/PRODUCER/DESTINATION` directory. For object storage, make
   the exact approved prefix available for offline readback at that path.
   Include the ownership marker, all completed manifests and every
   referenced object. A local export from the collector cannot establish
   what the recipient holds.
4. For the approved live trial select `kind` of `live` and at least 86,400
   seconds. A live profile rejects replay and test servers. A rehearsal
   requires replay. Set `seconds`, `interval_seconds`, `max_gap_seconds`,
   `load_period_seconds` and `drain_seconds` explicitly. For a day, 30 s
   sampling, 60 s maximum gap, hourly load periods and a 600 s drain
   are a starting point. Each period must contain an integral number of
   at least three samples. Each measurement window must contain whole
   periods. Choose positive approved `minimum` counts of new, verified
   **deliveries** in every period for each mode. The receipt count is
   separate from the record count. Set actual deployment load targets
   before the trial. Include both collector and independent receiver costs.
5. Set `reserve_bytes` and `reserve_inodes` for the state volume. The
   latter applies on filesystems with fixed inode pools. Otherwise the
   counter is null. The publisher's per-volume recovery reserves also
   apply. Collect the device, system and data volume counters independently
   on every target.
6. Supply real sysfs sensor paths for `temperature_millicelsius`,
   `power_microwatts` and `throttled` under `sensors` when available.
   Each resolved file must be a numeric device reading under `/sys/devices`.
   Missing readings are unknown. Use separately timestamped external
   measurements for unsupported hardware sensors. Document any remaining
   gaps in the physical decision.

## Record once

Start with idle queues and a known recipient checkpoint. Independently
verify any existing prefix. Use a review destination that cannot be
rewritten by the process under test. These examples assume a private
workspace, an approved profile and the target's installed executable.

```sh
umask 077
"$bin" qualification plan "$profile" > "$work/plan.json"
```

Compare the three build hashes with the retained release manifest and
check the approved input files, grants, hardware, sampling limits and
workload before accepting `plan_sha256`. The review binds the executable,
process start identities, host and boot digests, installed catalog,
resource policy, activation, publication review and input digests.
Record the approved plan digest outside the monitored installation.

```sh
"$bin" qualification record "$profile" "$approved_plan_sha256" "$work/activity.jsonl" \
    > "$work/record.json"
```

The log must be new. After its first complete sample, start the agreed
workload. The observer syncs each sample, records wall time and Linux boot
time, and links the exact bytes to the preceding line. The recorder checks
the service and publisher identities each time. Restarting either process,
remounting the state volume, changing approval, altering the input files,
skipping a sampling slot or breaching a recovery reserve invalidates the
window. Record the separate automatic restart exercise outside this window.
Always start a fresh window following interruption.

After the last qualifying workload sample, stop new submissions. Use
[drain](OPERATIONS.md) and allow the publisher to finish all outstanding
work before the drain deadline. The observer seals the log only after it
sees the drained service and empty queues. Draining time cannot make up a
missed workload minimum. If the command fails, preserve the incomplete
log, stop affected work and reconcile outstanding outcomes. Never append,
splice, retime or reuse the partial run.

Store `log_sha256` from the completed recording separately under independent
custody alongside the approved plan digest. The chain detects edits
relative to these trusted anchors. It supplies no signature and cannot
establish the honesty of a compromised host or of an untrusted log owner.

## Verify after stopping both services

Keep the installation fenced against new writers. Keep the exact approved
profile, input files and installed package available. Read the recipient's
independent copy. The verifier makes no live source requests.

```sh
"$bin" qualification verify "$profile" "$approved_plan_sha256" \
    "$work/activity.jsonl" "$retained_log_sha256" > "$work/verified.json"
```

Verification repeats the bundle audit, requires the local queue and offline
stream heads to agree, and walks the complete delivered evidence including
originals, relationships, coordinates and citations where required. It
checks the intermediate manifest digests in order. Material present at
the first sample is verified but excluded from new workload counts.
The period of first observed contiguous verification determines when a
delivery counts. Preserve receipt-level timestamps for latency analysis.

Compare `activity` with the separate observer costs in `record.json`.
Logical writes are `wchar`. Linux `write_bytes` measures writes charged
to each process. A systemd unit's optional cgroup counters include workers
and overlap the main process. Shared device sectors include other writers.
Keep these measures separate. Use the process start through the final
log readback for recorder cost and the first through final samples for
service deltas. Sampled RSS and descriptor peaks are lower bounds.

A successful report verifies the observations and the delivered prefix.
It never estimates unobserved editions, fills in missing sensor coverage
or grants a physical or production pass. Reconcile the report with
publisher inventories, permission records, provider charges, receiver
records, independently measured resource use and the
[remaining live gates](COLLECTION-COVERAGE-PLAN.md#qualification-checklist).
