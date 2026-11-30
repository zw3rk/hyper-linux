/* fork_ipc.c — Fork/clone IPC for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Implements clone via posix_spawn + IPC state transfer. macOS HVF allows
 * only one VM per process, so fork spawns a new hl process and serializes
 * the full VM state (registers, memory, FDs) over a socketpair.
 */
#include "fork_ipc.h"
#include "device.h"   /* hl_device_node_index/by_index */
#include "syscall_proc.h"    /* proc_get_pid, proc_set_identity, proc_alloc_pid, proc_register_child, proc_mark_child_exited, proc_set_shim, proc_get_shim_blob, proc_get_shim_size, proc_init */
#include "syscall_internal.h" /* fd_table, FD_TABLE_SIZE */
#include "syscall.h"         /* syscall_init, FD_CLOSED, FD_STDIO, etc. */
#include "syscall_signal.h"  /* signal_get_state, signal_set_state, signal_state_t */
#include "syscall_poll.h"    /* wakeup_pipe_signal */
#include "hv_util.h"         /* HV_CHECK, SCTLR_* constants */
#include "guest.h"           /* guest_t, guest_init, guest_destroy, guest_get_used_regions, etc. */
#include "thread.h"          /* thread_alloc, thread_alloc_sp_el1, current_thread */
#include "vdso.h"            /* vdso_build, vdso_publisher_start/stop */
#include "syscall_shm.h"     /* hl_shm_fork_export/import */
#include "futex.h"           /* futex_wake_one */
#include "fd_object.h"
#include "flock_ns.h"
#include "audio_oss.h"
#include "audio.h"           /* hl_audio_backend_name */
#include "vfs.h"
#include "trace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/spawn.h>          /* POSIX_SPAWN_CLOEXEC_DEFAULT (macOS extension) */
#include <sys/mman.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <dirent.h>             /* fdopendir, for DIR* reconstruction in child */
#include <sys/wait.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <time.h>

static int vfork_notify_fd = -1;
static int vfork_shared = 0;
int hl_fork_pool_size = -1;
static hv_vcpu_t pool_vcpu;
static hv_vcpu_exit_t *pool_vexit;
static int pool_vcpu_ready;

static int fork_clone_backing(int fd) {
    char dir[] = "/tmp/hl-fork-XXXXXX";
    if (!mkdtemp(dir)) return -1;
    char path[sizeof(dir) + 8];
    snprintf(path, sizeof(path), "%s/clone", dir);
    int result = -1;
    if (fclonefileat(fd, AT_FDCWD, path, 0) == 0) {
        result = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (unlink(path) < 0)
            fprintf(stderr, "hl: failed to remove fork snapshot %s: %s\n",
                    path, strerror(errno));
    }
    if (rmdir(dir) < 0)
        fprintf(stderr, "hl: failed to remove fork snapshot dir %s: %s\n",
                dir, strerror(errno));
    return result;
}

int fork_vfork_detach(guest_t *g) {
    if (vfork_notify_fd < 0) return 0;
    if (vfork_shared && guest_detach_vfork(g) < 0) return -1;
    close(vfork_notify_fd);
    vfork_notify_fd = -1;
    vfork_shared = 0;
    return 0;
}

/* ---------- IPC Protocol for fork ---------- */

/* Magic values for IPC frame delimiters */
#define IPC_MAGIC_HEADER  0x484C464BU  /* "HLFK" */
#define IPC_MAGIC_SENTINEL 0x484C4F4BU /* "HLOK" */
#define IPC_VERSION       11 /* v11: compact vfork VFS snapshot */
#define IPC_FD_HAS_OBJECT 1            /* ipc_fd_entry_t.pad: synthetic open-file follows */
#define IPC_FD_RECREATE_EPOLL 2        /* ipc_fd_entry_t.pad: epoll state follows */

/* IPC header: sent first over socketpair */
typedef struct {
    uint32_t magic;
    uint32_t version;        /* Protocol version for forward compatibility */
    uint32_t ipa_bits;       /* IPA width for HVF VM (e.g., 36, 40, 48) */
    uint32_t has_shm;        /* 1: private snapshot, 2: shared vfork backing */
    int64_t  child_pid;
    int64_t  parent_pid;
    /* Guest state */
    uint64_t guest_size;     /* IPA-derived address space size (child must match) */
    uint64_t brk_base;
    uint64_t brk_current;
    uint64_t stack_base;     /* Dynamic stack position (v4+) */
    uint64_t stack_top;      /* Dynamic stack top */
    uint64_t mmap_next;
    uint64_t mmap_end;
    uint64_t pt_pool_next;
    uint64_t ttbr0;
    /* Rosetta state (v3+) */
    uint32_t is_rosetta;     /* Non-zero when running x86_64 via rosetta */
    uint32_t vfork;
    uint64_t ttbr1;          /* TTBR1 value for kernel VA page tables */
    uint64_t kbuf_gpa;       /* GPA of kernel VA buffer in primary region */
    uint64_t mmap_rx_next;   /* RX mmap high-water mark */
    uint64_t mmap_rx_end;    /* Current RX mmap limit */
    /* Rosetta placement (survives guest_reset for execve re-setup) */
    uint64_t rosetta_guest_base; /* GPA in primary buffer where rosetta is loaded */
    uint64_t rosetta_va_base;    /* High VA start (e.g. 0x800000000000) */
    uint64_t rosetta_size;       /* 2MB-aligned total rosetta span */
} ipc_header_t;

/* IPC register state */
typedef struct {
    uint64_t elr_el1;
    uint64_t sp_el0;
    uint64_t spsr_el1;
    uint64_t vbar_el1;
    uint64_t ttbr0_el1;
    uint64_t sctlr_el1;
    uint64_t tcr_el1;
    uint64_t mair_el1;
    uint64_t cpacr_el1;
    uint64_t tpidr_el0;
    uint64_t sp_el1;
    uint64_t ttbr1_el1;  /* Kernel VA page tables (rosetta mode) */
    uint64_t x[31];
} ipc_registers_t;

/* IPC memory region header */
typedef struct {
    uint64_t offset;
    uint64_t size;
} ipc_region_header_t;

/* IPC FD entry */
typedef struct {
    int32_t guest_fd;
    int32_t type;
    int32_t linux_flags;
    int32_t pad;
} ipc_fd_entry_t;

typedef struct {
    int32_t epfd;
    uint32_t num_regs;
} ipc_epoll_header_t;

/* ---------- IPC I/O helpers ---------- */

/* Write exactly len bytes to fd (retry on EINTR/short writes) */
static int ipc_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

/* Read exactly len bytes from fd (retry on EINTR/short reads) */
static int ipc_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

/* Darwin rejects kqueue descriptors in SCM_RIGHTS messages.  Send their
 * semantic state separately so the child can create a fresh kqueue and replay
 * the inherited Linux epoll interest list against its received descriptors. */
static int send_epoll_states(int sock, const ipc_fd_entry_t *fd_entries,
                             uint32_t num_fds) {
    uint32_t num_epolls = 0;
    for (uint32_t i = 0; i < num_fds; i++) {
        if (fd_entries[i].type == FD_EPOLL &&
            (fd_entries[i].pad & IPC_FD_RECREATE_EPOLL))
            num_epolls++;
    }
    if (ipc_write_all(sock, &num_epolls, sizeof(num_epolls)) < 0)
        return -1;
    if (num_epolls == 0) return 0;

    hl_epoll_fork_reg_t *regs =
        calloc(FD_TABLE_SIZE, sizeof(*regs));
    if (!regs) return -1;

    int result = 0;
    for (uint32_t i = 0; i < num_fds; i++) {
        if (fd_entries[i].type != FD_EPOLL ||
            !(fd_entries[i].pad & IPC_FD_RECREATE_EPOLL))
            continue;

        int nregs = hl_epoll_fork_export(fd_entries[i].guest_fd, regs,
                                         FD_TABLE_SIZE);
        if (nregs < 0) {
            result = -1;
            break;
        }
        ipc_epoll_header_t header = {
            .epfd = fd_entries[i].guest_fd,
            .num_regs = (uint32_t)nregs,
        };
        if (ipc_write_all(sock, &header, sizeof(header)) < 0 ||
            (nregs > 0 && ipc_write_all(sock, regs,
                                        (size_t)nregs * sizeof(*regs)) < 0)) {
            result = -1;
            break;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "export epoll gfd=%d registrations=%d",
                     header.epfd, nregs);
    }

    free(regs);
    return result;
}

static int receive_epoll_states(int sock) {
    uint32_t num_epolls = 0;
    if (ipc_read_all(sock, &num_epolls, sizeof(num_epolls)) < 0 ||
        num_epolls > FD_TABLE_SIZE)
        return -1;
    if (num_epolls == 0) return 0;

    hl_epoll_fork_reg_t *regs =
        calloc(FD_TABLE_SIZE, sizeof(*regs));
    if (!regs) return -1;

    int result = 0;
    for (uint32_t i = 0; i < num_epolls; i++) {
        ipc_epoll_header_t header;
        if (ipc_read_all(sock, &header, sizeof(header)) < 0 ||
            header.epfd < 0 || header.epfd >= FD_TABLE_SIZE ||
            header.num_regs > FD_TABLE_SIZE ||
            (header.num_regs > 0 &&
             ipc_read_all(sock, regs,
                          (size_t)header.num_regs * sizeof(*regs)) < 0) ||
            hl_epoll_fork_import(header.epfd, regs,
                                 (int)header.num_regs) < 0) {
            result = -1;
            break;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "import epoll gfd=%d registrations=%u",
                     header.epfd, header.num_regs);
    }

    free(regs);
    return result;
}

/* Send file descriptors via SCM_RIGHTS ancillary message */
static int send_fds(int sock, const int *fds, int count) {
    if (count <= 0) return 0;

    /* Send the count first as regular data */
    char dummy = 'F';
    struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };

    size_t cmsg_size = CMSG_SPACE(count * sizeof(int));
    uint8_t *cmsg_buf = calloc(1, cmsg_size);
    if (!cmsg_buf) return -1;

    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = cmsg_size;

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
    memcpy(CMSG_DATA(cmsg), fds, count * sizeof(int));

    ssize_t ret = sendmsg(sock, &msg, 0);
    free(cmsg_buf);
    return ret < 0 ? -1 : 0;
}

/* Receive file descriptors via SCM_RIGHTS ancillary message */
static int recv_fds(int sock, int *fds, int max_count, int *out_count) {
    char dummy;
    struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };

    size_t cmsg_size = CMSG_SPACE(max_count * sizeof(int));
    uint8_t *cmsg_buf = calloc(1, cmsg_size);
    if (!cmsg_buf) return -1;

    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = cmsg_size;

    ssize_t ret = recvmsg(sock, &msg, 0);
    if (ret < 0) {
        free(cmsg_buf);
        return -1;
    }

    *out_count = 0;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg && cmsg->cmsg_level == SOL_SOCKET &&
        cmsg->cmsg_type == SCM_RIGHTS) {
        if (cmsg->cmsg_len < CMSG_LEN(0)) {
            free(cmsg_buf);
            return -1;  /* malformed cmsg */
        }
        int n = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        if (n > max_count) n = max_count;
        memcpy(fds, CMSG_DATA(cmsg), n * sizeof(int));
        *out_count = n;
    }

    free(cmsg_buf);
    return 0;
}

