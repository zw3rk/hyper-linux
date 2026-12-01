import errno
import os
import threading
import time

if os.environ.get("HL_TEST_FORK_POOL") not in (None, "0"):
    time.sleep(1)

def spawn_checks():
    read_fd, write_fd = os.pipe()
    pid = os.posix_spawn(
        "/bin/sh", ["sh", "-c", "read value; test \"$value\" = ready"],
        {"PATH": "/usr/bin:/bin"},
        file_actions=[
            (os.POSIX_SPAWN_CLOSE, write_fd),
            (os.POSIX_SPAWN_DUP2, read_fd, 0),
            (os.POSIX_SPAWN_CLOSE, read_fd),
        ],
    )
    os.close(read_fd)
    os.write(write_fd, b"ready\n")
    os.close(write_fd)
    assert os.waitpid(pid, 0) == (pid, 0)

    pid = os.posix_spawn("/spawn-test/short", ["short"], {})
    assert os.waitpid(pid, 0) == (pid, 0)

    pid = os.posix_spawn("/spawn-test/whitespace", ["whitespace"], {})
    assert os.waitpid(pid, 0) == (pid, 0)

    pid = os.posix_spawn(
        "/spawn-test/script",
        ["script", "first-argument", "second-argument"], {},
    )
    assert os.waitpid(pid, 0) == (pid, 0)

    try:
        os.posix_spawn("/no-such-executable", ["missing"], {})
    except FileNotFoundError as exc:
        assert exc.errno == errno.ENOENT
    else:
        raise AssertionError("posix_spawn did not report exec failure")


spawn_checks()
cwd = os.getcwd()
os.chdir("/spawn-test")
pid = os.posix_spawn(
    "/usr/bin/python3",
    ["python3", "-c",
     "import errno,os; "
     "assert open('nested/marker').read() == 'overlay'; "
     "exec(\"try:\\n open('nested/new', 'w')\\n"
     "except OSError as e:\\n assert e.errno in (errno.EROFS, errno.EACCES)\\n"
     "else:\\n raise AssertionError('read-only bind was writable')\")"],
    {},
)
assert os.waitpid(pid, 0) == (pid, 0)
os.chdir(cwd)
data = bytearray(b"aa")
read_fd, write_fd = os.pipe()
pid = os.fork()
if pid == 0:
    os.close(write_fd)
    os.read(read_fd, 1)
    if data != b"aa":
        os._exit(1)
    data[1] = ord("c")
    os._exit(0)
os.close(read_fd)
data[0] = ord("b")
os.write(write_fd, b"x")
os.close(write_fd)
assert os.waitpid(pid, 0) == (pid, 0)
assert data == b"ba"

pid = os.fork()
if pid == 0:
    spawn_checks()
    os._exit(0)
assert os.waitpid(pid, 0) == (pid, 0)

errors = []


def threaded_spawn():
    try:
        spawn_checks()
    except BaseException as exc:
        errors.append(exc)


threads = [threading.Thread(target=threaded_spawn) for _ in range(2)]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
assert not errors, errors

pid = os.posix_spawn(
    "/usr/bin/python3",
    ["python3", "-c",
     "import threading; t = threading.Thread(target=lambda: None); "
     "t.start(); t.join()"],
    {},
)
assert os.waitpid(pid, 0) == (pid, 0)
