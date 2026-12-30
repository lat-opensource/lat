/*
 * SPDX-FileCopyrightText: 2021-2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "lsenv.h"
#include "qemu/error-report.h"
#include "hbr.h"
#include "reg-alloc.h"
#include "flag-lbt.h"
#include <string.h>
#include "latx-options.h"
#include "fpu/softfloat.h"
#include "profile.h"
#include "translate.h"
#include "runtime-trace.h"
#include "exec/translate-all.h"
#include "ir2-relocate.h"
#include "tu.h"
#include "imm-cache.h"
#include "latx-smc.h"
#include "jrra.h"
#include "latx-native-asm.h"

extern void *helper_tb_lookup_ptr(CPUArchState *);
static int ss_generate_match_fail_native_code(void* code_buf);
#if defined(CONFIG_LATX_KZT)
uintptr_t kzt_get_alternate_pc(uintptr_t addr)
{
    if (!latx_kzt_runtime_enabled() || addr < reserved_va) {
        return addr;
    }
    return (uintptr_t)getAlternate((void *)addr);
}
#endif

/*To reuse qemu's tb chaining code, we take the same way of epilogue treating,
 *context_switch_native_to_bt_ret_0 and context_switch_native_to_bt share code.
 *
 * context_swtich_native_to_bt_ret_0:
 *    mov v0, zer0
 * context_switch_native_to_bt:
 *    other instructions
 *    ...
 * to support chaining, we generate code roughly like below:
 *
 * 1. unconditional jmps and normal branches
 *
 *   <tb_ptr = tb | <succ_id> or exit flag>
 *   j <pc> + 8 #will be rewritten in tb_add_jump to target tb's native code
 *   nop
 *   j context_switch_native_to_bt
 *   mov v0, tb_ptr
 *
 * 2. indirection jmps and ret
 *
 *   <save pc to env>
 *   <save mapped regs>
 *   load t9, &helper_lookup_tb_ptr
 *   jalr t9
 *   nop
 *   <allocate tmp reg>
 *   mov tmp, v0
 *   <recover mapped regs>
 *   jr tmp #tmp == target tb code addr or context_switch_native_bt_ret_0
 *   nop
 *
 *When context_switch_native_to_bt return to qemu code, ret address will be:
 * 1. if chaining is ok: last executed TB | flags
 * 2. zero | flags
 *
 * flags is <succid> for now
 */

ADDR context_switch_bt_to_native;
ADDR context_switch_native_to_bt_ret_0;
ADDR context_switch_native_to_bt_ret_id_3;
ADDR context_switch_native_to_bt_ret_id_1;
ADDR context_switch_native_to_bt_ret_id_0;
ADDR context_switch_native_to_bt;
ADDR ss_match_fail_native;
void *interpret_glue;

ADDR native_rotate_fpu_by; /* native_rotate_fpu_by(step, return_address) */
ADDR indirect_jmp_glue;
ADDR parallel_indirect_jmp_glue;

#ifndef TARGET_X86_64
int GPR_USEDEF_TO_SAVE = 0x7;
int FPR_USEDEF_TO_SAVE = 0xff;
int XMM_USEDEF_TO_SAVE = 0xff;
#else
int GPR_USEDEF_TO_SAVE = 0xff07;
int FPR_USEDEF_TO_SAVE = 0xff;
int XMM_USEDEF_TO_SAVE = 0xffff;
#endif

struct lat_lock lat_lock[16];

void tr_init(void *tb)
{
    TRANSLATION_DATA *t = lsenv->tr_data;
    //int i = 0;

    /* set current tb and ir1 */
    lsassertm(t->curr_tb == NULL,
              "trying to translate (TB*)%p before (TB*)%p finishes.\n", tb,
              t->curr_tb);
    t->curr_tb = tb;
    t->curr_ir1_inst = NULL;
    t->ymmh_zero_pending = 0;
    t->ymmh_synced = 0;
    t->ymmh_mode = YMMH_UNKNOWN;
    if (tb) {
        ((TranslationBlock *)tb)->ymmh_guard = 0;
    }

    /* Each TB must establish its own native SSE rounding mode. */
    t->sse_rounding_prepared = false;

    /* register allocation init */
    ra_free_all();

    /* reset ir2 array */
    if (t->ir2_inst_array == NULL) {
        lsassert(t->ir2_inst_num_max == 0);
        t->ir2_inst_array = (IR2_INST *)mm_calloc(400, sizeof(IR2_INST));
        t->ir2_inst_num_max = 400;
    }
    t->ir2_inst_num_current = 0;
    t->real_ir2_inst_num = 0;

    /* reset ir2 first/last/num */
    t->first_ir2 = NULL;
    t->last_ir2 = NULL;

    /* label number */
    t->label_num = 0;
    /* data number */
    t->data_num = 0;

    /* top in translator */
    if (tb == NULL) {
        t->curr_top = 0;
    }

    if (t->imm_cache == NULL) {
        /* Context-switch generation can clear the cache before the first TB
         * initializes it.  An empty cache must have cache_count == 0. */
        t->imm_cache = (IMM_CACHE *)mm_calloc(1, sizeof(IMM_CACHE));
        t->imm_cache->bucket = (IMM_CACHE_BUCKET *)mm_calloc(
            CACHE_MAX_CAPACITY, sizeof(IMM_CACHE_BUCKET));
    }
    t->aes_table_kind = 0;
}

void tr_fini(bool check_the_extension)
{
    TRANSLATION_DATA *t = lsenv->tr_data;
    /* set current tb and ir1 */
    t->curr_tb = NULL;
    t->curr_ir1_inst = NULL;

    /* reset ir2 array */
    t->ir2_inst_num_current = 0;
    t->real_ir2_inst_num = 0;

    /* reset ir2 first/last/num */
    t->first_ir2 = NULL;
    t->last_ir2 = NULL;

    /* label number */
    t->label_num = 0;
    /* data number */
    t->data_num = 0;

    /* top in translator */
    t->curr_top = 0;
}

/* func to access QEMU's data */
static inline uint8_t cpu_read_code_via_qemu(void *cpu, ADDRX pc)
{
    return cpu_ldub_code((CPUX86State *)cpu, (target_ulong)pc);
}

#ifdef CONFIG_LATX_TU
static char insn_info[MAX_IR1_IN_TU * IR1_INST_SIZE] = {0};
static IR1_INST ir1_list_rel[MAX_IR1_IN_TU];
#else
/* we creat an array to fill all 255 ir1's info. */
#ifdef CONFIG_LATX_TU
static char insn_info[MAX_TB_IN_TU * MAX_IR1_NUM_PER_TB * IR1_INST_SIZE] = {0};
#else
static char insn_info[MAX_IR1_NUM_PER_TB * IR1_INST_SIZE] = {0};
#endif
static IR1_INST ir1_list[MAX_IR1_NUM_PER_TB];
#endif

IR1_INST *get_ir1_list(struct TranslationBlock *tb, ADDRX pc, int max_insns)
{
    static uint8_t inst_cache[TCG_MAX_INSNS];
    uint8_t  *pins = inst_cache;
    IR1_INST *pir1 = NULL;
    void *pir1_base = insn_info;
    ADDRX start_pc = pc;

#ifdef CONFIG_LATX_TU
    uint32_t *ir1_num_in_tu = &(tu_data->ir1_num_in_tu);
    if (tb->s_data->tu_tb_mode == TB_GEN_CODE) {
        *ir1_num_in_tu = 0;
    }
    IR1_INST *ir1_list = ir1_list_rel + (*ir1_num_in_tu);
    pir1_base = (void *)((uint64_t)pir1_base + *ir1_num_in_tu * sizeof(struct la_dt_insn));
#endif

    if (max_insns == 1) {
        max_insns++;
    }

#if defined(TARGET_VSYSCALL_PAGE) && defined(TARGET_X86_64)
    /*
     * Detect entry into the vsyscall page and invoke the syscall.
     */
    if (CODEIS64 && (pc & TARGET_PAGE_MASK) == TARGET_VSYSCALL_PAGE) {
            mmap_unlock();
            helper_raise_exception((CPUX86State *)lsenv->cpu_state,
                                    EXCP_VSYSCALL);
    }
#endif

    int ir1_num = 0;
    do {
        /* read 32 instructioin bytes */
        lsassert(lsenv->cpu_state != NULL);
        /*
         * Wine-6.0 implement try/except via C code. So there has chance to access some
         * iliigal address, such as 0.
         * LATX need to identify this kind of address via qemu cpu_ldub_code api to handle
         * this scenario.
         * Here are some side effect for this solution, performance might be downgrade if
         * running some benchmarks.
         * TODO: To fix it completely, it's better to use cpu_ldub_code inside capstone to
         * avoid perforamnce downgrade.
         */
        pins = inst_cache;

        int max_insn_len = get_insn_len_readable(pc);
        for (int i = 0; i < max_insn_len; ++i) {
            *pins = cpu_read_code_via_qemu(lsenv->cpu_state, pc + i);
            pins++;
        }
        /* disasemble this instruction */
        pir1 = &ir1_list[ir1_num];
        /* get next pc */
        pc = ir1_disasm(pir1, inst_cache, pc, ir1_num, pir1_base);
        if (pir1->info == NULL) {
            fprintf(stderr, "invalid assembly pc: " TARGET_FMT_lx "\n", pc);
#if defined(CONFIG_LATX_TU)
            tb->s_data->tu_tb_mode = TU_TB_MODE_BROKEN;
            tb->s_data->next_pc = tb->pc;
#endif
            pir1->info = (void *)((uint64_t)pir1_base +
                    (ir1_num * sizeof(struct la_dt_insn)));
            pir1->info->id = dt_X86_INS_INVALID;
            if (ir1_num == 0) {
                pir1->info->address = pc;
            } else {
                IR1_INST *pre = &ir1_list[ir1_num - 1];
                pir1->info->address = pre->info->address + pre->info->size;
            }
            ir1_num++;
            break;
        }
        ir1_num++;
        lsassert(ir1_num <= 255);

        /* check if TB is too large */
#ifdef CONFIG_LATX_DEBUG
        if (ir1_num == max_insns) {
#else
        if (ir1_num == max_insns && !ir1_is_tb_ending(pir1)) {
#endif
            pc = ir1_addr(pir1);
            ir1_make_ins_JMP(pir1, pc, 0);
            break;
        }
    } while (!ir1_is_tb_ending(pir1));
    tb->size = pc - start_pc;
    tb->icount = ir1_num;
#if defined(CONFIG_LATX_TU) || defined(CONFIG_LATX_AOT)
    get_last_info(tb, &ir1_list[ir1_num - 1]);
#endif

    if (!ir1_num)
        return NULL;

#ifndef CONFIG_LATX_TU
    /* when using TU to translate, dont need the last jmp. */
    if (ir1_num < MAX_IR1_NUM_PER_TB) {
        IR1_INST *next_pir1 = &ir1_list[ir1_num];
        next_pir1->info = NULL;
    }
#endif
    if (pir1->info != NULL && ir1_num == 2 && ir1_is_return(pir1) &&
        ir1_opcode(&ir1_list[0]) == dt_X86_INS_MOV) {
        IR1_INST *insert_ir1 = &ir1_list[0];
        IR1_OPND *opnd1 = ir1_get_opnd(insert_ir1, 1);
        if (ir1_opnd_type(opnd1) == dt_X86_OP_MEM &&
            ir1_opnd_base_reg(opnd1) == dt_X86_REG_ESP &&
            ir1_opnd_simm(opnd1) == 0) {
            IR1_OPND *opnd0 = ir1_get_opnd(insert_ir1, 0);
            int reg_index = ir1_opnd_base_reg_num(opnd0);
            ht_pc_thunk_insert(start_pc, reg_index);
        }
    }

#ifdef CONFIG_LATX_TU
    *ir1_num_in_tu += ir1_num;
#endif

    return ir1_list;
}

#if defined CONFIG_LATX_FLAG_REDUCTION && \
    defined(CONFIG_LATX_FLAG_REDUCTION_EXTEND)
int8 get_etb_type(IR1_INST *pir1)
{
    if (ir1_is_branch(pir1))
        return (int8)TB_TYPE_BRANCH;
    else if (ir1_is_call(pir1) && !ir1_is_indirect_call(pir1))
        return (int8)TB_TYPE_CALL;
    else if (ir1_is_jump(pir1) && !ir1_is_indirect_jmp(pir1))
        return (int8)TB_TYPE_JUMP;
    else if (ir1_is_return(pir1))
        return (int8)TB_TYPE_RETURN;
    else if (ir1_opcode(pir1) == dt_X86_INS_CALL &&
        ir1_is_indirect_call(pir1)) {
        return (int8)TB_TYPE_CALLIN;
    } else if (ir1_opcode(pir1) == dt_X86_INS_JMP &&
        ir1_is_indirect_jmp(pir1)) {
        return (int8)TB_TYPE_JUMPIN;
    } else {
        return (int8)TB_TYPE_NONE;
    }

}
#endif

void tr_disasm(struct TranslationBlock *ptb, int max_insns)
{
    ADDRX pc = ptb->pc;
    /* get ir1 instructions */
    ptb->s_data->ir1 = get_ir1_list(ptb, pc, max_insns);
    lsenv->tr_data->curr_ir1_inst = NULL;
#if defined(CONFIG_LATX_FLAG_REDUCTION) && \
    defined(CONFIG_LATX_FLAG_REDUCTION_EXTEND)
    etb->_tb_type = get_etb_type(ir1_list + ir1_num - 1);

    if (option_flag_reduction) {
        etb_add_succ(etb, 2);
        etb->flags |= SUCC_IS_SET_MASK;
    }
#endif
#ifdef CONFIG_LATX_DEBUG
    counter_ir1_tr += ptb->icount;
#endif
}

int label_dispose(TranslationBlock *tb, TRANSLATION_DATA *lat_ctx)
{
    /* 1. record the positions of label and pseudo insts */
#ifdef CONFIG_LATX_PROFILER
    int profile_addr_diff = 0;
#endif
    /* label storage */
    int *ir2_label = (int *)alloca(lat_ctx->label_num * sizeof(int));
    memset(ir2_label, -1, lat_ctx->label_num * sizeof(int));
    /* data storage */
    uint64_t *ir2_data = (uint64_t *)alloca(lat_ctx->data_num * sizeof(uint64_t));
    memset(ir2_data, -1, lat_ctx->data_num * sizeof(uint64_t));

    int ir2_num = 0;
    IR2_INST *ir2_current = lat_ctx->first_ir2;
    while (ir2_current != NULL) {
        if (ir2_opcode(ir2_current) == LISA_LABEL) {
            int label_num = ir2_opnd_label_id(&ir2_current->_opnd[0]);
            lsassertm(ir2_label[label_num] == -1,
                      "label %d is in multiple positions\n", label_num);
            ir2_label[label_num] = ir2_num << 2;
        } else
#ifdef CONFIG_LATX_PROFILER
        if (ir2_opcode(ir2_current) == LISA_PROFILE) {
            lsassert(ir2_label[ir2_opnd_label_id(&ir2_current->_opnd[1])] != -1);
            if (ir2_opnd_val(&ir2_current->_opnd[0]) == PROFILE_BEGIN) {
                profile_addr_diff -= ir2_label[ir2_opnd_label_id(&ir2_current->_opnd[1])];
            } else {
                profile_addr_diff += ir2_label[ir2_opnd_label_id(&ir2_current->_opnd[1])];
            }
        } else
#endif
        if (ir2_opcode(ir2_current) > LISA_PSEUDO_END) {
            ir2_num++;
        } else {
            /* we need do some relocate works */
            ir2_current =
                ir2_relocate(lat_ctx, ir2_current, &ir2_num, ir2_label, ir2_data);
        }
        ir2_current = ir2_next(ir2_current);
    }

    /**
     * 2. resolve the offset of successor linkage code
     *
     * @var jmp_target_arg recoed the jmp inst position
     * @var jmp_reset_offset record the successor inst of jmp. When the tb is
     * removed from buffer, the jmp inst use this position to revert the
     * original "fall through".
     */
    /* prologue/epilogue has no tb */
    if (tb) {
        /* ctx->jmp_insn_offset point to tb->jmp_target_arg */
        int i, label_id;

        if (use_indirect_jmp(tb)) {
            /* unlink indirect_jmp for signal */
            label_id = tb->jmp_indirect;
            if (label_id != TB_JMP_RESET_OFFSET_INVALID) {
                tb->jmp_indirect = ir2_label[label_id];
            }
        } else if (!use_tu_jmp(tb)) {
            for (i = 0; i < 2; ++i) {
                label_id = tb->jmp_reset_offset[i];
                if (label_id != TB_JMP_RESET_OFFSET_INVALID) {
                    tb->jmp_reset_offset[i] = ir2_label[label_id] + B_STUB_SIZE;
                    tb->jmp_target_arg[i] = ir2_label[label_id];
                }
#ifdef CONFIG_LATX_XCOMISX_OPT
                label_id = tb->jmp_stub_reset_offset[i];
                if (label_id != TB_JMP_RESET_OFFSET_INVALID) {
                    tb->jmp_stub_reset_offset[i] = ir2_label[label_id] + B_STUB_SIZE;
                    tb->jmp_stub_target_arg[i] = ir2_label[label_id];
                }
#endif
            }

        }
#ifdef CONFIG_LATX_TU
        else if (in_pre_translate && !(tb->bool_flags & IS_TUNNEL_LIB)) {
            for (i = 0; i < 2; ++i) {
                label_id = tb->tu_jmp[i];
                if (label_id != TB_JMP_RESET_OFFSET_INVALID &&
                        (label_id < lat_ctx->label_num)) {
                    lsassert(tb->s_data->next_tb[i]);
                    tb->tu_jmp[i] = ir2_label[label_id];
                }
            }
            if (use_tu_jmp(tb)) {
                label_id = tb->tu_unlink.stub_offset;
                tb->tu_unlink.stub_offset = ir2_label[label_id];
            }
        }
#endif

#ifdef CONFIG_LATX_INSTS_PATTERN
        for (i = 0; i < EFLAG_BACKUP + 1; ++i) {
            label_id = tb->eflags_target_arg[i];
            if (label_id != TB_JMP_RESET_OFFSET_INVALID) {
                tb->eflags_target_arg[i] = ir2_label[label_id];
            }
        }
#endif
        label_id = tb->first_jmp_align;
        if (label_id != TB_JMP_RESET_OFFSET_INVALID) {
            tb->first_jmp_align = ir2_label[label_id];
        }
    }

    /* 3. resolve the branch instructions */
    ir2_num = 0;
    ir2_current = lat_ctx->first_ir2;
    while (ir2_current != NULL) {
        IR2_OPCODE opcode = ir2_opcode(ir2_current);
        if (ir2_opcode_is_branch(opcode) || ir2_opcode_is_f_branch(opcode)) {
            IR2_OPND *label_opnd = NULL;
            if (ir2_opcode(ir2_current) == LISA_B ||
                ir2_opcode(ir2_current) == LISA_BL) {
                label_opnd = &ir2_current->_opnd[0];
            } else if (ir2_opcode_is_branch_with_3opnds(opcode)) {
                label_opnd = &ir2_current->_opnd[2];
            } else if (ir2_opcode_is_f_branch(opcode) ||
                       ir2_opcode_is_branch_with_2opnds(opcode)) {
                label_opnd = &ir2_current->_opnd[1];
            }
            if (label_opnd && ir2_opnd_is_label(label_opnd)) {
                int label_num = label_opnd->_label_id;
                lsassert(label_num >= 0 &&
                         label_num < lat_ctx->label_num);
                lsassertm(ir2_label[label_num] != -1,
                          "label %d is not inserted\n", label_num);
                int target_ir2_num = ir2_label[label_num] >> 2;
                ir2_opnd_convert_label_to_imm(label_opnd,
                                              target_ir2_num - ir2_num);
            }
        }

        if (ir2_opcode(ir2_current) != LISA_LABEL &&
            ir2_opcode(ir2_current) != LISA_X86_INST &&
            ir2_opcode(ir2_current) != LISA_PROFILE) {
            ir2_num++;
            lsassert(ir2_opcode(ir2_current) == LISA_CODE ||
                     ir2_opcode(ir2_current) > LISA_PSEUDO_END);
        }
        ir2_current = ir2_next(ir2_current);
    }

#ifdef CONFIG_LATX_PROFILER
    if (tb) {
        SET_TB_PROFILE(tb, nr_code, ir2_num - (profile_addr_diff >> 2));
    }
#endif
    return ir2_num;
}

static inline void boundary_set(TRANSLATION_DATA *lat_ctx)
{
    /*
     * gen_insn_end_off is used for store ir2 insn number.
     */
    IR2_INST *ir2_current;
    int x86, ir2;
    IR2_OPCODE opcode;
    for (x86 = -1, ir2 = 0, ir2_current = lat_ctx->first_ir2;
         ir2_current != NULL; ir2_current = ir2_next(ir2_current)) {
        opcode = ir2_opcode(ir2_current);
#ifdef CONFIG_LATX_PROFILER
        if (opcode == LISA_PROFILE) {
            continue;
        } else
#endif
        if (opcode == LISA_X86_INST) {
            /* LISA_X86_INST is at the beginning of the insts */
            if (x86 != -1) {
                tcg_ctx->gen_insn_end_off[x86] = ir2 << 2;
            }
            x86++;
        } else if (opcode != LISA_LABEL) {
            /* ir2 real number */
            ir2++;
            lsassert(ir2_opcode(ir2_current) == LISA_CODE ||
                     ir2_opcode(ir2_current) > LISA_PSEUDO_END);
        }
    }
    if (x86 != -1) {
        tcg_ctx->gen_insn_end_off[x86] = ir2 << 2;
    }
}

int tr_ir2_assemble(const void *code_start_addr, const IR2_INST *pir2)
{
    if (option_dump) {
        qemu_log("[LATX] Assemble IR2.\n");
    }

    /* assemble */
    void *code_addr = (void *)code_start_addr;
    int code_nr = 0;

#ifdef CONFIG_LATX_DEBUG
    ir2_dump_init();
    int ir2_id = 0;
#endif

    while (pir2 != NULL) {
#if defined(CONFIG_LATX_PROFILER) && defined(CONFIG_LATX_DEBUG)
        if (ir2_opcode(pir2) == LISA_PROFILE) {
            ir2_id++;
            pir2 = ir2_next(pir2);
            continue;
        } else
#endif
        if (ir2_opcode(pir2) != LISA_LABEL &&
            ir2_opcode(pir2) != LISA_X86_INST) {
            uint32 result = ir2_assemble(pir2);

#ifdef CONFIG_LATX_DEBUG
            if (option_dump_host) {
                qemu_log("IR2[%03d] at %p 0x%08x ", ir2_id, code_addr,
                         result);
                ir2_dump(pir2, true);
            }
#endif

            *(uint32 *)code_addr = result;
            code_addr = code_addr + 4;
            code_nr += 1;
        }
#ifdef CONFIG_LATX_DEBUG
        ir2_id++;
#endif
        pir2 = ir2_next(pir2);
    }

    return code_nr;
}

void tr_skip_eflag_calculation(int usedef_bits)
{
    BITS_SET(lsenv->tr_data->curr_ir1_skipped_eflags, usedef_bits);
}

bool ir1_need_calculate_cf(IR1_INST *ir1)
{
    return (ir1_is_cf_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << CF_USEDEF_BIT_INDEX) &&
                          ir1_opcode(ir1) != dt_X86_INS_DAA &&
                          ir1_opcode(ir1) != dt_X86_INS_DAS) ||
                          ir1_opcode(ir1) == dt_X86_INS_LZCNT;
}

bool ir1_need_calculate_pf(IR1_INST *ir1)
{
    return ir1_is_pf_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << PF_USEDEF_BIT_INDEX);
}

bool ir1_need_calculate_af(IR1_INST *ir1)
{
    return ir1_is_af_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << AF_USEDEF_BIT_INDEX) &&
                          ir1_opcode(ir1) != dt_X86_INS_DAA &&
                          ir1_opcode(ir1) != dt_X86_INS_DAS;
}

bool ir1_need_calculate_zf(IR1_INST *ir1)
{
    return ir1_is_zf_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << ZF_USEDEF_BIT_INDEX);
}

bool ir1_need_calculate_sf(IR1_INST *ir1)
{
    return ir1_is_sf_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << SF_USEDEF_BIT_INDEX);
}

bool ir1_need_calculate_of(IR1_INST *ir1)
{
    return ir1_is_of_def(ir1) &&
           BITS_ARE_CLEAR(lsenv->tr_data->curr_ir1_skipped_eflags,
                          1 << OF_USEDEF_BIT_INDEX);
}

bool ir1_need_calculate_any_flag(IR1_INST *ir1)
{
    return (ir1_get_eflag_def(ir1) &
            ~(lsenv->tr_data->curr_ir1_skipped_eflags)) != 0;
}

bool tr_opt_simm12(IR1_INST *ir1)
{
#ifdef CONFIG_LATX_FLAG_REDUCTION
    IR1_OPND *opnd1 = ir1_get_opnd(ir1, 1);
    return !ir1_need_calculate_any_flag(ir1) &&
            ir1_opnd_is_simm12(opnd1);
#else
    return false;
#endif
}

bool tr_opt_uimm12(IR1_INST *ir1)
{
#ifdef CONFIG_LATX_FLAG_REDUCTION
    IR1_OPND *opnd1 = ir1_get_opnd(ir1, 1);
    return !ir1_need_calculate_any_flag(ir1) &&
            ir1_opnd_is_uimm12(opnd1);
#else
    return false;
#endif
}

/* The legacy switch starts with LD.BU t0, followed by BNE t0,zero,restore.
 * A known save skips both. For a restore, t0 still holds the nonzero
 * helper address, so entering at BNE skips the flag load. */
enum { YMMH_RESTORE_ENTRY = 1, YMMH_SAVE_ENTRY = 2 };

/* Keep upper halves in CPU state during SSE execution, and in host
 * registers during AVX execution. Only a change of owner moves data. */
static void switch_ymmh(bool split)
{
    TRANSLATION_DATA *t = lsenv->tr_data;
    int mode = split ? YMMH_ENV : YMMH_HOST;
    if (t->ymmh_mode == mode) {
        return;
    }
    if (t->ymmh_mode != YMMH_UNKNOWN) {
        TranslationBlock *tb = t->curr_tb;
        tb->ymmh_guard = 0;
    }
    if (t->ymmh_zero_pending) {
        /* No old upper half survives a full deferred clear. SSE can keep
         * the zeros pending; wide host operations need them immediately. */
        if (unlikely(t->ymmh_zero_pending == (1u << CPU_NB_REGS) - 1) &&
            t->ymmh_mode != YMMH_UNKNOWN) {
            t->ymmh_mode = mode;
            t->ymmh_synced = 0;
            if (split) {
                la_addi_d(t0_ir2_opnd, zero_ir2_opnd, 1);
            } else {
                emit_ymmh_zeros();
                t->ymmh_zero_pending = 0;
            }
            la_st_b(split ? t0_ir2_opnd : zero_ir2_opnd, env_ir2_opnd,
                    offsetof(CPUX86State, ymmh_in_env));
            return;
        }
        emit_ymmh_zeros();
        t->ymmh_zero_pending = 0;
    }
    IR2_OPND base = t0_ir2_opnd;
    IR2_OPND done = ra_alloc_label();
    int offset = offsetof(CPUX86State, ymmh_in_env);
    if (t->ymmh_mode == YMMH_UNKNOWN) {
        la_ld_bu(base, env_ir2_opnd, offset);
        if (split) {
            la_bne(base, zero_ir2_opnd, done);
        } else {
            la_beq(base, zero_ir2_opnd, done);
        }
    }
    la_ld_d(base, env_ir2_opnd, offsetof(CPUX86State, ymmh_switch));
    la_jirl(t1_ir2_opnd, base, split ? YMMH_SAVE_ENTRY : YMMH_RESTORE_ENTRY);
    la_label(done);
    t->ymmh_mode = mode;
}

/* Prefer CPU state unless another instruction needs full host registers. */
enum { YMMH_EITHER = YMMH_ENV + 1 };

/* A full-width write updates the saved half immediately so a later
 * fault can observe it. Reads may reuse the matching host register. */
static void sync_split_reg(int index, bool write)
{
    uint16_t bit = UINT16_C(1) << index;
    if (!write && (lsenv->tr_data->ymmh_synced & bit)) {
        return;
    }
    IR2_OPND reg = ra_alloc_xmm(index);
    IR2_OPND base = env_ir2_opnd;
    int offset = lsenv_offset_of_xmm(lsenv, index) + (write ? 0 : 16);
    bool need_base = offset > 0x7ff;
    if (need_base) {
        base = ra_alloc_itemp();
        la_addi_d(base, env_ir2_opnd, 0x7f0);
        offset -= 0x7f0;
    }
    if (write) {
        /* Both halves are current immediately after a full-width write. */
        la_xvst(reg, base, offset);
    } else {
        IR2_OPND high = ra_alloc_ftemp();
        if (lsenv->tr_data->ymmh_zero_pending & bit) {
            /* Use the zero directly instead of reloading the fresh store. */
            la_vxor_v(high, high, high);
            la_vst(high, base, offset);
            lsenv->tr_data->ymmh_zero_pending &= ~bit;
        } else {
            la_vld(high, base, offset);
        }
        la_xvpermi_q(reg, high, XVPERMI_Q_4_0(0, 2));
        ra_free_temp(high);
    }
    lsenv->tr_data->ymmh_synced |= bit;
    if (need_base) {
        ra_free_temp(base);
    }
}

