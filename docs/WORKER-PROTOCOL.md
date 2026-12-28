# `ghimera.worker/1`: Python as worker plugins of the native core

The native collector can start Python workers for browser rendering, document extraction, and
Telethon. It communicates with each worker over a pipe. A mission planner issues commands through
the [local collection API](COLLECTION-API.md).

## The wire

The core starts the worker (`ghimera-native ... --worker "python -m ghimera.native_worker"`) and
writes one JSON object per line to its stdin; the worker writes one answer per line to stdout.

```json
{"schema": "ghimera.worker/1", "id": "7", "op": "pdf_text", "body_b64": "JVBERi0x..."}
{"schema": "ghimera.worker/1", "id": "7", "ok": true, "text": "..."}
{"schema": "ghimera.worker/1", "id": "8", "ok": false, "code": "unavailable", "detail": "..."}
```

* `id` matches an answer to its request. An interrupted worker is restarted before another request.
* `hello` is the first request; its answer lists the `ops` this worker serves, so the core asks
  only for what is there (a node without pypdfium2 does not advertise `pdf_text`).
* Failures return a `code`. The core records an exit or missed deadline as a refusal for the
  affected operation. The default worker deadline is 120 seconds. Time waiting
  for the shared worker counts toward the deadline. A request that expires or
  is cancelled in that queue returns without interrupting the active operation.
* Bounds: an answer is at most 64 MiB; a PDF at most 32 MiB.
* The `pdf_text` and `publisher_pdf` responses may include `links` alongside the
  extracted text. These are authored HTTP(S) URI annotations. The collector
  validates them and stores up to 200 as evidence without fetching their destinations.
* The core owns source fetching, source policy, and the sink. An optional search operation queries
  its configured provider and returns only leads.

## Ops

| op | worker | today |
|---|---|---|
| `hello` | all | ✔ |
| `pdf_text` | `ghimera.native_worker` (pypdfium2) | ✔ |
| `publisher_pdf` | a deployment's own publisher worker (for one, a pypdf text-layer reader) | ✔ |
| `detect_language` | `ghimera.native_worker` (lingua) | ✔ |
| `ground_search` | `ghimera.native_worker` with a private search-provider binding | ✔ |
| `render` | `ghimera.native_worker` with the isolated patchright renderer | scoped HTML DOM and response evidence |
| `attended_page` | `ghimera.native_worker` with `--attended-browser FILE` | one page from the tab a person keeps open: its DOM with evidence, or `barrier` when it shows a login, a paywall or a human check |
| `read_document` | `ghimera.native_worker` with the existing offline Docling extractor | pinned PDF and DOCX conversion with parse evidence |
| `telegram_poll` | installed Telethon adapter | bounded MTProto history, per-operation authorization, and native delivery |
| `aisstream_window` | installed AISStream adapter | compressed WebSocket acquisition, connection authorization, and coordinate-free native delivery |
| `plan` | the mission planner | the Python broker submits leads to the acquisition API |

## Native operation selection

The six operations built into `ghimera.native_worker` have direct native
implementations. The core calls the selected reader or service directly.
The optional worker protocol and its `hello` message remain unchanged.

