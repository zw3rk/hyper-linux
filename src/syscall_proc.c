/* syscall_proc.c — Process state and management for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Owns all static process state: guest PID/PPID, shim blob reference,
 * ELF path, command line, and the process table for tracking fork
 * children. Provides accessor functions for modules that need this
 * state (fork_ipc.c, syscall_exec.c, proc_emulation.c).
 *
 * Also contains wait4, waitid, and the vCPU run loop.
 */
#include "syscall_proc.h"
#include "syscall_internal.h"
#include "syscall_signal.h"
#include "hv_util.h"
#include "crash_report.h"
#include "thread.h"
#include "futex.h"
#include "gdb_stub.h"
#include "syscall_poll.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/event.h>
#include <sys/resource.h>       /* struct rusage, for wait4 rusage population */
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <libproc.h>
#include <limits.h>

/* ---------- Process state ---------- */

/* Current guest PID and PPID. Initial process is PID=1, PPID=0. */
static int64_t guest_pid = 1;
static int64_t parent_pid = 0;

/* Shim blob reference (set by proc_set_shim from hl.c) */
static const unsigned char *shim_blob_ptr = NULL;
static unsigned int shim_blob_size = 0;

/* Current ELF binary path for /proc/self/exe emulation */
static char elf_path[LINUX_PATH_MAX] = {0};

/* Guest command line for /proc/self/cmdline (NUL-separated argv) */
static char cmdline_buf[8192] = {0};
static size_t cmdline_len = 0;

/* Absolute path of the hl binary itself (for spawning sub-processes like
 * rosettad).  Set once at startup via _NSGetExecutablePath(). */
static char hl_path[LINUX_PATH_MAX] = {0};

/* Sysroot path for dynamic linker library resolution */
static char sysroot_path[LINUX_PATH_MAX] = {0};

/* W^X toggle counters for JIT debugging */
static _Atomic uint64_t wxcount_to_rx = 0;  /* RW→RX (exec fault) */
static _Atomic uint64_t wxcount_to_rw = 0;  /* RX→RW (write fault) */
static _Atomic uint64_t sysreg_write_count = 0;  /* EC=0x18 Dir=0 (DC CVAU, IC IVAU, etc.) */

/* Process table for tracking fork children */
static proc_entry_t proc_table[PROC_TABLE_SIZE];
static pthread_mutex_t pid_lock = PTHREAD_MUTEX_INITIALIZER; /* Lock order: 6 */
static pthread_cond_t  pid_cond = PTHREAD_COND_INITIALIZER;  /* Signaled on child exit */
static uint64_t pid_generation;
static int child_notify_kq = -1;
static void proc_registry_remove(int64_t pid);

static void child_changed_locked(void) {
    pid_generation++;
    pthread_cond_broadcast(&pid_cond);
}

static void child_retire_locked(proc_entry_t *entry) {
    proc_registry_remove(entry->guest_pid);
    entry->active = 0;
    child_changed_locked();
}

static void child_wait_locked(int options) {
    if (atomic_load(&exit_group_requested))
        return;
    int err;
    if (options & (WUNTRACED | WCONTINUED)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        err = pthread_cond_timedwait(&pid_cond, &pid_lock, &ts);
    } else {
        err = pthread_cond_wait(&pid_cond, &pid_lock);
    }
    if (err && err != ETIMEDOUT) {
        fprintf(stderr, "hl: child condition wait: %s\n", strerror(err));
        abort();
    }
}

static int child_watch_locked(int slot, siginfo_t *info) {
    proc_entry_t *entry = &proc_table[slot];
    uintptr_t token = (uintptr_t)entry->guest_pid * PROC_TABLE_SIZE + slot;
    struct kevent event;
    EV_SET(&event, entry->host_pid, EVFILT_PROC, EV_ADD | EV_ONESHOT,
           NOTE_EXIT | NOTE_EXITSTATUS, 0, (void *)token);
    int rc;
    do {
        rc = kevent(child_notify_kq, &event, 1, NULL, 0, NULL);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0)
        return 0;
    if (errno != ESRCH) {
        perror("hl: kqueue child registration");
        abort();
    }
    /* A child that exited before registration is no longer watchable. */
    do {
        rc = waitid(P_PID, (id_t)entry->host_pid, info, WEXITED | WNOWAIT);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0 || info->si_pid != entry->host_pid) {
        perror("hl: kqueue already-exited child waitid");
        abort();
    }
    entry->exit_notified = 1;
    child_changed_locked();
    return 1;
}

static void child_signal_reaped(int64_t guest_child, int status) {
    if (WIFEXITED(status))
        signal_queue_child(guest_child, 1, WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        signal_queue_child(guest_child, WCOREDUMP(status) ? 3 : 2,
                           WTERMSIG(status));
}

static void *child_notify_main(void *unused) {
    (void)unused;
    struct kevent events[PROC_TABLE_SIZE];
    for (;;) {
        int n = kevent(child_notify_kq, NULL, 0, events, PROC_TABLE_SIZE, NULL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            perror("hl: kqueue child notification");
            abort();
        }
        for (int i = 0; i < n; i++) {
            struct kevent *event = &events[i];
            if ((event->flags & EV_ERROR) ||
                event->filter != EVFILT_PROC || !(event->fflags & NOTE_EXIT)) {
                fprintf(stderr, "hl: unexpected child kevent: flags=%x "
                        "fflags=%x data=%lld\n", event->flags, event->fflags,
                        (long long)event->data);
                abort();
            }
            /* XNU may post NOTE_EXIT before the child is a reapable zombie. */
            siginfo_t ready;
            while (waitid(P_PID, (id_t)event->ident, &ready,
                          WEXITED | WNOWAIT) < 0 && errno == EINTR)
                ;
            uintptr_t token = (uintptr_t)event->udata;
            int slot = token % PROC_TABLE_SIZE;
            int64_t guest_child = token / PROC_TABLE_SIZE;
            int notify = 0;
            pthread_mutex_lock(&pid_lock);
            proc_entry_t *entry = &proc_table[slot];
            if (entry->active && entry->host_pid == (pid_t)event->ident &&
                entry->guest_pid == guest_child && !entry->exited &&
                !entry->exit_notified) {
                entry->exit_notified = 1;
                child_changed_locked();
                notify = 1;
            }
            pthread_mutex_unlock(&pid_lock);
            if (notify)
                child_signal_reaped(guest_child, (int)event->data);
        }
    }
    return NULL;
}

static int child_notify_init(void) {
    struct sigaction old;
    if (sigaction(SIGCHLD, NULL, &old) < 0)
        return -1;
    if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) {
        errno = EBUSY;
        return -1;
    }
    child_notify_kq = kqueue();
    if (child_notify_kq < 0)
        return -1;
    if (fcntl(child_notify_kq, F_SETFD, FD_CLOEXEC) < 0)
        goto fail;
    struct sigaction action = {0};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, NULL) < 0)
        goto fail;
    pthread_t thread;
    int err = pthread_create(&thread, NULL, child_notify_main, NULL);
    if (err) {
        sigaction(SIGCHLD, &old, NULL);
        errno = err;
        goto fail;
    }
    pthread_detach(thread);
    return 0;
fail: {
    int saved = errno;
    close(child_notify_kq);
    child_notify_kq = -1;
    errno = saved;
    return -1;
}
}

#define PROC_REGISTRY_SIZE 512
#define PROC_POOL_MAX HL_FORK_POOL_MAX
typedef struct {
    int64_t guest_pid;
    int64_t ppid, pgid, sid;
    int did_exec;
    pid_t host_pid;
    uint64_t start_sec, start_usec;
    char exe[LINUX_PATH_MAX];
} proc_registry_entry_t;

typedef struct {
    pid_t host_pid;
    uint64_t start_sec, start_usec;
} proc_pool_entry_t;

typedef struct {
    _Atomic uint32_t next_pid;
    proc_registry_entry_t entries[PROC_REGISTRY_SIZE];
    proc_pool_entry_t pool[PROC_POOL_MAX];
} proc_registry_t;

static proc_registry_t *registry;
static int registry_fd = -1;
static pthread_mutex_t registry_mutex = PTHREAD_MUTEX_INITIALIZER;

static proc_registry_entry_t *registry_find(int64_t pid) {
    for (int i = 0; i < PROC_REGISTRY_SIZE; i++)
        if (registry->entries[i].guest_pid == pid)
            return &registry->entries[i];
    return NULL;
}

static int registry_lock(void) {
    pthread_mutex_lock(&registry_mutex);
    struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET,
                          .l_start = 0, .l_len = 1 };
    while (fcntl(registry_fd, F_SETLKW, &lock) < 0) {
        if (errno == EINTR) continue;
        pthread_mutex_unlock(&registry_mutex);
        return -1;
    }
    return 0;
}

static int registry_unlock(void) {
    struct flock lock = { .l_type = F_UNLCK, .l_whence = SEEK_SET,
                          .l_start = 0, .l_len = 1 };
    int rc = fcntl(registry_fd, F_SETLK, &lock);
    pthread_mutex_unlock(&registry_mutex);
    return rc;
}

int proc_registry_fd(void) {
    return registry_fd;
}

int proc_registry_attach(int fd) {
    void *p = mmap(NULL, sizeof(*registry), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return -1;
    if (registry) {
        munmap(registry, sizeof(*registry));
        close(registry_fd);
    }
    registry = p;
    registry_fd = fd;
    return 0;
}

static int registry_process_info(pid_t pid, struct proc_bsdinfo *info) {
    errno = 0;
    int n = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, info, sizeof(*info));
    if (n == sizeof(*info)) return 0;
    if (n == 0 && errno == 0) errno = ESRCH;
    return -1;
}

static int registry_live(const proc_registry_entry_t *entry) {
    struct proc_bsdinfo info;
    if (registry_process_info(entry->host_pid, &info) < 0) {
        if (errno == ESRCH) return 0;
        return -1;
    }
    return info.pbi_status != SZOMB &&
           info.pbi_start_tvsec == entry->start_sec &&
           info.pbi_start_tvusec == entry->start_usec;
}

static int pool_entry_live(const proc_pool_entry_t *entry) {
    struct proc_bsdinfo info;
    if (registry_process_info(entry->host_pid, &info) < 0) {
        if (errno == ESRCH) return 0;
        return -1;
    }
    return info.pbi_status != SZOMB &&
           info.pbi_start_tvsec == entry->start_sec &&
           info.pbi_start_tvusec == entry->start_usec;
}

int proc_pool_has_capacity(int limit) {
    if (registry_lock() < 0) return -1;
    int count = 0, rc = 0;
    for (int i = 0; i < PROC_POOL_MAX; i++) {
        proc_pool_entry_t *entry = &registry->pool[i];
        if (!entry->host_pid) continue;
        int live = pool_entry_live(entry);
        if (live < 0) { rc = -1; break; }
        if (live) count++;
        else memset(entry, 0, sizeof(*entry));
    }
    if (registry_unlock() < 0) return -1;
    return rc < 0 ? -1 : count < limit;
}

int proc_pool_claim(int limit) {
    struct proc_bsdinfo info;
    if (registry_process_info(getpid(), &info) < 0) return -1;
    if (registry_lock() < 0) return -1;
    int count = 0, free_slot = -1, rc = -1;
    for (int i = 0; i < PROC_POOL_MAX; i++) {
        proc_pool_entry_t *entry = &registry->pool[i];
        if (entry->host_pid) {
            int live = pool_entry_live(entry);
            if (live < 0) goto out;
            if (live) { count++; continue; }
            memset(entry, 0, sizeof(*entry));
        }
        if (free_slot < 0) free_slot = i;
    }
    if (count >= limit || free_slot < 0) { rc = -2; goto out; }
    proc_pool_entry_t *entry = &registry->pool[free_slot];
    entry->host_pid = getpid();
    entry->start_sec = info.pbi_start_tvsec;
    entry->start_usec = info.pbi_start_tvusec;
    rc = free_slot;
out:
    if (registry_unlock() < 0) return -1;
    return rc;
}

