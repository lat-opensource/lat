/*
 * SPDX-FileCopyrightText: 2021-2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/**
 * @file latx-signal.c
 * @author Hanlu Li <heuleehanlu@gmail.com>
 * @brief For JRRA-unlink
 */
#include "common.h"
#include "translate.h"
#include "latx-signal.h"
#include "loongarch-extcontext.h"

#ifdef CONFIG_LATX_TU
void unlink_tu_jmp(TranslationBlock *tb) 
{
    uintptr_t jmp_rx = (uintptr_t)tb->tc.ptr + tb->tu_jmp[TU_TB_INDEX_TARGET];
    uintptr_t jmp_rw = jmp_rx - tcg_splitwx_diff;
    uintptr_t addr = (uintptr_t)tb->tc.ptr + tb->tu_unlink.stub_offset;
    b_to_addr(jmp_rx, jmp_rw, addr);
}
#endif

bool tb_is_unlink(TranslationBlock *tb, int index)
{
    if (index == 0) {
        return (tb->bool_flags & SIGNAL_UNLINK0) ? true :false;
    } else {
        return (tb->bool_flags & SIGNAL_UNLINK1) ? true :false;
    }
}

bool tb_need_relink(TranslationBlock *tb, int index)
{
    if (index == 0) {
        return (tb->bool_flags & SIGNAL_RELINK0) ? true :false;
    } else {
        return (tb->bool_flags & SIGNAL_RELINK1) ? true :false;
    }
}

void set_tb_unlink_flag(TranslationBlock *tb, int index)
{
    if (index == 0) {
        tb->bool_flags &=  ~SIGNAL_RELINK0;
        tb->bool_flags |=  SIGNAL_UNLINK0;
    } else {
        tb->bool_flags &=  ~SIGNAL_RELINK1;
        tb->bool_flags |=  SIGNAL_UNLINK1;
    }
}

void set_tb_relink_flag(TranslationBlock *tb, int index)
{
    if (index == 0) {
        tb->bool_flags &=  ~SIGNAL_UNLINK0;
        tb->bool_flags |=  SIGNAL_RELINK0;
    } else {
        tb->bool_flags &=  ~SIGNAL_UNLINK1;
        tb->bool_flags |=  SIGNAL_RELINK1;
    }
}

void clear_signal_link_flag(TranslationBlock *tb, int index)
{
    if (index == 0) {
        tb->bool_flags &=  ~(SIGNAL_UNLINK0 | SIGNAL_RELINK0);
    } else {
        tb->bool_flags &=  ~(SIGNAL_UNLINK1 | SIGNAL_RELINK1);
    }
}

void unlink_direct_jmp(TranslationBlock *tb) /* TODO */
{
#ifdef CONFIG_LATX_TU
    if (use_tu_jmp(tb)) {
        assert(tb->tu_jmp[TU_TB_INDEX_TARGET] != TB_JMP_RESET_OFFSET_INVALID);
        unlink_tu_jmp(tb);
        return;
    }
#endif
    /* A signal handler cannot safely update the destination jump list. */
    if (tb->jmp_reset_offset[0] != TB_JMP_RESET_OFFSET_INVALID) {
        tb_reset_jump(tb, 0);
        set_tb_unlink_flag(tb, 0);
    }
    if (tb->jmp_reset_offset[1] != TB_JMP_RESET_OFFSET_INVALID) {
        tb_reset_jump(tb, 1);
        set_tb_unlink_flag(tb, 1);
    }
}

static void interrupt_indirect_glue(ucontext_t *uc, uintptr_t glue,
                                    uintptr_t end)
{
    uintptr_t pc = UC_PC(uc);
    if (pc < glue || pc >= end || end - glue <= LATX_INDIRECT_EXIT_GUARD_SIZE) {
        return;
    }

    /* The guard's forward BNE encodes the end of both cache hit paths. */
    const uint32_t *guard = (const uint32_t *)glue;
    uint32_t load = guard[0];
    uint32_t branch = guard[1];
    if ((load & 0xffc00000u) != 0x2a400000u ||
        (branch & 0xfc00001fu) != 0x5c000000u ||
        (load & 31) != ((branch >> 5) & 31)) {
        return;
    }
    int32_t words = sextract32(branch, 10, 16);
    if (words <= 0) {
        return;
    }
    uintptr_t miss_offset = (1 + words) * sizeof(uint32_t);
    if (miss_offset <= end - glue - sizeof(uint32_t) && pc - glue < miss_offset) {
        /* The interrupted lookup only clobbered scratch registers, not UD1. */
        UC_PC(uc) = glue + miss_offset;
    }
}

