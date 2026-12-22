#include "cfg_decoder.h"
#include "cfg_program.h"
#include "ijmp_resolve.h"

#include <assert.h>
#include <elf.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void test_decoder(void)
{
    const unsigned char avx512[][10] = {
        {0x62, 0xf1, 0xfd, 0x48, 0x6f, 0xc8},
        {0x62, 0xa1, 0xfd, 0x08, 0x6f, 0xc8},
        {0x67, 0x62, 0xf1, 0xfd, 0x08, 0x6f, 0x04, 0x24},
        {0xc5, 0xf8, 0x92, 0xc8},
        {0xc4, 0xe1, 0xfb, 0x93, 0xda},
        {0xc4, 0xe3, 0xf9, 0x31, 0xc9, 0x02},
        {0x62, 0xf1, 0xfd, 0x08, 0x6f, 0x44, 0x24, 0x01},
    };
    const size_t vector_lengths[] = {6, 6, 8, 4, 5, 6, 8};
    for (size_t i = 0; i < sizeof(vector_lengths) / sizeof(vector_lengths[0]); i++) {
        assert(cfg_insn_requires_avx512(avx512[i], vector_lengths[i]));
        for (size_t cut = 1; cut < vector_lengths[i]; cut++) {
            assert(!cfg_insn_requires_avx512(avx512[i], cut));
        }
    }
    const unsigned char ordinary[][6] = {
        {0x66, 0x0f, 0x6f, 0xc8},
        {0xc4, 0xe2, 0x78, 0xf2, 0xc0},
        {0xc5, 0xf9, 0xef, 0xc0},
        {0xc5, 0xf8, 0x77},
        {0x62, 0xfd, 0xfd, 0x48, 0x6f, 0xc8},
        {0xc5, 0xfa, 0x92, 0xc8}, /* Reserved pp, not KMOVW. */
        {0xc5, 0x78, 0x92, 0xc8}, /* Invalid mask register number. */
        {0x62, 0xf1, 0xf9, 0x48, 0x6f, 0xc8}, /* Reserved EVEX bit. */
        {0x62, 0xf1, 0xfd, 0x48, 0x04, 0xc8}, /* Unknown opcode. */
    };
    const size_t ordinary_lengths[] = {4, 5, 4, 3, 6, 4, 4, 6, 6};
    for (size_t i = 0; i < sizeof(ordinary_lengths) / sizeof(ordinary_lengths[0]); i++) {
        if (cfg_insn_requires_avx512(ordinary[i], ordinary_lengths[i])) {
            fprintf(stderr, "unexpected capability exclusion case=%zu\n", i);
        }
        assert(!cfg_insn_requires_avx512(ordinary[i], ordinary_lengths[i]));
    }
    const unsigned char direct_call[] = {0xe8, 1, 0, 0, 0};
    Insn in = cfg_decode_insn(direct_call, sizeof(direct_call), 0x1000, 0);
    assert(in.kind == INSN_CALL && in.len == 5 && in.target == 0x1006);

    const unsigned char indirect_call[] = {0xff, 0xd0};
    in = cfg_decode_insn(indirect_call, sizeof(indirect_call), 0x2000, 0);
    assert(in.kind == INSN_ICALL && in.len == 2);

    const unsigned char syscall[] = {0x0f, 0x05};
    in = cfg_decode_insn(syscall, sizeof(syscall), 0x3000, 0);
    assert(in.kind == INSN_SYSCALL && in.len == 2);

    const unsigned char loop[] = {0xe2, 0xfe};
    in = cfg_decode_insn(loop, sizeof(loop), 0x4000, 0);
    assert(in.kind == INSN_JCC && in.target == 0x4000);

    const unsigned char traps[][8] = {
        {0xcc}, {0x0f, 0x0b}, {0x0f, 0xb9, 0xc0},
        {0x67, 0x0f, 0xb9, 0x40, 2},
        {0x0f, 0xff, 0x84, 0x24, 1, 2, 3, 4},
        {0x0f, 0xb9, 0x04, 0x24},
        {0x67, 0x0f, 0xff, 0x04, 0x24},
        {0x0f, 0xb9, 0x04, 0x25, 1, 2, 3, 4},
    };
    const size_t lengths[] = {1, 2, 3, 5, 8, 4, 5, 8};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        in = cfg_decode_insn(traps[i], lengths[i], 0x5000, 0);
        assert(in.kind == INSN_STOP && in.len == lengths[i]);
        assert(!in.has_target);
        for (size_t cut = 1; cut < lengths[i]; cut++) {
            in = cfg_decode_insn(traps[i], cut, 0x5000, 0);
            assert(in.kind != INSN_STOP);
        }
    }
    const unsigned char not_trap[] = {0x0f, 0xb8, 0xc0};
    in = cfg_decode_insn(not_trap, sizeof(not_trap), 0x5000, 0);
    assert(in.kind == INSN_NORMAL);
}

