"""``ghimera-watch``: check, run once, or serve standing watches on their schedules.

    ghimera-watch check SPEC.toml...
    ghimera-watch run   --state DIR --out DIR [--egress NAME] [--run-id ID]
                        [--robots-decision FILE] [--grounding FILE [--grounding-bearer-env NAME]]
                        SPEC.toml...
    ghimera-watch serve --state DIR --out DIR --specs DIR [--egress NAME]
                        [--robots-decision FILE [--requests-under-decision]]
                        [--grounding FILE [--grounding-bearer-env NAME]]

``serve`` reads every ``*.toml`` in ``--specs`` (re-read each minute, so a
watch is added, changed or removed without a restart), fires each watch at its
cron times, never starts a watch while its previous run is still going, and
writes one JSON line per run receipt to stdout. ``--state`` holds the private
validators, digests, request log and blocks; ``--out`` receives the batches
(:class:`~ghimera.watch_sink.DirectoryWatchSink`). SIGTERM finishes the runs in
flight and exits. ``--robots-decision`` names the deployment's recorded owner
decision (``ghimera.watch-robots/1``) under which standing watches read past
robots rules; on-demand requests run under it only with ``--requests-under-decision``
(0.4.20). ``--grounding`` names the
grounded search a blocked standing site falls back on: ``ghimera.gemini-grounding/1``
(0.4.20; the platform's provider key from ``GEMINI_API_KEY`` or ``GOOGLE_API_KEY``) or
``ghimera.mcp-leads/1`` (the mission collector's ``[search]``, with the bearer in the
variable ``--grounding-bearer-env`` names). No key or bearer is ever printed.
"""

import argparse
import asyncio
import json
import os
import signal
import sys
from collections.abc import Sequence
from datetime import UTC, datetime
from pathlib import Path

from ghimera.search import GroundedSearch
from ghimera.watch import WatchRunner
from ghimera.watch_fetch import CurlWatchTransport, WatchTransport
from ghimera.watch_pace import HostPacer
from ghimera.watch_request import WatchRequest
from ghimera.watch_schedule import CronSchedule
from ghimera.watch_sink import DirectoryWatchSink
from ghimera.watch_state import WatchState
from ghimera.watch_types import WatchRobotsDecision, WatchRunReceipt, WatchSpec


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

    def __init__(
        self,
        state: WatchState,
        pacer: HostPacer,
        egress: str,
        decision: WatchRobotsDecision | None = None,
        grounding: GroundedSearch | None = None,
        requests_under_decision: bool = False,
    ) -> None:
        self.transports = _Transports()
        self.state, self.pacer, self.egress, self.decision = state, pacer, egress, decision
        self.grounding = grounding
        self.requests_under_decision = requests_under_decision
        self._runners: dict[tuple[int, bool], WatchRunner] = {}

    def runner(self, spec: WatchSpec, *, standing: bool = True) -> WatchRunner:
        """A standing watch runs under the deployment's robots decision and grounding fallback;
        an on-demand request under the decision only when the node says so, and never grounds."""
        transport = self.transports.for_spec(spec)
        key = (id(transport), standing)
        if key not in self._runners:
            self._runners[key] = WatchRunner(
                transport,
                self.state,
                self.pacer,
                egress=self.egress,
                robots_decision=(
                    self.decision if standing or self.requests_under_decision else None
                ),
                grounding=self.grounding if standing else None,
            )
        return self._runners[key]


def _decision(path: Path | None) -> WatchRobotsDecision | None:
    if path is None:
        return None
    decision = WatchRobotsDecision.from_toml(path)
    _emit({"robots_decision": decision.decision_id, "decided_by": decision.decided_by})
    return decision


