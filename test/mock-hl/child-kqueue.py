import os
import signal


def gated_child(status):
    reader, writer = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(writer)
        os.read(reader, 1)
        os._exit(status)
    os.close(reader)
    return pid, writer


signal.signal(signal.SIGCHLD, signal.SIG_DFL)
pid, writer = gated_child(37)
assert os.waitpid(-1, os.WNOHANG) == (0, 0)
assert os.waitid(os.P_ALL, 0, os.WEXITED | os.WNOHANG) is None
os.write(writer, b"x")
os.close(writer)
for _ in range(2):
    info = os.waitid(os.P_ALL, 0, os.WEXITED | os.WNOWAIT)
    assert info.si_pid == pid and info.si_status == 37, info
waited, status = os.waitpid(-1, 0)
assert waited == pid and os.waitstatus_to_exitcode(status) == 37

for code in range(72):
    pid = os.fork()
    if pid == 0:
        os._exit(code)
    waited, status = os.waitpid(-1, 0)
    assert waited == pid and os.waitstatus_to_exitcode(status) == code

children = {}
for code in range(16):
    pid = os.fork()
    if pid == 0:
        os._exit(code)
    children[pid] = code
while children:
    waited, status, usage = os.wait4(-1, 0)
    assert os.waitstatus_to_exitcode(status) == children.pop(waited)
    assert usage.ru_utime + usage.ru_stime > 0, usage

print("kqueue child lifecycle passed")
