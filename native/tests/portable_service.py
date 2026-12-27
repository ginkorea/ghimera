"""Push actual watch and bounded runs through the Unix control API."""

import json
import sys

import test_watch_command as watches
from control_fixtures import request, service, wait_until
from portable_trial import enable, objects, policy, watch_grant


def watch_and_mission(binary):
    watches.BINARY = binary
    with watches.bench() as b:
        recipe = b.watch("harbour")
        target = b.root / "receiver"
        target.mkdir(mode=0o700)
        public = watch_grant(b, recipe)
        private = dict(public, mode="mission", destination="private", id="bounded")
        private.pop("subject")
        targets = [dict(id=name, directory=str(target)) for name in ("news", "private")]
        config = enable(b, policy(b.root, "primary", targets, [public, private], max_pending=2))
        sock = b.root / "control"
        command = [
            binary,
            "api",
            "--socket",
            sock,
            "--specs",
            b.root / "specs",
            "--allow-sources",
            "outlet_fetch",
            "--publication",
            config,
            *b.options(),
            "--raw-store",
            "--native-only",
            "--parallel-standing-sources",
            "--checkpoint-standing-on-stop",
        ]
        ids = {}
        with service(command, sock):
            for mode in ("standing", "mission"):
                limits = {"max_requests": 20, "max_seconds": 90} if mode == "mission" else {}
                recipe = request(
                    sock,
                    "configurations",
                    dict(id=mode, mode=mode, recipe="harbour", **limits),
                    201,
                )
                start = {"run_now": True} if mode == "standing" else {}
                collection = request(
                    sock,
                    "collections",
                    dict(
                        configuration_id=recipe["id"],
                        revision=recipe["revision"],
                        idempotency_key=mode,
                        **start,
                    ),
                    202,
                )
                run = collection["active_run"]
                path = f"collections/{collection['id']}/runs/{run}"
                receipt = wait_until(
                    lambda path=path: request(sock, path), lambda row: "receipt" in row
                )["receipt"]
                feed = receipt["feed"]
                assert feed["written"] == 1 and not feed["delivery_pending"]
                ids[mode] = feed["batches"][0]["publication_id"]
                if mode == "standing":
                    route = f"collections/{collection['id']}"
            pressure = request(sock, "operations")["publication"]
            assert {row["delivery_id"] for row in pressure["oldest"]} == set(ids.values())
            assert pressure["pending"] == 2 and pressure["pressure"]
            resume = request(
                sock, route + "/actions", dict(action="run_now", idempotency_key="fresh"), 202
            )
            assert (
                request(sock, "operations/" + route.split("/")[1])["waiting_for"]
                == "publication_backpressure"
            )
            b.call("publish", "run", config)
            result = wait_until(
                lambda: request(sock, route + "/runs/" + resume["id"]), lambda r: "receipt" in r
            )
            assert not result["receipt"]["feed"]["written"]
            assert request(sock, "operations")["publication"]["pending"] == 0
        published = {}
        for auth in public, private:
            stream = target / "portable/v1/primary" / auth["destination"]
            b.call("publish", "verify", stream)
            (path,) = (stream / "complete").glob("*.json")
            m = json.loads(path.read_bytes())
            assert m["approval"]["id"] == auth["id"]
            assert m["delivery_id"] == ids[auth["mode"]]
            published[auth["mode"]] = [
                value for key, value in objects(stream, m).items() if "/raw/" in key
            ]
        assert len(published["standing"]) == 1 and published["standing"] == published["mission"]


if __name__ == "__main__":
    watch_and_mission(sys.argv[1])
    print("OK independent watch and mission grants with API backpressure")
