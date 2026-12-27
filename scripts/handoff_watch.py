"""Exercise the scheduler on independent publishers sharing one overloaded collector."""

import time

from handoff_receiver import HOUR, PLAN

from control_fixtures import request, wait_until  # isort: skip
from sustained_report import distribution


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
