/* syscall_signal.c — Signal delivery for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Implements Linux-compatible signal delivery for aarch64 guests. When a
 * signal is queued (e.g., SIGPIPE from write() to broken pipe), we build
 * an rt_sigframe on the guest stack matching the kernel's setup_rt_frame()
 * layout, then redirect the vCPU to the guest's signal handler. The guest
 * handler eventually calls rt_sigreturn (SYS 139), which restores the
 * saved register state from the frame.
 *
 * Reference: Linux arch/arm64/kernel/signal.c
 */
#include "syscall_signal.h"
#include "syscall.h"        /* LINUX_E* errno constants */
#include "syscall_fd.h"     /* signalfd_notify */
#include "syscall_poll.h"   /* wakeup_pipe_signal */
#include "syscall_proc.h"   /* proc_get_pid, SYSCALL_EXEC_HAPPENED */
#include "thread.h"         /* current_thread, thread_entry_t */
#include "vdso.h"           /* VDSO_BASE */

#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sys/time.h>

/* ---------- Signal state (module-level, process-wide) ---------- */
static signal_state_t sig_state;

/* ---------- Thread-directed signal metadata ----------
 * Indexed by signal number (1-based). Kept outside signal_state_t so the
 * fork/exec IPC layout is unchanged; directed signals are transient and do
 * not need to survive fork.
 *
 *   sig_target_tid[s]  guest TID that must run the handler (0 = any thread)
 *   sig_si_code[s]     si_code to stamp into the delivered siginfo
 *
 * Both are guarded by sig_lock. */
static int64_t sig_target_tid[LINUX_NSIG + 1];
static int32_t sig_si_code[LINUX_NSIG + 1];
static int32_t sig_si_pid[LINUX_NSIG + 1];
static int32_t sig_si_status[LINUX_NSIG + 1];

/* ---------- Per-thread pending fault info ----------
 * When a synchronous fault (BRK, segfault, etc.) needs to deliver a signal,
 * the caller sets this before signal_queue()+signal_deliver(). signal_deliver()
 * consumes it to populate si_code/si_addr/fault_address in the signal frame
 * instead of the default SI_USER/si_pid fields. Thread-local because each
 * vCPU thread delivers signals independently. */
typedef struct {
    int valid;          /* Non-zero if fault info is pending */
    int si_code;        /* e.g., LINUX_TRAP_BRKPT */
    uint64_t addr;      /* Fault address (BRK PC, segfault addr, etc.) */
    uint64_t esr;       /* Raw ESR_EL1 value (0 if not applicable) */
} pending_fault_t;

static _Thread_local pending_fault_t pending_fault;

/* Protects signal actions array. Multiple threads may call rt_sigaction
 * concurrently (e.g., during musl init). Blocked masks are per-thread
 * (each thread_entry_t has its own `blocked` / `saved_blocked`). */
static pthread_mutex_t sig_lock = PTHREAD_MUTEX_INITIALIZER; /* Lock order: 4 */

/* ---------- Guest ITIMER_REAL emulation ----------
 * We emulate the guest's ITIMER_REAL internally rather than forwarding to
 * the host setitimer(), because macOS shares alarm() and setitimer(ITIMER_REAL)
 * as the same underlying timer — and hl needs alarm() for its own vCPU
 * per-iteration timeout. The guest timer is checked after each syscall in
 * the vCPU loop via signal_check_timer(). */
static struct {
    int active;                 /* Non-zero if timer is armed */
    struct timeval expiry;      /* Absolute wall-clock time of next fire */
    struct timeval interval;    /* Repeat interval (zero = one-shot) */
} guest_itimer;

/* ---------- Default disposition table ---------- */
/* Index 0 unused (signals are 1-based). */
static const sig_disposition_t default_dispositions[LINUX_NSIG + 1] = {
    [0]               = SIG_DISP_IGN,   /* Invalid signal 0 */
    [LINUX_SIGHUP]    = SIG_DISP_TERM,
    [LINUX_SIGINT]    = SIG_DISP_TERM,
    [LINUX_SIGQUIT]   = SIG_DISP_CORE,
    [LINUX_SIGILL]    = SIG_DISP_CORE,
    [LINUX_SIGTRAP]   = SIG_DISP_CORE,
    [LINUX_SIGABRT]   = SIG_DISP_CORE,
    [LINUX_SIGBUS]    = SIG_DISP_CORE,
    [LINUX_SIGFPE]    = SIG_DISP_CORE,
    [LINUX_SIGKILL]   = SIG_DISP_TERM,  /* Cannot be caught */
    [LINUX_SIGUSR1]   = SIG_DISP_TERM,
    [LINUX_SIGSEGV]   = SIG_DISP_CORE,
    [LINUX_SIGUSR2]   = SIG_DISP_TERM,
    [LINUX_SIGPIPE]   = SIG_DISP_TERM,
    [LINUX_SIGALRM]   = SIG_DISP_TERM,
    [LINUX_SIGTERM]   = SIG_DISP_TERM,
    [LINUX_SIGSTKFLT] = SIG_DISP_TERM,
    [LINUX_SIGCHLD]   = SIG_DISP_IGN,
    [LINUX_SIGCONT]   = SIG_DISP_CONT,
    [LINUX_SIGSTOP]   = SIG_DISP_STOP,  /* Cannot be caught */
    [LINUX_SIGTSTP]   = SIG_DISP_STOP,
    [LINUX_SIGTTIN]   = SIG_DISP_STOP,
    [LINUX_SIGTTOU]   = SIG_DISP_STOP,
    [LINUX_SIGURG]    = SIG_DISP_IGN,
    [LINUX_SIGXCPU]   = SIG_DISP_CORE,
    [LINUX_SIGXFSZ]   = SIG_DISP_CORE,
    [LINUX_SIGVTALRM] = SIG_DISP_TERM,
    [LINUX_SIGPROF]   = SIG_DISP_TERM,
    [LINUX_SIGWINCH]  = SIG_DISP_IGN,
    [LINUX_SIGIO]     = SIG_DISP_TERM,
    [LINUX_SIGPWR]    = SIG_DISP_TERM,
    [LINUX_SIGSYS]    = SIG_DISP_CORE,
    /* 32-64 (RT signals): default TERM */
};

