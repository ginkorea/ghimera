"""The watch's private memory across runs: what it has seen, each host's recent asks, its blocks.

One owner-private SQLite file (directory 0700, file 0600, never a symlink).
It holds validators (ETag, Last-Modified) and content digests so a run asks
only for what may have changed and emits only what did; the per-host request
log behind the hourly cap; and host cooldowns and blocks, so a throttle or an
explicit block outlives the run that met it.
"""

import os
import sqlite3
import stat
from collections.abc import Iterable, Iterator
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

from ghimera.private_database import require_unfenced

STATE_FILE = "watch-state.sqlite3"

_SCHEMA = """
CREATE TABLE IF NOT EXISTS items (
    watch_id TEXT NOT NULL, item_key TEXT NOT NULL, item_id TEXT NOT NULL, url TEXT NOT NULL,
    etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    content_sha256 TEXT NOT NULL, version INTEGER NOT NULL,
    first_seen REAL NOT NULL, last_seen REAL NOT NULL, last_changed REAL NOT NULL,
    revisits INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (watch_id, item_key));
CREATE TABLE IF NOT EXISTS pages (
    url TEXT PRIMARY KEY, etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    body_sha256 TEXT NOT NULL DEFAULT '', checked_at REAL NOT NULL);
CREATE TABLE IF NOT EXISTS requests (host TEXT NOT NULL, at REAL NOT NULL);
CREATE INDEX IF NOT EXISTS requests_host_at ON requests (host, at);
CREATE TABLE IF NOT EXISTS hosts (
    host TEXT PRIMARY KEY, cooldown_until REAL NOT NULL DEFAULT 0,
    blocked_reason TEXT NOT NULL DEFAULT '', blocked_status INTEGER NOT NULL DEFAULT 0,
    blocked_at REAL NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS cursors (
    watch_id TEXT NOT NULL, site_id TEXT NOT NULL, next_url TEXT NOT NULL,
    PRIMARY KEY (watch_id, site_id));
"""

# Also used when materializing an offline rollback from a pre-index incumbent checkpoint.
INDEX_SCHEMA = """
CREATE TABLE IF NOT EXISTS native_index_files (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL,
    pointer_url TEXT NOT NULL, url TEXT NOT NULL, named INTEGER NOT NULL,
    attempted_at REAL NOT NULL DEFAULT 0, done INTEGER NOT NULL DEFAULT 0,
    UNIQUE(watch_id, site_id, url));
CREATE INDEX IF NOT EXISTS native_index_files_pending
    ON native_index_files (watch_id, site_id, pointer_url, attempted_at, named DESC, id)
    WHERE done=0;
CREATE TABLE IF NOT EXISTS native_index_links (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL,
    url TEXT NOT NULL, pointer_url TEXT NOT NULL, file_url TEXT NOT NULL,
    file_sha256 TEXT NOT NULL, discovered_at REAL NOT NULL, attempted_at REAL NOT NULL DEFAULT 0,
    UNIQUE(watch_id, site_id, url));
CREATE INDEX IF NOT EXISTS native_index_links_pending
    ON native_index_links (watch_id, site_id, attempted_at, id);
CREATE INDEX IF NOT EXISTS native_index_links_order
    ON native_index_links (
        watch_id, site_id, max(discovered_at,attempted_at), attempted_at != 0, id);
CREATE TABLE IF NOT EXISTS native_index_turns (
    watch_id TEXT NOT NULL, site_id TEXT NOT NULL,
    index_first INTEGER NOT NULL CHECK(index_first IN (0,1)),
    PRIMARY KEY(watch_id, site_id));
CREATE TABLE IF NOT EXISTS native_watch_leads (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL, url TEXT NOT NULL,
    title TEXT NOT NULL, published TEXT NOT NULL, discovered_at REAL NOT NULL,
    attempted_at REAL NOT NULL DEFAULT 0, UNIQUE(watch_id,site_id,url));
CREATE INDEX IF NOT EXISTS native_watch_leads_order
    ON native_watch_leads (
        watch_id, site_id, max(discovered_at,attempted_at), attempted_at != 0, id);
"""

