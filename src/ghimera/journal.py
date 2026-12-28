"""Single-writer owner-private JSONL journal, fsynced before observation ack.

No recovery refetch, source/model call, signature or multi-process database.
The reader retains and identifies a torn final line of an unsealed run; it never
repairs files. Existing run identities cannot be overwritten or reused.
"""

import argparse
import errno
import fcntl
import hashlib
import os
import stat
import sys
import tempfile
import threading
from collections.abc import Iterator
from pathlib import Path

from pydantic import ValidationError

from ghimera import retained as retained_files
from ghimera.config import GhimeraConfig
from ghimera.identifiers import valid_run_id
from ghimera.journal_config import JournalConfig
from ghimera.journal_types import (
    JournalDocument,
    JournalEntry,
    JournalHeader,
    JournalReport,
    JournalRetainedDocument,
    JournalSummary,
    canonical,
    digest,
)
from ghimera.models import Goal, Harvest, LedgerRow, ModelIdentity, count_fetch_attempts
from ghimera.private_database import require_unfenced
from ghimera.refusals import GhimeraRefused, RefusalCode


def _refuse(detail: str | None = None) -> GhimeraRefused:
    if detail is None:
        frame = sys._getframe(1)
        detail = f"journal check {frame.f_code.co_name} line {frame.f_lineno} refused"
    return GhimeraRefused(RefusalCode.LEDGER_SINK_FAILED, detail)


def _carry(exc: OSError | GhimeraRefused, action: str) -> GhimeraRefused:
    """Keep the inner check's sentence; name an OS failure by errno, never by content."""
    if isinstance(exc, GhimeraRefused):
        return _refuse(exc.detail)
    name = errno.errorcode.get(exc.errno or 0, type(exc).__name__)
    where = f" at {Path(exc.filename).name}" if exc.filename else ""
    return _refuse(f"{action} failed with {name}{where}")


def _run_path(policy: JournalConfig, run_id: str) -> Path:
    if not valid_run_id(run_id):
        raise _refuse(
            "run id is outside the journal alphabet: it must start with an ASCII letter or "
            f"digit and use only letters, digits, '.', '_' or '-' (got {len(run_id)} chars)"
        )
    path = policy.directory / run_id
    linked = next((p for p in (path, *path.parents) if p.is_symlink()), None)
    if linked is not None:
        raise _refuse(f"journal path component {linked.name or linked} is a symlink")
    return path


def _private_directory(path: Path) -> None:
    info = path.lstat()  # a missing directory stays FileNotFoundError for callers
    if not stat.S_ISDIR(info.st_mode):
        raise _refuse(f"journal path {path.name} is not a directory")
    if info.st_uid != os.getuid():
        raise _refuse(
            f"journal directory {path.name} is owned by uid {info.st_uid}, not this process"
        )
    if info.st_mode & 0o077:
        raise _refuse(
            f"journal directory {path.name} has mode {stat.S_IMODE(info.st_mode):o}; "
            "group/other access must be 0"
        )


def _checked_file(path: Path, flags: int, limit: int) -> int:
    fd = os.open(path, flags | os.O_NOFOLLOW)
    try:
        info = os.fstat(fd)
        if (
            not stat.S_ISREG(info.st_mode)
            or info.st_uid != os.getuid()
            or info.st_mode & 0o077
            or info.st_nlink != 1
            or info.st_size > limit
        ):
            raise _refuse()
    except BaseException:
        os.close(fd)
        raise
    return fd


def _retained_chunks(selected: Path, limit: int) -> Iterator[bytes]:
    gzip = selected.suffix == ".gz"
    size = retained_files.storage_limit(limit, gzip)
    with os.fdopen(_checked_file(selected, os.O_RDONLY | os.O_NONBLOCK, size), "rb") as stream:
        yield from retained_files.chunks(stream, limit, gzip=gzip)


def _journal_lines(path: Path, limit: int, max_record: int) -> Iterator[bytes | None]:
    selected = Path(retained_files.select(path))
    if selected.suffix != ".bgz":
        yield from retained_files.lines(_retained_chunks(selected, limit), max_record)
        return
    size = retained_files.storage_limit(limit, True)
    with os.fdopen(_checked_file(selected, os.O_RDONLY | os.O_NONBLOCK, size), "rb") as stream:
        yield from retained_files.blocks(stream, limit, max_record)


def _read_file(path: Path, limit: int) -> bytes:
    if path.name in {
        "checkpoint.json",
        "header.json",
        "summary.json",
        "research-control.json",
        "source-control.json",
    }:
        try:
            selected = Path(retained_files.select(path))
            return b"".join(_retained_chunks(selected, limit))
        except ValueError as exc:
            raise _refuse(str(exc)) from None
    with os.fdopen(_checked_file(path, os.O_RDONLY, limit), "rb") as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise _refuse()
    return data


