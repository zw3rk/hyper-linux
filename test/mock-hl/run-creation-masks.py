import os
from pathlib import Path
import subprocess
import sys
import tempfile


if len(sys.argv) != 3:
    raise SystemExit("usage: run-creation-masks.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("creation-masks.py").resolve()

for flags, directory, file, dir_mask, file_mask in [
    ([], "0555", "0444", "0000", "0000"),
    (["--umask-dir", "0200", "--umask-file", "0200"], "0755", "0644",
     "0200", "0200"),
    (["--umask-dir", "0222", "--umask-file", "0222"], "0755", "0644",
     "0222", "0222"),
    (["--umask-dir", "0200"], "0755", "0444", "0200", "0000"),
    (["--umask-file", "0200"], "0555", "0644", "0000", "0200"),
    (["--umask-dir", "0200", "--umask-file", "0600"], "0755", "0644",
     "0200", "0600"),
]:
    with tempfile.TemporaryDirectory(prefix="hl-creation-masks-") as tmp:
        zero_file = Path(tmp) / "zero-file"
        zero_file.touch(mode=0o600)
        zero_file.chmod(0)
        zero_dir = Path(tmp) / "zero-dir"
        zero_dir.mkdir(mode=0o700)
        zero_dir.chmod(0)
        subprocess.run([
            hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
            *flags, "--bind", f"{tmp}:/work",
            "--bind", f"{test}:/creation-masks.py:ro",
            "--bind", f"{root}:/", "--", "/usr/bin/python3",
            "/creation-masks.py", directory, file, dir_mask, file_mask,
        ], check=True, timeout=120)

for option in ("--umask-dir", "--umask-file"):
    for value in ("8", "-1", "", "1000"):
        result = subprocess.run([hl, option, value], capture_output=True)
        assert result.returncode != 0, (option, value)
        assert b"invalid" in result.stderr, result.stderr