static int spawn_fork_child(int ipc_fd, int verbose, int worker,
                            uint32_t ipa, pid_t *pid) {
    char self_path[LINUX_PATH_MAX];
    uint32_t path_len = sizeof(self_path);
    if (_NSGetExecutablePath(self_path, &path_len) != 0) return ENAMETOOLONG;
    char fd_str[32], pool_str[16], registry_str[32], ipa_str[16];
    char timeout_str[16], dir_str[8], file_str[8], user_str[32];
    char maps[64][48];
    snprintf(fd_str, sizeof(fd_str), "%d", ipc_fd);
    snprintf(pool_str, sizeof(pool_str), "%d", hl_fork_pool_size);
    snprintf(registry_str, sizeof(registry_str), "%d", proc_registry_fd());
    snprintf(ipa_str, sizeof(ipa_str), "%u", ipa);
    char *args[148];
    int n = 0, nmaps = 0;
    args[n++] = self_path;
    if (verbose) args[n++] = "--verbose";
    args[n++] = "--audio-backend";
    args[n++] = (char *)hl_audio_backend_name();
    if (hl_watchdog_timeout_sec > 0) {
        snprintf(timeout_str, sizeof(timeout_str), "%d", hl_watchdog_timeout_sec);
        args[n++] = "--timeout"; args[n++] = timeout_str;
    }
    if (hl_umask_dir) {
        snprintf(dir_str, sizeof(dir_str), "%03o", hl_umask_dir);
        args[n++] = "--umask-dir"; args[n++] = dir_str;
    }
    if (hl_umask_file) {
        snprintf(file_str, sizeof(file_str), "%03o", hl_umask_file);
        args[n++] = "--umask-file"; args[n++] = file_str;
    }
    if (hl_id_user_set()) {
        snprintf(user_str, sizeof(user_str), "%u:%u",
                 hl_id_guest_uid(), hl_id_guest_gid());
        args[n++] = "--user"; args[n++] = user_str;
    }
    for (int kind = 0; kind < 2; kind++) {
        int count = kind ? hl_id_gid_map_count() : hl_id_uid_map_count();
        for (int i = 0; i < count; i++) {
            hl_id_map_t m;
            int rc = kind ? hl_id_gid_map_get(i, &m) : hl_id_uid_map_get(i, &m);
            if (rc < 0) continue;
            if (nmaps >= 64 || n + 2 >= 138) return E2BIG;
            snprintf(maps[nmaps], sizeof(maps[nmaps]), "%u:%u:%u:%u",
                     m.host_start, m.guest_start, m.host_count, m.guest_count);
            args[n++] = kind ? "--map-gid" : "--map-uid";
            args[n++] = maps[nmaps++];
        }
    }
    args[n++] = "--fork-pool"; args[n++] = pool_str;
    if (worker) {
        args[n++] = "--fork-pool-worker";
        args[n++] = registry_str; args[n++] = ipa_str;
    }
    args[n++] = "--fork-child"; args[n++] = fd_str; args[n] = NULL;

    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;
    int rc = posix_spawnattr_init(&attr);
    if (rc) return rc;
    rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    if (rc) { posix_spawnattr_destroy(&attr); return rc; }
    rc = posix_spawn_file_actions_init(&actions);
    if (rc) { posix_spawnattr_destroy(&attr); return rc; }
    if (worker) {
        for (int i = 0; i < 3 && !rc; i++)
            rc = posix_spawn_file_actions_addopen(&actions, i, "/dev/null",
                                                  i ? O_WRONLY : O_RDONLY, 0);
        if (!rc) rc = posix_spawn_file_actions_addinherit_np(&actions,
                                                             proc_registry_fd());
    } else {
        for (int i = 0; i < 3 && !rc; i++)
            rc = posix_spawn_file_actions_addinherit_np(&actions, i);
    }
    if (!rc) rc = posix_spawn_file_actions_addinherit_np(&actions, ipc_fd);
    extern char **environ;
    if (!rc) rc = posix_spawn(pid, self_path, &actions, &attr, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    return rc;
}

int fork_pool_worker(int ipc_fd, int registry_fd, uint32_t ipa_bits) {
    if (!hl_fork_pool_size || !ipa_bits || ipc_fd < 3 || registry_fd < 3 ||
        proc_registry_attach(registry_fd) < 0) return -1;
    int slot = proc_pool_claim(hl_fork_pool_size);
    if (slot < 0) {
        char reply = slot == -2 ? 'F' : 'E';
        ipc_write_all(ipc_fd, &reply, 1);
        return -1;
    }
    char reply = 'E';
    if (guest_precreate_vm(ipa_bits) < 0 ||
        hv_vcpu_create(&pool_vcpu, &pool_vexit, NULL) != HV_SUCCESS)
        goto failed;
    pool_vcpu_ready = 1;
    reply = 'R';
    if (ipc_write_all(ipc_fd, &reply, 1) < 0) goto failed;
    char activate;
    if (ipc_read_all(ipc_fd, &activate, 1) < 0 || activate != 'A')
        goto failed;
    if (proc_pool_release(slot) < 0) return -1;
    int fds[3], count = 0;
    if (recv_fds(ipc_fd, fds, 3, &count) < 0 || count != 3) return -1;
    for (int i = 0; i < 3; i++) {
        if (dup2(fds[i], i) < 0) return -1;
        close(fds[i]);
    }
    return 0;
failed:
    if (reply == 'E') ipc_write_all(ipc_fd, &reply, 1);
    proc_pool_release(slot);
    return -1;
}

typedef struct { pid_t pid; int fd; } pool_entry_t;
static pool_entry_t pool_entries[HL_FORK_POOL_MAX];
static int pool_count;
static uint32_t pool_ipa;
static int pool_verbose;
static int pool_started;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_cond = PTHREAD_COND_INITIALIZER;

static void *fork_pool_refill(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&pool_lock);
        for (int i = 0; i < pool_count;) {
            int status;
            pid_t r = waitpid(pool_entries[i].pid, &status, WNOHANG);
            if (r == pool_entries[i].pid || (r < 0 && errno == ECHILD)) {
                close(pool_entries[i].fd);
                pool_entries[i] = pool_entries[--pool_count];
            } else {
                if (r < 0 && errno != EINTR)
                    fprintf(stderr, "hl: fork pool wait failed: %s\n",
                            strerror(errno));
                i++;
            }
        }
        int local_limit = (hl_fork_pool_size + 1) / 2;
        int room = pool_count < local_limit;
        pthread_mutex_unlock(&pool_lock);
        int capacity = room ? proc_pool_has_capacity(hl_fork_pool_size) : 0;
        if (capacity < 0) {
            fprintf(stderr, "hl: fork pool accounting failed: %s\n", strerror(errno));
            capacity = 0;
        }
        if (capacity) {
            int sockets[2];
            pid_t pid;
            int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
            if (rc == 0) {
                rc = spawn_fork_child(sockets[1], pool_verbose, 1, pool_ipa, &pid);
                close(sockets[1]);
                if (!rc) {
                    char reply;
                    int got = ipc_read_all(sockets[0], &reply, 1);
                    if (!got && reply == 'R') {
                        pthread_mutex_lock(&pool_lock);
                        pool_entries[pool_count++] = (pool_entry_t){pid, sockets[0]};
                        pthread_mutex_unlock(&pool_lock);
                        if (hl_trace_on(HL_TRACE_FORK))
                            hl_trace(HL_TRACE_FORK, "pool ready host=%d", pid);
                        continue;
                    }
                    if (got || reply != 'F')
                        fprintf(stderr, "hl: fork pool worker initialization failed\n");
                    close(sockets[0]);
                    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
                } else {
                    fprintf(stderr, "hl: fork pool spawn failed: %s\n", strerror(rc));
                    close(sockets[0]);
                }
            } else {
                fprintf(stderr, "hl: fork pool socketpair failed: %s\n", strerror(errno));
            }
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec++;
        pthread_mutex_lock(&pool_lock);
        pthread_cond_timedwait(&pool_cond, &pool_lock, &until);
        pthread_mutex_unlock(&pool_lock);
    }
}

void fork_pool_start(uint32_t ipa_bits, int verbose) {
    if (!hl_fork_pool_size) return;
    pthread_mutex_lock(&pool_lock);
    if (pool_started) {
        pthread_mutex_unlock(&pool_lock);
        return;
    }
    pool_started = 1;
    pool_ipa = ipa_bits;
    pool_verbose = verbose;
    pthread_t thread;
    int rc = pthread_create(&thread, NULL, fork_pool_refill, NULL);
    if (rc) {
        fprintf(stderr, "hl: fork pool thread failed: %s\n", strerror(rc));
        pthread_mutex_unlock(&pool_lock);
        return;
    }
    pthread_detach(thread);
    pthread_mutex_unlock(&pool_lock);
}

static int fork_pool_take(pid_t *pid, int *fd) {
    pthread_mutex_lock(&pool_lock);
    while (pool_count) {
        pool_entry_t *last = &pool_entries[pool_count - 1];
        int status;
        pid_t r = waitpid(last->pid, &status, WNOHANG);
        if (r == 0) break;
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno != ECHILD) {
            fprintf(stderr, "hl: fork pool wait failed: %s\n", strerror(errno));
            pthread_mutex_unlock(&pool_lock);
            return 0;
        }
        close(last->fd);
        pool_count--;
    }
    if (!pool_count) {
        pthread_cond_signal(&pool_cond);
        pthread_mutex_unlock(&pool_lock);
        return 0;
    }
    pool_entry_t entry = pool_entries[--pool_count];
    pthread_cond_signal(&pool_cond);
    pthread_mutex_unlock(&pool_lock);
    char activate = 'A';
    int stdio_fds[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    if (ipc_write_all(entry.fd, &activate, 1) < 0 ||
        send_fds(entry.fd, stdio_fds, 3) < 0) {
        fprintf(stderr, "hl: fork pool activation failed: %s\n", strerror(errno));
        close(entry.fd);
        while (waitpid(entry.pid, NULL, 0) < 0 && errno == EINTR) {}
        return 0;
    }
    *pid = entry.pid;
    *fd = entry.fd;
    if (hl_trace_on(HL_TRACE_FORK))
        hl_trace(HL_TRACE_FORK, "pool take host=%d", entry.pid);
    return 1;
}

/* ---------- fork_child_main ---------- */

