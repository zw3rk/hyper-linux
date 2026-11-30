import os
from pathlib import Path
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit("usage: run-chroot.py HL ALMALINUX_ROOT")
hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("chroot.py").resolve()
with tempfile.TemporaryDirectory(prefix="hl-chroot-") as tmp:
    work = Path(tmp)
    target = work / "target"
    target.mkdir()
    (target / "marker").write_bytes(b"target\n")
    (work / "outside-only").write_bytes(b"outer\n")
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{target}:/target",
        "--bind", f"{work / 'outside-only'}:/outside-only",
        "--bind", f"{test}:/chroot-test.py:ro",
        "--bind", f"{root}:/",
        "--", "/usr/bin/python3", "/chroot-test.py",
    ], check=True, timeout=120)
