"""Hold the native core to the Python core (0.4.20) on what must agree byte for byte.

Run with an interpreter that has Ghimera's dependencies (pydantic, lxml, cssselect) and this
checkout's ``src`` first on the path:

    python -I native/tools/conformance.py --native BUILD/ghimera-native --src src SPEC.toml...

Checks, per spec: the canonical digest (approval pins keep validating); per site, the item key
and item id of sample URLs (from the spec's seeds and follow patterns); and, over a fixed set
of strings, canonical URLs, dates and content digests. With --pages DIR (files named
<site_id>__<anything>.html plus a .url file holding the page's URL), extraction of title,
author, date, body and links is compared too. Prints one JSON line per check and a summary;
exits 1 on any mismatch.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path


def native(binary: str, *args: str) -> dict:
    out = subprocess.run([binary, *args], capture_output=True, text=True, check=False)
    if out.returncode != 0:
        return {"error": out.stdout.strip() or out.stderr.strip()}
    return json.loads(out.stdout.strip().splitlines()[-1])


URLS = [
    "HTTPS://Example.ORG:443/a/b?x=1#frag",
    "http://example.org:80",
    "https://example.org:8443/path/",
    "https://forum.ptt.test/bbs/FixtureBoard/M.1796643371.A.208.html",
    "https://forum.fivech.test/test/read.cgi/fixture/1795831950/l50",
    "https://news.example.com/2026/12/09/story.html?utm=1",
]
DATES = [
    ("2026-12-09T18:17:20.52+09:00", "Asia/Tokyo"),
    ("2026/11/28(土) 11:12:30.45", "Asia/Tokyo"),
    ("Thu Nov 12 15:13:28 2026", "Asia/Taipei"),
    ("中華民國115年11月6日 14:30", "Asia/Taipei"),
    ("115.11.07", "Asia/Taipei"),
    ("令和8年11月5日", "Asia/Tokyo"),
    ("令和８年１１月５日", "Asia/Tokyo"),
    ("2026年12月9日 9時05分", "Asia/Tokyo"),
    ("Nov 7, 2026", "UTC"),
    ("7 November 2026 10:30", "Europe/London"),
    ("Wed, 09 Dec 2026 09:50:30 GMT", "UTC"),
    ("Wed, 09 Dec 2026 09:50:30 +0900", "UTC"),
    ("posted 2026.12.01", "UTC"),
    ("nothing here", "UTC"),
    ("2026-02-30", "UTC"),
]
DIGESTS = [
    ("標題　全角スペース", "2026-12-09T18:17:20+09:00", "本文\n\n  二行目　です"),
    ("Title", "", "body\twith\ttabs\x1c and seps"),
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", required=True)
    parser.add_argument("--src", default="src")
    parser.add_argument("--pages")
    parser.add_argument("specs", nargs="*")
    args = parser.parse_args()
    sys.path.insert(0, args.src)
    from ghimera.watch import canonical_url, content_digest, item_identity, item_key
    from ghimera.watch_dates import parse_date
    from ghimera.watch_extract import extract_item
    from ghimera.watch_types import WatchSpec

    checks = mismatches = 0

    def report(kind: str, subject: str, python: object, ours: object) -> None:
        nonlocal checks, mismatches
        checks += 1
        same = python == ours
        if not same:
            mismatches += 1
        print(json.dumps({"check": kind, "subject": subject, "same": same,
                          **({} if same else {"python": python, "native": ours})}, ensure_ascii=False))

    for url in URLS:
        report("canonical_url", url, canonical_url(url), native(args.native, "probe", "canonical-url", url).get("canonical"))
    for text, zone in DATES:
        found = parse_date(text, zone)
        ours = native(args.native, "probe", "parse-date", text, zone)
        report("parse_date", f"{text} @ {zone}", [found.iso, found.precision] if found else None,
               [ours["iso"], ours["precision"]] if "iso" in ours else None)
    for title, published, body in DIGESTS:
        report("content_digest", title, content_digest(title, published, body),
               native(args.native, "probe", "content-digest", title, published, body).get("sha256"))
    for path in args.specs:
        spec = WatchSpec.from_toml(Path(path))
        report("spec_digest", path, spec.digest(), native(args.native, "probe", "digest", path).get("sha256"))
        for site in spec.sites:
            samples = [seed.url for seed in site.seeds]
            samples += [s.replace("^", "").replace("$", "").replace("\\.", ".").replace("[a-z0-9-]+", "forum")
                        .replace("(?:", "").replace(")", "").replace("\\d{9,10}", "1795831950").replace("\\d+", "1796643371")
                        .replace("[0-9A-F]{3}", "208").split("|")[0] for s in site.follow]
            for url in samples[:4]:
                key = item_key(site, url)
                report("item_id", f"{site.site_id} {url}", [key, item_identity(spec, key)],
                       (lambda o: [o.get("key"), o.get("item_id")])(native(args.native, "probe", "item-id", path, url, site.site_id)))
    if args.pages:
        for page in sorted(Path(args.pages).glob("*.html")):
            site_id, spec_path = page.name.split("__")[0], page.with_suffix(".spec").read_text().strip()
            url = page.with_suffix(".url").read_text().strip()
            spec = WatchSpec.from_toml(Path(spec_path))
            site = next(s for s in spec.sites if s.site_id == site_id)
            content_type = "text/html; charset=" + (page.with_suffix(".charset").read_text().strip()
                                                    if page.with_suffix(".charset").exists() else "utf-8")
            got = extract_item(page.read_bytes(), content_type, url, link_text="", date_hint="",
                               extraction=site.extraction)
            ours = native(args.native, "probe", "extract", spec_path, site_id, str(page), url, content_type)
            for field, python_value in (("title", got.title), ("author", got.author), ("body", got.body),
                                        ("published_at", got.published.iso if got.published else ""),
                                        ("links", list(got.links))):
                report(f"extract.{field}", page.name, python_value, ours.get(field))
    print(json.dumps({"summary": True, "checks": checks, "mismatches": mismatches}))
    return 1 if mismatches else 0


if __name__ == "__main__":
    raise SystemExit(main())