static int vector_mode(IR1_INST *ir1, TranslationBlock *entry_tb)
{
    int opcode = ir1->info->x86.opcode[0];
    switch (ir1_opcode(ir1)) {
    /* The normal scalar writeback inserts one lane and keeps YMMH.
     * SHBR can instead write directly into the destination register. */
    case dt_X86_INS_ADDSD:
    case dt_X86_INS_SUBSD:
    case dt_X86_INS_MULSD:
    case dt_X86_INS_DIVSD:
    case dt_X86_INS_SQRTSD:
    case dt_X86_INS_MINSD:
    case dt_X86_INS_MAXSD:
        return shbr_uses_direct_xmm_write(ir1, true) ? YMMH_ENV : YMMH_UNKNOWN;
    case dt_X86_INS_ADDSS:
    case dt_X86_INS_SUBSS:
    case dt_X86_INS_MULSS:
    case dt_X86_INS_DIVSS:
    case dt_X86_INS_SQRTSS:
    case dt_X86_INS_MINSS:
    case dt_X86_INS_MAXSS:
        return shbr_uses_direct_xmm_write(ir1, false) ? YMMH_ENV : YMMH_UNKNOWN;
    case dt_X86_INS_MOVSD:
        /* A direct SHBR load cannot merge the old upper half. */
        if (ir1_get_opnd_num(ir1) == 2 &&
            ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0)) &&
            ir1_opnd_is_mem(ir1_get_opnd(ir1, 1))) {
            return shbr_uses_direct_xmm_write(ir1, true) ? YMMH_ENV : YMMH_EITHER;
        }
        return YMMH_UNKNOWN;
    case dt_X86_INS_MOVAPS:
    case dt_X86_INS_MOVUPS:
    case dt_X86_INS_MOVAPD:
    case dt_X86_INS_MOVUPD:
    case dt_X86_INS_MOVDQA:
    case dt_X86_INS_MOVDQU:
        /* Register copies can preserve the upper half in one instruction. */
        if (ir1_get_opnd_num(ir1) == 2 &&
            ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0)) &&
            ir1_opnd_is_xmm(ir1_get_opnd(ir1, 1))) {
            return YMMH_UNKNOWN;
        }
        break;
    case dt_X86_INS_MOVSS:
        /* A self-loop can skip the guard on each back edge instead of
         * merging the high half on every scalar load. */
        if (entry_tb && ir1_opnd_is_mem(ir1_get_opnd(ir1, 1))) {
            IR1_INST *last = tb_ir1_inst(entry_tb, entry_tb->icount - 1);
            if (ir1_is_branch(last) && ir1_target_addr(last) == entry_tb->pc) {
                return YMMH_EITHER;
            }
        }
        return YMMH_UNKNOWN;
    case dt_X86_INS_COMISD:
    case dt_X86_INS_COMISS:
    case dt_X86_INS_UCOMISD:
    case dt_X86_INS_UCOMISS:
    case dt_X86_INS_PTEST:
        return YMMH_UNKNOWN;
    case dt_X86_INS_VPTEST:
    case dt_X86_INS_VTESTPS:
    case dt_X86_INS_VTESTPD:
        /* These only set flags, but wide forms read both upper halves. */
        return ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0)) ? YMMH_UNKNOWN : YMMH_HOST;
    default:
        break;
    }
    if (opcode == 0xc4 || opcode == 0xc5) {
        /* VEX encoding alone does not imply an upper-half access. */
        switch (ir1_opcode(ir1)) {
        case dt_X86_INS_VSTMXCSR:
        case dt_X86_INS_VLDMXCSR:
        case dt_X86_INS_VCOMISD:
        case dt_X86_INS_VCOMISS:
        case dt_X86_INS_VUCOMISD:
        case dt_X86_INS_VUCOMISS:
        case dt_X86_INS_VCVTSD2SI:
        case dt_X86_INS_VCVTSS2SI:
        case dt_X86_INS_VCVTTSD2SI:
        case dt_X86_INS_VCVTTSS2SI:
            return YMMH_UNKNOWN;
        case dt_X86_INS_VZEROUPPER:
            return option_avx_zero_opt ? YMMH_UNKNOWN : YMMH_EITHER;
        case dt_X86_INS_VPBROADCASTB:
        case dt_X86_INS_VCVTSI2SD:
        case dt_X86_INS_VCVTSI2SS:
        case dt_X86_INS_VCVTSD2SS:
        case dt_X86_INS_VCVTSS2SD:
        case dt_X86_INS_VEXTRACTF128:
        case dt_X86_INS_VEXTRACTI128:
            return YMMH_EITHER;
        case dt_X86_INS_VMOVDQU:
            if (ir1_opnd_is_mem(ir1_get_opnd(ir1, 0)) ||
                ir1_opnd_is_mem(ir1_get_opnd(ir1, 1))) {
                return YMMH_EITHER;
            }
            break;
        case dt_X86_INS_VPCMPEQB:
        case dt_X86_INS_VPCMPEQW:
        case dt_X86_INS_VPCMPEQD:
        case dt_X86_INS_VPCMPEQQ:
        case dt_X86_INS_VPOR:
        case dt_X86_INS_VPMOVMSKB:
            return ir1_opnd_is_ymm(ir1_get_opnd(ir1, 1)) ?
                   YMMH_EITHER : YMMH_HOST;
        case dt_X86_INS_VMOVD:
        case dt_X86_INS_VMOVQ:
        case dt_X86_INS_VMOVSS:
        case dt_X86_INS_VMOVSD:
            if (!ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0))) {
                return YMMH_UNKNOWN;
            }
            return YMMH_EITHER;
        case dt_X86_INS_VCMPSS ... dt_X86_INS_VCMPTRUE_USSS:
        case dt_X86_INS_VCMPSD ... dt_X86_INS_VCMPTRUE_USSD:
        case dt_X86_INS_VCMPPS ... dt_X86_INS_VCMPTRUE_USPS:
        case dt_X86_INS_VCMPPD ... dt_X86_INS_VCMPTRUE_USPD:
        case dt_X86_INS_VBLENDVPD:
        case dt_X86_INS_VBLENDVPS:
        case dt_X86_INS_VADDPD ... dt_X86_INS_VADDSUBPS:
        case dt_X86_INS_VANDNPD ... dt_X86_INS_VANDPS:
        case dt_X86_INS_VDIVPD ... dt_X86_INS_VDIVSS:
        case dt_X86_INS_VFMADD132PD ... dt_X86_INS_VFNMSUB231SS:
        case dt_X86_INS_VORPD ... dt_X86_INS_VXORPS:
        case dt_X86_INS_VMAXPD ... dt_X86_INS_VMAXSS:
        case dt_X86_INS_VMINPD ... dt_X86_INS_VMINSS:
        case dt_X86_INS_VMULPD ... dt_X86_INS_VMULSS:
        case dt_X86_INS_VSQRTPD ... dt_X86_INS_VSQRTSS:
        case dt_X86_INS_VSUBPD ... dt_X86_INS_VSUBSS:
        case dt_X86_INS_VUNPCKHPD:
        case dt_X86_INS_VUNPCKHPS:
        case dt_X86_INS_VUNPCKLPD:
        case dt_X86_INS_VUNPCKLPS:
        case dt_X86_INS_VMOVAPS:
        case dt_X86_INS_VMOVUPS:
        case dt_X86_INS_VMOVAPD:
        case dt_X86_INS_VMOVUPD:
        case dt_X86_INS_VMOVDQA:
        case dt_X86_INS_VPXOR:
            break;
        default:
            return YMMH_HOST;
        }
        /* Only same-width forms with a single vector result qualify. */
        for (int i = 0; i < ir1_get_opnd_num(ir1); ++i) {
            IR1_OPND *opnd = ir1_get_opnd(ir1, i);
            if (ir1_opnd_is_ymm(opnd)) {
                return YMMH_HOST;
            }
        }
        return YMMH_EITHER;
    } else if ((ir1_get_opnd_num(ir1) &&
                ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0))) ||
               ir1_opcode(ir1) == dt_X86_INS_PCMPISTRM ||
               ir1_opcode(ir1) == dt_X86_INS_PCMPESTRM) {
        return YMMH_ENV;
    }
    return YMMH_UNKNOWN;
}

