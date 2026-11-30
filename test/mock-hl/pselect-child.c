#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/select.h>
#include <unistd.h>

static volatile sig_atomic_t caught;

static void on_rt(int sig)
{
    (void)sig;
    caught = 1;
}

int main(void)
{
    sigset_t blocked, original, empty, current;
    signal(SIGCHLD, SIG_DFL);
    signal(SIGRTMIN, on_rt);
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigaddset(&blocked, SIGRTMIN);
    if (sigprocmask(SIG_BLOCK, &blocked, &original) ||
        kill(getpid(), SIGCHLD) || kill(getpid(), SIGRTMIN))
        return 1;
    sigemptyset(&empty);
    struct timespec timeout = {.tv_sec = 1};
    int ret = pselect(0, NULL, NULL, NULL, &timeout, &empty);
    int saved_errno = errno;
    if (sigprocmask(SIG_SETMASK, NULL, &current) ||
        ret != -1 || saved_errno != EINTR || !caught ||
        !sigismember(&current, SIGRTMIN)) {
        fprintf(stderr, "pselect with ignored signal: ret=%d errno=%d caught=%d\n",
                ret, saved_errno, caught);
        return 1;
    }
    return sigprocmask(SIG_SETMASK, &original, NULL) != 0;
}