static void test_absolute_jump_table(void)
{
    /* jmp *0x2000(,%r8,8), followed by two case instruction boundaries. */
    unsigned char code[] = {
        0x42, 0xff, 0x24, 0xc5, 0x00, 0x20, 0x00, 0x00,
        0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3,
    };
    unsigned char table[] = {
        0x08, 0x10, 0, 0, 0, 0, 0, 0,
        0x0d, 0x10, 0, 0, 0, 0, 0, 0,
    };
    uint64_t insns[] = {0x1000, 0x1008, 0x100d};
    IjmpSection section = { .addr = 0x2000, .size = sizeof(table) };
    IjmpContext ctx = {
        .file = table, .file_size = sizeof(table),
        .sections = &section, .section_count = 1,
        .insn_addrs = insns, .insn_count = 3,
        .func_addr = 0x1000, .func_size = sizeof(code),
    };
    IjmpResult result;
    assert(ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    assert(result.table_addr == 0x2000 && result.count == 2);
    assert(result.targets[0] == 0x1008 && result.targets[1] == 0x100d);
    for (size_t size = 0; size < 8; size++) {
        assert(!ijmp_resolve_jump_table(&ctx, code, size, 0, &result));
    }
    table[0] = 0x09; /* Inside the first case's immediate, not an instruction. */
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    table[0] = 0x08;
    section.size = 7;
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    section.size = sizeof(table);
    ctx.file_size = 7;
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    ctx.file_size = sizeof(table);
    code[0] = 0x67; /* Address-size and FS/GS bases need different semantics. */
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    code[0] = 0x64;
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    code[0] = 0x65;
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    code[0] = 0x42;
    code[7] = 0x80;
    section.addr = UINT64_C(0xffffffff80002000);
    assert(ijmp_resolve_jump_table(&ctx, code, sizeof(code), 0, &result));
    assert(result.table_addr == section.addr && result.count == 2);
}

static void test_separate_base_jump_table(void)
{
    /* The table at 0x2000 contains offsets relative to 0x1020. */
    unsigned char code[] = {
        0x48, 0x8d, 0x35, 0x19, 0, 0, 0,
        0x48, 0x8d, 0x05, 0xf2, 0x0f, 0, 0,
        0x48, 0x63, 0x04, 0x90,
        0x48, 0x01, 0xf0,
        0xff, 0xe0,
        0xb8, 1, 0, 0, 0, 0xc3,
    };
    unsigned char table[] = {0xf7, 0xff, 0xff, 0xff, 0xfc, 0xff, 0xff, 0xff};
    uint64_t insns[] = {0x1000, 0x1007, 0x100e, 0x1012, 0x1015, 0x1017, 0x101c};
    IjmpSection section = { .addr = 0x2000, .size = sizeof(table) };
    IjmpContext ctx = {
        .file = table, .file_size = sizeof(table),
        .sections = &section, .section_count = 1,
        .insn_addrs = insns, .insn_count = 7,
        .func_addr = 0x1000, .func_size = sizeof(code),
    };
    IjmpResult result;
    assert(ijmp_resolve_jump_table(&ctx, code, sizeof(code), 21, &result));
    assert(result.table_addr == 0x2000 && result.count == 2);
    assert(result.targets[0] == 0x1017 && result.targets[1] == 0x101c);
    code[2] = 0x3d; /* No known address for the offset base register RSI. */
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 21, &result));
    code[2] = 0x35;
    table[0] = 0xf8; /* Not a decoded case boundary. */
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 21, &result));
}

