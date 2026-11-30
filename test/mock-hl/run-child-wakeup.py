import os
from pathlib import Path
import subprocess
import sys
import tempfile


if len(sys.argv) != 4:
    raise SystemExit("usage: run-child-wakeup.py HL PYTHON_ROOT MAKE_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("child-wakeup.py").resolve()
subprocess.run([
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--bind", f"{test}:/child-wakeup.py:ro", "--bind", f"{root}:/",
    "--", "/usr/bin/python3", "/child-wakeup.py",
], check=True, timeout=15)
kqueue_test = Path(__file__).with_name("child-kqueue.py").resolve()
kqueue_command = [
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--bind", f"{kqueue_test}:/child-kqueue.py:ro", "--bind", f"{root}:/",
    "--", "/usr/bin/python3", "/child-kqueue.py",
]
subprocess.run(kqueue_command, check=True, timeout=30)
makefile = Path(__file__).with_name("child-wakeup.mk").resolve()
root = Path(sys.argv[3]).resolve()
subprocess.run([
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--bind", f"{makefile}:/child-wakeup.mk:ro", "--bind", f"{root}:/",
    "--", "/usr/bin/make", "-j18", "-f", "/child-wakeup.mk",
], check=True, timeout=30)
source = Path(__file__).with_name("pselect-child.c").resolve()
wait_source = Path(__file__).with_name("wait-kqueue.c").resolve()
with tempfile.TemporaryDirectory(prefix="hl-child-wakeup-") as directory:
    fixture = Path(directory) / "dir-fixture"
    fixture.mkdir()
    for i in range(200):
        (fixture / f"item-{i:03d}").touch()
    dir_source = Path(__file__).with_name("dir-dup.c").resolve()
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{dir_source}:/dir-dup.c:ro",
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/usr/bin/gcc", "-pthread", "-o", "/child-test/dir-dup", "/dir-dup.c",
    ], check=True, timeout=60)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/child-test/dir-dup", "/child-test/dir-fixture",
    ], check=True, timeout=15)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{source}:/pselect-child.c:ro",
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/usr/bin/gcc", "-o", "/child-test/pselect-child",
        "/pselect-child.c",
    ], check=True, timeout=60)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/child-test/pselect-child",
    ], check=True, timeout=15)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{wait_source}:/wait-kqueue.c:ro",
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/usr/bin/gcc", "-pthread", "-o", "/child-test/wait-kqueue",
        "/wait-kqueue.c",
    ], check=True, timeout=60)
    wait_command = [
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/child-test/wait-kqueue",
    ]
    subprocess.run(wait_command, check=True, timeout=10)
    result = subprocess.run(wait_command + ["exit-group"], timeout=5)
    assert result.returncode == 23, result.returncode
    storm_source = Path(__file__).with_name("exit-storm.c").resolve()
    pgrp_source = Path(__file__).with_name("wait-pgrp.c").resolve()
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{pgrp_source}:/wait-pgrp.c:ro",
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/usr/bin/gcc", "-o", "/child-test/wait-pgrp", "/wait-pgrp.c",
    ], check=True, timeout=60)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/child-test/wait-pgrp",
    ], check=True, timeout=15)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{storm_source}:/exit-storm.c:ro",
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/usr/bin/gcc", "-o", "/child-test/exit-storm",
        "/exit-storm.c",
    ], check=True, timeout=60)
    # NOTE_EXIT may precede zombie state; a lost wakeup hangs here.
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{directory}:/child-test", "--bind", f"{root}:/",
        "--", "/child-test/exit-storm", "6000",
    ], check=True, timeout=240)
