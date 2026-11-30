import os


root_fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY)
os.chroot("/usr")
os.chdir("/")
assert os.path.exists("/bin/python3")
os.fchdir(root_fd)
os.chroot(".")
os.chdir("/")
assert os.path.exists("/usr/bin/python3")