static void test_absolute_table_register_load(void)
{
    /* An unrelated add must not hide the adjacent mov/jmp table dispatch. */
    unsigned char code[] = {
        0x48, 0x01, 0xd8,
        0x48, 0x8b, 0x04, 0xc5, 0, 0x20, 0, 0,
        0xff, 0xe0,
        0xb8, 1, 0, 0, 0, 0xc3,
    };
    unsigned char table[] = {
        0x0d, 0x10, 0, 0, 0, 0, 0, 0,
        0x12, 0x10, 0, 0, 0, 0, 0, 0,
    };
    uint64_t insns[] = {0x1000, 0x1003, 0x100b, 0x100d, 0x1012};
    IjmpSection section = { .addr = 0x2000, .size = sizeof(table) };
    IjmpContext ctx = {
        .file = table, .file_size = sizeof(table),
        .sections = &section, .section_count = 1,
        .insn_addrs = insns, .insn_count = 5,
        .func_addr = 0x1000, .func_size = sizeof(code),
    };
    IjmpResult result;
    assert(ijmp_resolve_jump_table(&ctx, code, sizeof(code), 11, &result));
    assert(result.table_addr == 0x2000 && result.count == 2);
    assert(result.targets[0] == 0x100d && result.targets[1] == 0x1012);
    code[3] = 0x40; /* A 32-bit load is not a qword table. */
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 11, &result));
    code[3] = 0x64;
    assert(!ijmp_resolve_jump_table(&ctx, code, sizeof(code), 11, &result));

    /* mov table -> RAX; xor EAX,EAX; jmp RAX: the table value is dead. */
    unsigned char clobbered[] = {
        0x48, 0x8b, 0x04, 0xc5, 0, 0x20, 0, 0,
        0x31, 0xc0, 0xff, 0xe0, 0x90, 0xc3,
    };
    uint64_t clobbered_insns[] = {0x1000, 0x1008, 0x100a, 0x100c, 0x100d};
    ctx.insn_addrs = clobbered_insns;
    ctx.func_size = sizeof(clobbered);
    assert(!ijmp_resolve_jump_table(&ctx, clobbered, sizeof(clobbered), 10,
                                     &result));
}