sig_disposition_t signal_default_disposition(int signum) {
    if (signum < 1 || signum > LINUX_NSIG) return SIG_DISP_IGN;
    if (signum >= LINUX_SIGRTMIN) return SIG_DISP_TERM;
    return default_dispositions[signum];
}

/* ---------- Helpers ---------- */

/* Convert signal number (1-based) to bitmask position. */
static inline uint64_t sig_bit(int signum) {
    if (signum < 1 || signum > LINUX_NSIG) return 0;
    return 1ULL << (signum - 1);
}

/* Signals that cannot be caught, blocked, or ignored. */
static inline int sig_uncatchable(int signum) {
    return signum == LINUX_SIGKILL || signum == LINUX_SIGSTOP;
}

/* Per-thread signal mask accessors.  POSIX requires each thread to
 * have its own blocked mask.  Falls back to sig_state.blocked when
 * current_thread is NULL (early startup, before threads are initialized). */
static inline uint64_t *thread_blocked_ptr(void) {
    if (current_thread) return &current_thread->blocked;
    return &sig_state.blocked;
}
static inline uint64_t *thread_saved_blocked_ptr(void) {
    if (current_thread) return &current_thread->saved_blocked;
    return &sig_state.saved_blocked;
}
static inline int *thread_saved_valid_ptr(void) {
    if (current_thread) return &current_thread->saved_blocked_valid;
    return &sig_state.saved_blocked_valid;
}

/* ---------- Public API ---------- */

void signal_init(void) {
    memset(&sig_state, 0, sizeof(sig_state));
    /* Altstack is now per-thread (in thread_entry_t), initialized to
     * SS_DISABLE by thread_register_main() and thread_alloc(). */
}

void signal_reset_for_exec(void) {
    pthread_mutex_lock(&sig_lock);
    for (int i = 0; i < LINUX_NSIG; i++) {
        /* POSIX: handlers reset to SIG_DFL, except SIG_IGN stays SIG_IGN.
         * Pending signals and signal mask are preserved across exec. */
        if (sig_state.actions[i].sa_handler != LINUX_SIG_IGN) {
            sig_state.actions[i].sa_handler = LINUX_SIG_DFL;
            sig_state.actions[i].sa_flags = 0;
            sig_state.actions[i].sa_restorer = 0;
            sig_state.actions[i].sa_mask = 0;
        }
    }
    /* Clear saved sigsuspend state (both global and per-thread) */
    sig_state.saved_blocked_valid = 0;
    if (current_thread)
        current_thread->saved_blocked_valid = 0;

    /* Reset per-thread altstack (POSIX: exec disables alternate signal stack) */
    if (current_thread) {
        current_thread->altstack_sp = 0;
        current_thread->altstack_flags = LINUX_SS_DISABLE;
        current_thread->altstack_size = 0;
        current_thread->on_altstack = 0;
    }
    pthread_mutex_unlock(&sig_lock);

    /* Clear any stale pending fault info so it doesn't leak into the
     * new program's first signal delivery (e.g., if a BRK handler
     * called execve with pending_fault still valid). */
    pending_fault.valid = 0;
}

void signal_queue(int signum) {
    signal_queue_directed(signum, 0, LINUX_SI_USER);
}

static void signal_queue_info(int signum, int64_t target_tid, int si_code,
                              int32_t pid, int32_t status) {
    if (signum < 1 || signum > LINUX_NSIG) return;
    pthread_mutex_lock(&sig_lock);
    int was_pending = (sig_state.pending & sig_bit(signum)) != 0;
    sig_state.pending |= sig_bit(signum);
    /* RT signals: increment queue count (multiple instances tracked) */
    if (signum >= LINUX_SIGRTMIN) {
        int idx = signum - LINUX_SIGRTMIN;
        if (sig_state.rt_queue[idx] < RT_SIGQUEUE_MAX)
            sig_state.rt_queue[idx]++;
    }
    /* Target is tracked per signal number, not per queued instance. If an
     * instance is already pending for a different thread, widen to
     * process-directed so no instance can get stuck behind a thread that
     * never reaches a delivery point. */
    if (!was_pending) {
        sig_target_tid[signum] = target_tid;
        sig_si_code[signum] = si_code;
        sig_si_pid[signum] = pid;
        sig_si_status[signum] = status;
    } else if (sig_target_tid[signum] != target_tid) {
        sig_target_tid[signum] = 0;
        /* Deliberately keep the already-pending instance's si_code. There is
         * one target/si_code slot per signal number, so overwriting it let a
         * later process-directed queue (an internal SIGPIPE/SIGCHLD/SIGALRM,
         * or a guest kill()) downgrade a pending directed SI_TKILL to
         * SI_USER. glibc's __nptl_setxid_sighandler and musl's handlers
         * return early on the wrong si_code, so the sender's handshake then
         * hangs — the exact failure this directed-signal path exists to
         * prevent. */
    }
    pthread_mutex_unlock(&sig_lock);

    /* Notify any signalfd instances whose mask includes this signal.
     * This makes the signalfd pipe readable so poll/epoll sees it. */
    signalfd_notify(signum);

    /* Force all vCPUs out of hv_vcpu_run() so the signal can be
     * delivered promptly — even if the guest is in a tight loop
     * with no syscalls. Each vCPU's CANCELED handler will check
     * signal_pending() and call signal_deliver(). */
    thread_interrupt_all();

    /* hv_vcpus_exit() only cancels hv_vcpu_run(); a thread parked in a host
     * poll/select/kevent is unaffected. Nudge the wakeup pipe so a thread
     * waiting indefinitely returns and reaches its delivery point. Without
     * this a directed signal to such a thread is never observed. */
    wakeup_pipe_signal();
}

void signal_queue_directed(int signum, int64_t target_tid, int si_code) {
    signal_queue_info(signum, target_tid, si_code, (int32_t)proc_get_pid(), 0);
}

void signal_queue_child(int64_t guest_pid, int code, int status) {
    signal_queue_info(LINUX_SIGCHLD, 0, code, (int32_t)guest_pid, status);
}

