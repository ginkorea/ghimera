"""Mutation check: each mutant breaks one rule the core must keep; the test suite must kill it.

    python3 native/tools/mutants.py --build BUILD_DIR

Applies one exact edit at a time to a copy of native/ (the checkout is never touched), rebuilds
ghn_tests and runs it. A mutant that the tests still pass "survived". Exit 1 if any survived.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# (file, original, mutant, the rule it breaks)
MUTANTS = [
    ("src/runner.cpp", 'sha256_hex(spec.watch_id + "\\n" + key).substr(0, 32)', 'sha256_hex(spec.watch_id + key).substr(0, 32)',
     "item id formula (Python parity)"),
    ("src/runner.cpp", 'return site.site_id + ":" + *id;', 'return *id;', "item key carries the site"),
    ("src/runner.cpp", "if (!got.gate.ok) {", "if (false) {", "no decision, no fetch"),
    ("src/runner.cpp", "if (!got.gate.robots_override) {", "if (false) {", "robots obeyed without a recorded override"),
    ("src/runner.cpp", "now - known->first_seen >= site.revisit_after_seconds", "now - known->first_seen < site.revisit_after_seconds",
     "revisit ages"),
    ("src/forum.cpp", 'return thread + std::to_string(from) + "-n";', "return std::nullopt;",
     "numbered board revisits read only new posts"),
    ("src/runner.cpp", "(!seen || seen->content_sha256 != pd ||", "(true ||", "a post item is emitted once"),
    ("src/runner.cpp", "if (st == 401 || st == 403 || st == 407 || st == 451 || !barrier.empty()) {",
     "if (st == 401 || st == 407 || st == 451) {", "a 403 or a challenge is a block"),
    ("src/runner.cpp", 'if (known && known->content_sha256 == digest) {\n        state_.save_item(spec.watch_id, key, known->item_id, url, etag',
     'if (false) {\n        state_.save_item(spec.watch_id, key, known->item_id, url, etag', "unchanged pages emit nothing"),
    ("src/sink.cpp", 'h.push_back("If-None-Match: *");', "", "S3 writes are create-only"),
    ("src/sink.cpp", "if (held != digest)", "if (false)", "read-back by sha256"),
    ("src/sink.cpp", "int room = std::max(0, config_.daily_cap - used);", "int room = 1 << 30;", "the daily cap"),
    ("src/sink.cpp", "if (store_.live() && std::find(person_sources()", "if (false && std::find(person_sources()",
     "the US-persons hold"),
    ("src/sink.cpp", "if (seen.insert({it.str(\"item_id\"), it.find(\"version\")->as_int()}).second) unique.push_back(it);",
     "unique.push_back(it);", "(item_id, version) dedup"),
    ("src/sink.cpp", "if (!d) throw SinkRefused(\"terms_undecided\"", "if (false) throw SinkRefused(\"terms_undecided\"",
     "every item names a recorded decision"),
    ("src/pace.cpp", "if (ready - now > p_.max_wait_)", "if (false)", "a long wait defers instead of sleeping"),
    ("src/pace.cpp", "state_.cool(host, now + wait);", "(void)host;", "Retry-After persisted"),
    ("src/pace.cpp", "if (declared >= 0) wait = std::max(wait, declared);", "if (declared >= 0) wait = declared;",
     "never shortens a backoff"),
    ("src/pace.cpp", ">= pace_.hourly_cap) throw", "> pace_.hourly_cap) throw", "the hourly cap"),
    ("src/policy.cpp", "if (len > best || (len == best && r.allow)) {", "if (len > best) {", "allow wins a tie"),
    ("src/policy.cpp", 'if (d.decision == "refuse" && d.covers_source(source) && d.covers_host(host)) {', "if (false) {",
     "a refuse decision wins"),
    ("src/policy.cpp", "if (ends_with(host, domain)) return true;", "if (host.find(domain.substr(1)) != std::string::npos) return true;",
     "*.domain matches subdomains only"),
    ("src/forum.cpp", "if (x >= 1 && (own_n <= 0 || x < own_n) && seen.insert(x).second) out.push_back(x);",
     "if (x >= 1 && seen.insert(x).second) out.push_back(x);", "replies point only backwards"),
    ("src/forum.cpp", "p.text = content;", 'p.text = content + span("push-ipdatetime");', "a pusher's IP is never kept"),
    ("src/forum.cpp", 'article.text = ip_re().sub("[ip]", text_of(main));', "article.text = text_of(main);",
     "a poster's IP is never kept"),
    ("src/forum.cpp", "int py = year ? (pm < month ? year + 1 : year) : 0;", "int py = year;", "push years turn with the calendar"),
    ("src/forum.cpp", 'std::string basis = p.author.user_id + "\\n" + stamp', 'std::string basis = std::to_string(p.n) + "\\n" + stamp',
     "push keys do not depend on position"),
    ("src/runner.cpp", "if (now - last < interval) continue;", "", "a grown thread is read at most once per interval"),
    ("src/runner.cpp", "(!withheld_through || n > withheld_through) && ", "", "a first growth read delivers only later posts"),
    ("src/runner.cpp", "counted ? std::stoi(*counted) : 0)) return;", "0)) return;", "an overstated count is read once"),
    ("src/forum.cpp", "return std::stoi(matched->group(1));", "return std::nullopt;",
     "the board count names the growth"),
    ("src/html.cpp", '{"\\uFF5E", "\\u301C"}, ', "", "Shift_JIS wave dash as Python reads it"),
    ("src/json.cpp", "if (exp >= -4 && exp < 16) {", "if (exp >= -4 && exp < 17) {", "Python float repr"),
    ("src/spec.cpp", 'if (!v2) refuse(w + ".conversation"', 'if (false) refuse(w + ".conversation"', "/2 fields only under watch/2"),
    ("src/util.cpp", "header.os = 255;", "header.os = 3;", "gzip bytes as Python writes them"),
    ("src/item.cpp", "if (ua->as_string().find('@') != std::string::npos)", "if (false)", "no personal data in the user agent"),
    ('src/fetch.cpp', 'if (!proxied && ends_with(u.hostname(), ".onion"))',
     'if (false)', 'an onion name is never looked up directly'),
    ('src/runner.cpp', 'if (options_.tor_proxy.empty()) {',
     'if (false) {', 'a Tor site without Tor is refused, not read directly'),
    ('src/runner.cpp', 'req.proxy = options_.tor_proxy;',
     '', "a Tor site's requests go to the proxy"),
    ('src/fetch.cpp', '(ends_with(prefix, "/") || at[prefix.size()] == \'/\')',
     'true', 'a session stays under its paths'),
    ('src/runner.cpp', 'asked && now - std::stod(*asked) < seed.every_seconds',
     'false', 'a search is not paid for twice'),
    ('src/runner.cpp', 'if (state_.control_get(scope, key)) return;  // one step from an item, never a crawl',
     '', 'linked documents are one step away'),
    ('src/runner.cpp', 'if (public_http_host(url).empty() || !follows || !link_admitted(site, url)) {',
     'if (false) {', 'search answers stay on the site'),
    ('src/runner.cpp', 'if (pages.unfinished) basis += "\\nmore pages to read";',
     '', "a thread's last page completes it"),
    ('src/forum.cpp', 'p.author.anonymous = true;\n        c.posts.push_back(std::move(p));',
     'p.author.anonymous = false;\n        c.posts.push_back(std::move(p));', "the board's default name is nobody's name"),
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", required=True, help="a scratch directory for mutant builds")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    survived, killed, skipped = [], 0, 0
    with tempfile.TemporaryDirectory() as work:
        copy = Path(work) / "native"
        shutil.copytree(root, copy, ignore=shutil.ignore_patterns("build*"))
        build = Path(args.build)
        shutil.rmtree(build, ignore_errors=True)  # a cache from another copy's path would refuse
        subprocess.run(["cmake", "-S", str(copy), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release"],
                       check=True, capture_output=True)
        for path, original, mutant, rule in MUTANTS:
            target = copy / path
            text = target.read_text(encoding="utf-8")
            if original == mutant:
                skipped += 1
                continue
            if text.count(original) != 1:
                print(f"STALE  {rule}: the original text is not in {path} exactly once")
                survived.append(rule)
                continue
            target.write_text(text.replace(original, mutant), encoding="utf-8")
            try:
                built = subprocess.run(["ninja", "-C", str(build), "ghn_tests"], capture_output=True, text=True)
                if built.returncode != 0:
                    print(f"killed {rule} (does not compile)")
                    killed += 1
                    continue
                ran = subprocess.run([str(build / "ghn_tests")], capture_output=True, text=True, timeout=600)
                if ran.returncode == 0:
                    print(f"SURVIVED {rule}")
                    survived.append(rule)
                else:
                    print(f"killed {rule}")
                    killed += 1
            finally:
                target.write_text(text, encoding="utf-8")
    print(f"{killed} killed, {len(survived)} survived, {skipped} skipped")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
