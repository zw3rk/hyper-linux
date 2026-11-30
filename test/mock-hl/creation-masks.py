import os
import stat
import sys


def mode(path):
    return stat.S_IMODE(os.stat(path).st_mode)


expected_dir = int(sys.argv[1], 8)
expected_file = int(sys.argv[2], 8)
dir_mask = int(sys.argv[3], 8)
file_mask = int(sys.argv[4], 8)
os.umask(0o022)

if len(sys.argv) > 5:
    os.mkdir("/work/exec-dir", 0o555)
    fd = os.open("/work/exec-file", os.O_CREAT | os.O_WRONLY, 0o444)
    os.close(fd)
    assert mode("/work/exec-dir") == expected_dir
    assert mode("/work/exec-file") == expected_file
    sys.exit(0)

os.mkdir("/work/dir", 0o555)
assert mode("/work/dir") == expected_dir
fd = os.open("/work/file", os.O_CREAT | os.O_WRONLY, 0o444)
os.close(fd)
assert mode("/work/file") == expected_file
fd = os.open("/work/file", os.O_CREAT | os.O_RDONLY, 0o777)
os.close(fd)
assert mode("/work/file") == expected_file
os.mknod("/work/node", stat.S_IFREG | 0o444)
assert mode("/work/node") == expected_file

fd = os.open("/work/private", os.O_CREAT | os.O_WRONLY, 0)
os.close(fd)
assert mode("/work/private") == file_mask & ~0o022
if file_mask & 0o400:
    fd = os.open("/work/private", os.O_RDONLY)
    os.close(fd)
os.chmod("/work/private", 0)
assert mode("/work/private") == file_mask

pid = os.fork()
if pid == 0:
    os.mkdir("/work/fork-dir", 0o555)
    assert mode("/work/fork-dir") == expected_dir
    fd = os.open("/work/fork-file", os.O_CREAT | os.O_WRONLY, 0o444)
    os.close(fd)
    assert mode("/work/fork-file") == expected_file
    os.execv("/usr/bin/python3", [
        "/usr/bin/python3", "/creation-masks.py", *sys.argv[1:5], "child"
    ])
_, status = os.waitpid(pid, 0)
assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status

os.chmod("/work/dir", 0o555)
assert mode("/work/dir") == 0o555 | dir_mask
fd = os.open("/work/dir", os.O_RDONLY | os.O_DIRECTORY)
os.fchmod(fd, 0o500)
os.close(fd)
assert mode("/work/dir") == 0o500 | dir_mask
os.chmod("/work/file", 0o444)
assert mode("/work/file") == 0o444 | file_mask
fd = os.open("/work/file", os.O_RDONLY)
os.fchmod(fd, 0o400)
os.close(fd)
assert mode("/work/file") == 0o400 | file_mask

os.chmod("/work/zero-file", 0o400)
assert mode("/work/zero-file") == 0o400 | file_mask
os.chmod("/work/zero-dir", 0o500)
assert mode("/work/zero-dir") == 0o500 | dir_mask
os.symlink("/work/file", "/work/link")
os.chmod("/work/link", 0o444)
assert mode("/work/file") == 0o444 | file_mask
os.mkfifo("/work/fifo", 0o600)
os.chmod("/work/fifo", 0o400)
assert mode("/work/fifo") == 0o400

fd = os.open("/work", os.O_RDONLY | os.O_DIRECTORY)
os.chmod("file", 0o444, dir_fd=fd)
os.close(fd)
assert mode("/work/file") == 0o444 | file_mask
