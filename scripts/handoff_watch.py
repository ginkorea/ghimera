"""Exercise the scheduler on independent publishers sharing one overloaded collector."""

import collections
import json
import threading
import time
from pathlib import Path

from handoff_receiver import HOUR, PLAN

from control_fixtures import request, wait_until  # isort: skip
from sustained_report import distribution

OFFERS = json.loads(
    (
        Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable-offers.json"
    ).read_bytes()
)


class OfferClock:
    """Observe independent edits and offers, optionally submitting on publication."""

    def __init__(self, after_publication):
        self.after_publication = after_publication
        self.published = []
        self.started = []
        self.admissions = {}
        self.ready = threading.Condition()

    def publish(self):
        with self.ready:
            self.published.append(time.monotonic())
            self.ready.notify()
            return self.published[-1]

    def offer(self, number):
        if self.after_publication:
            with self.ready:
                if not self.ready.wait_for(
                    lambda: len(self.published) > number, OFFERS["max_startup_wait_seconds"]
                ):
                    raise TimeoutError("source did not publish the scheduled edition")
        assert len(self.started) == number
        self.started.append(time.monotonic())

    def accepted(self, number):
        self.admissions[number] = time.monotonic()

    def turnover(self, requested, observed, stride):
        """Record only relative timing and synthetic edition ordinals."""
        published = self.published[requested]
        next_offer = requested + stride
        replacement = self.published[next_offer] if next_offer < len(self.published) else None
        start = self.started[requested]
        reply = self.admissions[requested]
        if observed < requested:
            when = "early_offer" if start < published else "previous_after_publication"
        elif replacement is not None and start >= replacement:
            when = "replaced_before_offer"
        elif replacement is not None and reply >= replacement:
            when = "replaced_before_admission_reply"
        else:
            when = "changed_during_acquisition"
        return dict(
            requested=requested,
            observed=observed,
            phase=when,
            offer_ms=round(1000 * (start - published), 3),
            admission_reply_ms=round(1000 * (reply - published), 3),
            replaced_ms=round(1000 * (replacement - published), 3) if replacement else None,
        )

    def report(self, observations):
        assert len(self.started) == len(self.published)
        counts = collections.Counter()
        for requested, observed in observations:
            if observed < requested:
                early = self.started[requested] < self.published[requested]
                counts["older_before_publication" if early else "older_after_publication"] += 1
            else:
                counts["current" if observed == requested else "later"] += 1
        early = sum(a < b for a, b in zip(self.started, self.published, strict=True))
        if self.after_publication:
            assert not early
        return dict(
            schedule="after_publication" if self.after_publication else "independent",
            offered_before_publication=early,
            current=counts["current"],
            older_before_publication=counts["older_before_publication"],
            older_after_publication=counts["older_after_publication"],
            later=counts["later"],
        )


def anchor():
    period = HOUR["period_seconds"]
    delta = (HOUR["start_second"] - time.time()) % period
    return time.monotonic() + delta + (period if delta < 1 else 0)


def offset(edition, period, hourly):
    if hourly and edition:
        return (edition - 1) * period + HOUR["edit_second_after_start"]
    return edition * period


def edition_page(edition, watch=PLAN["watch"]):
    title = watch["title"].format(number=edition)
    return f"https://{watch['name']}.test/{watch['path']}", PLAN["body"].format(
        title=title
    ).encode()


def update(path, body):
    stage = path.with_suffix(".new")
    stage.write_bytes(body)
    stage.replace(path)


def until(stamp):
    if (delay := stamp - time.monotonic()) > 0:
        time.sleep(delay)


def scheduled(f, start, editions, watch):
    name = watch["name"]
    config = request(f.sock, "configurations", dict(id=name, mode="standing", recipe=name), 201)
    until(start)
    job = request(
        f.sock,
        "collections",
        dict(
            configuration_id=name,
            revision=config["revision"],
            idempotency_key=f"watch-{name}",
            run_now=True,
        ),
        202,
    )
    uri = "collections/" + job["id"]
    period = HOUR["period_seconds"]
    detected = []
    due_lag = []
    for index in range(editions):
        at = start + offset(index, period, True)
        if index:
            until(at)
            update(f.root / "bodies" / watch["path"], edition_page(index, watch)[1])
            until(start + index * period - HOUR["start_second"] - 0.25)
        done = wait_until(
            lambda: request(f.sock, uri),
            lambda value, index=index: value["run_count"] > index and "active_run" not in value,
            timeout=period,
        )
        assert done["run_count"] == index + 1
        run = request(f.sock, uri + f"/runs/{index + 1:016d}")
        assert run["state"] == "completed" and run["receipt"]["feed"]["written"] == 1, run
        detection = time.monotonic() - at
        assert 0 <= detection < period
        detected.append(detection * 1000)
        if index:
            due_lag.append((run["finished_at"] - run["scheduled_at"]) * 1000)
    f.act(job, "pause", key=f"settled-{name}")
    return dict(
        editions=editions, detection_ms=distribution(detected), due_lag_ms=distribution(due_lag)
    )
