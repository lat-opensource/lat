/*
 * SPDX-FileCopyrightText: 2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "qemu/osdep.h"
#include "capstone_git.h"
#include "target/i386/latx/ir1/ir1-decode.h"

csh handle[2];

static unsigned int checked;
static unsigned int failures;

static void mismatch(const uint8_t *code, const char *field,
                     int64_t actual, int64_t expected)
{
    static unsigned int shown[256];
    unsigned int opcode =
        code[0] >= 0x40 && code[0] <= 0x4f ? code[1] : code[0];
    failures++;
    if (shown[opcode]++ < 3) {
        fprintf(stderr, "%s: got 0x%" PRIx64 " expected 0x%" PRIx64 " bytes:",
                field, (uint64_t)actual, (uint64_t)expected);
        for (int i = 0; i < 15; i++) {
            fprintf(stderr, " %02x", code[i]);
        }
        fprintf(stderr, "\n");
    }
}

#define SAME(field) do { \
    if (fast.field != full->field) { \
        mismatch(code, #field, fast.field, full->field); \
    } \
} while (0)

static void compare(const uint8_t *code, uint64_t address)
{
    struct la_dt_insn fast = { 0 }, decoded = { 0 }, *full = NULL;
    if (!ir1_hot_decode(code, address, 0, &fast, 1)) {
        return;
    }
    checked++;
    int count = gitcapstone_get(code, 15, address, 1, &full, 0, &decoded, 1);
    if (count != 1 || !full) {
        mismatch(code, "valid instruction", 1, 0);
        return;
    }
    SAME(id);
    SAME(size);
    SAME(address);
    SAME(x86.addr_size);
    SAME(x86.rex);
    SAME(x86.modrm);
    SAME(x86.op_count);
    SAME(x86.avx_cc);
    for (int i = 0; i < 4; i++) {
        SAME(x86.prefix[i]);
        SAME(x86.opcode[i]);
    }
    for (int i = 0; i < fast.size; i++) {
        SAME(bytes[i]);
    }
    for (int i = 0; i < fast.x86.op_count; i++) {
        SAME(x86.operands[i].type);
        SAME(x86.operands[i].size);
        SAME(x86.operands[i].access);
        SAME(x86.operands[i].avx_bcast);
        SAME(x86.operands[i].avx_zero_opmask);
        switch (fast.x86.operands[i].type) {
        case dt_X86_OP_REG:
            SAME(x86.operands[i].reg);
            break;
        case dt_X86_OP_IMM:
            SAME(x86.operands[i].imm);
            break;
        case dt_X86_OP_MEM:
            SAME(x86.operands[i].mem.segment);
            SAME(x86.operands[i].mem.default_segment);
            SAME(x86.operands[i].mem.base);
            SAME(x86.operands[i].mem.index);
            SAME(x86.operands[i].mem.scale);
            SAME(x86.operands[i].mem.disp);
            break;
        default:
            g_assert_not_reached();
        }
    }
}

static void test_cache(void)
{
    uint8_t code[15] = { 0x0f, 0xaf, 0xc1 }; /* imul eax, ecx */
    struct la_dt_insn decoded = { 0 }, output[2] = { 0 }, *full;
    g_assert_cmpint(gitcapstone_get(code, 15, 0x1000, 1, &full,
                                   0, &decoded, 1), ==, 1);
    ir1_decode_template_insert(code, 15, 1, full);
    g_assert_true(ir1_decode_template_lookup(code, 15, 0x2000, 1,
                                             output, 1) == &output[1]);
    decoded.address = 0x2000;
    g_assert_cmpmem(&decoded, sizeof(decoded), &output[1], sizeof(output[1]));
    code[3] = 0xff; /* bytes beyond the instruction must not affect the key */
    g_assert_nonnull(ir1_decode_template_lookup(
        code, 15, 0x3000, 0, output, 1));
    g_assert_null(ir1_decode_template_lookup(code, 2, 0x3000, 0, output, 1));
    g_assert_null(ir1_decode_template_lookup(code, 15, 0x3000, 0, output, 0));
    g_assert_null(ir1_decode_template_lookup(code, 15, 0x3000, 0, NULL, 1));
    code[2] ^= 1;
    g_assert_null(ir1_decode_template_lookup(code, 15, 0x3000, 0, output, 1));
    decoded.x86.operands[0].type = dt_X86_OP_IMM;
    g_assert_false(ir1_decode_template_is_address_independent(&decoded));
    decoded.x86.operands[0].type = dt_X86_OP_MEM;
    decoded.x86.operands[0].mem.base = dt_X86_REG_RIP;
    g_assert_false(ir1_decode_template_is_address_independent(&decoded));
}

