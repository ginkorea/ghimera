# Ghimera

Ghimera is a native C++20 collector for Linux servers and Raspberry Pi.
It monitors sources for changes, retrieves historical material and runs
research missions that cite the evidence they collect.

When a publisher edits a notice at the same URL, Ghimera can keep both
versions under one item ID. A research report can cite the earlier version,
and your importer can verify the citation from the delivered files while
the collector is offline.

[Download 1.0.0 RC1](https://github.com/ginkorea/ghimera/releases/tag/v1.0.0-rc.1) ·
[Raspberry Pi bundle](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0-rc.1-pi-arm64-bundle.tar.gz) ·
[Verify a package](docs/RELEASE_100_RC1.md) ·
[Build from source](docs/PRODUCTION.md#build-and-stage)

## One site, three ways to collect

Define a site's starting URLs, reader, navigation rules and extraction
settings once. Reuse that definition in any compatible [execution profile](docs/PROFILES.md).

| Mode | Example | Result |
| --- | --- | --- |
| **Standing watch** | Check the port's bulletin board every 15 minutes. | New notices and revisions, with a history of changes. |
| **Bounded mission** | Retrieve winter notices using at most 100 requests. | A separate collection with its own deadline and checkpoints. |
| **Research mission** | Which ferry departures changed after the pier reopened? | An answer with citations to specific notices, or a partial result identifying gaps. |

A watch can [trigger a mission](docs/PROFILES.md#approve-a-trigger) when
a source changes. Triggers are opt-in. Each mission has its own scope,
budget and progress, so a backfill leaves the watch's position intact.

Standing watches use **rude mode** by default under the deployment's
recorded owner decision. To apply a site's `robots.txt` rules, set
`robots = "obey"` in its source decision.

## What you can collect

| Source | What Ghimera reads |
| --- | --- |
| [Websites and feeds](examples/deep-harbour.toml) | Articles, listings, RSS, Atom, JSON Feed, nested sitemaps, archives and paginated links |
| [Dynamic pages](examples/application.toml) | Chromium-rendered content, load-more buttons, scrolling lists and rows that disappear as the page updates |
| [APIs and structured records](examples/public-pages.toml) | Nested JSON fields, paginated results, published cursors and records from metered endpoints |
| [Discussions and streams](docs/DELEGATION.md) | Threads, replies, separate comment endpoints, channels and time-bounded streams |
| [Historical sources and datasets](docs/ARTIFACTS.md) | WARC captures, CDX and CDXJ indexes, compressed exports and partitioned releases |
| [Documents and tables](docs/ARTIFACTS.md) | PDF, DOCX, spreadsheets, presentations and HTML tables, with page, sheet, cell or slide locations |
| [Published media](docs/ARTIFACTS.md) | Original audio and video, finite HLS playlists, thumbnails, WebVTT and SRT captions, and published transcripts |

A **reader** interprets a format. Add [abilities](docs/READERS.md#choose-abilities)
to collect comments, save pictures or revisit an item on a fixed or adaptive
schedule. Sites can use direct HTTP, [Tor](docs/TOR.md), [source sessions](docs/SOURCE_SESSIONS.md)
and [Chromium](docs/NATIVE-BROWSER.md). [OCR](docs/VISUALS.md) extracts
text from scans and images.

## Try the native collector offline

RC1 supports Debian 13 (ARM64) and Fedora 45 (ARM64 and x86-64).
Both **Core** and **Archive** run without Python. Choose Archive for
Parquet or JSON Lines with Zstandard compression.

[Verify your download](docs/RELEASE_100_RC1.md) and unpack the native
package. The Pi bundle includes a second tarball with the Debian build
and a `README.md` with setup instructions.

From the directory containing `bin/`, `lib/` and `deploy/`, preview a
watch against a local copy of a port notice.

```sh
export PATH="$PWD/bin:$PATH"
ghimera-native version

work=$(mktemp -d)
url=https://port.example.test/notices/4

cat > "$work/notice.html" <<'HTML'
<html lang="en">
<head><meta property="article:published_time" content="2026-12-14T09:00:00Z"></head>
<body>
<h1>Pier 4 reopens</h1>
<article>Ferries return to Pier 4 at noon. The first departure for the
island is at 12:30. Tickets are available at the north gate.</article>
</body>
</html>
HTML

ghimera-native profiles init port "$url" item web_news > "$work/port.json"
ghimera-native try "$work/port.json" --profile monitor --page "$url=$work/notice.html"
```

The preview finds **Pier 4 reopens**, published at 09:00 UTC on
14 December 2026. Add `--json` to the last command to see the item ID,
version, extracted text and collection counts. The preview uses temporary
state and makes no network requests.

## Configure a collection

Start with [a catalog that uses one site in all three modes](examples/profiles.toml).
The `sites.port` table defines the reader and comment selectors.
The `monitor`, `collect` and `investigate` profiles select that same site.
From the repository root, validate the catalog and inspect the effective
readers, abilities and limits.

```sh
ghimera-native profiles preview examples/profiles.toml
```

For a new source, run `ghimera-native profiles init` for guided setup or
adapt a [reader example](examples/readers.toml). Use the [operations guide](docs/OPERATIONS.md)
to preview extraction, activate a revision and roll it back. Running jobs
keep the revision they started with.

Research uses your configured models and [search providers](docs/DISCOVERY_ROUTING.md).
It can follow links, reuse [retained evidence](docs/RETAINED_EVIDENCE.md)
and [request a bounded collection](docs/DELEGATION.md) from a dedicated collector.

## Deliver evidence to another system

Several installations can publish to one directory or S3-compatible
bucket. Each collector has a producer ID and a local queue. The
[background publisher](docs/PUBLICATION.md) uploads the objects, reads
them back and writes the completion manifest last.

An importer follows the [portable evidence format](docs/PORTABLE-EVIDENCE.md)
to read originals, versions, relationships and citations directly from the
destination. SQLite stays on the collector for scheduling, recovery and
deduplication.

Try the receiver against a sample research delivery from the repository root.

```sh
ghimera-native publish verify examples/publication/portable/v1/research1/results
```

The verifier reports **3 originals, 3 citations and 1 relationship**.
[Compressed archives](docs/ARCHIVE.md) support offline restoration and
optional local cleanup after verification.

## Run and maintain Ghimera

| Task | Guide |
| --- | --- |
| Install the service or upgrade an existing collector | [Linux and systemd](docs/PRODUCTION.md) |
| Start jobs, inspect progress and manage queues | [Collection API](docs/COLLECTION-API.md) · [Operations](docs/OPERATIONS.md) |
| Diagnose missing items or changed layouts | [Collection coverage](docs/OPERATIONS.md#inspect-acquisition-coverage) · [Replay an extraction](docs/OPERATIONS.md#check-a-layout-repair-offline) |
| Recover a collector or move it to another host | [Backup and restore](docs/RESILIENCE.md#backup-and-restore) · [Storage and recovery](docs/PRODUCTION.md#storage-and-recovery) |
| Extend the engine | [Add a reader](docs/READERS.md#add-a-reader) · [Add an ability](docs/READERS.md#add-an-ability) · [Build and test](docs/FINISHING.md) |

**RC1 is a prerelease.** Review the [known extraction and delivery issues](docs/MILESTONE-14A.md#deployment-limits),
[qualification results](docs/MILESTONE-14A.md) and [changelog](CHANGELOG.md)
before upgrading.

## Python compatibility

**Release 1.0.0rc1.** The optional Python package provides the
[`Collector` library](docs/COLLECTOR.md), [command line](docs/COLLECTOR_COMMAND.md)
and [watch runner](docs/WATCH.md). Install the [wheel](https://github.com/ginkorea/ghimera/releases/download/v1.0.0-rc.1/ghimera-1.0.0rc1-py3-none-any.whl)
with Python 3.11 or later.

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install ./ghimera-1.0.0rc1-py3-none-any.whl
```

### Check a recipe offline

Save [the example recipe](examples/collector.toml) as `collector.toml` in
the current directory. This checks the configuration without starting a
research job.

```python
from pathlib import Path

from ghimera import GhimeraConfig

config = GhimeraConfig.from_toml(Path("collector.toml"), max_bytes=100_000)
print(config.schema_version)
```

The example prints `chimera.config/1`, the existing configuration schema.
The [capability inventory](NEXT-STEPS.md#the-192-capabilities) tracks 191
native implementations across build options and one remaining Python
integration for optional gateway recovery.

Maintained by Josh Gompert · [MIT license](LICENSE)