static bool (*translate_functions[])(IR1_INST *) = {
    TRANS_FUNC_GEN(INVALID, invalid),

    TRANS_FUNC_GEN(AAA, aaa),
    TRANS_FUNC_GEN(AAD, aad),
    TRANS_FUNC_GEN(AAM, aam),
    TRANS_FUNC_GEN(AAS, aas),
    TRANS_FUNC_GEN(ADC, adc),
    TRANS_FUNC_GEN(ADD, add),
    TRANS_FUNC_GEN(ADDPD, addpd),
    TRANS_FUNC_GEN(ADDPS, addps),
    TRANS_FUNC_GEN(ADDSD, addsd),
    TRANS_FUNC_GEN(ADDSS, addss),
    TRANS_FUNC_GEN(ADDSUBPD, addsubpd),
    TRANS_FUNC_GEN(ADDSUBPS, addsubps),
    TRANS_FUNC_GEN(AND, and),
    TRANS_FUNC_GEN(ANDNPD, andnpd),
    TRANS_FUNC_GEN(ANDNPS, andnps),
    TRANS_FUNC_GEN(ANDPD, andpd),
    TRANS_FUNC_GEN(ANDPS, andps),
    TRANS_FUNC_GEN(BSF, bsf),
    TRANS_FUNC_GEN(BSR, bsr),
    TRANS_FUNC_GEN(BSWAP, bswap),
    TRANS_FUNC_GEN(BT, btx),
    TRANS_FUNC_GEN(BTC, btx),
    TRANS_FUNC_GEN(BTR, btx),
    TRANS_FUNC_GEN(BTS, btx),
    TRANS_FUNC_GEN(BLSR, blsr),
    TRANS_FUNC_GEN(CALL, call),
    TRANS_FUNC_GEN(CBW, cbw),
    TRANS_FUNC_GEN(CDQ, cdq),
    TRANS_FUNC_GEN(CDQE, cdqe),
    TRANS_FUNC_GEN(CLC, clc),
    TRANS_FUNC_GEN(CLD, cld),
    TRANS_FUNC_GEN(CMC, cmc),
    TRANS_FUNC_GEN(CMOVA, cmovcc),
    TRANS_FUNC_GEN(CMOVAE, cmovcc),
    TRANS_FUNC_GEN(CMOVB, cmovcc),
    TRANS_FUNC_GEN(CMOVBE, cmovcc),
    TRANS_FUNC_GEN(CMOVE, cmovcc),
    TRANS_FUNC_GEN(CMOVG, cmovcc),
    TRANS_FUNC_GEN(CMOVGE, cmovcc),
    TRANS_FUNC_GEN(CMOVL, cmovcc),
    TRANS_FUNC_GEN(CMOVLE, cmovcc),
    TRANS_FUNC_GEN(CMOVNE, cmovcc),
    TRANS_FUNC_GEN(CMOVNO, cmovcc),
    TRANS_FUNC_GEN(CMOVNP, cmovcc),
    TRANS_FUNC_GEN(CMOVNS, cmovcc),
    TRANS_FUNC_GEN(CMOVO, cmovcc),
    TRANS_FUNC_GEN(CMOVP, cmovcc),
    TRANS_FUNC_GEN(CMOVS, cmovcc),
    TRANS_FUNC_GEN(CMP, cmp),
    TRANS_FUNC_GEN(CMPSB, cmps),
    TRANS_FUNC_GEN(CMPSW, cmps),
    TRANS_FUNC_GEN(CMPSQ, cmps),
    TRANS_FUNC_GEN(CMPXCHG, cmpxchg),
    TRANS_FUNC_GEN(CMPXCHG8B, cmpxchg8b),
    TRANS_FUNC_GEN(CMPXCHG16B, cmpxchg16b),
#ifdef CONFIG_LATX_XCOMISX_OPT
    TRANS_FUNC_GEN(COMISD, xcomisx),
    TRANS_FUNC_GEN(COMISS, xcomisx),
#else
    TRANS_FUNC_GEN(COMISD, comisd),
    TRANS_FUNC_GEN(COMISS, comiss),
#endif
    TRANS_FUNC_GEN(CPUID, cpuid),
    TRANS_FUNC_GEN(CQO, cqo),
    TRANS_FUNC_GEN(CVTDQ2PD, cvtdq2pd),
    TRANS_FUNC_GEN(CVTDQ2PS, cvtdq2ps),
    TRANS_FUNC_GEN(CVTPD2DQ, cvtpd2dq),
    TRANS_FUNC_GEN(CVTPD2PS, cvtpd2ps),
    TRANS_FUNC_GEN(CVTPS2DQ, cvtps2dq),
    TRANS_FUNC_GEN(CVTPS2PD, cvtps2pd),
    TRANS_FUNC_GEN(CVTSD2SI, cvtsx2si),
    TRANS_FUNC_GEN(CVTSD2SS, cvtsd2ss),
    TRANS_FUNC_GEN(CVTSI2SD, cvtsi2sd),
    TRANS_FUNC_GEN(CVTSI2SS, cvtsi2ss),
    TRANS_FUNC_GEN(CVTSS2SD, cvtss2sd),
    TRANS_FUNC_GEN(CVTSS2SI, cvtsx2si),
    TRANS_FUNC_GEN(CVTTPD2DQ, cvttpx2dq),
    TRANS_FUNC_GEN(CVTTPS2DQ, cvttpx2dq),
    TRANS_FUNC_GEN(CVTTSD2SI, cvttsx2si),
    TRANS_FUNC_GEN(CVTTSS2SI, cvttsx2si),
    TRANS_FUNC_GEN(CVTTPD2PI, cvttpd2pi),
    TRANS_FUNC_GEN(CVTTPS2PI, cvttps2pi),
    TRANS_FUNC_GEN(CWD, cwd),
    TRANS_FUNC_GEN(CWDE, cwde),
    TRANS_FUNC_GEN(DAA, daa),
    TRANS_FUNC_GEN(DAS, das),
    TRANS_FUNC_GEN(DEC, dec),
    TRANS_FUNC_GEN(DIV, div),
    TRANS_FUNC_GEN(DIVPD, divpd),
    TRANS_FUNC_GEN(DIVPS, divps),
    TRANS_FUNC_GEN(DIVSD, divsd),
    TRANS_FUNC_GEN(DIVSS, divss),
    TRANS_FUNC_GEN(RET, ret),
    TRANS_FUNC_GEN(MOVAPD, movapd),
    TRANS_FUNC_GEN(MOVAPS, movaps),
    TRANS_FUNC_GEN(ORPD, orpd),
    TRANS_FUNC_GEN(ORPS, orps),
    TRANS_FUNC_GEN(XORPD, xorpd),
    TRANS_FUNC_GEN(XORPS, xorps),
    TRANS_FUNC_GEN(HLT, hlt),
    TRANS_FUNC_GEN(IDIV, idiv),
    TRANS_FUNC_GEN(IMUL, imul),
    TRANS_FUNC_GEN(IN, in),
    TRANS_FUNC_GEN(INC, inc),
    TRANS_FUNC_GEN(INSD, ins),
    TRANS_FUNC_GEN(INT, int),
    TRANS_FUNC_GEN(INT3, int_3),
    TRANS_FUNC_GEN(IRET, iret),
    TRANS_FUNC_GEN(IRETD, iret),
    TRANS_FUNC_GEN(IRETQ, iretq),
#ifdef CONFIG_LATX_XCOMISX_OPT
    TRANS_FUNC_GEN(UCOMISD, xcomisx),
    TRANS_FUNC_GEN(UCOMISS, xcomisx),
#else
    TRANS_FUNC_GEN(UCOMISD, ucomisd),
    TRANS_FUNC_GEN(UCOMISS, ucomiss),
#endif
    TRANS_FUNC_GEN(JCXZ, jcxz),
    TRANS_FUNC_GEN(JECXZ, jecxz),
    TRANS_FUNC_GEN(JRCXZ, jrcxz),
    TRANS_FUNC_GEN(JMP, jmp),
    TRANS_FUNC_GEN(JAE, jcc),
    TRANS_FUNC_GEN(JA, jcc),
    TRANS_FUNC_GEN(JBE, jcc),
    TRANS_FUNC_GEN(JB, jcc),
    TRANS_FUNC_GEN(JE, jcc),
    TRANS_FUNC_GEN(JGE, jcc),
    TRANS_FUNC_GEN(JG, jcc),
    TRANS_FUNC_GEN(JLE, jcc),
    TRANS_FUNC_GEN(JL, jcc),
    TRANS_FUNC_GEN(JNE, jcc),
    TRANS_FUNC_GEN(JNO, jcc),
    TRANS_FUNC_GEN(JNP, jcc),
    TRANS_FUNC_GEN(JNS, jcc),
    TRANS_FUNC_GEN(JO, jcc),
    TRANS_FUNC_GEN(JP, jcc),
    TRANS_FUNC_GEN(JS, jcc),
    TRANS_FUNC_GEN(LAHF, lahf),
    TRANS_FUNC_GEN(LDDQU, lddqu),
    TRANS_FUNC_GEN(LDMXCSR, ldmxcsr),
#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VLDMXCSR, ldmxcsr),
#endif
    TRANS_FUNC_GEN(LEA, lea),
    TRANS_FUNC_GEN(LEAVE, leave),
    TRANS_FUNC_GEN(LFENCE, lfence),
    TRANS_FUNC_GEN(OR, or),
    TRANS_FUNC_GEN(SUB, sub),
    TRANS_FUNC_GEN(XOR, xor),
    TRANS_FUNC_GEN(LODSB, lods),
    TRANS_FUNC_GEN(LODSD, lods),
    TRANS_FUNC_GEN(LODSW, lods),
    TRANS_FUNC_GEN(LODSQ, lods),
    TRANS_FUNC_GEN(LOOP, loop),
    TRANS_FUNC_GEN(LOOPE, loopz),
    TRANS_FUNC_GEN(LOOPNE, loopnz),
    TRANS_FUNC_GEN(XADD, xadd),
    TRANS_FUNC_GEN(MASKMOVDQU, maskmovdqu),
    TRANS_FUNC_GEN(MAXPD, maxpd),
    TRANS_FUNC_GEN(MAXPS, maxps),
    TRANS_FUNC_GEN(MAXSD, maxsd),
    TRANS_FUNC_GEN(MAXSS, maxss),
    TRANS_FUNC_GEN(MFENCE, mfence),
    TRANS_FUNC_GEN(MINPD, minpd),
    TRANS_FUNC_GEN(MINPS, minps),
    TRANS_FUNC_GEN(MINSD, minsd),
    TRANS_FUNC_GEN(MINSS, minss),
    TRANS_FUNC_GEN(CVTPD2PI, cvtpd2pi),
    TRANS_FUNC_GEN(CVTPI2PD, cvtpi2pd),
    TRANS_FUNC_GEN(CVTPI2PS, cvtpi2ps),
    TRANS_FUNC_GEN(CVTPS2PI, cvtps2pi),
    TRANS_FUNC_GEN(EMMS, emms),
    TRANS_FUNC_GEN(MASKMOVQ, maskmovq),
    TRANS_FUNC_GEN(MOVD, movd),
    TRANS_FUNC_GEN(MOVDQ2Q, movdq2q),
    TRANS_FUNC_GEN(MOVNTQ, movntq),
    TRANS_FUNC_GEN(MOVQ2DQ, movq2dq),
    TRANS_FUNC_GEN(MOVQ, movq),
    TRANS_FUNC_GEN(PACKSSDW, packssdw),
    TRANS_FUNC_GEN(PACKSSWB, packsswb),
    TRANS_FUNC_GEN(PACKUSWB, packuswb),
    TRANS_FUNC_GEN(PADDB, paddb),
    TRANS_FUNC_GEN(PADDD, paddd),
    TRANS_FUNC_GEN(PADDQ, paddq),
    TRANS_FUNC_GEN(PADDSB, paddsb),
    TRANS_FUNC_GEN(PADDSW, paddsw),
    TRANS_FUNC_GEN(PADDUSB, paddusb),
    TRANS_FUNC_GEN(PADDUSW, paddusw),
    TRANS_FUNC_GEN(PADDW, paddw),
    TRANS_FUNC_GEN(PANDN, pandn),
    TRANS_FUNC_GEN(PAND, pand),
    TRANS_FUNC_GEN(PAVGB, pavgb),
    TRANS_FUNC_GEN(PAVGW, pavgw),
    TRANS_FUNC_GEN(PCMPEQB, pcmpeqb),
    TRANS_FUNC_GEN(PCMPEQD, pcmpeqd),
    TRANS_FUNC_GEN(PCMPEQW, pcmpeqw),
    TRANS_FUNC_GEN(PCMPGTB, pcmpgtb),
    TRANS_FUNC_GEN(PCMPGTW, pcmpgtw),
    TRANS_FUNC_GEN(PCMPGTD, pcmpgtd),
    TRANS_FUNC_GEN(PCMPGTQ, pcmpgtq),
    TRANS_FUNC_GEN(PEXTRW, pextrw),
    TRANS_FUNC_GEN(PINSRW, pinsrw),
    TRANS_FUNC_GEN(PMADDWD, pmaddwd),
    TRANS_FUNC_GEN(PMAXSW, pmaxsw),
    TRANS_FUNC_GEN(PMAXUB, pmaxub),
    TRANS_FUNC_GEN(PMINSW, pminsw),
    TRANS_FUNC_GEN(PMINUB, pminub),
    TRANS_FUNC_GEN(PMOVMSKB, pmovmskb),
    TRANS_FUNC_GEN(PMULHUW, pmulhuw),
    TRANS_FUNC_GEN(PMULHW, pmulhw),
    TRANS_FUNC_GEN(PMULLW, pmullw),
    TRANS_FUNC_GEN(PMULUDQ, pmuludq),
    TRANS_FUNC_GEN(POR, por),
    TRANS_FUNC_GEN(PSADBW, psadbw),
    TRANS_FUNC_GEN(PSHUFW, pshufw),
    TRANS_FUNC_GEN(PSLLD, pslld),
    TRANS_FUNC_GEN(PSLLQ, psllq),
    TRANS_FUNC_GEN(PSLLW, psllw),
    TRANS_FUNC_GEN(PSRAD, psrad),
    TRANS_FUNC_GEN(PSRAW, psraw),
    TRANS_FUNC_GEN(PSRLD, psrld),
    TRANS_FUNC_GEN(PSRLQ, psrlq),
    TRANS_FUNC_GEN(PSRLW, psrlw),
    TRANS_FUNC_GEN(PSUBB, psubb),
    TRANS_FUNC_GEN(PSUBD, psubd),
    TRANS_FUNC_GEN(PSUBQ, psubq),
    TRANS_FUNC_GEN(PSUBSB, psubsb),
    TRANS_FUNC_GEN(PSUBSW, psubsw),
    TRANS_FUNC_GEN(PSUBUSB, psubusb),
    TRANS_FUNC_GEN(PSUBUSW, psubusw),
    TRANS_FUNC_GEN(PSUBW, psubw),
    TRANS_FUNC_GEN(PUNPCKHBW, punpckhbw),
    TRANS_FUNC_GEN(PUNPCKHDQ, punpckhdq),
    TRANS_FUNC_GEN(PUNPCKHWD, punpckhwd),
    TRANS_FUNC_GEN(PUNPCKLBW, punpcklbw),
    TRANS_FUNC_GEN(PUNPCKLDQ, punpckldq),
    TRANS_FUNC_GEN(PUNPCKLWD, punpcklwd),
    TRANS_FUNC_GEN(PXOR, pxor),
    TRANS_FUNC_GEN(HADDPD, haddpd),
    TRANS_FUNC_GEN(HADDPS, haddps),
    TRANS_FUNC_GEN(HSUBPD, hsubpd),
    TRANS_FUNC_GEN(HSUBPS, hsubps),
    TRANS_FUNC_GEN(MOV, mov),
    TRANS_FUNC_GEN(MOVABS, mov),
    TRANS_FUNC_GEN(MOVDDUP, movddup),
    TRANS_FUNC_GEN(MOVDQA, movdqa),
    TRANS_FUNC_GEN(MOVDQU, movdqu),
    TRANS_FUNC_GEN(MOVHLPS, movhlps),
    TRANS_FUNC_GEN(MOVHPD, movhpd),
    TRANS_FUNC_GEN(MOVHPS, movhps),
    TRANS_FUNC_GEN(MOVLHPS, movlhps),
    TRANS_FUNC_GEN(MOVLPD, movlpd),
    TRANS_FUNC_GEN(MOVLPS, movlps),
    TRANS_FUNC_GEN(MOVMSKPD, movmskpd),
    TRANS_FUNC_GEN(MOVMSKPS, movmskps),
    TRANS_FUNC_GEN(MOVNTDQ, movntdq),
    TRANS_FUNC_GEN(MOVNTI, movnti),
    TRANS_FUNC_GEN(MOVNTPD, movntpd),
    TRANS_FUNC_GEN(MOVNTPS, movntps),
    TRANS_FUNC_GEN(MOVSB, movs),
    TRANS_FUNC_GEN(MOVSHDUP, movshdup),
    TRANS_FUNC_GEN(MOVSLDUP, movsldup),
    TRANS_FUNC_GEN(MOVSQ, movs),
    TRANS_FUNC_GEN(MOVSS, movss),
    TRANS_FUNC_GEN(MOVSW, movs),
    TRANS_FUNC_GEN(MOVSX, movsx),
    TRANS_FUNC_GEN(MOVSXD, movsxd),
    TRANS_FUNC_GEN(MOVUPD, movupd),
    TRANS_FUNC_GEN(MOVUPS, movups),
    TRANS_FUNC_GEN(MOVZX, movzx),
    TRANS_FUNC_GEN(MUL, mul),
    TRANS_FUNC_GEN(MULX, mulx),
    TRANS_FUNC_GEN(MULPD, mulpd),
    TRANS_FUNC_GEN(MULPS, mulps),
    TRANS_FUNC_GEN(MULSD, mulsd),
    TRANS_FUNC_GEN(MULSS, mulss),
    TRANS_FUNC_GEN(NEG, neg),
    TRANS_FUNC_GEN(NOP, nop),
    TRANS_FUNC_GEN(NOT, not),
    TRANS_FUNC_GEN(OUT, out),
    TRANS_FUNC_GEN(PAUSE, pause),
    TRANS_FUNC_GEN(POPCNT, popcnt),
    TRANS_FUNC_GEN(POP, pop),
    TRANS_FUNC_GEN(POPAW, popaw),
    TRANS_FUNC_GEN(POPAL, popal),
    TRANS_FUNC_GEN(POPF, popf),
    TRANS_FUNC_GEN(POPFD, popf),
    TRANS_FUNC_GEN(POPFQ, popf),
    TRANS_FUNC_GEN(PREFETCH, prefetch),
    TRANS_FUNC_GEN(PREFETCHNTA, prefetchnta),
    TRANS_FUNC_GEN(PREFETCHT0, prefetcht0),
    TRANS_FUNC_GEN(PREFETCHT1, prefetcht1),
    TRANS_FUNC_GEN(PREFETCHT2, prefetcht2),
    TRANS_FUNC_GEN(PREFETCHW, prefetchw),
    TRANS_FUNC_GEN(PSHUFD, pshufd),
    TRANS_FUNC_GEN(PSHUFHW, pshufhw),
    TRANS_FUNC_GEN(PSHUFLW, pshuflw),
    TRANS_FUNC_GEN(PSLLDQ, pslldq),
    TRANS_FUNC_GEN(PSRLDQ, psrldq),
    TRANS_FUNC_GEN(PUNPCKHQDQ, punpckhqdq),
    TRANS_FUNC_GEN(PUNPCKLQDQ, punpcklqdq),
    TRANS_FUNC_GEN(PUSH, push),
    TRANS_FUNC_GEN(PUSHAL, pushal),
    TRANS_FUNC_GEN(PUSHAW, pushaw),
    TRANS_FUNC_GEN(PUSHF, pushf),
    TRANS_FUNC_GEN(PUSHFD, pushf),
    TRANS_FUNC_GEN(PUSHFQ, pushf),
    TRANS_FUNC_GEN(RCL, rcl),
    TRANS_FUNC_GEN(RCPPS, rcpps),
    TRANS_FUNC_GEN(RCPSS, rcpss),
    TRANS_FUNC_GEN(RCR, rcr),
    TRANS_FUNC_GEN(RDTSC, rdtsc),
    TRANS_FUNC_GEN(RDTSCP, rdtscp),
    TRANS_FUNC_GEN(ROL, rol),
    TRANS_FUNC_GEN(ROR, ror),
    TRANS_FUNC_GEN(RSQRTPS, rsqrtps),
    TRANS_FUNC_GEN(RSQRTSS, rsqrtss),
    TRANS_FUNC_GEN(SAHF, sahf),
    TRANS_FUNC_GEN(SAL, sal),
    TRANS_FUNC_GEN(SAR, sar),
    TRANS_FUNC_GEN(SBB, sbb),
    TRANS_FUNC_GEN(SCASB, scas),
    TRANS_FUNC_GEN(SCASD, scas),
    TRANS_FUNC_GEN(SCASQ, scas),
    TRANS_FUNC_GEN(SCASW, scas),
    TRANS_FUNC_GEN(SETAE, setcc),
    TRANS_FUNC_GEN(SETA, setcc),
    TRANS_FUNC_GEN(SETBE, setcc),
    TRANS_FUNC_GEN(SETB, setcc),
    TRANS_FUNC_GEN(SETE, setcc),
    TRANS_FUNC_GEN(SETGE, setcc),
    TRANS_FUNC_GEN(SETG, setcc),
    TRANS_FUNC_GEN(SETLE, setcc),
    TRANS_FUNC_GEN(SETL, setcc),
    TRANS_FUNC_GEN(SETNE, setcc),
    TRANS_FUNC_GEN(SETNO, setcc),
    TRANS_FUNC_GEN(SETNP, setcc),
    TRANS_FUNC_GEN(SETNS, setcc),
    TRANS_FUNC_GEN(SETO, setcc),
    TRANS_FUNC_GEN(SETP, setcc),
    TRANS_FUNC_GEN(SETS, setcc),
    TRANS_FUNC_GEN(SFENCE, sfence),
    TRANS_FUNC_GEN(CLFLUSH, clflush),
    TRANS_FUNC_GEN(CLFLUSHOPT, clflushopt),
    TRANS_FUNC_GEN(SHL, shl),
    TRANS_FUNC_GEN(SHLD, shld),
    TRANS_FUNC_GEN(SHR, shr),
    TRANS_FUNC_GEN(SHRD, shrd),
    TRANS_FUNC_GEN(SARX, sarx),
    TRANS_FUNC_GEN(SHLX, shlx),
    TRANS_FUNC_GEN(SHRX, shrx),
    TRANS_FUNC_GEN(SHUFPD, shufpd),
    TRANS_FUNC_GEN(SHUFPS, shufps),
    TRANS_FUNC_GEN(SQRTPD, sqrtpd),
    TRANS_FUNC_GEN(SQRTPS, sqrtps),
    TRANS_FUNC_GEN(SQRTSD, sqrtsd),
    TRANS_FUNC_GEN(SQRTSS, sqrtss),
    TRANS_FUNC_GEN(STC, stc),
    TRANS_FUNC_GEN(STD, std),
    TRANS_FUNC_GEN(STMXCSR, stmxcsr),
#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VSTMXCSR, stmxcsr),
#endif
    TRANS_FUNC_GEN(STOSB, stos),
    TRANS_FUNC_GEN(STOSD, stos),
    TRANS_FUNC_GEN(STOSQ, stos),
    TRANS_FUNC_GEN(STOSW, stos),
    TRANS_FUNC_GEN(SUBPD, subpd),
    TRANS_FUNC_GEN(SUBPS, subps),
    TRANS_FUNC_GEN(SUBSD, subsd),
    TRANS_FUNC_GEN(SUBSS, subss),
    TRANS_FUNC_GEN(SYSCALL, syscall),
    TRANS_FUNC_GEN(TEST, test),
    TRANS_FUNC_GEN(UD2, ud2),
    TRANS_FUNC_GEN(UD1, ud2),
    TRANS_FUNC_GEN(UD0, ud2),
    TRANS_FUNC_GEN(TZCNT, tzcnt),
    TRANS_FUNC_GEN(UNPCKHPD, unpckhpd),
    TRANS_FUNC_GEN(UNPCKHPS, unpckhps),
    TRANS_FUNC_GEN(UNPCKLPD, unpcklpd),
    TRANS_FUNC_GEN(UNPCKLPS, unpcklps),
    TRANS_FUNC_GEN(WAIT, wait_wrap),
    TRANS_FUNC_GEN(XCHG, xchg),
    TRANS_FUNC_GEN(XLATB, xlat),
    TRANS_FUNC_GEN(CMPPD, cmppd),
    TRANS_FUNC_GEN(CMPPS, cmpps),
    TRANS_FUNC_GEN(CMPSS, cmpss),
    TRANS_FUNC_GEN(CMPEQSS, cmpeqss),
    TRANS_FUNC_GEN(CMPLTSS, cmpltss),
    TRANS_FUNC_GEN(CMPLESS, cmpless),
    TRANS_FUNC_GEN(CMPUNORDSS, cmpunordss),
    TRANS_FUNC_GEN(CMPNEQSS, cmpneqss),
    TRANS_FUNC_GEN(CMPNLTSS, cmpnltss),
    TRANS_FUNC_GEN(CMPNLESS, cmpnless),
    TRANS_FUNC_GEN(CMPORDSS, cmpordss),
    TRANS_FUNC_GEN(CMPEQSD, cmpeqsd),
    TRANS_FUNC_GEN(CMPLTSD, cmpltsd),
    TRANS_FUNC_GEN(CMPLESD, cmplesd),
    TRANS_FUNC_GEN(CMPUNORDSD, cmpunordsd),
    TRANS_FUNC_GEN(CMPNEQSD, cmpneqsd),
    TRANS_FUNC_GEN(CMPNLTSD, cmpnltsd),
    TRANS_FUNC_GEN(CMPNLESD, cmpnlesd),
    TRANS_FUNC_GEN(CMPORDSD, cmpordsd),
    TRANS_FUNC_GEN(CMPEQPS, cmpeqps),
    TRANS_FUNC_GEN(CMPLTPS, cmpltps),
    TRANS_FUNC_GEN(CMPLEPS, cmpleps),
    TRANS_FUNC_GEN(CMPUNORDPS, cmpunordps),
    TRANS_FUNC_GEN(CMPNEQPS, cmpneqps),
    TRANS_FUNC_GEN(CMPNLTPS, cmpnltps),
    TRANS_FUNC_GEN(CMPNLEPS, cmpnleps),
    TRANS_FUNC_GEN(CMPORDPS, cmpordps),
    TRANS_FUNC_GEN(CMPEQPD, cmpeqpd),
    TRANS_FUNC_GEN(CMPLTPD, cmpltpd),
    TRANS_FUNC_GEN(CMPLEPD, cmplepd),
    TRANS_FUNC_GEN(CMPUNORDPD, cmpunordpd),
    TRANS_FUNC_GEN(CMPNEQPD, cmpneqpd),
    TRANS_FUNC_GEN(CMPNLTPD, cmpnltpd),
    TRANS_FUNC_GEN(CMPNLEPD, cmpnlepd),
    TRANS_FUNC_GEN(CMPORDPD, cmpordpd),
    TRANS_FUNC_GEN(ENDBR32, endbr32),
    TRANS_FUNC_GEN(ENDBR64, endbr64),
    TRANS_FUNC_GEN(LJMP, ljmp),
    TRANS_FUNC_GEN(LCALL, nop),
    TRANS_FUNC_GEN(LDS, nop),
    TRANS_FUNC_GEN(ENTER, enter),
    TRANS_FUNC_GEN(LES, nop),
    TRANS_FUNC_GEN(OUTSB, nop),
    TRANS_FUNC_GEN(CLI, nop),
    TRANS_FUNC_GEN(STI, nop),
    TRANS_FUNC_GEN(SALC, salc),
    TRANS_FUNC_GEN(BOUND, bound),
    TRANS_FUNC_GEN(INTO, into),
    TRANS_FUNC_GEN(INSB, nop),
    TRANS_FUNC_GEN(RETF, retf),
    TRANS_FUNC_GEN(INT1, nop),
    TRANS_FUNC_GEN(OUTSD, nop),
    TRANS_FUNC_GEN(SLDT, nop),
    TRANS_FUNC_GEN(ARPL, nop),
    TRANS_FUNC_GEN(SIDT, nop),

    /* ssse3 */
    TRANS_FUNC_GEN(PSIGNB, psignb),
    TRANS_FUNC_GEN(PSIGNW, psignw),
    TRANS_FUNC_GEN(PSIGND, psignd),
    TRANS_FUNC_GEN(PABSB, pabsb),
    TRANS_FUNC_GEN(PABSW, pabsw),
    TRANS_FUNC_GEN(PABSD, pabsd),
    TRANS_FUNC_GEN(PALIGNR, palignr),
    TRANS_FUNC_GEN(PSHUFB, pshufb),
    TRANS_FUNC_GEN(PMULHRSW, pmulhrsw),
    TRANS_FUNC_GEN(PMADDUBSW, pmaddubsw),
    TRANS_FUNC_GEN(PHSUBW, phsubw),
    TRANS_FUNC_GEN(PHSUBD, phsubd),
    TRANS_FUNC_GEN(PHSUBSW, phsubsw),
    TRANS_FUNC_GEN(PHADDW, phaddw),
    TRANS_FUNC_GEN(PHADDD, phaddd),
    TRANS_FUNC_GEN(PHADDSW, phaddsw),

    /* sse 4.1 fp */
    TRANS_FUNC_GEN(DPPS, dpps),
    TRANS_FUNC_GEN(DPPD, dppd),
    TRANS_FUNC_GEN(BLENDPS, blendps),
    TRANS_FUNC_GEN(BLENDPD, blendpd),
    TRANS_FUNC_GEN(BLENDVPS, blendvps),
    TRANS_FUNC_GEN(BLENDVPD, blendvpd),
    TRANS_FUNC_GEN(ROUNDPS, roundps),
    TRANS_FUNC_GEN(ROUNDSS, roundss),
    TRANS_FUNC_GEN(ROUNDPD, roundpd),
    TRANS_FUNC_GEN(ROUNDSD, roundsd),
    TRANS_FUNC_GEN(INSERTPS, insertps),
    TRANS_FUNC_GEN(EXTRACTPS, extractps),

    /* sse 4.1 int */
    TRANS_FUNC_GEN(MPSADBW, mpsadbw),
    TRANS_FUNC_GEN(PHMINPOSUW, phminposuw),
    TRANS_FUNC_GEN(PMULLD, pmulld),
    TRANS_FUNC_GEN(PMULDQ, pmuldq),
    TRANS_FUNC_GEN(PBLENDVB, pblendvb),
    TRANS_FUNC_GEN(PBLENDW, pblendw),
    TRANS_FUNC_GEN(PMINSB, pminsb),
    TRANS_FUNC_GEN(PMINUW, pminuw),
    TRANS_FUNC_GEN(PMINSD, pminsd),
    TRANS_FUNC_GEN(PMINUD, pminud),
    TRANS_FUNC_GEN(PMAXSB, pmaxsb),
    TRANS_FUNC_GEN(PMAXUW, pmaxuw),
    TRANS_FUNC_GEN(PMAXSD, pmaxsd),
    TRANS_FUNC_GEN(PMAXUD, pmaxud),
    TRANS_FUNC_GEN(PINSRB, pinsrb),
    TRANS_FUNC_GEN(PINSRD, pinsrd),
    TRANS_FUNC_GEN(PINSRQ, pinsrq),
    TRANS_FUNC_GEN(PEXTRB, pextrb),
    TRANS_FUNC_GEN(PEXTRD, pextrd),
    TRANS_FUNC_GEN(PEXTRQ, pextrq),
    TRANS_FUNC_GEN(PMOVSXBW, pmovsxbw),
    TRANS_FUNC_GEN(PMOVZXBW, pmovzxbw),
    TRANS_FUNC_GEN(PMOVSXBD, pmovsxbd),
    TRANS_FUNC_GEN(PMOVZXBD, pmovzxbd),
    TRANS_FUNC_GEN(PMOVSXBQ, pmovsxbq),
    TRANS_FUNC_GEN(PMOVZXBQ, pmovzxbq),
    TRANS_FUNC_GEN(PMOVSXWD, pmovsxwd),
    TRANS_FUNC_GEN(PMOVZXWD, pmovzxwd),
    TRANS_FUNC_GEN(PMOVSXWQ, pmovsxwq),
    TRANS_FUNC_GEN(PMOVZXWQ, pmovzxwq),
    TRANS_FUNC_GEN(PMOVSXDQ, pmovsxdq),
    TRANS_FUNC_GEN(PMOVZXDQ, pmovzxdq),
    TRANS_FUNC_GEN(PTEST, ptest),
    TRANS_FUNC_GEN(PCMPEQQ, pcmpeqq),
    TRANS_FUNC_GEN(PACKUSDW, packusdw),
    TRANS_FUNC_GEN(MOVNTDQA, movntdqa),


    /* fpu */
    TRANS_FUNC_GEN(F2XM1, f2xm1_wrap),
    TRANS_FUNC_GEN(FABS, fabs_wrap),
    TRANS_FUNC_GEN(FADD, fadd_wrap),
    TRANS_FUNC_GEN(FADDP, faddp_wrap),
    TRANS_FUNC_GEN(FBLD, fbld_wrap),
    TRANS_FUNC_GEN(FBSTP, fbstp_wrap),
    TRANS_FUNC_GEN(FCHS, fchs_wrap),
    TRANS_FUNC_GEN(FCMOVB, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVBE, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVE, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVNB, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVNBE, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVNE, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVNU, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCMOVU, fcmovcc_wrap),
    TRANS_FUNC_GEN(FCOM, fcom_wrap),
    TRANS_FUNC_GEN(FCOMI, fcomi_wrap),
    TRANS_FUNC_GEN(FCOMIP, fcomip_wrap),
    TRANS_FUNC_GEN(FCOMP, fcomp_wrap),
    TRANS_FUNC_GEN(FCOMPP, fcompp_wrap),
    TRANS_FUNC_GEN(FCOS, fcos_wrap),
    TRANS_FUNC_GEN(FDECSTP, fdecstp_wrap),
    TRANS_FUNC_GEN(FDIV, fdiv_wrap),
    TRANS_FUNC_GEN(FDIVP, fdivp_wrap),
    TRANS_FUNC_GEN(FDIVR, fdivr_wrap),
    TRANS_FUNC_GEN(FDIVRP, fdivrp_wrap),
    TRANS_FUNC_GEN(FFREE, ffree_wrap),
    TRANS_FUNC_GEN(FFREEP, ffreep_wrap),
    TRANS_FUNC_GEN(FIADD, fiadd_wrap),
    TRANS_FUNC_GEN(FICOM, ficom_wrap),
    TRANS_FUNC_GEN(FICOMP, ficomp_wrap),
    TRANS_FUNC_GEN(FIDIV, fidiv_wrap),
    TRANS_FUNC_GEN(FIDIVR, fidivr_wrap),
    TRANS_FUNC_GEN(FILD, fild_wrap),
    TRANS_FUNC_GEN(FIMUL, fimul_wrap),
    TRANS_FUNC_GEN(FINCSTP, fincstp_wrap),
    TRANS_FUNC_GEN(FIST, fist_wrap),
    TRANS_FUNC_GEN(FISTP, fistp_wrap),
    TRANS_FUNC_GEN(FISTTP, fisttp_wrap),
    TRANS_FUNC_GEN(FISUB, fisub_wrap),
    TRANS_FUNC_GEN(FISUBR, fisubr_wrap),
    TRANS_FUNC_GEN(FLD1, fld1_wrap),
    TRANS_FUNC_GEN(FLD, fld_wrap),
    TRANS_FUNC_GEN(FLDCW, fldcw_wrap),
    TRANS_FUNC_GEN(FLDENV, fldenv_wrap),
    TRANS_FUNC_GEN(FLDL2E, fldl2e_wrap),
    TRANS_FUNC_GEN(FLDL2T, fldl2t_wrap),
    TRANS_FUNC_GEN(FLDLG2, fldlg2_wrap),
    TRANS_FUNC_GEN(FLDLN2, fldln2_wrap),
    TRANS_FUNC_GEN(FLDPI, fldpi_wrap),
    TRANS_FUNC_GEN(FLDZ, fldz_wrap),
    TRANS_FUNC_GEN(FMUL, fmul_wrap),
    TRANS_FUNC_GEN(FMULP, fmulp_wrap),
    TRANS_FUNC_GEN(FNCLEX, fnclex_wrap),
    TRANS_FUNC_GEN(FNINIT, fninit_wrap),
    TRANS_FUNC_GEN(FNOP, fnop_wrap),
    TRANS_FUNC_GEN(FNSAVE, fnsave_wrap),
    TRANS_FUNC_GEN(FNSTCW, fnstcw_wrap),
    TRANS_FUNC_GEN(FNSTENV, fnstenv_wrap),
    TRANS_FUNC_GEN(FNSTSW, fnstsw_wrap),
    TRANS_FUNC_GEN(FPATAN, fpatan_wrap),
    TRANS_FUNC_GEN(FPREM1, fprem1_wrap),
    TRANS_FUNC_GEN(FPREM, fprem_wrap),
    TRANS_FUNC_GEN(FPTAN, fptan_wrap),
    TRANS_FUNC_GEN(FRNDINT, frndint_wrap),
    TRANS_FUNC_GEN(FRSTOR, frstor_wrap),
    TRANS_FUNC_GEN(FSCALE, fscale_wrap),
    TRANS_FUNC_GEN(FSETPM, fsetpm_wrap),
    TRANS_FUNC_GEN(FSIN, fsin_wrap),
    TRANS_FUNC_GEN(FSINCOS, fsincos_wrap),
    TRANS_FUNC_GEN(FSQRT, fsqrt_wrap),
    TRANS_FUNC_GEN(FST, fst_wrap),
    TRANS_FUNC_GEN(FSTP, fstp_wrap),
    TRANS_FUNC_GEN(FSUB, fsub_wrap),
    TRANS_FUNC_GEN(FSUBP, fsubp_wrap),
    TRANS_FUNC_GEN(FSUBR, fsubr_wrap),
    TRANS_FUNC_GEN(FSUBRP, fsubrp_wrap),
    TRANS_FUNC_GEN(FTST, ftst_wrap),
    TRANS_FUNC_GEN(FUCOM, fucom_wrap),
    TRANS_FUNC_GEN(FUCOMI, fucomi_wrap),
    TRANS_FUNC_GEN(FUCOMIP, fucomip_wrap),
    TRANS_FUNC_GEN(FUCOMP, fucomp_wrap),
    TRANS_FUNC_GEN(FUCOMPP, fucompp_wrap),
    TRANS_FUNC_GEN(FXAM, fxam_wrap),
    TRANS_FUNC_GEN(FXCH, fxch_wrap),
    TRANS_FUNC_GEN(FXRSTOR, fxrstor_wrap),
    TRANS_FUNC_GEN(FXRSTOR64, fxrstor_wrap),
    TRANS_FUNC_GEN(FXSAVE, fxsave_wrap),
    TRANS_FUNC_GEN(FXSAVE64, fxsave_wrap),
    TRANS_FUNC_GEN(FXTRACT, fxtract_wrap),
    TRANS_FUNC_GEN(FYL2X, fyl2x_wrap),
    TRANS_FUNC_GEN(FYL2XP1, fyl2xp1_wrap),

    /* sha */
    TRANS_FUNC_GEN(SHA1MSG1, sha1msg1),
    TRANS_FUNC_GEN(SHA1MSG2, sha1msg2),
    TRANS_FUNC_GEN(SHA1NEXTE, sha1nexte),
    TRANS_FUNC_GEN(SHA1RNDS4, sha1rnds4),
    TRANS_FUNC_GEN(SHA256MSG1, sha256msg1),
    TRANS_FUNC_GEN(SHA256MSG2, sha256msg2),
    TRANS_FUNC_GEN(SHA256RNDS2, sha256rnds2),

#ifdef CONFIG_LATX_AVX_OPT
    /* f16c */
    TRANS_FUNC_GEN(VCVTPH2PS, vcvtph2ps),
    TRANS_FUNC_GEN(VCVTPS2PH, vcvtps2ph),

    /* avx */
    TRANS_FUNC_GEN(VPCLMULQDQ, vpclmulqdq),
    TRANS_FUNC_GEN(VTESTPD, vtestpd),
    TRANS_FUNC_GEN(VTESTPS, vtestps),
    TRANS_FUNC_GEN(VZEROALL, vzeroall),
    TRANS_FUNC_GEN(VPMULHRSW, vpmulhrsw),
    TRANS_FUNC_GEN(VPHMINPOSUW, vphminposuw),
    TRANS_FUNC_GEN(VPHSUBSW, vphsubsw),
    TRANS_FUNC_GEN(VPHSUBD, vphsubd),
    TRANS_FUNC_GEN(VPHSUBW, vphsubw),
    TRANS_FUNC_GEN(VPMADDUBSW, vpmaddubsw),
    TRANS_FUNC_GEN(VPMADDWD, vpmaddwd),
    TRANS_FUNC_GEN(VPMULHUW, vpmulhuw),
    TRANS_FUNC_GEN(VPMULHW, vpmulhw),
    TRANS_FUNC_GEN(VPSIGNW, vpsignw),
    TRANS_FUNC_GEN(VPSIGND, vpsignd),
    TRANS_FUNC_GEN(VPSIGNB, vpsignb),
    TRANS_FUNC_GEN(VRCPSS, vrcpss),
    TRANS_FUNC_GEN(VRCPPS, vrcpps),
    TRANS_FUNC_GEN(VRSQRTSS, vrsqrtss),
    TRANS_FUNC_GEN(VRSQRTPS, vrsqrtps),
    TRANS_FUNC_GEN(VPERMILPD, vpermilpd),
    TRANS_FUNC_GEN(VPERMILPS, vpermilps),
    TRANS_FUNC_GEN(VPERMPS, vpermpx),
    TRANS_FUNC_GEN(VPERMPD, vpermpx),
    TRANS_FUNC_GEN(VPSRAVD, vpsravd),
    TRANS_FUNC_GEN(VPSLLVQ, vpsllvq),
    TRANS_FUNC_GEN(VPSLLVD, vpsllvd),
    TRANS_FUNC_GEN(VPMASKMOVQ, vpmaskmovx),
    TRANS_FUNC_GEN(VPMASKMOVD, vpmaskmovx),
    TRANS_FUNC_GEN(VPSHUFD, vpshufd),
    TRANS_FUNC_GEN(VPMULDQ, vpmuldq),
	TRANS_FUNC_GEN(VPALIGNR, vpalignr),
    TRANS_FUNC_GEN(VPINSRB, vpinsrx),
    TRANS_FUNC_GEN(VPINSRW, vpinsrx),
    TRANS_FUNC_GEN(VPINSRD, vpinsrx),
    TRANS_FUNC_GEN(VPINSRQ, vpinsrq),
    TRANS_FUNC_GEN(VPMINSD, vpminxx),
    TRANS_FUNC_GEN(VPMINSW, vpminxx),
    TRANS_FUNC_GEN(VPMINSB, vpminxx),
    TRANS_FUNC_GEN(VPMAXUB, vpmaxxx),
    TRANS_FUNC_GEN(VPMAXUW, vpmaxxx),
    TRANS_FUNC_GEN(VPMAXUD, vpmaxxx),
    TRANS_FUNC_GEN(VPMAXSW, vpmaxxx),
    TRANS_FUNC_GEN(VPMAXSD, vpmaxxx),
    TRANS_FUNC_GEN(VPMAXSB, vpmaxxx),
    TRANS_FUNC_GEN(VMOVSD, vmovsd),
	TRANS_FUNC_GEN(VMOVNTDQA, vmovntdqa),
	TRANS_FUNC_GEN(VMOVLHPS, vmovlhps),
	TRANS_FUNC_GEN(VMOVHPD, vmovhpd),
	TRANS_FUNC_GEN(VMOVHPS, vmovhps),
	TRANS_FUNC_GEN(VMOVHLPS, vmovhlps),
	TRANS_FUNC_GEN(VMOVLPD, vmovlpd),
	TRANS_FUNC_GEN(VMOVLPS, vmovlps),
	TRANS_FUNC_GEN(VMOVQ, vmovq),
    TRANS_FUNC_GEN(VMOVAPD, vmovapd),
    TRANS_FUNC_GEN(VMOVAPS, vmovaps),
    TRANS_FUNC_GEN(VMOVDDUP, vmovddup),
    TRANS_FUNC_GEN(VMOVDQA, vmovdqa),
    TRANS_FUNC_GEN(VMOVDQU, vmovdqu),
    TRANS_FUNC_GEN(VMOVMSKPD, vmovmskpd),
    TRANS_FUNC_GEN(VMOVMSKPS, vmovmskps),
    TRANS_FUNC_GEN(VMOVNTDQ, vmovntdq),
    TRANS_FUNC_GEN(VMOVNTPD, vmovntpd),
    TRANS_FUNC_GEN(VMOVNTPS, vmovntps),
    TRANS_FUNC_GEN(VMOVSHDUP, vmovshdup),
    TRANS_FUNC_GEN(VMOVSLDUP, vmovsldup),
    //TRANS_FUNC_GEN(VMOVSD, vmovsd),
    TRANS_FUNC_GEN(VMOVSS, vmovss),
    TRANS_FUNC_GEN(VMOVD, vmovd),
    //TRANS_FUNC_GEN(VMOVQ, vmovq),
    TRANS_FUNC_GEN(VLDDQU, vlddqu),
    TRANS_FUNC_GEN(VPMOVMSKB, vpmovmskb),
    TRANS_FUNC_GEN(VMOVUPD, vmovupd),
    TRANS_FUNC_GEN(VMOVUPS, vmovups),
    TRANS_FUNC_GEN(VMASKMOVPD, vmaskmovpx),
    TRANS_FUNC_GEN(VMASKMOVPS, vmaskmovpx),
    TRANS_FUNC_GEN(VADDPD, vaddpd),
    TRANS_FUNC_GEN(VADDPS, vaddps),
    TRANS_FUNC_GEN(VADDSD, vaddsd),
    TRANS_FUNC_GEN(VADDSS, vaddss),
    TRANS_FUNC_GEN(VSUBPD, vsubpd),
    TRANS_FUNC_GEN(VSUBPS, vsubps),
    TRANS_FUNC_GEN(VSUBSD, vsubsd),
    TRANS_FUNC_GEN(VSUBSS, vsubss),
    TRANS_FUNC_GEN(VMULPD, vmulpd),
    TRANS_FUNC_GEN(VMULPS, vmulps),
    TRANS_FUNC_GEN(VMULSD, vmulsd),
    TRANS_FUNC_GEN(VMULSS, vmulss),
    TRANS_FUNC_GEN(VDIVPD, vdivpd),
    TRANS_FUNC_GEN(VDIVPS, vdivps),
    TRANS_FUNC_GEN(VDIVSD ,vdivsd),
    TRANS_FUNC_GEN(VDIVSS, vdivss),
    TRANS_FUNC_GEN(VSQRTPD, vsqrtpd),
    TRANS_FUNC_GEN(VSQRTPS, vsqrtps),
    TRANS_FUNC_GEN(VSQRTSD, vsqrtsd),
    TRANS_FUNC_GEN(VSQRTSS, vsqrtss),
    TRANS_FUNC_GEN(VADDSUBPD, vaddsubpd),
    TRANS_FUNC_GEN(VADDSUBPS, vaddsubps),
    TRANS_FUNC_GEN(VHADDPD, vhaddpd),
    TRANS_FUNC_GEN(VHADDPS, vhaddps),
    TRANS_FUNC_GEN(VHSUBPD, vhsubpd),
    TRANS_FUNC_GEN(VHSUBPS, vhsubps),
    TRANS_FUNC_GEN(VANDNPD, vandnpd),
    TRANS_FUNC_GEN(VANDNPS, vandnps),
    TRANS_FUNC_GEN(VANDPD, vandpd),
    TRANS_FUNC_GEN(VANDPS, vandps),
    TRANS_FUNC_GEN(VORPD, vorpd),
    TRANS_FUNC_GEN(VORPS, vorps),
    TRANS_FUNC_GEN(VXORPD, vxorpd),
    TRANS_FUNC_GEN(VXORPS, vxorps),
    TRANS_FUNC_GEN(VMAXPD, vmaxpx),
    TRANS_FUNC_GEN(VMAXPS, vmaxpx),
    TRANS_FUNC_GEN(VMAXSD, vmaxsx),
    TRANS_FUNC_GEN(VMAXSS, vmaxsx),
    TRANS_FUNC_GEN(VMINPD, vminpx),
    TRANS_FUNC_GEN(VMINPS, vminpx),
    TRANS_FUNC_GEN(VMINSD, vminsx),
    TRANS_FUNC_GEN(VMINSS, vminsx),
    TRANS_FUNC_GEN(VBLENDPD, vblendpd),
    TRANS_FUNC_GEN(VBLENDPS, vblendps),
    TRANS_FUNC_GEN(VBLENDVPD, vblendvpd),
    TRANS_FUNC_GEN(VBLENDVPS, vblendvps),
    TRANS_FUNC_GEN(VBROADCASTF128, vbroadcastf128),
    TRANS_FUNC_GEN(VBROADCASTI128, vbroadcasti128),
    TRANS_FUNC_GEN(VBROADCASTSD, vbroadcastsd),
    TRANS_FUNC_GEN(VBROADCASTSS, vbroadcastss),
    TRANS_FUNC_GEN(VEXTRACTF128, vextractf128),
    TRANS_FUNC_GEN(VEXTRACTI128, vextracti128),
    TRANS_FUNC_GEN(VEXTRACTPS, vextractps),
    TRANS_FUNC_GEN(VINSERTF128, vinsertf128),
    TRANS_FUNC_GEN(VINSERTI128, vinserti128),
    TRANS_FUNC_GEN(VINSERTPS, vinsertps),
    TRANS_FUNC_GEN(VSHUFPD, vshufpd),
    TRANS_FUNC_GEN(VSHUFPS, vshufps),
    TRANS_FUNC_GEN(VUNPCKHPD, vunpckhpd),
    TRANS_FUNC_GEN(VUNPCKHPS, vunpckhps),
    TRANS_FUNC_GEN(VUNPCKLPD, vunpcklpd),
    TRANS_FUNC_GEN(VUNPCKLPS, vunpcklps),
    TRANS_FUNC_GEN(VPSLLDQ, vpslldq),
    TRANS_FUNC_GEN(VPSLLD, vpsllx),
    TRANS_FUNC_GEN(VPSLLQ, vpsllx),
    TRANS_FUNC_GEN(VPSLLW, vpsllx),
    TRANS_FUNC_GEN(VPSRAD, vpsrax),
    TRANS_FUNC_GEN(VPSRAW, vpsrax),
    TRANS_FUNC_GEN(VPSRLDQ, vpsrldq),
    TRANS_FUNC_GEN(VPSRLD, vpsrlx),
    TRANS_FUNC_GEN(VPSRLQ, vpsrlx),
    TRANS_FUNC_GEN(VPSRLW, vpsrlx),
    TRANS_FUNC_GEN(VPCMPEQB, vpcmpeqx),
    TRANS_FUNC_GEN(VPCMPEQD, vpcmpeqx),
    TRANS_FUNC_GEN(VPCMPEQQ, vpcmpeqx),
    TRANS_FUNC_GEN(VPCMPEQW, vpcmpeqx),
    TRANS_FUNC_GEN(VPCMPGTB, vpcmpgtx),
    TRANS_FUNC_GEN(VPCMPGTD, vpcmpgtx),
    TRANS_FUNC_GEN(VPCMPGTQ, vpcmpgtx),
    TRANS_FUNC_GEN(VPCMPGTW, vpcmpgtx),
    TRANS_FUNC_GEN(VUCOMISD, vucomisd),
    TRANS_FUNC_GEN(VUCOMISS, vucomiss),
    TRANS_FUNC_GEN(VCOMISD, vcomisd),
    TRANS_FUNC_GEN(VCOMISS, vcomiss),
    TRANS_FUNC_GEN(VPABSB, vpabsx),
    TRANS_FUNC_GEN(VPABSD, vpabsx),
    TRANS_FUNC_GEN(VPABSW, vpabsx),
    TRANS_FUNC_GEN(VPACKUSDW, vpackusxx),
    TRANS_FUNC_GEN(VPACKUSWB, vpackusxx),
    TRANS_FUNC_GEN(VPADDB, vpaddx),
    TRANS_FUNC_GEN(VPADDD, vpaddx),
    TRANS_FUNC_GEN(VPADDQ, vpaddx),
    TRANS_FUNC_GEN(VPADDW, vpaddx),
    TRANS_FUNC_GEN(VPANDN, vpandn),
    TRANS_FUNC_GEN(VPAND, vpand),
    TRANS_FUNC_GEN(VPBLENDD, vpblendd),
    TRANS_FUNC_GEN(VPBLENDVB, vpblendvb),
    TRANS_FUNC_GEN(VPBLENDW, vpblendw),
    TRANS_FUNC_GEN(VPERM2F128, vperm2f128),
    TRANS_FUNC_GEN(VPERM2I128, vperm2i128),
    TRANS_FUNC_GEN(VPERMD, vpermd),
    TRANS_FUNC_GEN(VPERMQ, vpermq),
    TRANS_FUNC_GEN(VPEXTRB, vpextrx),
    TRANS_FUNC_GEN(VPEXTRD, vpextrx),
    TRANS_FUNC_GEN(VPEXTRQ, vpextrx),
    TRANS_FUNC_GEN(VPEXTRW, vpextrx),
    TRANS_FUNC_GEN(VPMINUB, vpminux),
    TRANS_FUNC_GEN(VPMINUD, vpminux),
    TRANS_FUNC_GEN(VPMINUW, vpminux),
    TRANS_FUNC_GEN(VPMOVSXBD, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVSXBQ, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVSXBW, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVSXDQ, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVSXWD, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVSXWQ, vpmovsxxx),
    TRANS_FUNC_GEN(VPMOVZXBD, vpmovzxxx),
    TRANS_FUNC_GEN(VPMOVZXBQ, vpmovzxxx),
    TRANS_FUNC_GEN(VPMOVZXBW, vpmovzxxx),
    TRANS_FUNC_GEN(VPMOVZXDQ, vpmovzxxx),
    TRANS_FUNC_GEN(VPMOVZXWD, vpmovzxxx),
    TRANS_FUNC_GEN(VPMOVZXWQ, vpmovzxxx),
    TRANS_FUNC_GEN(VPMULLD, vpmullx),
    TRANS_FUNC_GEN(VPMULLW, vpmullx),
    TRANS_FUNC_GEN(VPMULUDQ, vpmullx),
    TRANS_FUNC_GEN(VPOR, vpor),
    TRANS_FUNC_GEN(VPSHUFB, vpshufb),
    TRANS_FUNC_GEN(VPSUBB, vpsubx),
    TRANS_FUNC_GEN(VPSUBD, vpsubx),
    TRANS_FUNC_GEN(VPSUBQ, vpsubx),
    TRANS_FUNC_GEN(VPSUBSB, vpsubx),
    TRANS_FUNC_GEN(VPSUBSW, vpsubx),
    TRANS_FUNC_GEN(VPSUBUSB, vpsubx),
    TRANS_FUNC_GEN(VPSUBUSW, vpsubx),
    TRANS_FUNC_GEN(VPSUBW, vpsubx),
    TRANS_FUNC_GEN(VPTEST, vptest),
    TRANS_FUNC_GEN(VPUNPCKHBW, vpunpckhxx),
    TRANS_FUNC_GEN(VPUNPCKHDQ, vpunpckhxx),
    TRANS_FUNC_GEN(VPUNPCKHQDQ, vpunpckhxx),
    TRANS_FUNC_GEN(VPUNPCKHWD, vpunpckhxx),
    TRANS_FUNC_GEN(VPUNPCKLBW, vpunpcklxx),
    TRANS_FUNC_GEN(VPUNPCKLDQ, vpunpcklxx),
    TRANS_FUNC_GEN(VPUNPCKLQDQ, vpunpcklxx),
    TRANS_FUNC_GEN(VPUNPCKLWD, vpunpcklxx),
    TRANS_FUNC_GEN(VPXOR, vpxor),
    TRANS_FUNC_GEN(VCVTDQ2PD, vcvtdq2pd),
    TRANS_FUNC_GEN(VCVTDQ2PS, vcvtdq2ps),
    TRANS_FUNC_GEN(VCVTPD2DQ, vcvtpd2dq),
    TRANS_FUNC_GEN(VCVTPD2DQX, vcvtpd2dq),
    TRANS_FUNC_GEN(VCVTPD2PS, vcvtpd2ps),
    TRANS_FUNC_GEN(VCVTPD2PSX, vcvtpd2ps),
    TRANS_FUNC_GEN(VCVTPS2DQ, vcvtps2dq),
    TRANS_FUNC_GEN(VCVTPS2PD, vcvtps2pd),
    TRANS_FUNC_GEN(VCVTSD2SS, vcvtsd2ss),
    TRANS_FUNC_GEN(VCVTSI2SD, vcvtsi2sd),
    TRANS_FUNC_GEN(VCVTSI2SS, vcvtsi2ss),
    TRANS_FUNC_GEN(VCVTSS2SD, vcvtss2sd),
    TRANS_FUNC_GEN(VCVTTPD2DQ, vcvttpd2dq),
    TRANS_FUNC_GEN(VCVTTPD2DQX, vcvttpd2dq),
    TRANS_FUNC_GEN(VCVTTPS2DQ, vcvttps2dq),
    TRANS_FUNC_GEN(VCVTTSD2SI, cvttsx2si),
    TRANS_FUNC_GEN(VCVTTSS2SI, cvttsx2si),
    TRANS_FUNC_GEN(VFMADD132PD, vfmaddxxxpd),
    TRANS_FUNC_GEN(VFMADD132PS, vfmaddxxxps),
    TRANS_FUNC_GEN(VFMADD132SD, vfmaddxxxsd),
    TRANS_FUNC_GEN(VFMADD132SS, vfmaddxxxss),
    TRANS_FUNC_GEN(VFMADD213PD, vfmaddxxxpd),
    TRANS_FUNC_GEN(VFMADD213PS, vfmaddxxxps),
    TRANS_FUNC_GEN(VFMADD213SD, vfmaddxxxsd),
    TRANS_FUNC_GEN(VFMADD213SS, vfmaddxxxss),
    TRANS_FUNC_GEN(VFMADD231PD, vfmaddxxxpd),
    TRANS_FUNC_GEN(VFMADD231PS, vfmaddxxxps),
    TRANS_FUNC_GEN(VFMADD231SD, vfmaddxxxsd),
    TRANS_FUNC_GEN(VFMADD231SS, vfmaddxxxss),
    TRANS_FUNC_GEN(VFMADDSUB132PD, vfmaddsubxxxpd),
    TRANS_FUNC_GEN(VFMADDSUB132PS, vfmaddsubxxxps),
    TRANS_FUNC_GEN(VFMADDSUB213PD, vfmaddsubxxxpd),
    TRANS_FUNC_GEN(VFMADDSUB213PS, vfmaddsubxxxps),
    TRANS_FUNC_GEN(VFMADDSUB231PD, vfmaddsubxxxpd),
    TRANS_FUNC_GEN(VFMADDSUB231PS, vfmaddsubxxxps),
    TRANS_FUNC_GEN(VFMSUB132PD, vfmsubxxxpd),
    TRANS_FUNC_GEN(VFMSUB132PS, vfmsubxxxps),
    TRANS_FUNC_GEN(VFMSUB132SD, vfmsubxxxsd),
    TRANS_FUNC_GEN(VFMSUB132SS, vfmsubxxxss),
    TRANS_FUNC_GEN(VFMSUB213PD, vfmsubxxxpd),
    TRANS_FUNC_GEN(VFMSUB213PS, vfmsubxxxps),
    TRANS_FUNC_GEN(VFMSUB213SD, vfmsubxxxsd),
    TRANS_FUNC_GEN(VFMSUB213SS, vfmsubxxxss),
    TRANS_FUNC_GEN(VFMSUB231PD, vfmsubxxxpd),
    TRANS_FUNC_GEN(VFMSUB231PS, vfmsubxxxps),
    TRANS_FUNC_GEN(VFMSUB231SD, vfmsubxxxsd),
    TRANS_FUNC_GEN(VFMSUB231SS, vfmsubxxxss),
    TRANS_FUNC_GEN(VFMSUBADD132PD, vfmsubaddxxxpd),
    TRANS_FUNC_GEN(VFMSUBADD132PS, vfmsubaddxxxps),
    TRANS_FUNC_GEN(VFMSUBADD213PD, vfmsubaddxxxpd),
    TRANS_FUNC_GEN(VFMSUBADD213PS, vfmsubaddxxxps),
    TRANS_FUNC_GEN(VFMSUBADD231PD, vfmsubaddxxxpd),
    TRANS_FUNC_GEN(VFMSUBADD231PS, vfmsubaddxxxps),
    TRANS_FUNC_GEN(VFNMADD132PD, vfnmaddxxxpd),
    TRANS_FUNC_GEN(VFNMADD132PS, vfnmaddxxxps),
    TRANS_FUNC_GEN(VFNMADD132SD, vfnmaddxxxsd),
    TRANS_FUNC_GEN(VFNMADD132SS, vfnmaddxxxss),
    TRANS_FUNC_GEN(VFNMADD213PD, vfnmaddxxxpd),
    TRANS_FUNC_GEN(VFNMADD213PS, vfnmaddxxxps),
    TRANS_FUNC_GEN(VFNMADD213SD, vfnmaddxxxsd),
    TRANS_FUNC_GEN(VFNMADD213SS, vfnmaddxxxss),
    TRANS_FUNC_GEN(VFNMADD231PD, vfnmaddxxxpd),
    TRANS_FUNC_GEN(VFNMADD231PS, vfnmaddxxxps),
    TRANS_FUNC_GEN(VFNMADD231SD, vfnmaddxxxsd),
    TRANS_FUNC_GEN(VFNMADD231SS, vfnmaddxxxss),
    TRANS_FUNC_GEN(VFNMSUB132PD, vfnmsubxxxpd),
    TRANS_FUNC_GEN(VFNMSUB132PS, vfnmsubxxxps),
    TRANS_FUNC_GEN(VFNMSUB132SD, vfnmsubxxxsd),
    TRANS_FUNC_GEN(VFNMSUB132SS, vfnmsubxxxss),
    TRANS_FUNC_GEN(VFNMSUB213PD, vfnmsubxxxpd),
    TRANS_FUNC_GEN(VFNMSUB213PS, vfnmsubxxxps),
    TRANS_FUNC_GEN(VFNMSUB213SD, vfnmsubxxxsd),
    TRANS_FUNC_GEN(VFNMSUB213SS, vfnmsubxxxss),
    TRANS_FUNC_GEN(VFNMSUB231PD, vfnmsubxxxpd),
    TRANS_FUNC_GEN(VFNMSUB231PS, vfnmsubxxxps),
    TRANS_FUNC_GEN(VFNMSUB231SD, vfnmsubxxxsd),
    TRANS_FUNC_GEN(VFNMSUB231SS, vfnmsubxxxss),
    TRANS_FUNC_GEN(VCMPPD, vcmppd),
    TRANS_FUNC_GEN(VCMPEQPD, vcmpeqpd),
    TRANS_FUNC_GEN(VCMPLTPD, vcmpltpd),
    TRANS_FUNC_GEN(VCMPLEPD, vcmplepd),
    TRANS_FUNC_GEN(VCMPUNORDPD, vcmpunordpd),
    TRANS_FUNC_GEN(VCMPNEQPD, vcmpneqpd),
    TRANS_FUNC_GEN(VCMPNLTPD, vcmpnltpd),
    TRANS_FUNC_GEN(VCMPNLEPD, vcmpnlepd),
    TRANS_FUNC_GEN(VCMPORDPD, vcmpordpd),
    TRANS_FUNC_GEN(VCMPEQ_UQPD, vcmpeq_uqpd),
    TRANS_FUNC_GEN(VCMPNGEPD, vcmpngepd),
    TRANS_FUNC_GEN(VCMPNGTPD, vcmpngtpd),
    TRANS_FUNC_GEN(VCMPFALSEPD, vcmpfalsepd),
    TRANS_FUNC_GEN(VCMPNEQ_OQPD, vcmpneq_oqpd),
    TRANS_FUNC_GEN(VCMPGEPD, vcmpgepd),
    TRANS_FUNC_GEN(VCMPGTPD, vcmpgtpd),
    TRANS_FUNC_GEN(VCMPTRUEPD, vcmptruepd),
    TRANS_FUNC_GEN(VCMPEQ_OSPD, vcmpeq_ospd),
    TRANS_FUNC_GEN(VCMPLT_OQPD, vcmplt_oqpd),
    TRANS_FUNC_GEN(VCMPLE_OQPD, vcmple_oqpd),
    TRANS_FUNC_GEN(VCMPUNORD_SPD, vcmpunord_spd),
    TRANS_FUNC_GEN(VCMPNEQ_USPD, vcmpneq_uspd),
    TRANS_FUNC_GEN(VCMPNLT_UQPD, vcmpnlt_uqpd),
    TRANS_FUNC_GEN(VCMPNLE_UQPD, vcmpnle_uqpd),
    TRANS_FUNC_GEN(VCMPORD_SPD, vcmpord_spd),
    TRANS_FUNC_GEN(VCMPEQ_USPD, vcmpeq_uspd),
    TRANS_FUNC_GEN(VCMPNGE_UQPD, vcmpnge_uqpd),
    TRANS_FUNC_GEN(VCMPNGT_UQPD, vcmpngt_uqpd),
    TRANS_FUNC_GEN(VCMPFALSE_OSPD, vcmpfalse_ospd),
    TRANS_FUNC_GEN(VCMPNEQ_OSPD, vcmpneq_ospd),
    TRANS_FUNC_GEN(VCMPGE_OQPD, vcmpge_oqpd),
    TRANS_FUNC_GEN(VCMPGT_OQPD, vcmpgt_oqpd),
    TRANS_FUNC_GEN(VCMPTRUE_USPD, vcmptrue_uspd),
    TRANS_FUNC_GEN(VCMPPS, vcmpps),
    TRANS_FUNC_GEN(VCMPEQPS, vcmpeqps),
    TRANS_FUNC_GEN(VCMPLTPS, vcmpltps),
    TRANS_FUNC_GEN(VCMPLEPS, vcmpleps),
    TRANS_FUNC_GEN(VCMPUNORDPS, vcmpunordps),
    TRANS_FUNC_GEN(VCMPNEQPS, vcmpneqps),
    TRANS_FUNC_GEN(VCMPNLTPS, vcmpnltps),
    TRANS_FUNC_GEN(VCMPNLEPS, vcmpnleps),
    TRANS_FUNC_GEN(VCMPORDPS, vcmpordps),
    TRANS_FUNC_GEN(VCMPEQ_UQPS, vcmpeq_uqps),
    TRANS_FUNC_GEN(VCMPNGEPS, vcmpngeps),
    TRANS_FUNC_GEN(VCMPNGTPS, vcmpngtps),
    TRANS_FUNC_GEN(VCMPFALSEPS, vcmpfalseps),
    TRANS_FUNC_GEN(VCMPNEQ_OQPS, vcmpneq_oqps),
    TRANS_FUNC_GEN(VCMPGEPS, vcmpgeps),
    TRANS_FUNC_GEN(VCMPGTPS, vcmpgtps),
    TRANS_FUNC_GEN(VCMPTRUEPS, vcmptrueps),
    TRANS_FUNC_GEN(VCMPEQ_OSPS, vcmpeq_osps),
    TRANS_FUNC_GEN(VCMPLT_OQPS, vcmplt_oqps),
    TRANS_FUNC_GEN(VCMPLE_OQPS, vcmple_oqps),
    TRANS_FUNC_GEN(VCMPUNORD_SPS, vcmpunord_sps),
    TRANS_FUNC_GEN(VCMPNEQ_USPS, vcmpneq_usps),
    TRANS_FUNC_GEN(VCMPNLT_UQPS, vcmpnlt_uqps),
    TRANS_FUNC_GEN(VCMPNLE_UQPS, vcmpnle_uqps),
    TRANS_FUNC_GEN(VCMPORD_SPS, vcmpord_sps),
    TRANS_FUNC_GEN(VCMPEQ_USPS, vcmpeq_usps),
    TRANS_FUNC_GEN(VCMPNGE_UQPS, vcmpnge_uqps),
    TRANS_FUNC_GEN(VCMPNGT_UQPS, vcmpngt_uqps),
    TRANS_FUNC_GEN(VCMPFALSE_OSPS, vcmpfalse_osps),
    TRANS_FUNC_GEN(VCMPNEQ_OSPS, vcmpneq_osps),
    TRANS_FUNC_GEN(VCMPGE_OQPS, vcmpge_oqps),
    TRANS_FUNC_GEN(VCMPGT_OQPS, vcmpgt_oqps),
    TRANS_FUNC_GEN(VCMPTRUE_USPS, vcmptrue_usps),
    TRANS_FUNC_GEN(VCMPSD, vcmpsd),
    TRANS_FUNC_GEN(VCMPEQSD, vcmpeqsd),
    TRANS_FUNC_GEN(VCMPLTSD, vcmpltsd),
    TRANS_FUNC_GEN(VCMPLESD, vcmplesd),
    TRANS_FUNC_GEN(VCMPUNORDSD, vcmpunordsd),
    TRANS_FUNC_GEN(VCMPNEQSD, vcmpneqsd),
    TRANS_FUNC_GEN(VCMPNLTSD, vcmpnltsd),
    TRANS_FUNC_GEN(VCMPNLESD, vcmpnlesd),
    TRANS_FUNC_GEN(VCMPORDSD, vcmpordsd),
    TRANS_FUNC_GEN(VCMPEQ_UQSD, vcmpeq_uqsd),
    TRANS_FUNC_GEN(VCMPNGESD, vcmpngesd),
    TRANS_FUNC_GEN(VCMPNGTSD, vcmpngtsd),
    TRANS_FUNC_GEN(VCMPFALSESD, vcmpfalsesd),
    TRANS_FUNC_GEN(VCMPNEQ_OQSD, vcmpneq_oqsd),
    TRANS_FUNC_GEN(VCMPGESD, vcmpgesd),
    TRANS_FUNC_GEN(VCMPGTSD, vcmpgtsd),
    TRANS_FUNC_GEN(VCMPTRUESD, vcmptruesd),
    TRANS_FUNC_GEN(VCMPEQ_OSSD, vcmpeq_ossd),
    TRANS_FUNC_GEN(VCMPLT_OQSD, vcmplt_oqsd),
    TRANS_FUNC_GEN(VCMPLE_OQSD, vcmple_oqsd),
    TRANS_FUNC_GEN(VCMPUNORD_SSD, vcmpunord_ssd),
    TRANS_FUNC_GEN(VCMPNEQ_USSD, vcmpneq_ussd),
    TRANS_FUNC_GEN(VCMPNLT_UQSD, vcmpnlt_uqsd),
    TRANS_FUNC_GEN(VCMPNLE_UQSD, vcmpnle_uqsd),
    TRANS_FUNC_GEN(VCMPORD_SSD, vcmpord_ssd),
    TRANS_FUNC_GEN(VCMPEQ_USSD, vcmpeq_ussd),
    TRANS_FUNC_GEN(VCMPNGE_UQSD, vcmpnge_uqsd),
    TRANS_FUNC_GEN(VCMPNGT_UQSD, vcmpngt_uqsd),
    TRANS_FUNC_GEN(VCMPFALSE_OSSD, vcmpfalse_ossd),
    TRANS_FUNC_GEN(VCMPNEQ_OSSD, vcmpneq_ossd),
    TRANS_FUNC_GEN(VCMPGE_OQSD, vcmpge_oqsd),
    TRANS_FUNC_GEN(VCMPGT_OQSD, vcmpgt_oqsd),
    TRANS_FUNC_GEN(VCMPTRUE_USSD, vcmptrue_ussd),
    TRANS_FUNC_GEN(VCMPSS, vcmpss),
    TRANS_FUNC_GEN(VCMPEQSS, vcmpeqss),
    TRANS_FUNC_GEN(VCMPLTSS, vcmpltss),
    TRANS_FUNC_GEN(VCMPLESS, vcmpless),
    TRANS_FUNC_GEN(VCMPUNORDSS, vcmpunordss),
    TRANS_FUNC_GEN(VCMPNEQSS, vcmpneqss),
    TRANS_FUNC_GEN(VCMPNLTSS, vcmpnltss),
    TRANS_FUNC_GEN(VCMPNLESS, vcmpnless),
    TRANS_FUNC_GEN(VCMPORDSS, vcmpordss),
    TRANS_FUNC_GEN(VCMPEQ_UQSS, vcmpeq_uqss),
    TRANS_FUNC_GEN(VCMPNGESS, vcmpngess),
    TRANS_FUNC_GEN(VCMPNGTSS, vcmpngtss),
    TRANS_FUNC_GEN(VCMPFALSESS, vcmpfalsess),
    TRANS_FUNC_GEN(VCMPNEQ_OQSS, vcmpneq_oqss),
    TRANS_FUNC_GEN(VCMPGESS, vcmpgess),
    TRANS_FUNC_GEN(VCMPGTSS, vcmpgtss),
    TRANS_FUNC_GEN(VCMPTRUESS, vcmptruess),
    TRANS_FUNC_GEN(VCMPEQ_OSSS, vcmpeq_osss),
    TRANS_FUNC_GEN(VCMPLT_OQSS, vcmplt_oqss),
    TRANS_FUNC_GEN(VCMPLE_OQSS, vcmple_oqss),
    TRANS_FUNC_GEN(VCMPUNORD_SSS, vcmpunord_sss),
    TRANS_FUNC_GEN(VCMPNEQ_USSS, vcmpneq_usss),
    TRANS_FUNC_GEN(VCMPNLT_UQSS, vcmpnlt_uqss),
    TRANS_FUNC_GEN(VCMPNLE_UQSS, vcmpnle_uqss),
    TRANS_FUNC_GEN(VCMPORD_SSS, vcmpord_sss),
    TRANS_FUNC_GEN(VCMPEQ_USSS, vcmpeq_usss),
    TRANS_FUNC_GEN(VCMPNGE_UQSS, vcmpnge_uqss),
    TRANS_FUNC_GEN(VCMPNGT_UQSS, vcmpngt_uqss),
    TRANS_FUNC_GEN(VCMPFALSE_OSSS, vcmpfalse_osss),
    TRANS_FUNC_GEN(VCMPNEQ_OSSS, vcmpneq_osss),
    TRANS_FUNC_GEN(VCMPGE_OQSS, vcmpge_oqss),
    TRANS_FUNC_GEN(VCMPGT_OQSS, vcmpgt_oqss),
    TRANS_FUNC_GEN(VCMPTRUE_USSS, vcmptrue_usss),
    TRANS_FUNC_GEN(VPBROADCASTQ, vpbroadcastq),
    TRANS_FUNC_GEN(VPADDQ, vpaddq),
    TRANS_FUNC_GEN(VZEROUPPER, vzeroupper),
    //TRANS_FUNC_GEN(VPINSRB, vpinsrb),
    //TRANS_FUNC_GEN(VPINSRQ, vpinsrq),
    TRANS_FUNC_GEN(XGETBV, xgetbv_wrap),
    TRANS_FUNC_GEN(XSETBV, xsetbv_wrap),
    TRANS_FUNC_GEN(XSAVE, xsave_wrap),
    TRANS_FUNC_GEN(XSAVE64, xsave_wrap),
    TRANS_FUNC_GEN(XSAVEOPT, xsaveopt_wrap),
    TRANS_FUNC_GEN(XSAVEOPT64, xsaveopt_wrap),
    TRANS_FUNC_GEN(XRSTOR, xrstor_wrap),
    TRANS_FUNC_GEN(XRSTOR64, xrstor_wrap),
    TRANS_FUNC_GEN(VPBROADCASTD, vpbroadcastd),
    //TRANS_FUNC_GEN(VPMAXSD, vpmaxsd),
    //TRANS_FUNC_GEN(VPMINSD, vpminsd),
#endif
    TRANS_FUNC_GEN(ANDN, andn),
    TRANS_FUNC_GEN(MOVBE, movbe),
    TRANS_FUNC_GEN(RORX, rorx),
    TRANS_FUNC_GEN(BLSI, blsi),
#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VPADDSB, vpaddx),
    TRANS_FUNC_GEN(VPADDSW, vpaddx),
    TRANS_FUNC_GEN(VPADDUSB, vpaddx),
    TRANS_FUNC_GEN(VPADDUSW, vpaddx),
    TRANS_FUNC_GEN(VCVTSS2SI, cvtsx2si),
    TRANS_FUNC_GEN(VCVTSD2SI, cvtsx2si),
    TRANS_FUNC_GEN(VPACKSSDW, vpackssxx),
    TRANS_FUNC_GEN(VPACKSSWB, vpackssxx),
    TRANS_FUNC_GEN(VPSHUFHW, vpshufhw),
    TRANS_FUNC_GEN(VPSHUFLW, vpshuflw),
    TRANS_FUNC_GEN(VPAVGB, vpavgb),
    TRANS_FUNC_GEN(VPAVGW, vpavgw),
    TRANS_FUNC_GEN(VDPPD, vdppd),
    TRANS_FUNC_GEN(VDPPS, vdpps),
    TRANS_FUNC_GEN(VMASKMOVDQU, maskmovdqu),
    TRANS_FUNC_GEN(VMPSADBW, vmpsadbw),
    TRANS_FUNC_GEN(VPHADDW, vphaddw),
    TRANS_FUNC_GEN(VPHADDD, vphaddd),
    TRANS_FUNC_GEN(VPHADDSW, vphaddsw),
    TRANS_FUNC_GEN(VPSADBW, vpsadbw),
    TRANS_FUNC_GEN(VROUNDPS, vroundps),
    TRANS_FUNC_GEN(VROUNDSS, vroundss),
    TRANS_FUNC_GEN(VROUNDPD, vroundpd),
    TRANS_FUNC_GEN(VROUNDSD, vroundsd),
#endif

#ifndef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(PCMPESTRI, pcmpestri),
#else
    TRANS_FUNC_GEN(PCMPESTRI, vpcmpestri),
#endif
    TRANS_FUNC_GEN(PCMPESTRM, pcmpestrm),
#ifndef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(PCMPISTRI, pcmpistri),
#else
    TRANS_FUNC_GEN(PCMPISTRI, vpcmpistri),
#endif
    TRANS_FUNC_GEN(PCMPISTRM, pcmpistrm),
#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VPCMPESTRI, vpcmpestri),
    TRANS_FUNC_GEN(VPCMPESTRM, vpcmpestrm),
    TRANS_FUNC_GEN(VPCMPISTRI, vpcmpistri),
    TRANS_FUNC_GEN(VPCMPISTRM, vpcmpistrm),
#endif

    TRANS_FUNC_GEN(AESDEC, aesdec),
    TRANS_FUNC_GEN(AESDECLAST, aesdeclast),
    TRANS_FUNC_GEN(AESENC, aesenc),
    TRANS_FUNC_GEN(AESENCLAST, aesenclast),
    TRANS_FUNC_GEN(AESIMC, aesimc),
    TRANS_FUNC_GEN(AESKEYGENASSIST, aeskeygenassist),

#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VAESDEC, vaesdec),
    TRANS_FUNC_GEN(VAESDECLAST, vaesdeclast),
    TRANS_FUNC_GEN(VAESENC, vaesenc),
    TRANS_FUNC_GEN(VAESENCLAST, vaesenclast),
    TRANS_FUNC_GEN(VAESIMC, vaesimc),
    TRANS_FUNC_GEN(VAESKEYGENASSIST, vaeskeygenassist),
    TRANS_FUNC_GEN(VPSRLVQ, vpsrlvq),
    TRANS_FUNC_GEN(VPSRLVD, vpsrlvd),
    TRANS_FUNC_GEN(VPGATHERDD, vpgatherdd),
    TRANS_FUNC_GEN(VPGATHERQD, vpgatherqd),
    TRANS_FUNC_GEN(VPGATHERDQ, vpgatherdq),
    TRANS_FUNC_GEN(VPGATHERQQ, vpgatherqq),
    TRANS_FUNC_GEN(VGATHERDPD, vpgatherdq),
    TRANS_FUNC_GEN(VGATHERQPD, vpgatherqq),
    TRANS_FUNC_GEN(VGATHERDPS, vpgatherdd),
    TRANS_FUNC_GEN(VGATHERQPS, vpgatherqd),
#endif

    TRANS_FUNC_GEN(PEXT, pext),
    TRANS_FUNC_GEN(PDEP, pdep),
    TRANS_FUNC_GEN(BEXTR, bextr),
    TRANS_FUNC_GEN(BLSMSK, blsmsk),
    TRANS_FUNC_GEN(BZHI, bzhi),
    TRANS_FUNC_GEN(LZCNT, lzcnt),
    TRANS_FUNC_GEN(ADCX, adcx),
    TRANS_FUNC_GEN(ADOX, adox),
#ifdef CONFIG_LATX_AVX_OPT
    TRANS_FUNC_GEN(VPBROADCASTB, vpbroadcastb),
    TRANS_FUNC_GEN(VPBROADCASTW, vpbroadcastw),
#endif
    TRANS_FUNC_GEN(CRC32, crc32),
    TRANS_FUNC_GEN(PCLMULQDQ, pclmulqdq),

    TRANS_FUNC_GEN(BNDMOV, nop),
    TRANS_FUNC_GEN_REAL(ENDING, NULL),
};

