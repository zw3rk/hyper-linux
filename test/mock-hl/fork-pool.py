import os
import time


time.sleep(1)
data = bytearray(b"parent")
read_fd, write_fd = os.pipe()
pid = os.fork()
if pid == 0:
    os.close(read_fd)
    data[:] = b"child!"
    os.write(write_fd, data)
    os.close(write_fd)
    os._exit(17)
os.close(write_fd)
assert os.read(read_fd, 6) == b"child!"
assert os.read(read_fd, 1) == b""
os.close(read_fd)
assert os.waitpid(pid, 0) == (pid, 17 << 8)
assert data == b"parent"

children = []
for _ in range(6):
    pid = os.fork()
    if pid == 0:
        nested = os.fork()
        if nested == 0:
            os._exit(0)
        assert os.waitpid(nested, 0) == (nested, 0)
        time.sleep(4)
        os._exit(0)
    children.append(pid)
print("children-ready", flush=True)
for pid in children:
    assert os.waitpid(pid, 0) == (pid, 0)
print("pool-ok", flush=True)
