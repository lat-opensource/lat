#define _GNU_SOURCE
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <latc-aot-v2-coverage.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
        perror("clock_gettime");
        return 0;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "create") && strcmp(argv[1], "close") &&
                     strcmp(argv[1], "wait-close"))) {
        fprintf(stderr, "usage: %s create|close|wait-close path\n", argv[0]);
        return 2;
    }
    bool create = !strcmp(argv[1], "create");
    bool wait = !strcmp(argv[1], "wait-close");
    int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    int fd = open(argv[2], flags | (create ? O_EXCL | O_CREAT : 0), 0600);
    struct stat st;
    if (fd < 0 || (create && ftruncate(fd, sizeof(LatcCoverage))) ||
        fstat(fd, &st)) {
        perror(argv[2]);
        return 1;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) ||
        st.st_size != (off_t)sizeof(LatcCoverage)) {
        fprintf(stderr, "invalid coverage arena file\n");
        return 1;
    }
    LatcCoverage *c = mmap(NULL, sizeof(*c), PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, 0);
    close(fd);
    if (c == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    if (create) {
        latc_coverage_open(c);
        return 0;
    }
    if (c->magic != LATC_COVERAGE_MAGIC || c->size != sizeof(*c)) {
        fprintf(stderr, "invalid coverage layout\n");
        return 1;
    }
    if (wait) {
        puts("armed");
        fflush(stdout);
        if (getchar() != '1') {
            return 1;
        }
    }
    uint64_t begin = now_ns();
    if (!begin || !latc_coverage_close(c)) {
        return 1;
    }
    uint64_t end = now_ns();
    printf("%" PRIu64 "\t%" PRIu64 "\n", begin, end);
    return end == 0;
}
