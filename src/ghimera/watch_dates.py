"""Publication dates as publishers write them, read into ISO 8601 with an offset.

Covered: ISO 8601 and its common space-separated form; ``YYYY-MM-DD``,
``YYYY/MM/DD`` and ``YYYY.MM.DD`` with an optional time; ``YYYY年M月D日``
with ``HH:MM`` or ``HH時MM分``; the Republic of China calendar
(``中華民國115年11月6日``, ``民國115年``, and the dotted ``115.11.07``);
Japan's eras (``令和8年11月5日``); RFC 2822 dates; ``ctime`` stamps
(``Sat Nov  7 09:12:33 2026``, PTT's); and English month names
(``Nov 7, 2026``, ``7 November 2026``). A value with no zone is read in the
site's zone. A value that is not a date returns ``None``; nothing is guessed.
"""

import re
import unicodedata
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta, timezone
from email.utils import parsedate_to_datetime
from typing import Literal
from zoneinfo import ZoneInfo

Precision = Literal["second", "minute", "day"]

_ERAS = {"令和": 2018, "平成": 1988, "昭和": 1925}
_MONTHS = {
    name: number
    for number, names in enumerate(
        (
            ("jan", "january"),
            ("feb", "february"),
            ("mar", "march"),
            ("apr", "april"),
            ("may",),
            ("jun", "june"),
            ("jul", "july"),
            ("aug", "august"),
            ("sep", "sept", "september"),
            ("oct", "october"),
            ("nov", "november"),
            ("dec", "december"),
        ),
        start=1,
    )
    for name in names
}
_TIME = r"(?:[ T]*(?P<h>\d{1,2})[:時时](?P<mi>\d{2})(?:[:分](?P<s>\d{2}))?)?"
_ZONE = r"(?P<z>Z|[+-]\d{2}:?\d{2})?"

_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    (
        "iso",
        re.compile(
            r"(?P<y>\d{4})-(?P<m>\d{1,2})-(?P<d>\d{1,2})"
            r"(?:[T ](?P<h>\d{1,2}):(?P<mi>\d{2})(?::(?P<s>\d{2})(?:\.\d+)?)?" + _ZONE + ")?"
        ),
    ),
    (
        "roc",
        re.compile(
            r"(?:中華)?民國\s*(?P<y>\d{2,3})\s*年\s*(?P<m>\d{1,2})\s*月\s*(?P<d>\d{1,2})\s*日"
            + _TIME
        ),
    ),
    (
        "era",
        re.compile(
            r"(?P<era>令和|平成|昭和)\s*(?P<y>\d{1,2}|元)\s*年\s*(?P<m>\d{1,2})\s*月"
            r"\s*(?P<d>\d{1,2})\s*日" + _TIME
        ),
    ),
    ("cjk", re.compile(r"(?P<y>\d{4})\s*年\s*(?P<m>\d{1,2})\s*月\s*(?P<d>\d{1,2})\s*日" + _TIME)),
    (
        "slash",
        re.compile(
            r"(?P<y>\d{4})[/.](?P<m>\d{1,2})[/.](?P<d>\d{1,2})"
            r"(?:[ T]+(?P<h>\d{1,2}):(?P<mi>\d{2})(?::(?P<s>\d{2}))?)?"
        ),
    ),
    ("roc_dot", re.compile(r"(?<!\d)(?P<y>1\d{2})\.(?P<m>\d{1,2})\.(?P<d>\d{1,2})(?!\d)")),
    (
        "ctime",
        re.compile(
            r"(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun)\s+(?P<mon>[A-Za-z]{3})\s+(?P<d>\d{1,2})\s+"
            r"(?P<h>\d{1,2}):(?P<mi>\d{2}):(?P<s>\d{2})\s+(?P<y>\d{4})"
        ),
    ),
    (
        "mdy",
        re.compile(
            r"(?P<mon>[A-Za-z]{3,9})\.?\s+(?P<d>\d{1,2}),?\s+(?P<y>\d{4})"
            r"(?:,?\s+(?P<h>\d{1,2}):(?P<mi>\d{2}))?"
        ),
    ),
    (
        "dmy",
        re.compile(
            r"(?P<d>\d{1,2})\s+(?P<mon>[A-Za-z]{3,9})\.?,?\s+(?P<y>\d{4})"
            r"(?:,?\s+(?P<h>\d{1,2}):(?P<mi>\d{2}))?"
        ),
    ),
)