static void test_modes(void)
{
    /* The same bytes are DEC EAX in 32-bit mode and IMUL RAX, RCX in 64-bit. */
    uint8_t code[15] = { 0x48, 0x0f, 0xaf, 0xc1 };
    struct la_dt_insn decoded[2] = { 0 }, output = { 0 }, *full;
    for (int mode = 0; mode < 2; mode++) {
        g_assert_cmpint(gitcapstone_get(code, 15, 0x1000, 1, &full,
            0, &decoded[mode], mode), ==, 1);
        ir1_decode_template_insert(code, 15, mode, full);
    }
    g_assert_cmpuint(decoded[0].size, ==, 1);
    g_assert_cmpuint(decoded[1].size, ==, 4);
    for (int mode = 0; mode < 2; mode++) {
        g_assert_nonnull(ir1_decode_template_lookup(code, 15, 0x2000,
            0, &output, mode));
        decoded[mode].address = 0x2000;
        g_assert_cmpmem(&decoded[mode], sizeof(output), &output, sizeof(output));
    }
}

static void test_collision(void)
{
    uint8_t a[15] = { 0x0f, 0x1f, 0x84, 0, 0x11, 0x22, 0x33, 0x44 };
    uint8_t b[15];
    struct la_dt_insn decoded = { 0 }, output = { 0 }, *full;
    memcpy(b, a, sizeof(b));
    b[7] ^= 1;
    g_assert_cmpuint(ir1_decode_template_hash(a, 4, 1), ==,
                     ir1_decode_template_hash(b, 4, 1));
    g_assert_cmpint(gitcapstone_get(a, 15, 0, 1, &full,
                                   0, &decoded, 1), ==, 1);
    ir1_decode_template_insert(a, 15, 1, full);
    g_assert_cmpint(gitcapstone_get(b, 15, 0, 1, &full,
                                   0, &decoded, 1), ==, 1);
    ir1_decode_template_insert(b, 15, 1, full);
    g_assert_null(ir1_decode_template_lookup(a, 15, 0, 0, &output, 1));
    g_assert_nonnull(ir1_decode_template_lookup(b, 15, 0, 0, &output, 1));
    g_assert_cmpmem(&decoded, sizeof(decoded), &output, sizeof(output));
}

static gpointer cache_worker(gpointer opaque)
{
    const struct la_dt_insn *decoded = opaque;
    struct la_dt_insn output = { 0 };
    g_assert_null(ir1_decode_templates);
    g_assert_null(ir1_decode_template_valid);
    ir1_decode_template_insert(decoded->bytes, 15, 1, decoded);
    g_assert_nonnull(ir1_decode_template_lookup(decoded->bytes, 15,
        decoded->address, 0, &output, 1));
    g_assert_cmpmem(decoded, sizeof(*decoded), &output, sizeof(output));
    /* Both GPrivate owners release their storage when the thread exits. */
    return NULL;
}

static void test_threads(void)
{
    uint8_t code[15] = { 0x0f, 0xaf, 0xc1 };
    struct la_dt_insn decoded = { 0 }, *full;
    g_assert_cmpint(gitcapstone_get(code, 15, 0x1000, 1, &full,
                                   0, &decoded, 1), ==, 1);
    for (int i = 0; i < 32; i++) {
        GThread *worker = g_thread_new("decode-cache", cache_worker, &decoded);
        g_thread_join(worker);
    }
}

static void test_vmovq_disp8(void)
{
    /* EVEX VMOVQ [rax + disp8 * 8], xmm2 */
    const int8_t offsets[] = { -1, 2 };

    for (size_t i = 0; i < G_N_ELEMENTS(offsets); i++) {
        uint8_t code[] = { 0x62, 0xf1, 0xfd, 0x08, 0x7e, 0x50, offsets[i] };
        struct la_dt_insn decoded = { 0 }, *full = NULL;

        g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full, 0,
                                       &decoded, 1), ==, 1);
        g_assert_nonnull(full);
        g_assert_cmpuint(full->id, ==, dt_X86_INS_VMOVQ);
        const dt_cs_x86_op *mem = &full->x86.operands[0];
        g_assert_cmpuint(mem->type, ==, dt_X86_OP_MEM);
        g_assert_cmpuint(mem->size, ==, 8);
        g_assert_cmpint(mem->mem.disp, ==, offsets[i] * 8);
    }
}

static void test_mmx_move_id(void)
{
    for (int store = 0; store <= 1; store++) {
        for (int reg = 0; reg <= 1; reg++) {
            uint8_t code[] = { 0x48, 0x0f, store ? 0x7e : 0x6e,
                               reg ? 0xc8 : 0x08 };
            for (int no_rex = 0; no_rex <= 1; no_rex++) {
                struct la_dt_insn decoded = { 0 }, *full = NULL;
                int count = gitcapstone_get(code + no_rex, sizeof(code) - no_rex,
                                            0, 1, &full, 0, &decoded, 1);
                g_assert_cmpint(count, ==, 1);
                g_assert_nonnull(full);
                g_assert_cmpuint(full->id, ==,
                                 no_rex ? dt_X86_INS_MOVD : dt_X86_INS_MOVQ);
                g_assert_cmpuint(full->x86.operands[store ? 0 : 1].size, ==,
                                 no_rex ? 4 : 8);
            }
        }
    }
}

