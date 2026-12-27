"""Bounded reads of independently persisted records."""

import gzip
import io
from pathlib import Path

import pytest

from ghimera import retained


def test_reconstructed_records_are_byte_exact() -> None:
    records = [b"a" * 65535 + b"\n", "부산 🚢\n".encode(), b"short tail"]
    raw = b"".join(records)
    for compressed in (True, False):
        data = gzip.compress(raw) if compressed else raw
        parts = retained.chunks(io.BytesIO(data), len(raw), gzip=compressed)
        assert list(retained.lines(parts, 65536)) == records
        with pytest.raises(ValueError, match="limit"):
            list(retained.chunks(io.BytesIO(data), len(raw) - 1, gzip=compressed))
        with pytest.raises(ValueError, match="max_record_bytes"):
            list(retained.lines(retained.chunks(io.BytesIO(data), len(raw), gzip=compressed), 400))


def test_reject_conflicts_and_bad_trailers(tmp_path: Path) -> None:
    base = tmp_path / "result.json"
    data = gzip.compress(b"{}\n")
    base.write_bytes(b"{}\n")
    base.with_suffix(".json.gz").write_bytes(data)
    with pytest.raises(ValueError, match="conflicting"):
        retained.select(base)
    invalid = data[:-8] + bytes([data[-8] ^ 1]) + data[-7:]
    for damaged in (data[:-1], invalid, data + b"extra", data + gzip.compress(b"")):
        with pytest.raises(ValueError):
            list(retained.chunks(io.BytesIO(damaged), 1000, gzip=True))


def test_journal_blocks_release_only_verified_entries() -> None:
    lines = [b"x" * 75000 + b"\n", b"second\n"]
    first, second = (gzip.compress(line) for line in lines)
    encoded = first + second
    assert list(retained.blocks(io.BytesIO(encoded), 80000, 76000)) == lines
    for end in range(1, len(second)):
        cut = io.BytesIO(first + second[:end])
        assert list(retained.blocks(cut, 80000, 76000)) == [lines[0], None]
    for wrong in (second[:-4] + b"xxxx", gzip.compress(b"a\nb\n"), gzip.compress(b"")):
        with pytest.raises(ValueError):
            list(retained.blocks(io.BytesIO(first + wrong), 80000, 76000))
    for total, record in ((80000, 75000), (75007, 76000)):
        with pytest.raises(ValueError, match="limit"):
            list(retained.blocks(io.BytesIO(encoded), total, record))
