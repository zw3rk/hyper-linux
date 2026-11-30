import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


if len(sys.argv) != 3:
    raise SystemExit("usage: run-chroot.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("chroot.py").resolve()
synthetic_test = Path(__file__).with_name("chroot-synthetic.py").resolve()

with tempfile.TemporaryDirectory(prefix="hl-chroot-") as tmp:
    work = Path(tmp)
    target = work / "target"
    nested = work / "nested"
    for path in (target / "bin", target / "lib", target / "lib64",
                 target / "child-root", nested):
        path.mkdir(parents=True, exist_ok=True)

    (target / "marker").write_bytes(b"target\n")
    (target / "child-root/marker").write_bytes(b"child\n")
    (nested / "marker").write_bytes(b"nested\n")
    (work / "outside-only").write_bytes(b"outer\n")
    (target / "absolute-link").symlink_to("/marker")
    (target / "absolute-dir").symlink_to("/child-root")
    (target / "relative-dir").symlink_to("child-root")
    (target / "chain-dir").symlink_to("absolute-dir")
    (target / "nested-alias").symlink_to("nested")
    (target / "loop-dir").symlink_to("loop-dir")
    (target / "child-root/leaf-link").symlink_to("marker")
    for source, dest in (
        ("usr/bin/sh", "bin/sh"),
        ("usr/lib64/libc.so.6", "lib64/libc.so.6"),
        ("usr/lib64/libtinfo.so.6", "lib64/libtinfo.so.6"),
    ):
        shutil.copy(root / source, target / dest)
    shutil.copy(root / "usr/lib/ld-linux-aarch64.so.1", nested / "loader")
    (target / "bin/script").write_bytes(b"#!/bin/sh\nexit 0\n")
    (target / "bin/script").chmod(0o755)

    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--user", "0:0",
        "--bind", f"{target}:/target",
        "--bind", f"{nested}:/target/nested",
        "--bind", f"{nested / 'loader'}:/target/lib/ld-linux-aarch64.so.1:ro",
        "--bind", f"{work / 'outside-only'}:/outside-only",
        "--bind", f"{test}:/chroot-test.py:ro",
        "--bind", f"{root}:/",
        "--", "/usr/bin/python3", "/chroot-test.py",
    ], check=True, timeout=120)

    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--user", "0:0",
        "--bind", f"{root / 'usr'}:/usr",
        "--bind", f"{root / 'usr/lib'}:/lib",
        "--bind", f"{root / 'usr/lib64'}:/lib64",
        "--bind", f"{synthetic_test}:/chroot-synthetic.py:ro",
        "--", "/usr/bin/python3", "/chroot-synthetic.py",
    ], check=True, timeout=120)
