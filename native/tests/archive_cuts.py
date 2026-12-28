"""Kill the native archive writer, retirement and offline restore around durable changes."""

import argparse
import json
from pathlib import Path

from archive_retirement import audit, producer, retired
from archive_trial import apply
from portable_upgrade import cut, watches

SEAL = ("archive-seal", "archive-member", "archive-manifest", "archive-readback", "archive-ack")
RETIRE = (
    "retirement-intent",
    "retirement-unlink",
    "retirement-original",
    "retirement-sync",
    "retirement-settle",
)


def interrupt(fault, side, event):
    with producer() as (b, _, _, args, stream, delivery, paths):
        config = args[2]
        pack = ("publish", "archive", config, "news", 0)
        (preview,) = b.call(*pack)
        if event in SEAL:
            cut(fault, side + event, *map(str, pack), "--apply", preview["review_sha256"])
            assert all(p.exists() for p in paths)
            if b.call(*pack)[0]["rows"]:
                apply(b, config)
        else:
            apply(b, config)
        (receipt,) = b.call("publish", "archive-receipts", config, "news", 0)
        (batch,) = receipt["batches"]
        assert batch["archive_sha256"] == preview["archive_sha256"] and batch["confirmed_at"] > 0
        assert len(list((stream / "archive/v1/tables").iterdir())) == 1
        assert len(list((stream / "archive/v1/complete").iterdir())) == 1
        assert audit(b)["archive"]["deliveries"] == 1
        if event in RETIRE:
            (plan,) = b.call(*args)
            cut(fault, side + event, *map(str, args), "--apply", plan["review_sha256"])
            audit(b)
        (plan,) = b.call(*args)
        if plan["eligible"]:
            b.call(*map(str, args), "--apply", plan["review_sha256"])
        if event == "archive-restore":
            target = b.root / "restore/a/news"
            target.parent.mkdir(mode=0o700, parents=True)
            command = (
                "publish",
                "archive-verify",
                stream,
                preview["archive_sha256"],
                "--restore",
                target,
            )
            cut(fault, side + event, *command)
            assert b.call(*command)[0]["records"] == 1
            assert b.call("publish", "verify", target)[0]["originals"] == 1
        retired(b, args, stream, paths, delivery, preview)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("fault", type=Path)
    opts = parser.parse_args()
    watches.BINARY = opts.binary.resolve()
    for event in (*SEAL, *RETIRE, "archive-restore"):
        for side in ("before-", "after-"):
            interrupt(opts.fault.resolve(), side, event)
        print(json.dumps(dict(recovered=event, terminations=2)), flush=True)
