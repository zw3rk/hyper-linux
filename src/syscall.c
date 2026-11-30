/* syscall.c — Linux aarch64 syscall dispatch and core infrastructure for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Core infrastructure: FD table, errno translation, flag translation,
 * memory syscalls (brk/mmap), and the main dispatch switch. Individual
 * syscall handlers live in focused modules:
 *   syscall_fs.c   — filesystem operations
 *   syscall_io.c   — read/write, ioctl, splice, sendfile
 *   syscall_poll.c — ppoll, pselect6, epoll (kqueue emulation)
 *   syscall_fd.c   — eventfd, signalfd, timerfd (special FD types)
 *   syscall_time.c — clock, nanosleep, timers
 *   syscall_sys.c  — uname, getrandom, sysinfo, resource limits
 *   syscall_proc.c — fork/exec/wait, process management
 *   syscall_signal.c — signal delivery, rt_sigaction
 *   syscall_net.c  — socket networking
 */
#include "syscall.h"
#include "syscall_internal.h"
#include "syscall_shm.h"
#include "syscall_fs.h"
#include "syscall_io.h"
#include "syscall_poll.h"
#include "syscall_fd.h"
#include "syscall_time.h"
#include "syscall_sys.h"
#include "syscall_proc.h"
#include "syscall_exec.h"
#include "fork_ipc.h"
#include "syscall_signal.h"
#include "syscall_net.h"
#include "syscall_inotify.h"
#include "futex.h"
#include "thread.h"
#include "fd_object.h"
#include "flock_ns.h"
#include "trace.h"
#include "vfs.h"
#include "device.h"
#include "audio.h"
#include "syscall_stats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/file.h>           /* flock() */
#include <dirent.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>

/* ---------- Thread-safety locks ---------- */

/* Protects mmap/brk bump allocators and page table extension. Multiple
 * threads may call mmap/brk concurrently; without this lock they could
 * get overlapping allocations or corrupt page table structures. */
pthread_mutex_t mmap_lock = PTHREAD_MUTEX_INITIALIZER; /* Lock order: 1 */

/* Protects the FD table (fd_alloc, fd_alloc_at, fd_alloc_from, sys_close).
 * File descriptor operations from concurrent threads must be serialized. */
pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER; /* Lock order: 3 */

/* ---------- Global verbose flag (set by hl.c main) ---------- */
int hl_verbose = 0;
/* Parent's opt-in watchdog timeout (seconds; 0 = off). Read when building a
 * --fork-child argv so posix_spawn children inherit it — the child argv is
 * assembled in fork_ipc.c, not hl.c. */
int hl_watchdog_timeout_sec = 0;
int hl_umask_dir = 0;
int hl_umask_file = 0;

/* ---------- Guest identity mapping (see syscall_internal.h) ---------- */
/* Modeled on Linux user namespaces: a current guest uid/gid plus
 * uid_map-style host<->guest range entries.  Defaults match the
 * identity upstream hl always presented (1000/1000, no entries). */
#define HL_ID_MAP_MAX 16

static int      id_have_user = 0;
static uint32_t id_guest_uid = 1000, id_guest_gid = 1000;
static uid_t    id_host_uid;   /* invoking user, captured at first set() */
static gid_t    id_host_gid;
static hl_id_map_t id_uid_maps[HL_ID_MAP_MAX];
static int     id_nuid_maps;
static hl_id_map_t id_gid_maps[HL_ID_MAP_MAX];
static int     id_ngid_maps;

void hl_id_set(uint32_t uid, uint32_t gid) {
    if (!id_have_user) {
        id_host_uid = (uid_t)getuid();
        id_host_gid = (gid_t)getgid();
    }
    id_guest_uid = uid;
    id_guest_gid = gid;
    id_have_user = 1;
}
int hl_id_user_set(void) { return id_have_user; }
int hl_id_mapped(void) {
    return id_have_user || id_nuid_maps > 0 || id_ngid_maps > 0;
}
uint32_t hl_id_guest_uid(void) { return id_guest_uid; }
uint32_t hl_id_guest_gid(void) { return id_guest_gid; }

int hl_id_map_uid_add(uint32_t host_start, uint32_t guest_start,
                      uint32_t host_count, uint32_t guest_count) {
    if (host_count == 0 || guest_count == 0 ||
        id_nuid_maps >= HL_ID_MAP_MAX)
        return -1;
    if (host_start + host_count < host_start ||
        guest_start + guest_count < guest_start)
        return -1;   /* range overflow */
    hl_id_map_t *m = &id_uid_maps[id_nuid_maps++];
    m->host_start = host_start;
    m->guest_start = guest_start;
    m->host_count = host_count;
    m->guest_count = guest_count;
    return 0;
}
int hl_id_map_gid_add(uint32_t host_start, uint32_t guest_start,
                      uint32_t host_count, uint32_t guest_count) {
    if (host_count == 0 || guest_count == 0 ||
        id_ngid_maps >= HL_ID_MAP_MAX)
        return -1;
    if (host_start + host_count < host_start ||
        guest_start + guest_count < guest_start)
        return -1;   /* range overflow */
    hl_id_map_t *m = &id_gid_maps[id_ngid_maps++];
    m->host_start = host_start;
    m->guest_start = guest_start;
    m->host_count = host_count;
    m->guest_count = guest_count;
    return 0;
}

/* Bidirectional range lookup: explicit entries first (first match
 * wins, cf. the kernel's uid_map), then the implicit self entry the
 * --user gives, then pass-through.  (uid_t)-1, the chown
 * "keep owner" sentinel, always passes through.
 *
 * Entries are asymmetric: each side has its own width.  In the wider
 * direction each value maps to its positional partner; in the reverse
 * (narrower) direction everything collapses to the range start,
 * exactly like a real uid_map where the mapped-in range has one entry. */
static uint32_t id_translate(const hl_id_map_t *maps, int n, uint32_t v,
                             int from_host, int is_gid) {
    if (v == UINT32_MAX)
        return v;
    for (int i = 0; i < n; i++) {
        uint32_t in_start = from_host ? maps[i].host_start
                                      : maps[i].guest_start;
        uint32_t out_start = from_host ? maps[i].guest_start
                                       : maps[i].host_start;
        uint32_t in_count = from_host ? maps[i].host_count
                                      : maps[i].guest_count;
        uint32_t out_count = from_host ? maps[i].guest_count
                                       : maps[i].host_count;
        if (v < in_start)
            continue;
        uint32_t off = v - in_start;
        if (off >= in_count)
            continue;
        if (off >= out_count)
            off = out_count - 1;   /* reverse: collapse to range start */
        return out_start + off;
    }
    if (id_have_user) {
        /* The --user self entry covers both axes: the invoking host
         * uid<->guest uid and host gid<->guest gid. */
        uint32_t host_v = is_gid ? (uint32_t)id_host_gid
                                 : (uint32_t)id_host_uid;
        uint32_t guest_v = is_gid ? id_guest_gid : id_guest_uid;
        if (from_host) {
            if (v == host_v)
                return guest_v;
        } else if (v == guest_v) {
            return host_v;
        }
    }
    return v;
}

uint32_t hl_id_host_to_guest_uid(uid_t host_uid) {
    return id_translate(id_uid_maps, id_nuid_maps, (uint32_t)host_uid, 1, 0);
}
uint32_t hl_id_host_to_guest_gid(gid_t host_gid) {
    return id_translate(id_gid_maps, id_ngid_maps, (uint32_t)host_gid, 1, 1);
}
uint32_t hl_id_guest_to_host_uid(uint32_t guest_uid) {
    return id_translate(id_uid_maps, id_nuid_maps, guest_uid, 0, 0);
}
uint32_t hl_id_guest_to_host_gid(uint32_t guest_gid) {
    return id_translate(id_gid_maps, id_ngid_maps, guest_gid, 0, 1);
}

int hl_id_uid_map_count(void) { return id_nuid_maps; }
int hl_id_uid_map_get(int i, hl_id_map_t *out) {
    if (i < 0 || i >= id_nuid_maps)
        return -1;
    *out = id_uid_maps[i];
    return 0;
}
int hl_id_gid_map_count(void) { return id_ngid_maps; }
int hl_id_gid_map_get(int i, hl_id_map_t *out) {
    if (i < 0 || i >= id_ngid_maps)
        return -1;
    *out = id_gid_maps[i];
    return 0;
}

/* ---------- FD table ---------- */
fd_entry_t fd_table[FD_TABLE_SIZE];

/* Bitmap for O(1) lowest-free-FD allocation. A set bit means the FD
 * is free (FD_CLOSED). Using __builtin_ctzll on each word finds the
 * lowest free FD in O(1) per word, vs O(FD_TABLE_SIZE) linear scan. */
#define FD_BITMAP_WORDS (FD_TABLE_SIZE / 64)
static uint64_t fd_free_bitmap[FD_BITMAP_WORDS];

static inline void fd_bitmap_set_free(int fd) {
    fd_free_bitmap[fd / 64] |= (1ULL << (fd % 64));
}

static inline void fd_bitmap_set_used(int fd) {
    fd_free_bitmap[fd / 64] &= ~(1ULL << (fd % 64));
}

void syscall_init(void) {
    memset(fd_table, 0, sizeof(fd_table));
    signal_init();

    /* Initialize special FD subsystems (eventfd, signalfd, timerfd,
     * inotify).  Must happen before any guest code runs so that
     * concurrent CLONE_THREAD callers don't race on lazy init. */
    eventfd_init();
    signalfd_init();
    timerfd_init();
    inotify_init();
    wakeup_pipe_init();

    /* Mark all FDs as free in bitmap */
    memset(fd_free_bitmap, 0xFF, sizeof(fd_free_bitmap));

    /* Pre-open stdin/stdout/stderr with open-file objects for dup/fork safety. */
    for (int i = 0; i < 3; i++) {
        int hfd = (i == 0) ? STDIN_FILENO :
                  (i == 1) ? STDOUT_FILENO : STDERR_FILENO;
        /* Seed the guest-visible status flags from the real descriptor.
         * Hard-coding 0 made stdout and stderr report O_RDONLY to anything
         * reading status_flags. */
        int hfl = fcntl(hfd, F_GETFL);
        uint32_t sf = (hfl < 0) ? 0 : (uint32_t)mac_to_linux_status_flags(hfl);
        hl_open_file_t *of = hl_open_file_create(FD_STDIO, &hl_fd_ops_host_file,
                                                 sf, NULL);
        hl_descriptor_t *d = of
            ? hl_descriptor_create(of, hfd, 0, FD_STDIO, NULL) : NULL;
        fd_table[i] = (fd_entry_t){
            .type = FD_STDIO,
            .host_fd = hfd,
            .linux_flags = 0,
            .dir = NULL,
            .of = of,
            .desc = d,
        };
        fd_bitmap_set_used(i);
    }

    hl_vfs_init_defaults();
    hl_audio_init();
    hl_device_init();
}

/* ---------- FD helpers ---------- */

/* Find the lowest free FD >= minfd using the bitmap.
 * Returns -1 if no free FD exists at or above minfd.
 * Caller must hold fd_lock. */
static int fd_bitmap_find_free(int minfd) {
    if (minfd < 0) minfd = 0;
    if (minfd >= FD_TABLE_SIZE) return -1;
    int word = minfd / 64;
    int bit  = minfd % 64;

    /* Check the partial first word (mask out bits below minfd) */
    uint64_t masked = fd_free_bitmap[word] & (~0ULL << bit);
    if (masked) {
        int fd = word * 64 + __builtin_ctzll(masked);
        return (fd < FD_TABLE_SIZE) ? fd : -1;
    }

    /* Check remaining full words */
    for (word++; word < FD_BITMAP_WORDS; word++) {
        if (fd_free_bitmap[word]) {
            int fd = word * 64 + __builtin_ctzll(fd_free_bitmap[word]);
            return (fd < FD_TABLE_SIZE) ? fd : -1;
        }
    }
    return -1;
}

/* Allocate the lowest available FD. Returns -1 if table is full. */
int fd_alloc(int type, int host_fd) {
    pthread_mutex_lock(&fd_lock);
    int fd = fd_bitmap_find_free(0);
    if (fd >= 0) {
        fd_bitmap_set_used(fd);
        fd_table[fd].type = type;
        fd_table[fd].host_fd = host_fd;
        fd_table[fd].linux_flags = 0;
        fd_table[fd].dir = NULL;
        fd_table[fd].of = NULL;
        fd_table[fd].desc = NULL;
    }
    pthread_mutex_unlock(&fd_lock);
    return fd;
}

/* Allocate the lowest available FD >= minfd. Returns -1 if none available. */
int fd_alloc_from(int minfd, int type, int host_fd) {
    pthread_mutex_lock(&fd_lock);
    int fd = fd_bitmap_find_free(minfd);
    if (fd >= 0) {
        fd_bitmap_set_used(fd);
        fd_table[fd].type = type;
        fd_table[fd].host_fd = host_fd;
        fd_table[fd].linux_flags = 0;
        fd_table[fd].dir = NULL;
        fd_table[fd].of = NULL;
        fd_table[fd].desc = NULL;
    }
    pthread_mutex_unlock(&fd_lock);
    return fd;
}

/* Allocate a specific FD slot. Properly cleans up any existing entry
 * (including DIR* for directory FDs) before overwriting.
 * Returns -1 if out of range. */