int proc_pool_release(int slot) {
    if (slot < 0 || slot >= PROC_POOL_MAX) { errno = EINVAL; return -1; }
    if (registry_lock() < 0) return -1;
    proc_pool_entry_t *entry = &registry->pool[slot];
    if (entry->host_pid != getpid()) {
        registry_unlock();
        errno = EINVAL;
        return -1;
    }
    memset(entry, 0, sizeof(*entry));
    return registry_unlock();
}

int proc_registry_add(int64_t guest_pid_val, pid_t host_pid, const char *path) {
    struct proc_bsdinfo info;
    if (registry_process_info(host_pid, &info) < 0) return -1;
    if (registry_lock() < 0) return -1;
    int slot = -1;
    for (int i = 0; i < PROC_REGISTRY_SIZE; i++) {
        if (!registry->entries[i].guest_pid) { slot = i; break; }
        int live = registry_live(&registry->entries[i]);
        if (live < 0) {
            int saved = errno;
            if (registry_unlock() < 0) return -1;
            errno = saved;
            return -1;
        }
        if (!live) {
            proc_registry_entry_t *parent =
                registry_find(registry->entries[i].ppid);
            int parent_live = parent ? registry_live(parent) : 0;
            if (parent_live < 0) {
                int saved = errno;
                if (registry_unlock() < 0) return -1;
                errno = saved;
                return -1;
            }
            if (!parent_live) { slot = i; break; }
        }
    }
    if (slot < 0) {
        if (registry_unlock() < 0) return -1;
        errno = EAGAIN;
        return -1;
    }
    proc_registry_entry_t *entry = &registry->entries[slot];
    proc_registry_entry_t *parent = registry_find(guest_pid);
    int64_t pgid = parent ? parent->pgid : guest_pid_val;
    int64_t sid = parent ? parent->sid : 0;
    memset(entry, 0, sizeof(*entry));
    entry->guest_pid = guest_pid_val;
    entry->ppid = parent ? guest_pid : 0;
    entry->pgid = pgid;
    entry->sid = sid;
    entry->host_pid = host_pid;
    entry->start_sec = info.pbi_start_tvsec;
    entry->start_usec = info.pbi_start_tvusec;
    snprintf(entry->exe, sizeof(entry->exe), "%s", path ? path : "");
    return registry_unlock();
}

static void proc_registry_remove(int64_t pid) {
    if (registry_lock() < 0) {
        perror("hl: process registry lock");
        abort();
    }
    proc_registry_entry_t *entry = registry_find(pid);
    if (!entry) {
        fprintf(stderr, "hl: process registry missing child %lld\n",
                (long long)pid);
        abort();
    }
    memset(entry, 0, sizeof(*entry));
    if (registry_unlock() < 0) {
        perror("hl: process registry unlock");
        abort();
    }
}

int64_t proc_getpgid(int pid) {
    if (pid < 0) return -LINUX_ESRCH;
    if (registry_lock() < 0) return linux_errno();
    proc_registry_entry_t *entry = registry_find(pid ? pid : guest_pid);
    int64_t result = entry ? entry->pgid : -LINUX_ESRCH;
    if (registry_unlock() < 0) return linux_errno();
    return result;
}

int64_t proc_setpgid(int pid, int pgid) {
    if (pid < 0 || pgid < 0) return -LINUX_EINVAL;
    if (!pid) pid = (int)guest_pid;
    if (!pgid) pgid = pid;
    if (registry_lock() < 0) return linux_errno();
    proc_registry_entry_t *self = registry_find(guest_pid);
    proc_registry_entry_t *target = registry_find(pid);
    int64_t result = 0;
    if (!self || !target || (pid != guest_pid && target->ppid != guest_pid))
        result = -LINUX_ESRCH;
    else if (target->sid != self->sid || target->sid == target->guest_pid)
        result = -LINUX_EPERM;
    else if (pid != guest_pid && target->did_exec)
        result = -LINUX_EACCES;
    else if (pgid != pid) {
        int found = 0;
        for (int i = 0; i < PROC_REGISTRY_SIZE; i++)
            if (registry->entries[i].guest_pid &&
                registry->entries[i].pgid == pgid &&
                registry->entries[i].sid == self->sid) {
                found = 1;
                break;
            }
        if (!found) result = -LINUX_EPERM;
    }
    if (!result) target->pgid = pgid;
    if (registry_unlock() < 0) return linux_errno();
    return result;
}

int64_t proc_setsid(void) {
    if (registry_lock() < 0) return linux_errno();
    proc_registry_entry_t *self = registry_find(guest_pid);
    int64_t result = -LINUX_ESRCH;
    if (self) {
        result = guest_pid;
        for (int i = 0; i < PROC_REGISTRY_SIZE; i++)
            if (registry->entries[i].guest_pid &&
                registry->entries[i].pgid == guest_pid) {
                result = -LINUX_EPERM;
                break;
            }
        if (result > 0) self->sid = self->pgid = guest_pid;
    }
    if (registry_unlock() < 0) return linux_errno();
    return result;
}

void proc_mark_exec(void) {
    if (registry_lock() < 0) {
        perror("hl: process registry lock");
        abort();
    }
    proc_registry_entry_t *entry = registry_find(guest_pid);
    if (!entry) {
        fprintf(stderr, "hl: process registry missing current process\n");
        abort();
    }
    entry->did_exec = 1;
    if (registry_unlock() < 0) {
        perror("hl: process registry unlock");
        abort();
    }
}

/* The caller holds pid_lock. A matching group keeps the registry locked
 * across the nonblocking host wait, serializing it with setpgid/setsid. */
static int64_t group_wait_lock(int64_t pid, int64_t pgid) {
    if (registry_lock() < 0) return linux_errno();
    proc_registry_entry_t *entry = registry_find(pid);
    int match = entry && entry->pgid == pgid;
    if (!match && registry_unlock() < 0) return linux_errno();
    if (!entry) return -LINUX_EIO;
    return match;
}

int proc_registry_exe(int64_t guest_pid_val, char *path, size_t size) {
    if (registry_lock() < 0) return -1;
    int rc = -1, saved = ENOENT;
    for (int i = 0; i < PROC_REGISTRY_SIZE; i++) {
        proc_registry_entry_t *entry = &registry->entries[i];
        if (entry->guest_pid != guest_pid_val) continue;
        int live = registry_live(entry);
        if (live < 0) { saved = errno; break; }
        if (!live || !entry->exe[0]) break;
        if (snprintf(path, size, "%s", entry->exe) >= (int)size) {
            saved = ENAMETOOLONG;
            break;
        }
        rc = 0;
        break;
    }
    if (registry_unlock() < 0) return -1;
    if (rc < 0) errno = saved;
    return rc;
}

/* Global flag for exit_group: signals all threads to terminate.
 * Atomic to avoid undefined behavior under C11 memory model when
 * multiple threads read/write concurrently. */
_Atomic int exit_group_requested = 0;

/* Exit code set by the thread that calls exit_group */
_Atomic int exit_group_code = 0;

static pthread_mutex_t exit_group_lock = PTHREAD_MUTEX_INITIALIZER;

int proc_request_exit_group(int code) {
    pthread_mutex_lock(&exit_group_lock);
    if (!atomic_load(&exit_group_requested)) {
        atomic_store(&exit_group_code, code);
        atomic_store(&exit_group_requested, 1);
    }
    int preserved_code = atomic_load(&exit_group_code);
    pthread_mutex_unlock(&exit_group_lock);

    pthread_mutex_lock(&pid_lock);
    child_changed_locked();
    pthread_mutex_unlock(&pid_lock);
    wakeup_pipe_signal();
    thread_interrupt_all();
    return preserved_code;
}

/* Locate a guest-visible address in the region table. Rosetta aliases some
 * low GPAs at high VAs, so guest_region_find() alone is not sufficient for
 * fault diagnostics. */
static const guest_region_t *find_display_region(const guest_t *g,
                                                  uint64_t addr,
                                                  uint64_t *display_start) {
    for (int i = 0; i < g->nregions; i++) {
        const guest_region_t *region = &g->regions[i];
        uint64_t start = region->start;
        uint64_t size = region->end - region->start;

        if (region->display_va) {
            start = region->display_va;
        } else {
            for (int j = 0; j < g->naliases; j++) {
                const guest_va_alias_t *alias = &g->va_aliases[j];
                if (region->start >= alias->gpa_start &&
                    region->end <= alias->gpa_start + alias->size) {
                    start = alias->va_start +
                            (region->start - alias->gpa_start);
                    break;
                }
            }
        }

        if (addr >= start && addr < start + size) {
            if (display_start) *display_start = start;
            return region;
        }
    }
    return NULL;
}

static void log_fault_region(const char *prefix, const guest_t *g,
                             const char *label, uint64_t addr) {
    uint64_t start = 0;
    const guest_region_t *region = find_display_region(g, addr, &start);
    if (!region) {
        fprintf(stderr, "%s:   %s=0x%llx is not in a mapped region\n",
                prefix, label, (unsigned long long)addr);
        return;
    }
    fprintf(stderr, "%s:   %s=0x%llx maps to %s+0x%llx\n",
            prefix, label, (unsigned long long)addr,
            region->name[0] ? region->name : "<anonymous>",
            (unsigned long long)(addr - start + region->offset));
}

/* ---------- Rosetta memory dump for debugging ---------- */

/* Dump guest memory regions to files for post-mortem analysis.
 * Called when rosetta's JIT assertion fires (BRK → SIG_DFL SIGTRAP).
 * Writes:
 *   /tmp/hl-dump-regs.txt   — vCPU register state
 *   /tmp/hl-dump-regions.txt — guest region listing
 *   /tmp/hl-dump-XXXX-XXXX.bin — binary dumps of each region
 */
static void dump_rosetta_state(hv_vcpu_t vcpu, guest_t *g) {
    fprintf(stderr, "hl: === ROSETTA STATE DUMP ===\n");

    /* 1. Dump all vCPU registers */
    FILE *rf = fopen("/tmp/hl-dump-regs.txt", "w");
    if (rf) {
        for (int i = 0; i <= 30; i++) {
            uint64_t v;
            hv_vcpu_get_reg(vcpu, (hv_reg_t)(HV_REG_X0 + i), &v);
            fprintf(rf, "X%-2d = 0x%016llx\n", i, (unsigned long long)v);
        }
        uint64_t sp, pc, cpsr;
        hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &sp);
        hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr);
        uint64_t elr;
        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr);
        fprintf(rf, "SP  = 0x%016llx\n", (unsigned long long)sp);
        fprintf(rf, "PC  = 0x%016llx\n", (unsigned long long)pc);
        fprintf(rf, "ELR = 0x%016llx\n", (unsigned long long)elr);
        fprintf(rf, "CPSR= 0x%016llx\n", (unsigned long long)cpsr);
        fclose(rf);
        fprintf(stderr, "hl: dumped registers → /tmp/hl-dump-regs.txt\n");
    }

    /* 2. Dump region listing + binary data */
    FILE *lf = fopen("/tmp/hl-dump-regions.txt", "w");
    for (int i = 0; i < g->nregions; i++) {
        guest_region_t *r = &g->regions[i];
        uint64_t start = r->start;
        uint64_t end   = r->end;
        uint64_t size  = end - start;

        /* Resolve display VA for aliases */
        uint64_t disp_start = start;
        uint64_t disp_end   = end;
        if (r->display_va) {
            disp_start = r->display_va;
            disp_end   = r->display_va + size;
        } else {
            for (int j = 0; j < g->naliases; j++) {
                if (start >= g->va_aliases[j].gpa_start &&
                    end <= g->va_aliases[j].gpa_start + g->va_aliases[j].size) {
                    disp_start = g->va_aliases[j].va_start +
                                 (start - g->va_aliases[j].gpa_start);
                    disp_end = disp_start + size;
                    break;
                }
            }
        }

        char perms[5] = "----";
        if (r->prot & 1) perms[0] = 'r';
        if (r->prot & 2) perms[1] = 'w';
        if (r->prot & 4) perms[2] = 'x';
        perms[3] = (r->flags & 1) ? 's' : 'p';

        if (lf) {
            fprintf(lf, "%012llx-%012llx %s %s (gpa %012llx, %llu bytes)\n",
                    (unsigned long long)disp_start,
                    (unsigned long long)disp_end,
                    perms,
                    r->name[0] ? r->name : "<anon>",
                    (unsigned long long)start,
                    (unsigned long long)size);
        }

        /* Dump binary contents of interesting regions
         * (skip huge anonymous regions to avoid multi-GB dumps) */
        if (size > 0 && size <= (uint64_t)16 * 1024 * 1024 &&
            start < g->guest_size) {
            char path[256];
            snprintf(path, sizeof(path),
                     "/tmp/hl-dump-%012llx-%012llx.bin",
                     (unsigned long long)disp_start,
                     (unsigned long long)disp_end);
            FILE *bf = fopen(path, "wb");
            if (bf) {
                uint64_t safe_size = size;
                if (start + safe_size > g->guest_size)
                    safe_size = g->guest_size - start;
                fwrite((uint8_t *)g->host_base + start, 1, safe_size, bf);
                fclose(bf);
            }
        }
    }

    /* Also dump kbuf pages that were W^X toggled (rosetta JIT slab).
     * The kbuf sits at g->kbuf_gpa in the primary buffer. Dump the
     * first 16MB of it (covers rosetta's active JIT pages). */
    if (g->kbuf_base) {
        char path[256];
        uint64_t dump_size = (uint64_t)16 * 1024 * 1024;
        snprintf(path, sizeof(path), "/tmp/hl-dump-kbuf-16MB.bin");
        FILE *bf = fopen(path, "wb");
        if (bf) {
            fwrite(g->kbuf_base, 1, dump_size, bf);
            fclose(bf);
            if (lf) fprintf(lf, "kbuf: %012llx (host %p, 16MB dumped)\n",
                            (unsigned long long)g->kbuf_gpa, g->kbuf_base);
        }
    }

    if (lf) {
        fclose(lf);
        fprintf(stderr, "hl: dumped regions → /tmp/hl-dump-regions.txt\n");
    }

    fprintf(stderr, "hl: === END DUMP ===\n");
}

