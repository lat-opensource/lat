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

static void test_valid_layout_marks_only_cpu_id(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;
    uint32_t *rseq;

    memset(block, 0xa5, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES, -160) == 0);
    rseq = (uint32_t *)(thread_pointer - 160);
    CHECK(rseq[0] == UINT32_C(0xa5a5a5a5));
    CHECK(rseq[1] == KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED);
}

static void test_minimum_fitting_area_is_accepted(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;
    uint32_t *rseq;

    memset(block, 0x5a, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES,
        -(intptr_t)KZT_GUEST_RSEQ_CPU_ID_OFFSET) == 0);
    rseq = (uint32_t *)(thread_pointer - KZT_GUEST_RSEQ_CPU_ID_OFFSET);
    CHECK(rseq[1] == KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED);
}

static void test_rejects_non_negative_offset(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES, 0) == -1);
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES, 64) == -1);
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES, -4) == -1);
}

static void test_rejects_offset_outside_static_tls(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t start = (uintptr_t)block;
    uintptr_t thread_pointer = start + BLOCK_BYTES;

    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, BLOCK_BYTES,
        -(intptr_t)(BLOCK_BYTES + 8)) == -1);
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        start, thread_pointer, 64, -160) == -1);
}

static void test_rejects_area_below_static_start(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    uintptr_t thread_pointer = (uintptr_t)block + BLOCK_BYTES;
    uintptr_t static_start = (uintptr_t)block + 100;

    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        static_start, thread_pointer, BLOCK_BYTES, -500) == -1);
}

static void test_rejects_missing_thread_pointer(void)
{
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        0x1000, 0, BLOCK_BYTES, -160) == -1);
}

int main(void)
{
    test_valid_layout_marks_only_cpu_id();
    test_minimum_fitting_area_is_accepted();
    test_rejects_non_negative_offset();
    test_rejects_offset_outside_static_tls();
    test_rejects_area_below_static_start();
    test_rejects_missing_thread_pointer();
    puts("kzt Guest TLS rseq unregistered marking tests: PASS");
    return 0;
}