static void reset_aes_table_cache_for_non_aes(IR1_INST *ir1)
{
    TRANSLATION_DATA *t = lsenv->tr_data;

    if (ir1_opcode(ir1) != dt_X86_INS_AESENC &&
        ir1_opcode(ir1) != dt_X86_INS_AESENCLAST
#ifdef CONFIG_LATX_AVX_OPT
        && ir1_opcode(ir1) != dt_X86_INS_VAESENC
        && ir1_opcode(ir1) != dt_X86_INS_VAESENCLAST
#endif
        ) {
        t->aes_table_kind = 0;
    }
}

#ifndef CONFIG_LATX_AVX_OPT
static bool is_vex_vector_instruction(IR1_INST *insn)
{
    /* Segment and address-size overrides may precede a VEX prefix. */
    size_t i = 0;
    while (i < insn->info->size) {
        switch (insn->info->bytes[i++]) {
        case 0x26: case 0x2e: case 0x36: case 0x3e:
        case 0x64: case 0x65: case 0x67:
            continue;
        case 0xc4: case 0xc5:
            /* BMI instructions also use VEX, but have no vector operands. */
            for (int n = 0; n < ir1_get_opnd_num(insn); n++) {
                IR1_OPND *opnd = ir1_get_opnd(insn, n);
                if (ir1_opnd_is_xmm(opnd) || ir1_opnd_is_ymm(opnd)) {
                    return true;
                }
            }
            return ir1_opcode(insn) == dt_X86_INS_VLDMXCSR ||
                   ir1_opcode(insn) == dt_X86_INS_VSTMXCSR ||
                   ir1_opcode(insn) == dt_X86_INS_VZEROUPPER ||
                   ir1_opcode(insn) == dt_X86_INS_VZEROALL;
        default:
            return false;
        }
    }
    return false;
}
#endif

static bool needs_legacy_xmm_upper_save(IR1_INST *ir1)
{
    if (ir1_get_opnd_num(ir1) == 0 ||
        !ir1_opnd_is_xmm(ir1_get_opnd(ir1, 0))) {
        return false;
    }

    /* Helpers already save and reload all 256 bits of the guest registers;
     * their C writeback touches only XMM. Do not keep an ftemp across a call.
     * In particular, PCMPxSTRM writes the implicit XMM0 in the saved state.
     */
    switch (ir1_opcode(ir1)) {
    case dt_X86_INS_PCMPESTRI:
    case dt_X86_INS_PCMPESTRM:
    case dt_X86_INS_PCMPISTRI:
    case dt_X86_INS_PCMPISTRM:
    case dt_X86_INS_SHA1MSG1:
    case dt_X86_INS_SHA1MSG2:
    case dt_X86_INS_SHA1NEXTE:
    case dt_X86_INS_SHA1RNDS4:
    case dt_X86_INS_SHA256MSG1:
    case dt_X86_INS_SHA256MSG2:
    case dt_X86_INS_SHA256RNDS2:
        return false;
    case dt_X86_INS_AESDEC:
    case dt_X86_INS_AESDECLAST:
    case dt_X86_INS_AESIMC:
    case dt_X86_INS_AESKEYGENASSIST:
        return option_vpaes;
    default:
        return true;
    }
}

