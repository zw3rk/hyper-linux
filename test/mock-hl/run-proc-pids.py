import os
from pathlib import Path
import subprocess
import sys


if len(sys.argv) != 4:
    raise SystemExit("usage: run-proc-pids.py HL PYTHON_ROOT LMOD_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("proc-pids.py").resolve()
subprocess.run([
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--bind", f"{test}:/proc-pids.py:ro", "--bind", f"{root}:/",
    "--", "/usr/bin/python3", "/proc-pids.py",
], check=True, timeout=60)
root = Path(sys.argv[3]).resolve()
subprocess.run([
    hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
    "--user", "0:0", "--bind", f"{root}:/", "--", "/bin/bash", "-ec",
    '. /etc/profile.d/modules.sh; echo "module initialization passed"',
], check=True, timeout=60)
