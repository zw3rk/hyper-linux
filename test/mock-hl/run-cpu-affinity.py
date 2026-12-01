import os
from pathlib import Path
import subprocess
import sys


if len(sys.argv) != 3:
    raise SystemExit("usage: run-cpu-affinity.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("cpu-affinity.py").resolve()
count = os.sysconf("SC_NPROCESSORS_ONLN")
subprocess.run([
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--bind", f"{test}:/cpu-affinity.py:ro", "--bind", f"{root}:/",
    "--", "/usr/bin/python3", "/cpu-affinity.py", str(count),
], check=True, timeout=60)
