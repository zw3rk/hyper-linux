/* syscall_poll.c — Poll/select/epoll syscall handlers for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * ppoll, pselect6, and epoll (emulated via macOS kqueue). All functions
 * are called from syscall_dispatch() in syscall.c.
 */
#include "syscall_poll.h"
#include "syscall.h"
#include "syscall_internal.h"
#include "syscall_signal.h"
#include "syscall_proc.h"  /* exit_group_requested */
#include "futex.h"         /* futex_interrupt_consume */
#include "guest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <time.h>
#include <sys/event.h>
#include <poll.h>

/* Global wakeup pipe: write end signals exit_group/futex_interrupt to
 * threads blocked in host poll/select/kevent. The read end is added to
 * every blocking wait with infinite timeout. */
int wakeup_pipe_rd = -1;
static int wakeup_pipe_wr = -1;

void wakeup_pipe_init(void) {
    int pipefd[2];
    if (pipe(pipefd) == 0) {
        fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
        fcntl(pipefd[1], F_SETFL, O_NONBLOCK);
        wakeup_pipe_rd = pipefd[0];
        wakeup_pipe_wr = pipefd[1];
    }
}

/* Threads currently parked in an infinite poll/select with the wake pipe in
 * their fd set. A wake must reach every one of them: the byte is a broadcast,
 * but the pipe is shared and each waiter re-evaluates its own readiness after
 * waking. Writing a single byte let the first thread to wake consume it and
 * re-sleep, stranding the thread the wake was actually meant for — with an
 * uninterruptible infinite wait that is a permanent hang. */
static _Atomic int poll_waiters;

void wakeup_pipe_signal(void) {
    if (wakeup_pipe_wr < 0) return;
    int n = atomic_load(&poll_waiters);
    if (n < 1) n = 1;
    if (n > 64) n = 64;          /* bounded; pipe buffer is 64 KiB */
    uint8_t bytes[64];
    memset(bytes, 1, (size_t)n);
    /* Non-blocking write end: a short write is fine, the waiters that miss
     * out re-check their own condition and the next signal tops it up. */
    write(wakeup_pipe_wr, bytes, (size_t)n);
}

/* Linux POLLNVAL (same numeric value on Darwin poll.h). */
#ifndef POLLNVAL
#define POLLNVAL 0x20
#endif

/* Spin diagnostic: rate-limited log when poll-family floods with no I/O. */
static _Atomic uint64_t poll_spin_calls;
static _Atomic uint64_t poll_spin_window_ns;
static struct timespec poll_spin_t0;
static int poll_spin_t0_set;
static int poll_spin_logged;

static void poll_spin_note(int productive) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!poll_spin_t0_set) {
        poll_spin_t0 = now;
        poll_spin_t0_set = 1;
        atomic_store(&poll_spin_calls, 0);
    }
    if (productive) {
        poll_spin_t0 = now;
        atomic_store(&poll_spin_calls, 0);
        poll_spin_logged = 0;
        return;
    }
    uint64_t n = atomic_fetch_add(&poll_spin_calls, 1) + 1;
    int64_t dt_ns = (int64_t)(now.tv_sec - poll_spin_t0.tv_sec) * 1000000000LL +
                    (int64_t)(now.tv_nsec - poll_spin_t0.tv_nsec);
    if (dt_ns < 250000000LL) /* 250 ms window */
        return;
    double rate = (double)n * 1e9 / (double)dt_ns;
    if (rate >= 10000.0 && !poll_spin_logged) {
        poll_spin_logged = 1;
        fprintf(stderr,
                "hl: poll-spin diagnostic: rate=%.0f/s calls=%llu window_ms=%.0f "
                "(zero productive I/O). Check guest zero-timeout loops, "
                "sub-ms truncation, POLLNVAL, or wake-pipe.\n",
                rate, (unsigned long long)n, dt_ns / 1e6);
        fflush(stderr);
    }
    /* Reset window to avoid permanent latch without progress */
    if (dt_ns > 1000000000LL) {
        poll_spin_t0 = now;
        atomic_store(&poll_spin_calls, 0);
        poll_spin_logged = 0;
    }
    (void)poll_spin_window_ns;
}

/* ---------- polling/select ---------- */

