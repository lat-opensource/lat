#define _GNU_SOURCE
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static const unsigned char ret42[] = {0xb8, 42, 0, 0, 0, 0xc3};

static int wait_ok(pid_t child)
{
    int status;
    return child > 0 && waitpid(child, &status, 0) == child &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "after-exec") == 0) return 0;
    if (argc != 2) return 1;
    size_t size = 4096;
    int fd = open(argv[1], O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, size) || write(fd, ret42, sizeof(ret42)) != sizeof(ret42)) {
        return 2;
    }
    void *file = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    close(fd);
    void *anon = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (file == MAP_FAILED || anon == MAP_FAILED) return 3;
    memcpy(anon, ret42, sizeof(ret42));
    if (mprotect(anon, size, PROT_READ | PROT_EXEC)) return 4;
    if (((int (*)(void))file)() != 42 || ((int (*)(void))anon)() != 42) return 5;

    /* This child exits before the parent's ready marker. */
    pid_t child = fork();
    if (!child) _exit(0);
    if (!wait_ok(child)) return 6;

    child = fork();
    if (!child) {
        char *const next[] = {argv[0], "after-exec", NULL};
        extern char **environ;
        execve("/latc-aot-v2-nonexistent", next, environ);
        execve(argv[0], next, environ);
        _exit(7);
    }
    if (!wait_ok(child)) return 8;
    static const char ready[] = "COVERAGE_READY\n";
    return write(STDERR_FILENO, ready, sizeof(ready) - 1) != sizeof(ready) - 1;
}