int fork_child_main(int ipc_fd, int verbose, int timeout_sec) {
    /* Step 1: Read IPC header */
    ipc_header_t hdr;
    if (ipc_read_all(ipc_fd, &hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read header\n");
        return 1;
    }
    if (hdr.magic != IPC_MAGIC_HEADER) {
        fprintf(stderr, "hl: fork-child: bad magic 0x%x\n", hdr.magic);
        return 1;
    }
    if (hdr.version != IPC_VERSION) {
        fprintf(stderr, "hl: fork-child: IPC version mismatch "
                "(got %u, expected %u)\n", hdr.version, IPC_VERSION);
        return 1;
    }

    if (verbose)
        fprintf(stderr, "hl: fork-child: pid=%lld ppid=%lld\n",
                (long long)hdr.child_pid, (long long)hdr.parent_pid);

    int registry_fd = -1, registry_count = 0;
    if (recv_fds(ipc_fd, &registry_fd, 1, &registry_count) < 0 ||
        registry_count != 1 || proc_registry_attach(registry_fd) < 0) {
        fprintf(stderr, "hl: fork-child: failed to attach process registry\n");
        if (registry_fd >= 0) close(registry_fd);
        return 1;
    }

    /* Set process identity via accessor (static state lives in syscall_proc.c) */
    proc_set_identity(hdr.child_pid, hdr.parent_pid);

    /* Step 2: Create guest VM — COW path (shm) or legacy path (region copy) */
    guest_t g;

    if (hdr.has_shm) {
        /* Receive either a cloned fork backing or shared vfork backing. */
        int shm_fd = -1;
        int shm_count = 0;
        if (recv_fds(ipc_fd, &shm_fd, 1, &shm_count) < 0 || shm_count != 1) {
            fprintf(stderr, "hl: fork-child: failed to receive shm fd\n");
            close(ipc_fd);
            return 1;
        }
        if (guest_init_from_shm(&g, shm_fd, hdr.guest_size, hdr.ipa_bits,
                                1) < 0) {
            fprintf(stderr, "hl: fork-child: guest_init_from_shm failed\n");
            close(ipc_fd);
            return 1;
        }
        if (verbose)
            fprintf(stderr, "hl: fork-child: file-backed %s\n",
                    hdr.has_shm == 2 ? "vfork" : "fork");
    } else {
        /* Legacy path: allocate fresh guest memory and receive regions */
        if (guest_init(&g, hdr.guest_size, hdr.ipa_bits, (int)hdr.is_rosetta) < 0) {
            fprintf(stderr, "hl: fork-child: failed to init guest\n");
            close(ipc_fd);
            return 1;
        }
    }

    /* Restore guest allocation state */
    g.brk_base = hdr.brk_base;
    g.brk_current = hdr.brk_current;
    g.stack_base = hdr.stack_base;
    g.stack_top = hdr.stack_top;
    g.mmap_next = hdr.mmap_next;
    g.mmap_end = hdr.mmap_end;
    g.pt_pool_next = hdr.pt_pool_next;
    g.ttbr0 = hdr.ttbr0;

    /* Restore rosetta state */
    g.is_rosetta = (int)hdr.is_rosetta;
    g.ttbr1 = hdr.ttbr1;
    g.kbuf_gpa = hdr.kbuf_gpa;
    g.mmap_rx_next = hdr.mmap_rx_next;
    g.mmap_rx_end = hdr.mmap_rx_end;
    g.rosetta_guest_base = hdr.rosetta_guest_base;
    g.rosetta_va_base    = hdr.rosetta_va_base;
    g.rosetta_size       = hdr.rosetta_size;
    g.verbose            = verbose;
    if (g.kbuf_gpa != 0)
        g.kbuf_base = (uint8_t *)g.host_base + g.kbuf_gpa;

    /* Step 3: Read registers */
    ipc_registers_t regs;
    if (ipc_read_all(ipc_fd, &regs, sizeof(regs)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read registers\n");
        guest_destroy(&g);
        return 1;
    }

    /* Step 4: Read memory regions (0 regions in COW path) */
    uint32_t num_regions;
    if (ipc_read_all(ipc_fd, &num_regions, sizeof(num_regions)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read region count\n");
        guest_destroy(&g);
        return 1;
    }

    if (verbose && num_regions > 0)
        fprintf(stderr, "hl: fork-child: receiving %u memory regions\n",
                num_regions);

    for (uint32_t i = 0; i < num_regions; i++) {
        ipc_region_header_t rhdr;
        if (ipc_read_all(ipc_fd, &rhdr, sizeof(rhdr)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read region header\n");
            guest_destroy(&g);
            return 1;
        }

        if (rhdr.offset > g.guest_size ||
            rhdr.size > g.guest_size - rhdr.offset) {
            fprintf(stderr, "hl: fork-child: region out of bounds\n");
            guest_destroy(&g);
            return 1;
        }

        /* Read region data in chunks */
        uint8_t *dst = (uint8_t *)g.host_base + rhdr.offset;
        size_t remaining = rhdr.size;
        while (remaining > 0) {
            size_t chunk = remaining > ((size_t)1024 * 1024) ? ((size_t)1024 * 1024) : remaining;
            if (ipc_read_all(ipc_fd, dst, chunk) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read region data\n");
                guest_destroy(&g);
                return 1;
            }
            dst += chunk;
            remaining -= chunk;
        }

        if (verbose)
            fprintf(stderr, "hl: fork-child: region %u: offset=0x%llx size=0x%llx\n",
                    i, (unsigned long long)rhdr.offset,
                    (unsigned long long)rhdr.size);
    }

    /* Step 5: Read FD table */
    uint32_t num_fds;
    if (ipc_read_all(ipc_fd, &num_fds, sizeof(num_fds)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read fd count\n");
        guest_destroy(&g);
        return 1;
    }

    /* Initialize our FD table and reset mmap gap-finder hints
     * (parent's gap hints are stale for the child's allocator). */
    syscall_init();
    mmap_reset_hints();

    /* Validate num_fds to prevent integer overflow in multiplication
     * and allocation of unreasonably large buffers from malformed IPC. */
    if (num_fds > FD_TABLE_SIZE) {
        fprintf(stderr, "hl: fork-child: num_fds %u exceeds FD_TABLE_SIZE\n",
                num_fds);
        guest_destroy(&g);
        return 1;
    }

    if (num_fds > 0) {
        ipc_fd_entry_t *fd_entries = calloc(num_fds, sizeof(ipc_fd_entry_t));
        if (!fd_entries) {
            guest_destroy(&g);
            return 1;
        }

        if (ipc_read_all(ipc_fd, fd_entries, num_fds * sizeof(ipc_fd_entry_t)) < 0) {
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        /* Receive host FDs via SCM_RIGHTS */
        int *host_fds = calloc(num_fds, sizeof(int));
        if (!host_fds) {
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        int received_count = 0;
        if (recv_fds(ipc_fd, host_fds, (int)num_fds, &received_count) < 0) {
            fprintf(stderr, "hl: fork-child: failed to receive fds\n");
            free(host_fds);
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        if (received_count != (int)num_fds) {
            fprintf(stderr, "hl: fork-child: fd count mismatch: "
                    "received %d, expected %u\n",
                    received_count, num_fds);
            for (int fi = 0; fi < received_count; fi++)
                close(host_fds[fi]);
            free(host_fds);
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        /* Populate fd_table.  Parent sends fd_entries and host_fds in
         * 1:1 correspondence — each entry at index i has its host FD
         * at host_fds[i] (STDIO entries include their FD too, but we
         * use the child's existing stdio instead).
         * IPC_FD_HAS_OBJECT / IPC_FD_RECREATE_EPOLL mark placeholders whose
         * process-local host state is recreated after SCM_RIGHTS. */
        for (uint32_t i = 0; i < num_fds; i++) {
            int gfd = fd_entries[i].guest_fd;
            if (gfd < 0 || gfd >= FD_TABLE_SIZE) continue;

            if (fd_entries[i].type == FD_STDIO) {
                /* stdio fds are already set up by syscall_init.
                 * Close the received fd — SCM_RIGHTS created a new fd
                 * in the child, but we use the child's own stdio. */
                if ((int)i < received_count)
                    close(host_fds[i]);
                fd_table[gfd].linux_flags = fd_entries[i].linux_flags;
            } else if ((int)i < received_count) {
                int recreate_object =
                    fd_entries[i].type != FD_DEVICE &&
                    (fd_entries[i].pad & IPC_FD_HAS_OBJECT);
                int recreate_epoll =
                    fd_entries[i].type == FD_EPOLL &&
                    (fd_entries[i].pad & IPC_FD_RECREATE_EPOLL);
                if (recreate_object || recreate_epoll) {
                    /* Placeholder only — close; a later semantic import fills
                     * the slot with process-local host state. */
                    close(host_fds[i]);
                    /* Temporarily mark slot used so bitmap stays consistent;
                     * import will fd_alloc_at again. */
                    fd_alloc_at(gfd, fd_entries[i].type, -1);
                    fd_table[gfd].linux_flags = fd_entries[i].linux_flags;
                } else {
                    /* Use fd_alloc_at to properly update the bitmap.
                     * Without this, fd_alloc() would see these slots as
                     * free and overwrite them on the first allocation. */
                    fd_alloc_at(gfd, fd_entries[i].type, host_fds[i]);
                    fd_table[gfd].linux_flags = fd_entries[i].linux_flags;

                    /* Re-derive FD_DEVICE's registry pointer from the index
                     * carried in pad, so fstat keeps the Linux numbers (V6). */
                    if (fd_entries[i].type == FD_DEVICE)
                        fd_table[gfd].dir =
                            (void *)hl_device_node_by_index(fd_entries[i].pad);

                    /* Reconstruct DIR* for directory FDs. The parent's DIR*
                     * pointer is meaningless in the child's address space.
                     * fdopendir() takes ownership of the fd, so dup() first
                     * to keep the original host_fd usable for other ops. */
                    if (fd_entries[i].type == FD_DIR) {
                        int dir_fd = dup(host_fds[i]);
                        if (dir_fd >= 0) {
                            DIR *dir = fdopendir(dir_fd);
                            if (dir) {
                                hl_dir_stream_t *state = hl_dir_stream_new(dir);
                                if (state)
                                    fd_table[gfd].dir = state;
                                else {
                                    closedir(dir);
                                    fprintf(stderr, "hl: fork-child: directory allocation failed\n");
                                    return -1;
                                }
                            } else {
                                close(dir_fd);
                                fprintf(stderr, "hl: fork-child: fdopendir "
                                        "failed for gfd %d\n", gfd);
                            }
                        } else {
                            fprintf(stderr, "hl: fork-child: dup failed for "
                                    "DIR gfd %d: %s\n", gfd, strerror(errno));
                        }
                    }
                }
            }
        }

        free(host_fds);
        free(fd_entries);
    }

    /* IPC v5: open-file object records (OSS recreate-empty). Always present. */
    {
        uint32_t num_objects = 0;
        if (ipc_read_all(ipc_fd, &num_objects, sizeof(num_objects)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read object count\n");
            guest_destroy(&g);
            return 1;
        }
        for (uint32_t oi = 0; oi < num_objects; oi++) {
            int32_t gfd = -1;
            hl_fork_object_record_t rec;
            if (ipc_read_all(ipc_fd, &gfd, sizeof(gfd)) < 0 ||
                ipc_read_all(ipc_fd, &rec, sizeof(rec)) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read object %u\n", oi);
                guest_destroy(&g);
                return 1;
            }
            if (gfd < 0 || gfd >= FD_TABLE_SIZE) continue;

            hl_open_file_t *of = NULL;
            if (hl_oss_fd_needs_recreate((int)rec.kind))
                of = hl_oss_fork_import(&rec);
            if (!of) {
                fprintf(stderr, "hl: fork-child: fork_import failed gfd=%d kind=%u\n",
                        gfd, rec.kind);
                continue;
            }
            int host_alias = -1;
            if (of->ops && of->ops->poll_host_fd) {
                int pfd = of->ops->poll_host_fd(of, -1);
                if (pfd >= 0) host_alias = dup(pfd);
            }

            uint32_t fdflags = 0;
            if (fd_table[gfd].linux_flags & LINUX_O_CLOEXEC)
                fdflags = LINUX_O_CLOEXEC;
            hl_descriptor_t *d = hl_descriptor_create(of, host_alias, fdflags,
                                                      of->kind, NULL);
            if (!d) {
                hl_open_file_release(of);
                if (host_alias >= 0) close(host_alias);
                continue;
            }
            pthread_mutex_lock(&fd_lock);
            fd_table[gfd].desc = d;
            fd_table[gfd].of = of;
            fd_table[gfd].type = of->kind;
            fd_table[gfd].host_fd = host_alias;
            fd_table[gfd].linux_flags = (int)(fdflags |
                (int)atomic_load(&of->status_flags));
            pthread_mutex_unlock(&fd_lock);

            if (hl_trace_on(HL_TRACE_FORK))
                hl_trace(HL_TRACE_FORK,
                         "import gfd=%d kind=%d policy=recreate-empty of=%llu",
                         gfd, of->kind, (unsigned long long)of->object_id);
        }
    }

    /* IPC v7: recreate process-local kqueues and their Linux epoll watches. */
    if (receive_epoll_states(ipc_fd) < 0) {
        fprintf(stderr, "hl: fork-child: failed to recreate epoll state\n");
        guest_destroy(&g);
        return 1;
    }

    /* Step 6: Read process info (cwd + umask) */
    char cwd[LINUX_PATH_MAX];
    uint32_t umask_val;
    if (ipc_read_all(ipc_fd, cwd, sizeof(cwd)) < 0 ||
        ipc_read_all(ipc_fd, &umask_val, sizeof(umask_val)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read process info\n");
        guest_destroy(&g);
        return 1;
    }

    /* VFS config reconstruction */
    if (hdr.vfork) {
        hl_vfs_t *vfs_snap = calloc(1, sizeof(*vfs_snap));
        if (!vfs_snap) { guest_destroy(&g); return 1; }
        int32_t nmounts;
        size_t tail = sizeof(*vfs_snap) - offsetof(hl_vfs_t, cwd);
        void *tail_data = (char *)vfs_snap + offsetof(hl_vfs_t, cwd);
        if (ipc_read_all(ipc_fd, &vfs_snap->mode, sizeof(vfs_snap->mode)) < 0 ||
            ipc_read_all(ipc_fd, &nmounts, sizeof(nmounts)) < 0 ||
            nmounts < 0 || nmounts > HL_VFS_MAX_MOUNTS ||
            ipc_read_all(ipc_fd, vfs_snap->mounts,
                         (size_t)nmounts * sizeof(vfs_snap->mounts[0])) < 0 ||
            ipc_read_all(ipc_fd, tail_data, tail) < 0) {
            fprintf(stderr, "hl: fork-child: invalid compact VFS config\n");
            free(vfs_snap);
            guest_destroy(&g);
            return 1;
        }
        vfs_snap->nmounts = nmounts;
        hl_vfs_fork_import_compact(vfs_snap);
        free(vfs_snap);
    } else {
        hl_vfs_t vfs_snap;
        if (ipc_read_all(ipc_fd, &vfs_snap, sizeof(vfs_snap)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read VFS config\n");
            guest_destroy(&g);
            return 1;
        }
        hl_vfs_fork_import(&vfs_snap);
    }

    /* SysV SHM segments: re-attach the same shmids and restore the Stage-2
     * override so the inherited guest page tables resolve to shared memory. */
    {
        int32_t nshm = 0;
        if (ipc_read_all(ipc_fd, &nshm, sizeof(nshm)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read SHM count\n");
            guest_destroy(&g);
            return 1;
        }
        if (nshm < 0 || nshm > hl_shm_fork_max()) {
            fprintf(stderr, "hl: fork-child: bad SHM count %d\n", nshm);
            guest_destroy(&g);
            return 1;
        }
        if (nshm > 0) {
            hl_shm_fork_rec_t *recs =
                calloc((size_t)nshm, sizeof(*recs));
            if (!recs) { guest_destroy(&g); return 1; }
            if (ipc_read_all(ipc_fd, recs,
                             (size_t)nshm * sizeof(*recs)) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read SHM recs\n");
                free(recs);
                guest_destroy(&g);
                return 1;
            }
            hl_shm_fork_import(&g, recs, nshm);
            free(recs);
        }
    }

    if (hl_vfs_mode() == HL_FS_ROOTED) {
        if (cwd[0] != '\0')
            hl_vfs_set_cwd(cwd);
        /* never host chdir in rooted mode */
    } else if (cwd[0] != '\0') {
        chdir(cwd);
    }
    umask((mode_t)umask_val);

    /* Step 6a: Read sysroot path */
    char sysroot_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, sysroot_ipc, sizeof(sysroot_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read sysroot\n");
        guest_destroy(&g);
        return 1;
    }
    if (sysroot_ipc[0] != '\0')
        proc_set_sysroot(sysroot_ipc);

    /* Step 6a2: Read ELF path (/proc/self/exe) and hl path (rosettad) */
    char elf_path_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, elf_path_ipc, sizeof(elf_path_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read elf path\n");
        guest_destroy(&g);
        return 1;
    }
    if (elf_path_ipc[0] != '\0')
        proc_set_elf_path(elf_path_ipc);

    char hl_path_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, hl_path_ipc, sizeof(hl_path_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read hl path\n");
        guest_destroy(&g);
        return 1;
    }
    if (hl_path_ipc[0] != '\0')
        proc_set_hl_path(hl_path_ipc);

    /* Step 6a3: Read cmdline (/proc/self/cmdline) */
    uint32_t cmdline_len_u32;
    if (ipc_read_all(ipc_fd, &cmdline_len_u32, sizeof(cmdline_len_u32)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read cmdline len\n");
        guest_destroy(&g);
        return 1;
    }
    if (cmdline_len_u32 > 0) {
        /* Always drain the cmdline bytes to keep the IPC stream in sync.
         * If the cmdline is within a reasonable size, parse and use it. */
        char *cmdline_buf = (cmdline_len_u32 <= LINUX_PATH_MAX * 4)
                          ? malloc(cmdline_len_u32) : NULL;
        if (cmdline_buf) {
            if (ipc_read_all(ipc_fd, cmdline_buf, cmdline_len_u32) < 0) {
                free(cmdline_buf);
                fprintf(stderr, "hl: fork-child: failed to read cmdline\n");
                guest_destroy(&g);
                return 1;
            }
            proc_set_cmdline_raw(cmdline_buf, cmdline_len_u32);
            free(cmdline_buf);
        } else {
            /* Drain cmdline bytes to keep the IPC stream synchronized —
             * subsequent reads expect region data next. */
            if (cmdline_len_u32 > LINUX_PATH_MAX * 4)
                fprintf(stderr, "hl: fork-child: cmdline too large (%u), skipping\n",
                        cmdline_len_u32);
            else
                fprintf(stderr, "hl: fork-child: cmdline malloc failed\n");
            char drain[256];
            uint32_t remaining = cmdline_len_u32;
            while (remaining > 0) {
                uint32_t chunk = remaining < sizeof(drain) ? remaining : sizeof(drain);
                if (ipc_read_all(ipc_fd, drain, chunk) < 0) {
                    guest_destroy(&g);
                    return 1;
                }
                remaining -= chunk;
            }
        }
    }

    /* Step 6b: Read semantic region tracking */
    uint32_t num_guest_regions;
    if (ipc_read_all(ipc_fd, &num_guest_regions, sizeof(num_guest_regions)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read region count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_guest_regions > GUEST_MAX_REGIONS)
        num_guest_regions = GUEST_MAX_REGIONS;
    if (num_guest_regions > 0) {
        if (ipc_read_all(ipc_fd, g.regions,
                         num_guest_regions * sizeof(guest_region_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read regions\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.nregions = (int)num_guest_regions;

    /* Step 6b2: Read VA aliases (for rosetta high-VA mappings) */
    uint32_t num_aliases;
    if (ipc_read_all(ipc_fd, &num_aliases, sizeof(num_aliases)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read alias count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_aliases > GUEST_MAX_ALIASES) {
        fprintf(stderr, "hl: fork-child: too many VA aliases: %u (max %d)\n",
                num_aliases, GUEST_MAX_ALIASES);
        guest_destroy(&g);
        return 1;
    }
    if (num_aliases > 0) {
        if (ipc_read_all(ipc_fd, g.va_aliases,
                         num_aliases * sizeof(guest_va_alias_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read VA aliases\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.naliases = (int)num_aliases;

    /* Step 6b3: Read preannounced regions (rosetta /proc/self/maps) */
    uint32_t num_preannounced;
    if (ipc_read_all(ipc_fd, &num_preannounced, sizeof(num_preannounced)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read preannounced count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_preannounced > GUEST_MAX_PREANNOUNCED) {
        fprintf(stderr, "hl: fork-child: too many preannounced regions: "
                "%u (max %d)\n", num_preannounced, GUEST_MAX_PREANNOUNCED);
        guest_destroy(&g);
        return 1;
    }
    if (num_preannounced > 0) {
        if (ipc_read_all(ipc_fd, g.preannounced,
                         num_preannounced * sizeof(guest_region_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read preannounced\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.npreannounced = (int)num_preannounced;

    /* Step 6c: Read signal state (shifted to accommodate region tracking) */
    signal_state_t sig;
    if (ipc_read_all(ipc_fd, &sig, sizeof(sig)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read signal state\n");
        guest_destroy(&g);
        return 1;
    }
    /* POSIX: "Signals pending to the parent shall not be pending to the
     * child."  Clear pending bitmask and RT queue before applying state.
     * Note: signal_set_state() is deferred until after thread_register_main()
     * so that current_thread is non-NULL and per-thread state (blocked mask,
     * altstack) is properly restored. See signal_set_state() line 253. */
    sig.pending = 0;
    memset(sig.rt_queue, 0, sizeof(sig.rt_queue));

    /* Step 6d: Read shim blob (needed for exec in child) */
    uint32_t shim_size;
    if (ipc_read_all(ipc_fd, &shim_size, sizeof(shim_size)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read shim size\n");
        guest_destroy(&g);
        return 1;
    }
    if (shim_size > 0) {
        unsigned char *shim = malloc(shim_size);
        if (!shim) {
            fprintf(stderr, "hl: fork-child: shim alloc failed\n");
            guest_destroy(&g);
            return 1;
        }
        if (ipc_read_all(ipc_fd, shim, shim_size) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read shim blob\n");
            free(shim);
            guest_destroy(&g);
            return 1;
        }
        proc_set_shim(shim, shim_size);
        /* Note: shim memory is leaked intentionally -- it must outlive the
         * process since proc_set_shim stores a pointer, not a copy. */
    }

    /* Step 6e: Read flock(2) sidecar state (IPC v8): the parent's
     * degraded-mode decision, then one record per guest fd slot that
     * owns a sidecar description (the fd table, step 5, is already
     * restored), then — when there are records — the sidecar fd
     * references themselves, in one SCM_RIGHTS batch.  SCM_RIGHTS
     * shares the parent's open file descriptions, so the child
     * inherits the parent's flock(2) locks as Linux fork() does (one
     * lock entity, COW fd tables); hl_flock_fork_import() adopts
     * them into the slots, no lock is re-taken. */
    {
        int native = 0;
        uint32_t nflock = 0;
        hl_flock_export_t *recs = NULL;
        int *sc_fds = NULL;
        int received = 0;

        if (ipc_read_all(ipc_fd, &native, sizeof(native)) < 0 ||
            ipc_read_all(ipc_fd, &nflock, sizeof(nflock)) < 0 ||
            nflock > FD_TABLE_SIZE) {
            fprintf(stderr, "hl: fork-child: bad flock state "
                    "(native %d, nflock %u)\n", native, nflock);
            goto err_flock_child;
        }
        if (nflock > 0) {
            recs = calloc(nflock, sizeof(hl_flock_export_t));
            sc_fds = calloc(nflock, sizeof(int));
            if (!recs || !sc_fds) {
                fprintf(stderr,
                        "hl: fork-child: flock state alloc failed\n");
                goto err_flock_child;
            }
            for (uint32_t fi = 0; fi < nflock; fi++) {
                if (ipc_read_all(ipc_fd, &recs[fi],
                                 sizeof(hl_flock_export_t)) < 0) {
                    fprintf(stderr,
                            "hl: fork-child: flock record read failed\n");
                    goto err_flock_child;
                }
            }
            /* One recv: the parent sends the sidecar dups in a single
             * SCM_RIGHTS batch (see the parent side below). */
            if (recv_fds(ipc_fd, sc_fds, (int)nflock, &received) < 0 ||
                received != (int)nflock) {
                fprintf(stderr, "hl: fork-child: flock fd transfer "
                        "failed (received %d, expected %u)\n",
                        received, nflock);
                for (int fi = 0; fi < received; fi++)
                    close(sc_fds[fi]);
                received = 0;
                goto err_flock_child;
            }
        }
        hl_flock_fork_native_mode(native);
        hl_flock_fork_import(recs, sc_fds, (int)nflock);
        free(recs);
        free(sc_fds);
        goto done_flock_child;
    err_flock_child:
        for (int fi = 0; fi < received; fi++)
            close(sc_fds[fi]);
        free(recs);
        free(sc_fds);
        guest_destroy(&g);
        return 1;
    done_flock_child:
        ;
    }

    /* Step 7: Read sentinel */
    uint32_t sentinel;
    if (ipc_read_all(ipc_fd, &sentinel, sizeof(sentinel)) < 0 ||
        sentinel != IPC_MAGIC_SENTINEL) {
        fprintf(stderr, "hl: fork-child: bad sentinel\n");
        guest_destroy(&g);
        return 1;
    }

    if (hdr.vfork) {
        vfork_notify_fd = ipc_fd;
        vfork_shared = hdr.has_shm == 2;
    }
    else close(ipc_fd);

    /* Step 8: Create vCPU and set up registers */
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *vexit;
    if (pool_vcpu_ready) {
        vcpu = pool_vcpu;
        vexit = pool_vexit;
    } else {
        HV_CHECK(hv_vcpu_create(&vcpu, &vexit, NULL));
    }
    g.vcpu = vcpu;
    g.exit = vexit;
    g.vcpu_valid = 1;

    /* Restore system registers. For fork children, we enable the MMU
     * directly via hv_vcpu_set_sys_reg (rather than going through the
     * shim entry point) because:
     * 1. The page tables are already set up (copied from parent via IPC)
     * 2. The shim entry zeros ALL GPRs before ERET, which would destroy
     *    callee-saved registers (X19-X28, FP, LR) that the guest expects
     *    preserved across the clone() syscall
     * 3. We can restore the exact parent GPR state and only set X0=0 */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, regs.vbar_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, regs.mair_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, regs.tcr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, regs.ttbr0_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, regs.cpacr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, regs.sp_el0));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, regs.sp_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, regs.tpidr_el0));

    /* Restore TTBR1 for rosetta kernel VA mappings. Without this, fork
     * children in rosetta mode can't access kbuf at kernel VA. */
    if (regs.ttbr1_el1 != 0)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, regs.ttbr1_el1));

    /* Enable MMU directly (page tables already in guest memory from IPC).
     * SCTLR must include MMU-enable (M), caches (C, I), RES1 bits,
     * and EL0 cache maintenance access (UCI, UCT) for JIT translators. */
    uint64_t sctlr_with_mmu = SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_I
                             | SCTLR_DZE | SCTLR_UCT | SCTLR_UCI;
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, sctlr_with_mmu));

    /* Restore all 31 GPRs from parent state, then override X0=0 (child
     * clone return value). This preserves X1-X30 exactly as they were when
     * the parent called clone(), which is required by the Linux syscall ABI
     * (especially callee-saved X19-X28, FP=X29, LR=X30). */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, regs.x[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0)); /* Child gets 0 from clone */

    /* Start at the clone return point in EL0 (not the shim entry).
     * ELR_EL1 points to the guest's clone return site. SPSR_EL1 has
     * the saved EL0 state. We set PC/CPSR for EL0t execution. */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, regs.elr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, regs.spsr_el1));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, regs.elr_el1));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    if (proc_init() < 0) {
        perror("hl: fork-child: process registry");
        return 1;
    }
    /* Restore identity after proc_init (which resets pid/ppid to 1/0) */
    proc_set_identity(hdr.child_pid, hdr.parent_pid);
    /* proc_set_shim was called above from IPC data (step 6d) */

    /* Register the fork child's main thread in the thread table.
     * Without this, current_thread is NULL and any syscall handler that
     * accesses per-thread state (signal masks, ptrace, CLONE_THREAD)
     * will dereference NULL. */
    thread_register_main(vcpu, vexit, hdr.child_pid, regs.sp_el1);

    /* Now that current_thread is set, apply signal state. This must happen
     * after thread_register_main() so the per-thread blocked mask and
     * altstack are properly restored to the thread entry. */
    signal_set_state(&sig);

    /* A vfork child shares the parent's vvar until exec or exit. */
    if (hdr.has_shm != 2) {
        vdso_build(&g);
        vdso_publisher_start(&g);
    }

    if (verbose)
        fprintf(stderr, "hl: fork-child: entering vCPU loop\n");

    /* Step 9: Enter vCPU run loop */
    int exit_code = vcpu_run_loop(vcpu, vexit, &g, verbose, timeout_sec, 1 /* forked main */);

    vdso_publisher_stop();
    guest_destroy(&g);
    return exit_code;
}

/* ---------- sys_clone ---------- */

/* Linux clone flags */
#define LINUX_CLONE_VM             0x00000100
#define LINUX_CLONE_VFORK          0x00004000
#define LINUX_CLONE_THREAD         0x00010000
#define LINUX_CLONE_SETTLS         0x00080000
#define LINUX_CLONE_PARENT_SETTID  0x00100000
#define LINUX_CLONE_CHILD_CLEARTID 0x00200000
#define LINUX_CLONE_CHILD_SETTID   0x01000000
/* LINUX_SIGCHLD defined in syscall_signal.h (included above) */

/* ---------- CLONE_THREAD: create a new guest thread in the same VM ---------- */

/* Arguments passed to the worker pthread. Allocated by sys_clone_thread,
 * freed by the worker after vCPU creation and register setup. */
typedef struct {
    thread_entry_t *thread;
    guest_t        *guest;
    int             verbose;
    uint64_t        child_stack;
    uint64_t        flags;
    uint64_t        tls;
    /* Parent system regs to copy into the new vCPU */
    uint64_t        elr, spsr, vbar, ttbr0, ttbr1, sctlr, tcr, mair, cpacr;
    uint64_t        tpidr;
    uint64_t        gprs[31];
    uint64_t        sp_el1;
} thread_create_args_t;

/* Forward declaration — worker entry runs after sys_clone_thread */
static void *thread_create_and_run(void *arg);

static int64_t sys_clone_thread(hv_vcpu_t parent_vcpu, guest_t *g,
                                uint64_t flags, uint64_t child_stack,
                                uint64_t ptid_gva, uint64_t tls,
                                uint64_t ctid_gva, int verbose) {
    /* Allocate guest TID */
    int64_t child_tid = proc_alloc_pid();
    if (child_tid < 0) return -LINUX_EAGAIN;

    /* Allocate thread table slot */
    thread_entry_t *t = thread_alloc(child_tid);
    if (!t) {
        fprintf(stderr, "hl: clone_thread: thread table full\n");
        return -LINUX_EAGAIN;
    }

    /* Inherit parent's signal mask (POSIX: clone inherits blocked mask) */
    if (current_thread)
        t->blocked = current_thread->blocked;

    /* Allocate per-thread EL1 stack */
    uint64_t child_sp_el1 = thread_alloc_sp_el1();
    if (child_sp_el1 == 0) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }
    t->sp_el1 = child_sp_el1;

    /* Capture parent register state before spawning worker.
     * HVF binds vCPU to the creating thread, so the worker must call
     * hv_vcpu_create itself. We pass all parent state via the args. */
    uint64_t parent_elr, parent_spsr, parent_vbar, parent_ttbr0, parent_ttbr1;
    uint64_t parent_sctlr, parent_tcr, parent_mair, parent_cpacr;
    uint64_t parent_tpidr;
    parent_elr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_ELR_EL1);
    parent_spsr   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SPSR_EL1);
    parent_vbar   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_VBAR_EL1);
    parent_ttbr0  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR0_EL1);
    parent_ttbr1  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR1_EL1);
    parent_sctlr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SCTLR_EL1);
    parent_tcr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TCR_EL1);
    parent_mair   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_MAIR_EL1);
    parent_cpacr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_CPACR_EL1);
    parent_tpidr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TPIDR_EL0);

    uint64_t parent_gprs[31];
    for (int i = 0; i < 31; i++)
        parent_gprs[i] = vcpu_get_gpr(parent_vcpu, (unsigned)i);

    if (hl_trace_on(HL_TRACE_FORK)) {
        uint64_t parent_sp = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SP_EL0);
        hl_trace(HL_TRACE_FORK,
                 "clone_thread child_tid=%lld parent_sp=0x%llx child_sp=0x%llx "
                 "elr=0x%llx x18=0x%llx x21=0x%llx x24=0x%llx",
                 (long long)child_tid,
                 (unsigned long long)parent_sp,
                 (unsigned long long)child_stack,
                 (unsigned long long)parent_elr,
                 (unsigned long long)parent_gprs[18],
                 (unsigned long long)parent_gprs[21],
                 (unsigned long long)parent_gprs[24]);
    }

    thread_create_args_t *tca = calloc(1, sizeof(thread_create_args_t));
    if (!tca) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }

    tca->thread      = t;
    tca->guest       = g;
    tca->verbose     = verbose;
    tca->child_stack = child_stack;
    tca->flags       = flags;
    tca->tls         = tls;
    tca->elr         = parent_elr;
    tca->spsr        = parent_spsr;
    tca->vbar        = parent_vbar;
    tca->ttbr0       = parent_ttbr0;
    tca->ttbr1       = parent_ttbr1;
    tca->sctlr       = parent_sctlr;
    tca->tcr         = parent_tcr;
    tca->mair        = parent_mair;
    tca->cpacr       = parent_cpacr;
    tca->tpidr       = parent_tpidr;
    memcpy(tca->gprs, parent_gprs, sizeof(parent_gprs));
    tca->sp_el1      = child_sp_el1;

    /* CLONE_PARENT_SETTID: write child TID to parent's ptid address */
    if (flags & LINUX_CLONE_PARENT_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ptid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* CLONE_CHILD_CLEARTID: store the address for cleanup on exit */
    if (flags & LINUX_CLONE_CHILD_CLEARTID) {
        t->clear_child_tid = ctid_gva;
    }

    /* CLONE_CHILD_SETTID: write child TID to the child's ctid address.
     * This writes into shared guest memory (visible to child thread). */
    if (flags & LINUX_CLONE_CHILD_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ctid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* Create the host pthread (joinable — exit_group joins all workers
     * via thread_join_workers_cb before process exit). Threads clean up
     * their TID address via CLONE_CHILD_CLEARTID + futex wake.
     *
     * macOS default secondary-thread stack is only 512KB. Several syscall
     * handlers still use large on-stack buffers (e.g. 64KB I/O), and the
     * main thread's 8MB RLIMIT_STACK does not apply here — give workers
     * 2MB so they match typical Linux pthread defaults. */
    pthread_t host_thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);

    int err = pthread_create(&host_thread, &attr, thread_create_and_run, tca);
    pthread_attr_destroy(&attr);

    if (err != 0) {
        fprintf(stderr, "hl: clone_thread: pthread_create failed: %s\n",
                strerror(err));
        free(tca);
        thread_deactivate(t);
        return -LINUX_EAGAIN;
    }

    t->host_thread = host_thread;

    if (verbose)
        fprintf(stderr, "hl: clone_thread: child tid=%lld created\n",
                (long long)child_tid);

    return child_tid;
}

/* Worker pthread entry: creates the HVF vCPU on this thread (required by
 * Apple HVF — vCPU is bound to the creating thread), configures all
 * registers from parent state, then enters the run loop. On exit,
 * performs CLONE_CHILD_CLEARTID cleanup (write 0 + FUTEX_WAKE). */
static void *thread_create_and_run(void *arg) {
    thread_create_args_t *tca = (thread_create_args_t *)arg;
    thread_entry_t *t = tca->thread;
    guest_t *g = tca->guest;

    /* Create vCPU on THIS thread (HVF requirement) */
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *vexit;
    hv_return_t r = hv_vcpu_create(&vcpu, &vexit, NULL);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hl: thread tid=%lld: hv_vcpu_create failed: %d\n",
                (long long)t->guest_tid, (int)r);
        free(tca);
        thread_deactivate(t);
        return NULL;
    }

    thread_publish_vcpu(t, vcpu, vexit);

    /* Copy system registers from parent (shared page tables, same MMU config) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, tca->vbar));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, tca->mair));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1,  tca->tcr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, tca->ttbr0));
    if (tca->ttbr1)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, tca->ttbr1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, tca->cpacr));

    /* MMU already on — set SCTLR with M=1 directly (page tables exist) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, tca->sctlr));

    /* Per-thread SP_EL1 (each vCPU needs its own EL1 exception stack) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, tca->sp_el1));

    /* SP_EL0 = child_stack (provided by clone caller) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, tca->child_stack));

    /* TPIDR_EL0 = thread-local storage pointer (if CLONE_SETTLS) */
    if (tca->flags & LINUX_CLONE_SETTLS) {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tls));
    } else {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tpidr));
    }

    /* ELR_EL1 = clone return point (same as parent) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, tca->elr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, tca->spsr));

    /* Copy all 31 GPRs from parent, then set X0=0 (child clone return) */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, tca->gprs[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0));

    /* Start at clone return point in EL0 (not shim entry) */
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, tca->elr));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    int verbose = tca->verbose;
    free(tca);

    /* Set per-thread TLS pointer and enter worker run loop */
    current_thread = t;

    if (verbose)
        fprintf(stderr, "hl: thread tid=%lld starting on vCPU\n",
                (long long)t->guest_tid);

    vcpu_run_loop(vcpu, vexit, g, verbose, 0, 0 /* worker */);

    uint64_t clear_child_tid = t->clear_child_tid;
    int64_t guest_tid = t->guest_tid;

    /* The guest join must not complete while this worker still publishes a
     * live HVF handle. An immediate exit_group would otherwise race
     * hv_vcpus_exit against hv_vcpu_destroy. */
    thread_retire_vcpu(t);

    /* CLONE_CHILD_CLEARTID: write 0 to the address and wake one waiter only
     * after the worker's vCPU handle is gone. */
    if (clear_child_tid != 0) {
        uint32_t zero = 0;
        if (guest_write(g, clear_child_tid, &zero, sizeof(zero)) == 0) {
            futex_wake_one(g, clear_child_tid);
        } else {
            fprintf(stderr, "hl: warning: thread tid=%lld clear_child_tid "
                    "write failed (gva=0x%llx)\n",
                    (long long)guest_tid,
                    (unsigned long long)clear_child_tid);
        }
    }

    if (verbose)
        fprintf(stderr, "hl: thread tid=%lld exiting\n",
                (long long)t->guest_tid);

    thread_deactivate(t);

    /* When all CLONE_THREAD workers have exited and only the main
     * thread remains, interrupt its futex_wait. Under rosetta, the
     * main thread (JIT tracer) may hang forever in an internal
     * futex_wait. CLONE_THREAD exits do not deliver SIGCHLD; this is
     * an hl/Rosetta compatibility wake. The interrupt epoch makes the
     * futex wait return EINTR without requesting exit_group, so the
     * main thread can continue and report the correct process status. */
    if (thread_active_count() == 1) {
        if (verbose)
            fprintf(stderr, "hl: last worker exited, interrupting "
                    "main thread futex_wait/poll\n");
        futex_interrupt_broadcast();
        wakeup_pipe_signal();
        thread_interrupt_all();
    }

    return NULL;
}

