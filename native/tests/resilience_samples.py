"""Deterministic sources and independent location oracles for the scale qualification."""

import json
from datetime import datetime, timedelta
from pathlib import Path

from artifact_samples import packed, samples, sha, warc

EXPECTED = json.loads((Path(__file__).parent / "fixtures/resilience-scale.json").read_text())


def identity(n):
    return f"<urn:uuid:00000000-0000-4000-8000-{n:012d}>"


def history(kind, forward=False):
    spec = EXPECTED["history"]
    url = spec["target"]
    first = datetime.fromisoformat(spec["first"])
    members, expected = {}, {}
    index = []
    for ordinal in range(spec["records"]):
        n = ordinal + spec["first_id"]
        previous = n - 1 if n % spec["revisit_every"] == 0 else 0
        text = f"Port bulletin {previous or n}"
        date = first + timedelta(seconds=ordinal * spec["interval_seconds"])
        raw = warc(n, text, revisit=previous, url=url).replace(
            f"2020-01-02T03:04:{4 + n:02d}Z".encode(), date.strftime("%Y-%m-%dT%H:%M:%SZ").encode()
        )
        body = packed(raw)
        path = "revisits.gz" if previous and kind != "warc" else "archive.gz"
        offset = len(members.get(path, b""))
        members[path] = members.get(path, b"") + body
        proof = {
            "target": url,
            "record_id": identity(n),
            "payload_sha256": sha(text.encode()),
            "record_sha256": sha(raw),
            "captured_at": date.strftime("%Y-%m-%dT%H:%M:%SZ"),
        }
        if previous:
            proof["refers_to"] = identity(previous)
        expected[identity(n)] = proof
        if kind == "warc":
            proof.update(member=offset, record_offset=0)
            continue
        entry = dict(
            url=url,
            filename=path,
            digest="sha256:" + proof["payload_sha256"],
            offset=offset,
            length=len(body),
        )
        prefix = "org,example)/port " + date.strftime("%Y%m%d%H%M%S")
        if kind == "cdx":
            line = f"{prefix} {url} {entry['digest']} {len(body)} {offset} {path}"
        else:
            line = f"{prefix} " + json.dumps(entry, separators=(",", ":"))
        index.append((bool(previous), line))
        proof.update(index_entry=line, offset=offset, length=len(body), source_sha256=sha(body))

    if kind == "warc":
        for row in expected.values():
            row["source_sha256"] = sha(members["archive.gz"])
        name = "archive.gz"
    else:
        name = "index." + kind
        lines = [" CDX N b a k S V g"] if kind == "cdx" else []
        lines.extend(line for _, line in sorted(index, key=lambda row: row[0], reverse=forward))
        lines.extend(lines[-spec["repeated_index_lines"] :])
        members[name] = ("\n".join(lines) + "\n").encode()
        for row in expected.values():
            row["index_sha256"] = sha(members[name])
    for row in expected.values():
        if "refers_to" in row:
            row["ref_source_sha256"] = expected[row["refers_to"]]["source_sha256"]
    assert len({row["payload_sha256"] for row in expected.values()}) == spec["unique_payloads"]
    assert sum("refers_to" in row for row in expected.values()) == spec["relationships"]
    return name, members, expected


def release(version, reverse=False):
    spec = EXPECTED["releases"]
    parts, files, expected = [], {}, {}
    for part in range(spec["partitions"]):
        path = f"ports-{part}.jsonl.gz"
        rows = []
        for row in range(spec["per_partition"]):
            key = str(part * spec["per_partition"] + row)
            rows.append(json.dumps(dict(id=key, label=f"Port {key} {version}")) + "\n")
            expected[f"{path}#{row + 1}"] = dict(
                release=version, key=key, row=row + 1, part=path, encoding="jsonl"
            )
        files[path] = packed("".join(rows).encode())
        parts.append(dict(path=path, format="jsonl", sha256=sha(files[path])))
    if reverse:
        parts.reverse()
    name = "manifest.json"
    files[name] = json.dumps(dict(release=version, parts=parts)).encode()
    manifest = sha(files[name])
    for row in expected.values():
        row.update(manifest_sha256=manifest, source_sha256=sha(files[row["part"]]))
    expected["manifest"] = dict(release=version, parts=len(parts), source_sha256=manifest)
    assert len(expected) == spec["rows_each"] + 1
    return name, files, expected


def playlist():
    spec, originals = EXPECTED["playlist"], samples()
    init, a, b = (originals[key] for key in ("init.mp4", "part0.m4s", "part1.m4s"))
    pad = spec["padding_bytes"]
    video = init + a + b + pad.to_bytes(4, "big") + b"free" + bytes(pad - 8)
    lines = [
        "#EXTM3U",
        "#EXT-X-VERSION:7",
        "#EXT-X-TARGETDURATION:1",
        f'#EXT-X-MAP:URI="film.mp4",BYTERANGE="{len(init)}@0"',
    ]
    parts = [sha(init)]
    expected = {
        "playlist/part-0": dict(
            initialization=True, offset=0, length=len(init), source_sha256=sha(init)
        )
    }
    for n in range(spec["parts"]):
        offset, data = (len(init) + len(a), b) if n % 2 else (len(init), a)
        if n and n % 2 == 0:
            lines.append("#EXT-X-DISCONTINUITY")
        lines.extend(("#EXTINF:1.0,", f"#EXT-X-BYTERANGE:{len(data)}@{offset}", "film.mp4"))
        parts.append(sha(data))
        expected[f"playlist/part-{n + 1}"] = dict(
            sequence=spec["sequence_start"] + n,
            initialization=False,
            offset=offset,
            length=len(data),
            source_sha256=sha(data),
            duration="1.0",
        )
    name = "movie.m3u8"
    files = {name: ("\n".join(lines) + "\n#EXT-X-ENDLIST\n").encode(), "film.mp4": video}
    assert len(parts) == spec["relationships"] and len(set(parts)) == spec["unique_parts"]
    for row in expected.values():
        row.update(playlist_sha256=sha(files[name]), path="film.mp4")
    expected["playlist"] = dict(complete=True, parts=parts, source_sha256=sha(files[name]))
    return name, files, expected


def caption(edition):
    spec = EXPECTED["captions"]
    body = f"WEBVTT\n\n1\n00:00:01.000 --> 00:00:02.500\nEdition {edition}\n\n".encode()
    proof = {k: spec[k] for k in ("cue", "start_ms", "end_ms", "language")}
    proof["source_sha256"] = sha(body)
    return "ports.vtt", {"ports.vtt": body}, {"vtt#cue-1": proof}
