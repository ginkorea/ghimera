"""Read the canonical bytes of plain and gzip-compressed private records."""

import os
import stat
import zlib
from collections.abc import Iterator
from pathlib import Path
from typing import BinaryIO

_BLOCK = 65536


def select(name: Path | str, *, directory: int | None = None) -> str:
    """Select a unique regular file without following the final component."""
    base = os.fspath(name)
    selected = None
    candidates = [base, base + ".gz"]
    if os.path.basename(base) == "ledger.jsonl":
        candidates.append(base + ".bgz")
    for candidate in candidates:
        try:
            info = os.stat(candidate, dir_fd=directory, follow_symlinks=False)
        except FileNotFoundError:
            continue
        if selected or not stat.S_ISREG(info.st_mode):
            raise ValueError("conflicting or invalid retained record")
        selected = candidate
    # The caller opens by descriptor and reports the missing original name.
    return selected or base


def storage_limit(limit: int, gzip: bool) -> int:
    return limit + limit // 16 + _BLOCK if gzip else limit


def chunks(stream: BinaryIO, limit: int, *, gzip: bool) -> Iterator[bytes]:
    remaining = storage_limit(limit, gzip)
    decoder = zlib.decompressobj(31) if gzip else None
    while data := stream.read(_BLOCK):
        remaining -= len(data)
        if remaining < 0:
            raise ValueError("retained record exceeds storage limit")
        while data:
            if decoder is None:
                part, data = data, b""
            else:
                try:
                    part = decoder.decompress(data, min(limit + 1, _BLOCK))
                except zlib.error:
                    raise ValueError("invalid gzip record") from None
                if decoder.unused_data:
                    raise ValueError("unexpected gzip tail")
                data = decoder.unconsumed_tail
            limit -= len(part)
            if limit < 0:
                raise ValueError("retained record exceeds decoded limit")
            if part:
                yield part
    if decoder is not None and not decoder.eof:
        raise ValueError("incomplete gzip record")


def lines(parts: Iterator[bytes], max_record: int) -> Iterator[bytes]:
    line = bytearray()
    for data in parts:
        start = 0
        while start < len(data):
            end = data.find(b"\n", start)
            through = len(data) if end == -1 else end + 1
            if len(line) + through - start > max_record:
                raise ValueError("journal line exceeds max_record_bytes")
            line.extend(data[start:through])
            if end != -1:
                yield bytes(line)
                line.clear()
            start = through
    if line:
        yield bytes(line)


def blocks(stream: BinaryIO, limit: int, max_record: int) -> Iterator[bytes | None]:
    """Yield one CRC-checked line per member. None marks an incomplete final member."""
    remaining = storage_limit(limit, True)
    decoder = None
    line = bytearray()
    while data := stream.read(_BLOCK):
        remaining -= len(data)
        if remaining < 0:
            raise ValueError("journal exceeds storage limit")
        while data:
            if decoder is None:
                decoder = zlib.decompressobj(31)
            try:
                part = decoder.decompress(data, min(_BLOCK, limit + 1, max_record - len(line) + 1))
            except zlib.error:
                raise ValueError("invalid gzip journal block") from None
            limit -= len(part)
            line.extend(part)
            if limit < 0 or len(line) > max_record:
                raise ValueError("journal block exceeds limit")
            if not decoder.eof:
                data = decoder.unconsumed_tail
                continue
            if not line or line.find(b"\n") != len(line) - 1:
                raise ValueError("expected one line per journal block")
            yield bytes(line)
            line.clear()
            data = decoder.unused_data
            decoder = None
    if decoder is not None:
        yield None
