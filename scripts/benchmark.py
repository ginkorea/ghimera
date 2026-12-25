"""Time replayable end-to-end native fixtures, including startup and local state."""

import json
import re
import statistics
import subprocess
import sys
import time

for group in (
    "one_page_collector",
    "records_resume_capped",
    "mixed_index_and_listing",
    "pictures_are_decoded",
    "youtube_comment_visits",
    "retained_publisher_comment_scans",
    "naver_html_comments",
    "a_revisit_reads_only_new_posts",
    "inline_comments_resume",
    "research_keeps_mapped_comments",
    "profile_catalog_composes",
    "profile_trigger_transactions",
    "profile_research_admission",
):
    samples = []
    for _ in range(7):
        start = time.perf_counter()
        run = subprocess.run([sys.argv[1], group], stderr=subprocess.PIPE, text=True, check=True)
        samples.append((time.perf_counter() - start) * 1000)
        if not re.search(r"^1 tests, 0 failures$", run.stderr, re.M):
            raise SystemExit(f"Expected one passing case for {group}\n{run.stderr}")
    print(json.dumps({"case": group, "median_ms": statistics.median(samples), "ms": samples}))
