#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int count = argc > 1 ? atoi(argv[1]) : 300;
    for (int i = 0; i < count; i++) {
        pid_t pid = fork();
        if (pid < 0)
            return 2;
        if (!pid)
            _exit(i & 0x7f);
        int status;
        pid_t got = waitpid(-1, &status, 0);
        if (got != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status) != (i & 0x7f)) {
            fprintf(stderr, "exit storm: child %d: got %d status %x\n",
                    i, got, status);
            return 3;
        }
    }
    printf("exit storm passed (%d children)\n", count);
    return 0;
}