def _grounding(binding: Path | None, bearer_env: str) -> GroundedSearch | None:
    """The binding's grounded search, or None with the reason said once (never the secret)."""
    if binding is None:
        return None
    from ghimera.watch_grounding import grounding_from

    search, how = grounding_from(binding, os.environ, bearer_env)
    if search is None:
        _emit({"grounding": "unavailable", "detail": how})
        return None
    _emit({"grounding": "ready", "provider": "/".join(search.identity), "credential": how})
    return search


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


async def _run_standing(
    dispatch: _Dispatch,
    sink: DirectoryWatchSink,
    spec: WatchSpec,
    run_id: str,
) -> list[WatchRunReceipt]:
    recovered = sink.deliver_archive(dispatch.state, spec.watch_id)
    if recovered is not None and recovered.run_id == run_id:
        return [recovered]
    receipt, items = await dispatch.runner(spec).run(
        spec,
        run_id,
        spool_root=str(sink.root.resolve()),
    )
    delivered = sink.deliver_archive(dispatch.state, spec.watch_id, items)
    result = delivered if delivered is not None else sink.write(receipt, items)
    return [recovered, result] if recovered is not None else [result]


async def _run_once(
    specs: list[WatchSpec],
    state_dir: Path,
    out_dir: Path,
    egress: str,
    run_id: str,
    decision: WatchRobotsDecision | None = None,
    grounding: GroundedSearch | None = None,
) -> int:
    state = WatchState(state_dir, create=True)
    dispatch = _Dispatch(state, HostPacer(state), egress, decision, grounding)
    sink = DirectoryWatchSink(out_dir)
    try:
        results = await asyncio.gather(
            *(_run_standing(dispatch, sink, spec, run_id) for spec in specs),
            return_exceptions=True,
        )
        failure = None
        for batch in results:
            if isinstance(batch, BaseException):
                if failure is None:
                    failure = batch
                continue
            for receipt in batch:
                _emit(receipt.model_dump(mode="json", by_alias=True))
        if failure is not None:
            raise failure
    finally:
        await dispatch.transports.close()
        state.close()
    return 0


def _admitted(request: WatchRequest, allowed: frozenset[str]) -> WatchSpec:
    """A request may only write into a source the node serves (``--allow-sources``)."""
    if request.record_source not in allowed:
        raise ValueError(f"record_source {request.record_source!r} is not one of {sorted(allowed)}")
    return request.to_spec()


async def _run_request(
    dispatch: "_Dispatch",
    sink: DirectoryWatchSink,
    request: WatchRequest,
    spec: WatchSpec,
    run_id: str,
) -> dict[str, object]:
    try:
        receipt, items = await asyncio.wait_for(
            dispatch.runner(spec, standing=False).run(spec, run_id),
            timeout=request.deadline_seconds,
        )
    except TimeoutError:
        return {
            "request_id": request.request_id,
            "run_id": run_id,
            "failed": "deadline",
            "detail": f"not finished in {request.deadline_seconds:.0f}s",
        }
    final = sink.write(receipt, items)
    return {
        "request_id": request.request_id,
        "requested_by": request.requested_by,
        **final.model_dump(mode="json", by_alias=True),
    }


async def _request_once(
    path: Path,
    state_dir: Path,
    out_dir: Path,
    egress: str,
    allowed: frozenset[str],
    decision: WatchRobotsDecision | None = None,
) -> int:
    request = WatchRequest.from_file(path)
    spec = _admitted(request, allowed)
    state = WatchState(state_dir, create=True)
    dispatch = _Dispatch(state, HostPacer(state), egress, decision, None, decision is not None)
    try:
        _emit(await _run_request(dispatch, DirectoryWatchSink(out_dir), request, spec, _run_id()))
    finally:
        await dispatch.transports.close()
        state.close()
    return 0


