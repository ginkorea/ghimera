"""Compare larger synthetic archive, partition and media inventories through the native service."""

# ruff: noqa: E402
import argparse
import gzip
import json
import os
import time
import tomllib
from base64 import urlsafe_b64decode
from pathlib import Path
from unittest.mock import patch

from benchmark_service import usage, write_calls

from artifact_samples import sha  # isort: skip
from control_artifacts import configure, idle, launch, publish, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request
from relocated_history import relocate_history
from resilience_samples import EXPECTED, caption, history, playlist, release
from test_service_command import toml


def inputs(kind, forward):
    if kind in EXPECTED["history"]["formats"]:
        return history(kind, forward)
    if kind == "export":
        return release(EXPECTED["releases"]["releases"][0])
    if kind == "hls":
        return playlist()
    if kind == "vtt":
        return caption(1)
    raise ValueError(kind)


def source(f, kind, name, files):
    opts = dict(members=sorted(set(files) - {name}), max_objects=4096)
    if kind in EXPECTED["history"]["formats"]:
        opts.update(target=EXPECTED["history"]["target"])
    if kind == "vtt":
        opts.update(language=EXPECTED["captions"]["language"])
    if kind in ("export", "vtt"):
        for path, data in files.items():
            publish(f, path, data)
    else:
        opts.update(local_sha256={path: sha(data) for path, data in files.items()})
        for path, data in files.items():
            (f.root / path).write_bytes(data)
    result = site(name, kind, **opts)
    result.update(max_pages_per_run=200, max_items_per_run=4096)
    return result


def verify(rows, expected, folder=None, version=1):
    assert len(rows) == len(expected), (len(rows), len(expected))
    assert len({row["item_id"] for row in rows}) == len(rows)
    seen, originals = set(), {}
    for row in rows:
        fields = row["provider_record"]["artifact"]
        title = fields["locator"]
        assert row["title"] == title and title not in seen and row["version"] == version
        seen.add(title)
        for key, wanted in expected[title].items():
            assert fields[key] == wanted, (title, key, fields[key], wanted)
        assert fields["source_sha256"] == row["watch"]["body_sha256"]
        if "payload_sha256" in fields:
            assert sha(row["text"].encode()) == fields["payload_sha256"]
        if "manifest_sha256" in fields:
            key = fields["key"]
            assert json.loads(row["text"]) == dict(id=key, label=f"Port {key} {fields['release']}")
        if "cue" in fields:
            assert (
                sha(caption(int(row["text"].removeprefix("Edition ")))[1]["ports.vtt"])
                == fields["source_sha256"]
            )
        if folder:
            key = row["provider_record"]["raw"]["key"]
            if key not in originals:
                originals[key] = sha(gzip.decompress((folder / key).read_bytes()))
            assert originals[key] == fields["source_sha256"]
    assert seen == set(expected)
    return len(originals)


def receipt(f, job):
    route = f"collections/{job['id']}/runs"
    items = request(f.sock, route)["items"]
    return request(f.sock, route + "/" + max(row["id"] for row in items))["receipt"]


def one(f, process, mode, expected, previous=False):
    start_cpu, _, _ = usage(process.pid)
    calls, written = write_calls(process.pid)
    start = time.monotonic()
    watch = mode == "monitor"
    job = launch(f, mode, mode, **({"run_now": True} if watch else {}))
    if watch:
        idle(f, job)
    else:
        f.reach(job, "completed")
    elapsed = time.monotonic() - start
    cpu, peak, _ = usage(process.pid)
    after_calls, after_bytes = write_calls(process.pid)
    result = receipt(f, job)
    folder = f.root / ("out" if watch else "state/missions/" + job["id"])
    rows = read_items(folder)
    if len(rows) != len(expected):
        raise AssertionError((mode, len(rows), result.get("refusals"), result.get("native")))
    originals = verify(rows, expected, folder)
    assert result["feed"]["written"] == len(expected)
    (counts,) = result["sites"].values()
    if not previous and any("index_entry" in proof for proof in expected.values()):
        assert counts["archive_duplicate_range"] == EXPECTED["history"]["repeated_index_lines"]
        assert counts["artifact_objects"] == EXPECTED["history"]["expected_index_reads"]
    if not previous and "playlist" in expected:
        assert counts["artifact_local_range_reuse"] == EXPECTED["playlist"]["expected_cache_hits"]
    return job, dict(
        mode=mode,
        originals=originals,
        rows=len(rows),
        seconds=elapsed,
        cpu=cpu - start_cpu,
        peak_kib=peak,
        write_chars=after_bytes - written,
        writes=after_calls - calls,
        objects=counts.get("artifact_objects"),
        bytes=counts.get("artifact_bytes"),
        reuse=counts.get("artifact_local_range_reuse", 0),
    )


