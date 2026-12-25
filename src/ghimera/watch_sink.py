"""Where a watch run's items land: one owner-private JSON Lines batch per run, plus its receipt.

``<root>/<record_source>/<YYYY>/<MM>/<DD>/<watch_id>.<run_id>.items.jsonl`` holds
the run's new and changed items, one ``ghimera.watch-item/1`` per line;
``….receipt.json`` beside it holds the ``ghimera.watch-run/1`` receipt. Both are
written to a temporary name and renamed, so a reader never sees half a batch.
A run with no items writes only its receipt. A delivery process (an operator's
uploader, a platform's ingest) picks batches up from here; nothing in the core
deletes them.
"""

import os
import stat
from datetime import UTC, datetime
from pathlib import Path
from tempfile import mkstemp

from ghimera.watch_state import WatchState
from ghimera.watch_types import WatchItem, WatchRefusal, WatchRunReceipt


def _sync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def _private_dirs(root: Path, relative: Path, *, durable: bool = False) -> Path:
    current = root
    for part in relative.parts:
        current = current / part
        if not current.exists():
            current.mkdir(mode=0o700)
            if durable:
                _sync_directory(current.parent)
        elif current.is_symlink() or not current.is_dir():
            raise ValueError(f"{current} is not a real directory")
    return current


def _write(path: Path, data: str, *, durable: bool = False) -> None:
    if durable:
        _write_once(path, data.encode("utf-8"))
        return
    temporary = path.with_name(f".{path.name}.part")
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
    with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
        handle.write(data)
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(temporary, path)


def _write_once(path: Path, data: bytes) -> None:
    """A replay may find its batch already published at this exact spool key."""
    descriptor, temporary = mkstemp(prefix=f".{path.name}.", suffix=".part", dir=path.parent)
    try:
        with os.fdopen(descriptor, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        try:
            os.link(temporary, path)
        except FileExistsError:
            existing = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
            with os.fdopen(existing, "rb") as handle:
                info = os.fstat(handle.fileno())
                if (
                    not stat.S_ISREG(info.st_mode)
                    or info.st_size != len(data)
                    or handle.read(len(data)) != data
                ):
                    raise ValueError("archive spool key already holds different bytes") from None
    finally:
        os.unlink(temporary)
    _sync_directory(path.parent)


class DirectoryWatchSink:
    def __init__(self, root: Path) -> None:
        info = root.lstat()
        if not root.is_dir() or root.is_symlink() or info.st_uid != os.getuid():
            raise ValueError(f"watch output {root} must be a real directory owned by this user")
        self.root = root

    def write(
        self,
        receipt: WatchRunReceipt,
        items: list[WatchItem],
        *,
        durable: bool = False,
    ) -> WatchRunReceipt:
        day = datetime.fromisoformat(receipt.started_at.replace("Z", "+00:00")).astimezone(UTC)
        folder = _private_dirs(
            self.root,
            Path(receipt.record_source, f"{day:%Y}", f"{day:%m}", f"{day:%d}"),
            durable=durable,
        )
        stem = f"{receipt.watch_id}.{receipt.run_id}"
        items_file = ""
        if items:
            path = folder / f"{stem}.items.jsonl"
            _write(path, "".join(item.line() + "\n" for item in items), durable=durable)
            items_file = str(path.relative_to(self.root))
        final = receipt.model_copy(update={"items_file": items_file})
        _write(folder / f"{stem}.receipt.json", final.line() + "\n", durable=durable)
        return final

    def deliver_archive(
        self,
        state: WatchState,
        watch: str,
        items: list[WatchItem] | None = None,
    ) -> WatchRunReceipt | None:
        pending = state.archive_delivery(watch)
        if pending is None:
            return None
        if pending.spool_root != str(self.root.resolve()):
            raise ValueError("pending archive output belongs to the original spool")
        receipt = WatchRunReceipt.model_validate_json(pending.receipt)
        if (receipt.watch_id, receipt.run_id) != (watch, pending.run_id):
            raise ValueError("archive spool receipt does not match the pending run")
        if items is None:
            items = [
                WatchItem.model_validate_json(payload)
                for payload in state.archive_delivery_items(watch, pending.run_id)
            ]
        if any(
            (item.watch_id, item.record_source, item.spec_sha256)
            != (watch, receipt.record_source, receipt.spec_sha256)
            for item in items
        ):
            raise ValueError("archive spool items do not match the pending run")
        if not pending.complete:
            receipt = receipt.model_copy(
                update={
                    "finished_at": max(
                        (item.fetched_at for item in items), default=receipt.started_at
                    ),
                    "items_new": sum(item.change == "new" for item in items),
                    "items_changed": sum(item.change == "changed" for item in items),
                    "newest_published_at": max((item.published_at for item in items), default=""),
                    "refusals": (
                        WatchRefusal(
                            url="",
                            host="",
                            reason="interrupted_archive_run",
                            detail="Recovered records staged before the run ended.",
                        ),
                    ),
                }
            )
            state.complete_archive_delivery(watch, pending.run_id, receipt.line())
        final = self.write(receipt, items, durable=True)
        state.settle_archive_delivery(watch, pending.run_id)
        return final
