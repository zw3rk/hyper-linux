import errno
import os


def expect_missing(path):
    try:
        os.stat(path)
    except FileNotFoundError:
        return
    raise AssertionError(f"{path} exists outside the new root")


os.chdir("/")
outer_fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY)
os.chroot("/target")
assert open("target/../marker", "rb").read() == b"target\n"
expect_missing("target/../outside-only")
try:
    os.getcwd()
    raise AssertionError("cwd outside chroot is reachable")
except FileNotFoundError:
    pass

os.chdir("/")
assert os.getcwd() == "/"
os.chroot("/")
assert open("/marker", "rb").read() == b"target\n"
assert open("/../marker", "rb").read() == b"target\n"
assert open("/absolute-link", "rb").read() == b"target\n"
assert open("/nested/marker", "rb").read() == b"nested\n"
assert open("/absolute-dir/marker", "rb").read() == b"child\n"
assert open("/relative-dir/marker", "rb").read() == b"child\n"
assert open("/chain-dir/marker", "rb").read() == b"child\n"
assert open("/nested-alias/marker", "rb").read() == b"nested\n"
assert os.readlink("/chain-dir/leaf-link") == "marker"
assert os.path.islink("/chain-dir/leaf-link")
try:
    os.stat("/loop-dir/marker")
except OSError as exc:
    assert exc.errno == errno.ELOOP, exc
else:
    raise AssertionError("interior symlink loop resolved")
with open("/chain-dir/new-file", "wb") as f:
    f.write(b"new\n")
assert open("/child-root/new-file", "rb").read() == b"new\n"
os.unlink("/chain-dir/leaf-link")
assert open("/child-root/marker", "rb").read() == b"child\n"
os.chdir("/child-root")
assert open("../marker", "rb").read() == b"target\n"
os.chdir("/")
expect_missing("/outside-only")
expect_missing("/lib64/ld-linux-aarch64.so.1")
assert os.access("/dev/null", os.F_OK)
assert os.readlink("/proc/self/exe")

with open("/created", "wb") as f:
    f.write(b"inside\n")

pid = os.fork()
if pid == 0:
    assert open("/marker", "rb").read() == b"target\n"
    os.execv("/bin/sh", ["/bin/sh", "-c", "exit 0"])
_, status = os.waitpid(pid, 0)
assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status

pid = os.fork()
if pid == 0:
    os.execv("/bin/script", ["/bin/script"])
_, status = os.waitpid(pid, 0)
assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status

target_fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY)
os.chroot("/child-root")
os.chdir("/")
assert open("/../marker", "rb").read() == b"child\n"
os.fchdir(target_fd)
os.chroot(".")
os.chdir("/")
assert open("/marker", "rb").read() == b"target\n"

os.fchdir(outer_fd)
os.chroot(".")
os.chdir("/")
assert open("/outside-only", "rb").read() == b"outer\n"
assert open("/target/created", "rb").read() == b"inside\n"

try:
    os.chroot("/missing")
except OSError as exc:
    assert exc.errno == errno.ENOENT, exc
else:
    raise AssertionError("chroot of a missing directory succeeded")

try:
    os.chroot("/outside-only")
except OSError as exc:
    assert exc.errno == errno.ENOTDIR, exc
else:
    raise AssertionError("chroot of a file succeeded")
