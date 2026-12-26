# Milestone 6 engineering assessment

**Decision — 191 native capabilities and one partial integration. The
192-capability goal remains open.** Supervised evaluation is reasonable on
the tested host for qualified configurations. Unattended production and
release approval remain open.

## Coverage

All 192 capability IDs, descriptions, Python implementation paths and
Python test file references match the Milestone 5 baseline `f0cdb33`.
The gate maps 134 native source files, 217 base cases and 109 Python test
files. The combined build requires eight more positive inference cases.
These checks establish traceability and exercise synthetic behavior.
They cannot demonstrate universal compatibility with every real provider,
model or configuration. The Python implementation and its tests are unchanged.

| Classification | Milestone 5 | Milestone 6 |
| --- | ---: | ---: |
| Native, including optional builds | 188 | 191 |
| Partial | 2 | 1 |
| Python only | 1 | 0 |
| Missing library backend | 1 | 0 |

- **C41** adds a native Tokenizers adapter to the sealed ONNX worker.
  The original WordPiece contract remains available. The synthetic BPE
  case exercises normalization, pair encoding, exact logits, full-pair
  budget enforcement and refusal of changed or malformed artifacts.
- **C42** loads PyTorch safetensors directly. A small C++ inference engine
  supports the BERT, RoBERTa and XLM-R classifier families without LibTorch
  or conversion. This keeps the existing data-only artifact contract and
  avoids executing serialized code. The reference generator used CPU
  PyTorch 2.8.0 and Transformers 4.57.6 on synthetic weights. Six native
  scores across three precisions matched within 0.000002 absolute error.
  Replay succeeded with altered weights while new preparation refused.
  Other architectures, custom model code and tokenizers without a usable
  serialized JSON representation are outside this native contract.
- **D20** has worker-free paths for the six built-ins. Research can bind
  a complete native reader by digest, including standard layout, tables
  and OCR. Plain publisher PDFs can use PDFium. Changing the reader or
  its declared input limit fails closed. Existing Python worker bindings
  remain available. Third-party Telegram and AIS protocol plugins and
  externally configured service commands require separate runtime review.
- **A15** moved from Python only to partial. Native policy validation,
  scoped local provider diagnostics, attempt limits and redacted hold
  evidence are available. Authorized recovery in the existing Python
  implementation includes clearance handling. The native implementation
  does not automate verification or transfer clearance cookies. Provider
  status cannot release a host or authorize another fetch. See the
  [A15 handoff](../CHALLANGE-HANDOFF.md) for the subsequent decision to
  retain recovery in the Python collector and the open qualification work.

The [inventory](../NEXT-STEPS.md#the-192-capabilities) records these
boundaries. The strict gate below currently exits nonzero with A15.

```sh
python scripts/capabilities.py --onnx --tokenizers --full-native \
  --test-log build-models/Testing/Temporary/LastTest.log
```

## Qualification

- ARM64 Linux Release builds passed six CTest suites each. The lightweight
  build passed 506 native cases and the combined ONNX Runtime 1.26.0 and
  native Tokenizers 0.23.2 build passed 514. Neither log reported a skip.
  The Python gate passed 2,194 tests in 1,371.72 s, plus Ruff and mypy.
- A separate Tokenizers-only build passed direct classifier tests,
  package installation, restore and sealed preparation of all three
  families. The combined build also prepared the synthetic ONNX model.
  The [verification driver](../scripts/verify_native_models.py) removes
  Python from the collector's PATH and checks tamper refusal for each model.
- Four ASan, UBSan and leak-check shards passed 506 base cases. The
  Python-record replay test also passed under instrumentation. Sealed
  subprocesses used the normal test executable because their address-space
  limit conflicts with the sanitizer runtime. A separate local instrumented
  check exercised the C++ weight loader and 1,000 forward passes for each
  family, including rejection of invalid IDs. Rust internals and ONNX
  Runtime were outside sanitizer coverage.
- Eight focused TSan tests passed. Static analysis covered scheduling,
  maintenance, delivery, worker, gateway, research binding and ranker code.
- A cross-compiled Linux x86-64 build passed 20 selected native tests
  under QEMU, plus installation, restore and an overdue-watch recovery
  check. The physical machine was an ARM64 ASUS Zenbook A14. No physical
  x86-64 server or Raspberry Pi was available.
- The staged lightweight package was byte-identical across two
  staging runs. Its SHA-256 was
  `4a2d7d248ab365d01c98c08fee987af1aa8c27d4a8b8670df44e96a59fc95131`.
  The systemd unit passed static verification. Installation, upgrade
  from the previous executable, rollback, backup verification and
  independent restoration passed. Isolated state and scratch volumes
  recovered from byte and inode pressure. A full snapshot volume left
  no partial backup. No production service was installed or restarted.

## Sustained workloads

Synthetic replay ran on isolated 4 GiB scratch filesystems. Mixed
workloads included standing collection, bounded missions, periodic
research and live limit changes. The earlier build preceded the storage
and gateway changes. The final package was tested separately. CPU and
RSS refer to the parent process. Descriptor counts are sampled.

| Trial | Seconds | Bounded | Research | Restarts | Forced | CPU s | Peak KiB | Max FDs | Originals checked |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Early mixed | 1200.28 | 17442 | 230 | 4 | 2 | 82.93 | 40500 | 16 | 34884 |
| Final package burst | 300.19 | 78654 | 0 | 4 | 2 | 328.3 | 36232 | 16 | 157308 |
| Final package mixed | 360.65 | 5274 | 69 | 2 | 1 | 25.38 | 39392 | 15 | 10548 |

The audits reported healthy SQLite state, no pending deliveries and no
pending events. The fixture inspects and forgets completed local missions
while retaining their originals. Recovery after a crash in the middle of
a request is covered separately by the integration tests. These workloads
exercise process interruptions, distinct from a power loss on physical media.

## Deployment and remaining risks

The [benchmark report](NATIVE-BENCHMARKS.md#milestone-6) covers paired
storage, latency, overhead and throughput comparisons. Btrfs workload
write bytes fell 7.4% at one slot and 12.5% at three slots. Fresh database
startup writes fell about 89%. Short in-memory trials showed variation.
The larger repeat did not reproduce a three-slot throughput decrease.

Follow the [deployment procedure](PRODUCTION.md), [reader binding](NATIVE.md#pinning-a-research-document-reader),
[model approval steps](OFFLINE_RERANKING.md#preview-and-approve-a-policy-change)
and [gateway safety limits](CHALLENGES.md#native-provider-diagnostics).
Run preflight under the actual service account. Preserve old journals
and corpus identities when approving new model policies. No implicit
model conversion or upgrade occurs.

Qualification still needs representative model accuracy, real model
memory budgets, approved optional dependencies and target-specific
storage endurance. The system curl builds did not qualify the optional
browser fingerprint library. Real external delivery and live gateways
were excluded. Complete physical Pi and server tests under systemd,
including power interruption, media wear, a 24-hour mixed workload and
cross-host reconciliation of revocations and downstream receipts.
Keep the native coverage gate separate from operational release approval.

## Recommended next milestone

Qualify the packaged service on physical ARM64 and x86-64 targets, run
long-duration disk-backed workloads, and validate the approved production
models against accuracy, latency and memory budgets. Resolve the remaining
A15 scope with the operator before considering a 192-capability claim.
Keep human verification explicit and preserve access refusals.
