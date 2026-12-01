import os
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import time


if len(sys.argv) != 3:
    raise SystemExit("usage: run-fork-pool.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
guest = Path(__file__).with_name("fork-pool.py").resolve()
env = {**os.environ, "HL_TRACE": "fork"}
default_limit = os.sysconf("SC_NPROCESSORS_ONLN")
setting = os.environ.get("HL_TEST_FORK_POOL", "2")
limit = default_limit if setting == "auto" else int(setting)
assert 1 <= limit <= 1024
pool_args = [] if setting == "auto" else ["--fork-pool", str(limit)]
with tempfile.TemporaryFile() as log:
    assert 1 <= default_limit <= 1024
    process = subprocess.Popen([
        hl, *pool_args, "--fs-mode=rooted", "--isolated",
        "--sysroot", str(root), "--bind", f"{guest}:/fork-pool.py:ro",
        "--bind", f"{root}:/", "--", "/usr/bin/python3", "/fork-pool.py",
    ], stdout=subprocess.PIPE, stderr=log, env=env)
    try:
        assert select.select([process.stdout], [], [], 15)[0], "guest timed out"
        assert process.stdout.readline() == b"children-ready\n"
        time.sleep(1)
        log.seek(0)
        trace = log.read().decode()
        taken = {int(pid) for pid in re.findall(r"pool take host=(\d+)", trace)}
        assert taken, trace
        rows = subprocess.check_output(
            ["ps", "-axo", "pid=,ppid=,command="], text=True
        ).splitlines()
        procs = {}
        for row in rows:
            parts = row.strip().split(None, 2)
            if len(parts) == 3:
                procs[int(parts[0])] = (int(parts[1]), parts[2])
        descendants = {process.pid}
        while True:
            added = {pid for pid, (parent, _) in procs.items()
                     if parent in descendants} - descendants
            if not added:
                break
            descendants.update(added)
        idle = [pid for pid in descendants if pid in procs
                and "--fork-pool-worker" in procs[pid][1] and pid not in taken]
        assert 0 < len(idle) <= limit, (idle, trace)
        if limit > 1:
            assert len(idle) > 1, (idle, trace)
        output, _ = process.communicate(timeout=15)
        assert process.returncode == 0, (process.returncode, trace)
        assert output == b"pool-ok\n", output
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()

with tempfile.TemporaryFile() as log:
    process = subprocess.Popen([
        hl, "--fs-mode=rooted", "--isolated",
        "--sysroot", str(root), "--bind", f"{root}:/", "--", "/usr/bin/python3",
        "-c", "import time; time.sleep(20)",
    ], stdout=subprocess.DEVNULL, stderr=log, env=env)
    try:
        deadline = time.monotonic() + 10
        workers = set()
        while time.monotonic() < deadline and len(workers) < (default_limit + 1) // 2:
            time.sleep(0.1)
            log.seek(0)
            workers = {int(pid) for pid in re.findall(
                rb"pool ready host=(\d+)", log.read()
            )}
        assert len(workers) == (default_limit + 1) // 2, (workers, default_limit)
        process.kill()
        process.wait(timeout=10)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            result = subprocess.run(
                ["ps", "-p", ",".join(map(str, workers)), "-o", "pid="],
                text=True, capture_output=True,
            )
            assert result.returncode in (0, 1), result.stderr
            rows = result.stdout
            if not rows.strip():
                break
            time.sleep(0.1)
        else:
            raise AssertionError(f"workers survived parent: {rows}")
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()

disabled_guest = """\
import os, time
pid = os.fork()
if pid == 0:
    child = os.fork()
    if child == 0:
        os._exit(0)
    assert os.waitpid(child, 0) == (child, 0)
    time.sleep(1)
    os._exit(0)
assert os.waitpid(pid, 0) == (pid, 0)
"""
result = subprocess.run([
    hl, "--fork-pool", "0", "--fs-mode=rooted", "--isolated",
    "--sysroot", str(root), "--bind", f"{root}:/", "--", "/usr/bin/python3",
    "-c", disabled_guest,
], capture_output=True, timeout=30, env=env)
assert result.returncode == 0, result.stderr
assert b"pool ready host=" not in result.stderr, result.stderr

result = subprocess.run([hl, "--fork-pool", "1024", "--", "/no-such-executable"],
                        capture_output=True, timeout=10)
assert result.returncode != 0
assert b"--fork-pool requires" not in result.stderr, result.stderr

for invalid in ("", "-1", "1025", "x"):
    result = subprocess.run([hl, "--fork-pool", invalid, "--", "/bin/true"],
                            capture_output=True, timeout=10)
    assert result.returncode != 0
    assert b"--fork-pool requires" in result.stderr, result.stderr
