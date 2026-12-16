/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kzt-guest-tls.h"

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__,       \
                    __LINE__, #condition);                                   \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

#define BLOCK_BYTES 512
#define SENTINEL UINT8_C(0xa5)

static void check_block_untouched(const uint8_t *block)
{
    for (size_t index = 0; index < BLOCK_BYTES; ++index) {
        CHECK(block[index] == SENTINEL);
    }
}

static void check_only_cpu_id_written(const uint8_t *block,
                                      size_t cpu_id_offset)
{
    uint8_t expected[BLOCK_BYTES];
    uint32_t cpu_id = KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED;

    CHECK(cpu_id_offset <= BLOCK_BYTES - sizeof(cpu_id));
    memset(expected, SENTINEL, sizeof(expected));
    memcpy(expected + cpu_id_offset, &cpu_id, sizeof(cpu_id));
    CHECK(memcmp(block, expected, sizeof(expected)) == 0);
}

static void expect_rejected(uint8_t *block, uintptr_t static_start,
                            uintptr_t thread_pointer, size_t static_size,
                            intptr_t rseq_offset)
{
    memset(block, SENTINEL, BLOCK_BYTES);
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        static_start, thread_pointer, static_size, rseq_offset) == -1);
    check_block_untouched(block);
}

static void test_valid_layout_marks_only_cpu_id(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES, -160) == 0);
    check_only_cpu_id_written(
        block, BLOCK_BYTES - 160 + sizeof(uint32_t));
}

static void test_minimum_fitting_area_is_accepted(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES,
        -(intptr_t)KZT_GUEST_RSEQ_CPU_ID_OFFSET) == 0);
    check_only_cpu_id_written(
        block, BLOCK_BYTES - KZT_GUEST_RSEQ_CPU_ID_OFFSET +
                   sizeof(uint32_t));
}

static void test_rejects_non_negative_offset(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start, thread_pointer, BLOCK_BYTES, 0);
    expect_rejected(block, start, thread_pointer, BLOCK_BYTES, 64);
}

static void test_rejects_short_offset(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start, thread_pointer, BLOCK_BYTES, -4);
}

static void test_rejects_misaligned_offset(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start, thread_pointer, BLOCK_BYTES, -9);
}

static void test_rejects_intptr_min_offset(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start, thread_pointer, BLOCK_BYTES, INTPTR_MIN);
}

static void test_rejects_offset_outside_static_tls(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start, thread_pointer, BLOCK_BYTES,
                    -(intptr_t)(BLOCK_BYTES + 8));
    expect_rejected(block, start, thread_pointer, 64, -160);
}

static void test_rejects_area_below_static_start(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t thread_pointer = (uintptr_t)block + BLOCK_BYTES;
    uintptr_t static_start = (uintptr_t)block + 100;

    expect_rejected(block, static_start, thread_pointer, BLOCK_BYTES, -500);
}

static void test_rejects_inconsistent_static_bounds(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    expect_rejected(block, start + 256, start + 128, BLOCK_BYTES, -8);
    expect_rejected(block, start, thread_pointer, BLOCK_BYTES / 2, -8);
    expect_rejected(block, start, thread_pointer, 0, -8);
    expect_rejected(block, start, thread_pointer, UINTPTR_MAX, -8);
}

static void test_rejects_missing_thread_pointer(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));

    expect_rejected(block, 0x1000, 0, BLOCK_BYTES, -160);
}

int main(void)
{
    test_valid_layout_marks_only_cpu_id();
    test_minimum_fitting_area_is_accepted();
    test_rejects_non_negative_offset();
    test_rejects_short_offset();
    test_rejects_misaligned_offset();
    test_rejects_intptr_min_offset();
    test_rejects_offset_outside_static_tls();
    test_rejects_area_below_static_start();
    test_rejects_inconsistent_static_bounds();
    test_rejects_missing_thread_pointer();
    puts("kzt Guest TLS rseq unregistered marking tests: PASS");
    return 0;
}
