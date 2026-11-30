import ctypes
import errno
import os
import tempfile


def expect_errno(expected, operation):
    try:
        operation()
    except OSError as exc:
        assert exc.errno == expected, exc
    else:
        raise AssertionError(f"expected errno {expected}")


libc = ctypes.CDLL(None, use_errno=True)
for name in ("getxattr", "lgetxattr"):
    function = getattr(libc, name)
    function.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
                         ctypes.c_void_p, ctypes.c_size_t]
    function.restype = ctypes.c_ssize_t
libc.fgetxattr.argtypes = [ctypes.c_int, ctypes.c_char_p,
                         ctypes.c_void_p, ctypes.c_size_t]
libc.fgetxattr.restype = ctypes.c_ssize_t

with tempfile.TemporaryDirectory(prefix="hl-xattr-") as directory:
    path = os.path.join(directory, "file")
    link = os.path.join(directory, "link")
    with open(path, "wb") as file:
        file.write(b"data\n")
    directory_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    os.symlink("file", link)
    with open(path, "rb") as file:
        for target in (path, file.fileno()):
            expect_errno(errno.ENODATA,
                         lambda: os.getxattr(target, "security.selinux"))
            expect_errno(errno.ENODATA,
                         lambda: os.removexattr(target, "user.hl-missing"))
        expect_errno(errno.ENODATA, lambda: os.getxattr(
            link, "security.selinux", follow_symlinks=False))
        buffer = ctypes.create_string_buffer(256)
        for function, target in ((libc.getxattr, os.fsencode(path)),
                                 (libc.lgetxattr, os.fsencode(link)),
                                 (libc.fgetxattr, file.fileno())):
            assert function(target, b"security.selinux",
                            buffer, len(buffer)) == -1
            assert ctypes.get_errno() == errno.ENODATA, ctypes.get_errno()
        os.setxattr(path, "user.hl-test", b"value")
        assert os.getxattr(file.fileno(), "user.hl-test") == b"value"
        os.removexattr(file.fileno(), "user.hl-test")
        expect_errno(errno.ENODATA,
                     lambda: os.getxattr(path, "user.hl-test"))
    expect_errno(errno.ENOENT, lambda: os.getxattr(
        os.path.join(directory, "missing"), "security.selinux"))
    expect_errno(errno.EINVAL, lambda: os.getxattr(path, ""))
    os.unlink("link", dir_fd=directory_fd)
    os.unlink("file", dir_fd=directory_fd)
    os.close(directory_fd)

print("xattr errno regression passed")
