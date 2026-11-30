import os
from pathlib import Path
import subprocess
import sys
import tempfile

if len(sys.argv) != 4:
    raise SystemExit("usage: run-child-wakeup.py HL PYTHON_ROOT MAKE_ROOT")
hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[3]).resolve()
source = Path(__file__).with_name("pselect-child.c").resolve()
with tempfile.TemporaryDirectory(prefix="hl-child-wakeup-") as tmp:
    args = [hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
            "--bind", f"{source}:/pselect-child.c:ro",
            "--bind", f"{tmp}:/child-test", "--bind", f"{root}:/"]
    subprocess.run([*args, "--", "/usr/bin/gcc", "-o",
                    "/child-test/pselect-child", "/pselect-child.c"],
                   check=True, timeout=60)
    subprocess.run([*args, "--", "/child-test/pselect-child"],
                   check=True, timeout=15)