void signal_set_fault_info(int si_code, uint64_t addr, uint64_t esr) {
    pending_fault.valid = 1;
    pending_fault.si_code = si_code;
    pending_fault.addr = addr;
    pending_fault.esr = esr;
}

void signal_consume(int signum) {
    if (signum < 1 || signum > LINUX_NSIG) return;
    pthread_mutex_lock(&sig_lock);
    if (signum >= LINUX_SIGRTMIN) {
        /* RT signals: decrement queue; only clear pending bit at zero */
        int idx = signum - LINUX_SIGRTMIN;
        if (sig_state.rt_queue[idx] > 0)
            sig_state.rt_queue[idx]--;
        if (sig_state.rt_queue[idx] == 0)
            sig_state.pending &= ~sig_bit(signum);
    } else {
        sig_state.pending &= ~sig_bit(signum);
    }
    pthread_mutex_unlock(&sig_lock);
}

/* Signals this thread may run a handler for: pending, not blocked here, and
 * either process-directed or directed at us. A signal directed at a thread
 * that has since exited is treated as process-directed so it cannot leak.
 * Caller must hold sig_lock. */
static uint64_t deliverable_here_locked(void) {
    uint64_t mask = sig_state.pending & ~*thread_blocked_ptr();
    int64_t me = current_thread ? current_thread->guest_tid : 0;
    uint64_t rest = mask;

    while (rest) {
        int signum = __builtin_ctzll(rest) + 1;
        rest &= rest - 1;
        int64_t target = sig_target_tid[signum];
        if (target == 0 || target == me)
            continue;
        if (!thread_tid_alive(target)) {
            sig_target_tid[signum] = 0;   /* target gone — anyone may take it */
            continue;
        }
        mask &= ~sig_bit(signum);
    }
    return mask;
}

int signal_pending(void) {
    pthread_mutex_lock(&sig_lock);
    int result = deliverable_here_locked() != 0;
    pthread_mutex_unlock(&sig_lock);
    return result;
}

static int interrupt_pending_locked(void) {
    uint64_t pending = deliverable_here_locked();
    while (pending) {
        int sig = __builtin_ctzll(pending) + 1;
        pending &= pending - 1;
        uint64_t handler = sig_state.actions[sig - 1].sa_handler;
        if (handler == LINUX_SIG_IGN)
            continue;
        if (handler == LINUX_SIG_DFL &&
            signal_default_disposition(sig) == SIG_DISP_IGN)
            continue;
        return 1;
    }
    return 0;
}

int signal_interrupt_pending(void) {
    pthread_mutex_lock(&sig_lock);
    int result = interrupt_pending_locked();
    pthread_mutex_unlock(&sig_lock);
    return result;
}

const signal_state_t *signal_get_state(void) {
    /* Populate IPC-serializable fields from per-thread state under the
     * lock to avoid data races with concurrent sigaction calls.
     * This ensures fork children inherit the parent thread's blocked
     * mask and altstack (POSIX: fork preserves signal mask). */
    pthread_mutex_lock(&sig_lock);
    if (current_thread) {
        sig_state.blocked           = current_thread->blocked;
        sig_state.altstack.ss_sp    = current_thread->altstack_sp;
        sig_state.altstack.ss_flags = current_thread->altstack_flags;
        sig_state.altstack._pad     = 0;
        sig_state.altstack.ss_size  = current_thread->altstack_size;
        sig_state.on_altstack       = current_thread->on_altstack;
    }
    pthread_mutex_unlock(&sig_lock);
    return &sig_state;
}

void signal_set_state(const signal_state_t *state) {
    if (!state) return;
    pthread_mutex_lock(&sig_lock);
    sig_state = *state;
    /* Restore per-thread state from deserialized signal state (fork child).
     * POSIX: fork preserves blocked mask, altstack, and on_altstack. */
    if (current_thread) {
        current_thread->blocked        = state->blocked;
        current_thread->altstack_sp    = state->altstack.ss_sp;
        current_thread->altstack_flags = state->altstack.ss_flags;
        current_thread->altstack_size  = state->altstack.ss_size;
        current_thread->on_altstack    = state->on_altstack;
    }
    pthread_mutex_unlock(&sig_lock);
}

uint64_t signal_save_blocked(void) {
    pthread_mutex_lock(&sig_lock);
    uint64_t saved = *thread_blocked_ptr();
    pthread_mutex_unlock(&sig_lock);
    return saved;
}

void signal_set_blocked(uint64_t mask) {
    uint64_t unmaskable = sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP);
    pthread_mutex_lock(&sig_lock);
    *thread_blocked_ptr() = mask & ~unmaskable;
    pthread_mutex_unlock(&sig_lock);
}

void signal_restore_blocked(uint64_t saved) {
    uint64_t unmaskable = sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP);
    pthread_mutex_lock(&sig_lock);
    *thread_blocked_ptr() = saved & ~unmaskable;
    pthread_mutex_unlock(&sig_lock);
}

void signal_finish_wait_mask(uint64_t saved, int interrupted) {
    pthread_mutex_lock(&sig_lock);
    if (interrupted && interrupt_pending_locked()) {
        *thread_saved_blocked_ptr() = saved;
        *thread_saved_valid_ptr() = 1;
        pthread_mutex_unlock(&sig_lock);
        return;
    }
    uint64_t unmaskable = sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP);
    *thread_blocked_ptr() = saved & ~unmaskable;
    pthread_mutex_unlock(&sig_lock);
}

/* ---------- Guest ITIMER_REAL API ---------- */

/* Get monotonic time as timeval. Uses CLOCK_MONOTONIC to avoid NTP drift;
 * wall-clock adjustments must not affect timer expiry calculations. */
static struct timeval monotonic_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (struct timeval){ .tv_sec = ts.tv_sec, .tv_usec = (int)(ts.tv_nsec / 1000) };
}

/* Helper: compare timevals. Returns <0, 0, >0. */
static int timeval_cmp(const struct timeval *a, const struct timeval *b) {
    if (a->tv_sec != b->tv_sec) return (a->tv_sec < b->tv_sec) ? -1 : 1;
    if (a->tv_usec != b->tv_usec) return (a->tv_usec < b->tv_usec) ? -1 : 1;
    return 0;
}

