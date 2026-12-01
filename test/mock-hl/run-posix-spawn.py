import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


if len(sys.argv) != 3:
    raise SystemExit("usage: run-posix-spawn.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
pool = ["--fork-pool", os.environ["HL_TEST_FORK_POOL"]] if "HL_TEST_FORK_POOL" in os.environ else []
pool_enabled = bool(pool and pool[1] != "0")
env = os.environ.copy()
if pool_enabled:
    env["HL_TRACE"] = "fork"
root = Path(sys.argv[2]).resolve()
test = Path(__file__).with_name("posix-spawn.py").resolve()
with tempfile.TemporaryDirectory(prefix="hl-spawn-") as tmp:
    script = Path(tmp) / "script"
    script.write_text("#!/bin/sh\n"
                      'test "$1" = first-argument && test "$2" = second-argument\n')
    script.chmod(0o755)
    short = Path(tmp) / "short"
    short.write_text("#!/bin/sh\nexit 0\n")
    short.chmod(0o755)
    whitespace = Path(tmp) / "whitespace"
    whitespace.write_text("#!/bin/sh   \t\nexit 0\n")
    whitespace.chmod(0o755)
    (Path(tmp) / "nested").mkdir()
    overlay = Path(tmp) / "overlay"
    overlay.mkdir()
    (overlay / "marker").write_text("overlay")
    result = subprocess.run([
        hl, *pool, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{test}:/posix-spawn.py:ro", "--bind", f"{tmp}:/spawn-test",
        "--bind", f"{overlay}:/spawn-test/nested:ro",
        "--bind", f"{root}:/", "--", "/usr/bin/python3", "/posix-spawn.py",
    ], capture_output=True, timeout=60, env=env)
    if result.returncode:
        sys.stderr.buffer.write(result.stderr)
        raise subprocess.CalledProcessError(result.returncode, result.args)
    assert b"not an ELF file" not in result.stderr, result.stderr
    assert b"failed to read ELF header" not in result.stderr, result.stderr
    assert b"no-such-executable" not in result.stderr, result.stderr
    subprocess.run([
        hl, *pool, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{tmp}:/spawn-test", "--bind", f"{root}:/",
        "--", "/spawn-test/whitespace",
    ], check=True, timeout=60, capture_output=True, env=env)
    if pool_enabled:
        assert b"pool take host=" in result.stderr, result.stderr
    invalid = Path(tmp) / "invalid"
    invalid.write_bytes(b"not an ELF" * 8)
    result = subprocess.run([
        hl, *pool, "--fs-mode=rooted", "--isolated", "--bind", f"{invalid}:/invalid",
        "--", "/invalid",
    ], capture_output=True, timeout=60)
    assert result.returncode != 0
    assert b"not an ELF file" in result.stderr, result.stderr
    result = subprocess.run([
        hl, *pool, "--fs-mode=rooted", "--isolated", "--", "/no-such-executable",
    ], capture_output=True, timeout=60)
    assert result.returncode != 0
    assert b"No such file or directory" in result.stderr, result.stderr

    obj = Path(tmp) / "vfork.o"
    raw = Path(tmp) / "vfork.bin"
    elf = Path(tmp) / "vfork"
    assembly = Path(__file__).with_name("vfork-shared.S").resolve()
    for flags in ([], ["-DPRIVATE_VFORK"]):
        if pool_enabled:
            flags = [*flags, "-DWARM_POOL"]
        subprocess.run(["clang", "-c", *flags,
                        str(assembly), "-o", str(obj)], check=True)
        subprocess.run(["/opt/local/bin/gobjcopy", "-O", "binary",
                        str(obj), str(raw)], check=True)
        code = raw.read_bytes()
        ident = b"\x7fELF\x02\x01\x01" + bytes(9)
        header = struct.pack("<16sHHIQQQIHHHHHH", ident, 2, 183, 1, 0x401000,
                             64, 0, 0, 64, 56, 1, 0, 0, 0)
        segment = struct.pack("<IIQQQQQQ", 1, 7, 0, 0x400000, 0x400000,
                              0x1000 + len(code), 0x1000 + len(code), 0x1000)
        elf.write_bytes(header + segment +
                        bytes(0x1000 - len(header) - len(segment)) + code)
        result = subprocess.run([
            hl, *pool, "--fs-mode=rooted", "--isolated", "--bind", f"{elf}:/vfork",
            "--", "/vfork",
        ], check=True, timeout=60, capture_output=pool_enabled, env=env)
        if pool_enabled:
            assert b"pool take host=" in result.stderr, result.stderr