int fd_alloc_at(int fd, int type, int host_fd) {
    if (fd < 0 || fd >= FD_TABLE_SIZE) return -1;

    /* Snapshot old slot state under fd_lock, then replace atomically.
     * Cleanup happens AFTER releasing fd_lock to avoid lock ordering
     * violation: cleanup functions acquire sfd_lock/inotify_lock. */
    int old_type = FD_CLOSED;
    int old_host_fd = -1;
    hl_dir_stream_t *old_dir = NULL;
    void *old_epoll = NULL;

    pthread_mutex_lock(&fd_lock);
    if (fd_table[fd].type != FD_CLOSED) {
        old_type = fd_table[fd].type;
        old_host_fd = fd_table[fd].host_fd;
        if (fd_table[fd].dir) {
            if (old_type == FD_DIR)
                old_dir = fd_table[fd].dir;
            else if (old_type == FD_EPOLL || old_type == FD_VIRTUAL_DIR)
                old_epoll = fd_table[fd].dir;   /* plain free() below */
        }
        /* The slot is overwritten: retire any flock(2)-namespace lock
         * it held (fd_lock held; non-blocking only — see flock_ns.h). */
        hl_flock_fd_released(fd);
    }
    hl_descriptor_t *old_desc = fd_table[fd].desc;
    hl_open_file_t *old_of = fd_table[fd].of;
    if (old_desc)
        atomic_store(&old_desc->removed, true);

    fd_table[fd].type = type;
    fd_table[fd].host_fd = host_fd;
    fd_table[fd].linux_flags = 0;
    fd_table[fd].dir = NULL;
    fd_table[fd].of = NULL;
    fd_table[fd].desc = NULL;
    fd_bitmap_set_used(fd);
    pthread_mutex_unlock(&fd_lock);

    /* Clean up old resources outside fd_lock */
    if (old_desc) {
        hl_descriptor_release(old_desc);
    } else if (old_type != FD_CLOSED) {
        if (old_dir)   hl_dir_stream_release(old_dir);
        if (old_epoll) free(old_epoll);
        if (old_of) hl_open_file_release(old_of);
        switch (old_type) {
        case FD_EVENTFD:  eventfd_close(fd);  break;
        case FD_SIGNALFD: signalfd_close(fd); break;
        case FD_TIMERFD:  timerfd_close(fd);  break;
        case FD_INOTIFY:  inotify_close(fd);  break;
        default: break;
        }
        /* Don't close host stdin/stdout/stderr — hl uses them for
         * diagnostics. The guest may dup2() over fd 0/1/2 but the
         * host process still needs the original stdio fds. */
        if (old_type != FD_STDIO)
            close(old_host_fd);
    }

    return fd;
}

/* Internal: mark fd closed with fd_lock already held.
 * Clear host_fd and dir BEFORE marking the slot free in the bitmap.
 * Otherwise another thread could fd_alloc() this slot, populate it
 * with a new host_fd/dir, and then our stale writes would corrupt
 * the new entry. */
void fd_mark_closed_unlocked(int fd) {
    /* fd_lock held by contract (see syscall_internal.h).  Retire any
     * flock(2)-namespace lock this slot held (non-blocking only —
     * see flock_ns.h). */
    hl_flock_fd_released(fd);
    fd_table[fd].type = FD_CLOSED;
    fd_table[fd].host_fd = -1;
    fd_table[fd].dir = NULL;
    fd_table[fd].linux_flags = 0;
    fd_table[fd].of = NULL;
    fd_table[fd].desc = NULL;
    fd_bitmap_set_free(fd);
}

void fd_mark_closed(int fd) {
    pthread_mutex_lock(&fd_lock);
    fd_mark_closed_unlocked(fd);
    pthread_mutex_unlock(&fd_lock);
}

/* Atomically snapshot an fd entry and mark it closed.  Returns 1 if the
 * slot was open (snapshot written to *out), 0 if already closed.  This
 * eliminates the TOCTOU race where two concurrent sys_close() calls
 * both snapshot the same open entry and double-close the host fd. */
int fd_snapshot_and_close(int fd, fd_entry_t *out) {
    if (fd < 0 || fd >= FD_TABLE_SIZE) return 0;
    pthread_mutex_lock(&fd_lock);
    if (fd_table[fd].type == FD_CLOSED) {
        pthread_mutex_unlock(&fd_lock);
        return 0;
    }
    *out = fd_table[fd];
    if (out->desc)
        atomic_store(&out->desc->removed, true);
    /* Slot is being closed: retire any flock(2)-namespace lock it
     * held (fd_lock held; non-blocking only — see flock_ns.h). */
    hl_flock_fd_released(fd);
    /* Detach from table; caller owns snapshot (desc/of/dir/host_fd). */
    fd_table[fd].type = FD_CLOSED;
    fd_table[fd].host_fd = -1;
    fd_table[fd].dir = NULL;
    fd_table[fd].linux_flags = 0;
    fd_table[fd].of = NULL;
    fd_table[fd].desc = NULL;
    fd_bitmap_set_free(fd);
    pthread_mutex_unlock(&fd_lock);
    return 1;
}

/* Look up a guest FD. Returns host FD or -1 if invalid. */
int fd_to_host(int guest_fd) {
    if (guest_fd < 0 || guest_fd >= FD_TABLE_SIZE)
        return -1;
    if (fd_table[guest_fd].type == FD_CLOSED)
        return -1;
    return fd_table[guest_fd].host_fd;
}

/* ---------- Linux errno translation ---------- */

/* Convert macOS errno to the equivalent Linux errno value.
 * macOS and Linux errno values diverge starting around errno 35.
 * Returns the negative Linux errno for direct use as a syscall return. */
int64_t linux_errno(void) {
    int e = errno;

    /* Values 1-34 are mostly identical between macOS and Linux, with
     * specific exceptions handled below. For values >= 35 the mapping
     * diverges significantly — a translation table is required. */
    switch (e) {
    /* macOS-specific values that differ from Linux */
    case EAGAIN:       return -LINUX_EAGAIN;       /* mac 35 → linux 11 */
    case EBUSY:        return -LINUX_EBUSY;        /* mac 16 → linux 16 (same) */
    case EEXIST:       return -LINUX_EEXIST;       /* mac 17 → linux 17 (same) */
    case EXDEV:        return -LINUX_EXDEV;        /* mac 18 → linux 18 (same) */
    case ENODEV:       return -LINUX_ENODEV;       /* mac 19 → linux 19 (same) */
    case EISDIR:       return -LINUX_EISDIR;       /* mac 21 → linux 21 (same) */
    case ENFILE:       return -LINUX_ENFILE;       /* mac 23 → linux 23 (same) */
    case EMFILE:       return -LINUX_EMFILE;       /* mac 24 → linux 24 (same) */
    case ETXTBSY:      return -LINUX_ETXTBSY;      /* mac 26 → linux 26 (same) */
    case EFBIG:        return -LINUX_EFBIG;        /* mac 27 → linux 27 (same) */
    case ENOSPC:       return -LINUX_ENOSPC;       /* mac 28 → linux 28 (same) */
    case ESPIPE:       return -LINUX_ESPIPE;       /* mac 29 → linux 29 (same) */
    case EROFS:        return -LINUX_EROFS;        /* mac 30 → linux 30 (same) */
    case EMLINK:       return -LINUX_EMLINK;       /* mac 31 → linux 31 (same) */
    case EPIPE:        return -LINUX_EPIPE;        /* mac 32 → linux 32 (same) */
    case ERANGE:       return -LINUX_ERANGE;       /* mac 34 → linux 34 (same) */
    case EDEADLK:      return -LINUX_EDEADLK;      /* mac 11 → linux 35 */
    case ENAMETOOLONG:  return -LINUX_ENAMETOOLONG;  /* mac 63 → linux 36 */
    case ENOLCK:       return -LINUX_ENOLCK;       /* mac 77 → linux 37 */
    case ENOSYS:       return -LINUX_ENOSYS;       /* mac 78 → linux 38 */
    case ENOTEMPTY:    return -LINUX_ENOTEMPTY;    /* mac 66 → linux 39 */
    case ELOOP:        return -LINUX_ELOOP;        /* mac 62 → linux 40 */
    case ENOPROTOOPT:  return -LINUX_ENOPROTOOPT;  /* mac 42 → linux 92 */
    case EOPNOTSUPP:   return -LINUX_EOPNOTSUPP;   /* mac 102 → linux 95 */
#if ENOTSUP != EOPNOTSUPP
    case ENOTSUP:      return -LINUX_EOPNOTSUPP;   /* mac 45 → linux 95 */
#endif
    case EOVERFLOW:    return -LINUX_EOVERFLOW;    /* mac 84 → linux 75 */
    /* Networking errno values */
    case ECONNREFUSED: return -LINUX_ECONNREFUSED; /* mac 61 → linux 111 */
    case ECONNRESET:   return -LINUX_ECONNRESET;   /* mac 54 → linux 104 */
    case ECONNABORTED: return -LINUX_ECONNABORTED; /* mac 53 → linux 103 */
    case EISCONN:      return -LINUX_EISCONN;      /* mac 56 → linux 106 */
    case ENOTCONN:     return -LINUX_ENOTCONN;     /* mac 57 → linux 107 */
    case EADDRINUSE:   return -LINUX_EADDRINUSE;   /* mac 48 → linux 98 */
    case EADDRNOTAVAIL:return -LINUX_EADDRNOTAVAIL;/* mac 49 → linux 99 */
    case ENETUNREACH:  return -LINUX_ENETUNREACH;  /* mac 51 → linux 101 */
    case EHOSTUNREACH: return -LINUX_EHOSTUNREACH; /* mac 65 → linux 113 */
    case EINPROGRESS:  return -LINUX_EINPROGRESS;  /* mac 36 → linux 115 */
    case EALREADY:     return -LINUX_EALREADY;     /* mac 37 → linux 114 */
    case EAFNOSUPPORT: return -LINUX_EAFNOSUPPORT; /* mac 47 → linux 97 */
    case EMSGSIZE:     return -LINUX_EMSGSIZE;     /* mac 40 → linux 90 */
    case ENOTSOCK:     return -LINUX_ENOTSOCK;     /* mac 38 → linux 88 */
    case EDESTADDRREQ: return -LINUX_EDESTADDRREQ; /* mac 39 → linux 89 */
    case EPROTOTYPE:   return -LINUX_EPROTOTYPE;   /* mac 41 → linux 91 */
    case ETIMEDOUT:    return -LINUX_ETIMEDOUT;    /* mac 60 → linux 110 */
    case ENOBUFS:      return -LINUX_ENOBUFS;      /* mac 55 → linux 105 */
    /* ENOTSUP (mac 45) and EOPNOTSUPP (mac 102) are distinct on modern
     * macOS (__DARWIN_UNIX03). Both map to Linux EOPNOTSUPP (95). */
    case EPROTONOSUPPORT: return -LINUX_EPROTONOSUPPORT; /* mac 43 → linux 93 */
    case ESOCKTNOSUPPORT: return -LINUX_ESOCKTNOSUPPORT; /* mac 44 → linux 94 */
    case ENETDOWN:     return -LINUX_ENETDOWN;     /* mac 50 → linux 100 */
    case ENETRESET:    return -LINUX_ENETRESET;    /* mac 52 → linux 102 */
    case ESHUTDOWN:    return -LINUX_ESHUTDOWN;    /* mac 58 → linux 108 */
    case ETOOMANYREFS: return -LINUX_ETOOMANYREFS; /* mac 59 → linux 109 */
    case EDQUOT:       return -LINUX_EDQUOT;       /* mac 69 → linux 122 */
    case ESTALE:       return -LINUX_ESTALE;       /* mac 70 → linux 116 */
    /* Additional macOS-specific errno values that diverge from Linux */
    case ENOMSG:       return -LINUX_ENOMSG;       /* mac 91 → linux 42 */
    case ENOATTR:      return -LINUX_ENODATA;      /* mac 93 → linux 61 */
    case EILSEQ:       return -LINUX_EILSEQ;       /* mac 92 → linux 84 */
    case EHOSTDOWN:    return -LINUX_EHOSTDOWN;    /* mac 64 → linux 112 */
    case EMULTIHOP:    return -LINUX_EMULTIHOP;    /* mac 95 → linux 72 */
    case ENOLINK:      return -LINUX_ENOLINK;      /* mac 97 → linux 67 */
    case EPROTO:       return -LINUX_EPROTO;       /* mac 100 → linux 71 */
#ifdef ENOTRECOVERABLE
    case ENOTRECOVERABLE: return -LINUX_ENOTRECOVERABLE; /* mac 104 → linux 131 */
#endif
#ifdef EOWNERDEAD
    case EOWNERDEAD:   return -LINUX_EOWNERDEAD;   /* mac 105 → linux 130 */
#endif
    default:
        /* For errno values 1-34 not listed above, numeric values match.
         * For unmapped values, pass through (best effort). */
        if (e >= 1 && e <= 34) return -(int64_t)e;
        return -LINUX_EINVAL;  /* Fallback for truly unknown errno values */
    }
}

/* ---------- Linux AT_* flags translation ---------- */

/* Translate Linux AT_* flags to macOS equivalents.
 * For unlinkat, fstatat, linkat, fchmodat, fchownat, utimensat.
 * Linux and macOS use different values for AT_SYMLINK_NOFOLLOW etc. */
int translate_at_flags(int linux_flags) {
    int mac_flags = 0;
    if (linux_flags & LINUX_AT_SYMLINK_NOFOLLOW)
        mac_flags |= AT_SYMLINK_NOFOLLOW;
    if (linux_flags & LINUX_AT_SYMLINK_FOLLOW)
        mac_flags |= AT_SYMLINK_FOLLOW;
    if (linux_flags & LINUX_AT_REMOVEDIR)
        mac_flags |= AT_REMOVEDIR;
    /* AT_EMPTY_PATH not supported on macOS */
    return mac_flags;
}

/* Translate Linux faccessat flags to macOS equivalents.
 * Linux AT_EACCESS (0x200) shares the same value as AT_REMOVEDIR — the
 * meaning is context-dependent: 0x200 means AT_REMOVEDIR for unlinkat,
 * but AT_EACCESS for faccessat. */
int translate_faccessat_flags(int linux_flags) {
    int mac_flags = 0;
    if (linux_flags & LINUX_AT_EACCESS)
        mac_flags |= AT_EACCESS;
    if (linux_flags & LINUX_AT_SYMLINK_NOFOLLOW)
        mac_flags |= AT_SYMLINK_NOFOLLOW;
    return mac_flags;
}

/* Resolve dirfd: translate LINUX_AT_FDCWD and guest FDs */
int resolve_dirfd(int dirfd) {
    if (dirfd == LINUX_AT_FDCWD) return AT_FDCWD;
    return fd_to_host(dirfd);
}