def next_edition(f, kind, edition, expected, summary, with_research):
    job = launch(f, "collect", "edition-" + edition)
    f.reach(job, "completed")
    folder = f.root / "state/missions" / job["id"]
    rows = read_items(folder)
    verify(rows, expected, folder)
    assert receipt(f, job)["feed"]["written"] == len(expected)
    if with_research:
        research(f, kind, summary, expected, edition)


def changes(f, kind, watch, expected, summary, with_research):
    if kind == "export":
        name, changed, _ = release("winter", reverse=True)
        (f.root / "bodies" / name).write_bytes(changed[name])
        f.act(watch, "run_now", key="replace")
        idle(f, watch)
        assert "export_release_changed" in str(receipt(f, watch)["refusals"])
        verify(read_items(f.root / "out"), expected, f.root / "out")
        _, revised, second = release("spring", reverse=True)
        for path, data in revised.items():
            (f.root / "bodies" / path).write_bytes(data)
        f.act(watch, "run_now", key="next-release")
        idle(f, watch)
        rows = read_items(f.root / "out")
        assert len(rows) == len(expected) + len(second)
        for edition, proof in (("winter", expected), ("spring", second)):
            group = [r for r in rows if r["provider_record"]["artifact"]["release"] == edition]
            verify(group, proof, f.root / "out")
        next_edition(f, kind, "spring", second, summary, with_research)
        return len(second)
    if kind == "vtt":
        editions = EXPECTED["captions"]["editions"]
        for edition in range(2, editions + 1):
            name, changed, _ = caption(edition)
            (f.root / "bodies" / name).write_bytes(changed[name])
            f.act(watch, "run_now", key=f"edit-{edition}")
            idle(f, watch)
            next_edition(f, kind, str(edition), caption(edition)[2], summary, with_research)
        rows = read_items(f.root / "out")
        assert len(rows) == editions and len({r["item_id"] for r in rows}) == 1
        for edition, row in enumerate(sorted(rows, key=lambda r: r["version"]), 1):
            verify([row], caption(edition)[2], f.root / "out", edition)
            assert row["text"] == f"Edition {edition}"
        return editions - 1
    return 0


def partition_bindings(catalog, files, release_name):
    # Reserve exact suffixes not returned by the 256-record manifest request.
    spec = EXPECTED["releases"]
    skipped = 255
    for i, part in enumerate(json.loads(files["manifest.json"])["parts"]):
        start = 1 + min(skipped, spec["per_partition"])
        skipped -= start - 1
        if start > spec["per_partition"]:
            continue
        key = f"{release_name}-{i}"
        definition = site(
            part["path"],
            "jsonl",
            first_line=start,
            last_line=spec["per_partition"],
            source_sha256=part["sha256"],
        )
        definition["max_items_per_run"] = spec["per_partition"]
        catalog["sites"][key] = definition
        catalog["profiles"][key] = dict(catalog["profiles"]["collect"], sites=[key])
        catalog["delegations"][key] = dict(catalog["delegations"]["notices"], template=key)


def check_edges(evidence):
    planned = set()
    for record in evidence["records"]:
        artifact = record["item"]["provider_record"]["artifact"]
        for key in ("refers_to", "manifest_sha256", "playlist_sha256"):
            if key in artifact:
                planned.add((record["record_sha256"], key, sha(artifact[key].encode())))
    edges = evidence["relationships"]
    assert len(edges) == len(planned)
    assert all(row["present"] for row in edges)
    assert {(r["from"], r["relation"], r["target_sha256"]) for r in edges} == planned


def retire(f, job):
    assert request(f.sock, "operations/research/retire", dict(run_id=job["run_id"], apply=True))[
        "applied"
    ]


