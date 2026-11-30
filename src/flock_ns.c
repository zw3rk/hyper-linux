/* flock_ns.c — Two-lock-namespace emulation: the flock(2) side
 *
 * Guest flock(2) ops are served on hidden sidecar files: one open file
 * description per guest fd slot (a freshly opened sidecar fd, or a
 * dup of another slot's), locked with the macOS kernel flock(2).
 * macOS kernel flock(2) is per open file description, with the same
 * values and conflict rules as Linux (LOCK_SH/LOCK_EX/LOCK_UN: 1/2/8
 * on both OSes — BSD-derived), so this reproduces Linux flock(2)
 * semantics, including same-process conflicts between two separate
 * opens of a file.  Guest fcntl F_*LK locks stay on the real inode
 * (sys_fcntl, syscall_fs.c), which is the other vnode lock list: the
 * two Linux namespaces, with blocking, wakeup and death cleanup all
 * in the kernel.
 *
 * Duplicate slots share a group, including before their first flock.
 *
 * Sidecar fds have no CLOEXEC: they are hl's own fds, not guest
 * slots — the exec CLOEXEC sweep only walks the guest fd table, and
 * Linux flock(2) locks survive exec (releasing the sidecar fds would
 * release them).  Sidecar files are never unlinked: the lock state
 * belongs to the inode, which outlives any unlink, and a re-used path
 * must not inherit stale lock state.
 *
 * Sidecar errors are reported rather than switching lock namespaces.
 */
#include "flock_ns.h"
#include "syscall_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>     /* getenv */
#include <string.h>
#include <sys/file.h>   /* flock(), LOCK_* */
#include <sys/stat.h>
#include <unistd.h>

enum slot_lock {
    SLOT_LOCK_NONE = 0,
    SLOT_LOCK_SH = LINUX_LOCK_SH,
    SLOT_LOCK_EX = LINUX_LOCK_EX,
};
typedef struct {
    unsigned refs;
    int sidecar;
    enum slot_lock type;
    uint64_t dev, ino;
    uint64_t generation;
} flock_group_t;
static flock_group_t s_groups[FD_TABLE_SIZE];
static unsigned s_fd_group[FD_TABLE_SIZE];
static uint64_t s_generation;

/* Where the process serves guest flock(2): on sidecar files (the
 * two Linux lock namespaces restored), or degraded to native macOS
 * flock(2) on the real inode (see the file header). */
enum lock_mode {
    LOCK_MODE_SIDECAR,
    LOCK_MODE_NATIVE,
};
static enum lock_mode s_native_mode;

static char s_lock_dir[1024];
/* Cache the sidecar directory probe and its error. */
enum lock_dir_state {
    LOCK_DIR_UNKNOWN,   /* not probed yet */
    LOCK_DIR_OK,        /* the sidecar directory is usable */
    LOCK_DIR_FAILED,    /* unusable */
};
static enum lock_dir_state s_dir_state;
static int s_dir_errno;

/* Resolve (and lazily create) $HL_LOCK_DIR or /tmp/.hl-locks-<uid>. Returns 0
 * or -1.  Caller holds fd_lock; mkdir/stat are leaf syscalls. */