/* Helper: add two timevals with overflow saturation.
 * Uses pre-check to avoid signed overflow UB. */
static struct timeval timeval_add(const struct timeval *a,
                                  const struct timeval *b) {
    /* Pre-check for overflow (avoid UB from signed addition) */
    if (a->tv_sec > 0 && b->tv_sec > 0 &&
        a->tv_sec > __LONG_MAX__ - b->tv_sec) {
        return (struct timeval){ .tv_sec = __LONG_MAX__, .tv_usec = 999999 };
    }
    struct timeval r = {
        .tv_sec  = a->tv_sec + b->tv_sec,
        .tv_usec = a->tv_usec + b->tv_usec,
    };
    if (r.tv_usec >= 1000000) {
        if (r.tv_sec == __LONG_MAX__) {
            r.tv_usec = 999999;  /* Saturate */
        } else {
            r.tv_sec += 1;
            r.tv_usec -= 1000000;
        }
    }
    return r;
}

/* Helper: subtract b from a (a must be >= b).
 * Clamps to zero if a < b to avoid negative results. */
static struct timeval timeval_sub(const struct timeval *a,
                                  const struct timeval *b) {
    struct timeval r = {
        .tv_sec  = a->tv_sec - b->tv_sec,
        .tv_usec = a->tv_usec - b->tv_usec,
    };
    if (r.tv_usec < 0) {
        r.tv_sec -= 1;
        r.tv_usec += 1000000;
    }
    /* Clamp underflow to zero */
    if (r.tv_sec < 0) {
        r.tv_sec = 0;
        r.tv_usec = 0;
    }
    return r;
}

void signal_set_itimer(const struct timeval *value,
                       const struct timeval *interval,
                       struct timeval *old_value,
                       struct timeval *old_interval) {
    struct timeval now = monotonic_now();
    pthread_mutex_lock(&sig_lock);

    /* Return old timer state */
    if (old_interval) *old_interval = guest_itimer.interval;
    if (old_value) {
        if (guest_itimer.active && timeval_cmp(&guest_itimer.expiry, &now) > 0) {
            *old_value = timeval_sub(&guest_itimer.expiry, &now);
        } else {
            old_value->tv_sec = 0;
            old_value->tv_usec = 0;
        }
    }

    /* Set new timer (value may be NULL when caller only queries old state) */
    if (!value) { pthread_mutex_unlock(&sig_lock); return; }
    if (value->tv_sec == 0 && value->tv_usec == 0) {
        /* Disarm */
        guest_itimer.active = 0;
    } else {
        guest_itimer.active = 1;
        guest_itimer.expiry = timeval_add(&now, value);
        guest_itimer.interval = interval ? *interval : (struct timeval){0, 0};
    }
    pthread_mutex_unlock(&sig_lock);
}

void signal_get_itimer(struct timeval *value, struct timeval *interval) {
    pthread_mutex_lock(&sig_lock);
    if (interval) *interval = guest_itimer.interval;
    if (value) {
        if (guest_itimer.active) {
            struct timeval now = monotonic_now();
            if (timeval_cmp(&guest_itimer.expiry, &now) > 0) {
                *value = timeval_sub(&guest_itimer.expiry, &now);
            } else {
                value->tv_sec = 0;
                value->tv_usec = 0;
            }
        } else {
            value->tv_sec = 0;
            value->tv_usec = 0;
        }
    }
    pthread_mutex_unlock(&sig_lock);
}

void signal_check_timer(void) {
    if (!guest_itimer.active) return;

    struct timeval now = monotonic_now();
    pthread_mutex_lock(&sig_lock);

    /* Re-check under lock (another thread may have disarmed) */
    if (!guest_itimer.active) {
        pthread_mutex_unlock(&sig_lock);
        return;
    }

    if (timeval_cmp(&now, &guest_itimer.expiry) >= 0) {
        if (guest_itimer.interval.tv_sec != 0 ||
            guest_itimer.interval.tv_usec != 0) {
            /* Re-arm from previous expiry (not now) to prevent drift.
             * If check_timer is called late, the next expiry still
             * advances by exactly one interval from the old expiry. */
            guest_itimer.expiry = timeval_add(&guest_itimer.expiry,
                                              &guest_itimer.interval);
        } else {
            guest_itimer.active = 0;
        }
        pthread_mutex_unlock(&sig_lock);
        /* Queue SIGALRM outside the lock (signal_queue acquires sig_lock) */
        signal_queue(LINUX_SIGALRM);
        return;
    }
    pthread_mutex_unlock(&sig_lock);
}

/* ---------- rt_sigaction ---------- */

int64_t signal_rt_sigaction(guest_t *g, int signum,
                            uint64_t act_gva, uint64_t oldact_gva,
                            uint64_t sigsetsize) {
    if (sigsetsize != 8) return -LINUX_EINVAL;
    if (signum < 1 || signum > LINUX_NSIG) return -LINUX_EINVAL;
    /* Linux allows querying (oldact != NULL, act == NULL) for SIGKILL/SIGSTOP
     * but rejects installing a handler for them. */
    if (sig_uncatchable(signum) && act_gva) return -LINUX_EINVAL;

    int idx = signum - 1;

    pthread_mutex_lock(&sig_lock);

    /* Return old action if requested */
    if (oldact_gva) {
        if (guest_write(g, oldact_gva, &sig_state.actions[idx],
                        sizeof(linux_sigaction_t)) < 0) {
            pthread_mutex_unlock(&sig_lock);
            return -LINUX_EFAULT;
        }
    }

    /* Install new action if provided */
    if (act_gva) {
        linux_sigaction_t act;
        if (guest_read(g, act_gva, &act, sizeof(act)) < 0) {
            pthread_mutex_unlock(&sig_lock);
            return -LINUX_EFAULT;
        }

        if (g->verbose)
            fprintf(stderr, "hl: rt_sigaction(%d): handler=0x%llx flags=0x%llx "
                    "restorer=0x%llx mask=0x%llx%s%s%s%s\n",
                    signum,
                    (unsigned long long)act.sa_handler,
                    (unsigned long long)act.sa_flags,
                    (unsigned long long)act.sa_restorer,
                    (unsigned long long)act.sa_mask,
                    (act.sa_flags & LINUX_SA_SIGINFO) ? " SA_SIGINFO" : "",
                    (act.sa_flags & LINUX_SA_ONSTACK) ? " SA_ONSTACK" : "",
                    (act.sa_flags & LINUX_SA_RESETHAND) ? " SA_RESETHAND" : "",
                    (act.sa_flags & LINUX_SA_NODEFER) ? " SA_NODEFER" : "");

        sig_state.actions[idx] = act;
    }

    pthread_mutex_unlock(&sig_lock);
    return 0;
}

