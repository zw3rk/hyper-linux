/* syscall_internal.h — Shared helpers for syscall modules
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Declares fd_table and helper functions defined in syscall.c that are
 * needed by syscall_proc.c (and future syscall modules). These were
 * previously static; removing static lets them be shared across modules.
 *
 * Lock ordering (acquire in ascending order to prevent deadlocks):
 *   1. mmap_lock    (syscall.c)     — mmap/brk allocators + page tables
 *   2. pt_lock      (guest.c)       — page table pool allocator
 *   3. fd_lock      (syscall.c)     — FD table (alloc/close/dup)
 *   4. sig_lock     (syscall_signal.c) — signal handlers/pending/blocked
 *   5. thread_lock  (thread.c)      — thread table
 *   5a. sfd_lock    (syscall_fd.c)  — special fd (never held with thread_lock)
 *   6. pid_lock     (syscall_proc.c) — process table / wait state
 *   6a. registry_mutex (syscall_proc.c) — process registry; leaf
 *   7. futex bucket (futex.c)       — per-bucket, index-ordered if >1
 *   7. inotify_lock (syscall_inotify.c) — inotify watch table
 *
 * Locks added by the VFS/audio/device/SHM work, with their ranks:
 *   1a. shm_lock    (syscall_shm.c) — SysV segment table. Taken UNDER
 *       mmap_lock: gva_resolve() -> hl_shm_resolve() reaches it from any
 *       guest-memory access, and sys_shmat/sys_shmdt are dispatched with
 *       mmap_lock held. Never take mmap_lock while holding it.
 *   2a. vfs_lock    (vfs.c)         — mount table, virtual CWD, mode.
 *       Leaf: no other lock is acquired while held.
 *   2b. dev_lock    (device.c)      — /dev node registry. Released before
 *       any ops->open callback, so it never nests with fd_lock.
 *   5b. g_live_dsp_lock (audio_oss.c) — live DSP stream list. Taken before
 *       an audio stream lock, never with fd_lock held.
 *   8.  hl_audio_stream_t.lock (audio.h) — LEAF. Take only after releasing
 *       fd_lock; never call FD-table code while holding it. The holder can
 *       block for an unbounded time (the space wait ends only when the
 *       Core Audio callback drains), so fd_lock must not be held across it.
 *   8.  trace_lock  (trace.c)       — LEAF, stderr serialization only.
 *   8.  dump_lock   (syscall_stats.c) — LEAF, stats dump serialization.
 */
#ifndef SYSCALL_INTERNAL_H
#define SYSCALL_INTERNAL_H

#include <stdatomic.h>
#include <pthread.h>

typedef struct {
    atomic_uint refs;
    pthread_mutex_t lock;
    void *stream;
} hl_dir_stream_t;

hl_dir_stream_t *hl_dir_stream_new(void *stream);
void hl_dir_stream_retain(hl_dir_stream_t *state);
void hl_dir_stream_release(hl_dir_stream_t *state);

#include "syscall.h"
#include <sys/types.h>

/* ---------- Named constants ---------- */

/* Linux PATH_MAX (4096) — used for path buffer sizing in syscall handlers.
 * Literal 4096 in guest.c/stack.c means actual page size, not this. */
#define LINUX_PATH_MAX 4096

/* ---------- Locks (owned by syscall.c) ---------- */
extern pthread_mutex_t mmap_lock;   /* Lock order: 1 — mmap/brk + page tables */
extern pthread_mutex_t fd_lock;     /* Lock order: 3 — FD table */

/* ---------- FD table (owned by syscall.c) ---------- */
extern fd_entry_t fd_table[FD_TABLE_SIZE];

/* ---------- FD helpers ---------- */

/* Allocate the lowest available FD. Returns -1 if table is full. */
int fd_alloc(int type, int host_fd);

/* Allocate the lowest available FD >= minfd. Returns -1 if none available. */
int fd_alloc_from(int minfd, int type, int host_fd);

/* Allocate a specific FD slot. Returns -1 if out of range. */
int fd_alloc_at(int fd, int type, int host_fd);

/* Look up a guest FD. Returns host FD or -1 if invalid. */
int fd_to_host(int guest_fd);

/* Mark an FD slot as closed (set type = FD_CLOSED and update bitmap).
 * Does NOT close the host FD or free type-specific resources (DIR*,
 * epoll instance) — caller must do that first. */
void fd_mark_closed(int fd);

/* Same as fd_mark_closed but requires fd_lock to be already held.
 * Used by sys_execve CLOEXEC loop which holds fd_lock for the entire scan. */
void fd_mark_closed_unlocked(int fd);

/* Atomically snapshot an fd entry and mark it closed.  Returns 1 if the
 * slot was open (snapshot written to *out), 0 if already closed.  Prevents
 * the TOCTOU race where two concurrent close() calls both snapshot the
 * same open entry and double-close the host fd. */
int fd_snapshot_and_close(int fd, fd_entry_t *out);

/* ---------- Translation helpers ---------- */

/* Convert macOS errno to negative Linux errno. */
int64_t linux_errno(void);

/* Resolve dirfd: translate LINUX_AT_FDCWD and guest FDs. */
int resolve_dirfd(int dirfd);
/* Retire guest-fd-keyed state in the eventfd/signalfd/timerfd/inotify
 * subsystems. Must be called by every path that frees a guest fd. */