/* ---------- Linux open flags translation ---------- */
int translate_open_flags(int linux_flags) {
    int flags = 0;
    int accmode = linux_flags & 3;
    if (accmode == LINUX_O_RDONLY) flags |= O_RDONLY;
    else if (accmode == LINUX_O_WRONLY) flags |= O_WRONLY;
    else if (accmode == LINUX_O_RDWR) flags |= O_RDWR;

    if (linux_flags & LINUX_O_CREAT)    flags |= O_CREAT;
    if (linux_flags & LINUX_O_EXCL)     flags |= O_EXCL;
    if (linux_flags & LINUX_O_TRUNC)    flags |= O_TRUNC;
    if (linux_flags & LINUX_O_APPEND)   flags |= O_APPEND;
    if (linux_flags & LINUX_O_NONBLOCK) flags |= O_NONBLOCK;
    if (linux_flags & LINUX_O_NOFOLLOW)  flags |= O_NOFOLLOW;
    if (linux_flags & LINUX_O_CLOEXEC)   flags |= O_CLOEXEC;
    if (linux_flags & LINUX_O_DIRECTORY) flags |= O_DIRECTORY;
    if (linux_flags & LINUX_O_NOCTTY)  flags |= O_NOCTTY;
    /* LINUX_O_LARGEFILE: ignored — macOS always uses 64-bit offsets */
    /* LINUX_O_DIRECT: ignored — no O_DIRECT equivalent on macOS */

    return flags;
}

/* Translate macOS status flags (from fcntl F_GETFL) to Linux equivalents.
 * Only status flags differ — access mode (low 2 bits) is the same. */
int mac_to_linux_status_flags(int mac_flags) {
    int linux_flags = mac_flags & O_ACCMODE;  /* O_RDONLY/WRONLY/RDWR same */
    if (mac_flags & O_NONBLOCK)  linux_flags |= LINUX_O_NONBLOCK;
    if (mac_flags & O_APPEND)    linux_flags |= LINUX_O_APPEND;
    if (mac_flags & O_ASYNC)     linux_flags |= 0x2000;  /* LINUX_O_ASYNC */
    return linux_flags;
}

/* Translate Linux status flags (for fcntl F_SETFL) to macOS equivalents.
 * F_SETFL only modifies status flags, not access mode or creation flags. */
int linux_to_mac_status_flags(int linux_flags) {
    int mac_flags = 0;
    if (linux_flags & LINUX_O_NONBLOCK)  mac_flags |= O_NONBLOCK;
    if (linux_flags & LINUX_O_APPEND)    mac_flags |= O_APPEND;
    if (linux_flags & 0x2000)            mac_flags |= O_ASYNC;  /* LINUX_O_ASYNC */
    return mac_flags;
}

/* Translate Linux fcntl lock types (struct flock.l_type) to macOS.
 * The constants diverge: Linux (asm-generic/fcntl.h) has F_RDLCK=0,
 * F_WRLCK=1, F_UNLCK=2, while macOS (<sys/fcntl.h>) has F_RDLCK=1,
 * F_UNLCK=2, F_WRLCK=3.  A raw pass-through makes every F_RDLCK
 * request EINVAL on macOS (1 means F_RDLCK there) and silently
 * downgrades F_WRLCK to a shared lock (1 means shared there).
 * Translate by name instead.  Return -1 for an unknown value. */
int linux_to_mac_flock_type(int linux_type) {
    switch (linux_type) {
    case LINUX_F_RDLCK: return F_RDLCK;
    case LINUX_F_WRLCK: return F_WRLCK;
    case LINUX_F_UNLCK: return F_UNLCK;
    default:            return -1;
    }
}

/* Reverse of linux_to_mac_flock_type.  Used for F_GETLK write-back.
 * Return -1 for an unknown value. */
int mac_to_linux_flock_type(int mac_type) {
    switch (mac_type) {
    case F_RDLCK: return LINUX_F_RDLCK;
    case F_WRLCK: return LINUX_F_WRLCK;
    case F_UNLCK: return LINUX_F_UNLCK;
    default:      return -1;
    }
}

/* ---------- Gap-finding allocator for mmap ---------- */

/* Find the first free gap of at least `length` bytes in the guest address
 * space between min_addr and max_addr. Walks the sorted region array
 * (guest_t.regions[]) — gaps between tracked regions form a natural free
 * list. This replaces the bump allocator so that munmap'd space can be
 * reused (critical for GHC's reserve-trim-reserve pattern).
 *
 * Returns the gap start offset (0-based), or UINT64_MAX if no gap found. */
/* Cached gap-finder hints for mmap. After each successful allocation,
 * the hint is set to the end of the allocation. This amortizes the
 * O(n) region scan to O(1) for sequential allocations (common case).
 * Reset to 0 on munmap when the freed region is before the hint. */
static uint64_t mmap_rw_gap_hint = 0;
static uint64_t mmap_rx_gap_hint = 0;

/* Reset mmap gap hints after execve. Without this, the gap-finder starts
 * searching past the previous binary's allocations, wasting address space
 * and potentially causing issues with the new dynamic linker. */
void mmap_reset_hints(void) {
    mmap_rw_gap_hint = 0;
    mmap_rx_gap_hint = 0;
}

static uint64_t find_free_gap_inner(const guest_t *g, uint64_t length,
                                     uint64_t min_addr, uint64_t max_addr) {
    uint64_t gap_start = min_addr;

    for (int i = 0; i < g->nregions; i++) {
        /* Skip regions entirely before the current search position */
        if (g->regions[i].end <= gap_start) continue;

        /* If this region starts far enough after gap_start, we have a gap.
         * Must also verify the gap is within max_addr — regions[] may
         * contain entries beyond max_addr (e.g., rosetta semantic regions
         * at 128TB VA) that could push gap_start past the valid range. */
        if (g->regions[i].start >= gap_start + length &&
            gap_start + length <= max_addr)
            return gap_start;

        /* Region overlaps — advance past it */
        gap_start = g->regions[i].end;
        /* Page-align the next candidate position */
        gap_start = (gap_start + 4095) & ~4095ULL;
    }

    /* Check trailing space after all regions */
    if (gap_start + length <= max_addr) return gap_start;
    return UINT64_MAX;  /* No suitable gap found */
}

/* Find a free gap, trying the cached hint first. The hint is the
 * position just past the last allocation in this region, so sequential
 * allocations skip already-scanned entries. Falls back to a full scan
 * from min_addr if the hint fails (e.g., after munmap creates a gap). */
static uint64_t find_free_gap(const guest_t *g, uint64_t length,
                               uint64_t min_addr, uint64_t max_addr) {
    /* Select the appropriate hint for the address range */
    uint64_t *hint = (min_addr < MMAP_BASE) ? &mmap_rx_gap_hint
                                             : &mmap_rw_gap_hint;

    /* Try cached hint first (only if within the valid range) */
    if (*hint >= min_addr && *hint < max_addr) {
        uint64_t result = find_free_gap_inner(g, length, *hint, max_addr);
        if (result != UINT64_MAX) {
            *hint = result + length;
            return result;
        }
    }

    /* Full scan from base */
    uint64_t result = find_free_gap_inner(g, length, min_addr, max_addr);
    if (result != UINT64_MAX)
        *hint = result + length;
    return result;
}

/* ---------- Memory syscalls (tightly coupled to guest.h) ---------- */

static int64_t sys_brk(guest_t *g, uint64_t addr) {
    /* brk addresses as seen by the guest are IPA-based */
    uint64_t ipa_brk = guest_ipa(g, g->brk_current);
    uint64_t ipa_base = guest_ipa(g, g->brk_base);

    if (addr == 0) {
        return (int64_t)ipa_brk;
    }

    if (addr < ipa_base) {
        return (int64_t)ipa_brk;
    }

    /* Convert IPA back to offset for internal tracking */
    uint64_t new_off = addr - g->ipa_base;
    if (new_off >= g->guest_size) {
        return (int64_t)ipa_brk;
    }

    /* Linux leaves the break unchanged when growth would collide with
     * another mapping. The stack reservation begins at stack_base; allowing
     * brk beyond it would overwrite the guard page and then the live stack. */
    if (new_off > g->stack_base)
        return (int64_t)ipa_brk;

    /* Zero new pages if growing */
    if (new_off > g->brk_current) {
        memset((uint8_t *)g->host_base + g->brk_current, 0,
               new_off - g->brk_current);
    }

    uint64_t old_brk = g->brk_current;
    g->brk_current = new_off;

    /* Update "[heap]" region tracking */
    if (new_off > g->brk_base) {
        /* Remove old heap region and add updated one */
        guest_region_remove(g, g->brk_base, old_brk > g->brk_base ? old_brk : g->brk_base + 1);
        if (guest_region_add(g, g->brk_base, new_off,
                             LINUX_PROT_READ | LINUX_PROT_WRITE,
                             LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS,
                             0, "[heap]") < 0) {
            /* Non-fatal: heap is mapped, just untracked in /proc/self/maps */
        }
    } else {
        /* brk shrank back to base — remove heap region */
        guest_region_remove(g, g->brk_base, old_brk > g->brk_base ? old_brk : g->brk_base + 1);
    }

    return (int64_t)guest_ipa(g, g->brk_current);
}

/* Handle MAP_FIXED at high virtual addresses (above primary guest buffer).
 * Rosetta's JIT translator mmaps its internal data structures (slab allocator,
 * translation cache) at high VAs like 0xf00000000000 (240TB). We allocate
 * backing memory from the mmap RW region in the primary buffer, create
 * non-identity page table entries (VA→GPA), and register a VA alias so
 * syscall handlers can resolve the high VA to a host pointer. */