static void interrupt_indirect_jmp(TranslationBlock *tb, ucontext_t *uc)
{
    uintptr_t tc_ptr = (uintptr_t)tb->tc.ptr;
    uintptr_t glue = tc_ptr + tb->jmp_indirect;

#ifdef CONFIG_LATX_JRRA
#define SCR_MASK 0xffffff80
#define SCR_CODE 0x00000c00

#ifndef CONFIG_LOONGARCH_NEW_WORLD
    /* clear scr0 */
    UC_SCR(uc)[0] = 0;
#else
    struct extctx_layout extctx;
    memset(&extctx, 0, sizeof(extctx));
    parse_extcontext(uc, &extctx);
    uint64_t zero = 0;
    UC_SET_SCR(&extctx, 0, &zero, uint64_t);
#endif
    /*
     *                  scr2gr    itmp0,$scr0
     *                / bne       itmp0,$x,3
     * set epc to b -   scr2gr    itmp0,$scr1
     *                \ jirl      $zero,itmp0,0
     *    glue    -->   ld.hu ...
     */

    const uint32_t *entry = (const uint32_t *)glue;
    if (tb->jmp_indirect >= 4 * sizeof(*entry) &&
        UC_PC(uc) > glue - 4 * sizeof(*entry) && UC_PC(uc) < glue) {
        uint32_t insn_scr0 = entry[-4];
        uint32_t insn_scr1 = entry[-2];
        if ((insn_scr0 & SCR_MASK) == SCR_CODE &&
            (insn_scr1 & SCR_MASK) == SCR_CODE) {
            UC_PC(uc) = glue;
        }
    }
#endif

    interrupt_indirect_glue(uc, glue, tc_ptr + tb->tc.size);
}

static void unlink_tb_jmp(TranslationBlock *current_tb, ucontext_t *uc)
{
#ifdef CONFIG_LATX_TU
    if (current_tb->bool_flags & IS_TU_SPLIT) {
        TranslationBlock *next_tb = current_tb;
        /* The split TB cannot be unlinked, so we need to found an unsplit TB. */
        while (next_tb && (next_tb->bool_flags & IS_TU_SPLIT)) {
            uintptr_t next_pc = (uintptr_t) current_tb->tc.ptr + current_tb->tc.size + 1;
            next_tb = tcg_tb_lookup(next_pc);
            if (next_tb) {
                current_tb = next_tb;
            }
        }
    }
    if (use_tu_jmp(current_tb)) {
        assert(current_tb->tu_jmp[TU_TB_INDEX_TARGET] != TB_JMP_RESET_OFFSET_INVALID);
        unlink_tu_jmp(current_tb);
        return;
    }
#endif
    if (use_indirect_jmp(current_tb) &&
        current_tb->jmp_indirect != TB_JMP_RESET_OFFSET_INVALID &&
        current_tb->jmp_indirect < current_tb->tc.size &&
        !(current_tb->jmp_indirect & (sizeof(uint32_t) - 1))) {
        interrupt_indirect_jmp(current_tb, uc);
    } else {
        unlink_direct_jmp(current_tb);
    }
}

void tb_exit_to_qemu(ucontext_t *uc)
{
    TranslationBlock *current_tb = NULL;
    uintptr_t pc = (uintptr_t)UC_PC(uc);

    current_tb = tcg_tb_lookup(pc);
    if (current_tb) {
        unlink_tb_jmp(current_tb, uc);
    } else if (pc >= indirect_jmp_glue && pc < ss_match_fail_native) {
        interrupt_indirect_glue(uc, indirect_jmp_glue, ss_match_fail_native);
    } else {
        /*
         * A leaf C helper is called directly from translated code, so the
         * saved return address points into its translated caller. A lookup
         * miss means the signal did not interrupt such a helper, so it is
         * safe to leave every TB linked as before.
         */
        current_tb = tcg_tb_lookup(UC_GR(uc)[1] - sizeof(uint32_t));
        if (current_tb) {
            unlink_tb_jmp(current_tb, uc);
        } else {
#ifdef SIGNAL_UNLINK_DBG
            fprintf(stderr, "lhl-debug %s current_tb NULL pid %d\n", __func__, getpid());
#endif
        }
    }
}
