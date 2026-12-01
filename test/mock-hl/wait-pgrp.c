#include <stdio.h>
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

/* GCC lto1 reaps its partition writers with waitpid(0, ..., WUNTRACED|WCONTINUED). */
static int reap(pid_t which, int options, int code)
{
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (!pid)
        _exit(code);
    int status;
    pid_t got = waitpid(which, &status, options);
    if (got != pid || !WIFEXITED(status) || WEXITSTATUS(status) != code) {
        fprintf(stderr, "waitpid(%d): got %d status %x\n", which, got, status);
        return 1;
    }
    return 0;
}

int main(void)
{
    if (reap(0, WUNTRACED | WCONTINUED, 11) || reap(0, 0, 12) ||
        reap(-getpgrp(), 0, 13))
        return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) _exit(14);
    errno = 0;
    if (waitpid(-999999, NULL, 0) != -1 || errno != ECHILD) {
        fputs("waitpid reaped a child from an unrelated group\n", stderr);
        return 1;
    }
    siginfo_t info;
    errno = 0;
    if (waitid(P_PGID, 999999, &info, WEXITED) != -1 || errno != ECHILD) {
        fputs("waitid reaped a child from an unrelated group\n", stderr);
        return 1;
    }
    if (waitpid(pid, NULL, 0) != pid) return 1;
    if (waitpid(0, NULL, WNOHANG) != -1) {
        fputs("waitpid(0) without children did not fail\n", stderr);
        return 1;
    }
    puts("process group waits passed");
    return 0;
}