_ARCHIVE_DELIVERY_SCHEMA = """
CREATE TABLE IF NOT EXISTS archive_delivery_runs (
    watch_id TEXT PRIMARY KEY, run_id TEXT NOT NULL, spool_root TEXT NOT NULL,
    receipt TEXT NOT NULL, complete INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS archive_delivery_items (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, run_id TEXT NOT NULL, payload TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS archive_delivery_items_run ON archive_delivery_items(watch_id,run_id,id);
"""


def index_pointer_key(watch_id: str, site_id: str, pointer: str) -> str:
    """The scoped page key shared with the native collector."""
    return f"index pointer {watch_id} {site_id} {pointer}"


def watch_discovery_prefix(watch_id: str, site_id: str) -> str:
    return f"watch discovery {watch_id} {site_id} "


@dataclass(frozen=True)
class SeenItem:
    item_id: str
    url: str
    etag: str
    last_modified: str
    content_sha256: str
    version: int
    first_seen: float
    last_seen: float
    revisits: int


@dataclass(frozen=True)
class PageValidators:
    etag: str
    last_modified: str
    body_sha256: str


@dataclass(frozen=True)
class IndexLead:
    url: str
    pointer_url: str
    file_url: str
    file_sha256: str
    discovered_at: float


@dataclass(frozen=True)
class ArchiveDelivery:
    run_id: str
    spool_root: str
    receipt: str
    complete: bool


@dataclass(frozen=True)
class HostState:
    cooldown_until: float
    blocked_reason: str
    blocked_status: int