/* ---------- rt_sigprocmask ---------- */

int64_t signal_rt_sigprocmask(guest_t *g, int how,
                               uint64_t set_gva, uint64_t oldset_gva,
                               uint64_t sigsetsize) {
    if (sigsetsize != 8) return -LINUX_EINVAL;

    pthread_mutex_lock(&sig_lock);
    uint64_t *blocked = thread_blocked_ptr();

    /* Return old mask if requested */
    if (oldset_gva) {
        if (guest_write(g, oldset_gva, blocked, 8) < 0) {
            pthread_mutex_unlock(&sig_lock);
            return -LINUX_EFAULT;
        }
    }

    /* Apply new mask if provided */
    if (set_gva) {
        uint64_t set;
        if (guest_read(g, set_gva, &set, 8) < 0) {
            pthread_mutex_unlock(&sig_lock);
            return -LINUX_EFAULT;
        }

        /* Never allow blocking SIGKILL or SIGSTOP */
        uint64_t unmaskable = sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP);

        switch (how) {
        case LINUX_SIG_BLOCK:
            *blocked |= set;
            break;
        case LINUX_SIG_UNBLOCK:
            *blocked &= ~set;
            break;
        case LINUX_SIG_SETMASK:
            *blocked = set;
            break;
        default:
            pthread_mutex_unlock(&sig_lock);
            return -LINUX_EINVAL;
        }
        *blocked &= ~unmaskable;
    }

    pthread_mutex_unlock(&sig_lock);
    return 0;
}

/* ---------- rt_sigsuspend ---------- */

int64_t signal_rt_sigsuspend(guest_t *g, uint64_t mask_gva,
                              uint64_t sigsetsize) {
    if (sigsetsize != 8) return -LINUX_EINVAL;

    if (mask_gva) {
        uint64_t mask;
        if (guest_read(g, mask_gva, &mask, 8) < 0)
            return -LINUX_EFAULT;

        pthread_mutex_lock(&sig_lock);
        uint64_t *blocked = thread_blocked_ptr();
        uint64_t *saved_ptr = thread_saved_blocked_ptr();
        int *valid_ptr = thread_saved_valid_ptr();

        /* Save original blocked mask for restoration after signal delivery */
        uint64_t saved_blocked = *blocked;

        /* Temporarily set blocked mask (never block SIGKILL/SIGSTOP) */
        uint64_t unmaskable = sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP);
        *blocked = mask & ~unmaskable;

        /* If no signal is pending with the new mask, restore immediately.
         * In a real kernel, sigsuspend blocks until a signal arrives. We
         * check if any signal became deliverable with the new mask. If
         * yes, the vCPU loop will deliver it. If no, restore the mask —
         * the caller will loop (musl retries on -EINTR). */
        /* Must match what signal_deliver() will actually take on THIS
         * thread. Testing the raw pending set instead meant a signal
         * directed at a *different* thread looked deliverable here: the
         * temporary sigsuspend mask was then left installed permanently
         * (no handler ever ran to restore it) and saved_blocked_valid
         * stayed set, so a later signal restored an unrelated mask. */
        if (!deliverable_here_locked()) {
            *blocked = saved_blocked;
        }
        /* If a signal IS pending, the mask stays temporarily modified.
         * signal_deliver() will execute the handler, and rt_sigreturn
         * will restore uc_sigmask. But we need to set uc_sigmask to the
         * ORIGINAL mask (saved_blocked), not the sigsuspend mask. Store
         * it for signal_deliver to use. */
        else {
            *saved_ptr = saved_blocked;
            *valid_ptr = 1;
        }

        pthread_mutex_unlock(&sig_lock);
    }

    /* Always return -EINTR. */
    return -LINUX_EINTR;
}

/* ---------- rt_sigpending ---------- */

int64_t signal_rt_sigpending(guest_t *g, uint64_t set_gva,
                              uint64_t sigsetsize) {
    if (sigsetsize != 8) return -LINUX_EINVAL;
    if (!set_gva) return -LINUX_EFAULT;

    pthread_mutex_lock(&sig_lock);
    /* Return all pending signals (matching Linux kernel do_sigpending).
     * In practice unblocked signals are delivered before sigpending can
     * observe them, but returning the full set is strictly correct. */
    uint64_t result = sig_state.pending;
    pthread_mutex_unlock(&sig_lock);

    if (guest_write(g, set_gva, &result, 8) < 0)
        return -LINUX_EFAULT;
    return 0;
}

/* ---------- sigaltstack ---------- */

int64_t signal_sigaltstack(guest_t *g, uint64_t ss_gva, uint64_t old_ss_gva) {
    thread_entry_t *t = current_thread;
    if (!t) return -LINUX_EFAULT;

    /* Return current per-thread altstack if requested */
    if (old_ss_gva) {
        linux_stack_t old_ss;
        old_ss.ss_sp    = t->altstack_sp;
        old_ss.ss_flags = t->altstack_flags;
        old_ss._pad     = 0;
        old_ss.ss_size  = t->altstack_size;
        if (t->on_altstack)
            old_ss.ss_flags |= LINUX_SS_ONSTACK;
        if (guest_write(g, old_ss_gva, &old_ss, sizeof(old_ss)) < 0)
            return -LINUX_EFAULT;
    }

    /* Install new altstack if provided */
    if (ss_gva) {
        if (t->on_altstack)
            return -LINUX_EPERM;

        linux_stack_t ss;
        if (guest_read(g, ss_gva, &ss, sizeof(ss)) < 0)
            return -LINUX_EFAULT;

        if (ss.ss_flags & LINUX_SS_DISABLE) {
            t->altstack_sp    = 0;
            t->altstack_flags = LINUX_SS_DISABLE;
            t->altstack_size  = 0;
        } else {
            if (ss.ss_size < LINUX_MINSIGSTKSZ)
                return -LINUX_ENOMEM;
            t->altstack_sp    = ss.ss_sp;
            t->altstack_flags = 0;
            t->altstack_size  = ss.ss_size;
        }
    }

    return 0;
}

