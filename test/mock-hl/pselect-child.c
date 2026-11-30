#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t caught;
static volatile sig_atomic_t child_pid;
static volatile sig_atomic_t child_code;
static volatile sig_atomic_t child_status;
static volatile sig_atomic_t rt_caught;

static void on_rt(int sig)
{
    (void)sig;
    rt_caught = 1;
}

static void on_child(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)context;
    child_pid = info->si_pid;
    child_code = info->si_code;
    child_status = info->si_status;
    caught = 1;
}

int main(void)
{
    struct sigaction action = {0};
    sigset_t blocked, original, empty, current;
    int fds[2];
    action.sa_sigaction = on_child;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, NULL) || pipe(fds))
        return 1;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &blocked, &original))
        return 2;
    pid_t pid = fork();
    if (pid < 0)
        return 3;
    if (!pid) {
        usleep(200000);
        _exit(23);
    }
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(fds[0], &readers);
    sigemptyset(&empty);
    int ret = pselect(fds[0] + 1, &readers, NULL, NULL, NULL, &empty);
    int saved_errno = errno;
    if (sigprocmask(SIG_SETMASK, NULL, &current))
        return 4;
    if (ret != -1 || saved_errno != EINTR || !caught ||
        !sigismember(&current, SIGCHLD) ||
        child_pid != pid || child_code != CLD_EXITED || child_status != 23) {
        fprintf(stderr, "pselect ret=%d errno=%d caught=%d blocked=%d "
                "pid=%d code=%d status=%d\n", ret, saved_errno, caught,
                sigismember(&current, SIGCHLD), child_pid, child_code,
                child_status);
        return 5;
    }
    if (waitpid(pid, NULL, 0) != pid)
        return 6;
    caught = 0;
    pid = fork();
    if (pid < 0)
        return 12;
    if (!pid) {
        usleep(200000);
        _exit(24);
    }
    struct pollfd pollfd = {.fd = fds[0], .events = POLLIN};
    struct timespec timeout = {.tv_sec = 3};
    ret = ppoll(&pollfd, 1, &timeout, &empty);
    saved_errno = errno;
    if (sigprocmask(SIG_SETMASK, NULL, &current))
        return 13;
    if (ret != -1 || saved_errno != EINTR || !caught ||
        !sigismember(&current, SIGCHLD) ||
        child_pid != pid || child_code != CLD_EXITED || child_status != 24) {
        fprintf(stderr, "ppoll ret=%d errno=%d caught=%d blocked=%d "
                "pid=%d code=%d status=%d\n", ret, saved_errno, caught,
                sigismember(&current, SIGCHLD), child_pid, child_code,
                child_status);
        return 14;
    }
    if (waitpid(pid, NULL, 0) != pid)
        return 15;
    sigprocmask(SIG_SETMASK, &original, NULL);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGRTMIN, on_rt);
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigaddset(&blocked, SIGRTMIN);
    if (sigprocmask(SIG_BLOCK, &blocked, &original) ||
        kill(getpid(), SIGCHLD) || kill(getpid(), SIGRTMIN))
        return 16;
    sigemptyset(&empty);
    struct timespec rt_timeout = {.tv_sec = 1};
    ret = pselect(0, NULL, NULL, NULL, &rt_timeout, &empty);
    saved_errno = errno;
    if (sigprocmask(SIG_SETMASK, NULL, &current) ||
        ret != -1 || saved_errno != EINTR || !rt_caught ||
        !sigismember(&current, SIGRTMIN)) {
        fprintf(stderr, "pselect with ignored signal: ret=%d errno=%d caught=%d\n",
                ret, saved_errno, rt_caught);
        return 17;
    }
    sigprocmask(SIG_SETMASK, &original, NULL);
    sigaction(SIGCHLD, &action, NULL);
    for (int i = 0; i < 100; i++) {
        caught = 0;
        pid = fork();
        if (pid < 0)
            return 7;
        if (!pid) {
            usleep(3000);
            _exit(0);
        }
        while (!caught)
            __asm__ volatile("" ::: "memory");
        if (waitpid(pid, NULL, 0) != pid)
            return 8;
    }
    signal(SIGCHLD, SIG_DFL);
    pid = fork();
    if (pid < 0)
        return 9;
    if (!pid)
        _exit(37);
    siginfo_t info = {0};
    if (waitid(P_PID, pid, &info, WEXITED | WNOWAIT) ||
        info.si_pid != pid || info.si_status != 37)
        return 10;
    int status;
    if (waitpid(pid, &status, 0) != pid ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 37)
        return 11;
    return 0;
}