@dataclass(frozen=True)
class ParsedDate:
    iso: str
    raw: str
    precision: Precision


def _zone_of(text: str | None, local: ZoneInfo) -> timezone | ZoneInfo:
    if not text:
        return local
    if text == "Z":
        return UTC
    sign = -1 if text[0] == "-" else 1
    digits = text[1:].replace(":", "")
    return timezone(sign * timedelta(hours=int(digits[:2]), minutes=int(digits[2:])))


def _one(kind: str, found: re.Match[str], local: ZoneInfo) -> ParsedDate | None:
    groups = found.groupdict()
    year_text = groups.get("y") or ""
    if kind == "era":
        year = _ERAS[groups["era"]] + (1 if year_text == "元" else int(year_text))
    elif kind in ("roc", "roc_dot"):
        year = 1911 + int(year_text)
    else:
        year = int(year_text)
    if groups.get("mon") is not None:
        month = _MONTHS.get(groups["mon"].lower().rstrip("."))
        if month is None:
            return None
    else:
        month = int(groups["m"])
    hour, minute, second = groups.get("h"), groups.get("mi"), groups.get("s")
    precision: Precision = "second" if second else "minute" if minute else "day"
    try:
        moment = datetime(
            year,
            month,
            int(groups["d"]),
            int(hour or 0),
            int(minute or 0),
            int(second or 0),
            tzinfo=_zone_of(groups.get("z"), local),
        )
    except ValueError:
        return None
    if not 1990 <= moment.year <= 2100:
        return None
    return ParsedDate(moment.isoformat(), found.group(0).strip(), precision)


def parse_date(text: str, zone: str = "UTC") -> ParsedDate | None:
    """The first date in ``text``, read in ``zone`` when it carries none."""
    if not text or not text.strip():
        return None
    local = ZoneInfo(zone)
    # Full-width digits and punctuation (令和８年１１月５日) read as their ASCII forms.
    stripped = unicodedata.normalize("NFKC", text).strip()
    if re.match(r"(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun),\s+\d{1,2}\s+[A-Za-z]{3}\s+\d{4}", stripped):
        try:
            moment = parsedate_to_datetime(stripped)
        except (TypeError, ValueError):
            moment = None
        if moment is not None:
            if moment.utcoffset() is None:
                moment = moment.replace(tzinfo=local)
            return ParsedDate(moment.isoformat(), stripped, "second")
    best: tuple[int, ParsedDate] | None = None
    for kind, pattern in _PATTERNS:
        for found in pattern.finditer(stripped):
            parsed = _one(kind, found, local)
            if parsed is not None:
                if best is None or found.start() < best[0]:
                    best = (found.start(), parsed)
                break
    return best[1] if best else None


def date_in_url(url: str, zone: str = "UTC") -> ParsedDate | None:
    """A date a publisher wrote into the path: ``/2026/11/07/``, ``t20261104_``, ``p20261105_``."""
    for pattern in (
        r"/(?P<y>20\d{2})/(?P<m>\d{1,2})/(?P<d>\d{1,2})/",
        r"(?<!\d)(?P<y>20\d{2})-(?P<m>\d{2})-(?P<d>\d{2})(?!\d)",
        r"[a-z_/](?P<y>20\d{2})(?P<m>[01]\d)(?P<d>[0-3]\d)(?:[_./-]|$)",
    ):
        found = re.search(pattern, url)
        if found:
            parsed = _one("iso", found, ZoneInfo(zone))
            if parsed is not None:
                return ParsedDate(parsed.iso, found.group(0), "day")
    return None
