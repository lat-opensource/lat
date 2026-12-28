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

static int run_delayed_exit(void)
{
    puts("SESSION_DELAYED_READY");
    fflush(stdout);
    sleep_ms(2500);
    puts("SESSION_DELAYED_EXIT");
    return 0;
}

__attribute__((noinline, noclone)) static int restart_phase_two(int seed)
{
    volatile unsigned values[2048];
    unsigned value = (unsigned)seed;
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        value = value * 1664525u + 1013904223u;
        values[i] = value;
    }
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i += 16) {
        value ^= values[i];
    }
    return (int)value;
}

static int run_restart(void)
{
    puts("SESSION_RESTART_PHASE_ONE");
    fflush(stdout);
    sleep_ms(2500);
    int value = restart_phase_two(17);
    printf("SESSION_RESTART_PHASE_TWO value=%d\n", value);
    fflush(stdout);
    sleep_ms(2500);
    return value == restart_phase_two(17) ? 0 : 9;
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
    if (!strcmp(argv[1], "delayed-exit")) return run_delayed_exit();
    if (!strcmp(argv[1], "restart")) return run_restart();
    return 6;
}