def complete_export(f, partial, expected, name):
    """Verify the join between the supplied manifest and independently sealed JSONL windows."""
    seen = {r["item"]["title"] for r in partial["records"]}
    covered = len(seen) - 1
    assert "manifest" in seen and covered == 255
    digest = expected["manifest"]["source_sha256"]
    manifest = json.loads(urlsafe_b64decode(partial["originals"][digest]))
    assert manifest["release"] == name
    proofs = {partial["sha256"]}
    totals = {key: partial["usage"][key] for key in ("bytes", "units", "requests")}
    for i, part in enumerate(manifest["parts"]):
        path = part["path"]
        missing = {
            title: proof
            for title, proof in expected.items()
            if title not in seen and proof["part"] == path
        }
        if not missing:
            continue
        binding = f"{name}-{i}"
        job = launch(f, "study", f"window-{binding}", delegation=dict(binding=binding))
        window, _ = returned(f, job)
        assert window["status"] == "exhausted", window["omissions"]
        assert window["sha256"] not in proofs
        proofs.add(window["sha256"])
        for key in totals:
            totals[key] += window["usage"][key]
        assert set(window["originals"]) == {part["sha256"]}
        body = urlsafe_b64decode(window["originals"][part["sha256"]])
        assert sha(body) == part["sha256"]
        rows = gzip.decompress(body).splitlines()
        assert len(window["records"]) == len(missing)
        for record in window["records"]:
            item = record["item"]
            info = item["provider_record"]["artifact"]
            title = f"{path}#{info['row']}"
            assert title not in seen
            proof = missing[title]
            assert proof["release"] == name and proof["manifest_sha256"] == digest
            assert info["key"] == proof["key"] and info["encoding"] == part["format"]
            assert info["source_sha256"] == proof["source_sha256"] == part["sha256"]
            assert item["title"] == f"file#{info['row']}" and item["version"] == 1
            assert json.loads(item["text"]) == json.loads(rows[info["row"] - 1])
            seen.add(title)
        retire(f, job)
    assert seen == set(expected)
    assert len(proofs) == EXPECTED["releases"]["partitions"]
    assert totals["units"] == totals["requests"] == 18
    return dict(
        edition=name,
        studies=len(proofs),
        usage=totals,
        rows=len(seen),
        manifest_sha256=digest,
        direct_edges=covered,
        verified_partition_joins=len(seen) - 1 - covered,
    )


def research(f, kind, summary, expected, edition):
    delegation = dict(binding="notices")
    if kind == "hls":
        # A local object needs a byte share large enough to verify the complete pin.
        limited = launch(f, "study", "small-per-request-share", delegation=delegation)
        short, _ = returned(f, limited)
        assert short["status"] == "partial" and not short["records"]
        assert "artifact_local_refused" in str(
            receipt(f, dict(id=limited["collection_id"]))["refusals"]
        )
        assert short["usage"]["units"] == 0
        retire(f, limited)
        delegation.update(max_requests=12)
    study = launch(f, "study", "research-" + edition, delegation=delegation)
    evidence, _ = returned(f, study)
    records = [r["item"] for r in evidence["records"]]
    if kind == "export":
        assert len(records) == 256 and "record_limit" in evidence["omissions"]
        verify(records, {r["title"]: expected[r["title"]] for r in records})
    else:
        assert evidence["status"] == "exhausted", evidence["omissions"]
        verify(records, expected)
    assert (
        evidence["usage"]["requests"]
        == evidence["usage"]["units"]
        == {"vtt": 1, "export": 3}.get(kind, 0)
    )
    check_edges(evidence)
    retire(f, study)
    result = dict(
        summary,
        mode="research",
        edition=edition,
        rows=len(records),
        omissions=evidence["omissions"],
        edges=len(evidence["relationships"]),
        usage=evidence["usage"],
    )
    if kind == "export":
        result["exhaustive"] = complete_export(f, evidence, expected, edition)
    print(json.dumps(result), flush=True)


def check_previous_index(f, kind):
    """Measure the Milestone 11 refusal using the very same approved forward index."""
    for mode in ("monitor", "collect", "research"):
        if mode == "research":
            study = launch(f, "study", "review", delegation=dict(binding="notices"))
            evidence, _ = returned(f, study)
            assert evidence["status"] == "partial"
            assert "archive_unresolved_revisit" in evidence["omissions"]
            assert not evidence["records"] and not evidence["usage"]["units"]
            job = {"id": study["collection_id"]}
        else:
            job = launch(f, mode, mode, **({"run_now": True} if mode == "monitor" else {}))
            idle(f, job)
        result = receipt(f, job)
        reasons = [r["reason"] for r in result["refusals"]]
        assert reasons == ["archive_unresolved_revisit"]
        assert result["feed"]["written"] == 0
        print(
            json.dumps(dict(previous_index=kind, mode=mode, refusal=reasons[0], rows=0)), flush=True
        )
    assert not read_items(f.root / "out") and not read_items(f.root / "state/missions")


