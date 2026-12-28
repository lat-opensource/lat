#!/usr/bin/env python3
"""Exercise AOT TB metadata sizing and translation-buffer exhaustion."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def extract(path, start, end):
    text = path.read_text()
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


def main():
    root = Path(__file__).resolve().parents[3]
    functions = extract(root / "accel/tcg/translate-all.c",
                        "static size_t aot_tb_metadata_size(",
                        "/* Must be called before using the QEMU cpus.")
    functions += extract(root / "tcg/tcg.c",
                         "static bool tcg_region_alloc(TCGContext *s)",
                         "bool tcg_region_alloc_aot(")
    harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "latc-aot-status.h"
#define CONFIG_USER_ONLY 1
#define CONFIG_LATX_TU 1
#define MAX_TB_IN_CACHE 510
#define TCG_HIGHWATER 1024
#define QEMU_ALIGN_UP(n, a) (((n) + (a) - 1) & ~((a) - 1))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define error_report(...) fprintf(stderr, __VA_ARGS__)
typedef struct { char data[248]; } TranslationBlock;
struct separated_data { char data[160]; };
typedef struct { size_t code_gen_buffer_size; } TCGContext;
static struct {
    int lock;
    unsigned int current;
    unsigned int n;
    size_t agg_size_full;
} region;
static bool exhausted;
static void qemu_mutex_lock(int *p) { (void)p; }
static void qemu_mutex_unlock(int *p) { (void)p; }
static bool tcg_region_alloc__locked(TCGContext *s)
{ (void)s; return exhausted; }
static unsigned int threads = 8;
static unsigned int tcg_aot_thread_count(void) { return threads; }
static size_t qemu_icache_linesize = 64;
static uint64_t export_keys;
uint64_t latc_aot_export_tb_count(void) { return export_keys; }
static int g_strcmp0(const char *a, const char *b)
{ return a ? (b ? strcmp(a, b) : 1) : -!!b; }
'''
    checks = r'''
static void expect_failure(unsigned which)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        TCGContext ctx = {4096};
        if (which == 0) {
            export_keys = UINT64_MAX;
            aot_tb_metadata_size(4096);
        } else {
            exhausted = true;
            tcg_region_alloc(&ctx);
        }
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) ==
           (which == 1 ? LATC_EXIT_CODE_BUFFER_EXHAUSTED : EXIT_FAILURE));
}

int main(void)
{
    TCGContext ctx = {4096};
    unsetenv("LATC_EMIT_AOT");
    assert(aot_tb_metadata_size(4096) == 4096);
    setenv("LATC_EMIT_AOT", "1", 1);
    export_keys = 1575385;
    for (threads = 1; threads <= 32; threads++) {
        size_t size = aot_tb_metadata_size(4096);
        assert(size / (2 * threads) / 448 >=
               (export_keys + threads - 1) / threads + 2 * MAX_TB_IN_CACHE);
    }
    threads = 8;
    exhausted = false;
    assert(!tcg_region_alloc(&ctx));
    assert(region.agg_size_full == 4096 - TCG_HIGHWATER);
    expect_failure(0);
    expect_failure(1);
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="latc-metadata-") as temp:
        path = Path(temp)
        (path / "test.c").write_text(harness + functions + checks)
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu99", "-Wall", "-Wextra", "-Werror",
            "-I", str(root / "include"),
            str(path / "test.c"),
            "-o", str(path / "test"),
        ], check=True)
        subprocess.run([str(path / "test")], check=True)
    print("test-aot-metadata-buffer: PASS")


if __name__ == "__main__":
    main()
