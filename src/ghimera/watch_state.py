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
from dataclasses import dataclass
from pathlib import Path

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
        path = directory / STATE_FILE
        if path.exists() and path.is_symlink():
            raise ValueError("watch state file is a symlink")
        fresh = not path.exists()
        self._db = sqlite3.connect(path, isolation_level=None)
        if fresh:
            os.chmod(path, 0o600)
        self._db.execute("PRAGMA journal_mode=WAL")
        self._db.executescript(_SCHEMA)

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