bool ir1_translate(IR1_INST *ir1, bool check_ymmh)
{
    bool split_read = false;
    /* Legacy instructions have no YMM operands or vector indices. Keep
     * VEX, EVEX and XOP on the full operand path. */
    unsigned int prefix = ir1->info->x86.opcode[0];
    bool check_wide = option_enable_lasx &&
                      (prefix == 0xc4 || prefix == 0xc5 ||
                       prefix == 0x62 || prefix == 0x8f);
    /* Pattern translators also overwrite the cached table's temporary GPR. */
    reset_aes_table_cache_for_non_aes(ir1);

    bool instptn_skips_instruction = false;
    bool instptn_ends_tb_early = false;

#ifdef CONFIG_LATX_INSTS_PATTERN
    instptn_skips_instruction = ir1->instptn.opc == INSTPTN_OPC_NOP ||
                               ir1->instptn.opc == INSTPTN_OPC_NOP_DIV;
    /* A folded branch is emitted by this instruction; its original Jcc
     * is marked NOP and cannot be relied on to clear before a TU jump. */
    instptn_ends_tb_early = ir1->instptn.opc != INSTPTN_OPC_NONE &&
                            !instptn_skips_instruction &&
                            ir1->instptn.next &&
                            ir1->instptn.next->instptn.opc == INSTPTN_OPC_NOP &&
                            ir1_is_tb_ending(ir1->instptn.next);
#endif

    /* Keep the clear in the TB body; TU/AOT may replace generated exits. */
    if (ir1_is_tb_ending(ir1) || instptn_ends_tb_early) {
        emit_ymmh_zeros();
        lsenv->tr_data->ymmh_zero_pending = 0;
    }

    /* Legacy SSE can require ENV, but never a switch back to HOST. */
    if (option_enable_lasx && !instptn_skips_instruction && check_ymmh &&
        (check_wide || lsenv->tr_data->ymmh_mode != YMMH_ENV)) {
        int mode = vector_mode(ir1, NULL);
        if (mode == YMMH_EITHER) {
            mode = lsenv->tr_data->ymmh_mode == YMMH_HOST ?
                   YMMH_HOST : YMMH_ENV;
        }
        if (mode != YMMH_UNKNOWN) {
            switch_ymmh(mode == YMMH_ENV);
        }
    }
    if (check_wide && !instptn_skips_instruction) {
        int opnd_num = ir1_get_opnd_num(ir1);
        bool low_extract = (ir1_opcode(ir1) == dt_X86_INS_VEXTRACTF128 ||
                            ir1_opcode(ir1) == dt_X86_INS_VEXTRACTI128) &&
                           !(ir1_opnd_uimm(ir1_get_opnd(ir1, 2)) & 1);
        /* Materialize only YMM registers that this instruction reads. */
        for (int i = 1; i < opnd_num; ++i) {
            IR1_OPND *opnd = ir1_get_opnd(ir1, i);

            if (ir1_opnd_is_ymm(opnd)) {
                if (low_extract) {
                    continue;
                }
                /* A high insert reads only src1's low 128 bits. */
                if (i == 1 &&
                    (ir1_opcode(ir1) == dt_X86_INS_VINSERTF128 ||
                     ir1_opcode(ir1) == dt_X86_INS_VINSERTI128) &&
                    (ir1_opnd_uimm(ir1_get_opnd(ir1, 3)) & 1)) {
                    continue;
                }
                /* Extract already reads the saved half directly. */
                if (lsenv->tr_data->ymmh_mode == YMMH_ENV &&
                    ir1_opcode(ir1) != dt_X86_INS_VEXTRACTF128 &&
                    ir1_opcode(ir1) != dt_X86_INS_VEXTRACTI128) {
                    split_read = true;
                    sync_split_reg(ir1_opnd_base_reg_num(opnd), false);
                } else {
                    flush_pending_ymmh_zero(
                        ra_alloc_xmm(ir1_opnd_base_reg_num(opnd)));
                }
            } else if (ir1_opnd_is_mem(opnd) &&
                       ir1_opnd_has_index(opnd) &&
                       ir1_index_reg_is_ymm(opnd)) {
                /* Gather reads YMM indices embedded in the memory address. */
                flush_pending_ymmh_zero(
                    ra_alloc_xmm(ir1_opnd_vsib_index_reg_num(opnd)));
            }
        }
    }

    if (!split_read && lsenv->tr_data->ymmh_synced &&
        (ir1_opcode(ir1) != dt_X86_INS_VMOVDQU ||
         !ir1_opnd_is_ymm(ir1_get_opnd(ir1, 0)))) {
        lsenv->tr_data->ymmh_synced = 0;
    }
#ifdef CONFIG_LATX_INSTS_PATTERN
    if (try_translate_instptn(ir1)) {
        ra_free_all();
        return true;
    }
#endif

    /* 2. call translate_xx function */
    int tr_func_idx = ir1_opcode(ir1) - dt_X86_INS_INVALID;

    bool translation_success = false;

#ifdef CONFIG_LATX_DEBUG
    if (unlikely(latx_trace_mem)) {
        lsenv->current_ir1 = ir1_addr(ir1);
    }
#endif

    if (ir1_opcode(ir1) == dt_X86_INS_CALL) {
        if (!ir1_is_indirect_call(ir1)) {
            if (ir1_addr_next(ir1) == ir1_target_addr(ir1)) {
                return translate_callnext(ir1);
            } else if (ht_pc_thunk_lookup(ir1_target_addr(ir1)) >= 0) {
                return translate_callthunk(ir1);
            }
        }
    }

    if (option_softfpu) {
        int opnd_num = ir1_get_opnd_num(ir1);
        bool mmx_ins = false;
        for (int i = 0; i < opnd_num; i++) {
            if (ir1_opnd_is_mmx(ir1_get_opnd(ir1, i))) {
                mmx_ins = true;
            }
        }
        if (mmx_ins) {
            la_st_w(zero_ir2_opnd, env_ir2_opnd,
                      lsenv_offset_of_top(lsenv));
            la_st_d(zero_ir2_opnd, env_ir2_opnd,
                      lsenv_offset_of_tag_word(lsenv));
        }
    }

    /* Reference mode keeps the high half in a temporary for one write.
     * A pending clear takes precedence over the old physical bits. */
    IR2_OPND saved = ir2_opnd_new_none();
    IR2_OPND dest = ir2_opnd_new_none();
    if (option_sse_ymmh && !option_sse_ymmh_opt && !check_wide &&
        needs_legacy_xmm_upper_save(ir1)) {
        dest = ra_alloc_xmm(ir1_opnd_base_reg_num(ir1_get_opnd(ir1, 0)));
        flush_pending_ymmh_zero(dest);
        saved = ra_alloc_ftemp();
        la_xvori_b(saved, dest, 0);
    }

    // MOVSD means movsd(movs) or movsd(sse2) , diff opcode
    if (ir1_opcode(ir1) == dt_X86_INS_MOVSD) {
        if (ir1->info->x86.opcode[0] == 0xa5) {
            translation_success = translate_movs(ir1);
        } else if (ir1->info->x86.opcode[0] == 0x0f) {
            translation_success = translate_movsd(ir1);
        } else {
            ir1_opcode_dump(ir1);
        }
    } else if (ir1_opcode(ir1) == dt_X86_INS_CMPSD) {
        if (ir1->info->x86.opcode[0] == 0x0f) {
            translation_success = translate_cmpsd(ir1);
        } else if (ir1->info->x86.opcode[0] == 0xa7) {
            translation_success = translate_cmps(ir1);
        } else {
            ir1_opcode_dump(ir1);
        }
    } else {
        if (translate_functions[tr_func_idx] == NULL) {
#ifndef CONFIG_LATX_AVX_OPT
            if (is_vex_vector_instruction(ir1)) {
                warn_report_once("AVX instruction at 0x%" PRIx64
                                 " requires AVX translation support. Rebuild LATX "
                                 "with --enable-latx-avx-opt "
                                 "(./latxbuild/build%d.sh -c -a).",
                                 (uint64_t)ir1_addr(ir1), TARGET_LONG_BITS);
            }
#endif
            ir1_opcode_dump(ir1);
#ifndef CONFIG_LATX_TU
            lsassertm(0, "%s %s %d error : this ins %d not implemented: %s\n",
                __FILE__, __func__, __LINE__, tr_func_idx, ir1->info->mnemonic);
#elif defined(CONFIG_LATX_DEBUG)
            fprintf(stderr, "\033[31m%s %s %d error : this ins %d not implemented: %s\n\033[m",
                __FILE__, __func__, __LINE__, tr_func_idx, ir1->info->mnemonic);
#endif
#if (defined CONFIG_LATX_TU || defined CONFIG_LATX_TS)
            return 0;
#endif
        } else {
            translation_success = translate_functions[tr_func_idx](ir1); /* TODO */
        }
    }

    if (saved._type != IR2_OPND_NONE) {
        la_xvpermi_q(dest, saved, XVPERMI_Q_4_0(1, 2));
        ra_free_temp(saved);
    }

    /*
     * Only a full-width destination overwrites a deferred clear.  YMM reads
     * were materialized before translation; a narrowing instruction may now
     * have created a new clear for an XMM destination aliasing that source.
     */
    if (check_wide && ir1_get_opnd_num(ir1) > 0 &&
        ir1_opnd_is_ymm(ir1_get_opnd(ir1, 0))) {
        int index = ir1_opnd_base_reg_num(ir1_get_opnd(ir1, 0));
        if (lsenv->tr_data->ymmh_mode == YMMH_ENV) {
            sync_split_reg(index, true);
        }
        lsenv->tr_data->ymmh_zero_pending &= ~(UINT16_C(1) << index);
    }

#ifdef CONFIG_LATX_DEBUG

    if (unlikely(latx_trace_mem)) {
        if (ir1_opnd_num(ir1) && ir1_opnd_is_mem(ir1_get_opnd(ir1, 0))) {
            IR2_OPND label_ne = ra_alloc_label();
            IR2_OPND mem_opnd = ra_alloc_trace(TRACE);
            IR2_OPND trace_addr = ra_alloc_itemp();
            li_d(trace_addr, latx_trace_mem);
            la_bne(mem_opnd, trace_addr, label_ne);
            li_d(trace_addr, ir1_addr(ir1));
            la_st_d(trace_addr, env_ir2_opnd,
                    lsenv_offset_last_store_insn(lsenv));
            la_label(label_ne);
            ra_free_temp(trace_addr);
        }
    }

    if (unlikely(latx_break_insn) && ir1_addr(ir1) == latx_break_insn) {
        if (option_debug_lative) {
            if (ir1_opcode(ir1) != dt_X86_INS_RET) {
                la_ld_h(zero_ir2_opnd, zero_ir2_opnd, 0xde);
                latx_break_insn = ir1_addr_next(ir1);
            }
        } else {
            la_st_h(zero_ir2_opnd, zero_ir2_opnd, 0x1);
        }
    }
#endif

#ifdef DEBUG_LATX_PER_INSN_DBAR
    la_dbar(0);
#endif
    /* Group writes within one instruction (e.g. VZEROUPPER), but never
     * carry a pending clear to the next instruction in immediate mode. */
    if (!option_avx_zero_opt && lsenv->tr_data->ymmh_zero_pending) {
        emit_ymmh_zeros();
        lsenv->tr_data->ymmh_zero_pending = 0;
    }
    /* 3. postprocess */
    ra_free_all();
    /* For now the line number of first member of struct translate_functions is 476, remember to
     * change it if the line number is changed.
     */

#ifdef CONFIG_LATX_DEBUG
    if (!translation_success) {
        ir1_opcode_dump(ir1);

#ifdef CONFIG_LATX_TU
        fprintf(stderr, "%s %s %d error : this ins %d not implemented\n",
                    __FILE__, __func__, __LINE__, tr_func_idx);
#else
        lsassertm(0, "%s %s %d error : this ins %d not implemented: %s\n",
                    __FILE__, __func__, __LINE__, tr_func_idx, ir1->info->mnemonic);
#endif

    }
#endif
    return translation_success;
}

static inline void tr_init_for_each_ir1_in_tb(IR1_INST *pir1, int nr, int index)
 {
    lsenv->tr_data->curr_ir1_inst = pir1;
    lsenv->tr_data->curr_ir1_count = index;

    /* TODO: this addr only stored low 32 bits */
#ifdef CONFIG_LATX_INSTS_PATTERN
    if (pir1->instptn.opc == INSTPTN_OPC_NOP_DIV) {}
    else
#endif
    {
        IR2_OPND ir2_opnd_addr;
        ir2_opnd_build(&ir2_opnd_addr, IR2_OPND_IMM, ir1_addr(pir1));
        la_x86_inst(ir2_opnd_addr);
    }
}

bool need_trace;

#ifdef CONFIG_LATX_MONITOR_SHARED_MEM
static unsigned long tb_checksum(const uint8_t * start, size_t len)
{
    unsigned long checksum = 0;
    for (int i = 0; i < len; i ++) {
        checksum += start[i];
    }
    return checksum;
}

static void tr_check_x86ins_change(struct TranslationBlock *tb)
{
    size_t checksum_len = ir1_addr_next(tb_ir1_inst_last(tb)) - tb->pc;
    IR2_OPND checksum_tmp_d = ra_alloc_itemp();
    IR2_OPND checksum_tmp_sum = ra_alloc_itemp();
    IR2_OPND checksum_start = ra_alloc_itemp();
    IR2_OPND tb_opnd = ra_alloc_itemp();
    IR2_OPND checksum_tmp_len = ra_alloc_itemp();
    IR2_OPND sum_loop = ra_alloc_label();

    aot_load_host_addr(tb_opnd, (ADDR)tb, LOAD_TB_ADDR, 0);
    /* tb_checksum*/
    la_ld_d(checksum_start, tb_opnd, offsetof(struct TranslationBlock, pc));
    li_d(checksum_tmp_sum , 0);
    li_d(checksum_tmp_len, checksum_len - 1);
    la_label(sum_loop);
    la_ld_bu(checksum_tmp_d, checksum_start, 0);
    la_add(checksum_tmp_sum, checksum_tmp_sum, checksum_tmp_d);
    la_addi_d(checksum_tmp_len, checksum_tmp_len, -1);
    la_addi_d(checksum_start, checksum_start, 1);
    la_bge(checksum_tmp_len, zero_ir2_opnd,sum_loop);
    ra_free_temp(checksum_tmp_len);

    ra_free_temp(checksum_start);
    ra_free_temp(checksum_tmp_d);
    IR2_OPND checksum = ra_alloc_itemp();
    IR2_OPND check_suc = ra_alloc_label();
    li_d(checksum, tb_checksum((const uint8_t *)(uintptr_t)tb->pc, checksum_len));
    la_beq(checksum ,checksum_tmp_sum, check_suc);
    ra_free_temp(checksum_tmp_sum);
    ra_free_temp(checksum);
    //env->checksum_fail_tb = tb;
    la_st_d(tb_opnd, env_ir2_opnd,
          offsetof(CPUX86State, checksum_fail_tb));
    IR2_OPND base = ra_alloc_data();
    IR2_OPND target = ra_alloc_data();
    IR2_OPND eip_opnd = ra_alloc_dbt_arg2();
    /* set eip = tb->pc*/
    la_ld_d(eip_opnd, tb_opnd, offsetof(struct TranslationBlock, pc));
    /* here we store EIP to env
     * since context_switch_native_to_bt will not */
    la_store_addrx(eip_opnd, env_ir2_opnd, lsenv_offset_of_eip(lsenv));
    IR2_OPND tb_ptr_opnd = a0_ir2_opnd;
    li_d(tb_ptr_opnd , 0);
    /* set base_address data */
    la_data_li(base, (ADDR)tb->tc.ptr);
    la_data_li(target, context_switch_native_to_bt);
    aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE, 0);
    la_label(check_suc);
    ra_free_temp(tb_opnd);
}
#endif

typedef enum SoftFPURegionClass {
    SOFTFPU_REGION_NONE,
    SOFTFPU_REGION_REQUIRED,
    SOFTFPU_REGION_TRANSPARENT,
} SoftFPURegionClass;

static uint32_t softfpu_fast_mask(IR1_OPCODE opcode)
{
    switch (opcode) {
    case dt_X86_INS_FADDP:
        return LATX_SOFTFPU_FAST_FADDP;
    case dt_X86_INS_FADD:
        return LATX_SOFTFPU_FAST_FADD;
    case dt_X86_INS_FDIV:
        return LATX_SOFTFPU_FAST_FDIV;
    case dt_X86_INS_FDIVP:
        return LATX_SOFTFPU_FAST_FDIVP;
    case dt_X86_INS_FDIVR:
        return LATX_SOFTFPU_FAST_FDIVR;
    case dt_X86_INS_FDIVRP:
        return LATX_SOFTFPU_FAST_FDIVRP;
    case dt_X86_INS_FIADD:
        return LATX_SOFTFPU_FAST_FIADD;
    case dt_X86_INS_FIDIV:
        return LATX_SOFTFPU_FAST_FIDIV;
    case dt_X86_INS_FIDIVR:
        return LATX_SOFTFPU_FAST_FIDIVR;
    case dt_X86_INS_FIMUL:
        return LATX_SOFTFPU_FAST_FIMUL;
    case dt_X86_INS_FISUB:
        return LATX_SOFTFPU_FAST_FISUB;
    case dt_X86_INS_FISUBR:
        return LATX_SOFTFPU_FAST_FISUBR;
    case dt_X86_INS_FMUL:
        return LATX_SOFTFPU_FAST_FMUL;
    case dt_X86_INS_FMULP:
        return LATX_SOFTFPU_FAST_FMULP;
    case dt_X86_INS_FRNDINT:
        return LATX_SOFTFPU_FAST_FRNDINT;
    case dt_X86_INS_FSCALE:
        return LATX_SOFTFPU_FAST_FSCALE;
    case dt_X86_INS_FSQRT:
        return LATX_SOFTFPU_FAST_FSQRT;
    case dt_X86_INS_FSUB:
        return LATX_SOFTFPU_FAST_FSUB;
    case dt_X86_INS_FSUBP:
        return LATX_SOFTFPU_FAST_FSUBP;
    case dt_X86_INS_FSUBR:
        return LATX_SOFTFPU_FAST_FSUBR;
    case dt_X86_INS_FSUBRP:
        return LATX_SOFTFPU_FAST_FSUBRP;
    case dt_X86_INS_FIST:
        return LATX_SOFTFPU_FAST_FIST;
    case dt_X86_INS_FISTP:
        return LATX_SOFTFPU_FAST_FISTP;
    case dt_X86_INS_FST:
    case dt_X86_INS_FSTP:
        return LATX_SOFTFPU_FAST_FST;
    default:
        return 0;
    }
}

/*
 * REQUIRED instructions need a shared helper wrapper. TRANSPARENT
 * instructions need no wrapper on their common path, but may remain inside
 * a region that joins required instructions on both sides.
 */
static SoftFPURegionClass softfpu_region_class(IR1_OPCODE opcode)
{
    uint32_t fast_mask = softfpu_fast_mask(opcode);

    if (fast_mask && (option_softfpu_fast & fast_mask)) {
        return SOFTFPU_REGION_TRANSPARENT;
    }

    switch (opcode) {
    case dt_X86_INS_F2XM1:
    case dt_X86_INS_WAIT:
    case dt_X86_INS_FADD:
    case dt_X86_INS_FADDP:
    case dt_X86_INS_FBLD:
    case dt_X86_INS_FBSTP:
    case dt_X86_INS_FCOM:
    case dt_X86_INS_FCOMI:
    case dt_X86_INS_FCOMIP:
    case dt_X86_INS_FCOMP:
    case dt_X86_INS_FCOMPP:
    case dt_X86_INS_FCOS:
    case dt_X86_INS_FDIV:
    case dt_X86_INS_FDIVP:
    case dt_X86_INS_FDIVR:
    case dt_X86_INS_FDIVRP:
    case dt_X86_INS_FIADD:
    case dt_X86_INS_FICOM:
    case dt_X86_INS_FICOMP:
    case dt_X86_INS_FIDIV:
    case dt_X86_INS_FIDIVR:
    case dt_X86_INS_FIMUL:
    case dt_X86_INS_FISTTP:
    case dt_X86_INS_FISUB:
    case dt_X86_INS_FISUBR:
    case dt_X86_INS_FMUL:
    case dt_X86_INS_FMULP:
    case dt_X86_INS_FNOP:
    case dt_X86_INS_FPATAN:
    case dt_X86_INS_FPREM1:
    case dt_X86_INS_FPREM:
    case dt_X86_INS_FPTAN:
    case dt_X86_INS_FRNDINT:
    case dt_X86_INS_FSCALE:
    case dt_X86_INS_FSETPM:
    case dt_X86_INS_FSIN:
    case dt_X86_INS_FSINCOS:
    case dt_X86_INS_FSQRT:
    case dt_X86_INS_FSUB:
    case dt_X86_INS_FSUBP:
    case dt_X86_INS_FSUBR:
    case dt_X86_INS_FSUBRP:
    case dt_X86_INS_FTST:
    case dt_X86_INS_FUCOM:
    case dt_X86_INS_FUCOMI:
    case dt_X86_INS_FUCOMIP:
    case dt_X86_INS_FUCOMP:
    case dt_X86_INS_FUCOMPP:
    case dt_X86_INS_FXRSTOR:
    case dt_X86_INS_FXSAVE:
    case dt_X86_INS_FXTRACT:
    case dt_X86_INS_FYL2X:
    case dt_X86_INS_FYL2XP1:
    case dt_X86_INS_FIST:
    case dt_X86_INS_FISTP:
    case dt_X86_INS_FST:
    case dt_X86_INS_FSTP:
    case dt_X86_INS_FXRSTOR64:
    case dt_X86_INS_FXSAVE64:
#ifdef CONFIG_LATX_AVX_OPT
    case dt_X86_INS_XGETBV:
    case dt_X86_INS_XSETBV:
    case dt_X86_INS_XSAVE:
    case dt_X86_INS_XSAVE64:
    case dt_X86_INS_XSAVEOPT:
    case dt_X86_INS_XSAVEOPT64:
    case dt_X86_INS_XRSTOR:
    case dt_X86_INS_XRSTOR64:
#endif
        return SOFTFPU_REGION_REQUIRED;
    case dt_X86_INS_FILD:
        return SOFTFPU_REGION_TRANSPARENT;
    default:
        return SOFTFPU_REGION_NONE;
    }
}

/*
 * These helpers update the x86 condition flags through env->eflags.  Keep
 * them in a one-instruction region so the prologue reads the incoming flags
 * and the matching epilogue writes the helper result back to LBT flags.
 */
static bool is_softfpu_eflags_insn(IR1_OPCODE opcode)
{
    switch (opcode) {
    case dt_X86_INS_FCOMI:
    case dt_X86_INS_FCOMIP:
    case dt_X86_INS_FUCOMI:
    case dt_X86_INS_FUCOMIP:
        return true;
    default:
        return false;
    }
}

static int softfpu_region_last_required(IR1_INST *first, int count)
{
    int last_required = 0;

    lsassert(softfpu_region_class(ir1_opcode(first)) ==
             SOFTFPU_REGION_REQUIRED);
    if (is_softfpu_eflags_insn(ir1_opcode(first))) {
        return 0;
    }

    for (int i = 1; i < count; i++) {
        IR1_OPCODE opcode = ir1_opcode(first + i);
        SoftFPURegionClass class = softfpu_region_class(opcode);

        if (class == SOFTFPU_REGION_NONE ||
            is_softfpu_eflags_insn(opcode)) {
            break;
        }
        if (class == SOFTFPU_REGION_REQUIRED) {
            last_required = i;
        }
    }

    return last_required;
}

int tr_ir2_generate(struct TranslationBlock *tb)
{
    int i;

    int ir1_nr = tb->icount;

    PER_TB_COUNT((void *)&((tb->profile).exec_times), 1);

#ifdef CONFIG_LATX_DEBUG
    ir2_dump_init();

    if (option_dump) {
        qemu_log("[LATX] translation : generate IR2 from IR1.\n");
        qemu_log("IR1 num = %d\n", ir1_nr);
    }
#endif

    IR1_INST *pir1 = tb_ir1_inst(tb, 0);

    IR2_OPND cold, body;
    bool cold_guard = false;
    /* The entry guard covers every instruction up to and including the
     * first fixed owner. Only the remaining instructions need rechecking. */
    int ymmh_checked = latx_split_ymmh() ? 0 : ir1_nr;
    if (latx_split_ymmh() && !lsenv->tr_data->first_ir2) {
        int entry_mode = YMMH_UNKNOWN;
        for (int j = 0; j < ir1_nr; ++j) {
            int mode = vector_mode(pir1 + j, tb);
            ymmh_checked = j + 1;
            if (mode == YMMH_EITHER) {
                entry_mode = YMMH_ENV;
            } else if (mode != YMMH_UNKNOWN) {
                entry_mode = mode;
                break;
            }
        }
        if (entry_mode != YMMH_UNKNOWN) {
            /* TU sets use_tu_jmp only when translating the branch. Both
             * successors must be present for it to relocate the exit stub. */
            IR1_INST *last = pir1 + ir1_nr - 1;
            bool movable = false;
#ifdef CONFIG_LATX_TU
            movable = in_pre_translate && tb->s_data->next_tb[TU_TB_INDEX_NEXT] &&
                      tb->s_data->next_tb[TU_TB_INDEX_TARGET];
#endif
            if (entry_mode == YMMH_ENV &&
                ((ir1_is_branch(last) && !movable) ||
                 (in_pre_translate && ir1_is_return(last)))) {
                cold_guard = true;
                cold = ra_alloc_label();
                body = ra_alloc_label();
                la_ld_bu(t0_ir2_opnd, env_ir2_opnd,
                         offsetof(CPUX86State, ymmh_in_env));
                la_beqz(t0_ir2_opnd, cold);
                la_label(body);
                lsenv->tr_data->ymmh_mode = entry_mode;
            } else {
                switch_ymmh(entry_mode == YMMH_ENV);
            }
            tb->ymmh_guard = entry_mode;
        }
    }

    bool reduce_proepo = false;
    int softfpu_region_end = -1;

    lsenv->tr_data->softfpu_region_active = false;

#ifdef CONFIG_LATX_MONITOR_SHARED_MEM
    if (option_monitor_shared_mem && tb->checksum) {
        tr_check_x86ins_change(tb);
    }
#endif
#ifdef CONFIG_LATX_IMM_REG
    /**
     * 1.precache ir1 list before translate ir2
     * 2.temporary adjust imm_cache capacity to ir1_nr
     * 3.reset capacity to default 4 after precache
     */

    IMM_CACHE *imm_cache = lsenv->tr_data->imm_cache;
    if (option_imm_reg) {
        imm_log("======================================\n");
        imm_log("||[imm_cache init] TB:[0x" TARGET_FMT_lx "]||\n", tb->pc);
        imm_log("======================================\n");

        imm_cache->curr_pc = tb->pc;
        if (!option_imm_precache) {
            imm_cache_init(imm_cache, CACHE_DEFAULT_CAPACITY);
        } else {
            imm_cache_init(imm_cache, ir1_nr);
            IR1_INST *t_pir1 = tb_ir1_inst(tb, 0);
            // IR1_OPND opnd[2];
            // int mem_count = imm_cache_extract_ir1_mem_opnd(t_pir1, opnd);
            for (int i = 0; i < ir1_nr; i++) {
                imm_cache->curr_ir1_index = i;
                imm_cache_print_ir1(t_pir1);
                IR1_OPND *opnd = NULL;
                for (int j = 0; j < t_pir1->info->x86.op_count; j++) {
                    opnd = ir1_get_opnd(t_pir1, j);
                    longx offset;
                    if (ir1_opnd_type(opnd) == dt_X86_OP_MEM) {
                        offset = (longx)(opnd->mem.disp);
                    } else {
                        continue;
                    }
#ifdef TARGET_X86_64
                    if (ir1_opnd_base_reg(opnd) == dt_X86_REG_RIP) {
                        offset += ir1_addr_next(t_pir1);
                        imm_cache_precache_put(imm_cache, -100, -1,
                                           -1, offset);
                        continue;
                    }
#endif
                    /* convert_mem_helper will put si12 offset into host_off */
                    if (!si12_overflow(offset)) {
                        continue;
                    }
                    // record base and index
                    bool has_index = ir1_opnd_has_index(opnd);
                    bool has_base = ir1_opnd_has_base(opnd);
                    int base_op = -1;
                    int index_op = -1;
                    int scale = -1;
                    if (has_base) {
                        base_op = ir1_opnd_base_reg_num(opnd);
                    }
                    if (has_index) {
                        index_op = ir1_opnd_index_reg_num(opnd);
                        scale = ir1_opnd_scale(opnd);
                        if (scale != 1 && scale != 2 && scale != 4 &&
                            scale != 8) {
                            scale = -1;
                        }
                    }

                    if (base_op != -1 || index_op != -1) {
                        // qemu_log_mask(LAT_IMM_REG,"[imm_cache-]")
                        imm_cache_precache_put(imm_cache, base_op,
                                           index_op, scale, offset);
                    }
                }
                t_pir1++;
            }
            imm_cache_finish_precache(imm_cache);
        }
    }
#endif
    for (i = 0; i < ir1_nr; ++i) {
        /*
         * handle segv scenario, store host pc to gen_insn_data and encode to a BYTE
         * at the end of TB translate cache.
         */
        tcg_ctx->gen_insn_data[i][0] = pir1->info->address;
        /* Preserve logical upper zeros if this instruction faults before
         * the deferred clears at the normal TB exit have executed.  The
         * low 16 bits remain the condition-code operation. */
        tcg_ctx->gen_insn_data[i][1] =
            (target_ulong)lsenv->tr_data->ymmh_zero_pending << 16;

#ifdef CONFIG_LATX_IMM_REG
        imm_cache->curr_ir1_index = i;
        imm_cache->curr_ir2_index = lsenv->tr_data->ir2_inst_num_current;
#endif
        tr_init_for_each_ir1_in_tb(pir1, ir1_nr, i);
#if defined(CONFIG_LATX_DEBUG) && defined(TARGET_X86_64) && \
    defined(CONFIG_LATX_RUNTIME_TRACE_RANGE)
        if (pir1->info->address == option_begin_trace_addr) {
            need_trace = true;
        } else if (pir1->info->address == option_end_trace_addr) {
            need_trace = false;
        }
        if (need_trace) {
            gen_ins_context_in_helper(pir1);
        }
#endif

        if (option_softfpu == 2 && !reduce_proepo &&
            softfpu_region_class(ir1_opcode(pir1)) ==
                SOFTFPU_REGION_REQUIRED) {
            reduce_proepo = true;
            softfpu_region_end = i +
                softfpu_region_last_required(pir1, ir1_nr - i);
            lsenv->tr_data->softfpu_region_active = true;
            gen_softfpu_helper_prologue(pir1);
        }

        bool translation_success = ir1_translate(pir1, i >= ymmh_checked);
        if (!translation_success) {
#ifdef CONFIG_LATX_TU
            tb->s_data->tu_tb_mode = BAD_TB;
#else
            lsassertm(0, "ir1_translate fail");
#endif
        }

        if (option_softfpu == 2 && reduce_proepo &&
            i == softfpu_region_end) {
            reduce_proepo = false;
            lsenv->tr_data->softfpu_region_active = false;
            gen_softfpu_helper_epilogue(pir1);
        }

#ifdef CONFIG_LATX_IMM_REG
        if (option_imm_reg) {
            imm_cache_update_ir1_usage(imm_cache, pir1, i);
            // log translated ir2 if ir1 is opted by imm_reg
            imm_cache_print_tr_ir2_if_opted();
        }
#endif

        pir1++;
    }
    /*
     * AOT can split overlapping TBs after an ordinary instruction. Such a
     * TB falls through without translating a branch or generating an exit,
     * but the next TB starts with an empty pending mask. Materialize the
     * remaining upper zeros before leaving this TB's instruction body.
     */
    emit_ymmh_zeros();
    lsenv->tr_data->ymmh_zero_pending = 0;
    if (cold_guard) {
        tb->ymmh_guard |= YMMH_COLD_ENTRY;
        IR2_OPND end = ra_alloc_label();
        la_b(end);
        la_label(cold);
        la_ld_d(t0_ir2_opnd, env_ir2_opnd, offsetof(CPUX86State, ymmh_switch));
        la_jirl(t1_ir2_opnd, t0_ir2_opnd, YMMH_SAVE_ENTRY);
        la_b(body);
        la_label(end);
    }
#ifdef CONFIG_LATX_DEBUG
    if (option_dump_ir1) {
        pir1 = tb_ir1_inst(tb, 0);
        for (i = 0; i < ir1_nr; ++i) {
            qemu_log("%llx IR1[%d] ", (unsigned long long)pthread_self(), i);
            ir1_dump(pir1);
            pir1++;
        }
    }

    if (option_dump_ir2) {
        TRANSLATION_DATA *t = lsenv->tr_data;
        qemu_log("IR2 num = %d\n", t->ir2_inst_num_current);
        for (i = 0; i < t->ir2_inst_num_current; ++i) {
            IR2_INST *pir2 = &t->ir2_inst_array[i];
            ir2_dump(pir2, true);
        }
    }
#endif
        return 1;
}