static void test_vex_packed_wig(void)
{
    /* VEX.W is ignored for VPHSUBD and VPACKUSDW. */
    static const struct {
        uint8_t opcode;
        unsigned id;
    } cases[] = {
        { 0x06, dt_X86_INS_VPHSUBD },
        { 0x2b, dt_X86_INS_VPACKUSDW },
    };

    /* Both W values for XMM and YMM, with xmm2/ymm2 as source. */
    const uint8_t prefixes[] = { 0x69, 0xe9, 0x6d, 0xed };

    for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        for (size_t j = 0; j < G_N_ELEMENTS(prefixes); j++) {
            uint8_t vex = prefixes[j];
            bool wide = vex & 4;
            unsigned first = wide ? dt_X86_REG_YMM0 : dt_X86_REG_XMM0;

            for (int mode = 0; mode <= 1; mode++) {
                for (int mem = 0; mem <= 1; mem++) {
                    uint8_t code[] = { 0xc4, 0xe2, vex, cases[i].opcode,
                                       mem ? 0x01 : 0xc1 };
                    struct la_dt_insn decoded = { 0 }, *full = NULL;
                    int count = gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                                0, &decoded, mode);

                    g_assert_cmpint(count, ==, 1);
                    g_assert_nonnull(full);
                    g_assert_cmpuint(full->id, ==, cases[i].id);
                    g_assert_cmpuint(full->x86.op_count, ==, 3);
                    const dt_cs_x86_op *op = full->x86.operands;
                    g_assert_cmpuint(op[0].reg, ==, first);
                    g_assert_cmpuint(op[1].reg, ==, first + 2);
                    g_assert_cmpuint(op[2].size, ==, wide ? 32 : 16);
                    if (mem) {
                        g_assert_cmpuint(op[2].type, ==, dt_X86_OP_MEM);
                        g_assert_cmpuint(op[2].mem.base, ==,
                                         mode ? dt_X86_REG_RCX : dt_X86_REG_ECX);
                    } else {
                        g_assert_cmpuint(op[2].type, ==, dt_X86_OP_REG);
                        g_assert_cmpuint(op[2].reg, ==, first + 1);
                    }
                }
            }
        }
    }
}

static void test_avx2_gather_registers(void)
{
    /* Start with VPGATHERDD xmm1, [eax + xmm2], xmm3. */
    static const struct {
        uint8_t vex2, vex3, opcode, sib;
        bool valid[2]; /* i386, x86_64 */
    } cases[] = {
        { 0xe2, 0x61, 0x90, 0x10, { true, true } },  /* index 2 */
        { 0xe2, 0x61, 0x90, 0x20, { true, true } },  /* index 4 is valid */
        { 0xe2, 0x61, 0x90, 0x08, { false, false } }, /* destination == index */
        { 0xe2, 0x61, 0x90, 0x18, { false, false } }, /* mask == index */
        { 0xe2, 0x71, 0x90, 0x10, { false, false } }, /* destination == mask */
        { 0xe2, 0x65, 0x91, 0x08, { false, false } }, /* xmm1 and ymm1 alias */
        /* Mask 9 aliases destination 1 only in i386 mode. */
        { 0xe2, 0x31, 0x90, 0x10, { false, true } },
        { 0x62, 0x61, 0x90, 0x08, { false, true } },  /* dest 9, index 1 */
        { 0x22, 0x61, 0x90, 0x08, { false, false } }, /* dest == index == 9 */
    };

    for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        uint8_t code[] = { 0xc4, cases[i].vex2, cases[i].vex3,
                           cases[i].opcode, 0x0c, cases[i].sib };
        /* In i386 mode the high-register encodings start with LES. */
        int first_mode = cases[i].vex2 == 0xe2 ? 0 : 1;

        for (int mode = first_mode; mode <= 1; mode++) {
            struct la_dt_insn decoded = { 0 }, *full = NULL;
            int count = gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                        0, &decoded, mode);

            g_assert_cmpint(count, ==, cases[i].valid[mode]);
            if (cases[i].valid[mode]) {
                g_assert_nonnull(full);
                g_assert_cmpuint(full->id, ==, dt_X86_INS_VPGATHERDD);
                g_assert_cmpuint(full->x86.operands[1].mem.index, ==,
                                 dt_X86_REG_XMM0 + (cases[i].sib >> 3));
            }
        }
    }
}