| Built-in operation | Native selection |
| --- | --- |
| `pdf_text` | `--documents FILE` with PDFium. Also reads plain publisher PDFs when no publisher plugin is selected. |
| `read_document` | `--documents FILE` with a matching site digest or [research binding](NATIVE.md#pinning-a-research-document-reader) |
| `detect_language` | `--detect-languages` or the site's language rules |
| `ground_search` | `--search FILE` with an approved service or corpus |
| `render` | `--browser FILE` with the native isolated DevTools binding |
| `attended_page` | `--attended-browser FILE` with the authorized human browser binding |

Preflight and the control API's capabilities response expose
`native_operations` separately from `worker_operations`. Site-specific
rules can still restrict an operation. Use `--native-only` to reject
`--worker` and `--worker-pool` before launching a plugin. Preflight
also checks selected native browser and isolation executables, research
document bindings, configured model files and reranking support.
Check `runtime.operations` for the selected implementations of research,
publication, verification and maintenance. The [native publisher](PUBLICATION.md)
runs separately and requires its own reviewed destination. Operators
remain responsible for qualifying the packages, dynamic libraries,
external services and any separately configured programs they install.

The published worker accepts injected protocols. Deployments supply
`telegram_poll` and `aisstream_window` separately. They are outside the
six built-ins and unavailable with the external worker disabled. Native
model scoring uses a separate sealed helper. See
[local ranking](OFFLINE_RERANKING.md#native-cpu-reranking).
The optional Python worker still accepts repeated `--only` selectors.

## Offline document conversion

Start the existing Python worker with `--document-config /path/to/private-config.toml`
to advertise `read_document`. The configuration uses the existing
`document_extraction` policy, interpreter, artifact manifest and offline OCR settings.
Set `document_config_sha256` on a `ghimera.watch/2` site to that policy's
`content_digest()`. The same site recipe can run as a standing watch or a mission.
Sites without the pin use their ordinary extraction routes.

Repeat `--document-config` to load several policies in one worker. Each
request selects a policy by its pinned digest. Load both policies before
rotating a standing revision so queued runs can finish with their original
policy. The collector still uses one shared worker slot.

The worker advertises `document_policy_digests` in the `hello` response.
The daemon publishes this inventory through its private socket and uses it
to check recipes before accepting a configuration, starting a collection or
refreshing a standing publisher. Earlier workers can omit the inventory and
validate the pin during the operation. Restart the daemon after changing
the installed policy set. If a worker restarts during a collection, the
daemon checks its new inventory before handing it a document.

The document worker advertises `document_timeout_seconds` in `hello`. The
native transport uses the largest configured parse and cleanup allowance for
`read_document`, capped at 24 hours. Earlier workers without this field use
the usual 120-second limit. Mission deadlines and cancellation still apply.
The Python extractor enforces the limits of the selected policy.
After interruption, the collector reads the document allowance from the
restarted worker's `hello` response.

The native collector supplies the already acquired response URL, final URL, content
type, HTTP status, `body_b64`, `source_sha256` and `config_digest`. The worker applies
its own input, output, page and time limits to PDF and declared DOCX content. It returns
the title, text, language, links and `document_parse`. The collector verifies the source,
text and policy digests and retains the parse evidence with the original-response
reference. The Docling layout digest is carried in the evidence. Binary-document
conversion makes no additional fetches. A refused conversion leaves the item eligible
for retry and the run continues on other origins.

## Grounded discovery

Pass `--worker "python -m ghimera.native_worker --grounding /path/to/private-binding.toml"`
to register the optional capability. Add `--grounding-bearer-env VARIABLE` to the worker
command for an MCP binding. The worker advertises `ground_search` only when the installed
binding has a credential in its environment.

The operation accepts `query`, `results` (1–20), and `timeout_seconds` (up to 300).
It returns `provider` and an array named `leads` containing `url` and `title`.
The core counts the lookup against the mission request budget and limits it to the remaining
mission time. The core decides which citation hosts to read using its own source policy, robots
rules, and recipe limits. Provider response bytes and provider error details stay in the worker.

## Isolated HTML rendering

Pass `--browser-config /path/to/private-config.toml` to `ghimera.native_worker` to enable the
existing pinned browser and network isolator. A render request provides the original HTTP response,
exact recipe hosts and a deadline. The isolated browser requests eligible
GET resources through the parent worker. Each request sent to C++ contains `resource` and
`max_bytes` with the original request ID. The reply contains `ok` and, for an admitted response,
the URL, status, headers, content type and `body_b64`.

The collector checks source terms, robots, public URLs, pacing and its own time and request
budgets on every resource hop. The render accepts up to 128 resource requests, with 8 MiB per
response and up to 16 MiB of original HTML and resource bodies combined. The private browser
configuration can impose smaller limits and select eligible resource types. The browser uses
its own network and PID namespaces. The core verifies the rendered DOM and original digests
before using the DOM for structural extraction. On interruption, the core signals the renderer
and gives it a bounded interval to reap Chromium and clean up its scratch files.

## Protocol plugins (Telegram, Bluesky, YouTube, Naver, Reddit)

The Telegram adapter accepts a private binding name, an explicit list of public channels, message checkpoints, and time and event limits. It asks for permission before opening the session and before each Telethon RPC. An interim frame uses the existing request ID.

```json
{"schema":"ghimera.worker/1","id":"15","authorize":"telegram_rpc"}
{"schema":"ghimera.worker/1","id":"15","granted":true}
```

The core grants operations using its source policy, host pacing, and mission request budget. When it declines another operation, the adapter returns the prefix it already read. The reply contains ordered events with the configured `channel`, numeric `peer` as a string, optional acknowledged message `position`, and optional `ghimera.external-item/1` item. The core validates each record, assigns its version, and commits progress with the outbox. The worker retains the existing session and peer cache. Missions keep distinct channel rotation and message progress.

These are not one page at a time; a plugin runs a session. They use the same pipe with two
more message kinds, so the core still owns pacing, policy, state and the sink:

* the plugin asks `{"op": "fetch", "url": ...}` and the core answers with the response
  (through the terms gate, pace and robots) — a plugin never opens its own HTTP connection;
* the plugin emits `{"op": "item", "item": {...ghimera.external-item/2...}}` and the core checks
  and stores it through the same sink, under the same cap, person hold and terms decision;
* MTProto (Telethon) is the one exception that cannot go through the core's HTTP fetch: its
  connection stays in the worker, its rate is the core's pace for that host, and its items go
  through the core's sink.