static inline const void *qm_tb_get_code_cache(void *tb)
{
    struct TranslationBlock *ptb = (struct TranslationBlock *)tb;
    return ptb->tc.ptr;
}
#ifdef CONFIG_LATX
static inline unsigned long fls(unsigned long word)
{
    int num;
    __asm__ volatile (
        "clz.d   %0, %1\n"
        : "=r" (num)
        : "r" (word));

    return 63 - num;
}
#endif
#if defined(CONFIG_LATX_KZT)
#include "wrappertbbridge.h"
void do_translate_tbbridge(ADDR func_pc, ADDR wrapper, TranslationBlock *tb);
static int kzt_tr_bridge(struct TranslationBlock *tb)
{
    struct kzt_tbbridge* bridge = kzt_tbbridge_lookup(tb->pc);
    if (!bridge) {
        return 0;
    }
    do_translate_tbbridge(bridge->func, (ADDR)bridge->wrapper, tb);
    return 1;
}
#endif
int tr_translate_tb(struct TranslationBlock *tb)
{
    if (CODEIS64) {
        tb->bool_flags |= IS_CODE64;
    }
    TRANSLATION_DATA *lat_ctx = lsenv->tr_data;
    if (option_dump)
        qemu_log("[LATX] start translation.\n");

    bool show_tb = false;
    if (debug_tb_pc) {
        uint64_t mask = fls(debug_tb_pc);
        mask = (1UL << (mask + 1)) - 1;
        if ((tb->pc & mask) == debug_tb_pc) {
            show_tb = true;
            option_dump_ir1 = 1;
            option_dump_ir2 = 1;
            option_dump_host = 1;
            option_dump = 1;
        }
    }

#ifdef CONFIG_LATX_PROFILER
    TCGProfile *prof = &tcg_ctx->prof;
    int64_t ti = profile_getclock();
#endif

    /* some initialization */
    tr_init(tb);
#ifdef CONFIG_LATX_PROFILER
    qatomic_set(&prof->trans_init_time,
                prof->trans_init_time + profile_getclock() - ti);
    ti = profile_getclock();
#endif
    if (option_dump)
        qemu_log("tr_init OK. ready to translation.\n");

    /* generate ir2 from ir1 */
#if defined(CONFIG_LATX_KZT)
    int translation_done = 0;
    if (unlikely(latx_kzt_runtime_enabled() &&
                 kzt_tbbridge_contains(tb->pc))) {
        translation_done = kzt_tr_bridge(tb);
    } else {
        translation_done = tr_ir2_generate(tb);
    }
#else
    int translation_done = tr_ir2_generate(tb);
#endif
#ifdef CONFIG_LATX_PROFILER
    qatomic_set(&prof->tr_trans_time,
                prof->tr_trans_time + profile_getclock() - ti);
    ti = profile_getclock();
#endif

    int code_nr = 0, __attribute__((unused)) asm_code_nr = 0;

    if (translation_done) {
        /* optimize ir2 */
        /*
         * FIXME: LA segv if below code enabled.
         */
        if (translation_done != 2){
            tr_ir2_optimize(tb);
        }

        /* label dispose */
        code_nr = label_dispose(tb, lat_ctx);
        /* check if buffer is overflow */
        if (tb->tc.ptr + (code_nr << 2) >
            tcg_ctx->code_gen_buffer + tcg_ctx->code_gen_buffer_size) {
            lat_ctx->curr_tb = NULL;
            return -1;
        }
        /* set x86 insts boundary offset */
        boundary_set(lat_ctx);

#ifdef CONFIG_LATX_PROFILER
        if (option_dump_profile) {
            bool profile_start = false;
            TRANSLATION_DATA *t = lsenv->tr_data;
            qemu_log("[Profile] ==== Start ====\n");
            qemu_log("IR2 num = %lu\n", tb->profile.nr_code);

            IR2_INST *cur;
            ir2_dump_init();
            int ir2_num = 0;
            for (cur = t->first_ir2; cur != NULL; cur = ir2_next(cur), ir2_num++) {
                if (ir2_opcode(cur) == LISA_PROFILE) {
                    lsassert(profile_start !=
                             (ir2_opnd_val(&cur->_opnd[0]) == PROFILE_BEGIN));
                    profile_start = !profile_start;
                }
                bool need_print = (!profile_start) &&
                                  (ir2_opcode(cur) != LISA_LABEL) &&
                                  (ir2_opcode(cur) != LISA_PROFILE);
                if (need_print)
                    qemu_log("[%d] ", ir2_num);
                ir2_dump(cur, need_print);
            }
            qemu_log("[Profile] ==== End ====\n");
        }
#endif
        /* assemble ir2 to native code */
        asm_code_nr =
            tr_ir2_assemble(qm_tb_get_code_cache(tb), lat_ctx->first_ir2);
        lsassert(code_nr == asm_code_nr);
    }
#ifdef CONFIG_LATX_PROFILER
    qatomic_set(&prof->tr_asm_time,
                prof->tr_asm_time + profile_getclock() - ti);
    ti = profile_getclock();
#endif

    int code_size = code_nr * 4;
    counter_mips_tr += code_nr;

    /* finalize */
    tr_fini(false);
#ifdef CONFIG_LATX_PROFILER
    qatomic_set(&prof->trans_fini_time,
                prof->trans_fini_time + profile_getclock() - ti);
#endif

    if (option_dump)
        qemu_log("tr_fini OK. translation done.\n");

    if (show_tb) {
        option_dump_ir1 = 0;
        option_dump_ir2 = 0;
        option_dump_host = 0;
        option_dump = 0;
    }

    return code_size;
}

/* code_buf: start code address
 * ra_alloc_dbt_arg1: current tb (last tb)
 * ra_alloc_dbt_arg2: next x86 ip
 */

static void generate_indirect_goto(void *code_buf)
{
    /*
     * WARNING!!!
     * 如果修改该函数，需要注意 unlink_indirect_jmp 中写 nop 的位置！！！
     */
    IR2_OPND next_x86_addr = ra_alloc_dbt_arg2();
    IR2_OPND target = ra_alloc_data();
    IR2_OPND base = ra_alloc_data();
    la_data_li(base, (ADDR)code_buf);
    IR2_OPND label_miss = ra_alloc_label();

    /* indirect jmp */
    IR2_OPND jmp_entry = ra_alloc_itemp();
    IR2_OPND jmp_cache_addr = ra_alloc_static0();

    IR2_OPND next_tb = V0_RENAME_OPND;
    /*
     * lookup HASH_JMP_CACHE
     * Step 1: calculate HASH = (x86_addr >> 12) ^ (x86_addr & 0xfff)
     * Step 2: load &HASH_JMP_CACHE[0]
     * Step 3: load tb = HASH_JMP_CACHE[HASH]
     * Step 4: if (tb == 0) {goto labal_miss}
     * Step 5: if (tb.pc == x86_addr) {goto fpu_rotate}
     *         else {goto labal_miss}
     */
    la_srli_d(next_tb, next_x86_addr, TB_JMP_CACHE_BITS);
    la_xor(next_tb, next_x86_addr, next_tb);
    la_bstrpick_d(next_tb, next_tb, TB_JMP_CACHE_BITS - 1, 0);

#ifdef CONFIG_LATX_FAST_JMPCACHE
#ifdef CONFIG_LATX_GLUE_MASK
    #define PCADDI_JMP_INST_OFF 9
    IR2_OPND epi_addr = ra_alloc_itemp();
    la_pcaddi(epi_addr, PCADDI_JMP_INST_OFF);
    la_alsl_d(next_tb, next_tb, jmp_cache_addr, 3);
    la_ld_d(jmp_entry, next_tb, 0);
    la_ld_d(next_tb, next_tb, 8);
    la_xor(jmp_entry, jmp_entry, next_x86_addr);
    la_masknez(next_tb, next_tb, jmp_entry);
    la_maskeqz(epi_addr, epi_addr, jmp_entry);
    la_or(next_tb, next_tb, epi_addr);
#else
    la_alsl_d(next_tb, next_tb, jmp_cache_addr, 3);
    la_ld_d(jmp_entry, next_tb, 0);
    la_bne(jmp_entry, next_x86_addr, label_miss);
    la_ld_d(next_tb, next_tb, 8);
#endif
    la_jirl(zero_ir2_opnd, next_tb, 0);
#else
    la_slli_d(next_tb, next_tb, 3);
    la_ldx_d(next_tb, next_tb, jmp_cache_addr);
    la_beq(next_tb, zero_ir2_opnd, label_miss);

    la_ld_d(jmp_entry, next_tb, offsetof(TranslationBlock, pc));
    la_bne(jmp_entry, next_x86_addr, label_miss);

    /*
     * if jmp_lock set, goto miss, else see if CF_INVALID is set.
     * This method is faster than spin-lock/unlock because the
     * locked case is rare.
     */
    la_ld_d(jmp_entry, next_tb, offsetof(TranslationBlock, cflags));
    /* CF_INVALID */
    la_bstrpick_w(jmp_entry, jmp_entry, 18, 18);
    la_bne(jmp_entry, zero_ir2_opnd, label_miss);
    la_ld_d(jmp_entry, next_tb,
            offsetof(TranslationBlock, tc) +
            offsetof(struct tb_tc, ptr));

/* hit: */
    la_jirl(zero_ir2_opnd, jmp_entry, 0);

    ra_free_temp(jmp_entry);
/* miss: */
    /*
     * jump to epilogue with 0 return
     * two args are pass-through:
     * ra_alloc_dbt_arg1: current tb (last tb)
     * ra_alloc_dbt_arg2: next x86 ip
     */

#endif
    la_label(label_miss);
#if defined(CONFIG_LATX_KZT)
    {
        IR2_OPND label_skip = ra_alloc_label();
        IR2_OPND reserved = ra_alloc_itemp();
        li_d(reserved, (ADDR)reserved_va);
        la_bltu(next_x86_addr, reserved, label_skip);
        ra_free_temp(reserved);
        tr_save_x64_8_registers_to_env(0xff, 0);
        IR2_OPND helper_addr = ra_alloc_itemp();
        aot_load_host_addr(helper_addr, (ADDR)kzt_get_alternate_pc,
                           LOAD_HELPER_KZT_GET_ALTERNATE, 0);
        la_mov64(a0_ir2_opnd, next_x86_addr);
        la_jirl(ra_ir2_opnd, helper_addr, 0);
        ra_free_temp(helper_addr);
        la_mov64(next_x86_addr, a0_ir2_opnd);
        tr_load_x64_8_registers_from_env(0xff, 0);
        la_label(label_skip);
    }
#endif
    la_data_li(target, context_switch_native_to_bt_ret_0);
    aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE_RET_0, 0);

    return;
}

static inline
void set_jmp_reset_offset(TranslationBlock *tb, void *func, IR1_INST *stub, int succ_id)
{
    IR2_OPND goto_label_opnd = ra_alloc_label();
#ifdef CONFIG_LATX_XCOMISX_OPT
    IR2_OPND base = ra_alloc_data();
    la_data_li(base, (ADDR)tb->tc.ptr);

    /* Add stub for exit recover */
    if (func) {
        IR2_OPND stub_label = ra_alloc_label();
        la_label(stub_label);
        tb->jmp_stub_reset_offset[succ_id] = ir2_opnd_label_id(&stub_label);
        /* exit tb_link */
        la_nop();
 #ifdef CONFIG_LATX_LARGE_CC
        la_nop();
 #endif
        /* generate stub */
        ((bool (*)(IR1_INST *))func)(stub);
        la_code_accl(base, 2, 0x03400000);
    }
#endif
    la_label(goto_label_opnd);
    tb->jmp_reset_offset[succ_id] = ir2_opnd_label_id(&goto_label_opnd);
}

static inline void set_tb_canlink(IR1_INST *branch, int succ_id, ADDR succ_x86_addr)
{
    IR1_OPCODE opcode = ir1_opcode(branch);
    TRANSLATION_DATA *t_data = lsenv->tr_data;
    TranslationBlock *tb = lsenv->tr_data->curr_tb;

    bool self_jmp = ((opcode == dt_X86_INS_JMP) &&
                     (succ_x86_addr == ir1_addr(branch)) &&
                     (t_data->curr_ir1_count + 1 != MAX_IR1_NUM_PER_TB));

    if (qemu_loglevel_mask(CPU_LOG_TB_NOCHAIN) || self_jmp) {
        tb->canlink[succ_id] = 0;
    }
}

static void tr_generate_single_step_exit(IR2_OPND next_pc)
{
    IR2_OPND helper_addr = ra_alloc_itemp();

    emit_ymmh_zeros();
    la_store_addrx(next_pc, env_ir2_opnd, lsenv_offset_of_eip(lsenv));
    tr_save_registers_to_env(0xff, 0xff, option_save_xmm,
                             options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(0xff, option_save_xmm);
#endif
    aot_load_host_addr(helper_addr, (ADDR)helper_raise_trapop,
                       LOAD_HELPER_RAISE_TRAPOP, 0);
    la_jirl(zero_ir2_opnd, helper_addr, 0);
    ra_free_temp(helper_addr);
}

void tr_generate_exit_tb_to_next(IR1_INST *ir1)
{
    TranslationBlock *tb = lsenv->tr_data->curr_tb;
    IR2_OPND next_pc = ra_alloc_dbt_arg2();
    target_ulong call_offset __attribute__((unused)) =
            aot_get_call_offset(ir1_addr_next(ir1));

    emit_ymmh_zeros();
    aot_load_guest_addr(next_pc, ir1_addr_next(ir1), LOAD_CALL_TARGET,
                        call_offset);

    if (tb->flags & HF_TF_MASK) {
        tr_generate_single_step_exit(next_pc);
        return;
    }

    IR2_OPND base = ra_alloc_data();
    IR2_OPND target = ra_alloc_data();

    la_data_li(base, (ADDR)tb->tc.ptr);
    la_data_li(target, context_switch_native_to_bt_ret_0);
    aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE_RET_0, 0);
}

#ifdef CONFIG_LATX_XCOMISX_OPT
inline
void tr_generate_exit_tb(IR1_INST *branch, int succ_id)
{
    tr_generate_exit_stub_tb(branch, succ_id, NULL, NULL);
}

void tr_generate_exit_stub_tb(IR1_INST *branch, int succ_id, void *func, IR1_INST *stub)
#else
void tr_generate_exit_tb(IR1_INST *branch, int succ_id)
#endif
{
    emit_ymmh_zeros();
    TRANSLATION_DATA *t_data = lsenv->tr_data;
    (void)t_data;
    TranslationBlock *tb = lsenv->tr_data->curr_tb;
    IR1_OPCODE opcode = ir1_opcode(branch);
    ADDR tb_addr = (ADDR)tb;
    (void)tb_addr;
    ADDR succ_x86_addr = 0;
    /* The epilogue function needs to return the address of the tb */
    IR2_OPND succ_x86_addr_opnd = ra_alloc_dbt_arg2();
    (void)succ_x86_addr_opnd ;
    IR2_OPND label_first_jmp_align = ra_alloc_label();

    IR2_OPND base = ra_alloc_data();
    IR2_OPND target = ra_alloc_data();
    /* set base_address data */
    la_data_li(base, (ADDR)tb->tc.ptr);

    switch (opcode) {
    case dt_X86_INS_CALL:
    case dt_X86_INS_LCALL:
    case dt_X86_INS_JMP:
    case dt_X86_INS_LJMP:
        /*
         * jmp_reset_offset[0] or [1] should be set when the instruction is
         * call or jmp. Because direct jmp or call only have one jmp target
         * address, jmp_reset_offset[n] may do not reset for right address.
         *
         * succ_x86_addr is set 1 for judging whether the instruction is
         * direct jmp or condition jmp.
         */
        if (ir1_is_indirect_jmp(branch)) {
            goto indirect_jmp;
        } else {
            succ_x86_addr = ir1_target_addr(branch);
            goto direct_jmp;
        }
        break;
    case dt_X86_INS_JE:
    case dt_X86_INS_JNE:
    case dt_X86_INS_JS:
    case dt_X86_INS_JNS:
    case dt_X86_INS_JB:
    case dt_X86_INS_JAE:
    case dt_X86_INS_JO:
    case dt_X86_INS_JNO:
    case dt_X86_INS_JBE:
    case dt_X86_INS_JA:
    case dt_X86_INS_JP:
    case dt_X86_INS_JNP:
    case dt_X86_INS_JL:
    case dt_X86_INS_JGE:
    case dt_X86_INS_JLE:
    case dt_X86_INS_JG:
    case dt_X86_INS_JCXZ:
    case dt_X86_INS_JECXZ:
    case dt_X86_INS_JRCXZ:
    case dt_X86_INS_LOOP:
    case dt_X86_INS_LOOPE:
    case dt_X86_INS_LOOPNE:
        if (succ_id) {
            succ_x86_addr = ir1_target_addr(branch);
        } else {
            succ_x86_addr = ir1_addr_next(branch);
            la_label(label_first_jmp_align);
            tb->first_jmp_align = ir2_opnd_label_id(&label_first_jmp_align);
        }
direct_jmp:
        if (option_anonym && (tb->flags & HF_TF_MASK)) {
            target_ulong call_offset __attribute__((unused)) =
                    aot_get_call_offset(succ_x86_addr);

            aot_load_guest_addr(succ_x86_addr_opnd, succ_x86_addr,
                                LOAD_CALL_TARGET, call_offset);
            tr_generate_single_step_exit(succ_x86_addr_opnd);
            break;
        }

        /*
         * If option_lsfpu is open, condition jmp will jmp to next tb diretly.
         * Therefore LATX do not always need to update last_tb, after tb link.
         *
         * When tb is not link, LATX should save next_x86_addr, succ_id and
         * tb_ptr. next_x86_addr will be used to find next TB, succ_id will
         * be used to TB_link and tb_ptr will be used by jmp_glue.
         * After saving those information, LATX switch to translate next_tb.
         *
         * Also, if we need to patch the offset, the patch place need to be
         * aligned. This nop is used to do that.
         */
        la_code_accl(base, 2, 0x03400000);

        if (!use_tu_jmp(tb)) {
#ifdef CONFIG_LATX_XCOMISX_OPT
            set_jmp_reset_offset(tb, func, stub, succ_id);
#else
            set_jmp_reset_offset(tb, NULL, NULL, succ_id);
#endif
#ifndef CONFIG_LATX_LAZYLINK
            la_b(imm_zero_ir2_opnd);
 #ifdef CONFIG_LATX_LARGE_CC
            la_nop();
 #endif
#endif
        }

#ifdef CONFIG_LATX_PROFILER
        la_profile_begin();
#endif
#if defined(CONFIG_LATX_KZT)
        if (latx_kzt_runtime_enabled() && succ_x86_addr >= reserved_va) {
            uintptr_t alt_pc = (uintptr_t)getAlternate((void *)(uintptr_t)succ_x86_addr);
            if (alt_pc != (uintptr_t)succ_x86_addr) {
                succ_x86_addr = (ADDR)alt_pc;
            }
        }
#endif
        tb->lazypc[succ_id] = succ_x86_addr - tb->pc;
        set_tb_canlink(branch, succ_id, succ_x86_addr);
        if (succ_id) {
            la_data_li(target, context_switch_native_to_bt_ret_id_1);
            if (use_tu_jmp(tb)) {
                /* for unlink stub */
                assert(tb->tu_unlink.rel_num);
                la_pcaddi(a0_ir2_opnd, 0x0);
                aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE_RET_ID_1, 0);
            } else {
                aot_la_append_ir2_jmp_epilogue(target, base, JIRL_EPILOGUE_RET_ID_1, 0);
            }
        } else {
            la_data_li(target, context_switch_native_to_bt_ret_id_0);
            if (use_tu_jmp(tb)) {
                /* for unlink stub */
                assert(tb->tu_unlink.rel_num);
                la_pcaddi(a0_ir2_opnd, 0x0);
                aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE_RET_ID_0, 0);
            } else {
                aot_la_append_ir2_jmp_epilogue(target, base, JIRL_EPILOGUE_RET_ID_0, 0);
            }
        }
        break;

    case dt_X86_INS_RET:
    case dt_X86_INS_RETF:
    case dt_X86_INS_IRET:
    case dt_X86_INS_IRETD:
    case dt_X86_INS_IRETQ:
indirect_jmp:
        if (option_anonym && (tb->flags & HF_TF_MASK)) {
            tr_generate_single_step_exit(succ_x86_addr_opnd);
            break;
        }

        tb->bool_flags |= IS_INDIRECT_JMP;
        /*
         * If option_lsfpu is open, LATX do not need to fpu_rotate, therefore
         * do not save the TB pointer.
         *
         * If using tb_link, LATX will jmp to jmp_glue finding the next TB.
         */
        if (!qemu_loglevel_mask(CPU_LOG_TB_NOCHAIN)) {
            IR2_OPND old_jmp_label = ra_alloc_label();
            la_label(old_jmp_label);
            tb->jmp_indirect = ir2_opnd_label_id(&old_jmp_label);
            generate_indirect_goto((void *)tb->tc.ptr);
        } else {
            la_data_li(target, context_switch_native_to_bt_ret_0);
            aot_la_append_ir2_jmp_far(target, base, B_EPILOGUE_RET_0, 0);
        }
#ifdef CONFIG_LATX_PROFILER
        la_profile_begin();
#endif
        break;
    default:
        lsassertm(0, "not implement %d.\n", opcode);
    }

#ifdef CONFIG_LATX_PROFILER
    la_profile_end();
#endif
}

void tr_generate_goto_tb(void) /* TODO */
{
    la_andi(zero_ir2_opnd, zero_ir2_opnd, 0);
}

#define EXTRA_SPACE             40
#define REG_LEN                 8
#define S0_EXTRA_SPACE          EXTRA_SPACE
#define S1_EXTRA_SPACE          (S0_EXTRA_SPACE + REG_LEN)
#define S2_EXTRA_SPACE          (S1_EXTRA_SPACE + REG_LEN)
#define S3_EXTRA_SPACE          (S2_EXTRA_SPACE + REG_LEN)
#define S4_EXTRA_SPACE          (S3_EXTRA_SPACE + REG_LEN)
#define S5_EXTRA_SPACE          (S4_EXTRA_SPACE + REG_LEN)
#define S6_EXTRA_SPACE          (S5_EXTRA_SPACE + REG_LEN)
#define S7_EXTRA_SPACE          (S6_EXTRA_SPACE + REG_LEN)
#define S8_EXTRA_SPACE          (S7_EXTRA_SPACE + REG_LEN)
#define FP_EXTRA_SPACE          (S8_EXTRA_SPACE + REG_LEN)
#define RA_EXTRA_SPACE          (FP_EXTRA_SPACE + REG_LEN)
#define FCSR_EXTRA_SPACE        (RA_EXTRA_SPACE + REG_LEN)

void generate_context_switch_bt_to_native(void *code_buf)
{
    /* allocate space on the stack */
    la_addi_d(sp_ir2_opnd, sp_ir2_opnd, -256);

    /* save callee-saved LA registers. s0-s8 */
    la_st_d(s0_ir2_opnd, sp_ir2_opnd, S0_EXTRA_SPACE);
    la_st_d(s1_ir2_opnd, sp_ir2_opnd, S1_EXTRA_SPACE);
    la_st_d(s2_ir2_opnd, sp_ir2_opnd, S2_EXTRA_SPACE);
    la_st_d(s3_ir2_opnd, sp_ir2_opnd, S3_EXTRA_SPACE);
    la_st_d(s4_ir2_opnd, sp_ir2_opnd, S4_EXTRA_SPACE);
    la_st_d(s5_ir2_opnd, sp_ir2_opnd, S5_EXTRA_SPACE);
    la_st_d(s6_ir2_opnd, sp_ir2_opnd, S6_EXTRA_SPACE);
    la_st_d(s7_ir2_opnd, sp_ir2_opnd, S7_EXTRA_SPACE);
    la_st_d(s8_ir2_opnd, sp_ir2_opnd, S8_EXTRA_SPACE);

    /* save fp and ra */
    la_st_d(fp_ir2_opnd, sp_ir2_opnd, FP_EXTRA_SPACE);
    la_st_d(ra_ir2_opnd, sp_ir2_opnd, RA_EXTRA_SPACE);

    /* move a0(tb_ptr) to S_UD1 */
    IR2_OPND native_addr_opnd = ra_alloc_statics(S_UD1);
    la_or(native_addr_opnd, a0_ir2_opnd, zero_ir2_opnd);

    /* set env_ir2_opnd */
    la_or(env_ir2_opnd, a1_ir2_opnd, zero_ir2_opnd);
    /* load &HASH_JMP_CACHE[0] */
    IR2_OPND jmp_cache_addr = ra_alloc_static0();
    la_ld_d(jmp_cache_addr, env_ir2_opnd, lsenv_offset_of_tb_jmp_cache_ptr(lsenv));

    /* save dbt FCSR */
    IR2_OPND fcsr_value_opnd = ra_alloc_itemp();

    la_ld_w(fcsr_value_opnd, env_ir2_opnd,
                          lsenv_offset_of_fcsr(lsenv));
    la_movgr2fcsr(fcsr_ir2_opnd, fcsr_value_opnd);
    ra_free_temp(fcsr_value_opnd);

    /* load x86 registers from env. top, eflags, and ss */
    tr_load_registers_from_env(0xff, 0xff, option_save_xmm, options_to_save());
#ifdef TARGET_X86_64
    tr_load_x64_8_registers_from_env(0xff, option_save_xmm);
#endif
    jrra_context_switch_bt_to_native();

    if (latx_split_ymmh()) {
        /* The shared switch follows this PCADDI, store and jump. */
        la_pcaddi(t0_ir2_opnd, 3);
        la_st_d(t0_ir2_opnd, env_ir2_opnd, offsetof(CPUX86State, ymmh_switch));
    }
    /* jump to native code address (saved in t9) */
    la_jirl(zero_ir2_opnd, native_addr_opnd, 0);
    if (latx_split_ymmh()) {
        IR2_OPND restore = ra_alloc_label();
        IR2_OPND tmp = ra_alloc_ftemp();
        int flag = offsetof(CPUX86State, ymmh_in_env);
        /* Keep these two instructions in sync with YMMH_*_ENTRY.
         * Offset zero remains valid for callers that need dispatch. */
        la_ld_bu(t0_ir2_opnd, env_ir2_opnd, flag);
        la_bne(t0_ir2_opnd, zero_ir2_opnd, restore);
        la_addi_d(t0_ir2_opnd, env_ir2_opnd, 0x7f0);
        for (int i = 0; i < CPU_NB_REGS; ++i) {
            la_xvst(ra_alloc_xmm(i), t0_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, i) - 0x7f0);
        }
        la_addi_d(t0_ir2_opnd, zero_ir2_opnd, 1);
        la_st_b(t0_ir2_opnd, env_ir2_opnd, flag);
        la_jirl(zero_ir2_opnd, t1_ir2_opnd, 0);
        la_label(restore);
        la_addi_d(t0_ir2_opnd, env_ir2_opnd, 0x7f0);
        for (int i = 0; i < CPU_NB_REGS; ++i) {
            IR2_OPND reg = ra_alloc_xmm(i);
            la_vld(tmp, t0_ir2_opnd, lsenv_offset_of_xmm(lsenv, i) + 16 - 0x7f0);
            la_xvpermi_q(reg, tmp, XVPERMI_Q_4_0(0, 2));
        }
        la_st_b(zero_ir2_opnd, env_ir2_opnd, flag);
        la_jirl(zero_ir2_opnd, t1_ir2_opnd, 0);
        ra_free_temp(tmp);
    }
}