/* ---------- CLONE_VM: create a new thread sharing guest memory, waitable via wait4 ---------- */

/* Worker entry for vm-clone child threads. Nearly identical to
 * thread_create_and_run but sets vm-clone exit semantics. */
static void *vm_clone_thread_run(void *arg);

static int64_t sys_clone_vm(hv_vcpu_t parent_vcpu, guest_t *g,
                             uint64_t flags, uint64_t child_stack,
                             uint64_t ptid_gva, uint64_t tls,
                             uint64_t ctid_gva, int verbose) {
    /* Allocate guest TID */
    int64_t child_tid = proc_alloc_pid();
    if (child_tid < 0) return -LINUX_EAGAIN;
    int64_t pgid = proc_getpgid(0);
    if (pgid < 0) return pgid;

    /* Allocate thread table slot */
    thread_entry_t *t = thread_alloc(child_tid);
    if (!t) {
        fprintf(stderr, "hl: clone_vm: thread table full\n");
        return -LINUX_EAGAIN;
    }

    /* Mark as VM-clone child (waitable via wait4, not CLONE_THREAD) */
    t->is_vm_clone = 1;
    t->parent_tid  = current_thread ? current_thread->guest_tid : 0;
    t->wait_pgid   = pgid;
    t->exit_signal = (int)(flags & 0xFF);  /* Low byte = exit signal */
    if (t->exit_signal == 0)
        t->exit_signal = LINUX_SIGCHLD;

    /* Inherit parent's signal mask */
    if (current_thread)
        t->blocked = current_thread->blocked;

    /* Allocate per-thread EL1 stack */
    uint64_t child_sp_el1 = thread_alloc_sp_el1();
    if (child_sp_el1 == 0) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }
    t->sp_el1 = child_sp_el1;

    /* Capture parent register state */
    uint64_t parent_elr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_ELR_EL1);
    uint64_t parent_spsr   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SPSR_EL1);
    uint64_t parent_vbar   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_VBAR_EL1);
    uint64_t parent_ttbr0  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR0_EL1);
    uint64_t parent_ttbr1  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR1_EL1);
    uint64_t parent_sctlr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SCTLR_EL1);
    uint64_t parent_tcr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TCR_EL1);
    uint64_t parent_mair   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_MAIR_EL1);
    uint64_t parent_cpacr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_CPACR_EL1);
    uint64_t parent_tpidr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TPIDR_EL0);

    uint64_t parent_gprs[31];
    for (int i = 0; i < 31; i++)
        parent_gprs[i] = vcpu_get_gpr(parent_vcpu, (unsigned)i);

    thread_create_args_t *tca = calloc(1, sizeof(thread_create_args_t));
    if (!tca) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }

    tca->thread      = t;
    tca->guest       = g;
    tca->verbose     = verbose;
    tca->child_stack = child_stack ? child_stack :
                       vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SP_EL0);
    tca->flags       = flags;
    tca->tls         = tls;
    tca->elr         = parent_elr;
    tca->spsr        = parent_spsr;
    tca->vbar        = parent_vbar;
    tca->ttbr0       = parent_ttbr0;
    tca->ttbr1       = parent_ttbr1;
    tca->sctlr       = parent_sctlr;
    tca->tcr         = parent_tcr;
    tca->mair        = parent_mair;
    tca->cpacr       = parent_cpacr;
    tca->tpidr       = parent_tpidr;
    memcpy(tca->gprs, parent_gprs, sizeof(parent_gprs));
    tca->sp_el1      = child_sp_el1;

    /* CLONE_PARENT_SETTID: write child TID to parent's ptid address */
    if (flags & LINUX_CLONE_PARENT_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ptid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* CLONE_CHILD_CLEARTID: store the address for cleanup on exit */
    if (flags & LINUX_CLONE_CHILD_CLEARTID)
        t->clear_child_tid = ctid_gva;

    /* CLONE_CHILD_SETTID: write child TID to child's ctid address */
    if (flags & LINUX_CLONE_CHILD_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ctid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* Create the host pthread (2MB stack — see sys_clone_thread comment) */
    pthread_t host_thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);

    int err = pthread_create(&host_thread, &attr, vm_clone_thread_run, tca);
    pthread_attr_destroy(&attr);

    if (err != 0) {
        fprintf(stderr, "hl: clone_vm: pthread_create failed: %s\n",
                strerror(err));
        free(tca);
        thread_deactivate(t);
        return -LINUX_EAGAIN;
    }

    t->host_thread = host_thread;

    if (verbose)
        fprintf(stderr, "hl: clone_vm: child tid=%lld created "
                "(parent=%lld, flags=0x%llx)\n",
                (long long)child_tid, (long long)t->parent_tid,
                (unsigned long long)flags);

    return child_tid;
}

