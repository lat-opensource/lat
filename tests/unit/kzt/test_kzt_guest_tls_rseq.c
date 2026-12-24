/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kzt-guest-tls.h"

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__,           \
                    __LINE__, #condition);                                   \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

#define BLOCK_BYTES 4096
#define TLS_BELOW_BYTES 1024
#define TCB_BYTES (BLOCK_BYTES - TLS_BELOW_BYTES)
#define TEST_TCBHEAD_SIZE 80
#define TEST_TID_OFFSET 720
#define TEST_ROBUST_PREV_OFFSET 728
#define TEST_ROBUST_HEAD_OFFSET 736
#define TEST_ROBUST_HEAD_SIZE 24
#define SENTINEL UINT8_C(0xa5)

static kzt_guest_tls_rseq_layout_t make_layout(uint8_t *block)
{
    uintptr_t start = (uintptr_t)block;

    return (kzt_guest_tls_rseq_layout_t) {
        .static_start = start,
        .thread_pointer = start + TLS_BELOW_BYTES,
        .static_size = BLOCK_BYTES,
        .tcbhead_size = TEST_TCBHEAD_SIZE,
        .tid_offset = TEST_TID_OFFSET,
        .robust_prev_offset = TEST_ROBUST_PREV_OFFSET,
        .robust_head_offset = TEST_ROBUST_HEAD_OFFSET,
        .robust_head_size = TEST_ROBUST_HEAD_SIZE,
    };
}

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

static void expect_rejected(uint8_t *block,
                            const kzt_guest_tls_rseq_layout_t *layout,
                            intptr_t rseq_offset)
{
    memset(block, SENTINEL, BLOCK_BYTES);
    CHECK(kzt_guest_tls_rseq_mark_unregistered(layout, rseq_offset) == -1);
    check_block_untouched(block);
}

static void test_valid_negative_layout_marks_only_cpu_id(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(&layout, -160) == 0);
    check_only_cpu_id_written(
        block, TLS_BELOW_BYTES - 160 + KZT_GUEST_RSEQ_CPU_ID_OFFSET);
}

static void test_minimum_negative_area_is_accepted(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        &layout, -(intptr_t)KZT_GUEST_RSEQ_MIN_SIZE) == 0);
    check_only_cpu_id_written(
        block,
        TLS_BELOW_BYTES - KZT_GUEST_RSEQ_MIN_SIZE +
            KZT_GUEST_RSEQ_CPU_ID_OFFSET);
}

static void test_valid_positive_layout_marks_only_cpu_id(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(&layout, 2464) == 0);
    check_only_cpu_id_written(
        block, TLS_BELOW_BYTES + 2464 + KZT_GUEST_RSEQ_CPU_ID_OFFSET);

    /* Highest aligned positive slot within TCB: TCB_BYTES - 32. */
    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(
        &layout, (intptr_t)(TCB_BYTES - KZT_GUEST_RSEQ_MIN_SIZE)) == 0);
    check_only_cpu_id_written(
        block,
        TLS_BELOW_BYTES + TCB_BYTES - KZT_GUEST_RSEQ_MIN_SIZE +
            KZT_GUEST_RSEQ_CPU_ID_OFFSET);
}

static void test_rejects_zero_and_tcbhead_overlap(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    expect_rejected(block, &layout, 0);
    expect_rejected(block, &layout, 32);
    expect_rejected(block, &layout, 64);
}

static void test_rejects_known_tcb_field_overlaps(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    /* 704..736 overlaps tid (720..724) and robust_prev (728..736). */
    expect_rejected(block, &layout, 704);
    /* 736..768 overlaps robust_head (736..760). */
    expect_rejected(block, &layout, 736);
    /* 768..800 is clear of robust_head (736..760) and 32-byte aligned. */
    memset(block, SENTINEL, sizeof(block));
    CHECK(kzt_guest_tls_rseq_mark_unregistered(&layout, 768) == 0);
    check_only_cpu_id_written(
        block, TLS_BELOW_BYTES + 768 + KZT_GUEST_RSEQ_CPU_ID_OFFSET);
}

static void test_rejects_short_and_misaligned_offsets(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    expect_rejected(block, &layout, -4);
    expect_rejected(block, &layout, -8);
    expect_rejected(block, &layout, -16);
    expect_rejected(block, &layout, -36);
    expect_rejected(block, &layout, -48);
    expect_rejected(block, &layout, 96 + 4);
    expect_rejected(block, &layout, 96 + 16);
}

static void test_rejects_extreme_offsets(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    expect_rejected(block, &layout, INTPTR_MIN);
    expect_rejected(block, &layout, INTPTR_MAX);
}

static void test_rejects_offsets_outside_static_block(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout = make_layout(block);

    expect_rejected(block, &layout, -(intptr_t)(TLS_BELOW_BYTES + 32));
    expect_rejected(block, &layout, (intptr_t)TCB_BYTES);
    expect_rejected(block, &layout, (intptr_t)(TCB_BYTES - 16));
    expect_rejected(block, &layout, (intptr_t)(TCB_BYTES + 32));
}

static void test_rejects_inconsistent_bounds_and_null_inputs(void)
{
    static uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));
    kzt_guest_tls_rseq_layout_t layout;

    CHECK(kzt_guest_tls_rseq_mark_unregistered(NULL, -160) == -1);

    layout = make_layout(block);
    layout.thread_pointer = 0;
    expect_rejected(block, &layout, -160);

    layout = make_layout(block);
    layout.static_start = 0;
    expect_rejected(block, &layout, -160);

    layout = make_layout(block);
    layout.thread_pointer = layout.static_start - 32;
    expect_rejected(block, &layout, -32);

    layout = make_layout(block);
    layout.static_size = TLS_BELOW_BYTES / 2;
    expect_rejected(block, &layout, -32);

    layout = make_layout(block);
    layout.static_size = 0;
    expect_rejected(block, &layout, -32);

    layout = make_layout(block);
    layout.static_size = UINTPTR_MAX;
    expect_rejected(block, &layout, -32);

    layout = make_layout(block);
    layout.tcbhead_size = 0;
    expect_rejected(block, &layout, 2464);

    layout = make_layout(block);
    layout.robust_head_size = 0;
    expect_rejected(block, &layout, 2464);
}

int main(void)
{
    test_valid_negative_layout_marks_only_cpu_id();
    test_minimum_negative_area_is_accepted();
    test_valid_positive_layout_marks_only_cpu_id();
    test_rejects_zero_and_tcbhead_overlap();
    test_rejects_known_tcb_field_overlaps();
    test_rejects_short_and_misaligned_offsets();
    test_rejects_extreme_offsets();
    test_rejects_offsets_outside_static_block();
    test_rejects_inconsistent_bounds_and_null_inputs();
    puts("kzt Guest TLS rseq unregistered marking tests: PASS");
    return 0;
}