/* ---------- Signal delivery ---------- */

/* FPSIMD context header (required by musl for setjmp/longjmp).
 * Linux places this immediately after sigcontext.__reserved starts. */
#define FPSIMD_MAGIC        0x46508001U
#define FPSIMD_CONTEXT_SIZE (8 + 4 + 4 + 32 * 16)  /* 528 bytes */

/* ESR context header (Linux places this after FPSIMD for synchronous faults).
 * Rosetta's SIGTRAP handler reads this to determine the BRK immediate value. */
#define ESR_MAGIC           0x45535201U
#define ESR_CONTEXT_SIZE    16  /* { __u32 magic, size; __u64 esr; } */

/* Build the extended context chain in the __reserved area.
 * Linux kernel (arch/arm64/kernel/signal.c) builds:
 *   1. FPSIMD context (always present)
 *   2. ESR context (present for synchronous faults: BRK, segfault, etc.)
 *   3. Terminator (magic=0, size=0)
 * The esr parameter is the raw ESR_EL1 value; if non-zero, the ESR context
 * block is included. */
static void build_sigcontext_reserved(uint8_t *reserved, uint64_t esr,
                                      hv_vcpu_t vcpu) {
    uint32_t off = 0;

    /* 1. FPSIMD context — save actual FP/SIMD state so it is correctly
     * restored by rt_sigreturn. Without this, a signal handler that
     * modifies FP registers would corrupt the interrupted code's state. */
    uint32_t fpsimd_magic = FPSIMD_MAGIC;
    uint32_t fpsimd_size = FPSIMD_CONTEXT_SIZE;
    memcpy(reserved + off, &fpsimd_magic, 4);
    memcpy(reserved + off + 4, &fpsimd_size, 4);

    /* Save FPSR and FPCR (32-bit each, at offsets 8 and 12) */
    uint64_t fpsr_val = 0, fpcr_val = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_FPSR, &fpsr_val);
    hv_vcpu_get_reg(vcpu, HV_REG_FPCR, &fpcr_val);
    uint32_t fpsr32 = (uint32_t)fpsr_val;
    uint32_t fpcr32 = (uint32_t)fpcr_val;
    memcpy(reserved + off + 8, &fpsr32, 4);
    memcpy(reserved + off + 12, &fpcr32, 4);

    /* Save V0-V31 (128-bit each, at offset 16) */
    for (int i = 0; i < 32; i++) {
        hv_simd_fp_uchar16_t vreg;
        hv_vcpu_get_simd_fp_reg(vcpu, HV_SIMD_FP_REG_Q0 + i, &vreg);
        memcpy(reserved + off + 16 + (size_t)i * 16, &vreg, 16);
    }
    off += FPSIMD_CONTEXT_SIZE;

    /* 2. ESR context (only for synchronous faults with valid ESR) */
    if (esr != 0) {
        uint32_t esr_magic = ESR_MAGIC;
        uint32_t esr_size = ESR_CONTEXT_SIZE;
        memcpy(reserved + off, &esr_magic, 4);
        memcpy(reserved + off + 4, &esr_size, 4);
        memcpy(reserved + off + 8, &esr, 8);
        off += ESR_CONTEXT_SIZE;
    }

    /* 3. Terminator: zero magic/size */
    memset(reserved + off, 0, 8);
}

