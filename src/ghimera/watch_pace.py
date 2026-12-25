"""Per-host pacing at a fast human pace, shared by every watch in a process.

* one request at a time per host (an ``asyncio.Lock`` per host);
* a jittered gap after each request to the same host, uniform between the
  pace's ``min_delay_seconds`` and ``max_delay_seconds``;
* a rolling hourly cap per host, counted in the persistent state so it holds
  across runs and restarts;
* cooldowns after a throttle, honoring a longer ``Retry-After``;
* a global bound on simultaneous requests, so many hosts run in parallel
  without the collector itself becoming the burst.

A cooled or capped host never holds a global slot while it waits, so other
hosts keep moving. A blocked host is skipped until its block expires.
"""

import asyncio
import random
import time
from collections.abc import AsyncIterator, Awaitable, Callable
from contextlib import asynccontextmanager
from datetime import UTC, datetime
from email.utils import parsedate_to_datetime

from ghimera.watch_state import WatchState
from ghimera.watch_types import WatchPace

Clock = Callable[[], float]
Sleep = Callable[[float], Awaitable[None]]


class HostUnavailable(Exception):
    """The host is blocked or over its hourly cap; skip it for this run."""

    def __init__(self, host: str, reason: str) -> None:
        super().__init__(f"{host}: {reason}")
        self.host = host
        self.reason = reason


def retry_after_seconds(value: str, now: float) -> float | None:
    """``Retry-After`` as delta seconds or an HTTP date; ``None`` when malformed."""
    text = value.strip()
    if not text:
        return None
    if text.isdigit():
        return float(text)
    try:
        moment = parsedate_to_datetime(text)
    except (TypeError, ValueError):
        return None
    if moment.tzinfo is None:
        moment = moment.replace(tzinfo=UTC)
    return max(0.0, moment.timestamp() - now)


class HostPacer:
    def __init__(
        self,
        state: WatchState,
        *,
        global_concurrency: int = 6,
        clock: Clock = time.time,
        sleep: Sleep = asyncio.sleep,
        rng: random.Random | None = None,
    ) -> None:
        self._state = state
        self._clock = clock
        self._sleep = sleep
        self._rng = rng or random.SystemRandom()
        self._locks: dict[str, asyncio.Lock] = {}
        self._next: dict[str, float] = {}
        self._global = asyncio.Semaphore(global_concurrency)

    def _lock(self, host: str) -> asyncio.Lock:
        if host not in self._locks:
            self._locks[host] = asyncio.Lock()
        return self._locks[host]

    def available(self, host: str) -> str:
        """Empty when the host may be asked, else why not (a live block)."""
        held = self._state.host(host)
        if held.blocked_reason and held.cooldown_until > self._clock():
            return held.blocked_reason
        return ""

    @asynccontextmanager
    async def slot(self, host: str, pace: WatchPace) -> AsyncIterator[None]:
        async with self._lock(host):
            while True:
                held = self._state.host(host)
                now = self._clock()
                if held.blocked_reason and held.cooldown_until > now:
                    raise HostUnavailable(host, held.blocked_reason)
                if held.blocked_reason:
                    self._state.unblock(host)
                if self._state.requests_since(host, now - 3600.0) >= pace.hourly_cap:
                    raise HostUnavailable(host, "hourly_cap")
                ready = max(held.cooldown_until, self._next.get(host, 0.0))
                if ready <= now:
                    break
                await self._sleep(ready - now)
            async with self._global:
                self._state.record_request(host, self._clock())
                try:
                    yield
                finally:
                    gap = self._rng.uniform(pace.min_delay_seconds, pace.max_delay_seconds)
                    self._next[host] = self._clock() + gap

    def throttled(self, host: str, pace: WatchPace, attempt: int, retry_after: str) -> float:
        """Cool the host after a throttle; returns the wait applied."""
        now = self._clock()
        wait = float(min(pace.backoff_seconds * (2**attempt), pace.backoff_max_seconds))
        if pace.respect_retry_after:
            declared = retry_after_seconds(retry_after, now)
            if declared is not None:
                wait = max(wait, float(declared))
        self._state.cool(host, now + wait)
        return wait

    def blocked(self, host: str, pace: WatchPace, reason: str, status: int) -> None:
        now = self._clock()
        self._state.block(host, reason, status, now, now + pace.blocked_retry_seconds)


def utc_iso(moment: float) -> str:
    return datetime.fromtimestamp(moment, UTC).isoformat().replace("+00:00", "Z")
