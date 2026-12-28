"""Count native Linux process costs through exit and measure retained files."""

import json
import os
import resource
import subprocess
import tempfile
import time
from pathlib import Path


def storage(root):
    files = logical = allocated = 0
    for here, _, names in os.walk(root):
        for name in names:
            info = os.stat(os.path.join(here, name), follow_symlinks=False)
            files += 1
            logical += info.st_size
            allocated += 512 * info.st_blocks
    return dict(files=files, logical=logical, allocated=allocated)


def timed(binary, *arguments):
    return timed_command([binary, "maintenance", "bundle", *arguments])


def timed_command(arguments, *, env=None, expected=0):
    # Keep the child waitable until its final kernel counters have been read.
    start = time.monotonic()
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    with tempfile.TemporaryFile() as result, tempfile.TemporaryFile() as errors:
        with subprocess.Popen(arguments, stdout=result, stderr=errors, env=env) as proc:
            os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOWAIT)
            final = (Path("/proc") / str(proc.pid) / "io").read_text().splitlines()
            rc = proc.wait()
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        errors.seek(0)
        result.seek(0)
        assert rc == expected, (arguments[1], rc, errors.read(500), result.read(500))
        metrics = dict(
            seconds=time.monotonic() - start,
            cpu=after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime,
            **{key: int(value) for key, value in (line.split(": ") for line in final)},
        )
        return json.load(result), metrics