void fd_special_subsystem_close(int guest_fd, int type);
/* Guest path of a FD_VIRTUAL_DIR's hl_vdir_t (NULL if none). */
const char *hl_vdir_path(const void *vdir);

/* Translate Linux AT_* flags to macOS equivalents.
 * For unlinkat, fstatat, linkat, fchmodat, fchownat, utimensat. */
int translate_at_flags(int linux_flags);

/* Translate Linux faccessat flags to macOS equivalents.
 * Separate from translate_at_flags because Linux AT_EACCESS (0x200) shares
 * the same numeric value as AT_REMOVEDIR — the meaning is context-dependent. */
int translate_faccessat_flags(int linux_flags);

/* Translate Linux open flags to macOS equivalents. */
int translate_open_flags(int linux_flags);

/* Translate macOS status flags (F_GETFL result) to Linux equivalents. */
int mac_to_linux_status_flags(int mac_flags);

/* Translate Linux status flags (F_SETFL arg) to macOS equivalents. */
int linux_to_mac_status_flags(int linux_flags);

/* Translate a Linux fcntl(2) F_*LK lock type (struct flock.l_type:
 * F_RDLCK=0, F_WRLCK=1, F_UNLCK=2) to the macOS equivalent
 * (F_RDLCK=1, F_WRLCK=3, F_UNLCK=2); -1 if unknown.  Used by
 * sys_fcntl F_SETLK/F_SETLKW and by flock_ns.c. */
int linux_to_mac_flock_type(int linux_type);

/* Translate a macOS fcntl(2) lock type back to the Linux equivalent;
 * -1 if unknown.  Used by sys_fcntl F_GETLK write-back. */
int mac_to_linux_flock_type(int mac_type);

/* ---------- Global verbose flag ---------- */
/* Set once by hl.c main() from --verbose. Used by detached threads
 * (rosettad handler) that don't have access to a guest_t. For code
 * running in syscall context, prefer g->verbose instead. */
extern int hl_verbose;
extern int hl_watchdog_timeout_sec;
extern int hl_umask_dir;
extern int hl_umask_file;

/* ---------- Guest identity mapping ----------
 * Upstream hl presents a fixed guest identity (uid/gid 1000/1000) and
 * passes host ownership through.  hl.c models user namespaces instead:
 *   - --user UID[:GID] sets the process's current guest uid/gid
 *     (what getuid/geteuid/getresuid, the /proc status lines and
 *     getgroups report; default 1000/1000, the upstream behavior).
 *     It also
 *     implies a one-wide "self" entry mapping the invoking host user
 *     (captured at set() time) to that guest uid/gid.
 *   - --map-uid HOST:GUEST[:COUNT[:GUEST_COUNT]] / --map-gid add
 *     uid_map-style range entries (host/outer first; one COUNT
 *     widens both sides, two give per-side widths, so a range can
 *     map to a single uid/gid and back).
 * Translations are bidirectional; in an asymmetric entry the reverse
 * direction collapses to the range start.  First explicit entry wins,
 * then the self entry, then pass-through; (uid_t)-1 (chown "keep
 * owner") always passes through.  With a mapping active,
 * stat(2)/statx(2) ownership translates host -> guest, chown(2)
 * translates guest -> host, and a guest-root chown the non-root host
 * cannot perform is reported as succeeding (level-0 fake, cf. the
 * mknod fake). */
typedef struct {
    uint32_t host_start;
    uint32_t guest_start;
    uint32_t host_count;
    uint32_t guest_count;
} hl_id_map_t;

void     hl_id_set(uint32_t uid, uint32_t gid);
/* Did --user actually appear on the command line (implicit self
 * entry present)?  Distinct from hl_id_mapped(), which is true with
 * explicit map entries alone; only the former justifies a child
 * --user flag. */
int      hl_id_user_set(void);
int      hl_id_mapped(void);
uint32_t hl_id_guest_uid(void);
uint32_t hl_id_guest_gid(void);
int      hl_id_map_uid_add(uint32_t host_start, uint32_t guest_start,
                           uint32_t host_count, uint32_t guest_count);
int      hl_id_map_gid_add(uint32_t host_start, uint32_t guest_start,
                           uint32_t host_count, uint32_t guest_count);
uint32_t hl_id_host_to_guest_uid(uid_t host_uid);
uint32_t hl_id_host_to_guest_gid(gid_t host_gid);
uint32_t hl_id_guest_to_host_uid(uint32_t guest_uid);
uint32_t hl_id_guest_to_host_gid(uint32_t guest_gid);
/* Enumerate the explicit (non-self) map entries, for fork-child argv. */
int      hl_id_uid_map_count(void);
int      hl_id_uid_map_get(int i, hl_id_map_t *out);
int      hl_id_gid_map_count(void);
int      hl_id_gid_map_get(int i, hl_id_map_t *out);

/* ---------- Guest memory helpers (from guest.h, used by net module) ---------- */
/* These are already declared in guest.h but listed here for reference:
 *   void *guest_ptr(guest_t *g, uint64_t gva)
 *   int guest_read(guest_t *g, uint64_t gva, void *buf, size_t len)
 *   int guest_write(guest_t *g, uint64_t gva, const void *buf, size_t len)
 */

#endif /* SYSCALL_INTERNAL_H */