int64_t sys_ppoll(guest_t *g, uint64_t fds_gva, uint32_t nfds,
                  uint64_t timeout_gva, uint64_t sigmask_gva) {
    if (nfds > 256) return -LINUX_EINVAL;

    /* Read pollfd array from guest (layout is identical to macOS) */
    linux_pollfd_t guest_fds[256];
    if (nfds > 0) {
        if (guest_read(g, fds_gva, guest_fds, nfds * sizeof(linux_pollfd_t)) < 0)
            return -LINUX_EFAULT;
    }

    /* Translate guest FDs to host FDs.
     * Linux: gfd < 0 is ignored; gfd >= 0 but not open → POLLNVAL. */
    struct pollfd host_fds[257];
    int nval_count = 0;
    int ready_now_count = 0;   /* open fds with no host alias: always ready */
    for (uint32_t i = 0; i < nfds; i++) {
        int gfd = guest_fds[i].fd;
        host_fds[i].events = guest_fds[i].events;
        host_fds[i].revents = 0;
        guest_fds[i].revents = 0;
        if (gfd < 0) {
            host_fds[i].fd = -1; /* deliberately ignored */
        } else if (gfd >= FD_TABLE_SIZE || fd_table[gfd].type == FD_CLOSED) {
            host_fds[i].fd = -1;
            guest_fds[i].revents = (uint16_t)POLLNVAL;
            nval_count++;
        } else {
            host_fds[i].fd = fd_to_host(gfd);
            if (host_fds[i].fd < 0) {
                /* Open descriptor with no host alias — /dev/mixer is pure
                 * emulation and installs host_fd = -1. Linux reports a
                 * character device with no poll method as immediately
                 * ready. Reporting POLLNVAL here both lied about a valid
                 * fd and, via force_immediate below, turned the whole call
                 * into a 0-timeout busy loop for every other fd in it. */
                host_fds[i].fd = -1;
                guest_fds[i].revents =
                    (uint16_t)(guest_fds[i].events & (POLLIN | POLLOUT));
                if (guest_fds[i].revents != 0)
                    ready_now_count++;
            }
        }
    }

    /* Log fd types for shutdown diagnostics (verbose only) */
    if (hl_verbose && timeout_gva == 0) {
        fprintf(stderr, "hl: ppoll: nfds=%u infinite timeout, fds=[", nfds);
        for (uint32_t i = 0; i < nfds && i < 8; i++) {
            int gfd = guest_fds[i].fd;
            const char *type = "?";
            if (gfd >= 0 && gfd < FD_TABLE_SIZE) {
                switch (fd_table[gfd].type) {
                case FD_EVENTFD: type = "efd"; break;
                case FD_TIMERFD: type = "tfd"; break;
                case FD_EPOLL:   type = "epoll"; break;
                case FD_SIGNALFD: type = "sfd"; break;
                default: type = "fd"; break;
                }
            }
            fprintf(stderr, "%s%d(%s→%d)", i?",":"", gfd, type,
                    host_fds[i].fd);
        }
        fprintf(stderr, "]\n");
    }

    /* Convert timeout (compute in int64_t to avoid overflow, clamp to INT_MAX).
     * Sub-millisecond positive timeouts must not become 0 (busy poll). */
    int timeout_ms = -1;  /* Infinite by default */
    if (timeout_gva != 0) {
        linux_timespec_t lts;
        if (guest_read(g, timeout_gva, &lts, sizeof(lts)) < 0)
            return -LINUX_EFAULT;
        /* Linux returns EINVAL for negative timeout values */
        if (lts.tv_sec < 0 || lts.tv_nsec < 0 || lts.tv_nsec >= 1000000000LL)
            return -LINUX_EINVAL;
        /* Guard against overflow: tv_sec * 1000 can exceed INT64_MAX */
        int64_t ms64;
        if (lts.tv_sec > INT64_MAX / 1000)
            ms64 = INT_MAX;
        else
            ms64 = lts.tv_sec * (int64_t)1000 + lts.tv_nsec / 1000000;
        /* 0 < timeout < 1ms → wait 1ms, not immediate return */
        if (ms64 == 0 && (lts.tv_sec > 0 || lts.tv_nsec > 0))
            ms64 = 1;
        timeout_ms = (ms64 > INT_MAX) ? INT_MAX : (int)ms64;
    }

    /* Atomically install signal mask for the duration of the poll */
    uint64_t saved_mask = 0;
    int mask_installed = 0;
    if (sigmask_gva != 0) {
        uint64_t new_mask;
        if (guest_read(g, sigmask_gva, &new_mask, sizeof(new_mask)) == 0) {
            saved_mask = signal_save_blocked();
            signal_set_blocked(new_mask);
            mask_installed = 1;
        }
    }

    /* For indefinite polls, add the wakeup pipe so exit_group can
     * interrupt threads blocked in host poll(). With a solid wake path,
     * use true infinite host timeout (-1). */
    int added_wakeup = 0;
    if (wakeup_pipe_rd >= 0) {
        host_fds[nfds].fd = wakeup_pipe_rd;
        host_fds[nfds].events = POLLIN;
        host_fds[nfds].revents = 0;
        added_wakeup = 1;
    }

    int ret;
    /* Linux: closed/invalid fds already have POLLNVAL ready → return
     * without waiting. Sample valid host fds once (timeout 0). Never
     * enter the infinite-retry path when nval_count > 0. */
    int force_immediate = (nval_count > 0 || ready_now_count > 0);
    int host_timeout = timeout_ms;
    if (force_immediate)
        host_timeout = 0;
    else if (timeout_ms < 0)
        host_timeout = added_wakeup ? -1 : 200; /* fallback if no wake pipe */

    /* Sample before blocking: only a change while we were parked counts. */
    uint64_t irq_epoch = futex_interrupt_epoch();
    /* A wake that leaves nothing for the guest must surface as EINTR, not
     * as 0 (which poll(2) forbids for an indefinite wait) and not as an
     * internal retry: hl delivers pending signals when a syscall returns to
     * the guest, so looping here swallowed directed signals entirely. */
    int pure_wake = 0;
    int retry_wake;
    struct timespec deadline = {0};
    if (host_timeout > 0) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += host_timeout / 1000;
        deadline.tv_nsec += (host_timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    if (added_wakeup) atomic_fetch_add(&poll_waiters, 1);
    do {
        retry_wake = 0;
        if (!force_immediate && signal_interrupt_pending()) {
            ret = -1;
            errno = EINTR;
            break;
        }
        ret = poll(host_fds, nfds + added_wakeup, host_timeout);
        int wait_errno = errno;
        if (timeout_ms > 0 && !force_immediate) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t remaining = (deadline.tv_sec - now.tv_sec) * 1000000000LL +
                                deadline.tv_nsec - now.tv_nsec;
            host_timeout = remaining > 0 ? (int)((remaining + 999999) / 1000000) : 0;
        }
        errno = wait_errno;

        /* Check for exit_group / futex_interrupt after waking */
        if (atomic_load(&exit_group_requested) ||
            futex_interrupt_epoch() != irq_epoch) {
            ret = -1;
            errno = EINTR;
            break;
        }

        /* Consume our share of the broadcast and hide it from the guest —
         * inside the loop, because a wake that leaves nothing for the guest
         * must NOT end an indefinite poll. Returning 0 there both violates
         * poll(2) and leaves the caller spinning: every unconsumed byte in
         * the shared pipe made the next infinite poll return immediately. */
        if (added_wakeup && ret > 0 && (host_fds[nfds].revents & POLLIN)) {
            uint8_t drain;
            (void)read(wakeup_pipe_rd, &drain, 1);
            host_fds[nfds].revents = 0;
            /* Drain unconditionally, but only convert to EINTR when there is
             * nothing guest-visible. When force_immediate holds (a closed fd
             * pre-set POLLNVAL, or an always-ready device like /dev/mixer),
             * fall through to the writeback so those results reach the guest
             * instead of being swallowed as a spurious EINTR. */
            --ret;
            if (ret == 0 && !force_immediate) {
                if (signal_interrupt_pending()) {
                    pure_wake = 1;
                    break;
                }
                retry_wake = timeout_ms < 0 || host_timeout > 0;
            }
        }

        /* Only retry a sliced infinite wait that has no wake pipe. */
    } while ((ret == 0 && timeout_ms < 0 && !added_wakeup && !force_immediate) ||
             retry_wake ||
             (ret < 0 && errno == EINTR && !signal_interrupt_pending() &&
              !atomic_load(&exit_group_requested)));

    int saved_errno = errno;
    if (added_wakeup) atomic_fetch_sub(&poll_waiters, 1);

    if (pure_wake) {
        if (mask_installed) signal_finish_wait_mask(saved_mask, 1);
        return -LINUX_EINTR;
    }

    /* Restore original signal mask */
    if (mask_installed)
        signal_finish_wait_mask(saved_mask, ret < 0 && saved_errno == EINTR);

    if (ret < 0) { errno = saved_errno; return linux_errno(); }

    /* Write back revents: keep POLLNVAL pre-sets; copy host revents otherwise. */
    int ready_count = 0;
    for (uint32_t i = 0; i < nfds; i++) {
        /* Pre-set revents (POLLNVAL for a closed fd, or the always-ready
         * result for a host-alias-less device) must survive the copy. */
        if (guest_fds[i].revents != 0) {
            ready_count++;
            continue;
        }
        uint16_t rev = host_fds[i].revents;
        guest_fds[i].revents = rev;
        if (rev != 0)
            ready_count++;
    }
    if (nfds > 0) {
        if (guest_write(g, fds_gva, guest_fds, nfds * sizeof(linux_pollfd_t)) < 0)
            return -LINUX_EFAULT;
    }

    int64_t out = (int64_t)ready_count;
    if (out == 0 && ret > 0)
        out = (int64_t)ret + nval_count;
    else if (nval_count > 0 && out < nval_count)
        out = (int64_t)ready_count; /* already includes POLLNVAL */
    /* Productive if any guest fd is ready (incl. POLLNVAL) or ret > 0 */
    poll_spin_note(out > 0 || timeout_ms != 0);
    return out;
}

