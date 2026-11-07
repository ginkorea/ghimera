"""``ghimera-watch``: check, run once, or serve standing watches on their schedules.

    ghimera-watch check SPEC.toml...
    ghimera-watch run   --state DIR --out DIR [--egress NAME] [--run-id ID] SPEC.toml...
    ghimera-watch serve --state DIR --out DIR --specs DIR [--egress NAME]

``serve`` reads every ``*.toml`` in ``--specs`` (re-read each minute, so a
watch is added, changed or removed without a restart), fires each watch at its
cron times, never starts a watch while its previous run is still going, and
writes one JSON line per run receipt to stdout. ``--state`` holds the private
validators, digests, request log and blocks; ``--out`` receives the batches
(:class:`~ghimera.watch_sink.DirectoryWatchSink`). SIGTERM finishes the runs in
flight and exits.
"""

import argparse
import asyncio
import json
import signal
import sys
from collections.abc import Sequence
from datetime import UTC, datetime
from pathlib import Path

from ghimera.watch import WatchRunner, run_watches
from ghimera.watch_fetch import CurlWatchTransport, WatchTransport
from ghimera.watch_pace import HostPacer
from ghimera.watch_schedule import CronSchedule
from ghimera.watch_sink import DirectoryWatchSink
from ghimera.watch_state import WatchState
from ghimera.watch_types import WatchSpec


def _run_id(moment: datetime | None = None) -> str:
    return (moment or datetime.now(UTC)).strftime("%Y%m%dT%H%M%SZ")


def _emit(payload: object) -> None:
    sys.stdout.write(json.dumps(payload, ensure_ascii=False, sort_keys=True) + "\n")
    sys.stdout.flush()


class _Transports:
    """One browser-impersonating session per (profile, accept-language)."""

    def __init__(self) -> None:
        self._held: dict[tuple[str, str], WatchTransport] = {}

    def for_spec(self, spec: WatchSpec) -> WatchTransport:
        key = (spec.impersonation_profile, spec.accept_language)
        if key not in self._held:
            self._held[key] = CurlWatchTransport(
                spec.impersonation_profile, accept_language=spec.accept_language
            )
        return self._held[key]

    async def close(self) -> None:
        for transport in self._held.values():
            await transport.close()


class _Dispatch:
    """Route each spec to its transport while sharing one state, pacer and robots cache."""

    def __init__(self, state: WatchState, pacer: HostPacer, egress: str) -> None:
        self.transports = _Transports()
        self.state, self.pacer, self.egress = state, pacer, egress
        self._runners: dict[int, WatchRunner] = {}

    def runner(self, spec: WatchSpec) -> WatchRunner:
        transport = self.transports.for_spec(spec)
        key = id(transport)
        if key not in self._runners:
            self._runners[key] = WatchRunner(transport, self.state, self.pacer, egress=self.egress)
        return self._runners[key]


def _load(paths: Sequence[Path]) -> list[WatchSpec]:
    return [WatchSpec.from_toml(path) for path in paths]


def check(paths: Sequence[Path]) -> int:
    for path, spec in zip(paths, _load(paths), strict=True):
        schedule = CronSchedule.parse(spec.schedule)
        _emit(
            {
                "spec": str(path),
                "watch_id": spec.watch_id,
                "record_source": spec.record_source,
                "spec_sha256": spec.digest(),
                "sites": [site.site_id for site in spec.sites],
                "next_run": schedule.next_after(
                    datetime.now(UTC), spec.schedule_timezone
                ).isoformat(),
            }
        )
    return 0


async def _run_once(
    specs: list[WatchSpec], state_dir: Path, out_dir: Path, egress: str, run_id: str
) -> int:
    state = WatchState(state_dir, create=True)
    dispatch = _Dispatch(state, HostPacer(state), egress)
    sink = DirectoryWatchSink(out_dir)
    try:
        groups: dict[int, list[WatchSpec]] = {}
        for spec in specs:
            groups.setdefault(id(dispatch.runner(spec)), []).append(spec)
        runners = {id(dispatch.runner(spec)): dispatch.runner(spec) for spec in specs}
        results = await asyncio.gather(
            *(run_watches(runners[key], group, run_id) for key, group in groups.items())
        )
        for batch in results:
            for receipt, items in batch:
                _emit(sink.write(receipt, items).model_dump(mode="json", by_alias=True))
    finally:
        await dispatch.transports.close()
        state.close()
    return 0


