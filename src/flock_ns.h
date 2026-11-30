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

#endif /* FLOCK_NS_H */
