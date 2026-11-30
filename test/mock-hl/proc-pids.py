import os


assert os.readlink(f"/proc/{os.getpid()}/exe") == os.readlink("/proc/self/exe")
assert os.path.isfile(f"/proc/{os.getpid()}/exe")
assert os.path.islink(f"/proc/{os.getpid()}/exe")
root = os.getpid()
pid = os.fork()
if pid == 0:
    child = os.getpid()
    assert child != root
    pid = os.fork()
    if pid == 0:
        assert os.getpid() not in (root, child)
        assert os.getppid() == child
        assert os.readlink(f"/proc/{child}/exe") == os.readlink("/proc/self/exe")
        os._exit(0)
    _, status = os.waitpid(pid, 0)
    os._exit(os.waitstatus_to_exitcode(status))
_, status = os.waitpid(pid, 0)
assert os.waitstatus_to_exitcode(status) == 0

read_fd, write_fd = os.pipe()
children = []
for _ in range(12):
    pid = os.fork()
    if pid == 0:
        os.close(write_fd)
        os.read(read_fd, 1)
        os._exit(0)
    children.append(pid)
os.close(read_fd)
assert len(set(children + [os.getpid()])) == len(children) + 1
for pid in children:
    assert os.readlink(f"/proc/{pid}/exe") == os.readlink("/proc/self/exe")
os.write(write_fd, b"x" * len(children))
os.close(write_fd)
for pid in children:
    _, status = os.waitpid(pid, 0)
    assert os.waitstatus_to_exitcode(status) == 0

try:
    os.readlink(f"/proc/{pid}/exe")
except FileNotFoundError:
    pass
else:
    raise AssertionError("exited process still has an executable")

ready_r, ready_w = os.pipe()
release_r, release_w = os.pipe()
os.set_inheritable(ready_w, True)
os.set_inheritable(release_r, True)
pid = os.fork()
if pid == 0:
    os.close(ready_r)
    os.close(release_w)
    os.execl("/bin/bash", "bash", "-c",
             f"printf x >&{ready_w}; read -r line <&{release_r}")
os.close(ready_w)
os.close(release_r)
assert os.read(ready_r, 1) == b"x"
assert os.path.basename(os.readlink(f"/proc/{pid}/exe")) == "bash"
os.write(release_w, b"done\n")
os.close(release_w)
os.close(ready_r)
_, status = os.waitpid(pid, 0)
assert os.waitstatus_to_exitcode(status) == 0