/* Worker entry for vm-clone children. Sets up vCPU, runs guest code,
 * then marks exit status for parent's wait4 to collect. */
static void *vm_clone_thread_run(void *arg) {
    thread_create_args_t *tca = (thread_create_args_t *)arg;
    thread_entry_t *t = tca->thread;
    guest_t *g = tca->guest;

    /* Create vCPU on THIS thread (HVF requirement) */
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *vexit;
    hv_return_t r = hv_vcpu_create(&vcpu, &vexit, NULL);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hl: vm_clone tid=%lld: hv_vcpu_create failed: %d\n",
                (long long)t->guest_tid, (int)r);
        free(tca);
        thread_deactivate(t);
        return NULL;
    }

    thread_publish_vcpu(t, vcpu, vexit);

    /* Copy system registers from parent */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, tca->vbar));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, tca->mair));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1,  tca->tcr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, tca->ttbr0));
    if (tca->ttbr1)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, tca->ttbr1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, tca->cpacr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, tca->sctlr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, tca->sp_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, tca->child_stack));

    /* TLS pointer */
    if (tca->flags & LINUX_CLONE_SETTLS) {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tls));
    } else {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tpidr));
    }

    /* ELR_EL1 = clone return point */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, tca->elr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, tca->spsr));

    /* Copy all 31 GPRs from parent, set X0=0 (child clone return) */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, tca->gprs[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0));

    /* Start at clone return point in EL0 */
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, tca->elr));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    int verbose = tca->verbose;
    free(tca);

    /* Set per-thread TLS pointer and enter worker run loop */
    current_thread = t;

    if (verbose)
        fprintf(stderr, "hl: vm_clone tid=%lld starting on vCPU\n",
                (long long)t->guest_tid);

    int exit_code = vcpu_run_loop(vcpu, vexit, g, verbose, 0, 0 /* worker */);

    uint64_t clear_child_tid = t->clear_child_tid;

    /* Retire the handle before exposing child exit through clear_child_tid or
     * wait4. The active slot remains reserved until the parent collects it. */
    thread_retire_vcpu(t);

    /* CLONE_CHILD_CLEARTID cleanup */
    if (clear_child_tid != 0) {
        uint32_t zero = 0;
        if (guest_write(g, clear_child_tid, &zero, sizeof(zero)) == 0)
            futex_wake_one(g, clear_child_tid);
    }

    /* Mark exit status for parent's wait4 to collect.
     * vm_exit_status uses wait-format: (exit_code << 8) for normal exit. */
    pthread_mutex_t *lock = thread_get_lock();
    pthread_mutex_lock(lock);
    t->vm_exited = 1;
    t->vm_exit_status = (exit_code & 0xFF) << 8;
    pthread_cond_broadcast(&t->ptrace_cond);
    pthread_mutex_unlock(lock);

    if (verbose)
        fprintf(stderr, "hl: vm_clone tid=%lld exiting (code=%d)\n",
                (long long)t->guest_tid, exit_code);

    /* Check if this was the last VM-clone child. In real
     * Linux, child exit delivers exit_signal (SIGCHLD) which interrupts
     * the parent's futex_wait with -EINTR. We simulate this by
     * requesting exit_group and interrupting all vCPUs. */
    int last_clone = (thread_count_active_vm_clones() == 0);

    if (last_clone) {
        if (verbose)
            fprintf(stderr, "hl: last vm_clone exited, triggering exit_group\n");
        /* The main thread may be in hv_vcpu_run or a host wait. The shared
         * exit-group helper interrupts both paths; this retired handle is no
         * longer included in the vCPU scan. */
        (void)proc_request_exit_group(exit_code);
    }

    /* Don't deactivate yet — parent needs to wait4 to collect status.
     * The slot is freed when thread_ptrace_wait reads vm_exited. */

    return NULL;
}