int signal_deliver(hv_vcpu_t vcpu, guest_t *g, int *exit_code) {
    pthread_mutex_lock(&sig_lock);
    uint64_t *blocked = thread_blocked_ptr();
    uint64_t *saved_ptr = thread_saved_blocked_ptr();
    int *valid_ptr = thread_saved_valid_ptr();
again: ;
    uint64_t deliverable = deliverable_here_locked();
    if (deliverable == 0) {
        pthread_mutex_unlock(&sig_lock);
        return 0;
    }

    /* Find lowest pending unblocked signal */
    int signum = __builtin_ctzll(deliverable) + 1;

    /* Dequeue: for RT signals, decrement count and only clear the
     * pending bit when the queue is empty. Standard signals are
     * always cleared (single instance, bitmask semantics). */
    if (signum >= LINUX_SIGRTMIN) {
        int rt_idx = signum - LINUX_SIGRTMIN;
        if (sig_state.rt_queue[rt_idx] > 0)
            sig_state.rt_queue[rt_idx]--;
        if (sig_state.rt_queue[rt_idx] == 0)
            sig_state.pending &= ~sig_bit(signum);
    } else {
        sig_state.pending &= ~sig_bit(signum);
    }
    /* si_code travels with the pending instance; clear the routing state
     * once the last instance is dequeued. */
    int delivered_si_code = sig_si_code[signum];
    int32_t delivered_si_pid = sig_si_pid[signum];
    int32_t delivered_si_status = sig_si_status[signum];
    if ((sig_state.pending & sig_bit(signum)) == 0) {
        sig_target_tid[signum] = 0;
        sig_si_code[signum] = LINUX_SI_USER;
    }

    int idx = signum - 1;
    linux_sigaction_t *act = &sig_state.actions[idx];

    /* Check handler type */
    if (act->sa_handler == LINUX_SIG_IGN) {
        /* Ignored — discard signal. Clear any stale fault info so it
         * doesn't leak into a later signal delivery. */
        pending_fault.valid = 0;
        goto again;
    }

    if (act->sa_handler == LINUX_SIG_DFL) {
        /* Apply default disposition */
        sig_disposition_t disp = signal_default_disposition(signum);
        pending_fault.valid = 0;
        switch (disp) {
        case SIG_DISP_TERM:
        case SIG_DISP_CORE:
            *exit_code = 128 + signum;
            pthread_mutex_unlock(&sig_lock);
            *exit_code = proc_request_exit_group(*exit_code);
            return -1;  /* Terminate */
        case SIG_DISP_IGN:
            goto again;
        case SIG_DISP_CONT:
        case SIG_DISP_STOP:
            pthread_mutex_unlock(&sig_lock);
            return 0;   /* Ignore (STOP/CONT not meaningful for us) */
        }
    }

    /* Deliver to user handler: build rt_sigframe on guest stack */

    /* 1. Save current vCPU state */
    uint64_t saved_regs[31];
    uint64_t saved_sp, saved_pc, saved_pstate, host_cpsr;

    for (int i = 0; i < 31; i++)
        hv_vcpu_get_reg(vcpu, HV_REG_X0 + i, &saved_regs[i]);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &saved_sp);
    hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &host_cpsr);
    int from_el0 = (host_cpsr & 0xf) == 0;
    if (from_el0) {
        hv_vcpu_get_reg(vcpu, HV_REG_PC, &saved_pc);
        saved_pstate = host_cpsr;
    } else {
        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &saved_pc);
        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, &saved_pstate);
    }

    /* 2. Build the rt_sigframe */
    linux_rt_sigframe_t frame;
    memset(&frame, 0, sizeof(frame));

    /* siginfo — fault signals use si_code/si_addr from pending_fault;
     * non-fault signals use SI_USER with si_pid. */
    frame.info.si_signo = signum;
    if (pending_fault.valid) {
        frame.info.si_code = pending_fault.si_code;
        /* si_addr overlaps si_pid/si_uid at offset 16 in the siginfo union.
         * On aarch64-linux, si_addr is a 64-bit pointer occupying both
         * int32_t fields. Write it via memcpy to avoid strict aliasing. */
        memcpy(&frame.info.si_pid, &pending_fault.addr, 8);
    } else {
        /* SI_USER for kill(2)/internal signals, SI_TKILL for tkill/tgkill.
         * glibc's __nptl_setxid_sighandler and musl's cancellation handler
         * both return early unless si_code matches, so getting this wrong
         * deadlocks setuid()/pthread_cancel() in the caller. */
        frame.info.si_code = delivered_si_code;
        frame.info.si_pid = delivered_si_pid;
        if (signum == LINUX_SIGCHLD && delivered_si_code > 0)
            frame.info.si_status = delivered_si_status;
    }

    /* ucontext */
    frame.uc.uc_flags = 0;
    frame.uc.uc_link = 0;

    /* If delivering from sigsuspend, store the ORIGINAL blocked mask so
     * rt_sigreturn restores it (not the temporary sigsuspend mask). */
    if (*valid_ptr) {
        frame.uc.uc_sigmask = *saved_ptr;
        *valid_ptr = 0;
    } else {
        frame.uc.uc_sigmask = *blocked;
    }

    /* sigcontext — save all registers.
     * fault_address: for synchronous faults (BRK, segfault), set to the
     * faulting address; for asynchronous signals, zero.
     * frame_esr: raw ESR_EL1 for the extended context chain. Rosetta's
     * SIGTRAP handler reads this to determine BRK immediate value. */
    uint64_t frame_esr = 0;
    if (pending_fault.valid) {
        frame.uc.uc_mcontext.fault_address = pending_fault.addr;
        frame_esr = pending_fault.esr;
        pending_fault.valid = 0;  /* Consume (one-shot) */
    }

    for (int i = 0; i < 31; i++)
        frame.uc.uc_mcontext.regs[i] = saved_regs[i];
    frame.uc.uc_mcontext.sp = saved_sp;
    frame.uc.uc_mcontext.pc = saved_pc;
    frame.uc.uc_mcontext.pstate = saved_pstate;

    /* Extended context chain in __reserved area (FPSIMD + optional ESR).
     * The ESR context is critical for rosetta: its SIGTRAP handler reads
     * the BRK immediate from ESR ISS[15:0] to determine the trap type
     * (BRK #3=AOT, #7=indirect, #8=retranslate). Without it, rosetta
     * can't distinguish BRK traps and may mishandle them. */
    build_sigcontext_reserved(frame.uc.uc_mcontext.__reserved, frame_esr, vcpu);

    /* Save the per-thread altstack info in uc_stack for gdb/tools */
    thread_entry_t *thr = current_thread;
    frame.uc.uc_stack.ss_sp    = thr ? thr->altstack_sp    : 0;
    frame.uc.uc_stack.ss_flags = thr ? thr->altstack_flags  : LINUX_SS_DISABLE;
    frame.uc.uc_stack._pad     = 0;
    frame.uc.uc_stack.ss_size  = thr ? thr->altstack_size   : 0;
    if (thr && thr->on_altstack)
        frame.uc.uc_stack.ss_flags |= LINUX_SS_ONSTACK;

    /* 3. Determine stack for signal frame: use altstack if SA_ONSTACK
     * is set, an altstack is configured, and we're not already on it.
     * Note: across fork, only the forking thread's altstack is preserved
     * (via signal_get_state). Worker thread altstacks start as SS_DISABLE
     * in the child — matches Linux kernel per-thread altstack semantics. */
    uint64_t signal_sp = saved_sp;
    int use_altstack = 0;
    if (thr && (act->sa_flags & LINUX_SA_ONSTACK) &&
        !(thr->altstack_flags & LINUX_SS_DISABLE) &&
        !thr->on_altstack) {
        /* Place frame at top of altstack (stack grows down) */
        signal_sp = thr->altstack_sp + thr->altstack_size;
        use_altstack = 1;
    }
    uint64_t frame_sp = (signal_sp - sizeof(frame)) & ~15ULL;

    if (guest_write(g, frame_sp, &frame, sizeof(frame)) < 0) {
        /* Can't write frame — terminate with default disposition */
        fprintf(stderr, "hl: signal_deliver: guest_write failed for "
                "frame_sp=0x%llx (signal_sp=0x%llx signum=%d "
                "frame_size=%zu)\n",
                (unsigned long long)frame_sp,
                (unsigned long long)signal_sp,
                signum, sizeof(frame));
        *exit_code = 128 + signum;
        pthread_mutex_unlock(&sig_lock);
        return -1;
    }

    /* 4. Redirect vCPU to signal handler */
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, frame_sp);
    if (from_el0) {
        hv_vcpu_set_reg(vcpu, HV_REG_PC, act->sa_handler);
        hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0);
    } else {
        hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, act->sa_handler);
        hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, 0);
    }

    /* X0 = signal number */
    hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)signum);

    /* X30 (LR) = return address for signal handler.
     *
     * aarch64 Linux kernel ALWAYS sets LR to the vDSO __kernel_rt_sigreturn
     * trampoline and IGNORES sa_restorer (arch/arm64/kernel/signal.c
     * setup_return). Glibc still writes a non-zero sa_restorer (often a
     * random ld.so address / non-restorer); honoring it makes the handler
     * "return" into garbage and SEGV (seen with XMMS: FAR=0x380 / near-null
     * after SIGSETXID tgkill, ELR in ld.so, X30=sa_restorer).
     *
     * Match the kernel: always use vDSO. Musl's __restore_rt is equivalent
     * (mov x8,#139; svc #0); using vDSO is correct for both. */
    {
        uint64_t restorer = VDSO_BASE + VDSO_OFF_TEXT + VDSO_SYM_RT_SIGRETURN;
        hv_vcpu_set_reg(vcpu, HV_REG_X30, restorer);
    }

    if (act->sa_flags & LINUX_SA_SIGINFO) {
        /* X1 = pointer to siginfo, X2 = pointer to ucontext */
        uint64_t siginfo_addr = frame_sp;
        uint64_t ucontext_addr = frame_sp + sizeof(linux_siginfo_t);
        hv_vcpu_set_reg(vcpu, HV_REG_X1, siginfo_addr);
        hv_vcpu_set_reg(vcpu, HV_REG_X2, ucontext_addr);

    }

    /* 5. Update blocked mask during handler execution */
    if (!(act->sa_flags & LINUX_SA_NODEFER))
        *blocked |= sig_bit(signum);
    *blocked |= act->sa_mask;
    /* Never block SIGKILL/SIGSTOP */
    *blocked &= ~(sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP));

    /* 6. Track per-thread altstack usage */
    if (use_altstack && thr)
        thr->on_altstack = 1;

    /* 7. Reset to SIG_DFL if SA_RESETHAND is set */
    if (act->sa_flags & LINUX_SA_RESETHAND) {
        act->sa_handler = LINUX_SIG_DFL;
        act->sa_flags &= ~LINUX_SA_SIGINFO;
    }

    pthread_mutex_unlock(&sig_lock);
    return 1;
}

