import os
import select
import signal
import time


class ChildExited(Exception):
    pass


def child_handler(signum, frame):
    raise ChildExited


signal.signal(signal.SIGCHLD, child_handler)
read_fd, write_fd = os.pipe()
pid = os.fork()
if pid == 0:
    os.close(read_fd)
    os.close(write_fd)
    time.sleep(0.2)
    os._exit(42)

try:
    select.select([read_fd], [], [], 3)
except ChildExited:
    pass
else:
    raise AssertionError("SIGCHLD did not interrupt select")
finally:
    os.close(read_fd)
    os.close(write_fd)

waited, status = os.waitpid(pid, 0)
assert waited == pid and os.waitstatus_to_exitcode(status) == 42

signal.signal(signal.SIGCHLD, signal.SIG_DFL)
children = []
for _ in range(12):
    pid = os.fork()
    if pid == 0:
        time.sleep(0.1)
        os._exit(0)
    children.append(pid)
remaining = set(children)
while remaining:
    pid, status = os.waitpid(-1, 0)
    assert pid in remaining and os.waitstatus_to_exitcode(status) == 0
    remaining.remove(pid)
start = time.monotonic()
for _ in range(10):
    pid = os.fork()
    if pid == 0:
        os._exit(0)
    waited, status = os.waitpid(-1, 0)
    assert waited == pid and os.waitstatus_to_exitcode(status) == 0
print(f"ten wait-any forks: {time.monotonic() - start:.3f}s")
print("child wakeup passed")
