import os
from pathlib import Path
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit("usage: run-posix-spawn.py HL ALMALINUX_ROOT")
hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
with tempfile.TemporaryDirectory(prefix="hl-shebang-") as tmp:
    script = Path(tmp) / "whitespace"
    script.write_text("#!/bin/sh   \t\nexit 0\n")
    script.chmod(0o755)
    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{tmp}:/spawn-test", "--bind", f"{root}:/",
        "--", "/spawn-test/whitespace",
    ], check=True, timeout=60)
