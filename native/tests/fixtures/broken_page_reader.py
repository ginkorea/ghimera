#!/usr/bin/env python3
"""In place of bubblewrap: a page reader that dies on one page, hangs on another and reads the rest itself."""
import json
import os
import subprocess
import sys
import time

program = sys.argv[sys.argv.index("--") + 1:]
child = subprocess.Popen(program, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
for line in sys.stdin:
    url = json.loads(line).get("page", {}).get("url", "")
    if url.endswith("/1"):
        os.abort()
    if url.endswith("/2"):
        time.sleep(60)
    child.stdin.write(line)
    child.stdin.flush()
    print(child.stdout.readline(), end="", flush=True)