static void test_program(const char *path)
{
    CfgProgram p;
    CfgAnalyzeOptions options = { .resolve_jump_tables = true };
    char error[256] = {0};
    assert(cfg_analyze_elf(path, &options, &p, error, sizeof(error)) == 0);
    CfgProgram ranges;
    assert(cfg_load_exec_ranges(path, &ranges, error, sizeof(error)) == 0);
    assert(ranges.exec_range_count == p.exec_range_count);
    assert(!ranges.function_count && !ranges.tb_count && !ranges.edge_count &&
           !ranges.inbound_count);
    for (size_t i = 0; i < p.exec_range_count; i++) {
        assert(ranges.exec_ranges[i].start == p.exec_ranges[i].start);
        assert(ranges.exec_ranges[i].size == p.exec_ranges[i].size);
    }
    cfg_program_destroy(&ranges);
    const CfgProgramFunction *start = NULL;
    const CfgProgramFunction *jump_source = NULL;
    const CfgProgramFunction *jump_container = NULL;
    const CfgProgramFunction *jump_table_source = NULL;
    const CfgProgramFunction *jump_plt_source = NULL;
    const CfgProgramFunction *computed_stride_source = NULL;
    const CfgProgramFunction *plt = NULL;
    const CfgProgramFunction *fallthrough_check = NULL;
    const CfgProgramFunction *fallthrough_next = NULL;
    const CfgProgramFunction *zero_sized = NULL;
    const CfgProgramFunction *init_array = NULL;
    const CfgProgramFunction *array_direct_target = NULL;
    for (size_t i = 0; i < p.function_count; i++) {
        if (strcmp(p.functions[i].name, "_start") == 0) start = &p.functions[i];
        if (strcmp(p.functions[i].name, "jump_source") == 0)
            jump_source = &p.functions[i];
        if (strcmp(p.functions[i].name, "jump_container") == 0)
            jump_container = &p.functions[i];
        if (strcmp(p.functions[i].name, "jump_table_source") == 0)
            jump_table_source = &p.functions[i];
        if (strcmp(p.functions[i].name, "jump_plt_source") == 0)
            jump_plt_source = &p.functions[i];
        if (strcmp(p.functions[i].name, "computed_stride_source") == 0)
            computed_stride_source = &p.functions[i];
        if (strcmp(p.functions[i].name, "_plt") == 0)
            plt = &p.functions[i];
        if (strcmp(p.functions[i].name, "fallthrough_check") == 0)
            fallthrough_check = &p.functions[i];
        if (strcmp(p.functions[i].name, "fallthrough_next") == 0)
            fallthrough_next = &p.functions[i];
        if (strcmp(p.functions[i].name, "zero_sized") == 0)
            zero_sized = &p.functions[i];
        if (strncmp(p.functions[i].name, "init_array_", 11) == 0 &&
            strcmp(p.functions[i].name, "init_array_boundary"))
            init_array = &p.functions[i];
        if (strncmp(p.functions[i].name, "direct_target_", 14) == 0)
            array_direct_target = &p.functions[i];
    }
    assert(start && start->tb_count >= 4);
    int call = 0, jcc = 0, icall = 0, syscall = 0;
    for (size_t i = start->first_tb; i < start->first_tb + start->tb_count; i++) {
        call += p.tbs[i].terminator == CFG_TB_CALL;
        jcc += p.tbs[i].terminator == CFG_TB_CONDITIONAL;
        icall += p.tbs[i].terminator == CFG_TB_INDIRECT_CALL;
        syscall += p.tbs[i].terminator == CFG_TB_SYSCALL;
    }
    assert(call == 1 && jcc == 1 && icall == 1 && syscall == 1);
    assert(start->status == CFG_FUNCTION_OPEN);
    assert(jump_source && jump_source->tb_count == 1 && jump_container);
    const CfgTb *source_tb = &p.tbs[jump_source->first_tb];
    assert(source_tb->terminator == CFG_TB_JUMP && source_tb->edge_count == 1);
    uint64_t cross_target = p.edges[source_tb->first_edge].to;
    assert(cross_target > jump_container->start &&
           cross_target < jump_container->start + jump_container->size);
    int target_is_leader = 0;
    for (size_t i = jump_container->first_tb;
         i < jump_container->first_tb + jump_container->tb_count; i++) {
        target_is_leader |= p.tbs[i].start == cross_target;
    }
    assert(target_is_leader);

    assert(jump_table_source);
    int case_edges = 0;
    int local_case_edges = 0;
    for (size_t i = jump_table_source->first_tb;
         i < jump_table_source->first_tb + jump_table_source->tb_count; i++) {
        const CfgTb *tb = &p.tbs[i];
        for (size_t j = tb->first_edge; j < tb->first_edge + tb->edge_count;
             j++) {
            const CfgProgramEdge *edge = &p.edges[j];
            if (edge->kind != CFG_EDGE_CASE) continue;
            case_edges++;
            if (edge->to > jump_table_source->start &&
                edge->to < jump_table_source->start + jump_table_source->size) {
                local_case_edges++;
            }
        }
    }
    assert(case_edges == 8 && local_case_edges == 5);

    assert(computed_stride_source);
    case_edges = 0;
    for (size_t i = computed_stride_source->first_tb;
         i < computed_stride_source->first_tb + computed_stride_source->tb_count;
         i++) {
        const CfgTb *tb = &p.tbs[i];
        for (size_t j = tb->first_edge; j < tb->first_edge + tb->edge_count;
             j++) {
            case_edges += p.edges[j].kind == CFG_EDGE_CASE;
        }
    }
    assert(case_edges == 4);

    assert(jump_plt_source && jump_plt_source->tb_count == 1 && plt);
    source_tb = &p.tbs[jump_plt_source->first_tb];
    assert(source_tb->terminator == CFG_TB_JUMP && source_tb->edge_count == 1);
    cross_target = p.edges[source_tb->first_edge].to;
    assert(cross_target > plt->start && cross_target < plt->start + plt->size);
    target_is_leader = 0;
    for (size_t i = plt->first_tb; i < plt->first_tb + plt->tb_count; i++) {
        target_is_leader |= p.tbs[i].start == cross_target;
    }
    assert(target_is_leader);

    assert(fallthrough_check && fallthrough_next);
    int found_cross_symbol_fallthrough = 0;
    for (size_t i = fallthrough_check->first_tb;
         i < fallthrough_check->first_tb + fallthrough_check->tb_count; i++) {
        const CfgTb *tb = &p.tbs[i];
        if (tb->terminator != CFG_TB_CONDITIONAL) continue;
        for (size_t j = tb->first_edge; j < tb->first_edge + tb->edge_count;
             j++) {
            const CfgProgramEdge *edge = &p.edges[j];
            if (edge->kind == CFG_EDGE_FALSE &&
                edge->to < fallthrough_next->start) {
                found_cross_symbol_fallthrough = 1;
            }
        }
    }
    assert(found_cross_symbol_fallthrough);
    assert(zero_sized && zero_sized->size > 0 && zero_sized->tb_count == 1);
    assert(init_array && init_array->size > 0 && init_array->tb_count == 1);
    assert(init_array->size <= 5);
    assert(array_direct_target && array_direct_target->size > 0 &&
           array_direct_target->tb_count == 1);
    assert(array_direct_target->size == 1);
    cfg_program_destroy(&p);
}