int64_t sys_pselect6(guest_t *g, int nfds, uint64_t readfds_gva,
                     uint64_t writefds_gva, uint64_t exceptfds_gva,
                     uint64_t timeout_gva, uint64_t sigmask_gva) {
    /* pselect6 atomically sets the signal mask during the wait, then
     * restores it. The sixth argument is a pointer to a struct:
     *   { const sigset_t *ss; size_t ss_len; }   */
    if (nfds < 0 || nfds > FD_SETSIZE) return -LINUX_EINVAL;

    fd_set read_set, write_set, except_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    FD_ZERO(&except_set);

    int max_host_fd = -1;

    /* Open descriptors with no host alias (e.g. /dev/mixer) are always
     * ready, like a Linux char device with no poll method. Track them here
     * so they can be OR'd into the result sets; previously they made the
     * whole call fail with EBADF, poisoning every other fd in it. */
    uint64_t always_r[FD_TABLE_SIZE / 64] = {0};
    uint64_t always_w[FD_TABLE_SIZE / 64] = {0};
    int always_count = 0;

    /* Translate fd_sets from guest. Linux fd_set uses unsigned long bitmask.
     * FD_TABLE_SIZE=1024 → max 16 uint64_t words (128 bytes). */
    if (readfds_gva || writefds_gva || exceptfds_gva) {
        uint64_t rbits[FD_TABLE_SIZE / 64] = {0};
        uint64_t wbits[FD_TABLE_SIZE / 64] = {0};
        uint64_t ebits[FD_TABLE_SIZE / 64] = {0};
        size_t bitmask_bytes = (size_t)((nfds + 63) / 64) * 8;
        if (readfds_gva && guest_read(g, readfds_gva, rbits, bitmask_bytes) < 0)
            return -LINUX_EFAULT;
        if (writefds_gva && guest_read(g, writefds_gva, wbits, bitmask_bytes) < 0)
            return -LINUX_EFAULT;
        if (exceptfds_gva && guest_read(g, exceptfds_gva, ebits, bitmask_bytes) < 0)
            return -LINUX_EFAULT;

        for (int i = 0; i < nfds; i++) {
            int in_set = 0;
            if (rbits[i / 64] & (1ULL << (i % 64))) in_set = 1;
            if (wbits[i / 64] & (1ULL << (i % 64))) in_set = 1;
            if (ebits[i / 64] & (1ULL << (i % 64))) in_set = 1;
            if (!in_set) continue;

            /* Linux: invalid fd in select set → EBADF */
            if (i >= FD_TABLE_SIZE || fd_table[i].type == FD_CLOSED)
                return -LINUX_EBADF;

            int host_fd = fd_to_host(i);
            if (host_fd < 0) {
                /* Valid fd, no host alias: report ready rather than
                 * failing the entire select with EBADF. */
                if (rbits[i / 64] & (1ULL << (i % 64))) {
                    always_r[i / 64] |= (1ULL << (i % 64));
                    always_count++;
                }
                if (wbits[i / 64] & (1ULL << (i % 64))) {
                    always_w[i / 64] |= (1ULL << (i % 64));
                    always_count++;
                }
                continue;
            }
            /* Guard against host fds exceeding FD_SETSIZE (macOS stack
             * buffer overflow if the host fd number is >= FD_SETSIZE). */
            if (host_fd >= FD_SETSIZE) continue;
            if (host_fd > max_host_fd) max_host_fd = host_fd;

            if (rbits[i / 64] & (1ULL << (i % 64)))
                FD_SET(host_fd, &read_set);
            if (wbits[i / 64] & (1ULL << (i % 64)))
                FD_SET(host_fd, &write_set);
            if (ebits[i / 64] & (1ULL << (i % 64)))
                FD_SET(host_fd, &except_set);
        }
    }

    int has_timeout = (timeout_gva != 0);
    struct timespec ts;
    if (has_timeout) {
        linux_timespec_t lts;
        if (guest_read(g, timeout_gva, &lts, sizeof(lts)) < 0)
            return -LINUX_EFAULT;
        /* Linux returns EINVAL for negative or out-of-range timeout values */
        if (lts.tv_sec < 0 || lts.tv_nsec < 0 || lts.tv_nsec >= 1000000000LL)
            return -LINUX_EINVAL;
        ts.tv_sec = lts.tv_sec;
        ts.tv_nsec = lts.tv_nsec;
        /* Sub-ms positive timeout: ensure at least 1ms equivalent via nsec */
        if (ts.tv_sec == 0 && ts.tv_nsec > 0 && ts.tv_nsec < 1000000L)
            ts.tv_nsec = 1000000L;
    }

    /* Apply signal mask atomically around the select.
     * Linux pselect6 arg6 points to { sigset_t *ss; size_t ss_len }.
     * Save the current blocked mask, apply the new one, do the select,
     * then restore the original mask. */
    uint64_t saved_blocked = 0;
    int mask_applied = 0;
    if (sigmask_gva) {
        struct { uint64_t ss; uint64_t ss_len; } ssarg;
        if (guest_read(g, sigmask_gva, &ssarg, sizeof(ssarg)) == 0
            && ssarg.ss != 0 && ssarg.ss_len == 8) {
            uint64_t new_mask;
            if (guest_read(g, ssarg.ss, &new_mask, 8) == 0) {
                saved_blocked = signal_save_blocked();
                signal_set_blocked(new_mask);
                mask_applied = 1;
            }
        }
    }

    /* For indefinite selects, add the wakeup pipe and wait forever on
     * the host (interrupted by wake pipe / exit_group). */
    int added_wakeup = 0;
    if (wakeup_pipe_rd >= 0) {
        FD_SET(wakeup_pipe_rd, &read_set);
        if (wakeup_pipe_rd > max_host_fd) max_host_fd = wakeup_pipe_rd;
        added_wakeup = 1;
    }

    /* Fallback 200ms only when infinite and no wake pipe available. */
    struct timespec poll_ts = { .tv_sec = 0, .tv_nsec = 200000000L };

    /* Save fd_sets — pselect modifies them in-place to indicate ready fds.
     * Without saving/restoring, a sliced infinite retry would corrupt sets. */
    /* Saved unconditionally: the wake-pipe path now loops too (a pure wake
     * must not end an indefinite select), and pselect clears every bit that
     * is not ready — so reusing the modified sets on the next pass silently
     * dropped the caller's fds and waited forever on nothing. */
    fd_set saved_read = read_set, saved_write = write_set,
           saved_except = except_set;
    uint64_t irq_epoch = futex_interrupt_epoch();
    if (added_wakeup) atomic_fetch_add(&poll_waiters, 1);

    int ret;
    int pure_wake = 0;   /* see the note in sys_ppoll */
    int first_pass = 1;
    int retry_wake;
    struct timespec started;
    do {
        retry_wake = 0;
        if (!first_pass) {
            read_set   = saved_read;
            write_set  = saved_write;
            except_set = saved_except;
        }
        first_pass = 0;

        const struct timespec *pts;
        static const struct timespec zero_ts = { .tv_sec = 0, .tv_nsec = 0 };
        if (always_count > 0)
            pts = &zero_ts;  /* something is already ready: sample, don't block */
        else if (has_timeout)
            pts = &ts;
        else if (added_wakeup)
            pts = NULL; /* infinite */
        else
            pts = &poll_ts;

        if (always_count == 0 && signal_interrupt_pending()) {
            ret = -1;
            errno = EINTR;
            break;
        }
        if (has_timeout)
            clock_gettime(CLOCK_MONOTONIC, &started);
        ret = pselect(max_host_fd + 1,
                      (readfds_gva || added_wakeup) ? &read_set : NULL,
                      writefds_gva ? &write_set : NULL,
                      exceptfds_gva ? &except_set : NULL,
                      pts, NULL);
        int wait_errno = errno;

        if (has_timeout) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            time_t sec = now.tv_sec - started.tv_sec;
            long nsec = now.tv_nsec - started.tv_nsec;
            if (nsec < 0) { sec--; nsec += 1000000000L; }
            if (sec > ts.tv_sec || (sec == ts.tv_sec && nsec >= ts.tv_nsec)) {
                ts.tv_sec = 0;
                ts.tv_nsec = 0;
            } else {
                ts.tv_sec -= sec;
                ts.tv_nsec -= nsec;
                if (ts.tv_nsec < 0) { ts.tv_sec--; ts.tv_nsec += 1000000000L; }
            }
        }
        errno = wait_errno;
        if (atomic_load(&exit_group_requested) ||
            futex_interrupt_epoch() != irq_epoch) {
            ret = -1;
            errno = EINTR;
            break;
        }

        /* Drain our share of the broadcast and hide it from the guest —
         * inside the loop, so a wake that leaves nothing ready does not end
         * an indefinite select with a bogus 0. */
        if (added_wakeup && ret > 0 && FD_ISSET(wakeup_pipe_rd, &read_set)) {
            uint8_t drain;
            (void)read(wakeup_pipe_rd, &drain, 1);
            FD_CLR(wakeup_pipe_rd, &read_set);
            /* Drain unconditionally; only EINTR when nothing is guest-visible.
             * always_count > 0 means a pre-ready fd is already set, so fall
             * through to the set writeback (which reports ret + always_count)
             * rather than swallowing it as EINTR. */
            --ret;
            if (ret == 0 && always_count == 0) {
                if (signal_interrupt_pending()) {
                    pure_wake = 1;
                    break;
                }
                retry_wake = !has_timeout || ts.tv_sec || ts.tv_nsec;
            }
        }
    } while ((ret == 0 && !has_timeout && !added_wakeup && always_count == 0) ||
             retry_wake ||
             (ret < 0 && errno == EINTR && !signal_interrupt_pending() &&
              !atomic_load(&exit_group_requested)));

    int save_errno = errno;
    if (added_wakeup) atomic_fetch_sub(&poll_waiters, 1);

    if (pure_wake) {
        if (mask_applied) signal_finish_wait_mask(saved_blocked, 1);
        return -LINUX_EINTR;
    }

    /* Restore original signal mask */
    if (mask_applied)
        signal_finish_wait_mask(saved_blocked, ret < 0 && save_errno == EINTR);

    if (ret < 0) { errno = save_errno; return linux_errno(); }

    /* Write back result fd_sets (zero then set bits for matching fds) */
    if (readfds_gva || writefds_gva || exceptfds_gva) {
        uint64_t rbits[FD_TABLE_SIZE / 64] = {0};
        uint64_t wbits[FD_TABLE_SIZE / 64] = {0};
        uint64_t ebits[FD_TABLE_SIZE / 64] = {0};
        for (int i = 0; i < nfds; i++) {
            /* Host-alias-less fds were never handed to select(); fold their
             * always-ready result back in here. */
            rbits[i / 64] |= always_r[i / 64];
            wbits[i / 64] |= always_w[i / 64];
            int host_fd = fd_to_host(i);
            if (host_fd < 0) continue;
            if (host_fd >= FD_SETSIZE) continue;  /* Must match setup loop guard */
            if (readfds_gva && FD_ISSET(host_fd, &read_set))
                rbits[i / 64] |= (1ULL << (i % 64));
            if (writefds_gva && FD_ISSET(host_fd, &write_set))
                wbits[i / 64] |= (1ULL << (i % 64));
            if (exceptfds_gva && FD_ISSET(host_fd, &except_set))
                ebits[i / 64] |= (1ULL << (i % 64));
        }
        int bytes = ((nfds + 63) / 64) * 8;
        if (readfds_gva && guest_write(g, readfds_gva, rbits, bytes) < 0)
            return -LINUX_EFAULT;
        if (writefds_gva && guest_write(g, writefds_gva, wbits, bytes) < 0)
            return -LINUX_EFAULT;
        if (exceptfds_gva && guest_write(g, exceptfds_gva, ebits, bytes) < 0)
            return -LINUX_EFAULT;
    }

    return ret + always_count;
}

