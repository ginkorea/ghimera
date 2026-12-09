"""Official JSON documents read as calendars: one watch item per record (0.4.19).

A ``records`` seed names one machine-readable document that a publisher offers
for reuse (a schedule, an election calendar) and a :class:`RecordsMapping` that
says where its list of records is and which fields carry the id, title, body
and dates. Each record becomes one :class:`EventRecord`; the runner turns it
into a ``ghimera.watch-item/1`` with the same change detection as a page, so an
entry that moves its date or changes its text is the next version of the same
item. Nothing here contacts a network.
"""

import csv
import io
import json
import re
import string
from dataclasses import dataclass
from datetime import datetime
from typing import Any
from urllib.parse import quote
from zoneinfo import ZoneInfo

from ghimera.watch_dates import ParsedDate, parse_date
from ghimera.watch_types import RecordsMapping

_COMPACT = re.compile(
    r"(?P<y>\d{4})(?P<m>\d{2})(?P<d>\d{2})(?:(?P<h>\d{2})(?P<mi>\d{2})(?P<s>\d{2}))?"
)


_MIDNIGHT = re.compile(r"\d{4}-\d{2}-\d{2}[T ]00:00(?::00(?:\.0+)?)?")


@dataclass(frozen=True)
class EventRecord:
    """One record of a ``records`` document, read; ``key`` is stable across runs."""

    key: str
    url: str
    title: str
    body: str
    event_start: ParsedDate | None
    event_end: ParsedDate | None
    published: ParsedDate | None
    organiser: str


def records_of(body: bytes, path: str, document_format: str = "json") -> list[dict[str, Any]]:
    """The records at ``path`` in a JSON document, or the rows of a CSV one; else refuses."""
    try:
        text = body.decode("utf-8-sig")
    except UnicodeDecodeError as error:
        raise ValueError(f"not UTF-8: {error}") from None
    if document_format == "csv":
        rows = list(csv.DictReader(io.StringIO(text)))
        if not rows:
            raise ValueError("the CSV document holds no rows")
        return [dict(row) for row in rows]
    try:
        document: Any = json.loads(text)
    except json.JSONDecodeError as error:
        raise ValueError(f"not a JSON document: {error}") from None
    found: list[Any] = [document]
    for part in path.split(".") if path else ():
        name, flatten = part.removesuffix("[]"), part.endswith("[]")
        step: list[Any] = []
        for one in found:
            if not isinstance(one, dict) or name not in one:
                raise ValueError(f"the document has no {path!r}")
            value = one[name]
            if flatten:
                if not isinstance(value, list):
                    raise ValueError(f"{name} in {path!r} is not a list")
                step.extend(value)
            else:
                step.append(value)
        found = step
    lists = found
    if not all(isinstance(one, list) for one in lists):
        raise ValueError(f"{path or 'the document'} is not a list of records")
    records = [row for one in lists for row in one]
    if not all(isinstance(row, dict) for row in records):
        raise ValueError(f"{path or 'the document'} holds something other than records")
    return records


def _scalar(value: Any) -> str:
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (str, int, float)):
        return str(value).strip()
    return json.dumps(value, ensure_ascii=False, sort_keys=True)


def render(template: str, row: dict[str, Any]) -> str:
    """``template`` with each ``{field}`` replaced by the record's value; a missing one refuses."""
    out: list[str] = []
    for literal, name, _spec, _conversion in string.Formatter().parse(template):
        out.append(literal)
        if name is None:
            continue
        if name not in row:
            raise ValueError(f"the record has no field {name!r}")
        out.append(_scalar(row[name]))
    return "".join(out).strip()


def read_date(value: Any, zone: str) -> ParsedDate | None:
    """``20261128``, ``20261030134403``, or any form ``parse_date`` reads, in ``zone``."""
    text = _scalar(value)
    if not text:
        return None
    compact = _COMPACT.fullmatch(text)
    if compact is not None:
        parts = compact.groupdict()
        timed = parts["h"] is not None
        try:
            moment = datetime(
                int(parts["y"]),
                int(parts["m"]),
                int(parts["d"]),
                int(parts["h"] or 0),
                int(parts["mi"] or 0),
                int(parts["s"] or 0),
                tzinfo=ZoneInfo(zone),
            )
        except ValueError:
            return None
        return ParsedDate(moment.isoformat(), text, "second" if timed else "day")
    parsed = parse_date(text, zone)
    if parsed is not None and _MIDNIGHT.fullmatch(text):
        # "2026-11-08T00:00:00": a JSON API writing a date as a midnight stamp means the day.
        return ParsedDate(parsed.iso, parsed.raw, "day")
    return parsed


def _shown(date: ParsedDate) -> str:
    """The date as the body's first line shows it: the day, and the time when one was given."""
    return date.iso[:10] if date.precision == "day" else date.iso[:16].replace("T", " ")


def date_line(start: ParsedDate, end: ParsedDate | None, organiser: str, title: str) -> str:
    """``2026-11-28 中央選舉委員會：115年地方公職人員選舉投票`` (with `` – end`` for a span)."""
    when = _shown(start)
    if end is not None and end.iso != start.iso:
        when = f"{when} – {_shown(end)}"
    who = f" {organiser}：" if organiser else " "
    return f"{when}{who}{title}"


def missing(row: dict[str, Any], required: tuple[str, ...]) -> bool:
    """A record whose named fields are not all filled: skipped, not refused."""
    return any(not _scalar(row.get(name)) for name in required)


def _required_date(row: dict[str, Any], name: str, zone: str) -> ParsedDate:
    if name not in row:
        raise ValueError(f"the record has no field {name!r}")
    found = read_date(row[name], zone)
    if found is None:
        raise ValueError(f"{name} {row[name]!r} is not a date")
    return found


def read_record(
    row: dict[str, Any], mapping: RecordsMapping, zone: str, seed_url: str
) -> EventRecord:
    """One record read through the mapping; a record without a readable start date refuses."""
    key = render(mapping.id, row)
    if not key:
        raise ValueError(f"the record's id {mapping.id!r} is empty")
    start = _required_date(row, mapping.event_start, zone) if mapping.event_start else None
    end = read_date(row.get(mapping.event_end), zone) if mapping.event_end else None
    published = _required_date(row, mapping.published, zone) if mapping.published else None
    title = render(mapping.title, row)
    if not title:
        raise ValueError(f"the record's title {mapping.title!r} is empty")
    url = render(mapping.url, row) if mapping.url else f"{seed_url}#{quote(key, safe='')}"
    detail = render(mapping.body, row) if mapping.body else ""
    dated = start or published
    if dated is None:  # the mapping's validator names at least one of the two
        raise ValueError("the record has no date")
    line = date_line(dated, end if start else None, mapping.organiser, title)
    return EventRecord(
        key=key,
        url=url,
        title=title,
        body=f"{line}\n\n{detail}" if detail else line,
        event_start=start,
        event_end=end,
        published=published,
        organiser=mapping.organiser,
    )