static void test_parallel_roots(void)
{
    const uint8_t dispatch[] = {
        0x83, 0xf8, 2, 0x77, 0,
        0x89, 0xc0, 0xc7, 0x07, 1, 0, 0, 0,
        0x48, 0x8d, 0x0d, 0, 0, 0, 0,
        0x48, 0x63, 0x14, 0x81, 0x48, 0x01, 0xca, 0xff, 0xe2,
    };
    enum { split = 1 << 20, code_offset = 4096, base = 0x100000 };
    size_t ret = split + sizeof(dispatch), code_size = ret + 3;
    size_t table_offset = code_offset + code_size;
    uint64_t table_addr = base + code_size;
    size_t file_size = table_offset + 12;
    g_autofree uint8_t *elf = g_malloc0(file_size);
    Elf64_Ehdr *eh = (void *)elf;
    memcpy(eh->e_ident, ELFMAG, SELFMAG);
    eh->e_ident[EI_CLASS] = ELFCLASS64;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_machine = EM_X86_64;
    eh->e_shoff = sizeof(*eh);
    eh->e_shentsize = sizeof(Elf64_Shdr);
    eh->e_shnum = 4;
    eh->e_shstrndx = 3;
    eh->e_phoff = 512;
    eh->e_phentsize = sizeof(Elf64_Phdr);
    eh->e_phnum = 2;
    Elf64_Phdr *loads = (void *)(elf + eh->e_phoff);
    loads[0] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_X,
        .p_offset = code_offset, .p_vaddr = base,
        .p_filesz = code_size, .p_memsz = code_size};
    loads[1] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R,
        .p_offset = table_offset, .p_vaddr = table_addr,
        .p_filesz = 12, .p_memsz = 12};
    Elf64_Shdr *sh = (void *)(elf + eh->e_shoff);
    sh[1] = (Elf64_Shdr){.sh_type = SHT_PROGBITS,
        .sh_flags = SHF_ALLOC | SHF_EXECINSTR, .sh_addr = base,
        .sh_offset = code_offset, .sh_size = code_size};
    sh[2] = (Elf64_Shdr){.sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC,
        .sh_addr = table_addr, .sh_offset = table_offset, .sh_size = 12};
    sh[3] = (Elf64_Shdr){.sh_type = SHT_STRTAB, .sh_offset = 1024, .sh_size = 1};
    uint8_t *code = elf + code_offset;
    memset(code, 0x90, code_size);
    const size_t guards[] = {split - sizeof(dispatch), split};
    /* The first dispatch's IJMP ends the first range; its cases are in
     * the next range, where another guard must still be discovered. */
    for (size_t i = 0; i < G_N_ELEMENTS(guards); i++) {
        size_t off = guards[i];
        memcpy(code + off, dispatch, sizeof(dispatch));
        code[off + 4] = ret - (off + 5);
        uint32_t disp = GUINT32_TO_LE(table_addr - (base + off + 20));
        memcpy(code + off + 16, &disp, sizeof(disp));
    }
    for (unsigned i = 0; i < 3; i++) {
        code[ret + i] = 0xc3;
        uint32_t delta = GUINT32_TO_LE((uint32_t)(base + ret + i - table_addr));
        memcpy(elf + table_offset + i * sizeof(delta), &delta, sizeof(delta));
    }
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("cfg-parallel-roots-XXXXXX", &path, NULL);
    assert(fd >= 0 && close(fd) == 0);
    assert(g_file_set_contents(path, (const char *)elf, file_size, NULL));
    CfgProgram serial, parallel;
    CfgAnalyzeOptions options = {.resolve_jump_tables = true};
    char error[256] = {0};
    assert(!cfg_analyze_elf(path, &options, &serial, error, sizeof(error)));
    options.root_workers = 4;
    assert(!cfg_analyze_elf(path, &options, &parallel, error, sizeof(error)));
    const uint64_t expected[] = {base + guards[0], base + guards[1],
                                 base + ret, base + ret + 1, base + ret + 2};
    assert(serial.tb_count == G_N_ELEMENTS(expected));
    assert(parallel.tb_count == serial.tb_count);
    for (size_t i = 0; i < serial.tb_count; i++) {
        assert(serial.tbs[i].start == expected[i]);
        assert(parallel.tbs[i].start == expected[i]);
    }
    assert(serial.inbound_count == parallel.inbound_count);
    for (size_t i = 0; i < serial.inbound_count; i++) {
        assert(serial.inbound[i].source == parallel.inbound[i].source);
        assert(serial.inbound[i].target == parallel.inbound[i].target);
    }
    cfg_program_destroy(&serial);
    cfg_program_destroy(&parallel);
    assert(g_unlink(path) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_decoder();
    test_absolute_jump_table();
    test_separate_base_jump_table();
    test_absolute_table_register_load();
    test_program(argv[1]);
    test_parallel_roots();
    puts("test-cfg: PASS");
    return 0;
}