async def _serve(specs_dir: Path, state_dir: Path, out_dir: Path, egress: str) -> int:
    state = WatchState(state_dir, create=True)
    dispatch = _Dispatch(state, HostPacer(state), egress)
    sink = DirectoryWatchSink(out_dir)
    stopping = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(signum, stopping.set)
    running: dict[str, asyncio.Task[None]] = {}
    due: dict[str, datetime] = {}
    specs: dict[str, WatchSpec] = {}

    async def one(spec: WatchSpec, fire: datetime) -> None:
        run_id = _run_id(fire)
        try:
            receipt, items = await dispatch.runner(spec).run(spec, run_id)
            _emit(sink.write(receipt, items).model_dump(mode="json", by_alias=True))
        except Exception as error:  # one watch's failure never stops the others
            _emit(
                {
                    "watch_id": spec.watch_id,
                    "run_id": run_id,
                    "failed": type(error).__name__,
                    "detail": str(error)[:500],
                }
            )

    try:
        while not stopping.is_set():
            loaded: dict[str, WatchSpec] = {}
            for path in sorted(specs_dir.glob("*.toml")):
                try:
                    spec = WatchSpec.from_toml(path)
                except (ValueError, OSError) as error:
                    _emit({"spec": str(path), "refused": str(error)[:500]})
                    continue
                loaded[spec.watch_id] = spec
            now = datetime.now(UTC)
            for watch_id, spec in loaded.items():
                previous = specs.get(watch_id)
                if previous is None or previous.digest() != spec.digest() or watch_id not in due:
                    due[watch_id] = CronSchedule.parse(spec.schedule).next_after(
                        now, spec.schedule_timezone
                    )
                    _emit(
                        {
                            "watch_id": watch_id,
                            "spec_sha256": spec.digest(),
                            "next_run": due[watch_id].isoformat(),
                        }
                    )
            for gone in set(due) - set(loaded):
                due.pop(gone)
            specs = loaded
            for watch_id, fire in list(due.items()):
                if fire <= now and not (watch_id in running and not running[watch_id].done()):
                    running[watch_id] = asyncio.create_task(one(specs[watch_id], fire))
                    due[watch_id] = CronSchedule.parse(specs[watch_id].schedule).next_after(
                        now, specs[watch_id].schedule_timezone
                    )
            earliest = min(due.values(), default=None)
            pause = (
                60.0
                if earliest is None
                else min(60.0, max(1.0, (earliest - datetime.now(UTC)).total_seconds()))
            )
            try:
                await asyncio.wait_for(stopping.wait(), timeout=pause)
            except TimeoutError:
                pass
        if running:
            await asyncio.gather(*running.values(), return_exceptions=True)
    finally:
        await dispatch.transports.close()
        state.close()
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="ghimera-watch",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    commands = parser.add_subparsers(dest="command", required=True)
    checking = commands.add_parser("check", help="validate specs offline")
    checking.add_argument("specs", nargs="+", type=Path)
    running = commands.add_parser("run", help="run the named watches once now")
    running.add_argument("specs", nargs="+", type=Path)
    serving = commands.add_parser("serve", help="run every spec in a directory on its schedule")
    serving.add_argument("--specs", required=True, type=Path)
    for sub in (running, serving):
        sub.add_argument("--state", required=True, type=Path)
        sub.add_argument("--out", required=True, type=Path)
        sub.add_argument("--egress", default="")
    running.add_argument("--run-id", default="")
    args = parser.parse_args(argv)
    if args.command == "check":
        return check(args.specs)
    if args.command == "run":
        return asyncio.run(
            _run_once(
                _load(args.specs), args.state, args.out, args.egress, args.run_id or _run_id()
            )
        )
    return asyncio.run(_serve(args.specs, args.state, args.out, args.egress))


if __name__ == "__main__":
    raise SystemExit(main())
