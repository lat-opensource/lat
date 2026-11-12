#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(long milliseconds)
{
    struct timespec delay = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * 1000000,
    };
    while (nanosleep(&delay, &delay) && errno == EINTR) {
    }
}

static int run_child_first(void)
{
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        puts("SESSION_CHILD_READY");
        fflush(stdout);
        sleep_ms(700);
        puts("SESSION_CHILD_EXIT");
        return 0;
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status)) {
        return 3;
    }
    sleep_ms(900);
    puts("SESSION_PARENT_EXIT");
    return 0;
}

static int run_parent_first(void)
{
    pid_t child = fork();
    if (child < 0) return 4;
    if (!child) {
        puts("SESSION_ORPHAN_READY");
        fflush(stdout);
        sleep_ms(1400);
        puts("SESSION_ORPHAN_EXIT");
        return 0;
    }
    puts("SESSION_PARENT_FIRST_EXIT");
    fflush(stdout);
    return 0;
}

static int run_exec(void)
{
    execl("/proc/self/exe", "/proc/self/exe", "exec-child", NULL);
    return 5;
}

static int run_fork_exec(void)
{
    pid_t child = fork();
    if (child < 0) return 7;
    if (!child) {
        int result = run_exec();
        _exit(result);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status)) {
        return 8;
    }
    puts("SESSION_FORK_EXEC_PARENT_EXIT");
    return 0;
}

static int run_hold(void)
{
    puts("SESSION_HOLD_READY");
    fflush(stdout);
    sleep_ms(30000);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 1;
    if (!strcmp(argv[1], "child-first")) return run_child_first();
    if (!strcmp(argv[1], "parent-first")) return run_parent_first();
    if (!strcmp(argv[1], "exec")) return run_exec();
    if (!strcmp(argv[1], "fork-exec")) return run_fork_exec();
    if (!strcmp(argv[1], "exec-child")) {
        puts("SESSION_EXEC_CHILD_READY");
        fflush(stdout);
        sleep_ms(1400);
        puts("SESSION_EXEC_CHILD_EXIT");
        return 0;
    }
    if (!strcmp(argv[1], "hold")) return run_hold();
    return 6;
}