/* ---------- rt_sigreturn ---------- */

int signal_rt_sigreturn(hv_vcpu_t vcpu, guest_t *g) {
    /* Read SP_EL0 — frame was pushed at current SP */
    uint64_t sp;
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &sp);

    /* Read the rt_sigframe from guest stack */
    linux_rt_sigframe_t frame;
    if (guest_read(g, sp, &frame, sizeof(frame)) < 0)
        return -LINUX_EFAULT;

    /* Restore all 31 GPRs */
    for (int i = 0; i < 31; i++)
        hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, frame.uc.uc_mcontext.regs[i]);

    /* Restore SP, PC, PSTATE */
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, frame.uc.uc_mcontext.sp);
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, frame.uc.uc_mcontext.pc);
    /* Sanitize PSTATE: clear EL0-prohibited bits to prevent a corrupted
     * sigframe from causing unexpected behavior. Matches Linux kernel's
     * valid_user_regs(): M[4:0]=mode+AArch32 flag, DAIF[9:6]=exception
     * masks, IL[20]=illegal state, SS[21]=software step. Bit 4 (M[4])
     * must be 0 for AArch64; bit 5 is RES0. */
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1,
                         frame.uc.uc_mcontext.pstate & ~0x003F03FFULL);

    /* Restore FPSIMD state from the sigcontext __reserved area.
     * The FPSIMD context starts at offset 0 of __reserved (after magic/size). */
    const uint8_t *reserved = frame.uc.uc_mcontext.__reserved;
    uint32_t fpsimd_magic;
    memcpy(&fpsimd_magic, reserved, 4);
    if (fpsimd_magic == FPSIMD_MAGIC) {
        uint32_t fpsr32, fpcr32;
        memcpy(&fpsr32, reserved + 8, 4);
        memcpy(&fpcr32, reserved + 12, 4);
        hv_vcpu_set_reg(vcpu, HV_REG_FPSR, fpsr32);
        hv_vcpu_set_reg(vcpu, HV_REG_FPCR, fpcr32);
        for (int i = 0; i < 32; i++) {
            hv_simd_fp_uchar16_t vreg;
            memcpy(&vreg, reserved + 16 + (size_t)i * 16, 16);
            hv_vcpu_set_simd_fp_reg(vcpu, HV_SIMD_FP_REG_Q0 + i, vreg);
        }
    }

    /* Restore signal mask and update altstack-in-use flag.
     * If the restored SP is still within the altstack range (nested signal
     * case), keep on_altstack=1.  Matches Linux kernel's restore_altstack. */
    pthread_mutex_lock(&sig_lock);
    uint64_t *blocked = thread_blocked_ptr();
    *blocked = frame.uc.uc_sigmask;
    *blocked &= ~(sig_bit(LINUX_SIGKILL) | sig_bit(LINUX_SIGSTOP));
    if (current_thread) {
        uint64_t restored_sp = frame.uc.uc_mcontext.sp;
        if (current_thread->altstack_sp &&
            restored_sp >= current_thread->altstack_sp &&
            restored_sp < current_thread->altstack_sp +
                          current_thread->altstack_size)
            current_thread->on_altstack = 1;
        else
            current_thread->on_altstack = 0;
    }
    pthread_mutex_unlock(&sig_lock);

    /* Return SYSCALL_EXEC_HAPPENED to skip the normal X0 writeback,
     * since we've restored the entire register set. */
    return SYSCALL_EXEC_HAPPENED;
}
