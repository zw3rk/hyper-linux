#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct entry {
    unsigned long long ino;
    long long off;
    unsigned short len;
    unsigned char type;
    char name[];
};

struct reader {
    int fd;
    atomic_int *seen;
    atomic_int *failed;
};

static void *read_directory(void *arg)
{
    struct reader *reader = arg;
    char buf[64];
    for (;;) {
        int n = syscall(SYS_getdents64, reader->fd, buf, sizeof(buf));
        if (n < 0) {
            atomic_store(reader->failed, 1);
            return NULL;
        }
        if (!n) return NULL;
        for (int i = 0; i < n;) {
            struct entry *e = (void *)(buf + i);
            int number;
            if (sscanf(e->name, "item-%d", &number) == 1) {
                if (number < 0 || number >= 200 ||
                    atomic_fetch_add(&reader->seen[number], 1))
                    atomic_store(reader->failed, 1);
            }
            i += e->len;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    int fd = open(argv[1], O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 2;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (copy < 0) return 3;
    char buf[256];
    int seen[200] = {0}, total = 0;
    for (int turn = 0;; turn++) {
        int n = syscall(SYS_getdents64, turn % 2 ? copy : fd, buf, sizeof(buf));
        if (n < 0) return 4;
        if (!n) break;
        for (int i = 0; i < n;) {
            struct entry *e = (void *)(buf + i);
            int number;
            if (sscanf(e->name, "item-%d", &number) == 1) {
                if (number < 0 || number >= 200 || seen[number]++) return 5;
                total++;
            }
            i += e->len;
        }
    }
    if (total != 200) {
        fprintf(stderr, "directory duplication lost entries: %d/200\n", total);
        return 6;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) return 9;
    atomic_int concurrent_seen[200] = {0};
    atomic_int failed = 0;
    struct reader readers[2] = {
        {fd, concurrent_seen, &failed}, {copy, concurrent_seen, &failed},
    };
    pthread_t threads[2];
    if (pthread_create(&threads[0], NULL, read_directory, &readers[0]) ||
        pthread_create(&threads[1], NULL, read_directory, &readers[1]))
        return 10;
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    for (int i = 0; i < 200; i++)
        if (atomic_load(&concurrent_seen[i]) != 1) atomic_store(&failed, 1);
    if (atomic_load(&failed)) return 11;
    if (lseek(copy, 0, SEEK_SET) != 0 || close(fd)) return 7;
    if (syscall(SYS_getdents64, copy, buf, sizeof(buf)) <= 0) return 8;
    close(copy);
    puts("directory duplication passed");
    return 0;
}
