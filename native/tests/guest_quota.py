"""Execute the ext4 quota cases inside the offline guest as the service account."""

import json
import os
import shutil
import signal
import sys
from contextlib import contextmanager
from pathlib import Path
from unittest.mock import patch

from control_artifacts import idle, launch
from control_delegation import approve, read_items, research_fixture, returned
from control_resilience import fenced, maintenance
from control_transfers import FILM, Publisher, checkpoint, film_source, receipt
from test_service_command import Fixture

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from inode_pressure import recover_delivery  # noqa: E402

PLAN = json.loads((Path(__file__).parent / "fixtures/resilience-guest-quota.json").read_bytes())
QUOTA = Path("/quota")


def ranges(binary, exhaust):
    plan = PLAN["acquisition"]
    store = QUOTA / "originals"
    published = store / FILM["sha256"]
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)),
    ):
        server.RequestHandlerClass = Publisher
        catalog, file, options, copy = film_source(f, server, base)
        with f.running(*options, replay=False, kill=True) as process:
            approve(f, file, catalog)
            with exhaust(QUOTA, PLAN) as (fill, free):
                fill.truncate(fill.tell() - plan["available_after_reservation"])
                live = launch(f, "monitor", "watch", run_now=True)
                idle(f, live)
                failed = receipt(f, live)
                assert plan["refusal"] in str(failed["refusals"]), failed["refusals"]
                saved = checkpoint(f)
                assert saved["offset"] == plan["offset_after_failure"]
                assert saved["etag"] == FILM["etag"] and saved.get("prefix")
                assert server.calls == plan["standing_ranges"][:2], server.calls
                assert not read_items(f.root / "out") and not published.exists()
                (partial,) = store.glob(".partial-*")
                written = partial.stat().st_size
                assert saved["offset"] <= written <= plan["available_after_reservation"]
                with partial.open("rb") as body:
                    assert body.read(saved["offset"]) == server.video[: saved["offset"]]
                process.kill()
                assert process.wait(timeout=10) == -signal.SIGKILL

        with f.running(*options, replay=False):
            f.act(live, "run_now", key="resume")
            idle(f, live)
            assert checkpoint(f) is None and server.calls == plan["standing_ranges"], server.calls
            (one,) = read_items(f.root / "out")
            assert [one["version"]] == plan["versions"] and one["provider_record"]["artifact"][
                "sha256"
            ] == FILM["sha256"]
            study = launch(f, "study", "private", delegation=dict(binding="notices"))
            evidence, _ = returned(f, study)
            assert evidence["usage"]["units"] == plan["research_units"]
            assert server.calls == plan["standing_ranges"] + plan["research_ranges"], server.calls
            assert len(read_items(f.root / "state/missions")) == 1
            assert list(store.iterdir()) == [published] and published.read_bytes() == server.video
            assert (
                launch(f, "study", "private", delegation=dict(binding="notices"))["run_id"]
                == study["run_id"]
            )
        server.shutdown()
        # Include the external store in a private audit layout. The research
        # journal must verify without the publisher or a return to the service.
        shutil.copytree(store, copy, dirs_exist_ok=True)
        with fenced(f) as root:
            audit = maintenance(binary, "bundle", "audit", root)
        return dict(
            free_bytes=free,
            reason=plan["refusal"],
            committed=saved["offset"],
            partial_bytes=written,
            offsets=server.calls,
            units=evidence["usage"]["units"],
            objects=audit["private_objects"],
            partials=audit["partial_files"],
            references=audit["original_references"],
            pending=audit["pending_deliveries"],
            studies=audit["checked_research_archives"],
        )


def run(binary, exhaust):
    assert os.getuid() == PLAN["uid"] and QUOTA.stat().st_uid == os.getuid()
    assert any(
        row.split()[1:3] == ["/", PLAN["filesystem"]]
        for row in Path("/proc/mounts").read_text().splitlines()
    )
    root = Path("/tmp/site")
    assert (root / "out").samefile(QUOTA / "out")
    assert root.stat().st_dev != QUOTA.stat().st_dev
    f = Fixture(binary, root)
    f.settings('[recovery]\non_restart = "continue"\nmax_attempts = 2\n')

    @contextmanager
    def limited():
        with exhaust(QUOTA, PLAN) as (_, free):
            yield free

    blocked = recover_delivery(f, limited())
    transfer = ranges(binary, exhaust)
    return dict(
        errno=PLAN["expected_error"],
        hard_limit_kib=PLAN["hard_limit_kib"],
        delivery=blocked,
        transfer=transfer,
    )