static int lock_dir_ensure(void)
{
    const char *d;
    size_t len;
    struct stat st;

    if (s_dir_state == LOCK_DIR_OK)
        return 0;
    if (s_dir_state == LOCK_DIR_FAILED) {
        errno = s_dir_errno;
        return -1;
    }

    d = getenv("HL_LOCK_DIR");
    if (d && *d) {
        len = strlen(d);
        if (len + 1 > sizeof(s_lock_dir)) {
            s_dir_state = LOCK_DIR_FAILED;
            s_dir_errno = errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(s_lock_dir, d, len + 1);
    } else {
        snprintf(s_lock_dir, sizeof(s_lock_dir), "/tmp/.hl-locks-%d",
                 (int)getuid());
    }

    if (mkdir(s_lock_dir, 0700) == 0) {
        s_dir_state = LOCK_DIR_OK;
        return 0;
    }
    if (errno == EEXIST) {
        if (stat(s_lock_dir, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                s_dir_state = LOCK_DIR_OK;
                return 0;
            }
            errno = ENOTDIR;
        }
    }
    s_dir_errno = errno;
    s_dir_state = LOCK_DIR_FAILED;
    return -1;
}

/* Open (creating if needed) the sidecar file for (dev,ino), named
 * after the guest inode it stands in for.  No CLOEXEC — see the file
 * header.  Returns the fd or -1.  Caller holds fd_lock; the open is a
 * leaf syscall on a small local file. */
static int open_sidecar(uint64_t dev, uint64_t ino)
{
    char path[sizeof(s_lock_dir) + 64];
    char name[64];

    snprintf(name, sizeof(name), "%llu-%llu",
             (unsigned long long)dev, (unsigned long long)ino);
    snprintf(path, sizeof(path), "%s/%s", s_lock_dir, name);
    return open(path, O_RDWR | O_CREAT, 0600);
}

static flock_group_t *group_get(int fd, int create)
{
    if (s_fd_group[fd])
        return &s_groups[s_fd_group[fd] - 1];
    if (!create) return NULL;
    for (unsigned i = 0; i < FD_TABLE_SIZE; i++) {
        if (s_groups[i].refs == 0) {
            s_groups[i] = (flock_group_t){
                .refs = 1, .sidecar = -1, .generation = ++s_generation,
            };
            s_fd_group[fd] = i + 1;
            return &s_groups[i];
        }
    }
    return NULL;
}

/* Map a Linux flock(2) op (LOCK_SH=1/LOCK_EX=2/LOCK_UN=8) to the
 * macOS flock(2) op.  The BSD-derived LOCK_* value sets are identical
 * on both OSes, but the constants are not the same symbols, so the
 * mapping is written out explicitly.  (These are NOT the constants
 * linux_to_mac_flock_type() maps — that one is for the Linux fcntl
 * F_*LK values, the other lock namespace.) */
static int flock_op_to_mac(int op)
{
    switch (op) {
    case LINUX_LOCK_SH: return LOCK_SH;
    case LINUX_LOCK_EX: return LOCK_EX;
    case LINUX_LOCK_UN: return LOCK_UN;
    default:            return -1;
    }
}

/* Native (degraded) mode: pass the op straight to the macOS kernel
 * flock(2) on the real inode.  Returns 0 or a negative Linux errno. */
static int native_flock(int host_fd, int op, int nb)
{
    int mac_op = flock_op_to_mac(op);

    if (mac_op < 0)
        return -LINUX_EINVAL;
    if (nb)
        mac_op |= LOCK_NB;
    if (flock(host_fd, mac_op) == 0)
        return 0;
    return (int)linux_errno();
}

/* Closing the final reference releases the shared kernel lock. */
static void slot_sidecar_retire(int fd)
{
    flock_group_t *group = group_get(fd, 0);
    if (!group) return;
    s_fd_group[fd] = 0;
    if (--group->refs == 0 && group->sidecar >= 0)
        close(group->sidecar);
}

/* Guest fd slot is being cleared (close / dup2-overwrite / exec
 * CLOEXEC sweep).  Retire its sidecar description.  Caller holds
 * fd_lock; non-blocking only. */
void hl_flock_fd_released(int guest_fd)
{
    if (guest_fd < 0 || guest_fd >= FD_TABLE_SIZE)
        return;
    slot_sidecar_retire(guest_fd);
}

/* Caller holds fd_lock and the destination slot is freshly allocated. */
void hl_flock_dup(int src_fd, int dst_fd)
{
    if (src_fd < 0 || src_fd >= FD_TABLE_SIZE ||
        dst_fd < 0 || dst_fd >= FD_TABLE_SIZE)
        return;
    if (s_fd_group[dst_fd])
        return;  /* defensive: dst is not freshly cleared */
    flock_group_t *group = group_get(src_fd, 1);
    if (!group) {
        fprintf(stderr, "hl: flock group table exhausted on dup\n");
        return;
    }
    group->refs++;
    s_fd_group[dst_fd] = s_fd_group[src_fd];
}

/* Handle a guest flock(2): see flock_ns.h.  Three phases: fd_lock to
 * resolve the slot's sidecar description, the kernel lock op itself
 * (blocking outside fd_lock; non-blocking safe under it), fd_lock to
 * record the outcome.  Returns 0 or a negative Linux errno.
 *
 * The sidecar is pinned while the potentially blocking operation runs. */
int hl_flock_set(int guest_fd, int linux_op)
{
    int op = linux_op & (LINUX_LOCK_SH | LINUX_LOCK_EX |
                         LINUX_LOCK_UN);
    int nb = (linux_op & LINUX_LOCK_NB) != 0;
    int host_fd, sc, held_fd, mac_op, rc;
    uint64_t generation;
    flock_group_t *group;
    fd_entry_t fe;
    struct stat st;

    if (guest_fd < 0 || guest_fd >= FD_TABLE_SIZE)
        return -LINUX_EBADF;
    /* flock_translate_cmd(): LOCK_SH/EX/UN only (LOCK_MAND is
     * unimplemented — the kernel EINVALs it on 5.14 and ignores it
     * with a warning on newer ones); anything else is EINVAL. */
    if ((linux_op & ~(LINUX_LOCK_SH | LINUX_LOCK_EX |
                      LINUX_LOCK_UN | LINUX_LOCK_NB)) ||
        (op != LINUX_LOCK_SH && op != LINUX_LOCK_EX &&
         op != LINUX_LOCK_UN))
        return -LINUX_EINVAL;
    mac_op = flock_op_to_mac(op);
    if (nb)
        mac_op |= LOCK_NB;

    /* Phase 1 (fd_lock): resolve the slot's sidecar description,
     * opening it (and deciding degraded native mode) on first use. */
    pthread_mutex_lock(&fd_lock);
    fe = fd_table[guest_fd];
    if (fe.type == FD_CLOSED) {
        pthread_mutex_unlock(&fd_lock);
        return -LINUX_EBADF;
    }
    host_fd = fe.host_fd;
    if (host_fd < 0) {
        /* A valid guest fd with no host file behind it (a virtual
         * directory): macOS has no inode to lock there.  (Linux
         * flock(2) has no S_ISREG check in the syscall path and
         * would lock the real directory inode — not emulated.) */
        pthread_mutex_unlock(&fd_lock);
        return -LINUX_EOPNOTSUPP;
    }
    group = group_get(guest_fd, 1);
    if (!group) {
        pthread_mutex_unlock(&fd_lock);
        return -LINUX_ENOMEM;
    }
    sc = group->sidecar;
    if (sc < 0 && s_native_mode != LOCK_MODE_NATIVE) {
        if (fstat(host_fd, &st) != 0) {
            rc = (int)linux_errno();
            pthread_mutex_unlock(&fd_lock);
            return rc;
        }
        /* macOS st_dev is signed 32-bit; the guest's dev may not be. */
        if (lock_dir_ensure() < 0) {
            rc = (int)linux_errno();
            pthread_mutex_unlock(&fd_lock);
            return rc;
        }
        sc = open_sidecar((uint64_t)st.st_dev, st.st_ino);
        if (sc < 0) {
            rc = (int)linux_errno();
            pthread_mutex_unlock(&fd_lock);
            return rc;
        } else {
            group->sidecar = sc;
            group->dev = (uint64_t)st.st_dev;
            group->ino = st.st_ino;
        }
    }
    if (sc < 0) {
        /* Native (degraded) mode: run the op on the real inode.
         * Dup'd guest slots share the host fd (one open file
         * description), so the kernel's per-description semantics
         * apply to them, and fork children inherit the locks through
         * the shared description — no per-slot state.  May block, so
         * run it outside fd_lock. */
        pthread_mutex_unlock(&fd_lock);
        rc = native_flock(host_fd, op, nb);
        return rc;
    }
    held_fd = dup(sc);
    if (held_fd < 0) {
        rc = (int)linux_errno();
        pthread_mutex_unlock(&fd_lock);
        return rc;
    }
    generation = group->generation;
    pthread_mutex_unlock(&fd_lock);

    /* Phase 2: the kernel lock op on the slot's sidecar description.
     * A blocking flock() runs outside fd_lock; the non-blocking form
     * is safe under it, but the path is the same either way. */
    if (flock(held_fd, mac_op) == 0) {
        rc = 0;
    } else {
        /* A conflicting lock (or EINTR of a blocking op): the
         * description's existing lock is untouched. */
        rc = (errno == EAGAIN) ? -LINUX_EAGAIN : (int)linux_errno();
    }

    /* A group may have been retired and reused while flock blocked. */
    pthread_mutex_lock(&fd_lock);
    if (rc == 0 && group->refs && group->generation == generation)
        group->type = op == LINUX_LOCK_UN ? SLOT_LOCK_NONE : (enum slot_lock)op;
    pthread_mutex_unlock(&fd_lock);
    close(held_fd);
    return rc;
}

/* Parent side of fork: snapshot every guest fd slot that owns a
 * sidecar description — a lock held on it, or a description left
 * open after a LOCK_UN (the lock state is the kernel's; what the
 * child must share is the description's identity).  The child gets a
 * reference to each sidecar fd itself (out_fds, received by
 * SCM_RIGHTS): that shares the parent's open file description, so
 * the child's reference acts on the same kernel lock entity — Linux
 * fork() shares the struct file exactly this way (one lock entity,
 * COW fd tables), and the child's later flock(2) on the slot
 * downgrades or releases the shared lock as Linux would.
 *
 * This snapshots fd numbers only: once fd_lock drops, a concurrent
 * close can retire a sidecar and recycle its number, so the caller
 * dup()s out_fds[] in the same critical section and sends the dups
 * (the parent's original fds stay the slot's).  *out_native carries
 * the process's degraded-mode decision (see the file header) so the
 * child makes the same call instead of re-probing.  Caller holds
 * fd_lock; returns the number of records (at most max). */
int hl_flock_fork_export(hl_flock_export_t *out, int *out_fds,
                         int *out_native, int max)
{
    int n = 0;

    *out_native = s_native_mode;
    for (int fd = 0; fd < FD_TABLE_SIZE && n < max; fd++) {
        flock_group_t *group = group_get(fd, 0);
        if (!group || group->sidecar < 0)
            continue;
        out[n].dev = group->dev;
        out[n].ino = group->ino;
        out[n].l_type = group->type;
        out[n].guest_fd = fd;
        out_fds[n] = group->sidecar;
        n++;
    }
    return n;
}

/* Child side of fork: adopt the sidecar fd references the parent
 * passed (sc_fds, received by SCM_RIGHTS in record order) into the
 * matching guest slots.  Nothing is re-taken: a shared open file
 * description already carries the parent's kernel lock state, so the
 * child's next flock(2) on the slot acts on the entity the parent
 * locked.  A reference whose slot is closed (or, defensively,
 * already owns a sidecar) is dropped — closing it releases the
 * kernel lock only if it was the description's last reference,
 * exactly what the parent's close of the slot would have done on
 * Linux.  Caller holds no locks; takes fd_lock per record. */
void hl_flock_fork_import(const hl_flock_export_t *recs,
                          const int *sc_fds, int n)
{
    for (int r = 0; r < n; r++) {
        const hl_flock_export_t *rec = &recs[r];
        int fd = rec->guest_fd;
        int sc = sc_fds[r];
        int keep = 0;

        pthread_mutex_lock(&fd_lock);
        if (fd >= 0 && fd < FD_TABLE_SIZE &&
            fd_table[fd].type != FD_CLOSED &&
            !group_get(fd, 0)) {
            flock_group_t *group = group_get(fd, 1);
            if (group) {
                group->sidecar = sc;
                group->dev = rec->dev;
                group->ino = rec->ino;
                group->type = (enum slot_lock)rec->l_type;
                keep = 1;
            }
        }
        pthread_mutex_unlock(&fd_lock);
        if (!keep)
            close(sc);   /* drop the received reference */
    }
}

/* Child side of fork: adopt the parent's degraded-mode decision (see
 * the file header — a degraded process locked with native flock(2) on
 * the real inode, so its child must lock there too; the two modes
 * store lock state in different places).  Never retry the sidecar
 * directory, and do not repeat the warning the parent already
 * printed.  Caller holds no locks. */
void hl_flock_fork_native_mode(int native)
{
    if (!native)
        return;
    pthread_mutex_lock(&fd_lock);
    s_native_mode = LOCK_MODE_NATIVE;
    s_dir_state = LOCK_DIR_FAILED;
    pthread_mutex_unlock(&fd_lock);
}