class WatchState:
    """Owner-private, single-writer state. One instance per process."""

    def __init__(self, directory: Path, *, create: bool = False) -> None:
        if create and not directory.exists():
            directory.mkdir(mode=0o700)
        info = directory.lstat()
        if not stat.S_ISDIR(info.st_mode) or stat.S_ISLNK(info.st_mode):
            raise ValueError(f"watch state {directory} is not a real directory")
        if info.st_mode & 0o077 or info.st_uid != os.getuid():
            raise ValueError(f"watch state {directory} must be owned by this user and mode 0700")
        require_unfenced(directory)
        path = directory / STATE_FILE
        if path.exists() and path.is_symlink():
            raise ValueError("watch state file is a symlink")
        fresh = not path.exists()
        self._db = sqlite3.connect(path, isolation_level=None)
        if fresh:
            os.chmod(path, 0o600)
        self._db.execute("PRAGMA journal_mode=WAL")
        self._db.executescript(_SCHEMA + INDEX_SCHEMA + _ARCHIVE_DELIVERY_SCHEMA)

    def close(self) -> None:
        self._db.close()

    # items
    def item(self, watch_id: str, key: str) -> SeenItem | None:
        row = self._db.execute(
            "SELECT item_id, url, etag, last_modified, content_sha256, version, first_seen,"
            " last_seen, revisits FROM items WHERE watch_id=? AND item_key=?",
            (watch_id, key),
        ).fetchone()
        return SeenItem(*row) if row else None

    def known_keys(self, watch_id: str, keys: list[str]) -> set[str]:
        known: set[str] = set()
        for start in range(0, len(keys), 500):
            chunk = keys[start : start + 500]
            marks = ",".join("?" * len(chunk))
            known.update(
                row[0]
                for row in self._db.execute(
                    f"SELECT item_key FROM items WHERE watch_id=? AND item_key IN ({marks})",
                    (watch_id, *chunk),
                )
            )
        return known

    def save_item(
        self,
        watch_id: str,
        key: str,
        item_id: str,
        url: str,
        etag: str,
        last_modified: str,
        content_sha256: str,
        version: int,
        now: float,
        *,
        changed: bool,
        revisited: bool,
    ) -> None:
        self._db.execute(
            "INSERT INTO items (watch_id, item_key, item_id, url, etag, last_modified,"
            " content_sha256, version, first_seen, last_seen, last_changed, revisits)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?,0)"
            " ON CONFLICT (watch_id, item_key) DO UPDATE SET url=excluded.url,"
            " etag=excluded.etag, last_modified=excluded.last_modified,"
            " content_sha256=excluded.content_sha256, version=excluded.version,"
            " last_seen=excluded.last_seen,"
            " last_changed=CASE WHEN ? THEN excluded.last_changed ELSE items.last_changed END,"
            " revisits=items.revisits + ?",
            (
                watch_id,
                key,
                item_id,
                url,
                etag,
                last_modified,
                content_sha256,
                version,
                now,
                now,
                now,
                1 if changed else 0,
                1 if revisited else 0,
            ),
        )

    def due_revisits(
        self, watch_id: str, site_id: str, ages: tuple[int, ...], now: float, limit: int = 500
    ) -> list[str]:
        """URLs of this site's items whose next re-read age has passed, oldest first."""
        if not ages:
            return []
        rows = self._db.execute(
            "SELECT url, first_seen, revisits FROM items WHERE watch_id=? AND item_key >= ?"
            " AND item_key < ? AND revisits < ? ORDER BY first_seen",
            (watch_id, site_id + ":", site_id + ";", len(ages)),
        ).fetchall()
        due = [str(url) for url, first, done in rows if now - float(first) >= ages[int(done)]]
        return due[:limit]

    def touch_item(self, watch_id: str, key: str, now: float, *, revisited: bool) -> None:
        self._db.execute(
            "UPDATE items SET last_seen=?, revisits=revisits + ? WHERE watch_id=? AND item_key=?",
            (now, 1 if revisited else 0, watch_id, key),
        )

    # list pages
    def page(self, url: str) -> PageValidators | None:
        row = self._db.execute(
            "SELECT etag, last_modified, body_sha256 FROM pages WHERE url=?", (url,)
        ).fetchone()
        return PageValidators(*row) if row else None

    def save_page(
        self, url: str, etag: str, last_modified: str, body_sha256: str, now: float
    ) -> None:
        self._db.execute(
            "INSERT INTO pages (url, etag, last_modified, body_sha256, checked_at)"
            " VALUES (?,?,?,?,?) ON CONFLICT (url) DO UPDATE SET etag=excluded.etag,"
            " last_modified=excluded.last_modified, body_sha256=excluded.body_sha256,"
            " checked_at=excluded.checked_at",
            (url, etag, last_modified, body_sha256, now),
        )

    def index_first(self, watch: str, site: str) -> bool:
        row = self._db.execute(
            "SELECT index_first FROM native_index_turns WHERE watch_id=? AND site_id=?",
            (watch, site),
        ).fetchone()
        return bool(row and row[0])

    def set_index_first(self, watch: str, site: str, index_first: bool) -> None:
        self._db.execute(
            "INSERT INTO native_index_turns(watch_id,site_id,index_first) VALUES(?,?,?)"
            " ON CONFLICT(watch_id,site_id) DO UPDATE SET index_first=excluded.index_first",
            (watch, site, index_first),
        )

    def watch_frontier_full(self, watch: str, site: str) -> bool:
        row = self._db.execute(
            "SELECT 1 FROM native_watch_leads WHERE watch_id=? AND site_id=? LIMIT 1 OFFSET ?",
            (watch, site, 50_000 - 1),
        ).fetchone()
        return row is not None

    def queue_watch_leads(
        self,
        watch: str,
        site: str,
        leads: Iterable[tuple[str, str, str]],
        now: float,
    ) -> None:
        self._db.execute("BEGIN")
        with self._db:
            self._db.executemany(
                "INSERT INTO native_watch_leads(watch_id,site_id,url,title,published,discovered_at)"
                " VALUES(?,?,?,?,?,?) ON CONFLICT(watch_id,site_id,url) DO NOTHING",
                ((watch, site, url, title, published, now) for url, title, published in leads),
            )

    def pending_watch_leads(self, watch: str, site: str, limit: int) -> list[tuple[str, str, str]]:
        return self._db.execute(
            "SELECT url,title,published FROM native_watch_leads WHERE watch_id=? AND site_id=?"
            " ORDER BY max(discovered_at,attempted_at),attempted_at != 0,id LIMIT ?",
            (watch, site, limit),
        ).fetchall()

    def attempt_watch_lead(self, watch: str, site: str, url: str, now: float) -> None:
        self._db.execute(
            "UPDATE native_watch_leads SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?",
            (now, watch, site, url),
        )

    def finish_watch_lead(self, watch: str, site: str, url: str) -> None:
        self._db.execute(
            "DELETE FROM native_watch_leads WHERE watch_id=? AND site_id=? AND url=?",
            (watch, site, url),
        )

    # These queues use the same schema and attempt order as the native reader.
    def queue_index_files(
        self,
        watch: str,
        site: str,
        pointer: str,
        files: Iterable[tuple[str, bool]],
    ) -> None:
        # A pointer validator can only advance after its whole file list is durable.
        self._db.execute("BEGIN")
        with self._db:
            self._db.executemany(
                "INSERT INTO native_index_files(watch_id,site_id,pointer_url,url,named)"
                " VALUES(?,?,?,?,?)"
                " ON CONFLICT(watch_id,site_id,url) DO UPDATE SET named=1"
                " WHERE excluded.named=1 AND native_index_files.done=0"
                " AND native_index_files.named=0",
                ((watch, site, pointer, url, named) for url, named in files),
            )

    def pending_index_files(
        self,
        watch: str,
        site: str,
        pointer: str,
        limit: int,
    ) -> list[tuple[float, int, int, str]]:
        return self._db.execute(
            "SELECT attempted_at,1-named,id,url FROM native_index_files"
            " WHERE watch_id=? AND site_id=? AND pointer_url=? AND done=0"
            " ORDER BY attempted_at,named DESC,id LIMIT ?",
            (watch, site, pointer, limit),
        ).fetchall()

    def attempt_index_file(self, watch: str, site: str, url: str, now: float) -> None:
        self._db.execute(
            "UPDATE native_index_files SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?",
            (now, watch, site, url),
        )

    def finish_index_file(
        self,
        watch: str,
        site: str,
        pointer: str,
        url: str,
        digest: str,
        links: Iterable[str],
        now: float,
    ) -> None:
        self._db.execute("BEGIN")
        with self._db:
            self._db.executemany(
                "INSERT INTO native_index_links"
                "(watch_id,site_id,url,pointer_url,file_url,file_sha256,discovered_at)"
                " VALUES(?,?,?,?,?,?,?) ON CONFLICT(watch_id,site_id,url) DO NOTHING",
                ((watch, site, link, pointer, url, digest, now) for link in links),
            )
            self._db.execute(
                "UPDATE native_index_files SET done=1 WHERE watch_id=? AND site_id=? AND url=?",
                (watch, site, url),
            )

    def index_backlog_full(self, watch: str, site: str, limit: int) -> bool:
        # Keep the same expansion threshold and retry order as the native watch.
        backlog_limit = 50_000
        row = self._db.execute(
            "SELECT CASE WHEN EXISTS(SELECT 1 FROM native_index_links"
            " WHERE watch_id=? AND site_id=? AND attempted_at=0 LIMIT 1 OFFSET ?)"
            " THEN 1 ELSE EXISTS(SELECT 1 FROM native_index_links"
            " WHERE watch_id=? AND site_id=? LIMIT 1 OFFSET ?) END",
            (watch, site, limit - 1, watch, site, backlog_limit - 1),
        ).fetchone()
        return bool(row[0])

    def pending_index_links(self, watch: str, site: str, limit: int) -> list[IndexLead]:
        return [
            IndexLead(*row)
            for row in self._db.execute(
                "SELECT url,pointer_url,file_url,file_sha256,discovered_at FROM native_index_links"
                " WHERE watch_id=? AND site_id=?"
                " ORDER BY max(discovered_at,attempted_at),attempted_at != 0,id LIMIT ?",
                (watch, site, limit),
            )
        ]

    def attempt_index_link(self, watch: str, site: str, url: str, now: float) -> None:
        self._db.execute(
            "UPDATE native_index_links SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?",
            (now, watch, site, url),
        )

    def finish_index_link(self, watch: str, site: str, url: str) -> None:
        self._db.execute(
            "DELETE FROM native_index_links WHERE watch_id=? AND site_id=? AND url=?",
            (watch, site, url),
        )

    def start_archive_delivery(self, watch: str, run: str, spool_root: str, receipt: str) -> None:
        if not run or "/" in run or "\0" in run:
            raise ValueError("archive run ID must fit in one spool filename")
        self._db.execute(
            "INSERT INTO archive_delivery_runs(watch_id,run_id,spool_root,receipt) VALUES(?,?,?,?)",
            (watch, run, spool_root, receipt),
        )

    @contextmanager
    def stage_archive_item(self, watch: str, run: str, payload: str) -> Iterator[None]:
        # Acquisition identity and recoverable payload must become visible together.
        self._db.execute("BEGIN")
        with self._db:
            yield
            self._db.execute(
                "INSERT INTO archive_delivery_items(watch_id,run_id,payload) VALUES(?,?,?)",
                (watch, run, payload),
            )

    def complete_archive_delivery(self, watch: str, run: str, receipt: str) -> None:
        self._db.execute(
            "UPDATE archive_delivery_runs SET receipt=?,complete=1 WHERE watch_id=? AND run_id=?",
            (receipt, watch, run),
        )

    def archive_delivery(self, watch: str) -> ArchiveDelivery | None:
        row = self._db.execute(
            "SELECT run_id,spool_root,receipt,complete FROM archive_delivery_runs WHERE watch_id=?",
            (watch,),
        ).fetchone()
        return ArchiveDelivery(row[0], row[1], row[2], bool(row[3])) if row else None

    def archive_delivery_items(self, watch: str, run: str) -> Iterator[str]:
        for (payload,) in self._db.execute(
            "SELECT payload FROM archive_delivery_items WHERE watch_id=? AND run_id=? ORDER BY id",
            (watch, run),
        ):
            yield payload

    def settle_archive_delivery(self, watch: str, run: str) -> None:
        self._db.execute("BEGIN")
        with self._db:
            self._db.execute(
                "DELETE FROM archive_delivery_items WHERE watch_id=? AND run_id=?",
                (watch, run),
            )
            self._db.execute(
                "DELETE FROM archive_delivery_runs WHERE watch_id=? AND run_id=?",
                (watch, run),
            )

    # hosts
    def record_request(self, host: str, now: float) -> None:
        self._db.execute("INSERT INTO requests (host, at) VALUES (?, ?)", (host, now))
        self._db.execute("DELETE FROM requests WHERE at < ?", (now - 7200.0,))

    def requests_since(self, host: str, since: float) -> int:
        row = self._db.execute(
            "SELECT count(*) FROM requests WHERE host=? AND at>=?", (host, since)
        ).fetchone()
        return int(row[0])

    def host(self, host: str) -> HostState:
        row = self._db.execute(
            "SELECT cooldown_until, blocked_reason, blocked_status FROM hosts WHERE host=?", (host,)
        ).fetchone()
        return HostState(*row) if row else HostState(0.0, "", 0)

    def cool(self, host: str, until: float) -> None:
        self._db.execute(
            "INSERT INTO hosts (host, cooldown_until) VALUES (?, ?) ON CONFLICT (host)"
            " DO UPDATE SET cooldown_until=max(hosts.cooldown_until, excluded.cooldown_until)",
            (host, until),
        )

    def block(self, host: str, reason: str, status: int, now: float, until: float) -> None:
        self._db.execute(
            "INSERT INTO hosts (host, cooldown_until, blocked_reason, blocked_status, blocked_at)"
            " VALUES (?,?,?,?,?) ON CONFLICT (host) DO UPDATE SET"
            " cooldown_until=max(hosts.cooldown_until, excluded.cooldown_until),"
            " blocked_reason=excluded.blocked_reason, blocked_status=excluded.blocked_status,"
            " blocked_at=excluded.blocked_at",
            (host, until, reason, status, now),
        )

    def unblock(self, host: str) -> None:
        self._db.execute(
            "UPDATE hosts SET blocked_reason='', blocked_status=0 WHERE host=?", (host,)
        )

    # backfill cursors
    def cursor(self, watch_id: str, site_id: str) -> str | None:
        row = self._db.execute(
            "SELECT next_url FROM cursors WHERE watch_id=? AND site_id=?", (watch_id, site_id)
        ).fetchone()
        return str(row[0]) if row else None

    def set_cursor(self, watch_id: str, site_id: str, next_url: str) -> None:
        self._db.execute(
            "INSERT INTO cursors (watch_id, site_id, next_url) VALUES (?,?,?)"
            " ON CONFLICT (watch_id, site_id) DO UPDATE SET next_url=excluded.next_url",
            (watch_id, site_id, next_url),
        )