static void test_vector_gpr_width(void)
{
    /* W=1 selects the qword forms only in 64-bit mode. */
    static const struct {
        uint8_t code[15];
        uint8_t size;
        uint8_t memory_operand;
        unsigned id32;
        unsigned id64;
    } cases[] = {
        { { 0xc4, 0xe3, 0xf9, 0x16, 0x00, 0x01 }, 6, 0,
          dt_X86_INS_VPEXTRD, dt_X86_INS_VPEXTRQ },
        { { 0xc4, 0xe3, 0xf9, 0x22, 0x00, 0x01 }, 6, 2,
          dt_X86_INS_VPINSRD, dt_X86_INS_VPINSRQ },
        { { 0x62, 0xf3, 0xfd, 0x08, 0x16, 0x00, 0x01 }, 7, 0,
          dt_X86_INS_VPEXTRD, dt_X86_INS_VPEXTRQ },
        { { 0x62, 0xf3, 0xfd, 0x08, 0x22, 0x00, 0x01 }, 7, 2,
          dt_X86_INS_VPINSRD, dt_X86_INS_VPINSRQ },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        for (int mode = 0; mode <= 1; mode++) {
            struct la_dt_insn decoded = { 0 }, *full = NULL;
            int count = gitcapstone_get(cases[i].code, cases[i].size, 0, 1,
                                        &full, 0, &decoded, mode);
            g_assert_cmpint(count, ==, 1);
            g_assert_nonnull(full);
            g_assert_cmpuint(full->id, ==, mode ? cases[i].id64 : cases[i].id32);
            const dt_cs_x86_op *operand =
                &full->x86.operands[cases[i].memory_operand];
            g_assert_cmpuint(operand->type, ==, dt_X86_OP_MEM);
            g_assert_cmpuint(operand->size, ==, mode ? 8 : 4);
        }
    }
}

static void test_blend_mask_reg(void)
{
    for (int mode = 0; mode <= 1; mode++) {
        for (int wide = 0; wide <= 1; wide++) {
            uint8_t code[] = { 0xc4, 0xe3, wide ? 0x4d : 0x49, 0x4a, 0x10, 0 };
            for (unsigned index = 0; index < 16; index++) {
                code[5] = (index << 4) | 0xf;
                struct la_dt_insn decoded = { 0 }, *full = NULL;
                g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1,
                                               &full, 0, &decoded, mode), ==, 1);
                g_assert_nonnull(full);
                g_assert_cmpuint(full->x86.op_count, ==, 4);
                g_assert_cmpuint(full->x86.operands[3].type, ==, dt_X86_OP_REG);
                unsigned first = wide ? dt_X86_REG_YMM0 : dt_X86_REG_XMM0;
                g_assert_cmpuint(full->x86.operands[3].reg, ==,
                                 first + (mode ? index : index % 8));
            }
        }
    }
}

static void test_scalar_double_mem(void)
{
    /* Intel syntax: COMISD/UCOMISD xmm0, [eax/rax] and MOVQ [eax/rax], xmm0. */
    const uint8_t opcodes[] = { 0x2f, 0x2e, 0xd6 };
    for (int mode = 0; mode <= 1; mode++) {
        for (size_t i = 0; i < G_N_ELEMENTS(opcodes); i++) {
            uint8_t code[] = { 0x66, 0x0f, opcodes[i], 0x00 };
            struct la_dt_insn decoded = { 0 }, *full = NULL;
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full, 0,
                                           &decoded, mode), ==, 1);
            g_assert_nonnull(full);
            const dt_cs_x86_op *mem =
                &full->x86.operands[opcodes[i] == 0xd6 ? 0 : 1];
            g_assert_cmpuint(mem->type, ==, dt_X86_OP_MEM);
            g_assert_cmpuint(mem->size, ==, 8);
        }
    }
}

static void check_count_branch(void)
{
    static const struct {
        uint8_t code[15];
        uint8_t size;
        uint8_t mode64;
        unsigned id;
    } cases[] = {
        { { 0x67, 0x48, 0xe3, 0x07 }, 4, 1, dt_X86_INS_JECXZ },
        { { 0x66, 0x67, 0x47, 0xe3, 0x07 }, 5, 1, dt_X86_INS_JECXZ },
        { { 0x48, 0xe3, 0x07 }, 3, 1, dt_X86_INS_JRCXZ },
        { { 0x67, 0xe3, 0x07 }, 3, 0, dt_X86_INS_JCXZ },
        { { 0xe3, 0x07 }, 2, 0, dt_X86_INS_JECXZ },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        struct la_dt_insn decoded = { 0 }, *full = NULL;
        int count = gitcapstone_get(cases[i].code, cases[i].size, 0x1000, 1,
                                    &full, 0, &decoded, cases[i].mode64);
        g_assert_cmpint(count, ==, 1);
        g_assert_nonnull(full);
        g_assert_cmpuint(full->id, ==, cases[i].id);
        g_assert_cmpuint(full->x86.operands[0].imm, ==, 0x1000 + cases[i].size + 7);
    }
}

static void check_pause_with_rex(void)
{
    uint8_t bytes[] = { 0xf3, 0x47, 0x90 };
    struct la_dt_insn decoded = {0}, *full = NULL;
    g_assert_cmpint(gitcapstone_get(bytes, sizeof(bytes), 0, 1, &full,
                                    0, &decoded, 1), ==, 1);
    g_assert_cmpuint(full->id, ==, dt_X86_INS_PAUSE);
    g_assert_cmpint(gitcapstone_get(bytes + 1, 2, 0, 1, &full,
                                    0, &decoded, 1), ==, 1);
    g_assert_cmpuint(full->id, ==, dt_X86_INS_XCHG);
    bytes[1] = 0x49;
    g_assert_cmpint(gitcapstone_get(bytes, sizeof(bytes), 0, 1, &full,
                                    0, &decoded, 1), ==, 1);
    g_assert_cmpuint(full->id, ==, dt_X86_INS_PAUSE);
}

