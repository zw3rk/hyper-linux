import os

os.chdir("/")
os.chroot("/target")
assert open("target/../marker", "rb").read() == b"target\n"
try:
    os.stat("target/../outside-only")
except FileNotFoundError:
    pass
else:
    raise AssertionError("relative traversal escaped the guest root")
