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
from datetime import UTC, datetime
from pathlib import Path

from ghimera.watch_types import WatchItem, WatchRunReceipt


def _private_dirs(root: Path, relative: Path) -> Path:
    current = root
    for part in relative.parts:
        current = current / part
        if not current.exists():
            current.mkdir(mode=0o700)
        elif current.is_symlink() or not current.is_dir():
            raise ValueError(f"{current} is not a real directory")
    return current


def _write(path: Path, data: str) -> None:
    temporary = path.with_name(f".{path.name}.part")
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
    with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
        handle.write(data)
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(temporary, path)


class DirectoryWatchSink:
    def __init__(self, root: Path) -> None:
        info = root.lstat()
        if not root.is_dir() or root.is_symlink() or info.st_uid != os.getuid():
            raise ValueError(f"watch output {root} must be a real directory owned by this user")
        self.root = root

    def write(self, receipt: WatchRunReceipt, items: list[WatchItem]) -> WatchRunReceipt:
        day = datetime.fromisoformat(receipt.started_at.replace("Z", "+00:00")).astimezone(UTC)
        folder = _private_dirs(
            self.root, Path(receipt.record_source, f"{day:%Y}", f"{day:%m}", f"{day:%d}")
        )
        stem = f"{receipt.watch_id}.{receipt.run_id}"
        items_file = ""
        if items:
            path = folder / f"{stem}.items.jsonl"
            _write(path, "".join(item.line() + "\n" for item in items))
            items_file = str(path.relative_to(self.root))
        final = receipt.model_copy(update={"items_file": items_file})
        _write(folder / f"{stem}.receipt.json", final.line() + "\n")
        return final