/* posix_spawn + IPC path for true process clone (not CLONE_THREAD/CLONE_VM).
 *
 * Kept as a separate noinline function so its locals (path buffers, register
 * snapshots) are NOT allocated on every pthread_create-backed CLONE_THREAD
 * call. Worker vCPU threads only get the macOS default ~512KB stack; the
 * pre-fix combined frame for this path was ~900KB (FD table + VFS mount
 * arrays on stack) and host-SIGBUS'd (___chkstk_darwin) when mpg123 cloned
 * a decode thread from a worker. Large arrays are heap-allocated below. */
__attribute__((noinline))
static int64_t sys_clone_fork(hv_vcpu_t vcpu, guest_t *g, uint64_t flags,
                              uint64_t child_stack, uint64_t child_sp_el1,
                              int verbose) {
    /* We only support fork-like clone (SIGCHLD) and posix_spawn-like
     * clone (CLONE_VM|CLONE_VFORK|SIGCHLD) */
    int is_vfork = (flags & LINUX_CLONE_VFORK) != 0;
    int shared_vfork = is_vfork && (flags & LINUX_CLONE_VM);
    if (is_vfork && (flags & ~(LINUX_CLONE_VM | LINUX_CLONE_VFORK | 0xffULL)))
        return -LINUX_EINVAL;
    if (is_vfork && vfork_notify_fd >= 0)
        return -LINUX_ENOSYS;
    if (shared_vfork && (g->shm_fd < 0 || g->is_rosetta))
        return -LINUX_ENOSYS;

    fork_pool_start(g->ipa_bits, verbose);

    if (verbose)
        fprintf(stderr, "hl: clone(flags=0x%llx, vfork=%d)\n",
                (unsigned long long)flags, is_vfork);

    pid_t child_host_pid;
    int ipc_sock;
    if (!fork_pool_take(&child_host_pid, &ipc_sock)) {
        int sock_fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sock_fds) < 0) {
            fprintf(stderr, "hl: clone: socketpair failed: %s\n", strerror(errno));
            return -LINUX_ENOMEM;
        }
        int spawn_ret = spawn_fork_child(sock_fds[1], verbose, 0, 0,
                                         &child_host_pid);
        close(sock_fds[1]);
        if (spawn_ret) {
            fprintf(stderr, "hl: clone: posix_spawn failed: %s\n",
                    strerror(spawn_ret));
            close(sock_fds[0]);
            return -LINUX_ENOMEM;
        }
        ipc_sock = sock_fds[0];
    }

    /* Step 4: Assign guest PID to child */
    int64_t child_guest_pid = proc_alloc_pid();
    if (child_guest_pid < 0 ||
        proc_registry_add(child_guest_pid, child_host_pid, proc_get_elf_path()) < 0) {
        fprintf(stderr, "hl: clone: process registry allocation failed\n");
        close(ipc_sock);
        kill(child_host_pid, SIGKILL);
        waitpid(child_host_pid, NULL, 0);
        return -LINUX_EAGAIN;
    }

    /* Step 5: Serialize state to child */

    /* Normal forks use a COW file clone; vfork shares the parent's backing. */
    int snapshot_fd = -1;
    if (!is_vfork && g->shm_fd >= 0 && !g->is_rosetta) {
        snapshot_fd = fork_clone_backing(g->shm_fd);
        if (snapshot_fd < 0 && verbose)
            fprintf(stderr, "hl: clone: backing clone unavailable, copying regions\n");
    }
    int use_shm = shared_vfork ? 2 : snapshot_fd >= 0 ? 1 : 0;

    /* Header */
    ipc_header_t hdr = {
        .magic = IPC_MAGIC_HEADER,
        .version = IPC_VERSION,
        .ipa_bits = g->ipa_bits,
        .has_shm = (uint32_t)use_shm,
        .child_pid = child_guest_pid,
        .parent_pid = proc_get_pid(),
        .guest_size = g->guest_size,
        .brk_base = g->brk_base,
        .brk_current = g->brk_current,
        .stack_base = g->stack_base,
        .stack_top = g->stack_top,
        .mmap_next = g->mmap_next,
        .mmap_end = g->mmap_end,
        .pt_pool_next = g->pt_pool_next,
        .ttbr0 = g->ttbr0,
        /* Rosetta state */
        .is_rosetta = (uint32_t)g->is_rosetta,
        .vfork = (uint32_t)is_vfork,
        .ttbr1 = g->ttbr1,
        .kbuf_gpa = g->kbuf_gpa,
        .mmap_rx_next = g->mmap_rx_next,
        .mmap_rx_end = g->mmap_rx_end,
        .rosetta_guest_base = g->rosetta_guest_base,
        .rosetta_va_base    = g->rosetta_va_base,
        .rosetta_size       = g->rosetta_size,
    };
    if (ipc_write_all(ipc_sock, &hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "hl: clone: failed to send header\n");
        if (snapshot_fd >= 0) close(snapshot_fd);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    int registry_fd = proc_registry_fd();
    if (send_fds(ipc_sock, &registry_fd, 1) < 0) {
        fprintf(stderr, "hl: clone: failed to send process registry\n");
        if (snapshot_fd >= 0) close(snapshot_fd);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Send the snapshot or shared backing via SCM_RIGHTS. */
    if (use_shm) {
        int backing_fd = shared_vfork ? g->shm_fd : snapshot_fd;
        int sent = send_fds(ipc_sock, &backing_fd, 1);
        if (snapshot_fd >= 0) close(snapshot_fd);
        if (sent < 0) {
            fprintf(stderr, "hl: clone: failed to send shm fd\n");
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Registers -- capture current vCPU state */
    ipc_registers_t regs = {0};
    regs.elr_el1   = vcpu_get_sysreg(vcpu, HV_SYS_REG_ELR_EL1);
    regs.sp_el0    = child_stack ? child_stack :
                     vcpu_get_sysreg(vcpu, HV_SYS_REG_SP_EL0);
    regs.spsr_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_SPSR_EL1);
    regs.vbar_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_VBAR_EL1);
    regs.ttbr0_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TTBR0_EL1);
    regs.sctlr_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_SCTLR_EL1);
    regs.tcr_el1   = vcpu_get_sysreg(vcpu, HV_SYS_REG_TCR_EL1);
    regs.mair_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_MAIR_EL1);
    regs.cpacr_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_CPACR_EL1);
    regs.tpidr_el0 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TPIDR_EL0);
    regs.sp_el1    = child_sp_el1 ? child_sp_el1 :
                     vcpu_get_sysreg(vcpu, HV_SYS_REG_SP_EL1);
    regs.ttbr1_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TTBR1_EL1);
    for (int i = 0; i < 31; i++)
        regs.x[i] = vcpu_get_gpr(vcpu, (unsigned)i);

    if (ipc_write_all(ipc_sock, &regs, sizeof(regs)) < 0) {
        fprintf(stderr, "hl: clone: failed to send registers\n");
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Memory regions — skipped entirely in COW path (child has full snapshot) */
    if (use_shm) {
        /* Send 0 regions — child already has all memory via COW */
        uint32_t zero_regions = 0;
        if (ipc_write_all(ipc_sock, &zero_regions, sizeof(zero_regions)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    } else {
        /* Legacy path: enumerate and send used memory regions.
         * Hold mmap_lock during enumeration to get a consistent snapshot
         * of the allocator state (brk_current, mmap_next, etc.). Release
         * before data send to avoid blocking other threads for too long.
         * Lock order: mmap_lock(1) — acquired before fd_lock(3) below. */
        #define MAX_USED_REGIONS (GUEST_MAX_REGIONS + 9)
        used_region_t used[MAX_USED_REGIONS];
        unsigned int shim_sz = proc_get_shim_size();
        pthread_mutex_lock(&mmap_lock);
        int nregions = guest_get_used_regions(g, shim_sz, used, MAX_USED_REGIONS);
        pthread_mutex_unlock(&mmap_lock);
        if (nregions < 0) {
            fprintf(stderr, "hl: clone: too many memory regions\n");
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        uint32_t num_regions = (uint32_t)nregions;
        if (ipc_write_all(ipc_sock, &num_regions, sizeof(num_regions)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        for (int i = 0; i < nregions; i++) {
            ipc_region_header_t rhdr = {
                .offset = used[i].offset,
                .size = used[i].size,
            };
            if (ipc_write_all(ipc_sock, &rhdr, sizeof(rhdr)) < 0) {
                close(ipc_sock);
                return -LINUX_ENOMEM;
            }

            /* Send region data in 1MB chunks */
            uint8_t *src = (uint8_t *)g->host_base + used[i].offset;
            size_t remaining = used[i].size;
            while (remaining > 0) {
                size_t chunk = remaining > ((size_t)1024 * 1024) ? ((size_t)1024 * 1024) : remaining;
                if (ipc_write_all(ipc_sock, src, chunk) < 0) {
                    close(ipc_sock);
                    return -LINUX_ENOMEM;
                }
                src += chunk;
                remaining -= chunk;
            }
        }
    }

    /* FD table -- count open fds and send entries + host fds via SCM_RIGHTS.
     * Note: CLOEXEC FDs are inherited across fork (POSIX semantics).
     * CLOEXEC only takes effect at exec (handled in syscall_exec.c).
     *
     * Heap-allocate the FD_TABLE_SIZE snapshots: on-stack they alone are
     * hundreds of KB and would blow the 512KB default pthread stack if this
     * path were ever reached from a worker vCPU thread. */
    ipc_fd_entry_t *fd_entries = calloc(FD_TABLE_SIZE, sizeof(*fd_entries));
    int *host_fds_to_send = calloc(FD_TABLE_SIZE, sizeof(*host_fds_to_send));
    /* Track which host_fds were duped (need close) vs passed as-is (STDIO) */
    int *host_fds_duped = calloc(FD_TABLE_SIZE, sizeof(*host_fds_duped));
    hl_fork_object_record_t *obj_records =
        calloc(FD_TABLE_SIZE, sizeof(*obj_records));
    int32_t *obj_gfds = calloc(FD_TABLE_SIZE, sizeof(*obj_gfds));
    /* Snapshot of the table taken under fd_lock. Everything that can block
     * (the OSS export, which takes the audio stream mutex, and open()/dup())
     * runs afterwards with the lock released. */
    struct fd_scan {
        int gfd;
        int type;
        int linux_flags;
        int host_fd;
        int dev_index;        /* FD_DEVICE registry index, else -1 */
        hl_open_file_t *of;   /* retained when set; released after use */
    } *scan = calloc(FD_TABLE_SIZE, sizeof(*scan));
    if (!fd_entries || !host_fds_to_send || !host_fds_duped ||
        !obj_records || !obj_gfds || !scan) {
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        free(scan);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    uint32_t num_fds = 0;
    uint32_t num_objects = 0;

    /* Pass 1: snapshot the FD table under fd_lock. Nothing here blocks.
     *
     * The OSS export must NOT run here: it takes the audio stream mutex,
     * which CLAUDE.md documents as a leaf lock to be taken only after
     * releasing fd_lock. A writer parked in hl_audio_stream_write() holds
     * that mutex across a wait that only the Core Audio callback ends, so
     * exporting under fd_lock could block every FD syscall on every vCPU
     * thread indefinitely. Retain the open-file so it stays alive once the
     * lock is dropped. */
    int nscan = 0;
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FD_TABLE_SIZE; i++) {
        if (fd_table[i].type == FD_CLOSED) continue;
        scan[nscan].gfd         = i;
        scan[nscan].type        = fd_table[i].type;
        scan[nscan].linux_flags = fd_table[i].linux_flags;
        scan[nscan].host_fd     = fd_table[i].host_fd;
        scan[nscan].dev_index   = (fd_table[i].type == FD_DEVICE)
                                ? hl_device_node_index(fd_table[i].dir) : -1;
        scan[nscan].of          = NULL;
        if (fd_table[i].of && hl_oss_fd_needs_recreate(fd_table[i].type)) {
            scan[nscan].of = fd_table[i].of;
            hl_open_file_retain(scan[nscan].of);
        }
        nscan++;
    }
    pthread_mutex_unlock(&fd_lock);

    /* Pass 2: blocking work with fd_lock released. */
    for (int s = 0; s < nscan; s++) {
        int i = scan[s].gfd;
        int host_fd;
        int was_duped = 0;
        int has_object = 0;
        int recreate_epoll = 0;

        if (scan[s].of) {
            /* OSS / synthetic: export open-file config; do NOT share stream FDs.
             * Take the placeholder fd first — committing num_objects before it
             * could leave an object record with no matching FD entry. */
            hl_fork_object_record_t rec;
            if (hl_oss_fork_export(scan[s].of, &rec) != 0) {
                hl_open_file_release(scan[s].of);
                continue;
            }
            host_fd = open("/dev/null", O_RDWR);
            if (host_fd < 0) {
                hl_open_file_release(scan[s].of);
                continue;
            }
            has_object = 1;
            obj_gfds[num_objects] = i;
            obj_records[num_objects] = rec;
            num_objects++;
            was_duped = 1;
            hl_open_file_release(scan[s].of);
        } else if (scan[s].type == FD_EPOLL) {
            /* kqueue fds cannot be sent with SCM_RIGHTS on Darwin.  Preserve
             * the 1:1 descriptor framing with a transferable placeholder;
             * IPC v7 sends the semantic epoll state after the object graph. */
            host_fd = open("/dev/null", O_RDWR);
            if (host_fd < 0) continue;
            recreate_epoll = 1;
            was_duped = 1;
        } else if (scan[s].type != FD_STDIO) {
            /* Dup the fd so child gets its own copy */
            if (scan[s].host_fd < 0) continue;
            int duped = dup(scan[s].host_fd);
            if (duped < 0) continue; /* Skip entry if dup fails */
            host_fd = duped;
            was_duped = 1;
        } else {
            /* For stdio, send the actual fd (0, 1, 2) */
            host_fd = scan[s].host_fd;
        }

        fd_entries[num_fds].guest_fd = i;
        fd_entries[num_fds].type = scan[s].type;
        fd_entries[num_fds].linux_flags = scan[s].linux_flags;
        /* FD_DEVICE never has an open-file object, so `pad` is free to carry
         * the registry-node index — the child re-derives its .dir from it so
         * fstat on an inherited /dev fd keeps the Linux device numbers (V6).
         * -1 stays -1 (no node). */
        if (scan[s].type == FD_DEVICE)
            fd_entries[num_fds].pad = scan[s].dev_index;
        else if (recreate_epoll)
            fd_entries[num_fds].pad = IPC_FD_RECREATE_EPOLL;
        else
            fd_entries[num_fds].pad = has_object ? IPC_FD_HAS_OBJECT : 0;
        host_fds_to_send[num_fds] = host_fd;
        host_fds_duped[num_fds] = was_duped;
        num_fds++;
    }
    free(scan);
    scan = NULL;
    int num_host_fds = (int)num_fds; /* 1:1 with fd_entries */

    if (ipc_write_all(ipc_sock, &num_fds, sizeof(num_fds)) < 0) {
        for (uint32_t fi = 0; fi < num_fds; fi++)
            if (host_fds_duped[fi]) close(host_fds_to_send[fi]);
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    if (num_fds > 0) {
        if (ipc_write_all(ipc_sock, fd_entries, num_fds * sizeof(ipc_fd_entry_t)) < 0) {
            for (uint32_t fi = 0; fi < num_fds; fi++)
                if (host_fds_duped[fi]) close(host_fds_to_send[fi]);
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        /* Send host FDs via SCM_RIGHTS */
        if (send_fds(ipc_sock, host_fds_to_send, num_host_fds) < 0) {
            fprintf(stderr, "hl: clone: failed to send fds via SCM_RIGHTS\n");
            for (uint32_t fi = 0; fi < num_fds; fi++) {
                if (host_fds_duped[fi])
                    close(host_fds_to_send[fi]);
            }
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        /* Close duped fds in parent.  The host_fds_duped[] array
         * tracks which entries were dup()'d (1:1 with fd_entries). */
        for (uint32_t fi = 0; fi < num_fds; fi++) {
            if (host_fds_duped[fi])
                close(host_fds_to_send[fi]);
        }
    }

    /* IPC v5 object graph after SCM_RIGHTS (even if num_fds==0 send count). */
    if (ipc_write_all(ipc_sock, &num_objects, sizeof(num_objects)) < 0) {
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    for (uint32_t oi = 0; oi < num_objects; oi++) {
        if (ipc_write_all(ipc_sock, &obj_gfds[oi], sizeof(obj_gfds[oi])) < 0 ||
            ipc_write_all(ipc_sock, &obj_records[oi], sizeof(obj_records[oi])) < 0) {
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "export gfd=%d kind=%u policy=recreate-empty",
                     (int)obj_gfds[oi], obj_records[oi].kind);
    }

    if (send_epoll_states(ipc_sock, fd_entries, num_fds) < 0) {
        fprintf(stderr, "hl: clone: failed to send epoll state\n");
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    free(fd_entries);
    free(host_fds_to_send);
    free(host_fds_duped);
    free(obj_records);
    free(obj_gfds);
    fd_entries = NULL;
    host_fds_to_send = NULL;
    host_fds_duped = NULL;
    obj_records = NULL;
    obj_gfds = NULL;

    /* Process info: cwd + umask (+ VFS config for rooted mode) */
    char cwd[LINUX_PATH_MAX] = {0};
    if (hl_vfs_mode() == HL_FS_ROOTED) {
        const char *gcwd = hl_vfs_cwd();
        if (gcwd) snprintf(cwd, sizeof(cwd), "%s", gcwd);
    } else {
        getcwd(cwd, sizeof(cwd));
    }
    mode_t cur_umask = umask(0);
    umask(cur_umask);
    uint32_t umask_val = (uint32_t)cur_umask;

    if (ipc_write_all(ipc_sock, cwd, sizeof(cwd)) < 0 ||
        ipc_write_all(ipc_sock, &umask_val, sizeof(umask_val)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* VFS config reconstruction (mounts + mode + cwd). Heap-allocate:
     * hl_vfs_t is ~0.5MB (64 mounts × path pairs) — too big for worker stacks. */
    {
        hl_vfs_t *vfs_snap = calloc(1, sizeof(*vfs_snap));
        if (!vfs_snap) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        int werr;
        if (is_vfork) {
            if (hl_vfs_fork_export_compact(vfs_snap) < 0) {
                fprintf(stderr, "hl: clone: invalid VFS mount count\n");
                free(vfs_snap);
                close(ipc_sock);
                return -LINUX_EINVAL;
            }
            int32_t nmounts = vfs_snap->nmounts;
            size_t mounts_size = (size_t)nmounts * sizeof(vfs_snap->mounts[0]);
            size_t tail = sizeof(*vfs_snap) - offsetof(hl_vfs_t, cwd);
            void *tail_data = (char *)vfs_snap + offsetof(hl_vfs_t, cwd);
            werr = ipc_write_all(ipc_sock, &vfs_snap->mode, sizeof(vfs_snap->mode)) < 0 ||
                   ipc_write_all(ipc_sock, &nmounts, sizeof(nmounts)) < 0 ||
                   ipc_write_all(ipc_sock, vfs_snap->mounts, mounts_size) < 0 ||
                   ipc_write_all(ipc_sock, tail_data, tail) < 0 ? -1 : 0;
            if (hl_trace_on(HL_TRACE_FORK))
                hl_trace(HL_TRACE_FORK, "vfork VFS bytes=%zu (full=%zu)",
                         sizeof(vfs_snap->mode) + sizeof(nmounts) + mounts_size + tail,
                         sizeof(*vfs_snap));
        } else {
            hl_vfs_fork_export(vfs_snap);
            werr = ipc_write_all(ipc_sock, vfs_snap, sizeof(*vfs_snap));
        }
        free(vfs_snap);
        if (werr < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Attached SysV SHM segments. They must stay SHARED across fork, but the
     * Stage-2 override lives in the parent's VM only and the segment table is
     * process-local, so without this the child silently resolved SHM guest
     * VAs to its own COW copy of primary RAM. */
    {
        int shm_max = hl_shm_fork_max();
        hl_shm_fork_rec_t *shm_recs =
            calloc((size_t)shm_max, sizeof(*shm_recs));
        if (!shm_recs) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        int32_t nshm = (int32_t)hl_shm_fork_export(shm_recs, shm_max);
        if (ipc_write_all(ipc_sock, &nshm, sizeof(nshm)) < 0 ||
            (nshm > 0 && ipc_write_all(ipc_sock, shm_recs,
                                       (size_t)nshm * sizeof(*shm_recs)) < 0)) {
            free(shm_recs);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        free(shm_recs);
    }

    /* Sysroot path (for dynamic linker library resolution) */
    char sysroot_ipc[LINUX_PATH_MAX] = {0};
    const char *sr = proc_get_sysroot();
    if (sr) strncpy(sysroot_ipc, sr, sizeof(sysroot_ipc) - 1);
    if (ipc_write_all(ipc_sock, sysroot_ipc, sizeof(sysroot_ipc)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* ELF path (for /proc/self/exe) and hl path (for rosettad spawn) */
    char elf_path_ipc[LINUX_PATH_MAX] = {0};
    const char *ep = proc_get_elf_path();
    if (ep) strncpy(elf_path_ipc, ep, sizeof(elf_path_ipc) - 1);
    char hl_path_ipc[LINUX_PATH_MAX] = {0};
    const char *hp = proc_get_hl_path();
    if (hp) strncpy(hl_path_ipc, hp, sizeof(hl_path_ipc) - 1);
    if (ipc_write_all(ipc_sock, elf_path_ipc, sizeof(elf_path_ipc)) < 0 ||
        ipc_write_all(ipc_sock, hl_path_ipc, sizeof(hl_path_ipc)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Cmdline (for /proc/self/cmdline) */
    size_t cmdline_len = 0;
    const char *cmdline = proc_get_cmdline(&cmdline_len);
    uint32_t cmdline_len_u32 = (uint32_t)cmdline_len;
    if (ipc_write_all(ipc_sock, &cmdline_len_u32, sizeof(cmdline_len_u32)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (cmdline_len_u32 > 0 && cmdline) {
        if (ipc_write_all(ipc_sock, cmdline, cmdline_len_u32) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Semantic region tracking */
    uint32_t num_guest_regions = (uint32_t)g->nregions;
    if (ipc_write_all(ipc_sock, &num_guest_regions, sizeof(num_guest_regions)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_guest_regions > 0) {
        if (ipc_write_all(ipc_sock, g->regions,
                          num_guest_regions * sizeof(guest_region_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* VA aliases (for rosetta high-VA mappings).
     * Without these, fork children in rosetta mode can't resolve
     * high virtual addresses via guest_ptr/read/write. */
    uint32_t num_aliases = (uint32_t)g->naliases;
    if (ipc_write_all(ipc_sock, &num_aliases, sizeof(num_aliases)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_aliases > 0) {
        if (ipc_write_all(ipc_sock, g->va_aliases,
                          num_aliases * sizeof(guest_va_alias_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Preannounced regions (rosetta /proc/self/maps entries) */
    uint32_t num_preannounced = (uint32_t)g->npreannounced;
    if (ipc_write_all(ipc_sock, &num_preannounced, sizeof(num_preannounced)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_preannounced > 0) {
        if (ipc_write_all(ipc_sock, g->preannounced,
                          num_preannounced * sizeof(guest_region_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Signal state */
    const signal_state_t *sig = signal_get_state();
    if (ipc_write_all(ipc_sock, sig, sizeof(signal_state_t)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Shim blob (needed for child exec) */
    const unsigned char *shim_ptr = proc_get_shim_blob();
    uint32_t shim_size_u32 = proc_get_shim_size();
    if (ipc_write_all(ipc_sock, &shim_size_u32, sizeof(shim_size_u32)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (shim_size_u32 > 0 && shim_ptr) {
        if (ipc_write_all(ipc_sock, shim_ptr, shim_size_u32) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* IPC v8: flock(2) sidecar state (see flock_ns.h): the
     * degraded-mode decision, one record per guest fd slot that owns
     * a sidecar description (at most FD_TABLE_SIZE), and — when
     * there are records — the sidecar fd references themselves, in
     * one SCM_RIGHTS batch.  SCM_RIGHTS shares the parent's open
     * file descriptions with the child (Linux fork() semantics: one
     * lock entity, COW fd tables); the parent keeps its own fds. */
    {
        hl_flock_export_t *flock_buf =
            calloc(FD_TABLE_SIZE, sizeof(hl_flock_export_t));
        int *flock_fds = calloc(FD_TABLE_SIZE, sizeof(int));
        int *flock_dups = calloc(FD_TABLE_SIZE, sizeof(int));
        int native = 0;
        uint32_t nflock_u32;
        int nflock = 0;

        if (!flock_buf || !flock_fds || !flock_dups)
            goto err_flock;
        /* Snapshot and dup in one critical section: once fd_lock
         * drops, a concurrent close can retire a sidecar and recycle
         * its number — the dups hold the open file descriptions
         * alive until the send completes. */
        pthread_mutex_lock(&fd_lock);
        nflock = hl_flock_fork_export(flock_buf, flock_fds, &native,
                                      FD_TABLE_SIZE);
        if (nflock > 0) {
            for (int fi = 0; fi < nflock; fi++)
                flock_dups[fi] = dup(flock_fds[fi]);
            for (int fi = 0; fi < nflock; fi++) {
                if (flock_dups[fi] < 0) {
                    /* Host fd exhaustion: no flock state crosses
                     * this fork (best effort — the same policy the
                     * guest fd table above applies to its dups). */
                    for (int fj = 0; fj < fi; fj++)
                        close(flock_dups[fj]);
                    free(flock_dups);
                    flock_dups = NULL;
                    nflock = 0;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&fd_lock);
        nflock_u32 = (uint32_t)nflock;
        if (ipc_write_all(ipc_sock, &native, sizeof(native)) < 0 ||
            ipc_write_all(ipc_sock, &nflock_u32, sizeof(nflock_u32)) < 0)
            goto err_flock;
        for (int fi = 0; fi < nflock; fi++) {
            if (ipc_write_all(ipc_sock, &flock_buf[fi],
                              sizeof(hl_flock_export_t)) < 0)
                goto err_flock;
        }
        if (nflock > 0 &&
            send_fds(ipc_sock, flock_dups, nflock) < 0) {
            fprintf(stderr, "hl: clone: failed to send flock sidecar "
                    "fds via SCM_RIGHTS\n");
            goto err_flock;
        }
        if (flock_dups) {
            for (int fi = 0; fi < nflock; fi++)
                close(flock_dups[fi]);
        }
        free(flock_buf);
        free(flock_fds);
        free(flock_dups);
        goto done_flock;
    err_flock:
        if (flock_dups) {
            for (int fi = 0; fi < nflock; fi++)
                close(flock_dups[fi]);
        }
        free(flock_buf);
        free(flock_fds);
        free(flock_dups);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    done_flock:
        ;
    }

    /* Sentinel */
    uint32_t sentinel = IPC_MAGIC_SENTINEL;
    if (ipc_write_all(ipc_sock, &sentinel, sizeof(sentinel)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Step 6: Record child in process table */
    proc_register_child(child_host_pid, child_guest_pid);

    /* The child closes the socket on exit or after detaching for exec. */
    if (is_vfork) {
        char byte;
        ssize_t n;
        do {
            n = read(ipc_sock, &byte, 1);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            fprintf(stderr, "hl: vfork synchronization failed: %s\n",
                    strerror(errno));
            kill(child_host_pid, SIGKILL);
            int status;
            if (waitpid(child_host_pid, &status, 0) >= 0)
                proc_mark_child_exited(child_host_pid, status);
        }
    }
    close(ipc_sock);

    if (verbose)
        fprintf(stderr, "hl: clone: child pid=%lld (host=%d)\n",
                (long long)child_guest_pid, child_host_pid);

    return child_guest_pid;
}

int64_t sys_clone(hv_vcpu_t vcpu, guest_t *g, uint64_t flags,
                  uint64_t child_stack, uint64_t ptid_gva,
                  uint64_t tls, uint64_t ctid_gva, int verbose) {
    /* CLONE_THREAD: create a new thread in the same VM (not a new process).
     * Must stay a thin dispatcher — see sys_clone_fork comment about stack. */
    if (flags & LINUX_CLONE_THREAD) {
        return sys_clone_thread(vcpu, g, flags, child_stack,
                                ptid_gva, tls, ctid_gva, verbose);
    }

    /* CLONE_VM without CLONE_THREAD: create an in-process VM-clone child.
     * Used by Rosetta's two-process JIT: the inferior shares guest memory
     * but has a separate TID and is waitable via wait4/ptrace. */
    if ((flags & LINUX_CLONE_VM) && !(flags & LINUX_CLONE_VFORK)) {
        return sys_clone_vm(vcpu, g, flags, child_stack,
                            ptid_gva, tls, ctid_gva, verbose);
    }

    uint64_t child_sp_el1 = 0;
    if (flags & LINUX_CLONE_VFORK) {
        child_sp_el1 = thread_alloc_sp_el1();
        if (!child_sp_el1) return -LINUX_ENOMEM;
    }
    int64_t result = sys_clone_fork(vcpu, g, flags, child_stack,
                                    child_sp_el1, verbose);
    if (child_sp_el1) thread_free_sp_el1(child_sp_el1);
    return result;
}
