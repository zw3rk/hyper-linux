#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s (errno=%d)\n", \
                __FILE__, __LINE__, #expr, errno); \
        exit(1); \
    } \
} while (0)

static void send_byte(int fd)
{
    CHECK(write(fd, "x", 1) == 1);
}

static void receive_byte(int fd)
{
    char ch;
    CHECK(read(fd, &ch, 1) == 1);
}

struct race_state {
    pid_t child;
    int use_waitid;
    atomic_int attempts, stop, reaped, error;
};

static void *race_waiter(void *arg)
{
    struct race_state *state = arg;
    while (!atomic_load(&state->stop)) {
        int rc;
        if (state->use_waitid) {
            siginfo_t info = {0};
            rc = waitid(P_PGID, state->child, &info, WEXITED | WNOHANG);
            if (!rc && info.si_pid == state->child)
                atomic_store(&state->reaped, 1);
        } else {
            rc = waitpid(-state->child, NULL, WNOHANG);
            if (rc == state->child) atomic_store(&state->reaped, 1);
        }
        if (rc < 0 && errno != ECHILD && errno != EINTR)
            atomic_store(&state->error, errno);
        atomic_fetch_add(&state->attempts, 1);
    }
    return NULL;
}

static void test_group_wait_race(pid_t original_group, int use_waitid)
{
    for (int i = 0; i < 32; i++) {
        int release[2], status;
        CHECK(pipe(release) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) { receive_byte(release[0]); _exit(0); }
        CHECK(setpgid(child, child) == 0);
        struct race_state state = { .child = child, .use_waitid = use_waitid };
        pthread_t waiter;
        CHECK(pthread_create(&waiter, NULL, race_waiter, &state) == 0);
        while (!atomic_load(&state.attempts)) { }
        CHECK(setpgid(child, original_group) == 0);
        send_byte(release[1]);
        pid_t waited = waitpid(child, &status, 0);
        atomic_store(&state.stop, 1);
        CHECK(pthread_join(waiter, NULL) == 0);
        CHECK(!atomic_load(&state.error));
        CHECK(!atomic_load(&state.reaped));
        CHECK(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        close(release[0]); close(release[1]);
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--race-only")) {
        test_group_wait_race(getpgrp(), 0);
        test_group_wait_race(getpgrp(), 1);
        puts("process group race PASS");
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "exec-child")) {
        int ready = atoi(argv[2]), release = atoi(argv[3]);
        send_byte(ready);
        receive_byte(release);
        _exit(0);
    }

    pid_t group = getpgrp();
    CHECK(group > 0 && getpgid(0) == group);
    errno = 0;
    CHECK(getpgid(-1) == -1 && errno == ESRCH);

    int release[2];
    CHECK(pipe(release) == 0);
    pid_t first = fork();
    CHECK(first >= 0);
    if (!first) { receive_byte(release[0]); _exit(11); }
    CHECK(setpgid(first, first) == 0);
    CHECK(getpgid(first) == first);
    pid_t second = fork();
    CHECK(second >= 0);
    if (!second) { receive_byte(release[0]); _exit(12); }
    CHECK(getpgid(second) == group);

    siginfo_t info;
    memset(&info, 0xff, sizeof(info));
    CHECK(waitid(P_PGID, first, &info, WEXITED | WNOHANG) == 0);
    CHECK(info.si_pid == 0);
    CHECK(waitpid(-first, NULL, WNOHANG) == 0);
    errno = 0;
    CHECK(waitpid(-999999, NULL, WNOHANG) == -1 && errno == ECHILD);
    errno = 0;
    CHECK(waitid(P_PGID, 999999, &info, WEXITED | WNOHANG) == -1 &&
          errno == ECHILD);
    send_byte(release[1]);
    send_byte(release[1]);
    CHECK(waitid(P_PGID, first, &info, WEXITED | WNOWAIT) == 0);
    CHECK(info.si_pid == first && info.si_status == 11);
    int status;
    CHECK(waitpid(-first, &status, 0) == first && WEXITSTATUS(status) == 11);
    CHECK(waitid(P_PGID, 0, &info, WEXITED) == 0);
    CHECK(info.si_pid == second && info.si_status == 12);
    close(release[0]);
    close(release[1]);

    pid_t leader = fork();
    CHECK(leader >= 0);
    if (!leader) {
        CHECK(setpgid(0, 0) == 0);
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            CHECK(getpgid(0) == getppid());
            _exit(0);
        }
        CHECK(waitpid(0, &status, 0) == grandchild &&
              WIFEXITED(status) && WEXITSTATUS(status) == 0);
        _exit(0);
    }
    CHECK(waitpid(leader, &status, 0) == leader &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0);

    int ready[2];
    CHECK(pipe(ready) == 0 && pipe(release) == 0);
    pid_t session = fork();
    CHECK(session >= 0);
    if (!session) {
        CHECK(setsid() == getpid());
        CHECK(getpgid(0) == getpid());
        errno = 0;
        CHECK(setpgid(0, 0) == -1 && errno == EPERM);
        send_byte(ready[1]);
        receive_byte(release[0]);
        _exit(0);
    }
    receive_byte(ready[0]);
    CHECK(getpgid(session) == session);
    errno = 0;
    CHECK(setpgid(session, session) == -1 && errno == EPERM);
    send_byte(release[1]);
    CHECK(waitpid(-session, &status, 0) == session);
    close(ready[0]); close(ready[1]);
    close(release[0]); close(release[1]);

    CHECK(pipe(ready) == 0 && pipe(release) == 0);
    pid_t exec_child = fork();
    CHECK(exec_child >= 0);
    if (!exec_child) {
        char ready_fd[32], release_fd[32];
        snprintf(ready_fd, sizeof(ready_fd), "%d", ready[1]);
        snprintf(release_fd, sizeof(release_fd), "%d", release[0]);
        execl(argv[0], argv[0], "exec-child", ready_fd, release_fd, NULL);
        _exit(127);
    }
    receive_byte(ready[0]);
    CHECK(getpgid(exec_child) == group);
    errno = 0;
    CHECK(setpgid(exec_child, exec_child) == -1 && errno == EACCES);
    send_byte(release[1]);
    CHECK(waitpid(exec_child, &status, 0) == exec_child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0);
    test_group_wait_race(group, 0);
    test_group_wait_race(group, 1);
    puts("process group PASS");
    return 0;
}
