import os
from pathlib import Path
import subprocess
import sys
import tempfile


if len(sys.argv) != 3:
    raise SystemExit("usage: run-account-files.py HL ALMALINUX_ROOT")

hl = os.path.abspath(sys.argv[1])
root = Path(sys.argv[2]).resolve()

with tempfile.TemporaryDirectory(prefix="hl-account-files-") as tmp:
    work = Path(tmp)
    etc = work / "etc"
    nested = work / "nested"
    var = work / "var"
    etc.mkdir()
    (nested / "etc").mkdir(parents=True)
    (var / "spool/mail").mkdir(parents=True)
    (var / "log").mkdir()
    (etc / "passwd").write_text("root:x:0:0:root:/root:/bin/sh\n")
    (etc / "group").write_text("root:x:0:\nexisting:x:42:\n")
    (etc / "gshadow").write_text("root:!::\nexisting:!::\n")
    (etc / "shadow").write_text("root:!:19000:0:99999:7:::\n")
    (etc / "nsswitch.conf").write_text("passwd: files\ngroup: files\nshadow: files\n")
    (etc / "login.defs").write_text("GID_MIN 1000\nGID_MAX 60000\n")
    (nested / "etc/group").write_text("nested:x:99:\n")
    (nested / "etc/passwd").write_text("nested:x:99:99::/:/bin/sh\n")

    cmd = [
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--user", "0:0", "--umask-dir", "0200", "--umask-file", "0600",
        "--bind", f"{etc}:/etc", "--bind", f"{nested}:/newroot",
        "--bind", f"{var}:/var",
        "--bind", f"{root}:/", "--",
    ]
    subprocess.run(cmd + ["/usr/bin/python3", "-c", """
import os
assert b'existing:x:42:' in open('/etc/group', 'rb').read()
assert open('/etc/passwd', 'rb').read() == b'root:x:0:0:root:/root:/bin/sh\\n'
os.chdir('/etc')
assert b'existing:x:42:' in open('group', 'rb').read()
pid = os.fork()
if pid == 0:
    os.execv('/usr/bin/python3', ['/usr/bin/python3', '-c',
        "assert b'existing:x:42:' in open('/etc/group', 'rb').read()"])
assert os.waitpid(pid, 0)[1] == 0
os.chroot('/newroot')
os.chdir('/')
assert open('/etc/group', 'rb').read() == b'nested:x:99:\\n'
assert open('/etc/passwd', 'rb').read().startswith(b'nested:')
"""], check=True, timeout=120)

    subprocess.run(cmd + ["/usr/sbin/groupadd", "mock", "-g", "61"],
                   check=True, timeout=120)
    assert "existing:x:42:" in (etc / "group").read_text()
    assert "mock:x:61:" in (etc / "group").read_text()
    result = subprocess.run(cmd + ["/usr/bin/getent", "group", "mock"],
                            check=True, capture_output=True, timeout=120)
    assert result.stdout.startswith(b"mock:x:61:"), result.stdout
    subprocess.run(cmd + ["/usr/sbin/useradd", "-u", "1000", "-g", "61",
                          "-d", "/builddir", "-M", "-N", "mockbuild"],
                   check=True, timeout=120)
    assert "mockbuild:x:1000:61:" in (etc / "passwd").read_text()

    separate = work / "separate-group"
    separate.write_text("separate:x:75:\n")
    file_bind_cmd = cmd[:-1] + ["--bind", f"{separate}:/etc/group", "--"]
    subprocess.run(file_bind_cmd + ["/usr/bin/python3", "-c",
                   "assert open('/etc/group').read() == 'separate:x:75:\\n'"],
                   check=True, timeout=120)

    (etc / "group").unlink()
    missing_test = cmd + ["/usr/bin/python3", "-c", """
try:
    open('/etc/group', 'rb')
except FileNotFoundError:
    pass
else:
    raise AssertionError('missing group file was substituted')
"""]
    subprocess.run(missing_test, check=True, timeout=120)
    (etc / "group").symlink_to("missing-group")
    subprocess.run(missing_test, check=True, timeout=120)

    subprocess.run([
        hl, "--fs-mode=rooted", "--isolated", "--sysroot", str(root),
        "--bind", f"{root / 'usr'}:/usr",
        "--bind", f"{root / 'usr/lib'}:/lib",
        "--bind", f"{root / 'usr/lib64'}:/lib64",
        "--", "/usr/bin/python3", "-c",
        "assert b'user:x:1000:' in open('/etc/group', 'rb').read()",
    ], check=True, timeout=120)
