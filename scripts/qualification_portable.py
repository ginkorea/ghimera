"""Read image, migration and durable-boundary proofs from a software qualification."""

import json
from collections import Counter
from itertools import chain

from sustained_report import ROOT, digest, require

FIXTURES = ROOT / "native/tests/fixtures"
SUITES = {
    "ghn_portable",
    "ghn_portable_import",
    "ghn_portable_s3",
    "ghn_portable_examples",
    "ghn_portable_service",
    "ghn_portable_research",
    "ghn_portable_retention",
    "ghn_portable_compaction",
    "ghn_portable_archive",
    "ghn_portable_recovery",
}


def fixture(suffix=""):
    return json.loads((FIXTURES / f"portable{suffix}.json").read_bytes())


def interruptions(work, name, events, edges):
    expected = Counter(f"{side}-{cut}" for cut in events for side in edges)
    actual = Counter()
    for line in (work / f"{name}-cuts.log").read_text().splitlines():
        if line.startswith("{"):
            row = json.loads(line)
            if "exhausted_and_recovered" in row:
                actual[row["exhausted_and_recovered"]] += 1
    require(actual == expected and set(expected.values()) == {1}, f"incomplete {name} cuts")
    return len(actual)


def reclamation(work, binary):
    plan = fixture("-reclamation")
    checksum = digest(FIXTURES / "portable-reclamation.json")
    binary_sha = digest(binary)
    due = {(trial, grant) for trial in range(1, plan["trials"] + 1) for grant in plan["grants"]}
    totals = Counter()
    for line in (work / "reclamation.jsonl").read_text().splitlines():
        row = json.loads(line)
        identity = row["trial"], row["grant"]
        require(
            identity in due and row["binary_sha256"] == binary_sha and row["plan"] == checksum,
            "wrong reclamation run",
        )
        due.remove(identity)
        grant = plan["grants"][row["grant"]]
        remote = row["receiver"]
        removed = row["reclaimed"]
        require(
            row["versions"] == plan["distinct_versions"]
            and grant["objects"] + plan["complete_manifests"] + 1 == remote["puts"]
            and remote["puts"] == row["destination"]["files"]
            and remote["uploaded"] == row["destination"]["logical"]
            and remote["reads"]["503"] == plan["failure"]["attempts"],
            "unexpected handoff or retry",
        )
        require(
            removed["files"] == grant["reclaimed"]
            and removed["apply_bytes"]
            == removed["reserved_readback"]
            == 2 * removed["preview_bytes"]
            and bool(removed["files"]) == bool(removed["apply_bytes"])
            and row["native"]["collect"]["starts"] == plan["observations"]
            and row["offline_verifier"]["rchar"] > 0,
            "reclamation budget or independent readback mismatch",
        )
        totals.update(trials=1, projections=removed["files"], versions=row["versions"])
    require(not due, "missing reclamation trial")
    return dict(totals)


def verify_compatibility(work, *, expanded):
    outbox = ["verified native", "verified before-unpack", "verified after-unpack"]
    if expanded:
        for point in ("before-original-sync", "after-original-sync", "before-ack", "after-ack"):
            for storage in ("plain", "gzip"):
                outbox.append(f"verified {point} {storage} recovery requests 0")
        require(
            (work / "portable-layout.log").read_text().splitlines()
            == [f"verified {edge} reader migration and rollback" for edge in ("before", "after")],
            "incomplete reader migration and rollback",
        )
    require(
        (work / "portable-outbox.log").read_text().splitlines() == outbox,
        "incomplete outbox recovery or repeated request",
    )


def qualify(work, binary, *, expanded=True):
    plan = fixture()
    log = (work / "native-image.log").read_text().splitlines()
    images = [json.loads(line) for line in log if line.startswith("{")]
    require(
        len(images) == 4
        and all(row["collector"] == "ghimera-native" and row["version"] for row in images[:2])
        and images[2] == dict(native_only=True, restored=True, previous_build=True),
        "missing isolated installation trial",
    )
    image = images[3]
    require(
        image["schema"] == "ghimera.linux-image-test/1"
        and image["stage_sha256"] == digest(binary)
        and image["python_interpreters"] == image["python_libraries"] == 0
        and image["process_starts"] > 60
        and image["loaded_libraries"] > 0
        and image["backup"]
        and image["rollback"],
        "invalid native image",
    )
    mixed = image["mixed"]
    require(
        all(mixed[k] == v for k, v in plan["migration"].items())
        and mixed["legacy_receipts"] == 3
        and mixed["legacy_versions"] == mixed["deferred_then_drained"] == 2
        and mixed["verified_deliveries"] == 14
        and image["shared"] == plan["shared"]["counts"],
        "migration or shared destination disagreement",
    )
    shipping = image["publication"]
    research = image["research"]
    require(
        shipping["boundary"] == "/complete/"
        and shipping["duplicate_puts"] == 0
        and shipping["puts"] == 4
        and shipping["originals"] == 1
        and shipping["readback_body_bytes"] >= shipping["uploaded_body_bytes"] > 0
        and shipping["reads"] == sum(shipping["read_status"].values())
        and shipping["read_status"]["503"] >= 1
        and shipping["read_status"]["404"] >= 1
        and shipping["error_body_bytes"] == len(b"NoSuchKey") * shipping["read_status"]["404"]
        and research["records"] == research["deliveries"] == research["relationships"] == 1
        and research["originals"] == research["citations"] == 3,
        "incomplete independent readback",
    )
    pressure = fixture("-pressure")
    recovery = fixture("-recovery")
    processing = fixture("-processing")
    archive = fixture("-archive")
    require(
        image["private_archive_refusals"] == len(archive["invalid"]),
        "missing private archive controls",
    )
    verify_compatibility(work, expanded=expanded)
    upgrade = json.loads((work / "portable-upgrade.log").read_bytes())
    require(
        upgrade["upgrade_cuts"] == pressure["events"]["upgrade"]
        and upgrade["rollback"]
        and upgrade["revoked_during_staging"] == 2
        and (work / "portable-examples.log").read_text().strip()
        == "Verified 15 unique deliveries and 27 member links",
        "incomplete portable compatibility checks",
    )
    edges = json.loads((FIXTURES / pressure["filesystem"]).read_bytes())["edges"]
    names = {"writer_fence": "witness-writer", "publication": "publish"}
    cuts = dict(
        publication=interruptions(
            work, "publication", chain.from_iterable(pressure["events"].values()), edges
        ),
        projections=interruptions(work, "projections", pressure["events"]["retention"], edges),
        recovery=interruptions(
            work,
            "recovery",
            (names.get(x, "witness-" + x) for x in recovery["terminations"]),
            edges,
        ),
        processing=interruptions(work, "processing", processing["events"], processing["edges"]),
        archive=interruptions(
            work,
            "archive",
            (f"{op}-{name}" for op in archive["operations"] for name in archive["points"]),
            archive["edges"],
        ),
    )
    require(
        cuts["publication"] == pressure["expected"]["recovered"]
        and cuts["processing"] == processing["expected"]["recovered"]
        and cuts["archive"] == archive["expected"]["recovered"],
        "unaccounted portable recoveries",
    )
    return dict(image=image, upgrade=upgrade, pressure=cuts, reclamation=reclamation(work, binary))