def _check_snapshot_target(path: Path, limit: int) -> None:
    """A compatibility writer may replace only the private plain representation."""
    compressed = path.with_suffix(path.suffix + ".gz")
    if compressed.is_symlink() or compressed.exists():
        raise ValueError("resume compressed checkpoints in native mode")
    if path.is_symlink() or path.exists():
        _read_file(path, limit)


def _write_all(fd: int, data: bytes) -> None:
    offset = 0
    while offset < len(data):
        written = os.write(fd, data[offset:])
        if written <= 0:
            raise OSError("journal write made no progress")
        offset += written
    os.fsync(fd)


def _directory_sync(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _immutable_file(path: Path, data: bytes, limit: int) -> None:
    if len(data) > limit:
        raise _refuse()
    fd, name = tempfile.mkstemp(prefix=".pending-", dir=path.parent)
    staging = Path(name)
    try:
        try:
            _write_all(fd, data)
        finally:
            os.close(fd)
        os.link(staging, path)
    finally:
        staging.unlink(missing_ok=True)
    _directory_sync(path.parent)


class DirectoryLedgerSink:
    def __init__(
        self,
        config: GhimeraConfig,
        run_id: str,
        goal: Goal,
        judge: ModelIdentity,
        *,
        resume_rows: tuple[LedgerRow, ...] | None = None,
    ) -> None:
        if config.journal is None:
            raise _refuse("the recipe configures no run journal")
        self._policy = config.journal
        self._path = _run_path(self._policy, run_id)
        self._header = JournalHeader(
            schema="chimera.run-journal-header/1",
            run_id=run_id,
            goal=goal,
            config=config,
            judge=judge,
        )
        self._previous = digest(self._header)
        self._rows: list[LedgerRow] = []
        self._size = 0
        self._closed = False
        self._failed = False
        self._lock = threading.Lock()
        self._lease_fd = -1
        try:
            require_unfenced(self._policy.directory)
            # Validate the first serialized record before creating any run.
            header = canonical(self._header)
            if len(header) > self._policy.max_record_bytes:
                raise _refuse()
            if resume_rows is not None:
                _private_directory(self._policy.directory)
                _private_directory(self._path)
                self._lease_fd = _checked_file(
                    self._path / "ledger.jsonl",
                    os.O_WRONLY | os.O_APPEND,
                    self._policy.max_journal_bytes,
                )
                fcntl.flock(self._lease_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                report = read_journal(self._policy, run_id)
                if (
                    report.state != "unsealed"
                    or report.incomplete_tail
                    or report.header != self._header
                    or report.rows != resume_rows
                ):
                    raise _refuse()
                self._rows = list(resume_rows)
                for row in resume_rows:
                    entry = JournalEntry(
                        schema="chimera.run-journal-entry/1",
                        previous_sha256=self._previous,
                        row=row,
                    )
                    self._previous = digest(entry)
                self._size = os.fstat(self._lease_fd).st_size
                return
            self._policy.directory.mkdir(mode=0o700, parents=True, exist_ok=True)
            _private_directory(self._policy.directory)
            self._path.mkdir(mode=0o700, exist_ok=False)
            _directory_sync(self._policy.directory)
            _immutable_file(self._path / "header.json", header, self._policy.max_record_bytes)
            self._lease_fd = os.open(
                self._path / "ledger.jsonl",
                os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                0o600,
            )
            fcntl.flock(self._lease_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            os.fsync(self._lease_fd)
            _directory_sync(self._path)
        except (OSError, GhimeraRefused) as exc:
            self._release()
            raise _carry(exc, "opening the run journal") from None

    def _release(self) -> None:
        if self._lease_fd >= 0:
            os.close(self._lease_fd)
            self._lease_fd = -1

    def _active(self) -> None:
        if self._closed or self._failed:
            raise _refuse("the run journal is already sealed or failed; it accepts no more rows")
        if _run_path(self._policy, self._header.run_id) != self._path:
            raise _refuse("the run journal path changed after it was opened")
        _private_directory(self._policy.directory)
        _private_directory(self._path)
        held = os.fstat(self._lease_fd)
        named = (self._path / "ledger.jsonl").lstat()
        if (held.st_dev, held.st_ino) != (named.st_dev, named.st_ino):
            raise _refuse("ledger.jsonl was replaced after this writer opened it")

    @property
    def effective_config(self) -> GhimeraConfig:
        """The native durable sink binds its original header, not caller metadata."""
        return self._header.config

    @property
    def header(self) -> JournalHeader:
        with self._lock:
            self._active()
            return self._header

    def check_capacity(self, record_bytes: tuple[int, ...]) -> None:
        """Preflight native record capacity; this does not acknowledge remote work."""
        with self._lock:
            self._active()
            if (
                any(size <= 0 or size > self._policy.max_record_bytes for size in record_bytes)
                or len(self._rows) + len(record_bytes) > self._policy.max_records
                or self._size + sum(record_bytes) > self._policy.max_journal_bytes
            ):
                raise _refuse()

    @property
    def committed_rows(self) -> tuple[LedgerRow, ...]:
        with self._lock:
            self._active()
            return tuple(self._rows)

    def append(self, row: LedgerRow) -> None:
        with self._lock:
            try:
                self._active()
                if row.sequence != len(self._rows) or len(self._rows) >= self._policy.max_records:
                    raise _refuse()
                entry = JournalEntry(
                    schema="chimera.run-journal-entry/1", previous_sha256=self._previous, row=row
                )
                data = canonical(entry) + b"\n"
                if (
                    len(data) > self._policy.max_record_bytes
                    or self._size + len(data) > self._policy.max_journal_bytes
                ):
                    raise _refuse()
                fd = _checked_file(
                    self._path / "ledger.jsonl",
                    os.O_WRONLY | os.O_APPEND,
                    self._policy.max_journal_bytes,
                )
                try:
                    if os.fstat(fd).st_size != self._size:
                        raise _refuse()
                    _write_all(fd, data)
                finally:
                    os.close(fd)
                self._size += len(data)
                self._previous = digest(entry)
                self._rows.append(row)
            except (OSError, GhimeraRefused) as exc:
                self._failed = True
                raise _carry(exc, "appending a journal row") from None

    def finish(self, harvest: Harvest) -> None:
        with self._lock:
            try:
                self._active()
                if (
                    harvest.ledger != tuple(self._rows)
                    or harvest.goal != self._header.goal
                    or harvest.receipt.effective_config != self._header.config
                    or harvest.receipt.judge != self._header.judge
                ):
                    raise _refuse()
                # Verify persisted observations, not only our volatile copy.
                report = read_journal(self._policy, self._header.run_id)
                if (
                    report.state != "unsealed"
                    or report.incomplete_tail
                    or report.rows != harvest.ledger
                ):
                    raise _refuse()
                summary = JournalSummary(
                    schema="chimera.run-journal-summary/2"
                    if harvest.retained_sources
                    else "chimera.run-journal-summary/1",
                    run_id=self._header.run_id,
                    header_sha256=digest(self._header),
                    last_entry_sha256=self._previous,
                    ledger_rows=len(self._rows),
                    receipt=harvest.receipt,
                    documents=tuple(
                        JournalDocument(
                            url=doc.url,
                            sha256=doc.sha256,
                            native_text_sha256=hashlib.sha256(
                                doc.extracted.text.encode()
                            ).hexdigest(),
                            raw_bytes=len(doc.raw),
                        )
                        for doc in harvest.documents
                    ),
                    retained_documents=tuple(
                        JournalRetainedDocument(
                            url=item.document.url,
                            sha256=item.document.sha256,
                            native_text_sha256=hashlib.sha256(
                                item.document.extracted.text.encode()
                            ).hexdigest(),
                            raw_bytes=len(item.document.raw),
                            origin=item.origin,
                        )
                        for item in harvest.retained_sources
                    ),
                )
                _immutable_file(
                    self._path / "summary.json", canonical(summary), self._policy.max_summary_bytes
                )
                self._closed = True
                self._release()
            except (OSError, GhimeraRefused) as exc:
                self._failed = True
                raise _carry(exc, "sealing the run journal") from None

    def close(self) -> None:
        with self._lock:
            self._closed = True
            self._release()


def read_journal(policy: JournalConfig, run_id: str) -> JournalReport:
    """Read a bounded committed prefix without changing storage or doing I/O to sources."""
    try:
        path = _run_path(policy, run_id)
        _private_directory(policy.directory)
        _private_directory(path)
        header = JournalHeader.model_validate_json(
            _read_file(path / "header.json", policy.max_record_bytes)
        )
        if header.run_id != run_id or header.config.journal != policy:
            raise _refuse()
        previous = digest(header)
        rows: list[LedgerRow] = []
        total = 0
        incomplete = False
        for data in _journal_lines(
            path / "ledger.jsonl", policy.max_journal_bytes, policy.max_record_bytes
        ):
            if data is None:
                incomplete = True
                break
            total += len(data)
            if len(data) > policy.max_record_bytes or total > policy.max_journal_bytes:
                raise _refuse()
            if not data.endswith(b"\n"):
                incomplete = True
                break
            entry = JournalEntry.model_validate_json(data)
            if (
                len(rows) >= policy.max_records
                or entry.previous_sha256 != previous
                or entry.row.sequence != len(rows)
            ):
                raise _refuse()
            rows.append(entry.row)
            previous = digest(entry)
        summary = None
        inputs = tuple(row for row in rows if row.event == "local_input")
        input_policy = header.config.local_inputs
        if inputs and input_policy is None:
            raise _refuse()
        for row in inputs:
            if row.local_input is not None:
                row.local_input.validate_policy(input_policy)
        from ghimera.graph_planning import validate_rows as validate_planning_rows
        from ghimera.semantic_graph import validate_rows

        validate_rows(header.config, tuple(rows))
        validate_planning_rows(header.config, tuple(rows))
        from ghimera.identity_automation import validate_identity_rows

        validate_identity_rows(header.config, tuple(rows))
        from ghimera.judgment_validation import validate_judgment_rows

        validate_judgment_rows(header.config, header.goal.text, tuple(rows))
        from ghimera.source_acquisition_types import validate_acquisition_rows

        validate_acquisition_rows(header.config, tuple(rows))
        from ghimera.research_reranking import validate_rerank_rows

        validate_rerank_rows(header.config, tuple(rows))
        from ghimera.run_encoding import validate_run_encoding_rows

        encoding_spend = validate_run_encoding_rows(header.config, tuple(rows), header=header)
        summary_path = path / "summary.json"
        if Path(retained_files.select(summary_path)).exists():
            summary = JournalSummary.model_validate_json(
                _read_file(summary_path, policy.max_summary_bytes)
            )
            receipt = summary.receipt
            retained = tuple(row for row in rows if row.retained_source is not None)
            if len(retained) != len(summary.retained_documents) or tuple(
                (row.url, row.retained_source) for row in retained
            ) != tuple((item.url, item.origin) for item in summary.retained_documents):
                raise _refuse()
            if (
                incomplete
                or summary.run_id != run_id
                or summary.header_sha256 != digest(header)
                or summary.last_entry_sha256 != previous
                or summary.ledger_rows != len(rows)
                or receipt.effective_config != header.config
                or receipt.judge != header.judge
                or receipt.fetches != count_fetch_attempts(header.config, tuple(rows))
                or receipt.bytes_read != sum(row.bytes_read for row in rows)
                or (receipt.encoding_calls, receipt.encoding_chars) != encoding_spend
                or receipt.judge_calls
                != (
                    sum(row.model_intent is not None for row in rows)
                    if header.config.model_work is not None
                    else sum(
                        row.event
                        in {
                            "verdict",
                            "grade",
                            "plan",
                            "assessment",
                            "answer",
                            "review",
                            "semantic",
                            "semantic_review",
                            "identity_propose",
                            "identity_review",
                            "transcription_model",
                        }
                        for row in rows
                    )
                )
                or not rows
                or rows[-1].event != "stop"
                or rows[-1].reason != receipt.stop_reason
            ):
                raise _refuse()
        return JournalReport(
            schema="chimera.run-journal-report/1",
            state="complete" if summary is not None else "unsealed",
            header=header,
            rows=tuple(rows),
            incomplete_tail=incomplete,
            summary=summary,
        )
    except OSError as exc:
        raise _carry(exc, "reading the run journal") from None
    except ValidationError as exc:
        raise _refuse(
            f"journal record failed validation ({exc.error_count()} errors, "
            f"first at {'.'.join(map(str, exc.errors()[0]['loc'])) or 'root'})"
        ) from None
    except ValueError as exc:
        raise _refuse(f"journal rows failed a binding check: {exc}") from None


def main() -> int:
    parser = argparse.ArgumentParser(description="Inspect a run journal without resuming it.")
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--run-id", required=True)
    arguments = parser.parse_args()
    try:
        config = GhimeraConfig.from_toml(arguments.config)
        if config.journal is None:
            raise _refuse()
        report = read_journal(config.journal, arguments.run_id)
        # Deliberately do not print full source bodies, model context, or effective endpoints.
        summary = report.summary
        sys.stdout.write(
            f"run_id={report.header.run_id} state={report.state} rows={len(report.rows)} "
            f"incomplete_tail={str(report.incomplete_tail).lower()} "
            f"stop_reason={summary.receipt.stop_reason if summary else 'unsealed'}\n"
        )
        return 0 if report.state == "complete" else 1
    except (GhimeraRefused, OSError, ValueError):
        sys.stderr.write(f"{RefusalCode.LEDGER_SINK_FAILED.value}\n")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