/* ================================================================
 * epoll emulation via kqueue
 *
 * Linux epoll is emulated using macOS kqueue. Each epoll_create1()
 * creates a kqueue fd. epoll_ctl translates to kevent() calls.
 * epoll_pwait translates to kevent() with timeout.
 *
 * Limitations:
 *   - EPOLLEXCLUSIVE not supported (rare, for load balancing)
 *   - epoll_data is stored in a per-process registration table
 *     indexed by guest fd (one epoll registration per fd)
 * ================================================================ */

/* Linux EPOLL constants */
#define LINUX_EPOLLIN      0x001
#define LINUX_EPOLLOUT     0x004
#define LINUX_EPOLLERR     0x008
#define LINUX_EPOLLHUP     0x010
#define LINUX_EPOLLRDHUP   0x2000
#define LINUX_EPOLLET      (1U << 31)
#define LINUX_EPOLLONESHOT (1U << 30)

/* Linux epoll_ctl operations */
#define LINUX_EPOLL_CTL_ADD 1
#define LINUX_EPOLL_CTL_DEL 2
#define LINUX_EPOLL_CTL_MOD 3

/* Linux EPOLL_CLOEXEC = O_CLOEXEC = 0x80000 on aarch64 */
#define LINUX_EPOLL_CLOEXEC 0x80000