/* ---------- Public API ---------- */

int proc_init(void) {
    guest_pid = 1;
    parent_pid = 0;
    if (!registry) {
        char name[] = "/tmp/hl-proc-XXXXXX";
        int fd = mkstemp(name);
        if (fd < 0) return -1;
        if (unlink(name) < 0 || ftruncate(fd, sizeof(*registry)) < 0 ||
            proc_registry_attach(fd) < 0) {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        memset(registry, 0, sizeof(*registry));
        atomic_init(&registry->next_pid, 2);
        if (proc_registry_add(guest_pid, getpid(), NULL) < 0) return -1;
    }
    memset(proc_table, 0, sizeof(proc_table));
    thread_init();
    futex_init();
    if (child_notify_init() < 0) {
        perror("hl: child notification initialization");
        return -1;
    }
    return 0;
}

int64_t proc_get_pid(void) {
    return guest_pid;
}

int64_t proc_get_ppid(void) {
    return parent_pid;
}

void proc_set_shim(const unsigned char *blob, unsigned int len) {
    shim_blob_ptr = blob;
    shim_blob_size = len;
}

const unsigned char *proc_get_shim_blob(void) {
    return shim_blob_ptr;
}

unsigned int proc_get_shim_size(void) {
    return shim_blob_size;
}

void proc_set_elf_path(const char *path) {
    if (path) {
        /* Resolve to absolute path if relative */
        if (path[0] == '/') {
            strncpy(elf_path, path, sizeof(elf_path) - 1);
        } else {
            char cwd[LINUX_PATH_MAX];
            if (getcwd(cwd, sizeof(cwd))) {
                snprintf(elf_path, sizeof(elf_path), "%s/%s", cwd, path);
            } else {
                strncpy(elf_path, path, sizeof(elf_path) - 1);
            }
        }
        elf_path[sizeof(elf_path) - 1] = '\0';
    } else {
        elf_path[0] = '\0';
    }
    if (registry) {
        if (registry_lock() < 0) {
            perror("hl: process registry lock");
            exit(1);
        }
        int found = 0;
        for (int i = 0; i < PROC_REGISTRY_SIZE; i++) {
            proc_registry_entry_t *entry = &registry->entries[i];
            if (entry->guest_pid == guest_pid && entry->host_pid == getpid()) {
                snprintf(entry->exe, sizeof(entry->exe), "%s", elf_path);
                found = 1;
                break;
            }
        }
        if (registry_unlock() < 0 || !found) {
            fprintf(stderr, "hl: failed to update process executable registry\n");
            exit(1);
        }
    }
}

const char *proc_get_elf_path(void) {
    return elf_path[0] ? elf_path : NULL;
}

void proc_set_hl_path(const char *path) {
    if (path) {
        strncpy(hl_path, path, sizeof(hl_path) - 1);
        hl_path[sizeof(hl_path) - 1] = '\0';
    }
}

const char *proc_get_hl_path(void) {
    return hl_path[0] ? hl_path : NULL;
}

void proc_set_cmdline(int argc, const char **argv) {
    size_t off = 0;
    for (int i = 0; i < argc && off < sizeof(cmdline_buf) - 1; i++) {
        size_t len = strlen(argv[i]);
        if (off + len + 1 > sizeof(cmdline_buf)) break;
        memcpy(cmdline_buf + off, argv[i], len);
        off += len;
        cmdline_buf[off++] = '\0'; /* NUL separator between args */
    }
    cmdline_len = off;
}

void proc_set_cmdline_raw(const char *buf, size_t len) {
    if (len > sizeof(cmdline_buf)) len = sizeof(cmdline_buf);
    memcpy(cmdline_buf, buf, len);
    cmdline_len = len;
}

const char *proc_get_cmdline(size_t *len_out) {
    if (cmdline_len == 0) return NULL;
    if (len_out) *len_out = cmdline_len;
    return cmdline_buf;
}

void proc_set_sysroot(const char *path) {
    if (path && path[0]) {
        strncpy(sysroot_path, path, sizeof(sysroot_path) - 1);
        sysroot_path[sizeof(sysroot_path) - 1] = '\0';
        /* Strip trailing slash for consistent path joining */
        size_t len = strlen(sysroot_path);
        while (len > 1 && sysroot_path[len - 1] == '/')
            sysroot_path[--len] = '\0';
    } else {
        sysroot_path[0] = '\0';
    }
}

const char *proc_get_sysroot(void) {
    return sysroot_path[0] ? sysroot_path : NULL;
}

void proc_set_identity(int64_t pid, int64_t ppid) {
    guest_pid = pid;
    parent_pid = ppid;
}

int64_t proc_alloc_pid(void) {
    uint32_t pid = atomic_load(&registry->next_pid);
    do {
        if (pid > INT_MAX) return -1;
    } while (!atomic_compare_exchange_weak(&registry->next_pid, &pid, pid + 1));
    return (int64_t)pid;
}

/* Try to reap exited children from the process table. Calls waitpid
 * with WNOHANG on each active entry; entries whose host process has
 * exited are freed. Returns the number of slots reclaimed. */
static int proc_reap_finished(void) {
    int reaped = 0;
    for (int i = 0; i < PROC_TABLE_SIZE; i++) {
        if (!proc_table[i].active) continue;
        if (proc_table[i].exited) {
            /* Already marked exited but never waited — free the slot */
            child_retire_locked(&proc_table[i]);
            reaped++;
            continue;
        }
        int status;
        pid_t ret = waitpid(proc_table[i].host_pid, &status, WNOHANG);
        if (ret > 0) {
            /* Child exited — free the slot */
            child_retire_locked(&proc_table[i]);
            reaped++;
        }
    }
    return reaped;
}

int proc_register_child(pid_t host_pid, int64_t guest_pid_val) {
    siginfo_t info = {0};
    pthread_mutex_lock(&pid_lock);
    for (int i = 0; i < PROC_TABLE_SIZE; i++) {
        if (!proc_table[i].active) {
            proc_table[i].active = 1;
            proc_table[i].host_pid = host_pid;
            proc_table[i].guest_pid = guest_pid_val;
            proc_table[i].exited = 0;
            proc_table[i].exit_status = 0;
            proc_table[i].exit_notified = 0;
            int notify = child_watch_locked(i, &info);
            pthread_mutex_unlock(&pid_lock);
            if (notify)
                signal_queue_child(guest_pid_val, info.si_code, info.si_status);
            return 0;
        }
    }

    /* Table full — try reaping exited children, then retry */
    if (proc_reap_finished() > 0) {
        for (int i = 0; i < PROC_TABLE_SIZE; i++) {
            if (!proc_table[i].active) {
                proc_table[i].active = 1;
                proc_table[i].host_pid = host_pid;
                proc_table[i].guest_pid = guest_pid_val;
                proc_table[i].exited = 0;
                proc_table[i].exit_status = 0;
                proc_table[i].exit_notified = 0;
                int notify = child_watch_locked(i, &info);
                pthread_mutex_unlock(&pid_lock);
                if (notify)
                    signal_queue_child(guest_pid_val, info.si_code, info.si_status);
                return 0;
            }
        }
    }
    pthread_mutex_unlock(&pid_lock);

    fprintf(stderr, "hl: process table full (%d slots), child PID %lld dropped\n",
            PROC_TABLE_SIZE, (long long)guest_pid_val);
    return -1;
}

void proc_mark_child_exited(pid_t host_pid, int status) {
    pthread_mutex_lock(&pid_lock);
    for (int i = 0; i < PROC_TABLE_SIZE; i++) {
        if (proc_table[i].active && proc_table[i].host_pid == host_pid) {
            proc_table[i].exited = 1;
            proc_table[i].exit_status = status;
            child_changed_locked();
            pthread_mutex_unlock(&pid_lock);
            return;
        }
    }
    pthread_mutex_unlock(&pid_lock);
}

/* ---------- sys_ptrace ---------- */

int64_t sys_ptrace(guest_t *g, uint64_t request, int64_t pid,
                   uint64_t addr, uint64_t data) {
    switch (request) {

    case LINUX_PTRACE_SEIZE: {
        /* Attach to target thread without stopping it. The tracee
         * can later be stopped via PTRACE_INTERRUPT or BRK-induced
         * ptrace-stop. Unlike PTRACE_ATTACH, SEIZE does not send
         * SIGSTOP — Rosetta relies on this. */
        thread_entry_t *target = thread_find(pid);
        if (!target)
            return -LINUX_ESRCH;
        if (target->ptraced)
            return -LINUX_EPERM;

        target->ptraced    = 1;
        target->tracer_tid = current_thread->guest_tid;
        return 0;
    }

    case LINUX_PTRACE_CONT: {
        /* Resume a stopped tracee, optionally injecting a signal.
         * data = signal to inject (0 = none). */
        thread_entry_t *target = thread_find(pid);
        if (!target || !target->ptraced)
            return -LINUX_ESRCH;
        if (!target->ptrace_stopped)
            return -LINUX_ESRCH;

        thread_ptrace_cont(target, (int)data);
        return 0;
    }

    case LINUX_PTRACE_INTERRUPT: {
        /* Force a running tracee into ptrace-stop. Uses hv_vcpus_exit
         * to break the tracee out of hv_vcpu_run; the tracee will then
         * enter ptrace-stop in its HV_EXIT_REASON_CANCELED handler. */
        thread_entry_t *target = thread_find(pid);
        if (!target || !target->ptraced)
            return -LINUX_ESRCH;
        if (target->ptrace_stopped)
            return 0;  /* Already stopped */

        return thread_interrupt_tid(pid) ? 0 : -LINUX_ESRCH;
    }

    case LINUX_PTRACE_GETREGSET: {
        /* Read tracee registers via iovec. addr = NT_PRSTATUS (1),
         * data = guest pointer to linux iovec_t {base, len}. */
        if (addr != LINUX_NT_PRSTATUS)
            return -LINUX_EINVAL;

        thread_entry_t *target = thread_find(pid);
        if (!target || !target->ptraced || !target->ptrace_stopped)
            return -LINUX_ESRCH;

        /* Read guest iovec */
        linux_iovec_t iov;
        if (guest_read(g, data, &iov, sizeof(iov)) < 0)
            return -LINUX_EFAULT;

        /* Copy register data (truncate if iovec is smaller) */
        size_t copy_len = sizeof(linux_user_pt_regs_t);
        if (iov.iov_len < copy_len)
            copy_len = iov.iov_len;

        if (guest_write(g, iov.iov_base, &target->ptrace_regs, copy_len) < 0)
            return -LINUX_EFAULT;

        /* Write back actual bytes transferred */
        iov.iov_len = copy_len;
        if (guest_write(g, data, &iov, sizeof(iov)) < 0)
            return -LINUX_EFAULT;

        return 0;
    }

    case LINUX_PTRACE_SETREGSET: {
        /* Write tracee registers via iovec. addr = NT_PRSTATUS (1),
         * data = guest pointer to linux iovec_t {base, len}. */
        if (addr != LINUX_NT_PRSTATUS)
            return -LINUX_EINVAL;

        thread_entry_t *target = thread_find(pid);
        if (!target || !target->ptraced || !target->ptrace_stopped)
            return -LINUX_ESRCH;

        /* Read guest iovec */
        linux_iovec_t iov;
        if (guest_read(g, data, &iov, sizeof(iov)) < 0)
            return -LINUX_EFAULT;

        /* Copy register data from guest */
        size_t copy_len = sizeof(linux_user_pt_regs_t);
        if (iov.iov_len < copy_len)
            copy_len = iov.iov_len;

        if (guest_read(g, iov.iov_base, &target->ptrace_regs, copy_len) < 0)
            return -LINUX_EFAULT;

        target->ptrace_regs_dirty = 1;

        /* Write back actual bytes transferred */
        iov.iov_len = copy_len;
        if (guest_write(g, data, &iov, sizeof(iov)) < 0)
            return -LINUX_EFAULT;

        return 0;
    }

    default:
        return -LINUX_EINVAL;
    }
}

/* Write a macOS struct rusage to guest memory as linux_rusage_t.
 * Field layout matches on LP64, but ru_maxrss must be converted
 * from macOS bytes to Linux kilobytes. */
static int write_rusage_to_guest(guest_t *g, uint64_t gva,
                                  const struct rusage *ru) {
    linux_rusage_t lru = {
        .ru_utime   = { ru->ru_utime.tv_sec,  ru->ru_utime.tv_usec },
        .ru_stime   = { ru->ru_stime.tv_sec,  ru->ru_stime.tv_usec },
        .ru_maxrss  = ru->ru_maxrss / 1024, /* macOS: bytes → Linux: KB */
        .ru_ixrss   = ru->ru_ixrss,
        .ru_idrss   = ru->ru_idrss,
        .ru_isrss   = ru->ru_isrss,
        .ru_minflt  = ru->ru_minflt,
        .ru_majflt  = ru->ru_majflt,
        .ru_nswap   = ru->ru_nswap,
        .ru_inblock = ru->ru_inblock,
        .ru_oublock = ru->ru_oublock,
        .ru_msgsnd  = ru->ru_msgsnd,
        .ru_msgrcv  = ru->ru_msgrcv,
        .ru_nsignals = ru->ru_nsignals,
        .ru_nvcsw   = ru->ru_nvcsw,
        .ru_nivcsw  = ru->ru_nivcsw,
    };
    return guest_write(g, gva, &lru, sizeof(lru));
}

/* ---------- sys_wait4 ---------- */

int64_t sys_wait4(guest_t *g, int pid, uint64_t status_gva,
                  int options, uint64_t rusage_gva) {
    int64_t wait_group = pid == 0 ? proc_getpgid(0) :
                         pid < -1 ? -(int64_t)pid : 0;
    if (wait_group < 0) return wait_group;

    /* First check for ptraced or vm-clone children in the thread table.
     * Rosetta's two-process JIT uses clone(CLONE_VM) + ptrace, and the
     * child runs as an in-process thread, not a separate host process.
     * thread_ptrace_wait handles both ptrace-stopped and vm-exited states. */
    if (current_thread) {
        int ptrace_status = 0;
        int64_t ptrace_tid = thread_ptrace_wait(
            current_thread->guest_tid, pid, wait_group, &ptrace_status, options);
        if (ptrace_tid > 0) {
            if (status_gva) {
                int32_t ls = ptrace_status;
                if (guest_write(g, status_gva, &ls, sizeof(ls)) < 0)
                    return -LINUX_EFAULT;
            }
            return ptrace_tid;
        }
        /* ptrace_tid == 0: no matching children or WNOHANG — fall through
         * to the process table for regular fork children. */
    }

    /* Translate Linux wait options */
    int mac_options = 0;
    if (options & 1) mac_options |= WNOHANG;     /* WNOHANG = 1 on both */
    if (options & 2) mac_options |= WUNTRACED;   /* WUNTRACED = 2 on both */
    if (options & 8) mac_options |= WCONTINUED;  /* WCONTINUED: Linux=8, macOS=0x10 */

    pthread_mutex_lock(&pid_lock);

    if (pid == 0 || pid < -1)
        pid = -1;

    if (pid == -1) {
        /* Scan once, then wait for a child-state change. */
        for (;;) {
            if (atomic_load(&exit_group_requested)) {
                pthread_mutex_unlock(&pid_lock);
                return -LINUX_EINTR;
            }
            uint64_t generation = pid_generation;
            int found_any_child = 0;
            for (int i = 0; i < PROC_TABLE_SIZE; i++) {
                if (!proc_table[i].active)
                    continue;
                if (wait_group) {
                    proc_entry_t *entry = &proc_table[i];
                    int64_t match = group_wait_lock(entry->guest_pid, wait_group);
                    if (match < 0) {
                        pthread_mutex_unlock(&pid_lock);
                        return match;
                    }
                    if (!match) continue;
                    found_any_child = 1;
                    int status = entry->exit_status;
                    struct rusage ru = {0};
                    pid_t ret = entry->exited ? entry->host_pid :
                        wait4(entry->host_pid, &status, mac_options | WNOHANG,
                              rusage_gva ? &ru : NULL);
                    if (registry_unlock() < 0) {
                        int64_t error = linux_errno();
                        if (ret > 0 && (WIFEXITED(status) || WIFSIGNALED(status))) {
                            entry->exited = 1;
                            entry->exit_status = status;
                        }
                        pthread_mutex_unlock(&pid_lock);
                        return error;
                    }
                    if (ret <= 0) continue;
                    int64_t gpid = entry->guest_pid;
                    int notify = 0;
                    if (WIFEXITED(status) || WIFSIGNALED(status)) {
                        notify = !entry->exit_notified;
                        child_retire_locked(entry);
                    }
                    pthread_mutex_unlock(&pid_lock);
                    if (notify) child_signal_reaped(gpid, status);
                    int32_t linux_status = status;
                    if (status_gva &&
                        guest_write(g, status_gva, &linux_status, 4) < 0)
                        return -LINUX_EFAULT;
                    if (rusage_gva && write_rusage_to_guest(g, rusage_gva, &ru) < 0)
                        return -LINUX_EFAULT;
                    return gpid;
                }
                found_any_child = 1;
                if (proc_table[i].exited) {
                    /* Already reaped (from CLONE_VFORK wait) */
                    int64_t gpid = proc_table[i].guest_pid;
                    int32_t linux_status = proc_table[i].exit_status;
                    child_retire_locked(&proc_table[i]);
                    pthread_mutex_unlock(&pid_lock);
                    if (status_gva &&
                        guest_write(g, status_gva, &linux_status, 4) < 0)
                        return -LINUX_EFAULT;
                    /* Pre-exited entries have no rusage; zero-fill. */
                    if (rusage_gva)
                        write_rusage_to_guest(g, rusage_gva,
                                              &(struct rusage){0});
                    return gpid;
                }

                pid_t host_pid = proc_table[i].host_pid;
                int64_t gpid = proc_table[i].guest_pid;
                int slot = i;
                pthread_mutex_unlock(&pid_lock);

                int status;
                struct rusage ru;
                pid_t ret = wait4(host_pid, &status, mac_options | WNOHANG,
                                  rusage_gva ? &ru : NULL);
                if (ret > 0) {
                    if (status_gva) {
                        int32_t linux_status = status;
                        if (guest_write(g, status_gva, &linux_status, 4) < 0) {
                            /* Child already reaped — match Linux: return EFAULT */
                            pthread_mutex_lock(&pid_lock);
                            if (proc_table[slot].active &&
                                proc_table[slot].host_pid == host_pid &&
                                (WIFEXITED(status) || WIFSIGNALED(status)))
                                child_retire_locked(&proc_table[slot]);
                            pthread_mutex_unlock(&pid_lock);
                            return -LINUX_EFAULT;
                        }
                    }
                    if (rusage_gva &&
                        write_rusage_to_guest(g, rusage_gva, &ru) < 0) {
                        pthread_mutex_lock(&pid_lock);
                        if (proc_table[slot].active &&
                            proc_table[slot].host_pid == host_pid &&
                            (WIFEXITED(status) || WIFSIGNALED(status)))
                            child_retire_locked(&proc_table[slot]);
                        pthread_mutex_unlock(&pid_lock);
                        return -LINUX_EFAULT;
                    }
                    pthread_mutex_lock(&pid_lock);
                    int notify = 0;
                    if (proc_table[slot].active &&
                        proc_table[slot].host_pid == host_pid &&
                        (WIFEXITED(status) || WIFSIGNALED(status))) {
                        notify = !proc_table[slot].exit_notified;
                        child_retire_locked(&proc_table[slot]);
                    }
                    pthread_mutex_unlock(&pid_lock);
                    if (notify)
                        child_signal_reaped(gpid, status);
                    return gpid;
                }
                /* ret == 0 (not exited) or ret < 0 (error): try next */
                pthread_mutex_lock(&pid_lock);
            }

            if (!found_any_child) {
                pthread_mutex_unlock(&pid_lock);
                return -LINUX_ECHILD;
            }
            if (mac_options & WNOHANG) {
                pthread_mutex_unlock(&pid_lock);
                return 0;
            }

            if (generation == pid_generation)
                child_wait_locked(mac_options);
        }
    }

    /* Wait for specific guest PID */
    for (int i = 0; i < PROC_TABLE_SIZE; i++) {
        if (proc_table[i].active && proc_table[i].guest_pid == pid) {
            if (proc_table[i].exited) {
                int64_t gpid = proc_table[i].guest_pid;
                int32_t linux_status = proc_table[i].exit_status;
                child_retire_locked(&proc_table[i]);
                pthread_mutex_unlock(&pid_lock);
                if (status_gva &&
                    guest_write(g, status_gva, &linux_status, 4) < 0)
                    return -LINUX_EFAULT;
                /* Pre-exited entries have no rusage; zero-fill. */
                if (rusage_gva)
                    write_rusage_to_guest(g, rusage_gva,
                                          &(struct rusage){0});
                return gpid;
            }

            pid_t host_pid = proc_table[i].host_pid;
            int64_t gpid = proc_table[i].guest_pid;
            int slot = i;
            pthread_mutex_unlock(&pid_lock);

            int status;
            struct rusage ru;
            pid_t ret = wait4(host_pid, &status, mac_options,
                              rusage_gva ? &ru : NULL);
            if (ret > 0) {
                if (status_gva) {
                    int32_t linux_status = status;
                    if (guest_write(g, status_gva, &linux_status, 4) < 0) {
                        pthread_mutex_lock(&pid_lock);
                        if (proc_table[slot].active &&
                            proc_table[slot].host_pid == host_pid &&
                            (WIFEXITED(status) || WIFSIGNALED(status)))
                            child_retire_locked(&proc_table[slot]);
                        pthread_mutex_unlock(&pid_lock);
                        return -LINUX_EFAULT;
                    }
                }
                if (rusage_gva &&
                    write_rusage_to_guest(g, rusage_gva, &ru) < 0) {
                    pthread_mutex_lock(&pid_lock);
                    if (proc_table[slot].active &&
                        proc_table[slot].host_pid == host_pid &&
                        (WIFEXITED(status) || WIFSIGNALED(status)))
                        child_retire_locked(&proc_table[slot]);
                    pthread_mutex_unlock(&pid_lock);
                    return -LINUX_EFAULT;
                }
                pthread_mutex_lock(&pid_lock);
                /* Re-validate slot: another thread may have reaped it */
                int notify = 0;
                if (proc_table[slot].active &&
                    proc_table[slot].host_pid == host_pid &&
                    (WIFEXITED(status) || WIFSIGNALED(status))) {
                    notify = !proc_table[slot].exit_notified;
                    child_retire_locked(&proc_table[slot]);
                }
                pthread_mutex_unlock(&pid_lock);
                if (notify)
                    child_signal_reaped(gpid, status);
                return gpid;
            } else if (ret == 0) {
                return 0; /* WNOHANG */
            }
            return linux_errno();
        }
    }
    pthread_mutex_unlock(&pid_lock);

    return -LINUX_ECHILD;
}

/* ---------- sys_waitid ---------- */

/* Linux siginfo_t field offsets on aarch64 (LP64) */
#define SIGINFO_SIZE         128
#define SIGINFO_OFF_SIGNO      0   /* int32_t si_signo */
#define SIGINFO_OFF_ERRNO      4   /* int32_t si_errno */
#define SIGINFO_OFF_CODE       8   /* int32_t si_code */
#define SIGINFO_OFF_PID       16   /* pid_t (int32_t) */
#define SIGINFO_OFF_UID       20   /* uid_t (uint32_t) */
#define SIGINFO_OFF_STATUS    24   /* int32_t si_status */

/* si_code values for SIGCHLD */
#define CLD_EXITED   1
#define CLD_KILLED   2
#define CLD_DUMPED   3

/* waitid idtype values */
#define P_ALL  0
#define P_PID  1
#define P_PGID 2

int64_t sys_waitid(guest_t *g, int idtype, int64_t id,
                   uint64_t infop_gva, int options) {
    int64_t wait_group = 0;
    if (idtype == P_PGID) {
        if (id < 0 || id > INT_MAX) return -LINUX_EINVAL;
        wait_group = id ? id : proc_getpgid(0);
        if (wait_group < 0) return wait_group;
    }
    /* Translate options: Linux WEXITED=4, WNOHANG=1, WSTOPPED=2,
     * WCONTINUED=8, WNOWAIT=0x01000000 */
#define LINUX_WNOWAIT 0x01000000
    int mac_options = 0;
    if (options & 1) mac_options |= WNOHANG;
    if (options & 2) mac_options |= WUNTRACED;
    if (options & 8) mac_options |= WCONTINUED;
    /* WEXITED (4) is implied by waitpid */

    /* Convert idtype+id to a waitpid-compatible pid argument */
    pid_t wait_pid;
    switch (idtype) {
    case P_ALL:  wait_pid = -1; break;
    case P_PID:  wait_pid = (pid_t)id; break;
    case P_PGID: wait_pid = -(pid_t)id; break;
    default:     return -LINUX_EINVAL;
    }

    /* P_ALL scans with WNOHANG before waiting for a child-state change. */
    pthread_mutex_lock(&pid_lock);
    for (;;) {
        if (atomic_load(&exit_group_requested)) {
            pthread_mutex_unlock(&pid_lock);
            return -LINUX_EINTR;
        }
        uint64_t generation = pid_generation;
        int found_any = 0;

        for (int i = 0; i < PROC_TABLE_SIZE; i++) {
            if (!proc_table[i].active) continue;

            if (idtype == P_PID && proc_table[i].guest_pid != wait_pid)
                continue;
            int group_locked = 0;
            if (idtype == P_PGID) {
                int64_t match = group_wait_lock(proc_table[i].guest_pid, wait_group);
                if (match < 0) {
                    pthread_mutex_unlock(&pid_lock);
                    return match;
                }
                if (!match) continue;
                group_locked = 1;
            }

            found_any = 1;
            int status;
            pid_t ret;
            int32_t gpid32 = (int32_t)proc_table[i].guest_pid;

            if (proc_table[i].exited) {
                /* Already reaped (from CLONE_VFORK wait) */
                status = proc_table[i].exit_status;
                ret = proc_table[i].host_pid;
            } else {
                pid_t host_pid = proc_table[i].host_pid;
                if (!group_locked) pthread_mutex_unlock(&pid_lock);
                ret = waitpid(host_pid, &status, WNOHANG);
                if (!group_locked)
                    pthread_mutex_lock(&pid_lock);
            }
            if (group_locked) {
                if (ret > 0) {
                    proc_table[i].exited = 1;
                    proc_table[i].exit_status = status;
                }
                if (registry_unlock() < 0) {
                    int64_t error = linux_errno();
                    pthread_mutex_unlock(&pid_lock);
                    return error;
                }
            }
            if (ret <= 0) continue;

            /* Fill siginfo_t in guest memory */
            if (infop_gva) {
                uint8_t si[SIGINFO_SIZE];
                memset(si, 0, sizeof(si));

                int32_t signo = LINUX_SIGCHLD;
                int32_t si_code;
                int32_t si_status;

                if (WIFEXITED(status)) {
                    si_code = CLD_EXITED;
                    si_status = WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
                    si_status = WTERMSIG(status);
                } else {
                    si_code = CLD_EXITED;
                    si_status = 0;
                }

                memcpy(si + SIGINFO_OFF_SIGNO, &signo, 4);
                memcpy(si + SIGINFO_OFF_CODE, &si_code, 4);
                memcpy(si + SIGINFO_OFF_PID, &gpid32, 4);
                uint32_t uid = 0;
                memcpy(si + SIGINFO_OFF_UID, &uid, 4);
                memcpy(si + SIGINFO_OFF_STATUS, &si_status, 4);

                if (guest_write(g, infop_gva, si, SIGINFO_SIZE) < 0) {
                    pthread_mutex_unlock(&pid_lock);
                    return -LINUX_EFAULT;
                }
            }

            int notify = 0;
            if (proc_table[i].active && proc_table[i].host_pid == ret) {
                notify = !proc_table[i].exit_notified;
                proc_table[i].exit_notified = 1;
                if (options & LINUX_WNOWAIT) {
                    proc_table[i].exited = 1;
                    proc_table[i].exit_status = status;
                    child_changed_locked();
                } else {
                    child_retire_locked(&proc_table[i]);
                }
            }

            pthread_mutex_unlock(&pid_lock);
            if (notify)
                child_signal_reaped(gpid32, status);
            return 0; /* waitid returns 0 on success */
        }

        if (!found_any) {
            pthread_mutex_unlock(&pid_lock);
            return -LINUX_ECHILD;
        }

        if (mac_options & WNOHANG) {
            pthread_mutex_unlock(&pid_lock);
            /* Per POSIX/Linux: zero siginfo when WNOHANG returns with
             * no waitable children, so callers can distinguish via si_pid. */
            if (infop_gva) {
                uint8_t zeros[SIGINFO_SIZE] = {0};
                guest_write(g, infop_gva, zeros, SIGINFO_SIZE);
            }
            return 0;
        }

        if (generation == pid_generation)
            child_wait_locked(mac_options);
    }
}

/* ---------- vCPU run loop ---------- */

/* Global vCPU handle for the SIGALRM handler (unavoidable global state —
 * signal handlers cannot receive context parameters). */
static hv_vcpu_t g_timeout_vcpu;
static volatile sig_atomic_t g_timed_out;

static void alarm_handler(int sig) {
    (void)sig;
    g_timed_out = 1;
    hv_vcpus_exit(&g_timeout_vcpu, 1);
}

/* Unified vCPU execution loop for both main and worker threads.
 *
 * When timeout_sec > 0 (main thread): uses alarm() for per-iteration
 * safety timeout, logs with "hl:" prefix.
 *
 * When timeout_sec == 0 (worker thread): skips alarm() setup (SIGALRM
 * is process-wide and would conflict). Workers are terminated by
 * exit_group setting exit_group_requested and calling hv_vcpus_exit()
 * to cancel pending hv_vcpu_run calls. Logs with "hl: worker" prefix.
 *
 * Both modes check exit_group_requested so the main thread also reacts
 * to exit_group called by a worker. */
int vcpu_run_loop(hv_vcpu_t vcpu, hv_vcpu_exit_t *vexit,
                  guest_t *g, int verbose, int timeout_sec, int is_main) {
    int exit_code = 0;
    int running = 1;
    int iter = 0;
    /* The watchdog is now OPT-IN and covers the main vCPU only: it fires when
     * the guest runs `timeout_sec` seconds without a VM exit (a coarse hang
     * detector). It is OFF by default (timeout_sec == 0) because it killed
     * every compute-bound or vDSO-time-polling guest — the alarm is armed
     * per hv_vcpu_run() iteration, and such loops make no exits. `is_main`
     * (the initial/forked-process vCPU, not a clone-thread worker) is a
     * separate flag so role and watchdog-enablement no longer conflate. */
    const int watchdog = is_main && timeout_sec > 0;
    const char *prefix = is_main ? "hl" : "hl: worker";

    /* Main thread: set up alarm-based per-iteration timeout.
     * Guest ITIMER_REAL is emulated internally by signal_check_timer()
     * rather than using host setitimer, because macOS shares alarm()
     * and setitimer(ITIMER_REAL) as the same underlying timer. */
    if (watchdog) {
        g_timeout_vcpu = vcpu;
        g_timed_out = 0;
        signal(SIGALRM, alarm_handler);
    }

    while (running) {
        /* Check if another thread called exit_group */
        if (atomic_load(&exit_group_requested)) {
            exit_code = atomic_load(&exit_group_code);
            break;
        }

        if (verbose) {
            uint64_t pc;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
            fprintf(stderr, "%s: [%d] vcpu_run PC=0x%llx\n",
                    prefix, iter, (unsigned long long)pc);
        }
        iter++;

        /* Main: arm per-iteration safety timeout (opt-in watchdog) */
        if (watchdog)
            alarm((unsigned)timeout_sec);

        HV_CHECK_CTX(hv_vcpu_run(vcpu), vcpu, g);

        /* Main: disarm timeout */
        if (watchdog)
            alarm(0);

        /* Re-check exit_group after waking from hv_vcpu_run */
        if (atomic_load(&exit_group_requested)) {
            exit_code = atomic_load(&exit_group_code);
            break;
        }

        /* Main: check for alarm timeout */
        if (watchdog && g_timed_out) {
            fprintf(stderr, "%s: vCPU execution timed out after %ds\n",
                    prefix, timeout_sec);

            uint64_t pc, cpsr;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
            hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr);
            fprintf(stderr, "%s: timeout state: PC=0x%llx CPSR=0x%llx\n",
                    prefix,
                    (unsigned long long)pc, (unsigned long long)cpsr);

            uint64_t esr, far_reg, elr, sctlr_val;
            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr);
            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &far_reg);
            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr);
            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, &sctlr_val);
            fprintf(stderr, "%s: ESR_EL1=0x%llx FAR_EL1=0x%llx "
                    "ELR_EL1=0x%llx SCTLR_EL1=0x%llx\n",
                    prefix,
                    (unsigned long long)esr,
                    (unsigned long long)far_reg,
                    (unsigned long long)elr,
                    (unsigned long long)sctlr_val);

            crash_report(vcpu, g, CRASH_TIMEOUT, NULL);
            exit_code = 124;
            break;
        }

        if (vexit->reason == HV_EXIT_REASON_EXCEPTION) {
            uint32_t ec = (vexit->exception.syndrome >> 26) & 0x3F;

            if (ec == 0x16) {
                /* HVC exit */
                uint16_t imm = vexit->exception.syndrome & 0xFFFF;

                if (verbose)
                    fprintf(stderr, "%s: HVC #%u\n", prefix, imm);

                switch (imm) {
                case 5: {
                    /* HVC #5: Linux syscall forwarding */

                    /* Track rosetta TLS JIT gate flag. Bit 0 of
                     * [X18+0x1b8] must be set for the SIGTRAP handler
                     * to perform JIT retranslation. Log when it changes. */
                    if (verbose && g->is_rosetta) {
                        static _Thread_local uint32_t prev_jit_gate = 0xDEADBEEF;
                        static _Thread_local uint64_t prev_x18 = 0;
                        uint64_t x18_val;
                        hv_vcpu_get_reg(vcpu, HV_REG_X18, &x18_val);
                        if (x18_val != prev_x18) {
                            fprintf(stderr, "%s: X18 changed: 0x%llx → 0x%llx "
                                    "(iter %d)\n", prefix,
                                    (unsigned long long)prev_x18,
                                    (unsigned long long)x18_val, iter);
                            prev_x18 = x18_val;
                            prev_jit_gate = 0xDEADBEEF; /* force re-check */
                        }
                        if (x18_val) {
                            uint32_t jit_gate;
                            if (guest_read(g, x18_val + 0x1b8, &jit_gate, 4) == 0 &&
                                jit_gate != prev_jit_gate) {
                                fprintf(stderr, "%s: JIT gate [0x%llx+0x1b8] "
                                        "changed: 0x%x → 0x%x (iter %d)\n",
                                        prefix, (unsigned long long)x18_val,
                                        prev_jit_gate, jit_gate, iter);
                                prev_jit_gate = jit_gate;
                            }
                        }
                    }

                    int ret = syscall_dispatch(vcpu, g, &exit_code, verbose);
                    if (ret == 1)
                        running = 0;
                    /* ret == SYSCALL_EXEC_HAPPENED: exec replaced the process,
                     * X0 already set by sys_execve, just continue loop */

                    /* Check guest ITIMER_REAL expiry (queues SIGALRM if due) */
                    signal_check_timer();

                    /* Diagnostic: log signal state after exec/sigreturn
                     * to help debug signal delivery issues. */
                    if (ret == SYSCALL_EXEC_HAPPENED && verbose) {
                        const signal_state_t *ss = signal_get_state();
                        uint64_t tblocked = current_thread ?
                            current_thread->blocked : 0xDEAD;
                        fprintf(stderr, "%s: post-sigreturn state: "
                                "pending=0x%llx global_blocked=0x%llx "
                                "thread_blocked=0x%llx "
                                "signal_pending=%d\n", prefix,
                                (unsigned long long)ss->pending,
                                (unsigned long long)ss->blocked,
                                (unsigned long long)tblocked,
                                signal_pending());
                    }

                    /* Deliver pending signals after each syscall */
                    if (running && signal_pending()) {
                        int sig_ret = signal_deliver(vcpu, g, &exit_code);
                        if (sig_ret < 0)
                            running = 0; /* Default TERM/CORE disposition */
                    }

                    /* After exec, verify critical registers before resuming
                     * vCPU. This closes any gap where signal delivery or
                     * other code between sys_execve's sync flush and
                     * hv_vcpu_run could have modified ELR_EL1. */
                    if (running && ret == SYSCALL_EXEC_HAPPENED) {
                        uint64_t verify_elr;
                        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1,
                                            &verify_elr);
                        if (verify_elr == 0) {
                            fprintf(stderr, "%s: FATAL: ELR_EL1=0 after "
                                    "exec, register sync failed\n", prefix);
                            crash_report(vcpu, g, CRASH_ELR_ZERO,
                                         "ELR_EL1=0 after exec");
                            exit_code = 128;
                            running = 0;
                        }
                    }
                    break;
                }

                case 0: {
                    /* HVC #0: Normal exit */
                    uint64_t x0;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0);
                    if (verbose)
                        fprintf(stderr, "%s: guest exit HVC #0 code=%llu\n",
                                prefix, (unsigned long long)x0);
                    exit_code = (int)x0;
                    running = 0;
                    break;
                }

                case 4: {
                    /* HVC #4: Set system register (from shim) */
                    uint64_t reg_id, value;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &reg_id);
                    hv_vcpu_get_reg(vcpu, HV_REG_X1, &value);

                    hv_sys_reg_t hv_reg;
                    switch ((int)reg_id) {
                    case 0: hv_reg = HV_SYS_REG_VBAR_EL1; break;
                    case 1: hv_reg = HV_SYS_REG_MAIR_EL1; break;
                    case 2: hv_reg = HV_SYS_REG_TCR_EL1;  break;
                    case 3: hv_reg = HV_SYS_REG_TTBR0_EL1; break;
                    case 4: hv_reg = HV_SYS_REG_SCTLR_EL1; break;
                    case 5: hv_reg = HV_SYS_REG_CPACR_EL1; break;
                    case 6: hv_reg = HV_SYS_REG_ELR_EL1; break;
                    case 7: hv_reg = HV_SYS_REG_SPSR_EL1; break;
                    case 8: hv_reg = HV_SYS_REG_TTBR1_EL1; break;
                    default:
                        fprintf(stderr, "%s: HVC #4 unknown reg %llu\n",
                                prefix, (unsigned long long)reg_id);
                        exit_code = 128;
                        running = 0;
                        continue;
                    }
                    if (verbose)
                        fprintf(stderr, "%s: HVC #4 set reg %llu = 0x%llx\n",
                                prefix,
                                (unsigned long long)reg_id,
                                (unsigned long long)value);
                    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, hv_reg, value));
                    break;
                }

                case 7: {
                    /* HVC #7: MRS trap emulation — guest EL0 code read
                     * a system register (e.g., ID_AA64MMFR1_EL1 for
                     * feature detection). Extract the register encoding
                     * from ESR_EL1's ISS field and read it via HVF.
                     * Return value in X0 for the shim to store into the
                     * saved register frame. */
                    uint64_t esr;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr);
                    uint32_t iss = (uint32_t)(esr & 0x1FFFFFF);

                    /* ISS encoding for EC=0x18 (MSR/MRS trap):
                     *   [21:20] = Op0    [19:17] = Op2
                     *   [16:14] = Op1    [13:10] = CRn
                     *   [9:5]   = Rt     [4:1]   = CRm
                     *   [0]     = Direction (1=MRS read) */
                    uint32_t op0 = (iss >> 20) & 0x3;
                    uint32_t op2 = (iss >> 17) & 0x7;
                    uint32_t op1 = (iss >> 14) & 0x7;
                    uint32_t crn = (iss >> 10) & 0xF;
                    uint32_t crm = (iss >> 1)  & 0xF;

                    /* Construct HVF system register ID:
                     *   (Op0<<14) | (Op1<<11) | (CRn<<7) | (CRm<<3) | Op2 */
                    hv_sys_reg_t reg = (hv_sys_reg_t)(
                        (op0 << 14) | (op1 << 11) |
                        (crn << 7)  | (crm << 3)  | op2);

                    uint64_t value = 0;

                    /* ID register emulation: return VZ-sanitized values
                     * matching a real VZ (Lima) VM BEFORE trying HVF.
                     * HVF's hv_vcpu_get_sys_reg succeeds for ID registers
                     * but returns raw hardware values — which include
                     * features the hypervisor doesn't actually virtualize.
                     * Rosetta's JIT uses these to select code generation
                     * paths; exposing unsupported features causes wrong
                     * JIT code and assertion failures.
                     *
                     * Values captured from a Lima VZ VM on Apple Silicon
                     * via inline MRS from EL0 (kernel trap-and-emulate).
                     * These are checked first, before the HVF call. */
                    int have_vz_override = 0;

                    /* ID_AA64MMFR0_EL1 (3,0,0,7,0) */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 7 && op2 == 0) {
                        value = 0x00000111ff000000ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64MMFR1_EL1 (3,0,0,7,1) — VZ returns 0.
                     * Raw hardware (e.g., 0x11212000) exposes HPDS, PAN,
                     * LO, XNX etc. that VZ doesn't virtualize. */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 7 && op2 == 1) {
                        value = 0x0000000000000000ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64MMFR2_EL1 (3,0,0,7,2) — VZ returns 0. */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 7 && op2 == 2) {
                        value = 0x0000000000000000ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64ISAR0_EL1 (3,0,0,6,0) */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 6 && op2 == 0) {
                        value = 0x0021100110212120ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64ISAR1_EL1 (3,0,0,6,1) */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 6 && op2 == 1) {
                        value = 0x0000101110211402ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64PFR0_EL1 (3,0,0,4,0) */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 4 && op2 == 0) {
                        value = 0x0001000000110011ULL;
                        have_vz_override = 1;
                    }
                    /* ID_AA64PFR1_EL1 (3,0,0,4,1) — VZ returns 0. */
                    if (op0 == 3 && op1 == 0 && crn == 0 &&
                        crm == 4 && op2 == 1) {
                        value = 0x0000000000000000ULL;
                        have_vz_override = 1;
                    }

                    if (have_vz_override) {
                        if (verbose)
                            fprintf(stderr, "%s: MRS trap: Op0=%u Op1=%u "
                                    "CRn=%u CRm=%u Op2=%u → 0x%llx (VZ)\n",
                                    prefix, op0, op1, crn, crm, op2,
                                    (unsigned long long)value);
                    }

                    hv_return_t ret = have_vz_override ? HV_SUCCESS
                        : hv_vcpu_get_sys_reg(vcpu, reg, &value);
                    if (ret != HV_SUCCESS) {
                        /* HVF doesn't expose this register. Provide a
                         * host-side fallback for known registers. */
                        int have_fallback = 0;

                        /* CNTFRQ_EL0 (3,3,14,0,0): counter frequency.
                         * Read directly from host hardware — Apple Silicon
                         * uses 24MHz. Rosetta needs this for timing. */
                        if (op0 == 3 && op1 == 3 && crn == 14 &&
                            crm == 0 && op2 == 0) {
                            __asm__ volatile("mrs %0, cntfrq_el0"
                                             : "=r"(value));
                            have_fallback = 1;
                        }

                        /* Non-ID register fallbacks for registers
                         * that HVF doesn't expose. ID registers are
                         * handled above (VZ overrides). */

                        if (verbose) {
                            if (have_fallback) {
                                fprintf(stderr, "%s: MRS trap: "
                                        "Op0=%u Op1=%u CRn=%u CRm=%u "
                                        "Op2=%u → 0x%llx (host)\n",
                                        prefix, op0, op1, crn, crm, op2,
                                        (unsigned long long)value);
                            } else {
                                fprintf(stderr, "%s: MRS trap: unknown reg "
                                        "Op0=%u Op1=%u CRn=%u CRm=%u "
                                        "Op2=%u (hv_reg=0x%x) → 0\n",
                                        prefix, op0, op1, crn, crm, op2,
                                        (unsigned)reg);
                            }
                        }
                    } else if (verbose) {
                        fprintf(stderr, "%s: MRS trap: Op0=%u Op1=%u "
                                "CRn=%u CRm=%u Op2=%u → 0x%llx\n",
                                prefix, op0, op1, crn, crm, op2,
                                (unsigned long long)value);
                    }

                    /* ID_AA64MMFR1_EL1 (3,0,0,7,1): pass through real
                     * hardware value without modification. Real Lima VZ
                     * VMs return the actual hardware value (no FEAT_AFP
                     * on M1/M2), and rosetta runs successfully with
                     * quality=1 JIT. Faking FEAT_AFP to unlock quality=2
                     * combined with other hl-specific behaviors causes
                     * "BasicBlock requested for unrecognized address"
                     * assertion failures. */

                    hv_vcpu_set_reg(vcpu, HV_REG_X0, value);
                    break;
                }

                case 9: {
                    /* HVC #9: W^X page permission toggle for JIT.
                     *
                     * Apple HVF enforces W^X: pages cannot be both writable
                     * and executable simultaneously. JIT translators (rosetta)
                     * need to write code (RW), then execute it (RX). The shim
                     * detects permission faults (EC=0x20 instruction abort,
                     * EC=0x24 data abort) and forwards the faulting address
                     * here.
                     *
                     * Toggling at 2MB granularity causes thrashing when the
                     * JIT writes new code and executes existing code within
                     * the same 2MB block. Instead, we split the 2MB block
                     * into 4KB L3 pages and toggle only the faulting 4KB page.
                     * This allows different pages within a 2MB block to have
                     * independent RW/RX permissions simultaneously.
                     *
                     * x0 = FAR_EL1 (faulting virtual address)
                     * x1 = type: 0 = exec fault → flip to RX
                     *            1 = write fault → flip to RW */
                    uint64_t far, type;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &far);
                    hv_vcpu_get_reg(vcpu, HV_REG_X1, &type);

                    uint64_t page_start = far & ~(4096ULL - 1);
                    uint64_t page_end = page_start + 4096;
                    int new_perms = (type == 0) ? MEM_PERM_RX : MEM_PERM_RW;

                    /* Count W^X toggles for JIT debugging */
                    if (type == 0)
                        atomic_fetch_add(&wxcount_to_rx, 1);
                    else
                        atomic_fetch_add(&wxcount_to_rw, 1);

                    if (verbose)
                        fprintf(stderr, "%s: W^X toggle at 0x%llx → %s "
                                "(page 0x%llx)\n",
                                prefix, (unsigned long long)far,
                                (type == 0) ? "RX" : "RW",
                                (unsigned long long)page_start);

                    /* Route to TTBR1 handler for kernel VA addresses
                     * (rosetta's JIT cache, internal allocations) or
                     * TTBR0 handler for normal user VA addresses.
                     *
                     * Hold mmap_lock for TTBR0 modifications to prevent
                     * races with concurrent mmap/mprotect/munmap from
                     * other vCPU threads. TTBR1 (kbuf) has its own
                     * page tables so no lock needed there. */
                    if (far >= KBUF_VA_BASE && g->kbuf_base) {
                        int sr = guest_kbuf_split_block(g,
                                     far & ~(BLOCK_2MB - 1));
                        int ur = guest_kbuf_update_perms(g, page_start,
                                     page_end, new_perms);
                        if (verbose && (sr < 0 || ur < 0))
                            fprintf(stderr, "%s: W^X kbuf toggle FAILED "
                                    "(split=%d update=%d)\n",
                                    prefix, sr, ur);
                    } else {
                        pthread_mutex_lock(&mmap_lock);
                        uint64_t block_start = far & ~(BLOCK_2MB - 1);
                        int sr = guest_split_block(g, block_start);
                        int ur = guest_update_perms(g, page_start,
                                     page_end, new_perms);
                        pthread_mutex_unlock(&mmap_lock);
                        if (verbose && (sr < 0 || ur < 0))
                            fprintf(stderr, "%s: W^X user toggle FAILED "
                                    "(split=%d update=%d) far=0x%llx\n",
                                    prefix, sr, ur,
                                    (unsigned long long)far);
                    }
                    /* TLB flush is done by the shim (tlbi_restore_eret) */
                    g->need_tlbi = 0;
                    break;
                }

                case 10: {
                    /* HVC #10: BRK from EL0 → deliver SIGTRAP or ptrace-stop.
                     *
                     * Rosetta's JIT uses BRK instructions as trampolines
                     * and internal breakpoints. If the thread is ptraced,
                     * the BRK enters a ptrace-stop (the tracer reads/writes
                     * registers then CONT's). Otherwise we queue SIGTRAP
                     * and deliver it via the signal frame mechanism.
                     *
                     * The shim has already restored all GPRs to their EL0
                     * values, so signal_deliver / ptrace_stop read correct state.
                     *
                     * The Linux kernel sets si_code=TRAP_BRKPT, si_addr=BRK_PC,
                     * and fault_address=BRK_PC for BRK-triggered SIGTRAP.
                     * Rosetta's handler needs these to identify the trap type
                     * and resume execution correctly. */
                    uint64_t brk_pc;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &brk_pc);

                    if (verbose) {
                        fprintf(stderr, "%s: BRK at 0x%llx → %s\n",
                                prefix, (unsigned long long)brk_pc,
                                current_thread->ptraced ? "ptrace-stop" : "SIGTRAP");
                    }

                    if (current_thread->ptraced) {
                        /* Ptrace-stop: suspend vCPU, notify tracer.
                         * thread_ptrace_stop blocks until tracer CONT's. */
                        int cont_sig = thread_ptrace_stop(current_thread, 5);
                        if (cont_sig > 0) {
                            signal_queue(cont_sig);
                            int sr = signal_deliver(vcpu, g, &exit_code);
                            if (sr < 0) running = 0;
                        }
                    } else {
                        /* Non-ptraced: deliver SIGTRAP via signal frame.
                         * Read ESR_EL1 to include in sigcontext — rosetta's
                         * handler reads the BRK immediate from the ESR to
                         * determine the trap type (#3=AOT, #7=indirect, etc). */
                        uint64_t brk_esr;
                        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &brk_esr);
                        signal_set_fault_info(LINUX_TRAP_BRKPT, brk_pc, brk_esr);
                        signal_queue(LINUX_SIGTRAP);
                        if (verbose) {
                            uint64_t thread_blocked = current_thread ?
                                current_thread->blocked : 0xDEAD;
                            fprintf(stderr, "%s: BRK: thread_blocked=0x%llx "
                                    "pending=0x%llx\n",
                                    prefix,
                                    (unsigned long long)thread_blocked,
                                    (unsigned long long)signal_get_state()->pending);
                        }
                        int sig_ret = signal_deliver(vcpu, g, &exit_code);
                        if (verbose)
                            fprintf(stderr, "%s: signal_deliver returned %d\n",
                                    prefix, sig_ret);
                        if (sig_ret < 0) {
                            /* SIG_DFL for SIGTRAP: rosetta assertion crash.
                             * Dump all memory state for post-mortem analysis
                             * of the JIT/AOT translation failure. */
                            dump_rosetta_state(vcpu, g);
                            running = 0;
                        }
                    }
                    break;
                }

                case 11: {
                    /* HVC #11: EL0 fault → deliver signal.
                     *
                     * The shim forwards EL0 faults here for signal delivery.
                     * EC-based dispatch determines the signal:
                     *   EC=0x20 (instruction abort) → SIGSEGV
                     *   EC=0x24 (data abort)        → SIGSEGV
                     *   EC=0x00 (undefined insn)    → SIGILL
                     *   Other ECs from EL0           → SIGILL (catch-all)
                     *
                     * For SIGSEGV, si_code is SEGV_MAPERR (translation fault)
                     * or SEGV_ACCERR (permission fault) based on xFSC[5:2].
                     * For SIGILL, si_code is ILL_ILLOPC (illegal opcode).
                     * si_addr is FAR_EL1 for aborts, ELR_EL1 for SIGILL
                     * (FAR_EL1 is UNKNOWN for EC=0 per ARM ARM). */
                    uint64_t esr, far_addr, elr_addr;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr);
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &far_addr);
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr_addr);

                    uint32_t fault_ec = (uint32_t)((esr >> 26) & 0x3F);

                    int signum;
                    int si_code;
                    uint64_t si_addr;

                    if (fault_ec == 0x20 || fault_ec == 0x24) {
                        /* Instruction or data abort → SIGSEGV */
                        uint32_t fsc = (uint32_t)(esr & 0x3F);
                        uint32_t fsc_type = (fsc >> 2) & 0xF;
                        signum = LINUX_SIGSEGV;
                        si_code = (fsc_type == 0x03)
                            ? LINUX_SEGV_ACCERR : LINUX_SEGV_MAPERR;
                        si_addr = far_addr;

                        /* Log guest faults — needed for XMMS/UI RCA — but
                         * rate-limited. Guests that use SIGSEGV as a control
                         * mechanism (GC write barriers, JIT guard pages)
                         * otherwise flood stderr and pay 8 extra
                         * hv_vcpu_get_* calls per fault on a hot path. */
                        static _Atomic unsigned el0_fault_logs;
                        unsigned el0_seen =
                            atomic_fetch_add(&el0_fault_logs, 1);
                        if (hl_verbose || el0_seen < 16) {
                            const char *fault_type =
                                (fault_ec == 0x20) ? "inst" : "data";
                            const char *code_name =
                                (si_code == LINUX_SEGV_MAPERR) ? "MAPERR"
                                                               : "ACCERR";
                            uint64_t x0 = 0, x1 = 0, x2 = 0, x3 = 0;
                            uint64_t x18 = 0, x21 = 0, x24 = 0;
                            uint64_t x29 = 0, x30 = 0, tpidr = 0, sp = 0;
                            hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0);
                            hv_vcpu_get_reg(vcpu, HV_REG_X1, &x1);
                            hv_vcpu_get_reg(vcpu, HV_REG_X2, &x2);
                            hv_vcpu_get_reg(vcpu, HV_REG_X3, &x3);
                            hv_vcpu_get_reg(vcpu, HV_REG_X18, &x18);
                            hv_vcpu_get_reg(vcpu, HV_REG_X21, &x21);
                            hv_vcpu_get_reg(vcpu, HV_REG_X24, &x24);
                            hv_vcpu_get_reg(vcpu, HV_REG_X29, &x29);
                            hv_vcpu_get_reg(vcpu, HV_REG_X30, &x30);
                            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0,
                                                &tpidr);
                            hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &sp);
                            fprintf(stderr, "%s: EL0 %s fault at 0x%llx "
                                    "ELR=0x%llx (ESR=0x%llx FSC=0x%x) "
                                    "→ SIGSEGV/%s\n"
                                    "%s:   X0=%llx X1=%llx X2=%llx X3=%llx "
                                    "X18=%llx X21=%llx X24=%llx X29=%llx "
                                    "X30=%llx SP=%llx TPIDR=%llx\n",
                                    prefix, fault_type,
                                    (unsigned long long)far_addr,
                                    (unsigned long long)elr_addr,
                                    (unsigned long long)esr,
                                    fsc, code_name,
                                    prefix,
                                    (unsigned long long)x0,
                                    (unsigned long long)x1,
                                    (unsigned long long)x2,
                                    (unsigned long long)x3,
                                    (unsigned long long)x18,
                                    (unsigned long long)x21,
                                    (unsigned long long)x24,
                                    (unsigned long long)x29,
                                    (unsigned long long)x30,
                                    (unsigned long long)sp,
                                    (unsigned long long)tpidr);
                            log_fault_region(prefix, g, "ELR", elr_addr);
                            log_fault_region(prefix, g, "X30", x30);
                        }
                    } else {
                        /* EC=0x00 (undefined instruction) or other unrecognized
                         * EC from EL0 → SIGILL. Use ELR_EL1 as si_addr because
                         * FAR_EL1 is UNKNOWN for non-abort exceptions. */
                        signum = LINUX_SIGILL;
                        si_code = LINUX_ILL_ILLOPC;
                        si_addr = elr_addr;

                        if (verbose)
                            fprintf(stderr, "%s: EL0 undefined insn at "
                                    "PC=0x%llx (ESR=0x%llx EC=0x%x) "
                                    "→ SIGILL/ILL_ILLOPC\n",
                                    prefix,
                                    (unsigned long long)elr_addr,
                                    (unsigned long long)esr, fault_ec);
                    }

                    signal_set_fault_info(si_code, si_addr, esr);
                    signal_queue(signum);
                    int sig_ret = signal_deliver(vcpu, g, &exit_code);
                    if (verbose)
                        fprintf(stderr, "%s: signal %d deliver returned %d\n",
                                prefix, signum, sig_ret);
                    if (sig_ret < 0) {
                        /* Default action: core dump (we just terminate) */
                        running = 0;
                    }
                    break;
                }

                case 12: {
                    /* HVC #12: System instruction trap (EC=0x18 Direction=0).
                     * The shim forwards trapped cache maintenance instructions
                     * (DC CVAU, IC IVAU, etc.) here for logging/counting.
                     * The shim has already executed IC IALLU and advanced PC. */
                    atomic_fetch_add(&sysreg_write_count, 1);
                    if (verbose) {
                        uint64_t esr;
                        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr);
                        uint32_t iss = (uint32_t)(esr & 0x1FFFFFF);
                        /* Decode ISS for system instruction:
                         *   Op0[21:20] Op2[19:17] Op1[16:14]
                         *   CRn[13:10] Rt[9:5] CRm[4:1] Dir[0] */
                        uint32_t op0 = (iss >> 20) & 0x3;
                        uint32_t op2 = (iss >> 17) & 0x7;
                        uint32_t op1 = (iss >> 14) & 0x7;
                        uint32_t crn = (iss >> 10) & 0xF;
                        uint32_t crm = (iss >> 1)  & 0xF;
                        uint32_t rt  = (iss >> 5)  & 0x1F;
                        /* DC CVAU: Op0=1,Op1=3,CRn=7,CRm=11,Op2=1
                         * IC IVAU: Op0=1,Op1=3,CRn=7,CRm=5,Op2=1 */
                        const char *name = "unknown";
                        if (op0==1 && op1==3 && crn==7 && crm==11 && op2==1)
                            name = "DC CVAU";
                        else if (op0==1 && op1==3 && crn==7 && crm==5 && op2==1)
                            name = "IC IVAU";
                        else if (op0==1 && op1==3 && crn==7 && crm==10 && op2==1)
                            name = "DC CVAC";
                        else if (op0==1 && op1==3 && crn==7 && crm==14 && op2==1)
                            name = "DC CIVAC";
                        fprintf(stderr, "%s: sysreg trap #%llu: %s "
                                "(Op0=%u Op1=%u CRn=%u CRm=%u Op2=%u Rt=X%u)\n",
                                prefix,
                                (unsigned long long)atomic_load(&sysreg_write_count),
                                name, op0, op1, crn, crm, op2, rt);
                    }
                    break;
                }

                case 2: {
                    /* HVC #2: Bad exception in guest.
                     * Shim clobbers X0-X3,X5 with exception info.
                     * X4,X6-X30 and SP_EL0 still hold faulting values. */
                    uint64_t x0, x1, x2, x3, x5;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0);
                    hv_vcpu_get_reg(vcpu, HV_REG_X1, &x1);
                    hv_vcpu_get_reg(vcpu, HV_REG_X2, &x2);
                    hv_vcpu_get_reg(vcpu, HV_REG_X3, &x3);
                    hv_vcpu_get_reg(vcpu, HV_REG_X5, &x5);
                    fprintf(stderr, "%s: guest exception vec=0x%03llx "
                            "ESR=0x%llx FAR=0x%llx ELR=0x%llx SPSR=0x%llx\n",
                            prefix,
                            (unsigned long long)x5,
                            (unsigned long long)x0,
                            (unsigned long long)x1,
                            (unsigned long long)x2,
                            (unsigned long long)x3);

                    /* Dump preserved registers for debugging */
                    uint64_t sp_el0;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &sp_el0);
                    fprintf(stderr, "%s:   SP_EL0=0x%llx\n", prefix,
                            (unsigned long long)sp_el0);
                    for (int ri = 4; ri <= 30; ri++) {
                        /* Skip X5 (clobbered by shim for vec offset) */
                        if (ri == 5) continue;
                        uint64_t rv;
                        hv_vcpu_get_reg(vcpu,
                                        (hv_reg_t)(HV_REG_X0 + ri), &rv);
                        fprintf(stderr, "%s:   X%-2d=0x%016llx\n", prefix,
                                ri, (unsigned long long)rv);
                    }

                    /* Try to read faulting instruction from kbuf
                     * (for JIT code at kernel VA) */
                    uint64_t elr = x2;  /* ELR_EL1 */
                    if (elr >= KBUF_VA_BASE && g->kbuf_base) {
                        uint64_t koff = elr - KBUF_VA_BASE;
                        if (koff + 4 <= KBUF_SIZE) {
                            uint32_t insn;
                            memcpy(&insn,
                                   (uint8_t *)g->kbuf_base + koff, 4);
                            fprintf(stderr, "%s:   insn@ELR=0x%08x\n",
                                    prefix, insn);
                        }
                    }

                    /* Check if FAR looks like a tagged pointer */
                    uint64_t far = x1;
                    uint16_t top16 = (uint16_t)(far >> 48);
                    if (top16 != 0x0000 && top16 != 0xFFFF) {
                        fprintf(stderr, "%s:   FAR tag=0x%04x, "
                                "extracted addr=0x%llx\n",
                                prefix, top16,
                                (unsigned long long)(far & 0x0000FFFFFFFFFFFFULL));
                    }

                    {
                        char detail[128];
                        snprintf(detail, sizeof(detail),
                                 "vec=0x%03llx ESR=0x%llx FAR=0x%llx",
                                 (unsigned long long)x5,
                                 (unsigned long long)x0,
                                 (unsigned long long)x1);
                        crash_report(vcpu, g, CRASH_BAD_EXCEPTION, detail);
                    }
                    exit_code = 128;
                    running = 0;
                    break;
                }

                default: {
                    fprintf(stderr, "%s: unexpected HVC #%u\n", prefix, imm);
                    char detail[64];
                    snprintf(detail, sizeof(detail), "HVC #%u", imm);
                    crash_report(vcpu, g, CRASH_UNEXPECTED_HVC, detail);
                    exit_code = 128;
                    running = 0;
                    break;
                }
                }
            } else if (ec == 0x30 || ec == 0x32) {
                /* EC=0x30: Hardware breakpoint from lower EL (EL0).
                 * EC=0x32: Software step exception from lower EL.
                 * Both are debug exceptions trapped to host via
                 * hv_vcpu_set_trap_debug_exceptions(). Forward to GDB. */
                if (gdb_stub_is_active()) {
                    int reason = (ec == 0x30) ? GDB_STOP_BREAKPOINT
                                              : GDB_STOP_STEP;
                    uint64_t stop_pc;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &stop_pc);
                    if (verbose)
                        fprintf(stderr, "%s: debug exception EC=0x%x "
                                "at PC=0x%llx → GDB\n",
                                prefix, ec,
                                (unsigned long long)stop_pc);
                    gdb_stub_handle_stop(reason, stop_pc);
                    /* After GDB resumes, re-sync debug registers */
                    gdb_stub_sync_debug_regs(vcpu);
                } else if (verbose) {
                    fprintf(stderr, "%s: debug exception EC=0x%x "
                            "(no GDB attached)\n", prefix, ec);
                }
            } else if (ec == 0x34 || ec == 0x35) {
                /* EC=0x34: Watchpoint from lower EL (EL0, data abort).
                 * EC=0x35: Watchpoint from current EL (shouldn't happen).
                 * Extract FAR_EL1 for the watched address. */
                if (gdb_stub_is_active()) {
                    uint64_t wp_addr;
                    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &wp_addr);
                    if (verbose)
                        fprintf(stderr, "%s: watchpoint at addr=0x%llx "
                                "→ GDB\n", prefix,
                                (unsigned long long)wp_addr);
                    gdb_stub_handle_stop(GDB_STOP_WATCHPOINT, wp_addr);
                    gdb_stub_sync_debug_regs(vcpu);
                } else if (verbose) {
                    fprintf(stderr, "%s: watchpoint EC=0x%x "
                            "(no GDB attached)\n", prefix, ec);
                }
            } else if (ec == 0x01) {
                /* WFI/WFE trapped — just continue */
                if (verbose)
                    fprintf(stderr, "%s: WFI/WFE trapped\n", prefix);
            } else {
                /* Non-HVC exception at EL2 level */
                fprintf(stderr, "%s: unexpected exception EC=0x%x "
                        "syndrome=0x%llx VA=0x%llx PA=0x%llx\n",
                        prefix, ec,
                        (unsigned long long)vexit->exception.syndrome,
                        (unsigned long long)vexit->exception.virtual_address,
                        (unsigned long long)vexit->exception.physical_address);
                {
                    char detail[128];
                    snprintf(detail, sizeof(detail),
                             "EC=0x%x syndrome=0x%llx VA=0x%llx",
                             ec,
                             (unsigned long long)vexit->exception.syndrome,
                             (unsigned long long)vexit->exception.virtual_address);
                    crash_report(vcpu, g, CRASH_UNEXPECTED_EC, detail);
                }
                exit_code = 128;
                running = 0;
            }
        } else if (vexit->reason == HV_EXIT_REASON_CANCELED) {
            /* Canceled by hv_vcpus_exit(). Can be: alarm timeout,
             * exit_group from another thread, or signal preemption
             * (signal_queue called hv_vcpus_exit to deliver a signal
             * while the guest was in a tight loop). */
            if (watchdog && g_timed_out) {
                /* Timeout already handled above the exception switch —
                 * loop back so the timeout check fires. */
                continue;
            }
            if (atomic_load(&exit_group_requested)) {
                exit_code = atomic_load(&exit_group_code);
                break;
            }

            /* GDB stub: if GDB requested a stop (Ctrl+C or another thread
             * hit a breakpoint), enter GDB stop state. */
            if (gdb_stub_stop_requested()) {
                if (verbose)
                    fprintf(stderr, "%s: GDB stop request → entering "
                            "GDB stop\n", prefix);
                gdb_stub_handle_stop(GDB_STOP_SIGNAL, 0);
                gdb_stub_sync_debug_regs(vcpu);
                continue;
            }

            /* PTRACE_INTERRUPT: if this thread is ptraced and not already
             * stopped, enter ptrace-stop so the tracer can inspect state.
             * This handles hv_vcpus_exit from sys_ptrace PTRACE_INTERRUPT. */
            if (current_thread->ptraced && !current_thread->ptrace_stopped) {
                if (verbose)
                    fprintf(stderr, "%s: ptrace interrupt → ptrace-stop\n",
                            prefix);
                int cont_sig = thread_ptrace_stop(current_thread, 5);
                if (cont_sig > 0) {
                    signal_queue(cont_sig);
                    int sr = signal_deliver(vcpu, g, &exit_code);
                    if (sr < 0) running = 0;
                }
                continue;
            }

            /* Check guest ITIMER_REAL (may have fired during tight loop) */
            signal_check_timer();

            /* Signal preemption: if a signal is pending, deliver it and
             * resume the vCPU. This enables alarm()/SIGALRM delivery
             * and tgkill-based signals in compute-bound loops. */
            if (signal_pending()) {
                uint64_t cpsr;
                hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr);
                if ((cpsr & 0xf) == 0) {
                    int sig_ret = signal_deliver(vcpu, g, &exit_code);
                    if (sig_ret < 0)
                        running = 0;
                }
                /* sig_ret >= 0: signal delivered or nothing pending,
                 * loop back and resume vCPU execution */
                continue;
            }

            /* No signal pending — truly unexpected cancelation */
            if (verbose)
                fprintf(stderr, "%s: vCPU canceled (no signal pending)\n",
                        prefix);
        } else if (vexit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            /* Virtual timer fired. hl emulates timers host-side, so just
             * mask the vtimer and continue. Without this, a pending vtimer
             * would cause an "unexpected exit reason" crash. */
            hv_vcpu_set_vtimer_mask(vcpu, true);
        } else {
            fprintf(stderr, "%s: unexpected exit reason 0x%x\n",
                    prefix, vexit->reason);
            {
                char detail[64];
                snprintf(detail, sizeof(detail),
                         "exit reason 0x%x", vexit->reason);
                crash_report(vcpu, g, CRASH_UNEXPECTED_EXIT, detail);
            }
            exit_code = 128;
            running = 0;
        }
    }

    /* Clean up timeout if we set it up */
    if (watchdog) {
        signal(SIGALRM, SIG_DFL);
        alarm(0);
    }

    return exit_code;
}