static void check_ud1_length(void)
{
    const uint8_t reg[] = { 0x0f, 0xb9, 0xce };
    const uint8_t mem[] = { 0x0f, 0xb9, 0x84, 0x24, 4, 0, 0, 0 };
    for (int mode = 0; mode <= 1; mode++) {
        struct la_dt_insn decoded = {0}, *full = NULL;
        g_assert_cmpint(gitcapstone_get(reg, sizeof(reg), 0, 1,
                                        &full, 0, &decoded, mode), ==, 1);
        g_assert_cmpuint(full->size, ==, sizeof(reg));
        g_assert_cmpint(gitcapstone_get(mem, sizeof(mem), 0, 1,
                                        &full, 0, &decoded, mode), ==, 1);
        g_assert_cmpuint(full->id, ==, dt_X86_INS_UD1);
        g_assert_cmpuint(full->size, ==, sizeof(mem));
        g_assert_cmpint(gitcapstone_get(mem, sizeof(mem) - 1, 0, 1,
                                        &full, 0, &decoded, mode), ==, 0);
    }
}

static void check_segment_prefix_order(void)
{
    const uint8_t code[] = { 0x64, 0x2e, 0x8b, 0x06 };
    for (int mode = 0; mode <= 1; mode++) {
        struct la_dt_insn decoded = {0}, *full = NULL;
        g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1,
                                        &full, 0, &decoded, mode), ==, 1);
        g_assert_cmpuint(full->x86.prefix[1], ==, 0x2e);
        g_assert_cmpuint(full->x86.operands[1].mem.segment, ==,
                         mode ? dt_X86_REG_FS : dt_X86_REG_CS);
    }
}

static void check_return_immediate_size(void)
{
    /* REX.W must not extend the immediate into the next instruction. */
    uint8_t code[] = {0x66, 0x48, 0xc2, 8, 0, 0x90, 0x90};
    for (size_t length = 5; length <= sizeof(code); length += 2) {
        struct la_dt_insn decoded = {0}, *full = NULL;
        g_assert_cmpint(gitcapstone_get(code, length, 0, 1, &full,
                                        0, &decoded, 1), ==, 1);
        g_assert_cmpuint(full->id, ==, dt_X86_INS_RET);
        g_assert_cmpuint(full->size, ==, 5);
        g_assert_cmpint(full->x86.operands[0].imm, ==, 8);
    }
}

static void check_near_branch_width(void)
{
    uint8_t code[] = { 0x66, 0x0f, 0x80, 0, 0, 0, 0 };
    for (int mode = 0; mode <= 1; mode++) {
        for (int condition = 0; condition < 16; condition++) {
            struct la_dt_insn decoded = {0}, *full = NULL;
            code[2] = 0x80 + condition;
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                            0, &decoded, mode), ==, 1);
            g_assert_cmpuint(full->size, ==, mode ? 7 : 5);
        }
    }
    const uint8_t near[] = {0x66, 0xf2, 0x0f, 0x84, 0x01, 0, 0, 0};
    cs_insn *branch;
    g_assert_cmpuint(cs_disasm(handle[1], near, sizeof(near), 0, 1, &branch), ==, 1);
    g_assert_cmpuint(branch->size, ==, sizeof(near));
    g_assert_cmpint(branch->detail->x86.operands[0].imm, ==, 9);
    cs_free(branch, 1);
}

static void check_mov_segment(void)
{
    for (int mode = 0; mode <= 1; mode++) {
        struct la_dt_insn decoded = { 0 }, *full = NULL;
        uint8_t code[] = { 0x8e, 0xc8 }; /* MOV CS, AX */
        g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                       0, &decoded, mode), ==, 0);
        code[0] = 0x8c; /* Reading CS is valid. */
        g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                       0, &decoded, mode), ==, 1);
    }
}

static void check_hle_lock(void)
{
    const uint8_t codes[][5] = {
        { 0xf2, 0xf0, 0x01, 0x08 }, { 0xf0, 0xf2, 0x01, 0x08 },
        { 0xf3, 0xf0, 0x01, 0x08 }, { 0xf0, 0xf3, 0x01, 0x08 },
        { 0xf0, 0xf3, 0xf2, 0x01, 0x08 },
    };
    for (int mode = 0; mode <= 1; mode++) {
        for (size_t i = 0; i < G_N_ELEMENTS(codes); i++) {
            struct la_dt_insn decoded = {0}, *full = NULL;
            size_t size = codes[i][4] ? 5 : 4;
            g_assert_cmpint(gitcapstone_get(codes[i], size, 0, 1, &full,
                                            0, &decoded, mode), ==, 1);
            g_assert_cmpuint(full->id, ==, dt_X86_INS_ADD);
            g_assert_cmpuint(full->size, ==, size);
            g_assert_cmpuint(full->x86.prefix[0], ==, 0xf0);
        }
    }
}

