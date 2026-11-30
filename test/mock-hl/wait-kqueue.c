#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static atomic_int ready;

struct result {
    pid_t pid;
    int status;
    int error;
};

static void *waiter(void *argument)
{
    struct result *result = argument;
    atomic_fetch_add(&ready, 1);
    result->pid = waitpid(-1, &result->status, 0);
    result->error = errno;
    return NULL;
}

int main(int argc, char **argv)
{
    (void)argv;
    int gate[2];
    if (pipe(gate))
        return 1;
    pid_t pid = fork();
    if (pid < 0)
        return 2;
    if (!pid) {
        close(gate[1]);
        char byte;
        read(gate[0], &byte, 1);
        _exit(19);
    }
    close(gate[0]);
    pthread_t threads[2];
    struct result results[2] = {0};
    int count = argc > 1 ? 1 : 2;
    for (int i = 0; i < count; i++)
        if (pthread_create(&threads[i], NULL, waiter, &results[i]))
            return 3;
    while (atomic_load(&ready) != count)
        usleep(1000);
    usleep(100000);
    if (argc > 1) {
        syscall(SYS_exit_group, 23);
        return 4;
    }
    if (write(gate[1], "x", 1) != 1)
        return 5;
    close(gate[1]);
    for (int i = 0; i < count; i++)
        if (pthread_join(threads[i], NULL))
            return 6;
    int reaped = 0, no_child = 0;
    for (int i = 0; i < count; i++) {
        if (results[i].pid == pid && WIFEXITED(results[i].status) &&
            WEXITSTATUS(results[i].status) == 19)
            reaped++;
        else if (results[i].pid == -1 && results[i].error == ECHILD)
            no_child++;
    }
    if (reaped != 1 || no_child != 1) {
        fprintf(stderr, "competing waits: pid=%d/%d error=%d/%d\n",
                results[0].pid, results[1].pid,
                results[0].error, results[1].error);
        return 7;
    }
    puts("competing child waits passed");
    return 0;
}
