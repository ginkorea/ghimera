"""A five-field cron cadence: ``minute hour day-of-month month day-of-week``.

Each field takes ``*``, a number, a range ``a-b``, a step ``*/n`` or ``a-b/n``,
and comma lists of those. Day-of-week is 0-7 with 0 and 7 both Sunday. As in
cron, when both day fields are restricted a day matches if EITHER does.
Times are evaluated in the watch's ``schedule_timezone``; the next fire time
is returned in UTC.
"""

from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from zoneinfo import ZoneInfo

_BOUNDS = ((0, 59), (0, 23), (1, 31), (1, 12), (0, 7))
_NAMES = ("minute", "hour", "day-of-month", "month", "day-of-week")
_SEARCH_DAYS = 366 * 5


def _field(text: str, index: int) -> frozenset[int]:
    low, high = _BOUNDS[index]
    values: set[int] = set()
    for part in text.split(","):
        if not part:
            raise ValueError(f"empty {_NAMES[index]} entry")
        base, _, step_text = part.partition("/")
        step = 1
        if step_text:
            if not step_text.isdigit() or int(step_text) < 1:
                raise ValueError(f"{_NAMES[index]} step {step_text!r} is not a positive number")
            step = int(step_text)
        if base == "*":
            start, stop = low, high
        elif "-" in base:
            first, _, last = base.partition("-")
            if not (first.isdigit() and last.isdigit()):
                raise ValueError(f"{_NAMES[index]} range {base!r} is not numeric")
            start, stop = int(first), int(last)
        elif base.isdigit():
            start = int(base)
            stop = high if step_text else start
        else:
            raise ValueError(f"{_NAMES[index]} entry {part!r} is not cron syntax")
        if not (low <= start <= high and low <= stop <= high and start <= stop):
            raise ValueError(f"{_NAMES[index]} {part!r} is outside {low}-{high}")
        values.update(range(start, stop + 1, step))
    if index == 4 and 7 in values:
        values.discard(7)
        values.add(0)
    return frozenset(values)


@dataclass(frozen=True)
class CronSchedule:
    expression: str
    minutes: frozenset[int]
    hours: frozenset[int]
    days: frozenset[int]
    months: frozenset[int]
    weekdays: frozenset[int]
    days_restricted: bool
    weekdays_restricted: bool

    @classmethod
    def parse(cls, expression: str) -> "CronSchedule":
        parts = expression.split()
        if len(parts) != 5:
            raise ValueError(f"cron {expression!r} needs five fields, has {len(parts)}")
        fields = [_field(text, index) for index, text in enumerate(parts)]
        return cls(
            expression,
            fields[0],
            fields[1],
            fields[2],
            fields[3],
            fields[4],
            parts[2] != "*",
            parts[4] != "*",
        )

    def _day_matches(self, moment: datetime) -> bool:
        weekday = (moment.weekday() + 1) % 7  # cron: Sunday 0
        day_ok = moment.day in self.days
        weekday_ok = weekday in self.weekdays
        if self.days_restricted and self.weekdays_restricted:
            return day_ok or weekday_ok
        return day_ok and weekday_ok

    def next_after(self, moment: datetime, zone: str = "UTC") -> datetime:
        """The first matching minute strictly after ``moment`` (aware), in UTC."""
        if moment.utcoffset() is None:
            raise ValueError("next_after needs an aware datetime")
        tz = ZoneInfo(zone)
        local = moment.astimezone(tz).replace(second=0, microsecond=0) + timedelta(minutes=1)
        limit = local + timedelta(days=_SEARCH_DAYS)
        while local < limit:
            if local.month not in self.months:
                local = (local.replace(day=1, hour=0, minute=0) + timedelta(days=32)).replace(day=1)
                continue
            if not self._day_matches(local):
                local = local.replace(hour=0, minute=0) + timedelta(days=1)
                continue
            if local.hour not in self.hours:
                local = local.replace(minute=0) + timedelta(hours=1)
                continue
            if local.minute not in self.minutes:
                local += timedelta(minutes=1)
                continue
            return local.astimezone(UTC)
        raise ValueError(f"cron {self.expression!r} never fires")