/* Linux epoll_event on aarch64 (NOT packed — 16 bytes with padding) */
typedef struct {
    uint32_t events;
    uint32_t _pad;
    uint64_t data;
} linux_epoll_event_t;

/* Per-fd registration entry within an epoll instance. */
typedef struct {
    uint32_t events;        /* Registered EPOLL* events mask */
    uint64_t data;          /* User data to return in epoll_wait */
    int      active;        /* 1 if registered in this instance */
    int      oneshot_armed; /* 1 if EPOLLONESHOT and event already fired,
                             * waiting for EPOLL_CTL_MOD re-arm.
                             * kqueue removed the event, so we prevent
                             * reporting but allow MOD. */
} epoll_reg_t;

/* Per-epoll-instance data, stored in fd_table[epfd].dir. Each instance
 * has its own registration table so multiple epoll instances watching
 * the same FD don't overwrite each other's user data. */
typedef struct {
    epoll_reg_t regs[FD_TABLE_SIZE];
} epoll_instance_t;

static int64_t epoll_add_filters(int kq_fd, int guest_fd, int host_fd,
                                 uint32_t events) {
    struct kevent changes[2];
    int nchanges = 0;
    uint16_t kflags = EV_ADD;
    if (events & LINUX_EPOLLET) kflags |= EV_CLEAR;
    if (events & LINUX_EPOLLONESHOT) kflags |= EV_ONESHOT;

    void *udata = (void *)(uintptr_t)guest_fd;
    if (events & (LINUX_EPOLLIN | LINUX_EPOLLRDHUP)) {
        EV_SET(&changes[nchanges], host_fd, EVFILT_READ,
               kflags, 0, 0, udata);
        nchanges++;
    }
    if (events & LINUX_EPOLLOUT) {
        EV_SET(&changes[nchanges], host_fd, EVFILT_WRITE,
               kflags, 0, 0, udata);
        nchanges++;
    }

    if (nchanges > 0 && kevent(kq_fd, changes, nchanges, NULL, 0, NULL) < 0)
        return linux_errno();
    return 0;
}