def trial(
    binary,
    kind,
    previous,
    forward,
    with_research,
    *,
    index_control=False,
    relocate=False,
    tracer=None,
    export=None,
):
    name, files, expected = inputs(kind, forward)
    with (
        research_fixture(binary) as (f, server, base),
        patch.dict(os.environ, GHIMERA_ARTIFACT_ROOT=str(f.root)),
    ):
        catalog, file, options = configure(f, server, base, source(f, kind, name, files))
        plans = catalog["profiles"]
        plans["collect"]["limits"].update(max_requests=180, max_seconds=120)
        rule = catalog["delegations"]["notices"]
        rule.update(
            max_requests=180, max_units=180, max_bytes=16777216, max_records=256, max_seconds=120
        )
        if with_research and kind == "export":
            partition_bindings(catalog, files, "winter")
            partition_bindings(catalog, release("spring", reverse=True)[1], "spring")
        plans["study"]["limits"].update(max_pages_per_round=181)
        recipe = f.root / "research.recipe"
        config = tomllib.loads(recipe.read_text())
        config["research"].update(max_pages_per_round=181, max_model_input_chars=110000)
        for role in ("planner", "analyst", "reviewer", "judge"):
            config["models"][role].update(max_input_chars=120000, max_request_bytes=500000)
        recipe.write_text("".join(f"{k} = {toml(v)}\n" for k, v in config.items()))
        settings = f.root / "service.settings"
        settings.write_text(
            settings.read_text().replace(
                "max_input_bytes = 1000000\n", "max_input_bytes = 16000000\n"
            )
        )
        file.write_text(json.dumps(catalog))
        summary = dict(
            kind=kind, previous=previous, forward=forward, input_bytes=sum(map(len, files.values()))
        )
        with f.running(*options) as process:
            if with_research:
                approve(f, file, catalog)
            if index_control:
                check_previous_index(f, kind)
                return
            for mode in ("monitor", "collect"):
                job, result = one(f, process, mode, expected, previous)
                if mode == "monitor":
                    watch = job
                print(json.dumps({**summary, **result}), flush=True)
        with f.running(*options):
            assert launch(f, "collect", "collect")["id"] == job["id"]
            f.act(watch, "run_now", key="unchanged")
            idle(f, watch)
            assert receipt(f, watch)["feed"]["written"] == 0
            verify(read_items(f.root / "out"), expected, f.root / "out")
            if with_research:
                research(f, kind, summary, expected, "winter" if kind == "export" else "1")
            more = changes(f, kind, watch, expected, summary, with_research)
            for mode in (
                ["monitor", "collect", "research"] if with_research else ["monitor", "collect"]
            ):
                completed = dict(
                    summary,
                    qualified=mode,
                    total_rows=len(expected) + more,
                    additional=more,
                    duplicates=0,
                )
                print(json.dumps(completed), flush=True)
        if relocate:
            server.shutdown()
            proof = relocate_history(f, kind, tracer, export)
            print(json.dumps(dict(summary, restored=proof)), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("kinds", nargs="*")
    parser.add_argument("--previous", action="store_true")
    parser.add_argument("--forward", action="store_true")
    parser.add_argument("--research", action="store_true")
    parser.add_argument(
        "--relocate", action="store_true", help="restore and replay offline with bubblewrap"
    )
    parser.add_argument(
        "--strace", type=Path, help="require zero network syscalls in isolated verification"
    )
    parser.add_argument(
        "--index-baseline", type=Path, help="measure the Milestone 11 forward revisit refusal"
    )
    parser.add_argument(
        "--export-relocation",
        type=Path,
        help="new private directory for a synthetic second-host exercise",
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    if args.strace and not args.relocate:
        parser.error("use --strace with --relocate")
    if args.relocate and (not args.research or not args.forward or args.previous):
        parser.error("use --relocate with --forward --research on the staged candidate")
    if args.index_baseline and (not args.research or not args.forward or args.previous):
        parser.error("use --index-baseline with --forward --research on the candidate")
    if args.export_relocation:
        if not args.relocate or args.kinds:
            parser.error("use --export-relocation with --relocate for the complete inventory")
        args.export_relocation = args.export_relocation.absolute()
        args.export_relocation.mkdir(mode=0o700)
    for kind in args.kinds or ("warc", "cdx", "cdxj", "hls", "export", "vtt"):
        if args.index_baseline and kind in ("cdx", "cdxj"):
            trial(str(args.index_baseline.resolve()), kind, True, True, True, index_control=True)
        trial(
            str(args.binary.resolve()),
            kind,
            args.previous,
            args.forward,
            args.research,
            relocate=args.relocate,
            tracer=args.strace,
            export=args.export_relocation,
        )
