"""Turn a ghimera.watch/1 forum spec into ghimera.watch/2 with [sites.conversation] per site.

    python3 native/tools/upgrade_spec.py --dialect 5ch fivech.toml > fivech.v2.toml

The /1 text is kept as written (comments included); the schema line changes and each site gains
a conversation table after its extraction table. The /2 spec has a new digest: it is a new spec
and is pinned as one. Item ids do not depend on the digest, so ids are unchanged.
"""

from __future__ import annotations

import argparse
import re
import sys


def upgrade(text: str, dialect: str, post_items: str, max_posts: int) -> str:
    if 'schema = "ghimera.watch/1"' not in text:
        raise SystemExit("not a ghimera.watch/1 spec")
    text = text.replace('schema = "ghimera.watch/1"', 'schema = "ghimera.watch/2"', 1)
    table = f'[sites.conversation]\ndialect = "{dialect}"\npost_items = "{post_items}"\nmax_posts = {max_posts}\n'
    parts = re.split(r"(?m)^(?=\[\[sites\]\])", text)
    out = [parts[0]]
    for site in parts[1:]:
        if "[sites.conversation]" in site:
            out.append(site)
            continue
        out.append(site.rstrip("\n") + "\n" + table + "\n")
    return "".join(out)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dialect", required=True, choices=["5ch", "ptt"])
    parser.add_argument("--post-items", default="new", choices=["new", "none"])
    parser.add_argument("--max-posts", type=int, default=1000)
    parser.add_argument("spec")
    args = parser.parse_args()
    with open(args.spec, encoding="utf-8") as handle:
        sys.stdout.write(upgrade(handle.read(), args.dialect, args.post_items, args.max_posts))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