async def _serve(
    specs_dir: Path,
    state_dir: Path,
    out_dir: Path,
    egress: str,
    requests_dir: Path | None = None,
    allowed: frozenset[str] = frozenset(),
    decision: WatchRobotsDecision | None = None,
    grounding: GroundedSearch | None = None,
    requests_under_decision: bool = False,
) -> int:
    state = WatchState(state_dir, create=True)
    dispatch = _Dispatch(
        state, HostPacer(state), egress, decision, grounding, requests_under_decision
    )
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
            for receipt in await _run_standing(dispatch, sink, spec, run_id):
                _emit(receipt.model_dump(mode="json", by_alias=True))
        except Exception as error:  # one watch's failure never stops the others
            _emit(
                {
                    "watch_id": spec.watch_id,
                    "run_id": run_id,
                    "failed": type(error).__name__,
                    "detail": str(error)[:500],
                }
            )

    async def requested(path: Path) -> None:
        done = path.parent / "done"
        done.mkdir(mode=0o700, exist_ok=True)
        try:
            request = WatchRequest.from_file(path)
            spec = _admitted(request, allowed)
            _emit(await _run_request(dispatch, sink, request, spec, _run_id()))
        except Exception as error:  # a bad request is answered and set aside, never retried
            _emit({"request": path.name, "refused": f"{type(error).__name__}: {str(error)[:400]}"})
        finally:
            if path.exists():
                path.replace(done / path.name)

    try:
        while not stopping.is_set():
            if requests_dir is not None:
                for path in sorted(requests_dir.glob("*.json")):
                    key = f"request:{path.name}"
                    if key not in running or running[key].done():
                        running[key] = asyncio.create_task(requested(path))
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
    serving.add_argument(
        "--requests",
        type=Path,
        default=None,
        help="a directory of ghimera.watch-request/1 JSON files, each run once",
    )
    asking = commands.add_parser("request", help="run one on-demand request now")
    asking.add_argument("request", type=Path)
    for sub in (running, serving, asking):
        sub.add_argument("--state", required=True, type=Path)
        sub.add_argument("--out", required=True, type=Path)
        sub.add_argument("--egress", default="")
    for sub in (serving, asking):
        sub.add_argument(
            "--allow-sources",
            default="",
            help="comma-separated record sources an on-demand request may write",
        )
    running.add_argument("--run-id", default="")
    serving.add_argument(
        "--requests-under-decision",
        action="store_true",
        help="run on-demand requests under the robots decision too (recorded and counted)",
    )
    asking.add_argument(
        "--robots-decision",
        type=Path,
        default=None,
        help="run this request under the owner's recorded robots decision",
    )
    for sub in (running, serving):
        sub.add_argument(
            "--robots-decision",
            type=Path,
            default=None,
            help="a ghimera.watch-robots/1 file: the owner's recorded robots decision",
        )
        sub.add_argument(
            "--grounding",
            type=Path,
            default=None,
            help="a ghimera.mcp-leads/1 binding: the grounded search blocked sites fall back on",
        )
        sub.add_argument(
            "--grounding-bearer-env",
            default="",
            help="the environment variable holding the grounding's bearer (never printed)",
        )
    args = parser.parse_args(argv)
    if args.command == "check":
        return check(args.specs)
    if args.command == "run":
        decision = _decision(args.robots_decision)
        return asyncio.run(
            _run_once(
                _load(args.specs),
                args.state,
                args.out,
                args.egress,
                args.run_id or _run_id(),
                decision,
                _grounding(args.grounding, args.grounding_bearer_env),
            )
        )
    allowed = frozenset(name for name in args.allow_sources.split(",") if name)
    if args.command == "request":
        return asyncio.run(
            _request_once(
                args.request,
                args.state,
                args.out,
                args.egress,
                allowed,
                _decision(args.robots_decision),
            )
        )
    return asyncio.run(
        _serve(
            args.specs,
            args.state,
            args.out,
            args.egress,
            args.requests,
            allowed,
            _decision(args.robots_decision),
            _grounding(args.grounding, args.grounding_bearer_env),
            args.requests_under_decision,
        )
    )


if __name__ == "__main__":
    raise SystemExit(main())
