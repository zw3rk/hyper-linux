import ctypes
import errno
import os
import subprocess
import sys


count = int(sys.argv[1])
assert os.sched_getaffinity(0) == set(range(count))
assert int(subprocess.check_output(["nproc"])) == count
assert int(subprocess.check_output(["nproc", "--all"])) == count

libc = ctypes.CDLL(None, use_errno=True)
mask_size = ((count + 63) // 64) * 8
mask = (ctypes.c_ubyte * (mask_size + 8))(*([0xff] * (mask_size + 8)))
result = libc.syscall(123, 0, mask_size + 8, ctypes.byref(mask))
assert result == mask_size, result
assert int.from_bytes(bytes(mask[:mask_size]), "little") == (1 << count) - 1
assert bytes(mask[mask_size:]) == bytes(8)
result = libc.syscall(123, 0, mask_size - 1, ctypes.byref(mask))
assert result == -1 and ctypes.get_errno() == errno.EINVAL
