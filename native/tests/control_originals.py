"""Qualification inventory for the shared artifact reader."""

import gzip
import json
import os
import sys
import time
from unittest.mock import patch

from artifact_samples import OLD, URL, packed, samples, sha, warc
from control_artifacts import EXPECTED, configure, idle, launch, publish, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request


def indexed(f, files):
    publish(f, "alternate.cdxj", files["alternate.cdxj"])
    member = packed(warc())
    publish(
        f,
        "history.warc.gz",
        member,
        status=206,
        **{"content-range": f"bytes 0-{len(member) - 1}/{len(files['history.warc.gz'])}"},
    )
    return site("alternate.cdxj", "cdxj", target=URL, members=["history.warc.gz"])


def sequential(f, files):
    name = "history.warc.gz"
    (f.root / name).write_bytes(files[name])
    return site(name, "warc", target=URL, local_sha256={name: sha(files[name])})


def export(f, files):
    names = ["ports.csv", "ports.jsonl.gz"]
    for name in ["release.json", *names]:
        publish(f, name, files[name])
    return site("release.json", "export", members=names)


def spreadsheet(f, files):
    publish(f, "sheet.xlsx", files["sheet.xlsx"])
    return site("sheet.xlsx", "xlsx", sheets=["Ports"])


def presentation(f, files):
    publish(f, "talk.pptx", files["talk.pptx"])
    return site("talk.pptx", "pptx")


def table(f, files):
    publish(f, "table.html", files["table.html"], "text/html")
    return site("table.html", "html_table")


def playlist(f, files):
    for name in ["movie.m3u8", *EXPECTED["segments"]]:
        publish(f, name, files[name])
    return site("movie.m3u8", "hls", members=EXPECTED["segments"])


def ranged_playlist(files):
    init, first, last = (len(files[name]) for name in EXPECTED["segments"])
    return (
        "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:1\n"
        f'#EXT-X-MAP:URI="video.mp4",BYTERANGE="{init}@0"\n'
        f"#EXTINF:1.0,\n#EXT-X-BYTERANGE:{first}@{init}\nvideo.mp4\n"
        f"#EXTINF:1.0,\n#EXT-X-BYTERANGE:{last}\nvideo.mp4\n#EXT-X-ENDLIST\n"
    ).encode()


def segments(f, files):
    names = {"ranged.m3u8": ranged_playlist(files), "video.mp4": files["video.mp4"]}
    for name, data in names.items():
        (f.root / name).write_bytes(data)
    return site(
        "ranged.m3u8",
        "hls",
        members=["video.mp4"],
        local_sha256={n: sha(b) for n, b in names.items()},
    )


POSTER = bytes.fromhex("47494638396101000100800000000000ffffff2c00000000010001000002024401003b")


def media(f, files):
    names = ["audio.wav", "video.mp4", "ko.vtt", "en.srt", "transcript.txt"]
    for name in names:
        publish(f, name, files[name])
    publish(f, "poster.gif", POSTER, "image/gif")
    descriptor = dict(
        id="station",
        title="Port",
        renditions=[
            dict(id="broadcast", format="video", path="video.mp4"),
            dict(id="radio", format="audio", path="audio.wav"),
        ],
        tracks=[
            dict(id="ko", path="ko.vtt", format="vtt", language="ko", role="caption"),
            dict(id="en", path="en.srt", format="srt", language="en", role="caption"),
            dict(
                id="text",
                path="transcript.txt",
                format="transcript",
                language="en",
                role="transcript",
            ),
        ],
    )
    publish(f, "media.json", json.dumps(descriptor).encode(), "application/json")
    return site("media.json", "media", members=[*names, "poster.gif"])


