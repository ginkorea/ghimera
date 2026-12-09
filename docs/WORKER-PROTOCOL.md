# `ghimera.worker/1`: Python as worker plugins of the native core

Owner, 9 Dec 2026 (D8): converge in C++ from the start; Python stays only where there is no
native equivalent: browser rendering, docling/OCR and PDF text, Telethon, the mission planner.
Those run as **worker processes** the native core starts and talks to over a pipe.

## The wire

The core starts the worker (`ghimera-native ... --worker "python -m ghimera.native_worker"`) and
writes one JSON object per line to its stdin; the worker writes one answer per line to stdout.

```json
{"schema": "ghimera.worker/1", "id": "7", "op": "pdf_text", "body_b64": "JVBERi0x..."}
{"schema": "ghimera.worker/1", "id": "7", "ok": true, "text": "..."}
{"schema": "ghimera.worker/1", "id": "8", "ok": false, "code": "unavailable", "detail": "..."}
```

* `id` matches an answer to its request; an answer to a request that already timed out is skipped.
* `hello` is the first request; its answer lists the `ops` this worker serves, so the core asks
  only for what is there (a node without pypdfium2 does not advertise `pdf_text`).
* Every failure is an answer with a `code`. A worker that exits or stays silent past the
  deadline (120 s) is a refusal on that one page (`worker_failed`), never the run's failure.
* Bounds: an answer is at most 64 MiB; a PDF at most 32 MiB.
* The worker never fetches and never writes: the core owns the network, the policy and the sink.

## Ops

| op | worker | today |
|---|---|---|
| `hello` | all | ✔ |
| `pdf_text` | `ghimera.native_worker` (pypdfium2) | ✔ |
| `detect_language` | `ghimera.native_worker` (lingua) | ✔ |
| `render` | the browser worker (patchright) | refused `unavailable`; next |
| `read_document` | docling/OCR | next |
| `collect_stream` | protocol plugins (Telethon, Jetstream filter, YouTube quota) | designed: the plugin asks the core to fetch, pace and sink; next with the social sources |
| `plan` | the mission planner | missions stay a Python broker job until they move |

## Protocol plugins (Telegram, Bluesky, YouTube, Naver, Reddit)

These are not one page at a time; a plugin runs a session. They use the same pipe with two
more message kinds, so the core still owns pacing, policy, state and the sink:

* the plugin asks `{"op": "fetch", "url": ...}` and the core answers with the response
  (through the terms gate, pace and robots) — a plugin never opens its own HTTP connection;
* the plugin emits `{"op": "item", "item": {...taipan.external-item/2...}}` and the core checks
  and stores it through the same sink, under the same cap, USPI hold and terms decision;
* MTProto (Telethon) is the one exception that cannot go through the core's HTTP fetch: its
  connection stays in the worker, its rate is the core's pace for that host, and its items go
  through the core's sink.