static int64_t sys_mmap_high_va(guest_t *g, uint64_t va, uint64_t length,
                                int prot, int flags, int fd, int64_t offset) {
    int is_anon = (flags & LINUX_MAP_ANONYMOUS) != 0;

    if (!is_anon && hl_trace_on(HL_TRACE_PROC)) {
        int host_fd = fd_to_host(fd);
        char host_path[LINUX_PATH_MAX] = "(unavailable)";
        char guest_path[LINUX_PATH_MAX] = "(unmapped)";
        if (host_fd >= 0)
            (void)fcntl(host_fd, F_GETPATH, host_path);
        if (hl_vfs_host_to_guest(host_path, guest_path,
                                 sizeof(guest_path)) != 0)
            snprintf(guest_path, sizeof(guest_path), "%s", host_path);
        hl_trace(HL_TRACE_PROC,
                 "mmap file va=0x%llx len=0x%llx prot=0x%x off=0x%llx path=%s",
                 (unsigned long long)va, (unsigned long long)length, prot,
                 (unsigned long long)offset, guest_path);
    }

    /* Determine page table permissions */
    int page_perms = MEM_PERM_R;
    if (prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
    if (prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;

    /* Allocate GPA blocks for each 2MB VA block this range spans.
     *
     * guest_map_va_range uses 2MB L2 block descriptors. If a 2MB VA block
     * is already mapped (from a previous mmap), it keeps the existing L2
     * entry — so the existing GPA is reused. We only allocate new GPA
     * space for blocks that don't have L2 entries yet.
     *
     * The GPA must be 2MB-aligned because the L2 block descriptor maps
     * the entire 2MB VA-aligned range to the 2MB GPA-aligned range. */
    if (va > UINT64_MAX - length) return -LINUX_ENOMEM;
    uint64_t va_block_start = va & ~(BLOCK_2MB - 1);
    uint64_t va_block_end   = (va + length + BLOCK_2MB - 1) & ~(BLOCK_2MB - 1);

    int alloc_count = 0, skip_count = 0;
    uint64_t total_blocks = (va_block_end - va_block_start) / BLOCK_2MB;
    if (total_blocks > 2 && hl_verbose)
        fprintf(stderr, "hl: mmap_high_va: mapping %llu 2MB blocks "
                "[0x%llx,0x%llx)\n", (unsigned long long)total_blocks,
                (unsigned long long)va_block_start,
                (unsigned long long)va_block_end);
    for (uint64_t bva = va_block_start; bva < va_block_end; bva += BLOCK_2MB) {
        /* Check if this 2MB block already has a page table mapping.
         * guest_ptr uses page table walking for high VAs. */
        if (prot != LINUX_PROT_NONE && guest_ptr(g, bva) != NULL) {
            /* Block already mapped — update permissions for the portion
             * of this block that falls within the new mmap's VA range.
             *
             * This handles the case where two mmaps with different perms
             * share a 2MB block. E.g., rosetta maps a 32KB control region
             * (RW) at 0xefffffff8000, then a 128MB JIT slab (RWX) ending
             * just below it. They share the 2MB block at 0xefffffe00000.
             * Without per-page permission updates, the JIT slab's portion
             * of the shared block keeps the control region's RW perms,
             * causing instruction permission faults when rosetta executes
             * JIT code. Splitting the block into L3 pages and updating
             * only the new mmap's portion preserves both sets of perms. */
            uint64_t update_start = (va > bva) ? va : bva;
            uint64_t update_end = (va + length < bva + BLOCK_2MB)
                                  ? va + length : bva + BLOCK_2MB;
            if (update_start < update_end && page_perms != 0) {
                if (hl_verbose)
                    fprintf(stderr, "hl: mmap_high_va: upgrading block "
                            "0x%llx perms for [0x%llx,0x%llx) perms=%d\n",
                            (unsigned long long)bva,
                            (unsigned long long)update_start,
                            (unsigned long long)update_end,
                            page_perms);
                if (guest_split_block(g, bva) < 0 && hl_verbose)
                    fprintf(stderr, "hl: mmap_high_va: split_block failed "
                            "for 0x%llx\n", (unsigned long long)bva);
                guest_update_perms(g, update_start, update_end, page_perms);
                g->need_tlbi = 1;
            }
            skip_count++;
            continue;  /* Already mapped — reuse existing GPA */
        }

        /* Allocate a new 2MB-aligned GPA block.  Request 2*BLOCK_2MB to
         * guarantee room for rounding up to 2MB alignment — the raw offset
         * may not be 2MB-aligned, and rounding up could push gpa+BLOCK_2MB
         * past the end of a BLOCK_2MB-sized gap. */
        uint64_t gpa;
        uint64_t raw_off = find_free_gap(g, BLOCK_2MB * 2, MMAP_BASE,
                                          g->mmap_limit);
        if (raw_off != UINT64_MAX) {
            gpa = (raw_off + BLOCK_2MB - 1) & ~(BLOCK_2MB - 1);
        } else {
            /* Primary buffer exhausted — allocate from overflow segment.
             * This happens on M2 (64GB primary buffer) when rosetta's JIT
             * allocates many high-VA 2MB blocks for large x86_64 binaries. */
            gpa = guest_overflow_alloc(g);
            if (gpa == UINT64_MAX) {
                fprintf(stderr, "hl: sys_mmap_high_va: GPA exhausted for "
                        "bva=0x%llx (va=0x%llx len=0x%llx)\n",
                        (unsigned long long)bva,
                        (unsigned long long)va,
                        (unsigned long long)length);
                return -LINUX_ENOMEM;
            }
        }

        /* Create L2 block entry: VA block → GPA block.
         * Even PROT_NONE mappings need page table entries so that
         * guest_ptr() can resolve the VA when a subsequent MAP_FIXED
         * with real permissions lands within this reserved range.
         * Rosetta loads PIE x86_64 binaries via a two-phase mmap:
         *   1. mmap(0x555555554000, PROT_NONE, MAP_FIXED) — reserve
         *   2. mmap(0x555555554000, PROT_READ, MAP_FIXED, fd) — load
         * Without page table entries from phase 1, phase 2's
         * guest_ptr() returns NULL and fails with -ENOMEM. */
        int map_perms = (prot == LINUX_PROT_NONE) ? MEM_PERM_R : page_perms;
        if (guest_map_va_range(g, bva, bva + BLOCK_2MB,
                                gpa, map_perms) < 0) {
            fprintf(stderr, "hl: sys_mmap_high_va: guest_map_va_range "
                    "failed for bva=0x%llx gpa=0x%llx\n",
                    (unsigned long long)bva, (unsigned long long)gpa);
            return -LINUX_ENOMEM;
        }

        alloc_count++;

        /* Track for gap-finder collision avoidance. The region is stored
         * at the GPA for the gap finder, with display_va set to the actual
         * high VA so /proc/self/maps shows the correct address.
         *
         * For /proc/self/maps accuracy, the LAST block's display region
         * must end at the exact requested VA (va + length), not at the
         * next 2MB boundary. Rosetta parses /proc/self/maps to size its
         * internal data structures (hash tables, block arrays). A 2MB-
         * rounded size (e.g., 62MB instead of 61MB) changes internal
         * layout and causes JIT translation failures. */
        int track_flags = is_anon ? (LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS)
                                  : LINUX_MAP_PRIVATE;
        guest_region_add(g, gpa, gpa + BLOCK_2MB, prot, track_flags, 0, NULL);

        const guest_region_t *added = guest_region_find(g, gpa);
        if (added) {
            /* Safe cast: we just added this, and guest_region_find returns
             * a const pointer into the mutable regions array. */
            ((guest_region_t *)added)->display_va = bva;

            /* For the last block: set display_end to the exact mmap end.
             * The backing 2MB GPA is fully allocated (for page table
             * alignment), but /proc/self/maps must report the actual
             * requested range. Rosetta parses /proc/self/maps to size
             * internal data structures (hash tables, block arrays).
             * A 2MB-rounded region causes different sizing and triggers
             * JIT translation failures ("BasicBlock requested for
             * unrecognized address"). */
            uint64_t va_end_exact = va + length;
            if (bva + BLOCK_2MB >= va_block_end &&
                va_end_exact < bva + BLOCK_2MB) {
                ((guest_region_t *)added)->display_end = va_end_exact;
            }
        }

        /* Update high-water mark */
        if (gpa + BLOCK_2MB > g->mmap_next)
            g->mmap_next = gpa + BLOCK_2MB;
    }
    if (total_blocks > 2 && hl_verbose)
        fprintf(stderr, "hl: mmap_high_va: allocated=%d skipped=%d "
                "total=%llu\n", alloc_count, skip_count,
                (unsigned long long)total_blocks);

    /* PROT_NONE is purely an address reservation — no data to write.
     * Page table entries are already created (for guest_ptr resolution),
     * regions are tracked (for /proc/self/maps). Just return the VA. */
    if (prot == LINUX_PROT_NONE)
        return (int64_t)va;

    /* Write data using page-table-resolved host pointers.
     * This is correct even when guest_map_va_range reused an existing L2
     * block entry: guest_ptr walks the page tables and returns the host
     * pointer for the ACTUAL GPA, not the newly allocated one. Handles
     * cross-block-boundary writes by resolving each chunk separately. */
    uint64_t written = 0;
    while (written < length) {
        void *ptr = guest_ptr(g, va + written);
        if (!ptr) {
            fprintf(stderr, "hl: sys_mmap_high_va: guest_ptr(0x%llx) "
                    "returned NULL (va=0x%llx written=0x%llx len=0x%llx)\n",
                    (unsigned long long)(va + written),
                    (unsigned long long)va,
                    (unsigned long long)written,
                    (unsigned long long)length);
            return -LINUX_ENOMEM;
        }

        /* Chunk to end of current 2MB block */
        uint64_t block_remain = BLOCK_2MB
                                - ((va + written) & (BLOCK_2MB - 1));
        uint64_t chunk = (length - written < block_remain)
                       ? length - written : block_remain;

        /* Always zero first, then overlay with file data. This matches
         * Linux MAP_FIXED semantics: pages beyond EOF are zeroed, and
         * MAP_ANONYMOUS regions are zero-filled. Without this, GPA
         * memory that was previously used (e.g., by a prior mmap that
         * was munmapped) could contain stale data. */
        memset(ptr, 0, chunk);

        if (!is_anon && fd >= 0) {
            int host_fd = fd_to_host(fd);
            if (host_fd < 0) return -LINUX_EBADF;
            ssize_t nr = pread(host_fd, ptr, chunk,
                               offset + (int64_t)written);
            if (nr < 0) return linux_errno();
        }
        written += chunk;
    }

    return (int64_t)va;
}

static int64_t sys_mmap(guest_t *g, uint64_t addr, uint64_t length,
                        int prot, int flags, int fd, int64_t offset) {
    int is_anon = (flags & LINUX_MAP_ANONYMOUS) != 0;
    int needs_exec = (prot & LINUX_PROT_EXEC) != 0;
    int is_prot_none = (prot == LINUX_PROT_NONE);

    /* We handle all mmap variants. For file-backed MAP_SHARED, we fall
     * back to MAP_PRIVATE semantics (copy-on-write). All threads share
     * the same guest_t address space (CLONE_VM semantics), so MAP_SHARED
     * and MAP_PRIVATE are equivalent within the guest. */

    /* Linux rejects zero-length mmap */
    if (length == 0) return -LINUX_EINVAL;

    /* Linux requires page-aligned offset for file-backed mmap */
    if (!is_anon && (offset & 4095)) return -LINUX_EINVAL;

    /* Round length up to page size (detect UINT64_MAX overflow → 0) */
    length = (length + 4095) & ~4095ULL;
    if (length == 0) return -LINUX_ENOMEM;

    /* Linux kernel rejects MAP_FIXED with non-page-aligned address */
    int is_fixed = (flags & LINUX_MAP_FIXED) ||
                   (flags & LINUX_MAP_FIXED_NOREPLACE);
    if (is_fixed && (addr & 4095))
        return -LINUX_EINVAL;

    /* MAP_FIXED_NOREPLACE: like MAP_FIXED but fail with -EEXIST if the
     * range overlaps any existing mapping. Used by rosetta to reserve
     * address space without clobbering existing mappings. */
    int is_noreplace = (flags & LINUX_MAP_FIXED_NOREPLACE) != 0;

    uint64_t result_off;  /* Result as offset (0-based) */
    if (is_fixed) {
        /* Kernel VA space (bit 63 set): handle via kbuf backing store.
         * Rosetta uses kernel VA for ELF headers, JIT cache, thread
         * stacks, and internal data. Backing memory lives in kbuf
         * (primary buffer at g->kbuf_gpa).
         *
         * Return the USER VA alias (KBUF_USER_VA + offset) instead of
         * the kernel VA to rosetta. Rosetta's tagged pointer system
         * (TaggedPointer.h) asserts bits 63:48 == 0 — kernel VA
         * (0xFFFF...) violates this, but user VA passes. The user VA
         * is mapped via TTBR0 page tables to the same GPA as the
         * kernel VA's TTBR1 mapping, so CPU access works either way. */
        if (addr > GUEST_USER_VA_MAX && g->kbuf_base) {
            uint64_t koff = addr - KBUF_VA_BASE;
            if (koff + length > KBUF_SIZE) {
                fprintf(stderr, "hl: mmap: kernel buffer exhausted "
                        "(koff=0x%llx + len=0x%llx > KBUF_SIZE=0x%llx)\n",
                        (unsigned long long)koff,
                        (unsigned long long)length,
                        (unsigned long long)KBUF_SIZE);
                return -LINUX_ENOMEM;
            }

            /* File-backed: pread data into kbuf */
            if (!is_anon && fd >= 0) {
                int host_fd = fd_to_host(fd);
                if (host_fd < 0) return -LINUX_EBADF;
                ssize_t nr = pread(host_fd, (uint8_t *)g->kbuf_base + koff,
                                   length, offset);
                if (nr < 0) return linux_errno();
            } else {
                memset((uint8_t *)g->kbuf_base + koff, 0, length);
            }

            /* Create TTBR0 (user VA) page table entries for this range.
             * Maps KBUF_USER_VA + koff → kbuf_gpa + koff so the CPU can
             * access this memory via the user VA alias we return. */
            uint64_t user_va = KBUF_USER_VA + koff;
            int page_perms = MEM_PERM_R;
            if (prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
            if (prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;
            guest_map_va_range(g, user_va & ~(BLOCK_2MB - 1),
                               (user_va + length + BLOCK_2MB - 1) & ~(BLOCK_2MB - 1),
                               (g->kbuf_gpa + (koff & ~(BLOCK_2MB - 1))),
                               page_perms);
            g->need_tlbi = 1;

            /* Track region at the user VA alias for /proc/self/maps */
            guest_region_add(g, user_va, user_va + length, prot,
                             flags & ~LINUX_MAP_FIXED_NOREPLACE, 0, NULL);
            return (int64_t)user_va;
        }

        /* Kernel VA without kbuf: fail like real Linux (above TASK_SIZE) */
        if (addr > GUEST_USER_VA_MAX)
            return -LINUX_ENOMEM;

        /* MAP_FIXED: addr is IPA-based, convert to offset */
        uint64_t off = addr - g->ipa_base;
        if (off + length > g->guest_size) {
            /* High VA (above primary buffer): allocate backing GPA and
             * create non-identity page table mapping. Used by rosetta's
             * internal allocators (slab, translation cache, etc.). */
            /* sys_mmap_high_va modifies page tables, regions, and
             * overflow segments — thread-safe because the caller
             * (syscall_dispatch) holds mmap_lock around sys_mmap. */
            return sys_mmap_high_va(g, addr, length, prot, flags, fd, offset);
        }
        result_off = off;

        /* MAP_FIXED_NOREPLACE: reject if any existing region overlaps.
         * This is how rosetta reserves address space without clobbering
         * existing mappings (e.g., reserving the x86_64 binary's region).
         *
         * NOTE: preannounced[] entries are NOT checked here — they exist
         * only for /proc/self/maps visibility (rosetta JIT validation).
         * Rosetta's own NOREPLACE calls must succeed to map the binary. */
        if (is_noreplace) {
            for (int i = 0; i < g->nregions; i++) {
                if (g->regions[i].start >= result_off + length) break;
                if (g->regions[i].end > result_off)
                    return -LINUX_EEXIST;
            }
        }

        /* Remove any existing region coverage in the fixed range */
        guest_region_remove(g, result_off, result_off + length);

        if (!is_prot_none) {
            /* Ensure page table entries exist for the fixed range.
             * PROT_NONE reservations skip page table creation, so when
             * MAP_FIXED commits pages within a PROT_NONE region (e.g.,
             * GHC RTS mmap(MAP_FIXED, PROT_READ|PROT_WRITE) inside its
             * PROT_NONE heap reservation), we must create L2 block
             * descriptors first. guest_extend_page_tables is idempotent
             * for already-mapped blocks. */
            int page_perms = MEM_PERM_R;
            if (prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
            if (prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;

            uint64_t ext_start = result_off & ~(BLOCK_2MB - 1);
            uint64_t ext_end = (result_off + length + BLOCK_2MB - 1)
                               & ~(BLOCK_2MB - 1);
            if (ext_end > g->guest_size) ext_end = g->guest_size;

            if (guest_extend_page_tables(g, ext_start, ext_end,
                                          page_perms) < 0)
                return -LINUX_ENOMEM;

            /* Fine-tune permissions for the exact range. Handles L3
             * splitting when MAP_FIXED overlays different permissions
             * onto an existing 2MB block (e.g., .data RW over .text RX). */
            guest_update_perms(g, result_off, result_off + length, page_perms);

            /* For MAP_ANONYMOUS: zero the region (host memory may contain
             * stale data from earlier mappings).
             * For file-backed: read file contents into guest memory.
             * Short reads leave the remainder zeroed (memset first). */
            if (is_anon) {
                memset((uint8_t *)g->host_base + result_off, 0, length);
            } else if (fd >= 0) {
                /* Zero first, then overlay with file data. This matches
                 * Linux MAP_FIXED semantics: pages beyond EOF are zeroed. */
                memset((uint8_t *)g->host_base + result_off, 0, length);
                int host_fd = fd_to_host(fd);
                if (host_fd < 0) return -LINUX_EBADF;
                ssize_t nr = pread(host_fd, (uint8_t *)g->host_base + result_off,
                                   length, offset);
                if (nr < 0) return linux_errno();
            }
        } else {
            /* PROT_NONE with MAP_FIXED: invalidate existing page table
             * entries so the region becomes truly inaccessible. Without
             * this, stale PTEs from initial page table setup (e.g., ELF
             * segment pre-mapping) remain valid, making pages accessible
             * when they should fault on access. A real Linux kernel's
             * mmap(MAP_FIXED, PROT_NONE) removes existing VMAs and their
             * page table entries, making the range fault on access. */
            guest_invalidate_ptes(g, result_off, result_off + length);
        }
    }

    /* Non-fixed mmap: allocate from the gap-finding allocator. */
    if (!is_fixed) {
        if (needs_exec && !(prot & LINUX_PROT_WRITE)) {
            /* PROT_EXEC without PROT_WRITE: allocate from the RX mmap region.
             * Apple HVF enforces W^X on 2MB block page table entries, so
             * executable mappings must be in separate 2MB blocks from writable
             * ones. The RX region at MMAP_RX_BASE is pre-mapped with execute
             * permission. */
            result_off = find_free_gap(g, length, MMAP_RX_BASE, g->mmap_limit);
            if (result_off == UINT64_MAX) {
                if (hl_verbose)
                    fprintf(stderr, "hl: mmap: RX address space exhausted "
                            "(len=0x%llx, limit=0x%llx, %u-bit IPA "
                            "/ %lluGB)\n",
                            (unsigned long long)length,
                            (unsigned long long)g->mmap_limit,
                            g->ipa_bits,
                            (unsigned long long)(g->guest_size >> 30));
                return -LINUX_ENOMEM;
            }
            /* High-water mark for fork IPC state transfer */
            uint64_t rx_hwm = result_off + length;
            if (rx_hwm > g->mmap_rx_next) g->mmap_rx_next = rx_hwm;
        } else {
            /* RW (or PROT_NONE, or PROT_READ): allocate from main mmap region.
             * Honor the address hint if provided and within bounds — GHC's
             * block allocator needs the heap at a specific high address range
             * (~264GB) for its MBlock map, and retries in a loop if it gets
             * a low address instead. On real Linux, mmap tries the hint first
             * and falls back to any suitable address. */
            result_off = UINT64_MAX;
            if (addr != 0) {
                uint64_t hint_off = addr - g->ipa_base;
                if (hint_off >= MMAP_BASE && hint_off + length <= g->mmap_limit)
                    result_off = find_free_gap(g, length, hint_off, g->mmap_limit);
            }
            if (result_off == UINT64_MAX)
                result_off = find_free_gap(g, length, MMAP_BASE, g->mmap_limit);
            if (result_off == UINT64_MAX) {
                if (hl_verbose)
                    fprintf(stderr, "hl: mmap: RW address space exhausted "
                            "(len=0x%llx, limit=0x%llx, %u-bit IPA "
                            "/ %lluGB)\n",
                            (unsigned long long)length,
                            (unsigned long long)g->mmap_limit,
                            g->ipa_bits,
                            (unsigned long long)(g->guest_size >> 30));
                return -LINUX_ENOMEM;
            }
            /* High-water mark for fork IPC state transfer */
            uint64_t rw_hwm = result_off + length;
            if (rw_hwm > g->mmap_next) g->mmap_next = rw_hwm;
        }
    }

    /* PROT_NONE mappings (e.g., GHC RTS heap reservation) don't need page
     * table entries or zeroing. The guest sees a translation fault on access,
     * which is the correct behavior for PROT_NONE. The host memory is
     * demand-paged MAP_ANON, so untouched pages cost nothing.
     * mprotect() later creates page table entries when portions become
     * accessible (e.g., PROT_NONE → PROT_READ|PROT_WRITE). */
    if (!is_prot_none && !is_fixed) {
        /* Extend page tables for this specific allocation range only.
         * guest_extend_page_tables skips already-mapped blocks, so
         * calling it on pre-mapped regions is a no-op. This avoids
         * creating entries for PROT_NONE gaps between allocations. */
        if (needs_exec && !(prot & LINUX_PROT_WRITE)) {
            uint64_t ext_start = result_off & ~(BLOCK_2MB - 1);
            uint64_t ext_end = (result_off + length + BLOCK_2MB - 1)
                               & ~(BLOCK_2MB - 1);
            if (ext_end > g->mmap_limit) ext_end = g->mmap_limit;
            if (guest_extend_page_tables(g, ext_start, ext_end,
                                          MEM_PERM_RX) < 0)
                return -LINUX_ENOMEM;
            /* Re-validate any previously-invalidated L3 entries (see
             * the RW path comment below for the full explanation). */
            guest_update_perms(g, result_off, result_off + length,
                               MEM_PERM_RX);
            if (ext_end > g->mmap_rx_end)
                g->mmap_rx_end = ext_end;
        } else {
            uint64_t ext_start = result_off & ~(BLOCK_2MB - 1);
            uint64_t ext_end = (result_off + length + BLOCK_2MB - 1)
                               & ~(BLOCK_2MB - 1);
            if (ext_end > g->mmap_limit) ext_end = g->mmap_limit;
            /* Preserve execute permission for RWX requests (e.g., rosetta's
             * JIT buffer). Stage-2 (hv_vm_map) is RWX for the whole
             * buffer; stage-1 PTEs set AP=RW_EL0 with UXN/PXN=0 for
             * combined W+X. HVF allows this in stage-1 even though
             * normal W^X enforcement disallows it per HV_MEMORY flags. */
            int ext_perms = MEM_PERM_RW;
            if (prot & LINUX_PROT_EXEC) ext_perms |= MEM_PERM_X;
            if (guest_extend_page_tables(g, ext_start, ext_end,
                                          ext_perms) < 0)
                return -LINUX_ENOMEM;
            /* Update permissions on the allocated range. This handles two cases:
             * 1. RWX: pre-existing RW blocks need execute permission added
             * 2. L3 split entries: if an L2 block was previously split into
             *    L3 page entries (e.g., via mprotect(PROT_NONE) on a sub-block
             *    range), guest_extend_page_tables skips the L2 entry (it sees
             *    a valid table descriptor). The L3 entries may be invalidated,
             *    so we must re-create them with the correct permissions. */
            guest_update_perms(g, result_off, result_off + length,
                               ext_perms);
            if (ext_end > g->mmap_end)
                g->mmap_end = ext_end;
        }

        /* Zero the mapped region */
        memset((uint8_t *)g->host_base + result_off, 0, length);
    }

    /* For file-backed mmap, read file contents into the region.
     * Short reads are acceptable (region is already zeroed above),
     * but total failure means the mapping is useless.
     * Skip for PROT_NONE: the region has no page table entries yet;
     * data is faulted in when mprotect makes the pages accessible. */
    if (!is_anon && fd >= 0 && !is_prot_none) {
        int host_fd = fd_to_host(fd);
        if (host_fd < 0) return -LINUX_EBADF;
        ssize_t nr = pread(host_fd, (uint8_t *)g->host_base + result_off,
                           length, offset);
        if (nr < 0) return linux_errno();
    }

    /* Record the new region. Normalize flags for tracking. */
    int track_flags = is_anon ? (LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS)
                              : LINUX_MAP_PRIVATE;
    guest_region_add(g, result_off, result_off + length,
                     prot, track_flags, is_anon ? 0 : (uint64_t)offset, NULL);

    /* Return IPA-based address to guest */
    return (int64_t)guest_ipa(g, result_off);
}

/* ---------- Main dispatch ---------- */

int syscall_dispatch(hv_vcpu_t vcpu, guest_t *g, int *exit_code, int verbose) {
    uint64_t x0, x1, x2, x3, x4, x5, x8;

    hv_vcpu_get_reg(vcpu, HV_REG_X8, &x8);
    hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0);
    hv_vcpu_get_reg(vcpu, HV_REG_X1, &x1);
    hv_vcpu_get_reg(vcpu, HV_REG_X2, &x2);
    hv_vcpu_get_reg(vcpu, HV_REG_X3, &x3);
    hv_vcpu_get_reg(vcpu, HV_REG_X4, &x4);
    hv_vcpu_get_reg(vcpu, HV_REG_X5, &x5);

    if (verbose) {
        fprintf(stderr, "hl: syscall %llu(0x%llx, 0x%llx, 0x%llx, 0x%llx, "
                "0x%llx, 0x%llx)\n",
                (unsigned long long)x8,
                (unsigned long long)x0, (unsigned long long)x1,
                (unsigned long long)x2, (unsigned long long)x3,
                (unsigned long long)x4, (unsigned long long)x5);
    }

    struct timespec stats_t0;
    int stats_time = syscall_stats_time_handlers();
    if (stats_time)
        clock_gettime(CLOCK_MONOTONIC, &stats_t0);

    int64_t result = 0;
    int should_exit = 0;

    switch ((int)x8) {
    /* ---- Tier 1: assembly hello world ---- */
    case SYS_write:
        result = sys_write(g, (int)x0, x1, x2);
        break;
    case SYS_exit:
        /* Per-thread exit: if multiple threads are active, only this one
         * exits. CLONE_CHILD_CLEARTID cleanup is handled by the worker
         * thread after vcpu_run_loop returns. The main thread falls
         * through to normal process exit. */
        *exit_code = (int)x0;
        should_exit = 1;
        break;
    case SYS_exit_group: {
        /* Terminate all threads. Set the global flag and force-exit all
         * worker vCPUs so they break out of hv_vcpu_run. */
        int group_code = proc_request_exit_group((int)x0);

        /* Join worker threads to allow CLONE_CHILD_CLEARTID futex wake
         * to complete before the process exits. Without this, the main
         * thread may exit before workers finish their cleanup. */
        thread_join_workers();

        *exit_code = group_code;
        should_exit = 1;
        break;
    }

    /* ---- Tier 2: musl static hello world ---- */
    case SYS_read:
        result = sys_read(g, (int)x0, x1, x2);
        break;
    case SYS_openat:
        result = sys_openat(g, (int)x0, x1, (int)x2, (int)x3);
        break;
    case SYS_close:
        result = sys_close((int)x0);
        break;
    case SYS_readv:
        result = sys_readv(g, (int)x0, x1, (int)x2);
        break;
    case SYS_writev:
        result = sys_writev(g, (int)x0, x1, (int)x2);
        break;
    case SYS_pread64:
        result = sys_pread64(g, (int)x0, x1, x2, (int64_t)x3);
        break;
    case SYS_pwrite64:
        result = sys_pwrite64(g, (int)x0, x1, x2, (int64_t)x3);
        break;
    case SYS_ioctl:
        result = sys_ioctl(g, (int)x0, x1, x2);
        break;
    case SYS_fstat:
        result = sys_fstat(g, (int)x0, x1);
        break;
    case SYS_newfstatat:
        result = sys_newfstatat(g, (int)x0, x1, x2, (int)x3);
        break;
    case SYS_set_tid_address:
        if (current_thread) {
            current_thread->clear_child_tid = x0;
            result = current_thread->guest_tid;
        } else {
            result = proc_get_pid();
        }
        break;
    case SYS_clock_gettime:
        result = sys_clock_gettime(g, (int)x0, x1);
        break;
    case SYS_clock_getres:
        result = sys_clock_getres(g, (int)x0, x1);
        break;
    case SYS_rt_sigaction:
        result = signal_rt_sigaction(g, (int)x0, x1, x2, x3);
        break;
    case SYS_rt_sigprocmask:
        result = signal_rt_sigprocmask(g, (int)x0, x1, x2, x3);
        break;
    case SYS_uname:
        result = sys_uname(g, x0);
        break;
    case SYS_getpid:
        result = proc_get_pid();
        break;
    case SYS_gettid:
        result = current_thread ? current_thread->guest_tid : proc_get_pid();
        break;
    case SYS_brk:
        pthread_mutex_lock(&mmap_lock);
        result = sys_brk(g, x0);
        pthread_mutex_unlock(&mmap_lock);
        break;
    case SYS_mmap:
        pthread_mutex_lock(&mmap_lock);
        result = sys_mmap(g, x0, x1, (int)x2, (int)x3, (int)x4, (int64_t)x5);
        pthread_mutex_unlock(&mmap_lock);
        if (verbose)
            fprintf(stderr, "hl:   mmap(0x%llx, 0x%llx) → 0x%llx\n",
                    (unsigned long long)x0, (unsigned long long)x1,
                    (unsigned long long)(uint64_t)result);
        break;
    case SYS_munmap: {
        uint64_t unmap_addr = x0;
        /* Linux returns EINVAL for non-page-aligned address or zero length */
        if ((unmap_addr & 4095) || x1 == 0) { result = -LINUX_EINVAL; break; }
        uint64_t unmap_len = (x1 + 4095) & ~4095ULL;
        if (unmap_len == 0) { result = -LINUX_EINVAL; break; }  /* overflow */
        if (unmap_addr > UINT64_MAX - unmap_len) {
            result = -LINUX_EINVAL;
            break;
        }
        pthread_mutex_lock(&mmap_lock);

        if (unmap_addr > GUEST_USER_VA_MAX && g->kbuf_base) {
            /* Kernel VA (TTBR1 kbuf): zero the backing memory and
             * remove region tracking. PTEs remain valid — kbuf L2
             * block descriptors are pre-built. Only process addresses
             * within the kbuf range. */
            uint64_t koff = unmap_addr - KBUF_VA_BASE;
            if (koff + unmap_len <= KBUF_SIZE) {
                memset((uint8_t *)g->kbuf_base + koff, 0, unmap_len);
                guest_region_remove(g, unmap_addr, unmap_addr + unmap_len);
            }
        } else if (unmap_addr > GUEST_USER_VA_MAX) {
            /* Kernel VA without kbuf: no-op */
        } else {
            /* TTBR0 (user VA): convert to offset for region tracking */
            uint64_t unmap_off = unmap_addr - g->ipa_base;
            if (unmap_off + unmap_len <= g->guest_size) {
                /* Low-VA path: address within primary guest buffer.
                 * Zero non-PROT_NONE portions (security: prevent data
                 * leaks). PROT_NONE regions were never written to (no
                 * page table entries), so host pages are still in
                 * MAP_ANON zero-fill state. Zeroing a huge PROT_NONE
                 * range would fault in demand-paged memory for no
                 * benefit. */
                uint64_t end = unmap_off + unmap_len;
                for (int i = 0; i < g->nregions; i++) {
                    guest_region_t *r = &g->regions[i];
                    if (r->start >= end) break;
                    if (r->end <= unmap_off) continue;
                    if (r->prot == LINUX_PROT_NONE) continue;
                    /* Compute overlap of region with unmap range */
                    uint64_t zstart = (r->start > unmap_off)
                                    ? r->start : unmap_off;
                    uint64_t zend = (r->end < end) ? r->end : end;
                    memset((uint8_t *)g->host_base + zstart, 0,
                           zend - zstart);
                }
                /* Remove region tracking. The gap-finding allocator
                 * will reuse this freed address space for future mmap
                 * calls.
                 *
                 * Note: TTBR0 page table entries are NOT invalidated here.
                 * This is intentional — invalidating PTEs on every munmap
                 * is expensive and unnecessary because:
                 * 1. The host backing memory is zeroed above (data leak
                 *    prevention), so stale PTEs only expose zeroed pages
                 * 2. Future MAP_FIXED mmaps at these addresses will create
                 *    correct PTEs via guest_extend_page_tables()
                 * 3. PROT_NONE mmaps at these addresses DO invalidate PTEs
                 *    (handled in the MAP_FIXED PROT_NONE path above)
                 *
                 * Kernel VA (TTBR1) munmap DOES invalidate PTEs — see the
                 * kbuf path above — because rosetta relies on fault-on-access
                 * semantics for kernel VA unmaps. */
                guest_region_remove(g, unmap_off, end);

                /* Reset gap-finder hints if freed space precedes them,
                 * so the next mmap will find the newly available gap.
                 * Set hint to the freed address rather than 0 to avoid
                 * a full scan from the region base. */
                if (unmap_off < mmap_rw_gap_hint)
                    mmap_rw_gap_hint = unmap_off;
                if (unmap_off < mmap_rx_gap_hint)
                    mmap_rx_gap_hint = unmap_off;
            } else {
                /* High-VA path: address above primary buffer (rosetta
                 * JIT slab allocator, thread stacks, PIE mappings at
                 * ~85TB, etc.). Walk page tables to find the GPA for
                 * each 2MB block, zero the backing data, and remove
                 * the GPA-based region tracking entries. */
                uint64_t va_end = unmap_addr + unmap_len;
                for (uint64_t va = unmap_addr; va < va_end;
                     va += BLOCK_2MB) {
                    void *ptr = guest_ptr(g, va);
                    if (!ptr) continue;
                    /* Compute how much of this 2MB block to zero */
                    uint64_t block_start = va & ~(BLOCK_2MB - 1);
                    uint64_t zero_start = (va > block_start) ? va
                                                             : block_start;
                    uint64_t zero_end = (va_end < block_start + BLOCK_2MB)
                                      ? va_end
                                      : block_start + BLOCK_2MB;
                    /* ptr points to the start of the resolved VA; offset
                     * within the block to the actual unmap start */
                    memset(ptr, 0, zero_end - zero_start);
                }
                /* Remove GPA-based region tracking entries that have
                 * display_va within the unmapped VA range. Scan all
                 * regions (high-VA regions are stored at their GPA). */
                for (int i = g->nregions - 1; i >= 0; i--) {
                    guest_region_t *r = &g->regions[i];
                    if (r->display_va == 0) continue;
                    uint64_t rva_start = r->display_va;
                    uint64_t rva_end = r->display_end
                                    ? r->display_end
                                    : rva_start + (r->end - r->start);
                    /* Remove if any part of this region's display VA
                     * overlaps the unmapped range */
                    if (rva_start < va_end && rva_end > unmap_addr) {
                        guest_region_remove(g, r->start, r->end);
                        /* Reset gap hints for freed GPA */
                        if (r->start < mmap_rw_gap_hint)
                            mmap_rw_gap_hint = r->start;
                    }
                }
            }
        }
        pthread_mutex_unlock(&mmap_lock);
        result = 0;
        break;
    }
    case SYS_mprotect: {
        uint64_t mprot_addr = x0;
        /* Linux returns EINVAL for non-page-aligned address */
        if (mprot_addr & 4095) { result = -LINUX_EINVAL; break; }
        /* Linux: zero length is a no-op */
        if (x1 == 0) { result = 0; break; }
        uint64_t mprot_len = (x1 + 4095) & ~4095ULL;
        if (mprot_len == 0) { result = -LINUX_EINVAL; break; }  /* overflow */
        int mprot_prot = (int)x2;
        if (mprot_addr > UINT64_MAX - mprot_len) {
            result = -LINUX_EINVAL;
            break;
        }
        pthread_mutex_lock(&mmap_lock);

        if (mprot_addr > GUEST_USER_VA_MAX && g->kbuf_base) {
            /* Kbuf (TTBR1 kernel VA): update page permissions via
             * kbuf page table helpers. */
            uint64_t kbuf_end = mprot_addr + mprot_len;
            if (mprot_prot == LINUX_PROT_NONE) {
                guest_kbuf_invalidate_ptes(g, mprot_addr, kbuf_end);
            } else {
                int page_perms = MEM_PERM_R;
                if (mprot_prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
                if (mprot_prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;
                for (uint64_t a = mprot_addr & ~(BLOCK_2MB - 1);
                     a < kbuf_end; a += BLOCK_2MB)
                    guest_kbuf_split_block(g, a);
                guest_kbuf_update_perms(g, mprot_addr, kbuf_end, page_perms);
            }
            g->need_tlbi = 1;
        } else if (mprot_addr > GUEST_USER_VA_MAX) {
            /* Kernel VA without kbuf: no-op */
        } else {
            /* TTBR0 (user VA) region */
            uint64_t mprot_off = mprot_addr - g->ipa_base;
            if (mprot_off + mprot_len <= g->guest_size) {
                /* Low VA: within primary buffer (identity-mapped) */

                /* Update region tracking with new protection bits */
                guest_region_set_prot(g, mprot_off, mprot_off + mprot_len,
                                      mprot_prot);

                if (mprot_prot != LINUX_PROT_NONE) {
                    int page_perms = MEM_PERM_R;
                    if (mprot_prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
                    if (mprot_prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;

                    if (guest_extend_page_tables(g, mprot_off,
                                              mprot_off + mprot_len, page_perms) < 0) {
                        pthread_mutex_unlock(&mmap_lock);
                        result = -LINUX_ENOMEM;
                        break;
                    }
                    guest_update_perms(g, mprot_off, mprot_off + mprot_len,
                                       page_perms);
                } else {
                    /* PROT_NONE: invalidate page table entries */
                    guest_invalidate_ptes(g, mprot_off, mprot_off + mprot_len);
                }
                g->need_tlbi = 1;
            } else {
                /* High VA: above primary buffer, mapped non-identity (VA→low
                 * GPA) by sys_mmap_high_va/guest_map_va_range.
                 *
                 * The page-table helpers walk TTBR0 KEYED BY VA and preserve
                 * the descriptor's stored output GPA. So we must pass the high
                 * VA itself — NOT its backing GPA. The old code resolved VA→GPA
                 * and passed the GPA, which made split/update operate on the
                 * WRONG page (the low identity alias at VA==GPA) and left the
                 * intended high-VA page's permissions unchanged — so rosetta's
                 * mprotect on its JIT/data pages silently no-oped. */
                uint64_t va_end = mprot_addr + mprot_len;
                int page_perms = MEM_PERM_R;
                if (mprot_prot & LINUX_PROT_WRITE) page_perms |= MEM_PERM_W;
                if (mprot_prot & LINUX_PROT_EXEC)  page_perms |= MEM_PERM_X;

                for (uint64_t va = mprot_addr & ~4095ULL;
                     va < va_end; va += 4096) {
                    if (!guest_ptr(g, va)) continue;  /* skip unmapped pages */

                    if (mprot_prot == LINUX_PROT_NONE) {
                        guest_invalidate_ptes(g, va, va + 4096);
                    } else {
                        guest_split_block(g, va & ~(BLOCK_2MB - 1));
                        guest_update_perms(g, va, va + 4096, page_perms);
                    }
                }
                g->need_tlbi = 1;
            }
        }
        pthread_mutex_unlock(&mmap_lock);
        result = 0;
        break;
    }
    case SYS_getrandom:
        result = sys_getrandom(g, x0, x1, (unsigned int)x2);
        break;

    /* ---- Tier 3: file system ops ---- */
    case SYS_mkdirat:
        result = sys_mkdirat(g, (int)x0, x1, (int)x2);
        break;
    case SYS_unlinkat:
        result = sys_unlinkat(g, (int)x0, x1, (int)x2);
        break;
    case SYS_renameat:
        result = sys_renameat2(g, (int)x0, x1, (int)x2, x3, 0);
        break;
    case SYS_renameat2:
        result = sys_renameat2(g, (int)x0, x1, (int)x2, x3, (int)x4);
        break;
    case SYS_nanosleep:
        result = sys_nanosleep(g, x0, x1);
        break;
    case SYS_clock_nanosleep:
        result = sys_clock_nanosleep(g, (int)x0, (int)x1, x2, x3);
        break;

    /* ---- Identity and info syscalls ---- */
    case SYS_getuid:
    case SYS_geteuid:
        result = (int64_t)hl_id_guest_uid();
        break;
    case SYS_getgid:
    case SYS_getegid:
        result = (int64_t)hl_id_guest_gid();
        break;
    case SYS_gettimeofday:
        result = sys_gettimeofday(g, x0, x1);
        break;
    case SYS_ftruncate:
        result = sys_ftruncate((int)x0, (int64_t)x1);
        break;
    case SYS_statfs:
        result = sys_statfs(g, x0, x1);
        break;
    case SYS_fstatfs:
        result = sys_fstatfs(g, (int)x0, x1);
        break;
    case SYS_umask:
        result = (int64_t)umask((mode_t)x0);
        break;
    case SYS_madvise:
        result = 0;  /* Stub: ignore memory advice */
        break;

    /* ---- Networking ---- */
    case SYS_socket:
        result = sys_socket(g, (int)x0, (int)x1, (int)x2);
        break;
    case SYS_socketpair:
        result = sys_socketpair(g, (int)x0, (int)x1, (int)x2, x3);
        break;
    case SYS_bind:
        result = sys_bind(g, (int)x0, x1, (uint32_t)x2);
        break;
    case SYS_listen:
        result = sys_listen((int)x0, (int)x1);
        break;
    case SYS_accept:
        result = sys_accept(g, (int)x0, x1, x2);
        break;
    case SYS_accept4:
        result = sys_accept4(g, (int)x0, x1, x2, (int)x3);
        break;
    case SYS_connect:
        result = sys_connect(g, (int)x0, x1, (uint32_t)x2);
        break;
    case SYS_getsockname:
        result = sys_getsockname(g, (int)x0, x1, x2);
        break;
    case SYS_getpeername:
        result = sys_getpeername(g, (int)x0, x1, x2);
        break;
    case SYS_sendto:
        result = sys_sendto(g, (int)x0, x1, x2, (int)x3, x4, (uint32_t)x5);
        break;
    case SYS_recvfrom:
        result = sys_recvfrom(g, (int)x0, x1, x2, (int)x3, x4, x5);
        break;
    case SYS_setsockopt:
        result = sys_setsockopt(g, (int)x0, (int)x1, (int)x2, x3, (uint32_t)x4);
        break;
    case SYS_getsockopt:
        result = sys_getsockopt(g, (int)x0, (int)x1, (int)x2, x3, x4);
        break;
    case SYS_shutdown:
        result = sys_shutdown((int)x0, (int)x1);
        break;
    case SYS_sendmsg:
        result = sys_sendmsg(g, (int)x0, x1, (int)x2);
        break;
    case SYS_recvmsg:
        result = sys_recvmsg(g, (int)x0, x1, (int)x2);
        break;

    /* ---- Tier 3: coreutils ---- */
    case SYS_getcwd:
        result = sys_getcwd(g, x0, x1);
        break;
    case SYS_dup:
        result = sys_dup((int)x0);
        break;
    case SYS_dup3:
        result = sys_dup3((int)x0, (int)x1, (int)x2);
        break;
    case SYS_fcntl:
        result = sys_fcntl(g, (int)x0, (int)x1, x2);
        break;
    case SYS_faccessat:
        result = sys_faccessat(g, (int)x0, x1, (int)x2, (int)x3);
        break;
    case SYS_chdir:
        result = sys_chdir(g, x0);
        break;
    case SYS_fchdir:
        result = sys_fchdir((int)x0);
        break;
    case SYS_pipe2:
        result = sys_pipe2(g, x0, (int)x1);
        break;
    case SYS_getdents64:
        result = sys_getdents64(g, (int)x0, x1, x2);
        break;
    case SYS_lseek:
        result = sys_lseek((int)x0, (int64_t)x1, (int)x2);
        break;
    case SYS_readlinkat:
        result = sys_readlinkat(g, (int)x0, x1, x2, x3);
        break;

    /* ---- Batch 1: File manipulation ---- */
    case SYS_mknodat:
        result = sys_mknodat(g, (int)x0, x1, (int)x2, (int)x3);
        break;
    case SYS_symlinkat:
        result = sys_symlinkat(g, x0, (int)x1, x2);
        break;
    case SYS_linkat:
        result = sys_linkat(g, (int)x0, x1, (int)x2, x3, (int)x4);
        break;
    case SYS_fchmod:
        result = sys_fchmod((int)x0, (uint32_t)x1);
        break;
    case SYS_fchmodat:
        result = sys_fchmodat(g, (int)x0, x1, (uint32_t)x2, (int)x3);
        break;
    case SYS_fchownat:
        result = sys_fchownat(g, (int)x0, x1, (uint32_t)x2, (uint32_t)x3, (int)x4);
        break;
    case SYS_fchown:
        result = sys_fchown((int)x0, (uint32_t)x1, (uint32_t)x2);
        break;
    case SYS_utimensat:
        result = sys_utimensat(g, (int)x0, x1, x2, (int)x3);
        break;
    case SYS_futex:
        result = sys_futex(g, x0, (int)x1, (uint32_t)x2,
                           x3, x4, (uint32_t)x5);
        break;
    case SYS_set_robust_list:
        result = 0;  /* Stub: robust futex cleanup not implemented.
                       * Musl calls this during pthread_create; returning 0
                       * is safe as long as threads exit cleanly. */
        break;
    case SYS_sigaltstack:
        result = signal_sigaltstack(g, x0, x1);
        break;

    /* ---- Batch 2: Process/system info ---- */
    case SYS_sched_getaffinity:
        result = sys_sched_getaffinity(g, (int)x0, x1, x2);
        break;
    case SYS_getpgid:
        result = proc_getpgid((int)x0);
        break;
    case SYS_getgroups:
        result = sys_getgroups(g, (int)x0, x1);
        break;
    case SYS_getrusage:
        result = sys_getrusage(g, (int)x0, x1);
        break;
    case SYS_prctl:
        switch ((int)x0) {
        case LINUX_PR_SET_NAME:
        case LINUX_PR_GET_NAME:
            result = 0;  /* Stub: thread naming (no real effect) */
            break;
        case LINUX_PR_SET_PDEATHSIG:
            result = 0;  /* Stub: parent death signal (not meaningful
                          * in our fork model — child is a separate hl
                          * process, not a real Linux child thread) */
            break;
        case LINUX_PR_GET_PDEATHSIG: {
            /* Return 0 (no parent death signal set) */
            int32_t sig = 0;
            if (x1 && guest_write(g, x1, &sig, 4) < 0)
                result = -LINUX_EFAULT;
            else
                result = 0;
            break;
        }
        case LINUX_PR_SET_NO_NEW_PRIVS:
            result = 0;  /* Stub: we never grant new privileges anyway */
            break;
        case LINUX_PR_GET_NO_NEW_PRIVS:
            result = 1;  /* Always report no-new-privs as set */
            break;
        case LINUX_PR_SET_DUMPABLE:
            result = 0;  /* Stub: core dumps not applicable */
            break;
        case LINUX_PR_GET_DUMPABLE:
            result = 1;  /* Report as dumpable (default Linux behavior) */
            break;
        case LINUX_PR_SET_MEM_MODEL: {
            /* PR_SET_MEM_MODEL: set per-thread memory ordering model.
             *
             * Real Linux VZ VMs return -EINVAL because standard kernels
             * don't implement PR_SET_MEM_MODEL (it's an Apple/Asahi
             * extension). Rosetta handles this gracefully — it emits
             * memory barriers in translated code instead of relying on
             * hardware TSO. Returning success here causes rosetta to
             * take a different JIT code path that leads to "BasicBlock
             * requested for unrecognized address" assertion failures.
             *
             * Verified by strace comparison: Lima VZ VM returns -EINVAL
             * for both prctl(PR_SET_MEM_MODEL, TSO) calls, and rosetta
             * runs complex binaries successfully without TSO. */
            result = -LINUX_EINVAL;
            break;
        }
        case LINUX_PR_GET_MEM_MODEL: {
            /* PR_GET_MEM_MODEL: query current memory ordering model.
             * Returns 0 (default/relaxed) or 1 (TSO). */
            if (x1 || x2 || x3 || x4) {
                result = -LINUX_EINVAL;
                break;
            }
            if (current_thread) {
                uint64_t actlr = 0;
                hv_vcpu_get_sys_reg(current_thread->vcpu,
                                    HV_SYS_REG_ACTLR_EL1, &actlr);
                result = (actlr & (1ULL << 1))
                       ? LINUX_PR_SET_MEM_MODEL_TSO
                       : LINUX_PR_SET_MEM_MODEL_DEFAULT;
            } else {
                result = LINUX_PR_SET_MEM_MODEL_DEFAULT;
            }
            break;
        }
        default:
            result = -LINUX_ENOSYS;
            break;
        }
        break;
    case SYS_getppid:
        result = proc_get_ppid();
        break;
    case SYS_sysinfo:
        result = sys_sysinfo(g, x0);
        break;
    case SYS_prlimit64:
        result = sys_prlimit64(g, (int)x0, (int)x1, x2, x3);
        break;
    case SYS_getrlimit:
        /* getrlimit(resource, rlim) — on LP64, struct rlimit == rlimit64.
         * Delegate to prlimit64 with pid=0 (self) and new_limit=0 (query). */
        result = sys_prlimit64(g, 0, (int)x0, 0, x1);
        break;
    case SYS_setrlimit:
        /* setrlimit(resource, rlim) — on LP64, struct rlimit == rlimit64. */
        result = sys_prlimit64(g, 0, (int)x0, x1, 0);
        break;

    /* ---- Batch 3: I/O optimization + sync ---- */
    case SYS_fallocate:
        result = sys_fallocate((int)x0, (int)x1, (int64_t)x2, (int64_t)x3);
        break;
    case SYS_sendfile:
        result = sys_sendfile(g, (int)x0, (int)x1, x2, x3);
        break;
    case SYS_sync:
        sync();
        result = 0;
        break;
    case SYS_fsync: {
        int fsync_fd = fd_to_host((int)x0);
        if (fsync_fd < 0) { result = -LINUX_EBADF; break; }
        result = (fsync(fsync_fd) < 0) ? linux_errno() : 0;
        break;
    }
    case SYS_fdatasync: {
        /* macOS has no fdatasync; fsync is the closest equivalent */
        int fdsync_fd = fd_to_host((int)x0);
        if (fdsync_fd < 0) { result = -LINUX_EBADF; break; }
        result = (fsync(fdsync_fd) < 0) ? linux_errno() : 0;
        break;
    }
    case SYS_sched_yield:
        sched_yield();
        result = 0;
        break;
    case SYS_copy_file_range:
        result = sys_copy_file_range(g, (int)x0, x1, (int)x2, x3, x4, (unsigned int)x5);
        break;

    /* ---- Batch 4: Signals + I/O multiplexing ---- */
    case SYS_ppoll:
        result = sys_ppoll(g, x0, (uint32_t)x1, x2, x3);
        break;
    case SYS_pselect6:
        result = sys_pselect6(g, (int)x0, x1, x2, x3, x4, x5);
        break;
    case SYS_kill: {
        int sig = (int)x1;
        int pid = (int)x0;
        int64_t our_pid = proc_get_pid();
        if (sig < 0 || sig > LINUX_NSIG) {
            result = -LINUX_EINVAL;
        } else if (sig == 0) {
            /* Signal 0: just check if process exists */
            result = (pid == (int)our_pid || pid == 0 || pid == -1
                      || pid == -(int)our_pid) ? 0 : -LINUX_ESRCH;
        } else if (pid == (int)our_pid || pid == 0 || pid == -1
                   || pid == -(int)our_pid) {
            /* Sending to self or our process group */
            signal_queue(sig);
            result = 0;
        } else {
            result = -LINUX_ESRCH;
        }
        break;
    }
    case SYS_tkill:
    case SYS_tgkill: {
        /* tkill(tid, sig); tgkill(tgid, tid, sig). Both deliver to one
         * specific thread with si_code = SI_TKILL — libcs depend on both
         * properties (glibc __nptl_setxid_sighandler for setuid/setgid,
         * musl __synccall, pthread_cancel). Queueing process-wide or with
         * SI_USER makes those handshakes hang forever. */
        int is_tkill = ((int)x8 == SYS_tkill);
        int tgid = is_tkill ? 0 : (int)x0;
        int tid = is_tkill ? (int)x0 : (int)x1;
        int sig = is_tkill ? (int)x1 : (int)x2;
        if (sig < 0 || sig > LINUX_NSIG) {
            result = -LINUX_EINVAL;
            break;
        }
        /* Linux: EINVAL for a non-positive tid, and for tgkill also for a
         * non-positive tgid. The tgid was ignored entirely, so
         * tgkill(-1, tid, sig) silently delivered instead of failing. */
        if (tid <= 0 || (!is_tkill && tgid <= 0)) {
            result = -LINUX_EINVAL;
            break;
        }
        /* Single guest process: the only valid thread group is our own. */
        if (!is_tkill && (int64_t)tgid != proc_get_pid()) {
            result = -LINUX_ESRCH;
            break;
        }
        /* Resolve to a tid under thread_lock rather than holding a table
         * pointer across the unlock, where slot recycling could redirect
         * the signal at an unrelated thread. */
        int64_t target_tid = thread_find_live_tid((int64_t)tid);
        if (target_tid == 0) {
            int64_t our_pid = proc_get_pid();
            if (tid == (int)our_pid && current_thread)
                target_tid = current_thread->guest_tid;
        }
        if (target_tid != 0) {
            if (sig > 0)
                signal_queue_directed(sig, target_tid, LINUX_SI_TKILL);
            result = 0;
        } else {
            result = -LINUX_ESRCH;
        }
        break;
    }
    case SYS_rt_tgsigqueueinfo: {
        /* rt_tgsigqueueinfo(tgid, tid, sig, uinfo): send signal with
         * siginfo to a specific thread. Used by Rosetta's runtime_signal_handler
         * to re-deliver SIGTRAP during BRK-based JIT trap-and-translate.
         *
         * Critical: we must read the siginfo payload from guest memory and
         * preserve si_code + fault address. Without this, re-delivered
         * SIGTRAP lacks the BRK fault address and Rosetta's translate()
         * cannot find the code to translate. */
        int tgid = (int)x0;
        int tid = (int)x1;
        int sig = (int)x2;
        uint64_t uinfo_gva = x3;
        (void)tgid;  /* Single-process: tgid is always ours */

        if (sig < 1 || sig > LINUX_NSIG) {
            result = -LINUX_EINVAL;
            break;
        }

        /* Find the target thread */
        thread_entry_t *target = thread_find((int64_t)tid);
        if (!target) {
            int64_t our_pid = proc_get_pid();
            if (tid == (int)our_pid) target = current_thread;
        }
        if (!target) {
            result = -LINUX_ESRCH;
            break;
        }

        /* Read siginfo from guest memory to preserve fault information */
        linux_siginfo_t info;
        memset(&info, 0, sizeof(info));
        if (uinfo_gva && guest_read(g, uinfo_gva, &info, sizeof(info)) == 0) {
            /* For fault-type signals, extract si_addr (uint64_t at byte
             * offset 16, overlapping si_pid/si_uid in the siginfo union).
             * Set pending fault info so signal_deliver() populates the
             * signal frame with the correct fault address. */
            int is_fault = (sig == LINUX_SIGTRAP || sig == LINUX_SIGSEGV ||
                            sig == LINUX_SIGBUS  || sig == LINUX_SIGFPE  ||
                            sig == LINUX_SIGILL);
            if (is_fault && info.si_code > 0) {
                uint64_t fault_addr;
                memcpy(&fault_addr, &info.si_pid, sizeof(fault_addr));
                signal_set_fault_info(info.si_code, fault_addr, 0);

                if (verbose)
                    fprintf(stderr, "hl: rt_tgsigqueueinfo(tgid=%d, tid=%d, "
                            "sig=%d, si_code=%d, fault_addr=0x%llx)\n",
                            tgid, tid, sig, info.si_code,
                            (unsigned long long)fault_addr);
            } else {
                if (verbose)
                    fprintf(stderr, "hl: rt_tgsigqueueinfo(tgid=%d, tid=%d, "
                            "sig=%d, si_code=%d)\n",
                            tgid, tid, sig, info.si_code);
            }
        } else {
            if (verbose)
                fprintf(stderr, "hl: rt_tgsigqueueinfo(tgid=%d, tid=%d, "
                        "sig=%d, uinfo=0x%llx [unreadable])\n",
                        tgid, tid, sig, (unsigned long long)uinfo_gva);
            result = -LINUX_EFAULT;
            break;
        }

        /* Rosetta re-delivers the translated signal through this syscall.
         * Keep both its target and siginfo code: collapsing this to the
         * process-directed signal_queue() replaced SI_TKILL with SI_USER,
         * so the translated x86_64 SA_SIGINFO handler observed si_code=0. */
        signal_queue_directed(sig, target->guest_tid, info.si_code);
        result = 0;
        break;
    }
    case SYS_rt_sigsuspend:
        result = signal_rt_sigsuspend(g, x0, x1);
        break;
    case SYS_rt_sigpending:
        result = signal_rt_sigpending(g, x0, x1);
        break;
    case SYS_rt_sigreturn: {
        int ret = signal_rt_sigreturn(vcpu, g);
        if (ret == SYSCALL_EXEC_HAPPENED)
            return SYSCALL_EXEC_HAPPENED;
        result = ret;
        break;
    }
    case SYS_setpgid:
        result = proc_setpgid((int)x0, (int)x1);
        break;
    case SYS_setsid:
        result = proc_setsid();
        break;

    /* ---- Quick-win syscalls ---- */
    case SYS_truncate:
        result = sys_truncate(g, x0, (int64_t)x1);
        break;
    case SYS_flock: {
        /* Emulate Linux's separate flock(2) namespace. The operations
         * are NOT the same constants (Linux LOCK_SH=1, LOCK_EX=2,
         * LOCK_UN=8 vs macOS F_RDLCK=1, F_WRLCK=3, F_UNLCK=2), and
         * macOS additionally merges flock(2) and fcntl locks into one
         * vnode list while Linux keeps two namespaces.  flock_ns.c
         * handles both: it translates the op and takes the kernel lock
         * on a hidden sidecar inode so flock(2) and fcntl F_*LK
         * locks stay independent. */
        result = hl_flock_set((int)x0, (int)x1);
        break;
    }
    case SYS_setuid:
    case SYS_setgid:
    case SYS_setreuid:
    case SYS_setregid:
    case SYS_setresuid:
    case SYS_setresgid:
        result = 0;  /* Stub: pretend success */
        break;
    case SYS_getresuid: {
        /* Write {ruid,euid,suid} = the guest identity (all three the
         * same; setuid/setresuid are no-op stubs above). */
        uint32_t uid = hl_id_guest_uid();
        if ((x0 && guest_write(g, x0, &uid, 4) < 0) ||
            (x1 && guest_write(g, x1, &uid, 4) < 0) ||
            (x2 && guest_write(g, x2, &uid, 4) < 0)) {
            result = -LINUX_EFAULT;
            break;
        }
        result = 0;
        break;
    }
    case SYS_getresgid: {
        uint32_t gid = hl_id_guest_gid();
        if ((x0 && guest_write(g, x0, &gid, 4) < 0) ||
            (x1 && guest_write(g, x1, &gid, 4) < 0) ||
            (x2 && guest_write(g, x2, &gid, 4) < 0)) {
            result = -LINUX_EFAULT;
            break;
        }
        result = 0;
        break;
    }
    case SYS_setpriority:
        result = 0;  /* Stub: pretend success */
        break;
    case SYS_getpriority:
        result = 20;  /* Default nice value */
        break;
    case SYS_close_range:
        result = sys_close_range((unsigned int)x0, (unsigned int)x1,
                                  (unsigned int)x2);
        break;
    case SYS_statx:
        result = sys_statx(g, (int)x0, x1, (int)x2, (unsigned int)x3, x4);
        break;

    /* ---- Process management ---- */
    case SYS_execve:
        result = sys_execve(vcpu, g, x0, x1, x2, verbose);
        if (result == SYSCALL_EXEC_HAPPENED)
            return SYSCALL_EXEC_HAPPENED;
        break;
    case SYS_execveat: {
        /* execveat(dirfd, pathname, argv, envp, flags)
         * x0=dirfd, x1=pathname, x2=argv, x3=envp, x4=flags */
        int dirfd = (int)x0;
        int flags = (int)x4;

        if (dirfd == LINUX_AT_FDCWD && !(flags & LINUX_AT_EMPTY_PATH)) {
            /* Simple case: relative to CWD = same as execve */
            result = sys_execve(vcpu, g, x1, x2, x3, verbose);
            if (result == SYSCALL_EXEC_HAPPENED)
                return SYSCALL_EXEC_HAPPENED;
        } else if (flags & LINUX_AT_EMPTY_PATH) {
            /* AT_EMPTY_PATH: execute the file referred to by dirfd.
             * Resolve the host fd's path and pass to sys_execve. */
            int host_fd = fd_to_host(dirfd);
            if (host_fd < 0) { result = -LINUX_EBADF; break; }
            char fd_path[LINUX_PATH_MAX];
            if (fcntl(host_fd, F_GETPATH, fd_path) < 0) {
                result = -LINUX_ENOENT;
                break;
            }
            /* Write the resolved path into guest memory temporarily.
             * Use the top of the stack scratch area (above stack_top). */
            uint64_t tmp_gva = g->stack_top + 0x1000;
            size_t pathlen = strlen(fd_path) + 1;
            if (guest_write(g, tmp_gva, fd_path, pathlen) < 0) {
                result = -LINUX_EFAULT;
                break;
            }
            result = sys_execve(vcpu, g, tmp_gva, x2, x3, verbose);
            if (result == SYSCALL_EXEC_HAPPENED)
                return SYSCALL_EXEC_HAPPENED;
        } else {
            /* dirfd + relative pathname: resolve via host openat.
             * Read pathname from guest, open relative to dirfd, get path. */
            char pathname[LINUX_PATH_MAX];
            if (guest_read_str(g, x1, pathname, sizeof(pathname)) < 0) {
                result = -LINUX_EFAULT;
                break;
            }
            int host_dirfd = fd_to_host(dirfd);
            if (host_dirfd < 0) { result = -LINUX_EBADF; break; }
            int tmp_fd = openat(host_dirfd, pathname, O_RDONLY);
            if (tmp_fd < 0) { result = linux_errno(); break; }
            char resolved[LINUX_PATH_MAX];
            if (fcntl(tmp_fd, F_GETPATH, resolved) < 0) {
                close(tmp_fd);
                result = -LINUX_ENOENT;
                break;
            }
            close(tmp_fd);
            uint64_t tmp_gva = g->stack_top + 0x1000;
            size_t pathlen = strlen(resolved) + 1;
            if (guest_write(g, tmp_gva, resolved, pathlen) < 0) {
                result = -LINUX_EFAULT;
                break;
            }
            result = sys_execve(vcpu, g, tmp_gva, x2, x3, verbose);
            if (result == SYSCALL_EXEC_HAPPENED)
                return SYSCALL_EXEC_HAPPENED;
        }
        break;
    }
    case SYS_clone:
        if (verbose)
            fprintf(stderr, "hl: clone(flags=0x%llx, stack=0x%llx, ptid=0x%llx, tls=0x%llx, ctid=0x%llx)\n",
                    (unsigned long long)x0, (unsigned long long)x1,
                    (unsigned long long)x2, (unsigned long long)x3,
                    (unsigned long long)x4);
        result = sys_clone(vcpu, g, x0, x1, x2, x3, x4, verbose);
        break;
    case SYS_ptrace:
        if (verbose)
            fprintf(stderr, "hl: ptrace(request=0x%llx, pid=%lld, addr=0x%llx, data=0x%llx)\n",
                    (unsigned long long)x0, (long long)(int64_t)x1,
                    (unsigned long long)x2, (unsigned long long)x3);
        result = sys_ptrace(g, x0, (int64_t)x1, x2, x3);
        break;
    case SYS_wait4:
        result = sys_wait4(g, (int)x0, x1, (int)x2, x3);
        break;
    case SYS_waitid:
        result = sys_waitid(g, (int)x0, (int64_t)x1, x2, (int)x3);
        break;

    /* ---- Splice/tee/vmsplice emulation ---- */
    case SYS_splice:
        result = sys_splice(g, (int)x0, x1, (int)x2, x3, (size_t)x4,
                             (unsigned int)x5);
        break;
    case SYS_vmsplice:
        result = sys_vmsplice(g, (int)x0, x1, (unsigned long)x2,
                               (unsigned int)x3);
        break;
    case SYS_tee:
        result = sys_tee((int)x0, (int)x1, (size_t)x2, (unsigned int)x3);
        break;

    /* ---- Timer syscalls ---- */
    case SYS_setitimer:
        result = sys_setitimer(g, (int)x0, x1, x2);
        break;
    case SYS_getitimer:
        result = sys_getitimer(g, (int)x0, x1);
        break;
    case SYS_timerfd_create:
        result = sys_timerfd_create((int)x0, (int)x1);
        break;
    case SYS_timerfd_settime:
        result = sys_timerfd_settime(g, (int)x0, (int)x1, x2, x3);
        break;
    case SYS_timerfd_gettime:
        result = sys_timerfd_gettime(g, (int)x0, x1);
        break;

    /* ---- epoll (emulated via kqueue) ---- */
    case SYS_epoll_create1:
        result = sys_epoll_create1((int)x0);
        break;
    case SYS_epoll_ctl:
        result = sys_epoll_ctl(g, (int)x0, (int)x1, (int)x2, x3);
        break;
    case SYS_epoll_pwait:
        result = sys_epoll_pwait(g, (int)x0, x1, (int)x2, (int)x3, x4);
        break;

    /* ---- eventfd / signalfd ---- */
    case SYS_eventfd2:
        result = sys_eventfd2((unsigned int)x0, (int)x1);
        break;
    case SYS_signalfd4:
        result = sys_signalfd4(g, (int)x0, x1, x2, (int)x3);
        break;

    /* ---- inotify (emulated via kqueue EVFILT_VNODE) ---- */
    case SYS_inotify_init1:
        result = sys_inotify_init1((int)x0);
        break;
    case SYS_inotify_add_watch:
        result = sys_inotify_add_watch(g, (int)x0, x1, (uint32_t)x2);
        break;
    case SYS_inotify_rm_watch:
        result = sys_inotify_rm_watch((int)x0, (int)x1);
        break;

    /* ---- xattr syscalls ---- */
    case SYS_getxattr:
        result = sys_getxattr(g, x0, x1, x2, x3, 0);
        break;
    case SYS_lgetxattr:
        result = sys_getxattr(g, x0, x1, x2, x3, 1);
        break;
    case SYS_setxattr:
        result = sys_setxattr(g, x0, x1, x2, x3, (int)x4, 0);
        break;
    case SYS_lsetxattr:
        result = sys_setxattr(g, x0, x1, x2, x3, (int)x4, 1);
        break;
    case SYS_listxattr:
        result = sys_listxattr(g, x0, x1, x2, 0);
        break;
    case SYS_llistxattr:
        result = sys_listxattr(g, x0, x1, x2, 1);
        break;
    case SYS_removexattr:
        result = sys_removexattr(g, x0, x1, 0);
        break;
    case SYS_lremovexattr:
        result = sys_removexattr(g, x0, x1, 1);
        break;
    case SYS_fgetxattr:
        result = sys_fgetxattr(g, (int)x0, x1, x2, x3);
        break;
    case SYS_fsetxattr:
        result = sys_fsetxattr(g, (int)x0, x1, x2, x3, (int)x4);
        break;
    case SYS_flistxattr:
        result = sys_flistxattr(g, (int)x0, x1, x2);
        break;
    case SYS_fremovexattr:
        result = sys_fremovexattr(g, (int)x0, x1);
        break;

    /* ---- chroot ---- */
    case SYS_chroot:
        result = sys_chroot(g, x0);
        break;

    /* ---- Vectored positioned I/O ---- */
    /* aarch64: offset is a single 64-bit register (x3 for preadv/pwritev,
     * x3 for preadv2/pwritev2 with flags in x4). */
    case SYS_preadv:
        result = sys_preadv(g, (int)x0, x1, (int)x2, (int64_t)x3);
        break;
    case SYS_pwritev:
        result = sys_pwritev(g, (int)x0, x1, (int)x2, (int64_t)x3);
        break;
    case SYS_preadv2:
        result = sys_preadv2(g, (int)x0, x1, (int)x2,
                             (int64_t)x3, (int)x4);
        break;
    case SYS_pwritev2:
        result = sys_pwritev2(g, (int)x0, x1, (int)x2,
                              (int64_t)x3, (int)x4);
        break;

    /* ---- Network batch I/O ---- */
    case SYS_sendmmsg:
        result = sys_sendmmsg(g, (int)x0, x1, (unsigned int)x2, (int)x3);
        break;
    case SYS_recvmmsg:
        result = sys_recvmmsg(g, (int)x0, x1, (unsigned int)x2,
                              (int)x3, x4);
        break;

    /* ---- Advisory / scheduling stubs ---- */
    case SYS_fadvise64:
        result = 0;  /* Advisory only — safe to ignore */
        break;
    case SYS_sched_setaffinity:
        result = 0;  /* Stub: macOS doesn't expose CPU affinity to HVF */
        break;

    /* ---- Misc stubs ---- */
    case SYS_sethostname:
        result = -LINUX_EPERM;  /* Pretend we lack permission */
        break;
    case SYS_memfd_create: {
        /* Emulate with a temp file */
        char template[] = "/tmp/hl-memfd-XXXXXX";
        int fd = mkstemp(template);
        if (fd < 0) { result = linux_errno(); break; }
        unlink(template);  /* Unlink immediately — fd keeps it alive */
        int gfd = fd_alloc(FD_REGULAR, fd);
        if (gfd < 0) { close(fd); result = -LINUX_ENOMEM; break; }
        /* MFD_CLOEXEC = 1 on Linux */
        if ((int)x1 & 1)
            fd_table[gfd].linux_flags |= LINUX_O_CLOEXEC;
        result = gfd;
        break;
    }
    case SYS_mlock:
    case SYS_munlock:
        result = 0;  /* Stub: pretend success */
        break;
    case SYS_msync: {
        /* Passthrough to host msync — but we don't have real mmap,
         * so just return success */
        result = 0;
        break;
    }
    case SYS_mincore:
        result = -LINUX_ENOSYS;  /* Not meaningful in our model */
        break;
    case SYS_membarrier:
        result = 0;  /* Stub: our single-process model with HVF vCPU
                       * synchronization makes explicit membarrier
                       * unnecessary. GHC RTS calls this during init. */
        break;
    case SYS_clone3:
        /* Modern musl might try clone3 first, then fall back to clone */
        result = -LINUX_ENOSYS;
        break;

    /* ---- SysV SHM (MIT-SHM / X11 image path) ---- */
    case SYS_shmget:
        result = sys_shmget(g, (int64_t)x0, x1, (int)x2);
        break;
    case SYS_shmctl:
        result = sys_shmctl(g, (int)x0, (int)x1, x2);
        break;
    /* shmat/shmdt mutate g->regions[] and the guest page tables, exactly
     * like mmap/munmap/mprotect, so they need mmap_lock too. Without it a
     * concurrent mmap on another vCPU thread raced guest_region_add()'s
     * insertion shift against guest_region_remove()'s memmove, losing or
     * duplicating entries and corrupting the gap allocator.
     *
     * Lock order is mmap_lock -> shm_lock, matching the edge that already
     * exists via gva_resolve() -> hl_shm_resolve(); nothing takes mmap_lock
     * while holding shm_lock, so this adds no cycle. */
    case SYS_shmat:
        pthread_mutex_lock(&mmap_lock);
        result = sys_shmat(g, (int)x0, x1, (int)x2);
        pthread_mutex_unlock(&mmap_lock);
        break;
    case SYS_shmdt:
        pthread_mutex_lock(&mmap_lock);
        result = sys_shmdt(g, x0);
        pthread_mutex_unlock(&mmap_lock);
        break;

    default:
        if (verbose) {
            fprintf(stderr, "hl: unimplemented syscall %llu "
                    "(x0=0x%llx, x1=0x%llx, x2=0x%llx, x3=0x%llx, "
                    "x4=0x%llx, x5=0x%llx)\n",
                    (unsigned long long)x8,
                    (unsigned long long)x0, (unsigned long long)x1,
                    (unsigned long long)x2, (unsigned long long)x3,
                    (unsigned long long)x4, (unsigned long long)x5);
        }
        result = -LINUX_ENOSYS;
        break;
    }

    if (syscall_stats_enabled()) {
        if ((int)x8 == SYS_close && (int)x0 >= 0)
            syscall_stats_clear_fd((int)x0);
        syscall_stats_note((unsigned)x8, result, x0, x1, x2);
        if (stats_time) {
            struct timespec stats_t1;
            clock_gettime(CLOCK_MONOTONIC, &stats_t1);
            unsigned long long ns =
                (unsigned long long)(stats_t1.tv_sec - stats_t0.tv_sec) * 1000000000ULL +
                (unsigned long long)(stats_t1.tv_nsec - stats_t0.tv_nsec);
            syscall_stats_note_time_ns(ns);
        }
        if ((int)x8 == SYS_exit_group || (int)x8 == SYS_exit)
            syscall_stats_dump("exit");
    }

    if (!should_exit) {
        /* Verbose: log syscall return value and file paths */
        if (verbose) {
            fprintf(stderr, "hl:   → %lld (0x%llx)\n",
                    (long long)result, (unsigned long long)(uint64_t)result);
            /* Log file paths for openat/readlinkat */
            if ((int)x8 == SYS_openat || (int)x8 == SYS_readlinkat ||
                (int)x8 == SYS_faccessat) {
                char pathbuf[256];
                if (guest_read_str(g, x1, pathbuf, sizeof(pathbuf)) >= 0)
                    fprintf(stderr, "hl:   path=\"%s\"\n", pathbuf);
            }
        }
        /* Write result back to X0 */
        hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)result);

        /* Signal the shim without clobbering guest registers. */
        hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL1, g->need_tlbi ? 1 : 0);
        g->need_tlbi = 0;
    }

    return should_exit;
}