int64_t sys_epoll_create1(int flags) {
    int kq = kqueue();
    if (kq < 0) return linux_errno();

    if (flags & LINUX_EPOLL_CLOEXEC)
        fcntl(kq, F_SETFD, FD_CLOEXEC);

    /* Allocate per-instance registration table */
    epoll_instance_t *inst = calloc(1, sizeof(epoll_instance_t));
    if (!inst) { close(kq); return -LINUX_ENOMEM; }

    int gfd = fd_alloc(FD_EPOLL, kq);
    if (gfd < 0) { free(inst); close(kq); return -LINUX_EMFILE; }

    fd_table[gfd].dir = inst;
    int lflags = 0;
    if (flags & LINUX_EPOLL_CLOEXEC) lflags |= LINUX_O_CLOEXEC;
    fd_table[gfd].linux_flags = lflags;

    return gfd;
}

int64_t sys_epoll_ctl(guest_t *g, int epfd, int op, int fd,
                       uint64_t event_gva) {
    /* Linux returns EINVAL when trying to add an epoll fd to itself */
    if (fd == epfd) return -LINUX_EINVAL;

    int kq_fd = fd_to_host(epfd);
    if (kq_fd < 0) return -LINUX_EBADF;
    if (fd_table[epfd].type != FD_EPOLL) return -LINUX_EINVAL;

    epoll_instance_t *inst = (epoll_instance_t *)fd_table[epfd].dir;
    if (!inst) return -LINUX_EINVAL;

    int host_fd = fd_to_host(fd);
    if (host_fd < 0) return -LINUX_EBADF;

    epoll_reg_t *reg = &inst->regs[fd];

    if (op == LINUX_EPOLL_CTL_DEL) {
        /* Linux returns ENOENT when removing an unregistered fd */
        if (!reg->active) return -LINUX_ENOENT;

        /* Remove all filters for this fd. EPOLLRDHUP alone registers
         * EVFILT_READ (see ADD path), so check both EPOLLIN and EPOLLRDHUP. */
        struct kevent changes[2];
        int nchanges = 0;
        {
            if (reg->events & (LINUX_EPOLLIN | LINUX_EPOLLRDHUP)) {
                EV_SET(&changes[nchanges], host_fd, EVFILT_READ,
                       EV_DELETE, 0, 0, NULL);
                nchanges++;
            }
            if (reg->events & LINUX_EPOLLOUT) {
                EV_SET(&changes[nchanges], host_fd, EVFILT_WRITE,
                       EV_DELETE, 0, 0, NULL);
                nchanges++;
            }
            /* Ignore errors from EV_DELETE (fd might already be closed) */
            kevent(kq_fd, changes, nchanges, NULL, 0, NULL);
            reg->active = 0;
            reg->oneshot_armed = 0; /* Clear stale state for potential re-add */
        }
        return 0;
    }

    /* Linux semantics: ADD fails with EEXIST if already registered;
     * MOD fails with ENOENT if not registered. Note: oneshot_armed registrations
     * (EPOLLONESHOT fired, waiting for re-arm) are still valid for MOD. */
    if (op == LINUX_EPOLL_CTL_ADD && reg->active) return -LINUX_EEXIST;
    if (op == LINUX_EPOLL_CTL_MOD && !reg->active && !reg->oneshot_armed)
        return -LINUX_ENOENT;

    /* ADD or MOD: read the epoll_event from guest */
    linux_epoll_event_t ev;
    if (guest_read(g, event_gva, &ev, sizeof(ev)) < 0)
        return -LINUX_EFAULT;

    /* For MOD, remove old registrations first if they exist in kqueue.
     * EPOLLRDHUP alone registers EVFILT_READ (see ADD path), so check
     * both EPOLLIN and EPOLLRDHUP — same logic as CTL_DEL.
     * Skip deletion if oneshot_armed (kqueue already removed it). */
    if (op == LINUX_EPOLL_CTL_MOD && reg->active && !reg->oneshot_armed) {
        struct kevent del[2];
        int ndel = 0;
        if (reg->events & (LINUX_EPOLLIN | LINUX_EPOLLRDHUP)) {
            EV_SET(&del[ndel], host_fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
            ndel++;
        }
        if (reg->events & LINUX_EPOLLOUT) {
            EV_SET(&del[ndel], host_fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
            ndel++;
        }
        kevent(kq_fd, del, ndel, NULL, 0, NULL);
    }

    int64_t add_result = epoll_add_filters(kq_fd, fd, host_fd, ev.events);
    if (add_result < 0) return add_result;

    /* Store registration data in per-instance table.
     * Clear oneshot_armed when MOD successfully re-arms. */
    reg->events = ev.events;
    reg->data = ev.data;
    reg->active = 1;
    reg->oneshot_armed = 0;

    return 0;
}

int hl_epoll_fork_export(int epfd, hl_epoll_fork_reg_t *out, int max_regs) {
    if (epfd < 0 || epfd >= FD_TABLE_SIZE || max_regs < 0)
        return -1;
    if (fd_table[epfd].type != FD_EPOLL || !fd_table[epfd].dir)
        return -1;

    epoll_instance_t *inst = (epoll_instance_t *)fd_table[epfd].dir;
    int count = 0;
    for (int fd = 0; fd < FD_TABLE_SIZE; fd++) {
        epoll_reg_t *reg = &inst->regs[fd];
        if (!reg->active) continue;
        if (count >= max_regs || !out) return -1;
        out[count++] = (hl_epoll_fork_reg_t){
            .guest_fd = fd,
            .events = reg->events,
            .data = reg->data,
            .oneshot_fired = (uint32_t)reg->oneshot_armed,
        };
    }
    return count;
}

int hl_epoll_fork_import(int epfd, const hl_epoll_fork_reg_t *regs,
                         int num_regs) {
    if (epfd < 0 || epfd >= FD_TABLE_SIZE || num_regs < 0 ||
        num_regs > FD_TABLE_SIZE || (num_regs > 0 && !regs))
        return -1;

    int linux_flags = fd_table[epfd].linux_flags;
    int kq = kqueue();
    if (kq < 0) return -1;
    if (linux_flags & LINUX_O_CLOEXEC)
        (void)fcntl(kq, F_SETFD, FD_CLOEXEC);

    epoll_instance_t *inst = calloc(1, sizeof(*inst));
    if (!inst) {
        close(kq);
        return -1;
    }
    if (fd_alloc_at(epfd, FD_EPOLL, kq) < 0) {
        free(inst);
        close(kq);
        return -1;
    }
    fd_table[epfd].dir = inst;
    fd_table[epfd].linux_flags = linux_flags;

    for (int i = 0; i < num_regs; i++) {
        int fd = regs[i].guest_fd;
        if (fd < 0 || fd >= FD_TABLE_SIZE || fd == epfd)
            return -1;
        int host_fd = fd_to_host(fd);
        if (host_fd < 0) return -1;

        epoll_reg_t *reg = &inst->regs[fd];
        if (reg->active) return -1;
        reg->events = regs[i].events;
        reg->data = regs[i].data;
        reg->active = 1;
        reg->oneshot_armed = regs[i].oneshot_fired != 0;

        /* EV_ONESHOT removes the host filter after delivery.  Preserve that
         * fired-but-still-registered state and let EPOLL_CTL_MOD re-arm it. */
        if (!reg->oneshot_armed &&
            epoll_add_filters(kq, fd, host_fd, reg->events) < 0)
            return -1;
    }
    return 0;
}

int64_t sys_epoll_pwait(guest_t *g, int epfd, uint64_t events_gva,
                         int maxevents, int timeout_ms,
                         uint64_t sigmask_gva) {
    int kq_fd = fd_to_host(epfd);
    if (kq_fd < 0) return -LINUX_EBADF;
    if (fd_table[epfd].type != FD_EPOLL) return -LINUX_EINVAL;
    if (maxevents <= 0) return -LINUX_EINVAL;

    epoll_instance_t *inst = (epoll_instance_t *)fd_table[epfd].dir;
    if (!inst) return -LINUX_EINVAL;

    /* Atomically install signal mask for the duration of the wait */
    uint64_t saved_mask = 0;
    int mask_installed = 0;
    if (sigmask_gva != 0) {
        uint64_t new_mask;
        if (guest_read(g, sigmask_gva, &new_mask, sizeof(new_mask)) == 0) {
            saved_mask = signal_save_blocked();
            signal_set_blocked(new_mask);
            mask_installed = 1;
        }
    }

    /* Convert timeout */
    int has_timeout = (timeout_ms >= 0);
    struct timespec ts;
    if (has_timeout) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
    }

    /* For indefinite waits, register the wakeup pipe with the kqueue
     * so exit_group can interrupt threads blocked in kevent(). */
    int added_wakeup = 0;
    if (!has_timeout && wakeup_pipe_rd >= 0) {
        struct kevent wake_ev;
        EV_SET(&wake_ev, wakeup_pipe_rd, EVFILT_READ, EV_ADD | EV_ONESHOT,
               0, 0, (void *)(uintptr_t)-1);
        kevent(kq_fd, &wake_ev, 1, NULL, 0, NULL);
        added_wakeup = 1;
    }

    /* Collect kqueue events. For indefinite waits, use a short timeout
     * and loop so exit_group can interrupt. Cap maxevents before multiply
     * to avoid signed integer overflow when maxevents is very large. */
    if (maxevents > 128) maxevents = 128;
    int cap = maxevents * 2; /* Each epoll fd can produce 2 kevents */
    if (cap > 256) cap = 256;
    /* Reserve one slot for the wakeup pipe event */
    if (added_wakeup && cap < 256) cap++;
    struct kevent kevents[256];

    struct timespec poll_ts = { .tv_sec = 0, .tv_nsec = 200000000L }; /* 200ms */
    int nready;
    /* Count this thread as a waiter. epoll never did, so wakeup_pipe_signal
     * sized its broadcast from the poll/select waiters alone and wrote too
     * few bytes: threads parked here simply missed the wake. */
    uint64_t irq_epoch = futex_interrupt_epoch();
    int pure_wake = 0;   /* see the note in sys_ppoll */
    if (added_wakeup) atomic_fetch_add(&poll_waiters, 1);
    do {
        nready = kevent(kq_fd, NULL, 0, kevents, cap,
                        has_timeout ? &ts : &poll_ts);

        if (atomic_load(&exit_group_requested) ||
            futex_interrupt_epoch() != irq_epoch) {
            nready = -1;
            errno = EINTR;
            break;
        }

        /* Take the wake event out of the result set, and consume exactly
         * one byte — and only if it actually fired. The old code drained
         * unconditionally on every return, stealing wakes meant for other
         * threads on the shared pipe. */
        if (added_wakeup && nready > 0) {
            int woke = 0;
            for (int i = 0; i < nready; i++) {
                if ((uintptr_t)kevents[i].udata == (uintptr_t)-1) {
                    woke = 1;
                    kevents[i] = kevents[nready - 1];
                    nready--;
                    i--;
                }
            }
            if (woke) {
                uint8_t drain;
                (void)read(wakeup_pipe_rd, &drain, 1);
                if (nready == 0) { pure_wake = 1; break; }
            }
        }
    } while (nready == 0 && !has_timeout);
    if (added_wakeup) atomic_fetch_sub(&poll_waiters, 1);

    int saved_errno = errno;

    if (added_wakeup) {
        struct kevent del_ev;
        EV_SET(&del_ev, wakeup_pipe_rd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        kevent(kq_fd, &del_ev, 1, NULL, 0, NULL);
    }

    if (pure_wake) {
        if (mask_installed) signal_restore_blocked(saved_mask);
        return -LINUX_EINTR;
    }

    /* Restore original signal mask after the blocking wait */
    if (mask_installed)
        signal_restore_blocked(saved_mask);

    if (nready < 0) { errno = saved_errno; return linux_errno(); }

    /* Merge kevent results into epoll_event results. Multiple kevents
     * for the same fd (READ + WRITE) merge into one epoll_event.
     * Use guest FD (not user data) as the merge key — two different
     * FDs could legitimately share the same epoll_data value. */
    linux_epoll_event_t out[256];
    int out_gfds[256];  /* Parallel array tracking which guest FD each entry is for */
    int nout = 0;

    for (int i = 0; i < nready && nout < maxevents; i++) {
        int gfd = (int)(uintptr_t)kevents[i].udata;
        if (gfd < 0 || gfd >= FD_TABLE_SIZE || !inst->regs[gfd].active)
            continue;

        epoll_reg_t *reg = &inst->regs[gfd];

        /* Check if we already have an entry for this guest fd */
        int merged = 0;
        for (int j = 0; j < nout; j++) {
            if (out_gfds[j] == gfd) {
                /* Same fd — merge events */
                if (kevents[i].filter == EVFILT_READ)
                    out[j].events |= LINUX_EPOLLIN;
                if (kevents[i].filter == EVFILT_WRITE)
                    out[j].events |= LINUX_EPOLLOUT;
                if (kevents[i].flags & EV_EOF) {
                    out[j].events |= LINUX_EPOLLHUP;
                    if (kevents[i].filter == EVFILT_READ &&
                        (reg->events & LINUX_EPOLLRDHUP))
                        out[j].events |= LINUX_EPOLLRDHUP;
                }
                if (kevents[i].flags & EV_ERROR)
                    out[j].events |= LINUX_EPOLLERR;
                merged = 1;
                break;
            }
        }

        if (!merged) {
            out_gfds[nout] = gfd;
            out[nout].events = 0;
            out[nout]._pad = 0;
            out[nout].data = reg->data;
            if (kevents[i].filter == EVFILT_READ)
                out[nout].events |= LINUX_EPOLLIN;
            if (kevents[i].filter == EVFILT_WRITE)
                out[nout].events |= LINUX_EPOLLOUT;
            if (kevents[i].flags & EV_EOF) {
                out[nout].events |= LINUX_EPOLLHUP;
                if (kevents[i].filter == EVFILT_READ &&
                    (reg->events & LINUX_EPOLLRDHUP))
                    out[nout].events |= LINUX_EPOLLRDHUP;
            }
            if (kevents[i].flags & EV_ERROR)
                out[nout].events |= LINUX_EPOLLERR;
            nout++;
        }
    }

    /* Mark EPOLLONESHOT FDs as armed (fired but waiting for MOD re-arm).
     * kqueue already removed the event (EV_ONESHOT), so we mark the
     * registration as oneshot_armed to allow MOD but prevent further
     * event reporting until re-armed. */
    for (int i = 0; i < nout; i++) {
        int gfd = out_gfds[i];
        if (gfd >= 0 && gfd < FD_TABLE_SIZE && inst->regs[gfd].active) {
            if (inst->regs[gfd].events & LINUX_EPOLLONESHOT)
                inst->regs[gfd].oneshot_armed = 1;
        }
    }

    /* Write results to guest */
    if (nout > 0) {
        if (guest_write(g, events_gva, out, nout * sizeof(linux_epoll_event_t)) < 0)
            return -LINUX_EFAULT;
    }

    return nout;
}