static void check_lock_destination(void)
{
    const uint8_t arithmetic[] = {0x01, 0x09, 0x11, 0x19, 0x21, 0x29, 0x31};
    for (int mode = 0; mode <= 1; mode++) {
        for (size_t i = 0; i < G_N_ELEMENTS(arithmetic); i++) {
            uint8_t code[] = {0xf0, arithmetic[i], 0x08};
            struct la_dt_insn decoded = {0}, *full = NULL;
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                            0, &decoded, mode), ==, 1);
            code[1] |= 2; /* Opposite direction, with a register destination. */
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                            0, &decoded, mode), ==, 0);
        }
    }
    /* A trailing repeat prefix cannot hide LOCK on a register destination. */
    for (int mode = 0; mode <= 1; mode++) {
        uint8_t code[] = {0xf0, 0xf2, 0x01, 0xc8};
        struct la_dt_insn decoded = {0}, *full = NULL;
        for (int repeat = 0xf2; repeat <= 0xf3; repeat++) {
            code[1] = repeat;
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                            0, &decoded, mode), ==, 0);
        }
    }
}

static void check_cmpxchg16b_lock(void)
{
    const uint8_t prefixes[][2] = {
        {0xf0, 0xf2}, {0xf2, 0xf0}, {0xf0, 0xf3}, {0xf3, 0xf0},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(prefixes); ++i) {
        uint8_t code[] = {prefixes[i][0], prefixes[i][1], 0x48, 0x0f, 0xc7, 0x08};
        struct la_dt_insn decoded = {0}, *full = NULL;
        g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                        0, &decoded, 1), ==, 1);
        g_assert_cmpuint(full->id, ==, dt_X86_INS_CMPXCHG16B);
        g_assert_cmpuint(full->size, ==, sizeof(code));
        g_assert_cmpuint(full->x86.prefix[0], ==, X86_PREFIX_LOCK);
        if (!cs_support(CS_SUPPORT_DIET)) {
            cs_insn *insn;
            size_t count = cs_disasm(handle[1], code, sizeof(code),
                                     0, 1, &insn);
            g_assert_cmpuint(count, ==, 1);
            g_assert_cmpstr(insn->mnemonic, ==, "lock cmpxchg16b");
            cs_free(insn, count);
        }
    }
}

static void check_rex_operand_size(void)
{
    static const struct {
        uint8_t code[15];
        uint8_t size;
        unsigned id;
        uint8_t memory_operand;
        uint8_t width;
    } cases[] = {
        { { 0x66, 0x48, 0x0f, 0xbc, 0x00 }, 5, dt_X86_INS_BSF, 1, 8 },
        { { 0x66, 0x48, 0x0f, 0xbd, 0x00 }, 5, dt_X86_INS_BSR, 1, 8 },
        { { 0x66, 0x48, 0x0f, 0x38, 0xf0, 0x00 }, 6, dt_X86_INS_MOVBE, 1, 8 },
        { { 0x66, 0x48, 0x0f, 0x38, 0xf1, 0x00 }, 6, dt_X86_INS_MOVBE, 0, 8 },
        { { 0x66, 0x0f, 0xbc, 0x00 }, 4, dt_X86_INS_BSF, 1, 2 },
        { { 0x66, 0x48, 0x0f, 0x6f, 0x00 }, 5, dt_X86_INS_MOVDQA, 1, 16 },
        { { 0x66, 0xf2, 0x0f, 0x45, 0x06 }, 5, dt_X86_INS_CMOVNE, 1, 2 },
        { { 0xf3, 0x66, 0x0f, 0xa4, 0x06, 0x01 }, 6, dt_X86_INS_SHLD, 0, 2 },
        { { 0x66, 0xf3, 0x0f, 0xba, 0x36, 0x14 }, 6, dt_X86_INS_BTR, 0, 2 },
        { { 0xf2, 0x0f, 0x10, 0x06 }, 4, dt_X86_INS_MOVSD, 1, 8 },
        { { 0xf2, 0x48, 0x0f, 0xbc, 0x00 }, 5, dt_X86_INS_BSF, 1, 8 },
        { { 0x66, 0xf2, 0x48, 0x0f, 0xbd, 0x00 }, 6, dt_X86_INS_BSR, 1, 8 },
        { { 0xf2, 0x66, 0xf3, 0x3e, 0x0f, 0x10, 0x08 }, 7, dt_X86_INS_MOVSS, 1, 4 },
        { { 0xf3, 0x66, 0xf2, 0x3e, 0x0f, 0x10, 0x08 }, 7, dt_X86_INS_MOVSD, 1, 8 },
        { { 0xf3, 0x3e, 0x66, 0x0f, 0x45, 0x06 }, 6, dt_X86_INS_CMOVNE, 1, 2 },
        { { 0xf3, 0x3e, 0x66, 0x48, 0x0f, 0xbc, 0 }, 7, dt_X86_INS_TZCNT, 1, 8 },
        { { 0xf3, 0x66, 0xf2, 0x3e, 0x0f, 0xbc, 0 }, 7, dt_X86_INS_BSF, 1, 2 },
        { { 0xf3, 0x3e, 0x66, 0x0f, 0xbd, 0 }, 6, dt_X86_INS_LZCNT, 1, 2 },
    };

    for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        struct la_dt_insn decoded = { 0 }, *full = NULL;
        int count = gitcapstone_get(cases[i].code, cases[i].size, 0, 1,
                                    &full, 0, &decoded, 1);
        g_assert_cmpint(count, ==, 1);
        g_assert_nonnull(full);
        g_assert_cmpuint(full->id, ==, cases[i].id);
        g_assert_cmpuint(full->size, ==, cases[i].size);
        const dt_cs_x86_op *operand = &full->x86.operands[cases[i].memory_operand];
        g_assert_cmpuint(operand->type, ==, dt_X86_OP_MEM);
        g_assert_cmpuint(operand->size, ==, cases[i].width);
    }
    struct la_dt_insn decoded = { 0 }, *full = NULL;
    const uint8_t push[] = { 0x66, 0x48, 0x68, 0x5a, 0xa5, 0x90, 0x90 };
    g_assert_cmpint(gitcapstone_get(push, sizeof(push), 0, 1, &full, 0,
                                   &decoded, 1), ==, 1);
    g_assert_cmpuint(full->x86.operands[0].size, ==, 8);
    g_assert_cmphex(full->x86.operands[0].imm, ==, UINT64_C(0xffffffff9090a55a));
}

