"""Upgrade forum watches or opt an article layout into protected origin capture.

    python3 native/tools/upgrade_spec.py --dialect numbered_board board.toml > revised.toml

The revised recipe needs its own approval. Existing item identities survive
the change. With --dialect bbs_article --retain-origin-evidence, preserve
each Watch/2 conversation table and change only the origin setting.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import tomllib
from pathlib import Path

COMPAT = Path(__file__).resolve().parents[1] / "compatibility"
_BOARDS = json.loads((COMPAT / "boards.json").read_bytes())
_BOARD_SOURCE = json.loads((COMPAT / "records.json").read_bytes())["board"]
DIALECTS = {"numbered_board": _BOARDS["numbered"], "bbs_article": _BOARDS["article"]}


def upgrade(
    text: str,
    dialect: str,
    post_items: str,
    max_posts: int,
    *,
    retain_origin_evidence: bool = False,
) -> str:
    dialect = DIALECTS.get(dialect, dialect)
    if 'schema = "ghimera.watch/1"' not in text:
        raise SystemExit("not a ghimera.watch/1 spec")
    text = text.replace('schema = "ghimera.watch/1"', 'schema = "ghimera.watch/2"', 1)
    table = (
        f'[sites.conversation]\ndialect = "{dialect}"\n'
        f'post_items = "{post_items}"\nmax_posts = {max_posts}\n'
    )
    if retain_origin_evidence:
        if dialect != DIALECTS["bbs_article"]:
            raise SystemExit("origin evidence requires the bbs_article dialect")
        table += "retain_origin_evidence = true\n"
    parts = re.split(r"(?m)^(?=\[\[sites\]\])", text)
    out = [parts[0]]
    for site in parts[1:]:
        if "[sites.conversation]" in site:
            out.append(site)
            continue
        out.append(site.rstrip("\n") + "\n" + table + "\n")
    return "".join(out)


def enable_article_origin(text: str, original: dict) -> str:
    """Update the conversation tables in an existing article Watch/2 recipe."""
    sites = original.get("sites", [])
    if (
        original.get("record_source") != _BOARD_SOURCE
        or not isinstance(sites, list)
        or not sites
        or any(
            not isinstance(site, dict)
            or not isinstance(site.get("conversation"), dict)
            or site["conversation"].get("dialect") != DIALECTS["bbs_article"]
            for site in sites
        )
    ):
        raise SystemExit("each site must have article conversation settings")
    if all(site["conversation"].get("retain_origin_evidence") is True for site in sites):
        return text

    parts = re.split(r"(?m)^(?=[ \t]*\[\[[ \t]*sites[ \t]*\]\][ \t]*(?:#.*)?$)", text)
    if len(parts) != len(sites) + 1:
        raise SystemExit("write each article site as a [[sites]] table before revising the recipe")
    out = [parts[0]]
    for section, site in zip(parts[1:], sites, strict=True):
        conversation = site["conversation"]
        if conversation.get("retain_origin_evidence") is True:
            out.append(section)
            continue
        table = re.search(
            r"(?m)^[ \t]*\[sites[ \t]*\.[ \t]*conversation\][ \t]*(?:#.*)?\n", section
        )
        if table is None:
            raise SystemExit("write the article conversation as a [sites.conversation] table")
        start = table.end()
        following_table = re.search(r"(?m)^[ \t]*\[", section[start:])
        end = start + following_table.start() if following_table else len(section)
        body = section[start:end]
        if "retain_origin_evidence" in conversation:
            body, count = re.subn(
                r"(?m)^([ \t]*retain_origin_evidence[ \t]*=[ \t]*)false(?=[ \t]*(?:#.*)?$)",
                r"\g<1>true",
                body,
            )
            if count != 1:
                raise SystemExit("write a boolean retain_origin_evidence in the conversation table")
        else:
            body = "retain_origin_evidence = true\n" + body
        conversation["retain_origin_evidence"] = True
        out.append(section[:start] + body + section[end:])

    revised = "".join(out)
    try:
        parsed = tomllib.loads(revised)
    except tomllib.TOMLDecodeError:
        raise SystemExit("could not safely rewrite the article conversation tables") from None
    if parsed != original:
        raise SystemExit("revising the article conversation tables changed another recipe setting")
    return revised


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--dialect",
        required=True,
        choices=[*DIALECTS, *DIALECTS.values()],
        metavar="{numbered_board,bbs_article}",
    )
    parser.add_argument(
        "--post-items", choices=["new", "none"], help="post policy for Watch/1 upgrades"
    )
    parser.add_argument("--max-posts", type=int, help="post limit for Watch/1 upgrades")
    parser.add_argument(
        "--retain-origin-evidence", action="store_true", help="retain protected article evidence"
    )
    parser.add_argument("spec")
    args = parser.parse_args()
    dialect = DIALECTS.get(args.dialect, args.dialect)
    with open(args.spec, encoding="utf-8") as handle:
        text = handle.read()
    try:
        original = tomllib.loads(text)
    except tomllib.TOMLDecodeError:
        parser.error("the input is not a valid TOML recipe")
    if original.get("schema") == "ghimera.watch/2":
        if dialect != DIALECTS["bbs_article"] or not args.retain_origin_evidence:
            parser.error("Watch/2 revision requires --dialect bbs_article --retain-origin-evidence")
        if args.post_items is not None or args.max_posts is not None:
            parser.error("post options apply to Watch/1 upgrades")
        result = enable_article_origin(text, original)
    else:
        result = upgrade(
            text,
            dialect,
            args.post_items or "new",
            1000 if args.max_posts is None else args.max_posts,
            retain_origin_evidence=args.retain_origin_evidence,
        )
    sys.stdout.write(result)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
