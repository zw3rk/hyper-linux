/* flock_ns.h — Two-lock-namespace emulation (flock(2) vs fcntl F_*LK)
 *
 * macOS merges Linux's two independent lock namespaces into a single
 * per-vnode lock list: guest flock(2) and fcntl F_*LK locks collide
 * with each other.  hl emulates the separation by pointing the guest's
 * flock(2) at hidden sidecar files, one per open file description:
 * kernel flock(2) on that sidecar fd has exactly the
 * Linux flock(2) semantics (per open file description, and the
 * BSD-derived LOCK_* values are identical on both OSes), while the
 * guest's fcntl F_*LK stay on the real inode (sys_fcntl,
 * syscall_fs.c).  Two inodes, two vnode lock lists, the two Linux
 * namespaces; blocking, wakeup and death cleanup all stay in the
 * kernel (closing the slot's sidecar fd releases its locks, as
 * closing a guest fd would on Linux).
 *
 * Guest dup() shares its sidecar group, including before the first lock;
 * separate opens get conflicting sidecar descriptions. Sidecar files are never
 * unlinked: the lock state belongs to the inode, which outlives any
 * unlink, and a re-used path must not inherit stale state.
 *
 * Sidecar errors are returned to the guest rather than mixing namespaces.
 *
 * Locking: all per-slot state lives under fd_lock (lock-order rank 3,
 * syscall.c); the sidecar open happens under it (leaf syscall), the
 * blocking flock(2) outside it with a pinned sidecar.
 */
#ifndef FLOCK_NS_H
#define FLOCK_NS_H

#include <stdint.h>

/* One inherited flock(2) state: the guest file (dev,ino) the
 * parent's sidecar description stands in for, the lock type held on
 * it (0 after a LOCK_UN — the description is still open and shared),
 * and the parent's guest fd slot that owns it.  Sent to fork children
 * (IPC v8) alongside a reference to the sidecar fd itself — SCM_RIGHTS
 * shares the parent's open file description, so the child inherits
 * the kernel lock state as Linux fork() would (one lock entity, COW
 * fd tables). */
typedef struct {
    uint64_t dev;
    uint64_t ino;
    int32_t l_type;     /* Linux LOCK_SH/LOCK_EX held; 0 = none */
    int32_t guest_fd;   /* the guest fd slot that owns the sidecar */
} hl_flock_export_t;

/* Handle guest flock(2): guest fd + Linux flock op (LOCK_SH/EX/UN,
 * LOCK_NB).  Returns 0 or negative Linux errno. */
int hl_flock_set(int guest_fd, int linux_op);

/* A guest fd slot is about to be cleared (close, dup2-overwrite,
 * exec CLOEXEC sweep): retire its sidecar description — the kernel
 * releases the description's locks when its last fd closes.
 * Caller must hold fd_lock.  Non-blocking only. */
void hl_flock_fd_released(int guest_fd);

/* A guest fd was just duplicated (dup/dup3/F_DUPFD): the duplicate
 * shares the source slot's sidecar group.
 * Caller must hold fd_lock; the dst slot must already be allocated
 * (and freshly cleared). */
void hl_flock_dup(int src_fd, int dst_fd);

/* Parent side of fork: snapshot every guest fd slot that owns a
 * sidecar description (a lock held, or a description left open after
 * a LOCK_UN) — at most one record per slot, pass FD_TABLE_SIZE as
 * max.  out_fds[i] receives the sidecar fd for record i (the caller
 * dup()s it in the same fd_lock section and passes the dup to the
 * child by SCM_RIGHTS, which shares the open file description);
 * *out_native receives the process's degraded-mode decision.  Caller
 * must hold fd_lock.  Returns the number of records written. */
int hl_flock_fork_export(hl_flock_export_t *out, int *out_fds,
                         int *out_native, int max);

/* Child side of fork: adopt the sidecar fd references the parent
 * passed — sc_fds[i] is the SCM_RIGHTS reference for record i,
 * received in the same order.  A shared open file description
 * already carries the parent's kernel lock state, so no lock is
 * re-taken.  A reference whose slot is closed (or already owns a
 * sidecar) is dropped.  Caller holds no locks. */
void hl_flock_fork_import(const hl_flock_export_t *recs,
                          const int *sc_fds, int n);

/* Child side of fork: adopt the parent's degraded-mode decision
 * (native macOS flock(2) on the real inode, 1; sidecar mode, 0) —
 * the two modes store lock state in different places, so parent and
 * child must agree on where a file's locks live.  When native is
 * set, the sidecar directory is never retried and the one-time
 * warning (already printed by the parent) is not repeated.
 * Caller holds no locks. */
void hl_flock_fork_native_mode(int native);

#endif /* FLOCK_NS_H */