static void check_fence_encodings(void)
{
    const unsigned ids[] = { dt_X86_INS_LFENCE, dt_X86_INS_MFENCE, dt_X86_INS_SFENCE };
    uint8_t code[] = { 0x0f, 0xae, 0xe8 };
    for (int mode = 0; mode <= 1; mode++) {
        for (int i = 0; i < 24; i++) {
            struct la_dt_insn decoded = {0}, *full = NULL;
            code[2] = 0xe8 + i;
            g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1, &full,
                                            0, &decoded, mode), ==, 1);
            g_assert_cmpuint(full->id, ==, ids[i / 8]);
            g_assert_cmpuint(full->x86.modrm, ==, code[2]);
        }
    }
}

static void check_ae_prefixes(void)
{
    static const uint8_t bad[][5] = {
        {0x66, 0x48, 0x0f, 0xae, 0xe9}, /* LFENCE alias */
        {0x66, 0x48, 0x0f, 0xae, 0xf8}, /* SFENCE */
        {0x66, 0x0f, 0xae, 0x00},       /* FXSAVE */
        {0xf2, 0x48, 0x0f, 0xae, 0xe8}, /* LFENCE */
        {0xf2, 0x48, 0x0f, 0xae, 0xf8}, /* SFENCE */
        {0x66, 0x48, 0x0f, 0xae, 0x20}, /* XSAVE */
        {0xf2, 0x48, 0x0f, 0xae, 0x28}, /* XRSTOR */
        {0xf2, 0x48, 0x0f, 0xae, 0x30}, /* XSAVEOPT */
        {0xf2, 0x48, 0x0f, 0xae, 0x38}, /* CLFLUSH */
    };
    struct la_dt_insn decoded = {0}, *full = NULL;
    for (size_t i = 0; i < G_N_ELEMENTS(bad); i++) {
        g_assert_cmpint(gitcapstone_get(bad[i], sizeof(bad[i]), 0, 1,
                                        &full, 0, &decoded, 1), ==, 0);
    }
    const uint8_t mfence[] = {0x67, 0x48, 0x0f, 0xae, 0xf0};
    cs_insn *fence;
    g_assert_cmpuint(cs_disasm(handle[1], mfence, sizeof(mfence), 0, 1, &fence), ==, 1);
    g_assert_cmpuint(fence->id, ==, X86_INS_MFENCE);
    cs_free(fence, 1);
    const uint8_t flush[] = {0x67, 0x48, 0x0f, 0xae, 0x38};
    cs_insn *line;
    g_assert_cmpuint(cs_disasm(handle[1], flush, sizeof(flush), 0, 1, &line), ==, 1);
    g_assert_cmpuint(line->id, ==, X86_INS_CLFLUSH);
    g_assert_cmpuint(line->detail->x86.addr_size, ==, 4);
    cs_free(line, 1);
}