def check(case, rows):
    by_id = {(r["item_id"], r["version"]) for r in rows}
    assert len(rows) == len(by_id)
    info = [r["provider_record"]["artifact"] for r in rows]
    assert all(
        a["locator"] == r["title"] and a["source_sha256"] == r["watch"]["body_sha256"]
        for a, r in zip(info, rows, strict=True)
    )
    if case in (sequential, indexed):
        times = [EXPECTED["historical"]["capture"]]
        if case is sequential:
            times.append(EXPECTED["historical"]["repeat"])
            earlier, later = sorted(info, key=lambda r: r["captured_at"])
            assert later["refers_to"] == earlier["record_id"] and earlier["input"] == "local"
        assert sorted(a["captured_at"] for a in info) == times
        assert {r["text"] for r in rows} == {OLD}
        assert all(a["payload_sha256"] == EXPECTED["historical"]["payload_sha256"] for a in info)
    if case in (table, spreadsheet, presentation):
        values = {r["title"]: r["text"] for r in rows}
        if case is spreadsheet:
            assert values == EXPECTED["cells"], values
            by_key = {a["locator"]: a for a in info}
            assert by_key["Ports!B2"]["formula"] == EXPECTED["formula"]
            assert by_key["Ports!B2"]["cached"] == "6"
            assert by_key["Ports!D2"]["value_state"] == "blank"
            assert by_key["Ports!A1"]["merged"] == EXPECTED["merged"]
        elif case is presentation:
            assert values == {"1/8": EXPECTED["slide"]["1/8"][0]}
        else:
            assert values == EXPECTED["table"], values
            assert any(a["header"] and a["rowspan"] == 2 for a in info)
    if case in (playlist, segments):
        assert len(rows) == 4
        (manifest,) = [a for a in info if a.get("complete")]
        if case is playlist:
            assert manifest["source_sha256"] == EXPECTED["sha256"]["movie.m3u8"]
        else:
            files = samples()
            assert manifest["source_sha256"] == sha(ranged_playlist(files))
            offset = 0
            for name in EXPECTED["segments"]:
                (entry,) = [a for a in info if a["source_sha256"] == EXPECTED["sha256"][name]]
                assert entry["offset"] == offset and entry["length"] == len(files[name])
                offset += entry["length"]
            assert offset == len(files["video.mp4"])
        assert manifest["parts"] == [EXPECTED["sha256"][name] for name in EXPECTED["segments"]]
        assert sorted(a["sequence"] for a in info if "sequence" in a) == [0, 1]
    if case is media:
        assert len(rows) == 6, info
        for name in ("audio.wav", "video.mp4", "ko.vtt", "en.srt", "transcript.txt"):
            (index,) = [
                i for i, a in enumerate(info) if a["source_sha256"] == EXPECTED["sha256"][name]
            ]
            if name in EXPECTED["tracks"]:
                a = info[index]
                assert [a.get("start_ms"), a.get("end_ms"), rows[index]["text"]] == EXPECTED[
                    "tracks"
                ][name]
                assert a["language"] == ("ko" if name == "ko.vtt" else "en")
    if case is export:
        assert len(info) == 4
        assert sorted(a["key"] for a in info if "key" in a) == EXPECTED["bulk"]["rows"]
        assert all(a["release"] == "R1" for a in info)
        assert {a["source_sha256"] for a in info} == {
            EXPECTED["sha256"][name] for name in ["release.json", "ports.csv", "ports.jsonl.gz"]
        }
        assert any('"West\\nbay"' in r["text"] for r in rows)
    return sorted((r["title"], r["text"], r["watch"]["body_sha256"]) for r in rows)


def recheck(f, expected):
    def snapshot(rows):
        return sorted((r["title"], r["text"], r["watch"]["body_sha256"]) for r in rows)

    key = sha(json.dumps(snapshot(expected)).encode())
    job = launch(f, "collect", key)
    assert launch(f, "collect", key)["id"] == job["id"]
    study = launch(f, "study", key, delegation=dict(binding="notices"))
    assert launch(f, "study", key, delegation=dict(binding="notices"))["run_id"] == study["run_id"]
    f.reach(job, "completed")
    assert snapshot(expected) == snapshot(read_items(f.root / "state/missions" / job["id"]))
    result, _ = returned(f, study)
    assert result["status"] == "exhausted" and all(r["present"] for r in result["relationships"])
    assert snapshot(expected) == snapshot(r["item"] for r in result["records"])


