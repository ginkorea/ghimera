# Milestone 14A engineering controls

The [frozen inventory](../native/tests/fixtures/archive.json) pins the clean
predecessor, package and three existing inventories. Its publication executable
is byte-identical to the M13 control. The separate reference was built with
GCC 16.2.1, CMake 4.3, Ninja, Release, BUILD_TESTING=ON and default native
options. Use `scripts/package-native.sh` on that build. Measurements use
the same ARM64 Linux host, 18 logical CPUs, 30 GiB RAM, NVMe Btrfs with
compress=zstd:1 and 414 GiB free at the start. Set TMPDIR under the checkout
for disk comparisons. The overload harness pins four CPUs.

## Frozen turnover

Run `python native/tests/archive_turnover.py /path/to/ghimera-native`.
The source generator pins both the original bytes and their ordered digest.
Each of eleven windows admits five editions of one watch article with
distinct source bytes. A single original contains 576 KiB of deterministic
entropy outside the extracted text. The first window warms the store. Score
the next ten separately. Check the article, each edition in order, original
link, watch run, grant, receipt and readback after removing the collector.
The second seed is reserved for the final variation.

The old native route with gzip originals recovered 55 of 55 editions and
43,256,776 original bytes. The producer grew from 16 files and 3,874,816
allocated bytes after warm-up to 116 files and 33,918,976 allocated bytes
(33,640,581 logical length) after drain. Count all producer stores, including
databases and receipts. Count the independently mounted recipient separately.
The frozen producer ceiling is 8 MiB and 64 regular files after each drain.
Keep 16 MiB free, 64 inodes and 32 MiB scratch allowance. Stress failures,
retention proofs, replay effects and ceilings are pinned in the inventory.
A missing record or a permanently deferred edition fails the run.

## Cost controls

Use the [mixed write](RESILIENCE.md#compare-mixed-writes) eight-cycle
comparison with three alternating pairs. At baseline the M13 arm wrote
4,376,437 / 4,362,229 / 4,368,669 logical bytes and 105,316,352 /
106,848,256 / 102,191,104 Linux-accounted bytes in steady operation.
Full-process Linux charges were 106,991,616 / 108,552,192 / 110,002,176
bytes. Include the full startup and drain splits with the final results.
Preserve the controller's original cadence separately for daily estimates.
Keep the original mixed, monitored, pinned reader, idle, changing-source
and overload profiles, deadlines, limits and acceptance checks from the
[engineering goal](MILESTONE-14A-GOAL.md). Use short pilots only.