static void check_separated_opcode_prefix(void)
{
    static const struct {
        uint8_t code[7], len;
        unsigned id;
    } cases[] = {
        {{0xf2, 0x67, 0x0f, 0x10, 0xc2}, 5, X86_INS_MOVSD},
        {{0xf2, 0x3e, 0x66, 0x0f, 0x10, 0xc2}, 6, X86_INS_MOVSD},
        {{0xf3, 0x3e, 0x66, 0x0f, 0x58, 0xc2}, 6, X86_INS_ADDSS},
        {{0x66, 0x67, 0x0f, 0x58, 0xc2}, 5, X86_INS_ADDPD},
        {{0xf3, 0x3e, 0x66, 0x0f, 0x1c, 0x01}, 6, X86_INS_NOP},
        {{0x0f, 0x38, 0xc8, 0xc1}, 4, X86_INS_SHA1NEXTE},
        /* Invalid prefix combinations must not select other opcodes. */
        {{0x66, 0xf2, 0x64, 0x0f, 0x38, 0xc8, 0xc1}, 7, X86_INS_INVALID},
        {{0x66, 0xf2, 0x64, 0x0f, 0x38, 0xcb, 0xc1}, 7, X86_INS_INVALID},
        {{0x66, 0xf2, 0x64, 0x0f, 0x38, 0xf9, 0x01}, 7, X86_INS_INVALID},
    };
    for (unsigned mode = 0; mode < 2; mode++) {
        for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
            cs_insn *ins;
            size_t count = cs_disasm(handle[mode], cases[i].code, cases[i].len,
                                     0, 1, &ins);
            if (cases[i].id == X86_INS_INVALID) {
                g_assert_cmpuint(count, ==, 0);
                continue;
            }
            g_assert_cmpuint(count, ==, 1);
            g_assert_cmpuint(ins->id, ==, cases[i].id);
            cs_free(ins, 1);
        }
    }
}

static void check_segmented_scalar_moves(void)
{
    uint8_t code[] = {0x66, 0xf2, 0x64, 0x0f, 0x10, 0x08};
    for (int mode = 0; mode <= 1; mode++) {
        for (int ss = 0; ss <= 1; ss++) {
            for (int store = 0; store <= 1; store++) {
                struct la_dt_insn decoded = {0}, *full = NULL;
                code[1] = ss ? 0xf3 : 0xf2;
                code[4] = store ? 0x11 : 0x10;
                g_assert_cmpint(gitcapstone_get(code, sizeof(code), 0, 1,
                                                &full, 0, &decoded, mode), ==, 1);
                g_assert_cmpuint(full->id, ==, ss ? dt_X86_INS_MOVSS : dt_X86_INS_MOVSD);
                const dt_cs_x86_op *mem = &full->x86.operands[store ? 0 : 1];
                g_assert_cmpuint(mem->type, ==, dt_X86_OP_MEM);
                g_assert_cmpuint(mem->size, ==, ss ? 4 : 8);
                g_assert_cmpuint(mem->mem.segment, ==, dt_X86_REG_FS);
            }
        }
    }
}

int main(void)
{
    gitcapstone_init(64);
    uint8_t code[15];
    /* Every opcode/ModRM/REX combination, with both displacement signs. */
    for (int r = -1; r < 16; r++) {
        for (int op = 0; op < 256; op++) {
            for (int modrm = 0; modrm < 256; modrm++) {
                memset(code, modrm & 1 ? 0x81 : 0x7e, sizeof(code));
                int n = 0;
                if (r >= 0) {
                    code[n++] = 0x40 + r;
                }
                code[n++] = op;
                code[n] = modrm;
                compare(code, UINT64_C(0x7fff12345678));
            }
        }
    }
    /* Exercise each SIB byte and 32/64-bit register extension combination. */
    for (int r = 0; r < 16; r++) {
        for (int mod = 0; mod < 3; mod++) {
            for (int sib = 0; sib < 256; sib++) {
                memset(code, 0x80, sizeof(code));
                code[0] = 0x40 + r;
                code[1] = 0x8b;
                code[2] = (mod << 6) | 4;
                code[3] = sib;
                compare(code, UINT64_MAX - 4);
            }
        }
    }
    /* Deterministic mixed prefixes, immediates and displacements. */
    uint32_t random = 0x12345678;
    for (int sample = 0; sample < 500000; sample++) {
        for (int i = 0; i < 15; i++) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            code[i] = random;
        }
        compare(code, sample & 1 ? 0 : UINT64_MAX - 4);
    }
    memset(code, 0x90, sizeof(code));
    struct la_dt_insn output;
    g_assert_null(ir1_hot_decode(code, 0, 0, &output, 0));
    g_assert_null(ir1_hot_decode(code, 0, 0, NULL, 1));
    test_cache();
    test_collision();
    test_modes();
    test_threads();
    check_separated_opcode_prefix();
    check_segmented_scalar_moves();
    check_fence_encodings();
    check_ae_prefixes();
    check_rex_operand_size();
    check_hle_lock();
    check_lock_destination();
    check_cmpxchg16b_lock();
    check_mov_segment();
    check_near_branch_width();
    check_return_immediate_size();
    check_segment_prefix_order();
    check_ud1_length();
    check_pause_with_rex();
    check_count_branch();
    test_scalar_double_mem();
    test_blend_mask_reg();
    test_vector_gpr_width();
    test_avx2_gather_registers();
    test_vex_packed_wig();
    test_mmx_move_id();
    test_vmovq_disp8();
    g_assert_cmpuint(checked, >, 250000);
    printf("fast decoder checked=%u field mismatches=%u\n", checked, failures);
    return failures ? 1 : 0;
}