def exercise(binary, case):
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_ARTIFACT_ROOT=str(f.root)),
    ):
        source = case(f, samples())
        catalog, file, options = configure(f, server, base, source)
        file.write_text(json.dumps(catalog))
        with f.running(*options):
            approve(f, file, catalog)
            start = time.perf_counter()
            watch = launch(f, "monitor", "watch", run_now=True)
            job = launch(f, "collect", "bounded")
            study = launch(f, "study", "archive", delegation=dict(binding="notices"))
            f.reach(job, "completed")
            idle(f, watch)
            rows = read_items(f.root / "out")
            if not rows:
                raise AssertionError(request(f.sock, "collections/" + watch["id"] + "/runs"))
            for delivered in rows:
                key = delivered["provider_record"]["raw"]["key"]
                original = gzip.decompress((f.root / "out" / key).read_bytes())
                assert sha(original) == delivered["watch"]["body_sha256"]
            expected = check(case, rows)
            assert expected == check(case, read_items(f.root / "state/missions" / job["id"]))
            elapsed = time.perf_counter() - start
            evidence, _ = returned(f, study)
            assert evidence["status"] == "exhausted", evidence["omissions"]
            assert expected == check(case, [r["item"] for r in evidence["records"]])
            edges = {sequential: 1, export: 3, playlist: 3, segments: 3, media: 5}
            assert len(evidence["relationships"]) == edges.get(case, 0)
            assert all(edge["present"] for edge in evidence["relationships"])
            assert len(evidence["originals"]) == len({r[-1] for r in expected})
            if case is spreadsheet:
                narrow = launch(
                    f, "study", "one-cell", delegation=dict(binding="notices", max_records=1)
                )
                partial, _ = returned(f, narrow)
                assert partial["status"] == "partial" and "record_limit" in partial["omissions"]
                assert len(partial["records"]) == 1 and partial["usage"]["requests"] == 1
                assert len(partial["originals"]) == 1
            if case in (presentation, media):
                original, new = (
                    ("talk.pptx", "updated.pptx")
                    if case is presentation
                    else ("en.srt", "corrected.srt")
                )
                (f.root / "bodies" / original).write_bytes(samples()[new])
                f.act(watch, "run_now", key="edited")
                idle(f, watch)
                updates = read_items(f.root / "out")
                assert len(updates) == len(rows) + 1
                (edit,) = [r for r in updates if r["version"] == 2]
                assert edit["watch"]["body_sha256"] == EXPECTED["sha256"][new]
                assert edit["text"] == (
                    EXPECTED["slide"]["1/8"][1]
                    if case is presentation
                    else EXPECTED["tracks"][new][2]
                )
                latest = [r for r in rows if r["title"] != edit["title"]] + [edit]
                recheck(f, latest)
                if case is media:
                    descriptor = f.root / "bodies/media.json"
                    record = json.loads(descriptor.read_bytes())
                    record["renditions"].append(
                        dict(id="cover", format="thumbnail", path="poster.gif", sha256=sha(POSTER))
                    )
                    descriptor.write_text(json.dumps(record))
                    f.act(watch, "run_now", key="cover")
                    idle(f, watch)
                    after = read_items(f.root / "out")
                    assert len(after) == len(updates) + 2
                    added = [
                        r
                        for r in after
                        if r["title"] == "station/cover"
                        or (r["title"] == "station" and r["version"] == 2)
                    ]
                    assert {r["watch"]["body_sha256"] for r in added} == {
                        sha(POSTER),
                        sha(descriptor.read_bytes()),
                    }
                    recheck(f, [r for r in latest if r["title"] != "station"] + added)
            if case is export:
                path = f.root / "bodies/release.json"
                release = json.loads(path.read_bytes())
                release["release"] = "R2"
                release["parts"].reverse()
                part = f.root / "bodies/ports.csv"
                part.write_bytes(part.read_bytes().replace(b"East", b"New east"))
                release["parts"][1]["sha256"] = sha(part.read_bytes())
                path.write_text(json.dumps(release))
                f.act(watch, "run_now", key="release")
                idle(f, watch)
                revisions = read_items(f.root / "out")
                latest = [
                    r for r in revisions if r["provider_record"]["artifact"]["release"] == "R2"
                ]
                assert (
                    len(revisions) == 8
                    and len(latest) == 4
                    and any("New east" in r["text"] for r in latest)
                )
                recheck(f, latest)
            print(
                case.__name__,
                len(rows),
                len(evidence["originals"]),
                round(elapsed, 4),
                evidence["usage"],
                flush=True,
            )


if __name__ == "__main__":
    for test in (
        indexed,
        sequential,
        export,
        spreadsheet,
        presentation,
        table,
        playlist,
        segments,
        media,
    ):
        if len(sys.argv) == 2 or test.__name__ in sys.argv[2:]:
            exercise(sys.argv[1], test)
