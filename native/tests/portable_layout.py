"""Verify in-place reader renames on a copy of actual predecessor state."""

import argparse
import shutil
import sqlite3
import subprocess
from contextlib import closing

import test_watch_command as watches
from control_resilience import maintenance, rollback_readers
from portable_upgrade import cut

TABLES = (
    ("native_naver_leads", "native_post_leads", (71, "scope", "key", '{"page":2}', 3)),
    ("native_naver_blogs", "native_post_owners", ("scope", "owner", 7.75, 55, 0, 1)),
    ("native_naver_threads", "native_post_threads", ("scope", "article", 6.25, '{"start":4}')),
    ("native_youtube_visits", "native_video_visits", ("scope", "video", 9.5, '{"offset":10}')),
    ("native_youtube_videos", "native_channel_videos", ("scope", "video", "signature", -1, 1)),
)


def verify(state, *, current):
    with closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
        assert db.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
        names = dict(db.execute("SELECT name,type FROM sqlite_schema"))
        for prior, name, expected in TABLES:
            assert names[prior] == ("view" if current else "table")
            assert names.get(name) == ("table" if current else None)
            for table in (prior, name) if current else (prior,):
                assert db.execute(f"SELECT * FROM {table}").fetchall() == [expected]
        return list(
            db.execute(
                "SELECT name,rootpage FROM sqlite_schema WHERE type='index' "
                "AND sql IS NOT NULL ORDER BY name"
            )
        )


def refuse(*args):
    result = subprocess.run(args, capture_output=True, timeout=15)
    assert result.returncode > 0, result.stdout[:256]


def exercise(binary, previous, fault, side):
    with watches.bench() as b:
        watches.BINARY = previous
        recipe = b.watch("retained")
        (first,) = b.call("run", *b.options("original"), recipe)
        assert first["feed"]["written"] == 1
        original = b.root / "original"
        with closing(sqlite3.connect(original / "watch-state.sqlite3")) as db, db:
            for prior, _, values in TABLES:
                marks = ",".join("?" for _ in values)
                db.execute(f"INSERT INTO {prior} VALUES ({marks})", values)
        old_indexes = verify(original, current=False)
        state = b.root / "state"
        shutil.copytree(original, state)
        run = ["run", *b.options(), recipe]
        cut(fault, side + "-reader-layout", *run)
        verify(state, current=side == "after")

        watches.BINARY = binary
        (unchanged,) = b.call(*run)
        assert unchanged["feed"]["written"] == 0
        indexes = dict(verify(state, current=True))
        assert all(indexes[key] == page for key, page in old_indexes)
        refuse(previous, *run)
        verify(state, current=True)
        args = ["reader-rollback", state]
        token = maintenance(binary, *args)["review_digest"]
        with closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
            db.execute("INSERT INTO native_control VALUES ('unrelated','scope','{}')")
        refuse(binary, "maintenance", *args, token, "--apply")
        verify(state, current=True)
        plan = maintenance(binary, *args)
        cut(fault, side + "-reader-layout", "maintenance", *args, plan["review_digest"], "--apply")
        verify(state, current=side == "before")
        rollback_readers(binary, state)
        verify(state, current=False)
        watches.BINARY = previous
        (unchanged,) = b.call(*run)
        assert unchanged["feed"]["written"] == 0 and len(b.delivered()) == 1
        verify(state, current=False)
        assert verify(original, current=False) == old_indexes

        # Conflicting queues cannot be merged by overwriting either one.
        with closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
            db.execute("CREATE TABLE native_post_leads AS SELECT * FROM native_naver_leads")
        refuse(binary, *run)
        with closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            for name in TABLES[0][:2]:
                assert db.execute(f"SELECT * FROM {name}").fetchall() == [TABLES[0][2]]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "previous", "fault"):
        parser.add_argument(name)
    options = parser.parse_args()
    for edge in ("before", "after"):
        exercise(options.binary, options.previous, options.fault, edge)
        print("verified", edge, "reader migration and rollback")