void generate_context_switch_native_to_bt(void)
{
    /* 2. store eip (in $25) into env */
    IR2_OPND eip_opnd = ra_alloc_dbt_arg2();
    lsassert(lsenv_offset_of_eip(lsenv) >= -2048 &&
            lsenv_offset_of_eip(lsenv) <= 2047);
    la_store_addrx(eip_opnd, env_ir2_opnd,
                            lsenv_offset_of_eip(lsenv));
    IR2_OPND label_cs = ra_alloc_label();
    la_or(a0_ir2_opnd, zero_ir2_opnd, zero_ir2_opnd); // ret 0
    la_b(label_cs);
    la_ori(a0_ir2_opnd, a0_ir2_opnd, 0x3); // ret id3
    la_b(label_cs);
    la_ori(a0_ir2_opnd, a0_ir2_opnd, 0x1); // ret id1
    la_b(label_cs);
    la_ori(a0_ir2_opnd, a0_ir2_opnd, 0x0); // ret id0
    la_label(label_cs);

    /* 3. store x86 MMX and XMM registers to env */
    tr_save_registers_to_env(0xff, 0xff, option_save_xmm, options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(0xff, option_save_xmm);
#endif

    /* 4. restore dbt FCSR (#31) */
    IR2_OPND fcsr_value_opnd = ra_alloc_itemp();
    /* save fcsr for native */
    la_movfcsr2gr(fcsr_value_opnd, fcsr_ir2_opnd);
    la_st_w(fcsr_value_opnd, env_ir2_opnd,
                          lsenv_offset_of_fcsr(lsenv));

    /* 5. restore ra */
    la_ld_d(ra_ir2_opnd, sp_ir2_opnd, RA_EXTRA_SPACE);

    /* 6. restore callee-saved registers. s0-s8 ($23-$31), fp($22) */
    la_ld_d(s0_ir2_opnd, sp_ir2_opnd, S0_EXTRA_SPACE);
    la_ld_d(s1_ir2_opnd, sp_ir2_opnd, S1_EXTRA_SPACE);
    la_ld_d(s2_ir2_opnd, sp_ir2_opnd, S2_EXTRA_SPACE);
    la_ld_d(s3_ir2_opnd, sp_ir2_opnd, S3_EXTRA_SPACE);
    la_ld_d(s4_ir2_opnd, sp_ir2_opnd, S4_EXTRA_SPACE);
    la_ld_d(s5_ir2_opnd, sp_ir2_opnd, S5_EXTRA_SPACE);
    la_ld_d(s6_ir2_opnd, sp_ir2_opnd, S6_EXTRA_SPACE);
    la_ld_d(s7_ir2_opnd, sp_ir2_opnd, S7_EXTRA_SPACE);
    la_ld_d(s8_ir2_opnd, sp_ir2_opnd, S8_EXTRA_SPACE);
    la_ld_d(fp_ir2_opnd, sp_ir2_opnd, FP_EXTRA_SPACE);

    /* 7. restore sp */
    la_addi_d(sp_ir2_opnd, sp_ir2_opnd, 256);

    /* 8. return */
    la_jirl(zero_ir2_opnd, ra_ir2_opnd, 0);
}

/* code_buf: start code address
 * ra_alloc_dbt_arg1: current tb (last tb)
 * ra_alloc_dbt_arg2: next x86 ip
 */
static int generate_indirect_jmp_glue(void *code_buf)
{
    int ins_num;
    tr_init(NULL);

    generate_indirect_goto(code_buf);

    TRANSLATION_DATA *lat_ctx = lsenv->tr_data;
    label_dispose(NULL, lat_ctx);
    ins_num = tr_ir2_assemble(code_buf, lat_ctx->first_ir2) + 1;
    tr_fini(false);

    return ins_num;
}

static int ss_generate_match_fail_native_code(void* code_buf){
    //we don't use shadow stack.
    return 0;
#if 0
    tr_init(NULL);
    int total_mips_num = 0;
    // ss_x86_addr is not equal to x86_addr, compare esp
    IR2_OPND ss_opnd = ra_alloc_ss();
    IR2_OPND ss_esp = ra_alloc_itemp();
    append_ir2_opnd2i(mips_load_addrx, ss_esp, ss_opnd, -(int)sizeof(SS_ITEM) + (int)offsetof(SS_ITEM, x86_esp));
    IR2_OPND esp_opnd = ra_alloc_gpr(esp_index);
    IR2_OPND temp_result = ra_alloc_itemp();

    // if esp < ss_esp, that indicates ss has less item
    IR2_OPND label_exit_with_fail_match = ra_alloc_label();
    append_ir2_opnd3_not_nop(mips_bne, temp_result, zero_ir2_opnd, label_exit_with_fail_match);
    append_ir2_opnd3(mips_sltu, temp_result, esp_opnd, ss_esp);
    // x86_addr is not equal, but esp match, it indicates that the x86_addr has been changed
    append_ir2_opnd3_not_nop(mips_beq, esp_opnd, ss_esp, label_exit_with_fail_match);
    append_ir2_opnd2i(mips_addi_addr, ss_opnd, ss_opnd, -(int)sizeof(SS_ITEM));

    // pop till find, compare esp with ss_esp each time
    IR2_OPND label_pop_till_find = ra_alloc_label();
    append_ir2_opnd1(mips_label, label_pop_till_find);
    append_ir2_opnd2i(mips_load_addrx, ss_esp, ss_opnd, -(int)sizeof(SS_ITEM) + (int)offsetof(SS_ITEM, x86_esp));
    IR2_OPND label_esp_equal = ra_alloc_label();
    append_ir2_opnd3(mips_beq, esp_opnd, ss_esp, label_esp_equal);
    append_ir2_opnd3_not_nop(mips_bne, temp_result, zero_ir2_opnd, label_exit_with_fail_match);
    append_ir2_opnd3(mips_slt, temp_result, esp_opnd, ss_esp);
    append_ir2_opnd1_not_nop(mips_b, label_pop_till_find);
    append_ir2_opnd2i(mips_addi_addr, ss_opnd, ss_opnd, -(int)sizeof(SS_ITEM));
    ra_free_temp(temp_result);
    ra_free_temp(ss_esp);

    // esp equal, adjust esp with 24#reg value
    append_ir2_opnd1(mips_label, label_esp_equal);
    append_ir2_opnd2i(mips_addi_addr, ss_opnd, ss_opnd, -(int)sizeof(SS_ITEM));
    IR2_OPND etb_addr = ra_alloc_itemp();
    append_ir2_opnd2i(mips_load_addr, etb_addr, ss_opnd, (int)offsetof(SS_ITEM, return_tb));
    IR2_OPND ret_tb_addr = ra_alloc_itemp();
    append_ir2_opnd2i(mips_load_addr, ret_tb_addr, etb_addr, offsetof(ETB, tb));
    ra_free_temp(etb_addr);
    /* check if etb->tb is set */
    IR2_OPND label_have_no_native_code = ra_alloc_label();
    append_ir2_opnd3(mips_beq, ret_tb_addr, zero_ir2_opnd, label_have_no_native_code);
    IR2_OPND ss_x86_addr = ra_alloc_itemp();
    append_ir2_opnd2i(mips_load_addrx, ss_x86_addr, ret_tb_addr, (int)offsetof(TranslationBlock, pc));
    IR2_OPND x86_addr = ra_alloc_dbt_arg2();
    append_ir2_opnd3(mips_bne, ss_x86_addr, x86_addr, label_exit_with_fail_match);
    ra_free_temp(ss_x86_addr);

    // after several ss_pop, finally match successfully
    IR2_OPND esp_change_bytes = ra_alloc_mda();
    append_ir2_opnd3(mips_add_addrx, esp_opnd, esp_opnd, esp_change_bytes);
    IR2_OPND ret_mips_addr = ra_alloc_itemp();
    append_ir2_opnd2i(mips_load_addr, ret_mips_addr, ret_tb_addr,
        offsetof(TranslationBlock, tc) + offsetof(struct tb_tc, ptr));
    //before jump to the target tb, check whether top_out and top_in are equal
    //NOTE: last_executed_tb is already set before jumping to ss_match_fail_native
    IR2_OPND rotate_step = ra_alloc_dbt_arg1();
    IR2_OPND rotate_ret_addr = ra_alloc_dbt_arg2();
    IR2_OPND label_no_rotate = ra_alloc_label();
    IR2_OPND last_executed_tb = ra_alloc_dbt_arg1();
    IR2_OPND top_out = ra_alloc_itemp();
    IR2_OPND top_in = ra_alloc_itemp();
    append_ir2_opnd2i(mips_lbu, top_out, last_executed_tb,
        offsetof(TranslationBlock, extra_tb) + offsetof(ETB,_top_out));
    append_ir2_opnd2i(mips_lbu, top_in, ret_tb_addr,
        offsetof(TranslationBlock, extra_tb) + offsetof(ETB,_top_in));
    append_ir2_opnd3(mips_beq, top_in, top_out, label_no_rotate);
    //top_in != top_out, rotate fpu
    append_ir2_opnd3(mips_subu, rotate_step, top_out, top_in);
    append_ir2_opnda_not_nop(mips_j, native_rotate_fpu_by);
    append_ir2_opnd2(mips_mov64, rotate_ret_addr, ret_mips_addr);
    ra_free_temp(top_in);
    ra_free_temp(top_out);

    //top_in == top_out, directly go to next tb
    append_ir2_opnd1(mips_label, label_no_rotate);
    append_ir2_opnd1(mips_jr, ret_mips_addr);
    ra_free_temp(ret_tb_addr);
    ra_free_temp(ret_mips_addr);

    // finally match failed: adjust esp, load last_execut_tb
    append_ir2_opnd1(mips_label, label_exit_with_fail_match);
    append_ir2_opnd3(mips_add_addrx, esp_opnd, esp_opnd, esp_change_bytes);
    append_ir2_opnd1(mips_label, label_have_no_native_code);
    append_ir2_opnda(mips_j, context_switch_native_to_bt_ret_0);
    //IR2_OPND indirect_lookup_code_addr = ra_alloc_itemp();
    //li_d(indirect_lookup_code_addr, tb_look_up_native);
    //append_ir2(mips_jr, indirect_lookup_code_addr);
    //ra_free_temp(indirect_lookup_code_addr);

    tr_fini(false);
    total_mips_num = tr_ir2_assemble(code_buf) + 1;

    return total_mips_num;
#endif
}

/* note: native_rotate_fpu_by rotate data between mapped fp registers instead
 * of the in memory env->fpregs
 */
int generate_native_rotate_fpu_by(void *code_buf_addr)
{
    void *code_buf = code_buf_addr;
    int insts_num = 0;
    int total_insts_num = 0;

    static ADDR rotate_by_step_addr[15]; /* rotate -7 ~ 7 */
    ADDR *rotate_by_step_0_addr = rotate_by_step_addr + 7;

    TRANSLATION_DATA *lat_ctx = lsenv->tr_data;
    /* 1. generate the rotation code for step 0 */
    rotate_by_step_0_addr[0] = 0;

    /* 2. generate the rotation code for step 1-7 */
    for (int step = 1; step <= 7; ++step) {
        tr_init(NULL);
        /* 2.1 load top_bias early. It will be modified later */
        IR2_OPND top_bias = ra_alloc_itemp();
        lsassert(lsenv_offset_of_top_bias(lsenv) >= -2048 &&
                 lsenv_offset_of_top_bias(lsenv) <= 2047);
        la_ld_w(top_bias, env_ir2_opnd,
                          lsenv_offset_of_top_bias(lsenv));
        /* 2.2 prepare for the rotation */
        IR2_OPND fpr[8];
        for (int i = 0; i < 8; ++i)
            fpr[i] = ra_alloc_st(i);

        /* 2.3 rotate! */
        IR2_OPND spilled_data = ra_alloc_ftemp();
        int spilled_index = 0;
        int number_of_moved_fpr = 0;
        while (number_of_moved_fpr < 8) {
            /* 2.3.1 spill out a register */
            la_fmov_d(spilled_data, fpr[spilled_index]);

            /* 2.3.2 rotate, until moving from the spilled register */
            int target_index = spilled_index;
            int source_index = (target_index + step) & 7;
            while (source_index != spilled_index) {
                la_fmov_d(fpr[target_index],
                                 fpr[source_index]);
                number_of_moved_fpr++;
                target_index = source_index;
                source_index = (target_index + step) & 7;
            };
            /* 2.3.3 move from the spilled data */
            la_fmov_d(fpr[target_index], spilled_data);
            number_of_moved_fpr++;
            /* 2.3.4 when step is 2, 4, or 6, rotate from the next index; */
            spilled_index++;
        }
        /* 2.4 adjust the top_bias */
        la_addi_w(top_bias, top_bias, step);
        la_bstrpick_d(top_bias, top_bias, 2, 0);
        IR2_OPND target_native_code_addr = ra_alloc_dbt_arg2();
        lsassert(lsenv_offset_of_top_bias(lsenv) >= -2048 &&
                 lsenv_offset_of_top_bias(lsenv) <= 2047);
        la_st_w(top_bias, env_ir2_opnd,
                          lsenv_offset_of_top_bias(lsenv));
        ra_free_temp(top_bias);
        la_jirl(zero_ir2_opnd, target_native_code_addr, 0);
        insts_num = 0;
        rotate_by_step_0_addr[step - 8] = rotate_by_step_0_addr[step] =
            (ADDR)code_buf;
        label_dispose(NULL, lat_ctx);
        insts_num = tr_ir2_assemble((void *)rotate_by_step_0_addr[step - 8],
                                   lat_ctx->first_ir2) +
                   1;
        tr_fini(false);

        if (option_dump)
                qemu_log("[fpu rotate] rotate step(%d,%d) at %p, size = %d\n", step,
                    step - 8, code_buf, insts_num);

        code_buf += insts_num * 4;
        total_insts_num += insts_num;
    }

    /* 3. generate dispatch code. two arguments: rotation step and target native
     * address
     */
    tr_init(NULL);

    IR2_OPND rotation_code_addr = ra_alloc_itemp();
    li_d(rotation_code_addr, (ADDR)(rotate_by_step_0_addr));
    IR2_OPND rotation_step = LAST_TB_OPND;
    la_slli_w(rotation_step, rotation_step, 3);

    la_add_d(rotation_code_addr, rotation_code_addr, rotation_step);
    la_ld_d(rotation_code_addr, rotation_code_addr, 0);
    la_jirl(zero_ir2_opnd, rotation_code_addr, 0);
    ra_free_temp(rotation_code_addr);

    insts_num = 0;
    native_rotate_fpu_by = (ADDR)code_buf;
    label_dispose(NULL, lat_ctx);
    insts_num =
        tr_ir2_assemble((void *)native_rotate_fpu_by, lat_ctx->first_ir2) + 1;
    tr_fini(false);

    if (option_dump)
        qemu_log("[fpu rotate] rotate dispatch at %p. size = %d\n",
                code_buf, insts_num);

    total_insts_num += insts_num;
    code_buf += insts_num * 4;

    /* generate indirect_jmp_glue
     * args pass in: $24: tb, $25: eip(which is also stored in env->eip),
     */
    indirect_jmp_glue = (ADDR)code_buf;
    insts_num = generate_indirect_jmp_glue(code_buf);
    if (option_dump)
        qemu_log("[glue] indirect jump dispatch at %p. size = %d\n",
                code_buf, insts_num);
    total_insts_num += insts_num;
    code_buf += insts_num * 4;

    ss_match_fail_native = (ADDR)code_buf;
    insts_num = ss_generate_match_fail_native_code(code_buf);
    total_insts_num += insts_num;
    code_buf += insts_num * 4;

    return total_insts_num;
}

/* we have no inst to mov from gpr to top, so we have to be silly */
void tr_load_top_from_env(void)
{
    if (option_softfpu) {
        return;
    }

    IR2_OPND top_opnd = ra_alloc_itemp();
    IR2_OPND label_exit;
    int i;
    label_exit = ra_alloc_label();

    int offset = lsenv_offset_of_top(lsenv);
    lsassert(offset <= 0x7ff);
    la_ld_h(top_opnd, env_ir2_opnd, offset);

    for (i = 0; i < 8; i++) {
        la_x86mttop(i);
        la_beq(top_opnd, zero_ir2_opnd, label_exit);
        la_addi_w(top_opnd, top_opnd, -1);
    }
    ra_free_temp(top_opnd);
    la_label(label_exit);
}

void tr_gen_top_mode_init(void)
{
    la_x86mttop(0);
    la_x86settm();
}

#if defined(CONFIG_LATX_DEBUG) && defined(CONFIG_LATX_INSTS_PATTERN)
__attribute__((unused))
static void eflags_eliminate_debugger(TranslationBlock *tb, int n,
                                      TranslationBlock *next_tb)
{
    if (use_tu_jmp(tb)) {
        return;
    }
    if (tb->jmp_stub_reset_offset[n] == TB_JMP_RESET_OFFSET_INVALID
#ifdef CONFIG_LATX_INSTS_PATTERN
        &&tb->eflags_target_arg[n] == TB_JMP_RESET_OFFSET_INVALID
#endif
        )
        return;

#define ALL_FLAGS                                                    \
    (CF_USEDEF_BIT | PF_USEDEF_BIT | AF_USEDEF_BIT | ZF_USEDEF_BIT | \
     SF_USEDEF_BIT | OF_USEDEF_BIT)
    char stub[6] = "STUB ";
    char flags[6] = "FLAGS";
    char *type = (tb->jmp_stub_reset_offset[n] != TB_JMP_RESET_OFFSET_INVALID)
                     ? stub
                     : flags;
    qemu_log_mask(LAT_LOG_EFLAGS, "=EFLAGS=> %s [%c%c%c%c%c%c]\n", type,
                  (next_tb->eflag_use & CF_USEDEF_BIT) ? 'C' : '_',
                  (next_tb->eflag_use & PF_USEDEF_BIT) ? 'P' : '_',
                  (next_tb->eflag_use & AF_USEDEF_BIT) ? 'A' : '_',
                  (next_tb->eflag_use & ZF_USEDEF_BIT) ? 'Z' : '_',
                  (next_tb->eflag_use & SF_USEDEF_BIT) ? 'S' : '_',
                  (next_tb->eflag_use & OF_USEDEF_BIT) ? 'O' : '_');
    if (next_tb->eflag_use && qemu_loglevel_mask(LAT_LOG_EFLAGS)) {
        IR1_INST pir1;
        uint8_t inst_cache[64];
        uint8_t *pins;
        char info[IR1_INST_SIZE] = {0};
        ADDRX pc = next_tb->pc;
        int ir1_nr = next_tb->icount;
        for (int i = 0; i < ir1_nr; ++i) {
            pins = inst_cache;
            int max_insn_len = get_insn_len_readable(pc);
            for (int j = 0; j < max_insn_len; ++j) {
                *pins = cpu_read_code_via_qemu(lsenv->cpu_state, pc + j);
                pins++;
            }
            pc = ir1_disasm(&pir1, inst_cache, pc, 0, &info);
            qemu_log("[EFLAGS] ");
            ir1_dump(&pir1);
        }
    }
#undef ALL_FLAGS
}
#endif

uintptr_t latx_link_entry(TranslationBlock *from, TranslationBlock *to)
{
    uintptr_t entry = (uintptr_t)to->tc.ptr;
    const uint32_t *code = (const uint32_t *)entry;
    /* Both blocks must keep the same owner throughout. Check the actual
     * prefix too: instrumentation can insert code before the guard. */
    int mode = from->ymmh_guard & ~YMMH_COLD_ENTRY;
    if (latx_split_ymmh() && mode != YMMH_UNKNOWN &&
        mode == (to->ymmh_guard & ~YMMH_COLD_ENTRY) &&
        to->tc.size > 4 * sizeof(*code) &&
        la_decode(code[0]) == LISA_LD_BU) {
        if (to->ymmh_guard & YMMH_COLD_ENTRY) {
            if (la_decode(code[1]) == LISA_BEQZ) {
                entry += 2 * sizeof(*code);
            }
        } else if (la_decode(code[1]) == (mode == YMMH_ENV ? LISA_BNE : LISA_BEQ) &&
                   la_decode(code[2]) == LISA_LD_D && la_decode(code[3]) == LISA_JIRL) {
            entry += 4 * sizeof(*code);
        }
    }
    return entry;
}

void latx_tb_set_jmp_target(TranslationBlock *tb, int n,
                                   TranslationBlock *next_tb)
{
    assert(!use_tu_jmp(tb));
    uintptr_t entry = latx_link_entry(tb, next_tb);
    tb_set_jmp_target(tb, n, entry);
#ifdef CONFIG_LATX_LAZYLINK
    if (tb->lazylink[n] != 2) {
        return;
    }
#endif
#ifdef CONFIG_LATX_INSTS_PATTERN
    if (n) {
        if (next_tb->eflag_use) {
            tb->bool_flags &= ~TARGET1_ELIMINATE;
        } else {
            tb->bool_flags |= TARGET1_ELIMINATE;
        }
    }
    /* TODO: TU */
    /* Eflags elimination */
    if (!next_tb->eflag_use &&
        tb->eflags_target_arg[n] != TB_JMP_RESET_OFFSET_INVALID)
        tb_eflag_eliminate(tb, n);
#ifdef CONFIG_LATX_XCOMISX_OPT
    /* stub select */
    if (!next_tb->eflag_use &&
        tb->jmp_stub_reset_offset[n] != TB_JMP_RESET_OFFSET_INVALID) {
        tb_stub_bypass(tb, n, entry);
    }
#ifdef CONFIG_LATX_DEBUG
    eflags_eliminate_debugger(tb, n, next_tb);
#endif
#endif
#endif
}

void rotate_fpu_by(int step)
{
    assert(step >= -7 && step <= 7);
    assert(step != 0);
    lsenv_set_top(lsenv, (lsenv_get_top(lsenv) - step) & 7);
    switch (step) {
    case 1:
    case -7: {
        FPReg ftemp0;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 1));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 2));
        lsenv_set_fpregs(lsenv, 2, lsenv_get_fpregs(lsenv, 3));
        lsenv_set_fpregs(lsenv, 3, lsenv_get_fpregs(lsenv, 4));
        lsenv_set_fpregs(lsenv, 4, lsenv_get_fpregs(lsenv, 5));
        lsenv_set_fpregs(lsenv, 5, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 6, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 7, ftemp0);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 1) & 7);
    } break;
    case 2:
    case -6: {
        FPReg ftemp0, ftemp1;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 2));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 3));
        lsenv_set_fpregs(lsenv, 2, lsenv_get_fpregs(lsenv, 4));
        lsenv_set_fpregs(lsenv, 3, lsenv_get_fpregs(lsenv, 5));
        lsenv_set_fpregs(lsenv, 4, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 5, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 6, ftemp0);
        lsenv_set_fpregs(lsenv, 7, ftemp1);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 2) & 7);
    } break;
    case 3:
    case -5: {
        FPReg ftemp0, ftemp1, ftemp2;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        ftemp2 = lsenv_get_fpregs(lsenv, 2);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 3));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 4));
        lsenv_set_fpregs(lsenv, 2, lsenv_get_fpregs(lsenv, 5));
        lsenv_set_fpregs(lsenv, 3, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 4, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 5, ftemp0);
        lsenv_set_fpregs(lsenv, 6, ftemp1);
        lsenv_set_fpregs(lsenv, 7, ftemp2);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 3) & 7);
    } break;
    case 4:
    case -4: {
        FPReg ftemp0, ftemp1, ftemp2, ftemp3;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        ftemp2 = lsenv_get_fpregs(lsenv, 2);
        ftemp3 = lsenv_get_fpregs(lsenv, 3);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 4));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 5));
        lsenv_set_fpregs(lsenv, 2, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 3, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 4, ftemp0);
        lsenv_set_fpregs(lsenv, 5, ftemp1);
        lsenv_set_fpregs(lsenv, 6, ftemp2);
        lsenv_set_fpregs(lsenv, 7, ftemp3);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 4) & 7);
    } break;
    case 5:
    case -3: {
        FPReg ftemp0, ftemp1, ftemp2, ftemp3, ftemp4;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        ftemp2 = lsenv_get_fpregs(lsenv, 2);
        ftemp3 = lsenv_get_fpregs(lsenv, 3);
        ftemp4 = lsenv_get_fpregs(lsenv, 4);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 5));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 2, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 3, ftemp0);
        lsenv_set_fpregs(lsenv, 4, ftemp1);
        lsenv_set_fpregs(lsenv, 5, ftemp2);
        lsenv_set_fpregs(lsenv, 6, ftemp3);
        lsenv_set_fpregs(lsenv, 7, ftemp4);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 5) & 7);
    } break;
    case 6:
    case -2: {
        FPReg ftemp0, ftemp1, ftemp2, ftemp3, ftemp4, ftemp5;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        ftemp2 = lsenv_get_fpregs(lsenv, 2);
        ftemp3 = lsenv_get_fpregs(lsenv, 3);
        ftemp4 = lsenv_get_fpregs(lsenv, 4);
        ftemp5 = lsenv_get_fpregs(lsenv, 5);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 6));
        lsenv_set_fpregs(lsenv, 1, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 2, ftemp0);
        lsenv_set_fpregs(lsenv, 3, ftemp1);
        lsenv_set_fpregs(lsenv, 4, ftemp2);
        lsenv_set_fpregs(lsenv, 5, ftemp3);
        lsenv_set_fpregs(lsenv, 6, ftemp4);
        lsenv_set_fpregs(lsenv, 7, ftemp5);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 6) & 7);
    } break;
    case 7:
    case -1: {
        FPReg ftemp0, ftemp1, ftemp2, ftemp3, ftemp4, ftemp5, ftemp6;
        ftemp0 = lsenv_get_fpregs(lsenv, 0);
        ftemp1 = lsenv_get_fpregs(lsenv, 1);
        ftemp2 = lsenv_get_fpregs(lsenv, 2);
        ftemp3 = lsenv_get_fpregs(lsenv, 3);
        ftemp4 = lsenv_get_fpregs(lsenv, 4);
        ftemp5 = lsenv_get_fpregs(lsenv, 5);
        ftemp6 = lsenv_get_fpregs(lsenv, 6);
        lsenv_set_fpregs(lsenv, 0, lsenv_get_fpregs(lsenv, 7));
        lsenv_set_fpregs(lsenv, 1, ftemp0);
        lsenv_set_fpregs(lsenv, 2, ftemp1);
        lsenv_set_fpregs(lsenv, 3, ftemp2);
        lsenv_set_fpregs(lsenv, 4, ftemp3);
        lsenv_set_fpregs(lsenv, 5, ftemp4);
        lsenv_set_fpregs(lsenv, 6, ftemp5);
        lsenv_set_fpregs(lsenv, 7, ftemp6);
        lsenv_set_top_bias(lsenv, (lsenv_get_top_bias(lsenv) + 7) & 7);
    } break;
    }
}

void rotate_fpu_to_bias(int bias)
{
    int step = bias - lsenv_get_top_bias(lsenv);
    rotate_fpu_by(step);
}

void rotate_fpu_to_top(int top)
{
    int step = lsenv_get_top(lsenv) - top;
    rotate_fpu_by(step);
}

void tr_fpu_push(void) { tr_fpu_dec(); }
void tr_fpu_pop(void) { tr_fpu_inc(); }

void tr_fpu_inc(void)
{
    if (option_fputag) {
        IR2_OPND tag_addr_opnd = ra_alloc_itemp();
        IR2_OPND temp = ra_alloc_itemp();

        /* 1. mark st(0) as empty */
        int tag_offset = lsenv_offset_of_tag_word(lsenv);
        lsassert(tag_offset <= 0x7ff);

        la_x86mftop(tag_addr_opnd);
        li_d(temp, (uint64)(0x1ULL));
        la_add_d(tag_addr_opnd, tag_addr_opnd, env_ir2_opnd);
        la_st_b(temp, tag_addr_opnd, tag_offset);

        ra_free_temp(temp);
        ra_free_temp(tag_addr_opnd);
    }
    /* 2. top = top + 1 */
    la_x86inctop();
}

void tr_fpu_dec(void)
{
    /* 1. top = top - 1 */
    la_x86dectop();

    if (option_fputag) {
        IR2_OPND tag_addr_opnd = ra_alloc_itemp();

        /* 2. mark st(0) as valid */
        int tag_offset = lsenv_offset_of_tag_word(lsenv);
        lsassert(tag_offset <= 0x7ff);

        la_x86mftop(tag_addr_opnd);
        la_add_d(tag_addr_opnd, tag_addr_opnd, env_ir2_opnd);
        la_st_b(zero_ir2_opnd, tag_addr_opnd, tag_offset);

        ra_free_temp(tag_addr_opnd);
    }
}

void tr_fpu_enable_top_mode(void)
{
    la_x86settm();
}

void tr_fpu_disable_top_mode(void)
{
    la_x86clrtm();
}

void tr_set_running_of_cs(bool value){
    IR2_OPND running_addr_opnd = ra_alloc_itemp();
    li_d(running_addr_opnd, lsenv_offset_of_cpu_running(lsenv));
    la_add_d(running_addr_opnd, running_addr_opnd, env_ir2_opnd);
    if(value){
	IR2_OPND la_true_opnd = ra_alloc_itemp();
	la_addi_w(la_true_opnd, zero_ir2_opnd, 1);
	la_st_b(la_true_opnd, running_addr_opnd, 0);
	ra_free_temp(la_true_opnd);
    } else{
	la_st_b(zero_ir2_opnd, running_addr_opnd, 0);
    }
    ra_free_temp(running_addr_opnd);
}

void tr_save_fcsr_to_env(void)
{
    IR2_OPND fcsr_value_opnd = ra_alloc_itemp();
    la_movfcsr2gr(fcsr_value_opnd, fcsr_ir2_opnd);
    la_st_w(fcsr_value_opnd, env_ir2_opnd,
                          lsenv_offset_of_fcsr(lsenv));
    ra_free_temp(fcsr_value_opnd);
}

void tr_load_fcsr_from_env(void)
{
    IR2_OPND saved_fcsr_value_opnd = ra_alloc_itemp();
    la_ld_w(saved_fcsr_value_opnd, env_ir2_opnd,
                          lsenv_offset_of_fcsr(lsenv));
    la_movgr2fcsr(fcsr_ir2_opnd, saved_fcsr_value_opnd);
    ra_free_temp(saved_fcsr_value_opnd);
}

void tr_save_gpr_to_env(uint8 gpr_to_save)
{
    /* 1. GPR */
    for (int i = 0; i < 8; ++i) {
        if (BITS_ARE_SET(gpr_to_save, 1 << i)) {
            IR2_OPND gpr_opnd = ra_alloc_gpr(i);
            la_st_d(gpr_opnd, env_ir2_opnd,
                              lsenv_offset_of_gpr(lsenv, i));
        }
    }
}

void tr_load_gpr_from_env(uint8 gpr_to_load)
{
    for (int i = 0; i < 8; i++) {
        if (BITS_ARE_SET(gpr_to_load, 1 << i)) {
            IR2_OPND gpr_opnd = ra_alloc_gpr(i);
            la_ld_d(gpr_opnd, env_ir2_opnd,
                                lsenv_offset_of_gpr(lsenv, i));
        }
    }
}

static void save_xmm_group(uint8 mask, int first)
{
    if (!mask) {
        return;
    }
    for (int i = 0; i < 8; ++i) {
        if (mask & (1u << i)) {
            flush_pending_ymmh_zero(ra_alloc_xmm(first + i));
        }
    }
    IR2_OPND base = ra_alloc_itemp();
    bool split = latx_split_ymmh();
    IR2_OPND low = ir2_opnd_new_none(), done = ir2_opnd_new_none();
    if (split) {
        low = ra_alloc_label();
        done = ra_alloc_label();
        la_ld_bu(base, env_ir2_opnd, offsetof(CPUX86State, ymmh_in_env));
        la_bne(base, zero_ir2_opnd, low);
    }
    if (option_enable_lasx) {
        la_addi_d(base, env_ir2_opnd, 0x7f0);
        for (int i = 0; i < 8; ++i) {
            if (mask & (1u << i)) {
                la_xvst(ra_alloc_xmm(first + i), base,
                        lsenv_offset_of_xmm(lsenv, first + i) - 0x7f0);
            }
        }
    }
    if (split) {
        la_b(done);
        la_label(low);
    }
    if (!option_enable_lasx || split) {
        la_addi_d(base, env_ir2_opnd, 0x7f0);
        for (int i = 0; i < 8; ++i) {
            if (mask & (1u << i)) {
                la_vst(ra_alloc_xmm(first + i), base,
                       lsenv_offset_of_xmm(lsenv, first + i) - 0x7f0);
            }
        }
    }
    if (split) {
        la_label(done);
    }
    ra_free_temp(base);
}

void tr_save_xmm_to_env(uint8 xmm_to_save)
{
    save_xmm_group(xmm_to_save, 0);
}

void tr_load_xmm_from_env(uint8 xmm_to_load)
{
#ifndef TARGET_X86_64
    for (int i = 0; i < 8; i++) {
        if (BITS_ARE_SET(xmm_to_load, 1 << i)) {
            if (option_enable_lasx) {
                la_xvld(ra_alloc_xmm(i), env_ir2_opnd, lsenv_offset_of_xmm(lsenv, i));
            } else {
                la_vld(ra_alloc_xmm(i), env_ir2_opnd, lsenv_offset_of_xmm(lsenv, i));
            }
        }
    }
#else
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    for (int i = 0; i < 8; i++) {
        if (BITS_ARE_SET(xmm_to_load, 1 << i)) {
            if (option_enable_lasx) {
                la_xvld(ra_alloc_xmm(i), tmp_env_opnd,
                                     lsenv_offset_of_xmm(lsenv, i) - 0x7f0);
            } else {
                la_vld(ra_alloc_xmm(i), tmp_env_opnd,
                                     lsenv_offset_of_xmm(lsenv, i) - 0x7f0);
            }
        }
    }
    ra_free_temp(tmp_env_opnd);
#endif
}

#ifdef TARGET_X86_64
void tr_save_xmm64_to_env(uint8 xmm_to_save)
{
    save_xmm_group(xmm_to_save, 8);
}

void tr_load_xmm64_from_env(uint8 xmm_to_load)
{
    if (!xmm_to_load) return;
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    for (int i = 0; i < 8; i++) {
        if (BITS_ARE_SET(xmm_to_load, 1 << i)) {
            if (option_enable_lasx) {
                la_xvld(ra_alloc_xmm(i + 8), tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, i + 8) - 0x7f0);
            } else {
                la_vld(ra_alloc_xmm(i + 8), tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, i + 8) - 0x7f0);
            }
        }
    }
    ra_free_temp(tmp_env_opnd);
}
#endif

static inline void helper_save_reg(IR2_OPND opnd);
static inline void helper_restore_reg(IR2_OPND opnd);

static void tr_save_ymm_to_env_lsx(uint16 ymm_to_save)
{
    helper_save_reg(a1_ir2_opnd);
    helper_save_reg(a2_ir2_opnd);

    /* Keep the fixed env pointer out of the LSX fault-save scratch path. */
    for (int i = 0; i < 8; ++i) {
        if (ymm_to_save & (UINT16_C(1) << i)) {
            la_vst(ra_alloc_xmm(i), env_ir2_opnd,
                   lsenv_offset_of_xmm(lsenv, i));
        }
    }
#ifdef TARGET_X86_64
    if (ymm_to_save >> 8) {
        la_addi_d(a1_ir2_opnd, env_ir2_opnd, 0x7f0);
        for (int i = 0; i < 8; ++i) {
            if (ymm_to_save & (UINT16_C(1) << (i + 8))) {
                la_vst(ra_alloc_xmm(i + 8), a1_ir2_opnd,
                       lsenv_offset_of_xmm(lsenv, i + 8) - 0x7f0);
            }
        }
    }
#endif

    for (int i = 0; i < CPU_NB_REGS; ++i) {
        IR2_OPND high;

        if (!(ymm_to_save & (UINT16_C(1) << i))) {
            continue;
        }
        high = ra_alloc_ftemp();
        li_d(a1_ir2_opnd, lsenv_offset_of_ymmh(lsenv, i));
        la_add_d(a1_ir2_opnd, env_ir2_opnd, a1_ir2_opnd);
        la_vld(high, a1_ir2_opnd, 0);
        li_d(a2_ir2_opnd, lsenv_offset_of_xmm(lsenv, i) + 16);
        la_add_d(a2_ir2_opnd, env_ir2_opnd, a2_ir2_opnd);
        la_vst(high, a2_ir2_opnd, 0);
        ra_free_temp(high);
    }
    /* $a2 maps guest r8 on x86-64.  It is used above as an address scratch
     * register, so restore the guest mapping before returning to the TB. */
    helper_restore_reg(a2_ir2_opnd);
    helper_restore_reg(a1_ir2_opnd);
}

void tr_save_ymm_to_env(uint16 ymm_to_save)
{
    if (!option_enable_lasx) {
        tr_save_ymm_to_env_lsx(ymm_to_save);
        return;
    }

    tr_save_xmm_to_env((uint8_t)ymm_to_save);
#ifdef TARGET_X86_64
    tr_save_xmm64_to_env((uint8_t)(ymm_to_save >> 8));
#endif

}

void tr_load_ymm_high_from_env(uint16 ymm_to_load)
{
    if (option_enable_lasx) {
        return;
    }

    for (int i = 0; i < CPU_NB_REGS; ++i) {
        IR2_OPND address;
        IR2_OPND high;

        if (!(ymm_to_load & (UINT16_C(1) << i))) {
            continue;
        }
        address = ra_alloc_itemp();
        high = ra_alloc_ftemp();
        li_d(address, lsenv_offset_of_xmm(lsenv, i) + 16);
        la_add_d(address, env_ir2_opnd, address);
        la_vld(high, address, 0);
        store_ymm_high128_shadow(high, i);
        ra_free_temp(address);
        ra_free_temp(high);
    }
}

void tr_save_registers_to_env(uint8 gpr_to_save, uint8 fpr_to_save,
                              uint8 xmm_to_save, uint8 vreg_to_save)
{
    int i = 0;

    tr_save_gpr_to_env(gpr_to_save);
    /* 2. FPR (MMX) */
    if (!option_softfpu) {
        IR2_OPND top_opnd = ra_alloc_itemp();
        la_x86mftop(top_opnd);
        la_st_w(top_opnd, env_ir2_opnd,
                              lsenv_offset_of_top(lsenv));
        ra_free_temp(top_opnd);
    }

    /* disable fpu top mode */
    tr_fpu_disable_top_mode();

    IR2_OPND mode_fpu = ra_alloc_itemp();
    IR2_OPND label_fpu = ra_alloc_label();

    /* check current mode(mmx/fpu) */
    if (option_softfpu == 2) {
        la_ld_bu(mode_fpu, env_ir2_opnd, lsenv_offset_of_mode_fpu(lsenv));
        la_bne(mode_fpu, zero_ir2_opnd, label_fpu);
    }

    for (int i = 0; i < 8; i++) {
        if (BITS_ARE_SET(fpr_to_save, 1 << i)) {
            IR2_OPND mmx_opnd = ra_alloc_mmx(i);

            la_fst_d(mmx_opnd, env_ir2_opnd,
                                lsenv_offset_of_mmx(lsenv, i));
        }
    }

    if (option_softfpu == 2) {
        la_label(label_fpu);
    }
    ra_free_temp(mode_fpu);

    /* 3. XMM */
    if (!option_enable_lasx) {
        /* LSX keeps YMM high halves in ymmh_regs instead of host registers. */
        tr_save_ymm_to_env(xmm_to_save);
    } else {
        tr_save_xmm_to_env(xmm_to_save);
    }

    /* 4. virtual registers */
    for (i = 0; i < STATIC_NUM; ++i) {
        if (BITS_ARE_SET(vreg_to_save, 1 << i)) {
            IR2_OPND vreg_opnd = ra_alloc_statics(i);
            la_st_d(vreg_opnd, env_ir2_opnd,
                              lsenv_offset_of_vreg(lsenv, i));
        }
    }

    /* save eflags */
    IR2_OPND eflags_opnd = ra_alloc_eflags();
    IR2_OPND eflags_temp = ra_alloc_itemp();
    la_x86mfflag(eflags_temp, 0x3f);
    la_or(eflags_opnd, eflags_opnd, eflags_temp);
    ra_free_temp(eflags_temp);
    lsassert(lsenv_offset_of_eflags(lsenv) >= -2048 &&
            lsenv_offset_of_eflags(lsenv) <= 2047);
    la_st_w(eflags_opnd, env_ir2_opnd,
                          lsenv_offset_of_eflags(lsenv));
#ifdef CONFIG_LATX_IMM_REG
    /* clear imm reg, the helper do not save this reg */
    if (option_imm_reg)
        free_imm_reg_all();
#endif
}

void tr_load_registers_from_env(uint8 gpr_to_load, uint8 fpr_to_load,
                                uint8 xmm_to_load, uint8 vreg_to_load)
{
    int i = 0;

    /* restore eflags */
    IR2_OPND eflags_opnd = ra_alloc_statics(S_EFLAGS);
    la_ld_w(eflags_opnd, env_ir2_opnd,
                        lsenv_offset_of_eflags(lsenv));
    la_x86mtflag(eflags_opnd, 0x3f);
    la_andi(eflags_opnd, eflags_opnd, 0x702);

    /* 4. virtual registers */
    for (i = 0; i < STATIC_NUM; ++i) {
        if (BITS_ARE_SET(vreg_to_load, 1 << i)) {
            IR2_OPND vreg_opnd = ra_alloc_statics(i);
            la_ld_d(vreg_opnd, env_ir2_opnd,
                              lsenv_offset_of_vreg(lsenv, i));
        }
    }

    /* 3. XMM */
    tr_load_xmm_from_env(xmm_to_load);
    if (!option_enable_lasx) {
        tr_load_ymm_high_from_env(xmm_to_load);
    }

    /* 2. FPR (MMX) */
    IR2_OPND mode_fpu = ra_alloc_itemp();
    IR2_OPND label_fpu = ra_alloc_label();

    /* check current mode(mmx/fpu) */
    if (option_softfpu == 2) {
        la_ld_bu(mode_fpu, env_ir2_opnd, lsenv_offset_of_mode_fpu(lsenv));
        if (fpr_to_load == 0xff) {
            /* A signal restore must initialize MMX without selecting it. */
            la_xori(mode_fpu, mode_fpu, LATX_FPU_MODE_X87);
            la_beq(mode_fpu, zero_ir2_opnd, label_fpu);
        } else {
            la_bne(mode_fpu, zero_ir2_opnd, label_fpu);
        }
    }

    for (i = 0; i < 8; i++) {
        if (BITS_ARE_SET(fpr_to_load, 1 << i)) {
            IR2_OPND mmx_opnd = ra_alloc_mmx(i);

            la_fld_d(mmx_opnd, env_ir2_opnd,
                              lsenv_offset_of_mmx(lsenv, i));
        }
    }

    if (option_softfpu == 2) {
        la_label(label_fpu);
    }
    ra_free_temp(mode_fpu);

    /* enable fpu top mode */
    tr_fpu_enable_top_mode();
    /* this can fetch only top of translation time,
       not runtime
    append_ir2_opndi(mips_mttop, lsenv_get_top(lsenv));
    */
    tr_load_top_from_env();

    tr_load_gpr_from_env(gpr_to_load);

#ifdef CONFIG_LATX_IMM_REG
    /* clear imm reg, the helper do not save this reg */
    if (option_imm_reg)
        free_imm_reg_all();
#endif
}

#ifdef TARGET_X86_64
void tr_save_x64_8_registers_to_env(uint8 gpr_to_save, uint8 xmm_to_save)
{
    int i = 0;
    for (i = 0; i < 8; ++i) {
        if (BITS_ARE_SET(gpr_to_save, 1 << i)) {
            IR2_OPND gpr_opnd = ra_alloc_gpr(i + 8);
            la_st_d(gpr_opnd, env_ir2_opnd,
                              lsenv_offset_of_gpr(lsenv, i + 8));
        }
    }
    if (!option_enable_lasx) {
        tr_save_ymm_to_env((uint16_t)xmm_to_save << 8);
    } else {
        tr_save_xmm64_to_env(xmm_to_save);
    }
}

void tr_load_x64_8_registers_from_env(uint8 gpr_to_load, uint8 xmm_to_load)
{
    int i = 0;
    for (i = 0; i < 8; ++i) {
        if (BITS_ARE_SET(gpr_to_load, 1 << i)) {
            IR2_OPND gpr_opnd = ra_alloc_gpr(i + 8);
            la_ld_d(gpr_opnd, env_ir2_opnd,
                              lsenv_offset_of_gpr(lsenv, i + 8));
        }
    }
    tr_load_xmm64_from_env(xmm_to_load);
    if (!option_enable_lasx) {
        tr_load_ymm_high_from_env((uint16_t)xmm_to_load << 8);
    }
}
#endif

void tr_gen_call_to_helper(ADDR func_addr, enum aot_rel_kind REL_KIND)
{
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }
    aot_load_host_addr(func_addr_opnd, (ADDR)func_addr, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
}

void convert_fpregs_64_to_x80(void)
{
    int i;

    CPUX86State *env = (CPUX86State*)lsenv->cpu_state;
    float_status s = env->fp_status;

    for (i = 0; i < 8; i++) {
        FPReg *p = &(env->fpregs[i]);
        p->d = float64_to_floatx80((float64)p->d.low, &s);
    }
}

void convert_fpregs_x80_to_64(void)
{
    int i;

    CPUX86State *env = (CPUX86State*)lsenv->cpu_state;
    float_status s = env->fp_status;

    for (i = 0; i < 8; i++) {
        FPReg *p = &(env->fpregs[i]);
        p->d.low = (uint64_t)floatx80_to_float64(p->d, &s);
        p->d.high = 0;
    }
}

static void tr_gen_call_to_helper_prologue(int use_fp)
{
    tr_save_registers_to_env(0, FPR_USEDEF_TO_SAVE, XMM_USEDEF_TO_SAVE,
                             options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(GPR_USEDEF_TO_SAVE >> 8, XMM_USEDEF_TO_SAVE >> 8);
#endif
    if (use_fp) {
        IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();

        TranslationBlock *tb __attribute__((unused)) =
                (TranslationBlock *)lsenv->tr_data->curr_tb;
        aot_load_host_addr(func_addr_opnd, (ADDR)convert_fpregs_64_to_x80,
                LOAD_HELPER_CONVERT_FPREGS_64_TO_X80, 0);
        la_jirl(ra_ir2_opnd, func_addr_opnd, 0);


        aot_load_host_addr(func_addr_opnd, (ADDR)update_fp_status,
                LOAD_HELPER_UPDATE_FP_STATUS, 0);
        la_mov64(a0_ir2_opnd, env_ir2_opnd);
        la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
    }
}

static void tr_gen_call_to_helper_epilogue(int use_fp)
{
    if (use_fp) {
        IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
        TranslationBlock *tb __attribute__((unused)) = NULL;
        if (option_aot) {
            tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
        }
        aot_load_host_addr(func_addr_opnd, (ADDR)convert_fpregs_x80_to_64,
                LOAD_HELPER_CONVERT_FPREGS_X80_TO_64, 0);
        la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
    }

#ifdef TARGET_X86_64
    tr_load_x64_8_registers_from_env(GPR_USEDEF_TO_SAVE >> 8, XMM_USEDEF_TO_SAVE >> 8);
#endif
    tr_load_registers_from_env(0, FPR_USEDEF_TO_SAVE, XMM_USEDEF_TO_SAVE,
                               options_to_save());
}

/* helper with 1 default arg(CPUArchState*) */
void tr_gen_call_to_helper1(ADDR func, int use_fp, enum aot_rel_kind REL_KIND)
{
    /* aot relocation requires the tb struct */
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }

    /* prologue */
    tr_gen_call_to_helper_prologue(use_fp);

    /* load the helper addr */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);

    /* jmp and epilogue */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
    tr_gen_call_to_helper_epilogue(use_fp);
}

void tr_gen_call_to_helper2(ADDR func, IR2_OPND mem_opnd, int use_fp,
                            enum aot_rel_kind REL_KIND)
{
    /* aot relocation requires the tb struct */
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }

    /* prologue */
    tr_gen_call_to_helper_prologue(use_fp);

    /* load the helper addr */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);

    /* prologue, jmp and epilogue */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
    la_mov64(a1_ir2_opnd, mem_opnd);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
    tr_gen_call_to_helper_epilogue(use_fp);
}


#ifdef CONFIG_LATX_AVX_OPT
void tr_gen_call_to_helper_xgetbv(void)
{
    /* aot relocation requires the tb struct */
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }

    /* prologue */
    tr_gen_call_to_helper_prologue(0);

    /* load func_addr and jmp */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)helper_xgetbv,
            LOAD_HELPER_XGETBV, 0);
    /* prologue, jmp and epilogue */
    IR2_OPND eax_opnd = ra_alloc_gpr(eax_index);
    IR2_OPND ecx_opnd = ra_alloc_gpr(ecx_index);
    IR2_OPND edx_opnd = ra_alloc_gpr(edx_index);
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
    la_mov64(a1_ir2_opnd, ecx_opnd);

    /* load func_addr and jmp */
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);

    /* CAUTION: make sure prologue/epilogue not saving/restore GPRs0-7 */
    /* Because we need eax/edx values used for insns after epliogue */
    la_bstrpick_d(eax_opnd, a0_ir2_opnd, 31, 0);
    la_bstrpick_d(edx_opnd, a0_ir2_opnd, 63, 32);

    tr_gen_call_to_helper_epilogue(0);
}
#endif

static inline void helper_save_reg(IR2_OPND opnd)
{
    /* la_store_addrx(opnd, */
    /*    env_ir2_opnd, lsenv_offset_of_all_gpr(lsenv, ir2_opnd_base_reg_num(&opnd))); */
    la_st_d(opnd, env_ir2_opnd,
            lsenv_offset_of_all_gpr(lsenv, ir2_opnd_base_reg_num(&opnd)));
}

static inline void helper_restore_reg(IR2_OPND opnd)
{
    /* la_load_addrx(opnd, */
    /*    env_ir2_opnd, lsenv_offset_of_all_gpr(lsenv, ir2_opnd_base_reg_num(&opnd))); */
    la_ld_d(opnd, env_ir2_opnd,
            lsenv_offset_of_all_gpr(lsenv, ir2_opnd_base_reg_num(&opnd)));
}

void gen_test_page_flag(IR2_OPND mem_opnd, int mem_imm, uint32_t flag,
                        unsigned int mem_size)
{
#if TARGET_ABI_BITS == 32
    uint32_t required_flag = flag & PAGE_WRITE ? PAGE_WRITE : PAGE_READ;
#endif

    if (!option_mem_test) {
#if TARGET_ABI_BITS == 32
        TranslationBlock *current_tb;

        if (!option_minke_16k_page_check) {
            return;
        }
        current_tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
        if (!current_tb ||
            !latx_minke_16k_write_check_pc(current_tb->pc)) {
            return;
        }
        if (!(flag & PAGE_WRITE)) {
            return;
        }
#else
        return;
#endif
    }
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }

    IR2_OPND label_exit = ra_alloc_label();
    IR2_OPND label0 = ra_alloc_label();
    IR2_OPND label1 = ra_alloc_label();
    IR2_OPND label2 = ra_alloc_label();
    IR2_OPND label_fault = ra_alloc_label();
#if TARGET_ABI_BITS == 32
    IR2_OPND label_check_end = ra_alloc_label();
#endif
    bool need_restore0 = false;
    bool need_restore1 = false;
    bool need_restore2 = false;
    IR2_OPND itemp0 = ra_alloc_itemp();
    IR2_OPND itemp1 = ra_alloc_itemp();
    IR2_OPND itemp2 = ra_alloc_itemp();
    if (ir2_opnd_base_reg_num(&itemp0) == -1) {
       need_restore0 = true;
       itemp0 = a0_ir2_opnd;
       helper_save_reg(itemp0);
    }
    if (ir2_opnd_base_reg_num(&itemp1) == -1) {
       need_restore1 = true;
       itemp1 = a1_ir2_opnd;
       helper_save_reg(itemp1);
    }
    if (ir2_opnd_base_reg_num(&itemp2) == -1) {
       need_restore2 = true;
       itemp2 = a2_ir2_opnd;
       helper_save_reg(itemp2);
    }

    IR2_OPND mem_addr = ra_alloc_statics(S_UD1);
    la_addi_d(mem_addr, mem_opnd, mem_imm);
#if TARGET_ABI_BITS == 32
    if (qemu_host_page_size == LATX_HOST_16K_PAGE_SIZE &&
        (option_mem_test > 0 || option_minke_16k_page_check)) {
        /*
         * LATX_MT=1 checks a guest 4K page only when the surrounding host
         * 16K page has mixed permissions. LATX_MT=2 always checks the cached
         * guest-page flags. Both avoid the interval-tree walk while preserving
         * guest read and write permissions.
         */
        if (option_mem_test != 2) {
            /* Prove permission for this access before checking host mixing. */
            li_d(itemp0, (ADDR)latx_4k_page_flags);
            la_bstrpick_d(itemp1, mem_addr, TARGET_ABI_BITS - 1,
                          TARGET_PAGE_BITS);
            la_ldx_bu(itemp2, itemp0, itemp1);
            if (mem_size > 1) {
                la_addi_d(itemp1, mem_addr, mem_size - 1);
                la_bstrpick_d(itemp1, itemp1, TARGET_ABI_BITS - 1,
                              TARGET_PAGE_BITS);
                la_ldx_bu(itemp1, itemp0, itemp1);
                la_and(itemp0, itemp2, itemp1);
                la_andi(itemp0, itemp0, required_flag);
                la_bne(itemp0, zero_ir2_opnd, label_exit);

                /* Keep each endpoint's permission for the failed proof. */
                la_slli_d(itemp1, itemp1, 8);
                la_or(itemp2, itemp2, itemp1);
                la_andi(itemp1, itemp2, required_flag);
                la_bne(itemp1, zero_ir2_opnd, label_check_end);
            } else {
                la_andi(itemp1, itemp2, required_flag);
                la_bne(itemp1, zero_ir2_opnd, label_exit);
            }

            /*
             * A denied cached permission faults only on a mixed host page.
             * Unmixed pages retain the hardware permission check.
             */
            li_d(itemp0, (ADDR)latx_16k_page_mixed);
            la_bstrpick_d(itemp1, mem_addr, TARGET_ABI_BITS - 1,
                          LATX_HOST_16K_PAGE_BITS);
            la_ldx_bu(itemp1, itemp0, itemp1);
            la_andi(itemp1, itemp1, required_flag);
            if (mem_size > 1) {
                la_bne(itemp1, zero_ir2_opnd, label_fault);
                la_label(label_check_end);
                la_addi_d(mem_addr, mem_addr, mem_size - 1);
                la_andi(itemp1, itemp2, required_flag << 8);
                la_bne(itemp1, zero_ir2_opnd, label_exit);
                li_d(itemp0, (ADDR)latx_16k_page_mixed);
                la_bstrpick_d(itemp1, mem_addr, TARGET_ABI_BITS - 1,
                              LATX_HOST_16K_PAGE_BITS);
                la_ldx_bu(itemp1, itemp0, itemp1);
                la_andi(itemp1, itemp1, required_flag);
            }
            la_beq(itemp1, zero_ir2_opnd, label_exit);
            if (mem_size > 1) {
                /* The first inaccessible byte is in the final guest page. */
                la_bstrins_d(mem_addr, zero_ir2_opnd, TARGET_PAGE_BITS - 1, 0);
            }
        } else {
            li_d(itemp0, (ADDR)latx_4k_page_flags);
            la_bstrpick_d(itemp1, mem_addr, TARGET_ABI_BITS - 1,
                          TARGET_PAGE_BITS);
            la_ldx_bu(itemp1, itemp0, itemp1);
            la_andi(itemp1, itemp1, required_flag);
            la_bne(itemp1, zero_ir2_opnd,
                   mem_size > 1 ? label_check_end : label_exit);
            la_b(label_fault);
            if (mem_size > 1) {
                la_label(label_check_end);
                la_addi_d(mem_addr, mem_addr, mem_size - 1);
                li_d(itemp0, (ADDR)latx_4k_page_flags);
                la_bstrpick_d(itemp1, mem_addr, TARGET_ABI_BITS - 1,
                              TARGET_PAGE_BITS);
                la_ldx_bu(itemp1, itemp0, itemp1);
                la_andi(itemp1, itemp1, required_flag);
                la_bne(itemp1, zero_ir2_opnd, label_exit);
                la_bstrins_d(mem_addr, zero_ir2_opnd, TARGET_PAGE_BITS - 1, 0);
            }
        }
    } else
#endif
    {
        aot_load_host_addr(itemp0, (ADDR) (&pageflags_root),
                           LOAD_PAGEFLAGS_ROOT, 0);
        la_addi_d(itemp0, itemp0,
                 offsetof(IntervalTreeRoot, rb_root) +
                 offsetof(RBRoot, rb_node));
        la_ld_d(itemp0, itemp0, 0);
        la_beq(itemp0, zero_ir2_opnd, label_exit);

        la_label(label0);
        la_ld_d(itemp1, itemp0, 0x10);
        la_beq(itemp1, zero_ir2_opnd, label1);
        la_ld_d(itemp2, itemp1, 0x28);
        la_bltu(itemp2, mem_addr, label1);
        la_mov64(itemp0, itemp1);
        la_b(label0);

        la_label(label1);
        la_ld_d(itemp1, itemp0, 0x18);
        la_bltu(mem_addr, itemp1, label_exit);
        la_ld_d(itemp1, itemp0, 0x20);
        la_bgeu(itemp1, mem_addr, label2);
        la_ld_d(itemp0, itemp0, 0x8);
        la_beq(itemp0, zero_ir2_opnd, label_exit);
        la_ld_d(itemp1, itemp0, 0x28);
        la_bgeu(itemp1, mem_addr, label0);
        la_b(label_exit);

        la_label(label2);
        la_ld_w(itemp0, itemp0, 0x30);
        la_andi(itemp0, itemp0, flag & 0xff);
        la_bne(itemp0, zero_ir2_opnd, label_exit);
    }

    la_label(label_fault);
    IR2_OPND s_env = ra_alloc_statics(S_ENV);
#ifdef TARGET_X86_64
    la_st_d(mem_addr, s_env, offsetof(CPUX86State, cr[2]));
#else
    la_st_w(mem_addr, s_env, offsetof(CPUX86State, cr[2]));
#endif
    if (need_restore1) {
        helper_restore_reg(itemp1);
    }
    /* Raise a SIGSEGV. */
    if (flag & PAGE_WRITE) {
        la_st_w(a1_ir2_opnd, zero_ir2_opnd, 0);
    } else {
        la_ld_w(a1_ir2_opnd, zero_ir2_opnd, 0);
    }
    la_code_align(4, 0x03400000);
    la_label(label_exit);

    if (need_restore0) {
        helper_restore_reg(itemp0);
    } else {
        ra_free_temp(itemp0);
    }
    if (need_restore1) {
        helper_restore_reg(itemp1);
    } else {
        ra_free_temp(itemp1);
    }
    if (need_restore2) {
        helper_restore_reg(itemp2);
    } else {
        ra_free_temp(itemp2);
    }
}

void tr_gen_call_to_helper_vfll(ADDR func, IR2_OPND arg1, IR2_OPND arg2,
        int use_fp, enum aot_rel_kind REL_KIND)
{
    /* aot relocation requires the tb struct */
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }
    helper_save_reg(arg1);
    helper_save_reg(arg2);
    /* prologue */
    tr_gen_call_to_helper_prologue(use_fp);
    helper_restore_reg(arg1);
    helper_restore_reg(arg2);
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
    la_mov64(a1_ir2_opnd, arg1);
    la_mov64(a2_ir2_opnd, arg2);

    /* load the helper addr */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);

    tr_gen_call_to_helper_epilogue(use_fp);
}

void tr_gen_call_to_helper_cvttpd2pi(ADDR func, int dest_xmm_num, int src_xmm_num,
        enum aot_rel_kind REL_KIND)
{
    /* prologue */
    tr_save_registers_to_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(0xff, 0xff);
#endif

    /* set arguments */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
#ifndef TARGET_X86_64
    la_addi_d(a1_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_mmx(lsenv, dest_xmm_num));
    la_addi_d(a2_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, src_xmm_num));
#else
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    la_addi_d(a1_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_mmx(lsenv, dest_xmm_num) - 0x7f0);
    la_addi_d(a2_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, src_xmm_num) - 0x7f0);
    ra_free_temp(tmp_env_opnd);
#endif

    /* load func_addr and jmp */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);

    /* prologue, jmp and epilogue */
    tr_load_registers_from_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_load_x64_8_registers_from_env(0xff, 0xff);
#endif

}

void tr_gen_call_to_helper_pcmpxstrx(ADDR func, int dest_xmm_num, int src_xmm_num, int ctrl,
        enum aot_rel_kind REL_KIND)
{
    /* prologue */
    tr_save_registers_to_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(0xff, 0xff);
#endif

    /* set arguments */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
#ifndef TARGET_X86_64
    la_addi_d(a1_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, dest_xmm_num));
    la_addi_d(a2_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, src_xmm_num));
#else
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    la_addi_d(a1_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, dest_xmm_num) - 0x7f0);
    la_addi_d(a2_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, src_xmm_num) - 0x7f0);
    ra_free_temp(tmp_env_opnd);
#endif
    li_d(a3_ir2_opnd, ctrl);

    /* load func_addr and jmp */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);

    /* prologue, jmp and epilogue */
    tr_load_registers_from_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_load_x64_8_registers_from_env(0xff, 0xff);
#endif
}

void tr_gen_call_to_helper_pclmulqdq(ADDR func, int  d, int s1, int s2, int ctrl,int use_fp,
        enum aot_rel_kind REL_KIND)
{
    /* aot relocation requires the tb struct */
    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }

    /* prologue */
    tr_gen_call_to_helper_prologue(use_fp);

    /* set arguments */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
#ifndef TARGET_X86_64
    la_addi_d(a1_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, d));
    la_addi_d(a2_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, s1));
    la_addi_d(a3_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, s2));
#else
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    la_addi_d(a1_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, d) - 0x7f0);
    la_addi_d(a2_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, s1) - 0x7f0);
    la_addi_d(a3_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, s2) - 0x7f0);
    ra_free_temp(tmp_env_opnd);
#endif
    li_d(a4_ir2_opnd, ctrl);

    /* load func_addr and jmp */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);

    tr_gen_call_to_helper_epilogue(use_fp);
}

void tr_gen_call_to_helper_aes(ADDR func, int dest_xmm_num, int src1_xmm_num, int src2_xmm_num,
        enum aot_rel_kind REL_KIND)
{
    /* prologue */
    tr_save_registers_to_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_save_x64_8_registers_to_env(0xff, 0xff);
#endif
    /* set arguments */
    la_mov64(a0_ir2_opnd, env_ir2_opnd);
#ifndef TARGET_X86_64
    la_addi_d(a1_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, dest_xmm_num));
    la_addi_d(a2_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, src1_xmm_num));
    la_addi_d(a3_ir2_opnd, env_ir2_opnd,
                    lsenv_offset_of_xmm(lsenv, src2_xmm_num));
#else
    IR2_OPND tmp_env_opnd = ra_alloc_itemp();
    la_addi_d(tmp_env_opnd, env_ir2_opnd, 0x7f0);
    la_addi_d(a1_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, dest_xmm_num) - 0x7f0);
    la_addi_d(a2_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, src1_xmm_num) - 0x7f0);
    la_addi_d(a3_ir2_opnd, tmp_env_opnd,
                    lsenv_offset_of_xmm(lsenv, src2_xmm_num) - 0x7f0);
    ra_free_temp(tmp_env_opnd);
#endif
    /* load func_addr and jmp */
    IR2_OPND func_addr_opnd = ra_alloc_dbt_arg2();
    aot_load_host_addr(func_addr_opnd, (ADDR)func, REL_KIND, 0);
    la_jirl(ra_ir2_opnd, func_addr_opnd, 0);
    /* prologue, jmp and epilogue */
    tr_load_registers_from_env(0xff, FPR_USEDEF_TO_SAVE, 0xff, options_to_save());
#ifdef TARGET_X86_64
    tr_load_x64_8_registers_from_env(0xff, 0xff);
#endif
}

IR2_OPND tr_lat_spin_lock(IR2_OPND mem_addr, int imm)
{
    IR2_OPND label_lat_lock = ra_alloc_label();
    IR2_OPND label_locked= ra_alloc_label();
    IR2_OPND lat_lock_addr = ra_alloc_itemp();
    IR2_OPND lat_lock_val= ra_alloc_itemp();
    IR2_OPND cpu_index = ra_alloc_itemp();
    /*compute lat_lock offset by add (mem_addr+imm)[9:6]*/
    la_addi_w(lat_lock_addr, mem_addr, imm);
    la_bstrpick_d(lat_lock_val, lat_lock_addr, 9, 6);
    la_slli_w(lat_lock_val, lat_lock_val, 6);

    TranslationBlock *tb __attribute__((unused)) = NULL;
    if (option_aot) {
        tb = (TranslationBlock *)lsenv->tr_data->curr_tb;
    }
    aot_load_host_addr(lat_lock_addr, (ADDR)lat_lock,
        LOAD_HOST_LATLOCK, 0);
    la_add_d(lat_lock_addr, lat_lock_addr, lat_lock_val);

    la_ld_w(cpu_index, env_ir2_opnd,
                      lsenv_offset_of_cpu_index(lsenv));
    la_addi_w(cpu_index, cpu_index, 1);
    //spin lock
    la_label(label_lat_lock);
    la_ll_w(lat_lock_val, lat_lock_addr, 0);
    la_bne(lat_lock_val, zero_ir2_opnd, label_locked);
    la_or(lat_lock_val, lat_lock_val, cpu_index);
    la_label(label_locked);
    la_bne(lat_lock_val, cpu_index, label_lat_lock);
    la_sc_w(lat_lock_val, lat_lock_addr, 0);
    la_beq(lat_lock_val, zero_ir2_opnd, label_lat_lock);

    ra_free_temp(cpu_index);
    ra_free_temp(lat_lock_val);

	return lat_lock_addr;
}

void tr_lat_spin_unlock(IR2_OPND lat_lock_addr)
{
    la_dbar(0);
    la_st_w(zero_ir2_opnd, lat_lock_addr, 0);
    ra_free_temp(lat_lock_addr);
}

/* Restore CPUX86State from CPU.
 *
 * The guest cpu state is partially saved in TB before calling the
 * smc_store_helper to reduce overhead. When the SMC operation
 * modifies the current executing TB, it should invalidate this TB
 * and exit cpu loop immediately. Here we should restore the guest
 * cpu state completely from real hardware context.
 *
 * GPR      already saved
 * FPR      not saved
 * XMM      partially saved (for smc_store_helper_vst_x4)
 * EFLAGS   already saved
 * FTOP     already saved
 */
void smc_store_helper_restore_cpu_state(void *_env)
{
    CPUX86State *env = _env;
    int i, nb_xmm_regs;
#ifdef TARGET_X86_64
    nb_xmm_regs = 16;
#else
    nb_xmm_regs = 8;
#endif

    for (i = 0; i < 8; i++) {
        __fst64_native_freg(&(env->fpregs[i].mmx.MMX_Q(0)), i);
    }

    for (i = 0; i < nb_xmm_regs; i++) {
        if (option_enable_lasx) {
            __vst256_native_vreg(&(env->xmm_regs[i].ZMM_Q(0)), i);
        } else {
            __vst128_native_vreg(&(env->xmm_regs[i].ZMM_Q(0)), i);
        }
    }
}
