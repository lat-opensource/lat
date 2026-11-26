#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cfg_program.h"

#include "cfg_decoder.h"
#include "elf_image.h"
#include "function_symbols.h"
#include "ijmp_resolve.h"
#include "pe-image.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct { Insn *v; size_t n; size_t cap; } InsnVec;
typedef struct { uint64_t *v; size_t n; size_t cap; } AddrVec;
typedef struct { IjmpInbound *v; size_t n; size_t cap; } InboundVec;
typedef struct {
    const uint8_t *code;
    uint64_t addr;
    size_t size, start, end;
    AddrVec roots;
    bool ok;
} RootScanRange;

enum { ROOT_SCAN_GRAIN = 1 << 20, ROOT_SCAN_MAX_WORKERS = 8 };
typedef struct {
    InsnVec insns;
    AddrVec insn_addrs;
    uint8_t *insn_bitmap;
    size_t inbound_decode_size;
    uint64_t noreturn_gap;
} DecodedFunction;
typedef struct {
    bool found;
    IjmpResult result;
} IjmpCache;

static bool grow(void **ptr, size_t *cap, size_t count, size_t elem)
{
    if (count < *cap) {
        return true;
    }
    size_t next = *cap ? *cap * 2 : 64;
    void *p = realloc(*ptr, next * elem);
    if (!p) {
        return false;
    }
    *ptr = p;
    *cap = next;
    return true;
}

static bool insn_push(InsnVec *v, Insn value)
{
    if (!grow((void **)&v->v, &v->cap, v->n, sizeof(*v->v))) {
        return false;
    }
    v->v[v->n++] = value;
    return true;
}

static bool addr_push(AddrVec *v, uint64_t value)
{
    if (!grow((void **)&v->v, &v->cap, v->n, sizeof(*v->v))) {
        return false;
    }
    v->v[v->n++] = value;
    return true;
}

static bool inbound_push(InboundVec *v, uint64_t source, uint64_t target)
{
    if (!grow((void **)&v->v, &v->cap, v->n, sizeof(*v->v))) {
        return false;
    }
    v->v[v->n++] = (IjmpInbound) {.source = source, .target = target};
    return true;
}

static int cmp_inbound(const void *a, const void *b)
{
    const IjmpInbound *x = a, *y = b;
    if (x->target != y->target) {
        return (x->target > y->target) - (x->target < y->target);
    }
    return (x->source > y->source) - (x->source < y->source);
}

static inline bool resets_root_windows(InsnKind kind)
{
    return kind == INSN_RET || kind == INSN_STOP || kind == INSN_SYSCALL ||
           kind == INSN_IJMP || kind == INSN_ICALL;
}

static int collect_inbound(const ElfFile *elf, const FuncVec *funcs,
                           const DecodedFunction *decoded, CfgProgram *out,
                           GArray *root_ranges, bool split_roots)
{
    InboundVec inbound = {0};
    if (!inbound_push(&inbound, UINT64_MAX, elf->eh->e_entry)) {
        goto fail;
    }
    for (size_t i = 0; i < funcs->n; i++) {
        if (!inbound_push(&inbound, UINT64_MAX, funcs->v[i].addr)) {
            goto fail;
        }
        for (size_t j = 0; j < decoded[i].insns.n; j++) {
            const Insn *in = &decoded[i].insns.v[j];
            if (in->has_target &&
                !inbound_push(&inbound, in->addr, in->target)) {
                goto fail;
            }
        }
    }
    /* Include direct transfers outside STT_FUNC/FDE ownership as well. */
    for (unsigned i = 0; i < elf->eh->e_shnum; i++) {
        const Elf64_Shdr *sh = &elf->sh[i];
        uint64_t file_off;
        if (!elf_executable_section(elf, i) || sh->sh_type == SHT_NOBITS ||
            !elf_function_file_offset(elf, sh->sh_addr, sh->sh_size,
                                      i, &file_off)) {
            continue;
        }
        const uint8_t *code = elf->data + file_off;
        RootScanRange range = {.code = code, .addr = sh->sh_addr,
                               .size = sh->sh_size};
        size_t off = 0;
        while (off < sh->sh_size) {
            Insn in = cfg_decode_insn(code, sh->sh_size, sh->sh_addr, off);
            if (!in.len || in.len > sh->sh_size - off) {
                break;
            }
            if (in.has_target && !inbound_push(&inbound, in.addr, in.target)) {
                goto fail;
            }
            off += in.len;
            /* Both backward windows are empty after these instructions.
             * Forward proofs still see the full section, not a truncated view. */
            if (split_roots && off - range.start >= ROOT_SCAN_GRAIN &&
                resets_root_windows(in.kind)) {
                range.end = off;
                g_array_append_val(root_ranges, range);
                range.start = off;
            }
        }
        if (root_ranges && off > range.start) {
            range.end = off;
            g_array_append_val(root_ranges, range);
        }
    }
    qsort(inbound.v, inbound.n, sizeof(*inbound.v), cmp_inbound);
    size_t n = 0;
    for (size_t i = 0; i < inbound.n; i++) {
        if (!n || cmp_inbound(&inbound.v[i], &inbound.v[n - 1])) {
            inbound.v[n++] = inbound.v[i];
        }
    }
    out->inbound = inbound.v;
    out->inbound_count = n;
    return 0;
fail:
    free(inbound.v);
    return -1;
}

static int cmp_addr(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void sort_unique(AddrVec *v)
{
    if (!v->n) {
        return;
    }
    bool sorted = true;
    for (size_t i = 1; i < v->n; i++) {
        if (v->v[i] < v->v[i - 1]) {
            sorted = false;
            break;
        }
    }
    if (sorted) {
        /* Function symbols and their decoded instructions are normally already
         * in address order.  Deduplicate that common case in one linear pass. */
    } else if (v->n < 4096) {
        qsort(v->v, v->n, sizeof(*v->v), cmp_addr);
    } else {
        uint64_t *scratch = malloc(v->n * sizeof(*scratch));
        size_t *offsets = calloc(1U << 16, sizeof(*offsets));

        if (!scratch || !offsets) {
            free(offsets);
            free(scratch);
            qsort(v->v, v->n, sizeof(*v->v), cmp_addr);
        } else {
            uint64_t *source = v->v;
            uint64_t *destination = scratch;

            for (unsigned int shift = 0; shift < 64; shift += 16) {
                size_t next = 0;

                memset(offsets, 0, (1U << 16) * sizeof(*offsets));
                for (size_t i = 0; i < v->n; i++) {
                    offsets[(source[i] >> shift) & 0xffff]++;
                }
                for (size_t bucket = 0; bucket < (1U << 16); bucket++) {
                    size_t count = offsets[bucket];
                    offsets[bucket] = next;
                    next += count;
                }
                for (size_t i = 0; i < v->n; i++) {
                    size_t bucket = (source[i] >> shift) & 0xffff;
                    destination[offsets[bucket]++] = source[i];
                }
                uint64_t *swap = source;
                source = destination;
                destination = swap;
            }
            free(offsets);
            free(scratch);
        }
    }
    size_t out = 1;
    for (size_t i = 1; i < v->n; i++) {
        if (v->v[i] != v->v[out - 1]) {
            v->v[out++] = v->v[i];
        }
    }
    v->n = out;
}

static size_t addr_lower_bound(const AddrVec *v, uint64_t value)
{
    size_t lo = 0;
    size_t hi = v->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v->v[mid] < value) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool prefix_entry(const InsnVec *v, const uint8_t *buf, uint64_t addr)
{
    for (size_t i = 0; i < v->n; i++) {
        const Insn *in = &v->v[i];
        if (addr <= in->addr || addr >= in->addr + in->len) continue;
        size_t skipped = (size_t)(addr - in->addr);
        for (size_t j = 0; j < skipped; j++) {
            if (!cfg_is_legacy_prefix(buf[in->off + j])) return false;
        }
        return true;
    }
    return false;
}

static bool addr_in_function(uint64_t addr, const FuncSym *fn)
{
    return addr >= fn->addr && addr < fn->addr + fn->size;
}

static bool is_function_entry(const void *opaque, uint64_t addr)
{
    return funcs_find_by_entry((const FuncVec *)opaque, addr) != NULL;
}

static bool push_function(CfgProgram *p, size_t *cap, CfgProgramFunction value)
{
    if (!grow((void **)&p->functions, cap, p->function_count,
              sizeof(*p->functions))) return false;
    p->functions[p->function_count++] = value;
    return true;
}

static bool push_tb(CfgProgram *p, size_t *cap, CfgTb value)
{
    if (!grow((void **)&p->tbs, cap, p->tb_count, sizeof(*p->tbs))) return false;
    p->tbs[p->tb_count++] = value;
    return true;
}

static bool push_edge(CfgProgram *p, size_t *cap, CfgProgramEdge value)
{
    if (!grow((void **)&p->edges, cap, p->edge_count, sizeof(*p->edges))) return false;
    p->edges[p->edge_count++] = value;
    return true;
}

static CfgTbTerm term_from_insn(InsnKind kind)
{
    switch (kind) {
    case INSN_CALL: return CFG_TB_CALL;
    case INSN_ICALL: return CFG_TB_INDIRECT_CALL;
    case INSN_JCC: return CFG_TB_CONDITIONAL;
    case INSN_JMP: return CFG_TB_JUMP;
    case INSN_IJMP: return CFG_TB_INDIRECT_JUMP;
    case INSN_RET: return CFG_TB_RETURN;
    case INSN_SYSCALL: return CFG_TB_SYSCALL;
    case INSN_STOP: return CFG_TB_STOP;
    default: return CFG_TB_FALLTHROUGH;
    }
}

static bool insn_can_fall_through(InsnKind kind)
{
    return kind == INSN_CALL || kind == INSN_ICALL || kind == INSN_JCC ||
           kind == INSN_SYSCALL;
}

typedef struct {
    GotPltSymVec symbols;
    GotPltEntryVec entries;
    bool loaded;
} PltLookup;

static bool is_stack_failure_call(const ElfFile *elf, PltLookup *lookup,
                                  const Insn *call)
{
    if (call->kind != INSN_CALL || !call->has_target) return false;
    if (!lookup->loaded) {
        GotPltElf view = elf_gotplt_view(elf);
        gotplt_load_plt_entries(&view, &lookup->entries);
        if (lookup->entries.n) gotplt_load_symbols(&view, &lookup->symbols);
        lookup->loaded = true;
    }
    const GotPltEntry *entry = gotplt_lookup_plt(&lookup->entries, call->target);
    const GotPltSym *sym = entry ?
        gotplt_lookup_symbol(&lookup->symbols, entry->got_offset) : NULL;
    return sym && sym->kind == GOTPLT_SYM_EXTERNAL &&
           !strcmp(sym->name, "__stack_chk_fail");
}

static bool starts_long_alignment_gap(const uint8_t *buf, size_t size,
                                      uint64_t address)
{
    /* Restrict the correction to a padded separation, not short gaps or
     * a possible continuation at the first decoded instruction. */
    if (size <= 15 || (buf[0] != 0x0f && buf[0] != 0x66)) return false;
    Insn first = cfg_decode_insn(buf, size, address, 0);
    return first.len > 1 && !((address + first.len) & 15) &&
           cfg_insn_is_nop(buf, first.len);
}

static int collect_program_insns_and_direct_targets(const ElfFile *elf,
                                                    FuncVec *funcs,
                                                    DecodedFunction *decoded,
                                                    AddrVec *insn_addrs,
                                                    AddrVec *targets,
                                                    PltLookup *lookup)
{
    for (size_t i = 0; i < funcs->n; i++) {
        FuncSym *fn = &funcs->v[i];
        uint64_t file_off;
        if (!fn->size || !elf_function_file_offset(
                elf, fn->addr, fn->size, fn->shndx, &file_off)) {
            continue;
        }
        const uint8_t *buf = elf->data + file_off;
        size_t size = (size_t)fn->size;
        DecodedFunction *function = &decoded[i];
        function->inbound_decode_size = size;
        function->insn_bitmap = calloc(size, 1);
        if (!function->insn_bitmap) {
            return -1;
        }
        for (size_t off = 0; off < size;) {
            Insn in = cfg_decode_insn(buf, size, fn->addr, off);
            if (!in.len) in.len = 1;
            if (!insn_push(&function->insns, in) ||
                !addr_push(&function->insn_addrs, in.addr) ||
                !addr_push(insn_addrs, in.addr)) {
                return -1;
            }
            function->insn_bitmap[off] = 1;
            if (in.has_target &&
                (in.kind == INSN_CALL || in.kind == INSN_JCC ||
                 in.kind == INSN_JMP) &&
                !addr_push(targets, in.target)) {
                return -1;
            }
            off += in.len;
        }

        /* Some glibc assembly functions end in a conditional branch and
         * deliberately fall through alignment NOPs into the next symbol.
         * Reuse the decode above to identify them, then decode only the gap. */
        if (i + 1 < funcs->n && function->insns.n) {
            const FuncSym *next = &funcs->v[i + 1];
            const Insn *last = &function->insns.v[function->insns.n - 1];
            if (fn->shndx == next->shndx && fn->addr + fn->size < next->addr &&
                last->addr + last->len == fn->addr + fn->size &&
                insn_can_fall_through(last->kind)) {
                size_t extended_size = (size_t)(next->addr - fn->addr);
                /* A decode with a clipped prefix or displacement consumes
                 * the remaining span. Only the last original instruction
                 * could gain a direct target when we extend that span. */
                Insn widened = cfg_decode_insn(buf, extended_size, fn->addr,
                                               last->off);
                if (!widened.has_target ||
                    (last->has_target && widened.target == last->target)) {
                    function->inbound_decode_size = extended_size;
                }
                if (starts_long_alignment_gap(buf + size, extended_size - size,
                                              fn->addr + size) &&
                    is_stack_failure_call(elf, lookup, last)) {
                    function->noreturn_gap = fn->addr + fn->size;
                }
                uint8_t *extended_bitmap = realloc(function->insn_bitmap,
                                                   extended_size);
                if (!extended_bitmap) {
                    return -1;
                }
                function->insn_bitmap = extended_bitmap;
                memset(extended_bitmap + size, 0, extended_size - size);
                fn->size = extended_size;
                buf = elf->data + file_off;
                for (size_t off = size; off < extended_size;) {
                    Insn in = cfg_decode_insn(buf, extended_size, fn->addr, off);
                    if (!in.len) in.len = 1;
                    if (!insn_push(&function->insns, in) ||
                        !addr_push(&function->insn_addrs, in.addr) ||
                        !addr_push(insn_addrs, in.addr)) {
                        return -1;
                    }
                    extended_bitmap[off] = 1;
                    if (in.has_target &&
                        (in.kind == INSN_CALL || in.kind == INSN_JCC ||
                         in.kind == INSN_JMP) &&
                        !addr_push(targets, in.target)) {
                        return -1;
                    }
                    off += in.len;
                }
            }
        }
    }
    sort_unique(insn_addrs);
    sort_unique(targets);
    return 0;
}

static int analyze_function(const ElfFile *elf, const FuncVec *funcs,
                            const IjmpSection *sections, size_t section_count,
                            const AddrVec *program_insns,
                            const AddrVec *direct_targets, const FuncSym *fn,
                            const DecodedFunction *decoded,
                            bool resolve_jt, CfgProgram *out,
                            size_t *tb_cap, size_t *edge_cap,
                            CfgProgramFunction *result)
{
    uint64_t file_off;
    if (!fn->size || !elf_function_file_offset(elf, fn->addr, fn->size,
                                                fn->shndx, &file_off)) {
        return 1;
    }
    const uint8_t *buf = elf->data + file_off;
    size_t size = (size_t)fn->size;
    InsnVec insns = decoded->insns;
    AddrVec leaders = {0};
    AddrVec insn_addrs = decoded->insn_addrs;
    uint8_t *insn_bitmap = decoded->insn_bitmap;
    IjmpCache **ijmp_cache = resolve_jt ?
        calloc(insns.n, sizeof(*ijmp_cache)) : NULL;
    uint8_t *leader_bitmap = NULL;
    int rc = -1;

    if (!insn_bitmap || (resolve_jt && !ijmp_cache && insns.n)) goto done;

    IjmpContext ijmp = {
        .file = elf->data, .file_size = elf->size,
        .sections = sections, .section_count = section_count,
        .insn_addrs = insn_addrs.v, .insn_count = insn_addrs.n,
        .insn_bitmap = insn_bitmap, .insn_bitmap_size = size,
        .program_insn_addrs = program_insns->v,
        .program_insn_count = program_insns->n,
        .direct_targets = direct_targets->v,
        .direct_target_count = direct_targets->n,
        .inbound = out->inbound, .inbound_count = out->inbound_count,
        .inbound_complete = true,
        .inbound_decode_size = decoded->inbound_decode_size,
        .is_func_entry = is_function_entry, .func_entry_data = funcs,
        .func_addr = fn->addr, .func_size = fn->size,
    };

    if (!addr_push(&leaders, fn->addr)) goto done;
    uint64_t function_end = fn->addr + fn->size;
    for (size_t i = addr_lower_bound(direct_targets, fn->addr);
         i < direct_targets->n && direct_targets->v[i] < function_end; i++) {
        if (!addr_push(&leaders, direct_targets->v[i])) {
            goto done;
        }
    }
    for (size_t i = 0; i < insns.n; i++) {
        Insn *in = &insns.v[i];
        uint64_t next = in->addr + in->len;
        if (in->has_target && addr_in_function(in->target, fn) &&
            !addr_push(&leaders, in->target)) goto done;
        if (in->kind != INSN_NORMAL && next < fn->addr + fn->size &&
            !addr_push(&leaders, next)) goto done;
        if (resolve_jt && (in->kind == INSN_IJMP ||
                           in->kind == INSN_ICALL)) {
            IjmpCache *cached = calloc(1, sizeof(*cached));
            if (!cached) goto done;
            cached->found = ijmp_resolve_jump_table(
                &ijmp, buf, size, in->off, &cached->result);
            ijmp_cache[i] = cached;
            if (cached->found) {
                for (size_t j = 0; j < cached->result.count; j++) {
                    if (addr_in_function(cached->result.targets[j], fn) &&
                        !addr_push(&leaders, cached->result.targets[j]))
                        goto done;
                }
            }
        }
    }
    sort_unique(&leaders);
    leader_bitmap = calloc(size, 1);
    if (!leader_bitmap && size) goto done;
    for (size_t i = 0; i < leaders.n; i++) {
        if (leaders.v[i] >= fn->addr && leaders.v[i] - fn->addr < size) {
            leader_bitmap[leaders.v[i] - fn->addr] = 1;
        }
    }

    result->first_tb = out->tb_count;
    result->status = CFG_FUNCTION_OK;
    size_t next_insn_index = 0;
    for (size_t li = 0; li < leaders.n; li++) {
        uint64_t start = leaders.v[li];
        while (next_insn_index < insns.n &&
               insns.v[next_insn_index].addr < start) {
            next_insn_index++;
        }
        if (next_insn_index == insns.n ||
            insns.v[next_insn_index].addr != start) {
            result->status = prefix_entry(&insns, buf, start) ?
                CFG_FUNCTION_OPEN : CFG_FUNCTION_ERROR;
            continue;
        }
        size_t si = next_insn_index;
        size_t ei = si;
        while (ei < insns.n) {
            if (ei != si && insns.v[ei].addr >= fn->addr &&
                insns.v[ei].addr - fn->addr < size &&
                leader_bitmap[insns.v[ei].addr - fn->addr]) break;
            InsnKind kind = insns.v[ei].kind;
            ei++;
            if (kind != INSN_NORMAL) break;
        }
        if (ei == si) continue;
        for (size_t chunk_si = si; chunk_si < ei; ) {
            /* LATX turns instruction 255 into the synthetic TB-exit jump, so
             * that instruction itself is the next TB start. */
            size_t chunk_ei = chunk_si + 254;
            if (chunk_ei > ei) chunk_ei = ei;
            Insn *last = &insns.v[chunk_ei - 1];
            uint64_t chunk_start = insns.v[chunk_si].addr;
            CfgTb tb = {
                .start = chunk_start,
                .end = last->addr + last->len,
                .terminator_pc = last->addr,
                .noreturn_call = last->kind == INSN_CALL && decoded->noreturn_gap == last->addr + last->len,
                .semantic_flags = CFG_TB_CODE64,
                .terminator = term_from_insn(last->kind),
                .first_edge = out->edge_count,
            };
            uint64_t next = last->addr + last->len;
#define EDGE(K, T, R) do { \
            if (!push_edge(out, edge_cap, (CfgProgramEdge){ \
                    .from = chunk_start, .to = (T), .kind = (K), \
                    .resolution = (R) })) \
                goto done; \
        } while (0)
            switch (last->kind) {
        case INSN_CALL:
            if (last->has_target) EDGE(CFG_EDGE_CALL, last->target, CFG_EDGE_STATIC);
            if (next < fn->addr + fn->size && !tb.noreturn_call)
                EDGE(CFG_EDGE_CALL_RETURN, next, CFG_EDGE_STATIC);
            break;
        case INSN_ICALL:
        {
            IjmpCache *cached = ijmp_cache ? ijmp_cache[chunk_ei - 1] : NULL;
            bool found = cached && cached->found;
            if (found) {
                for (size_t j = 0; j < cached->result.count; j++) {
                    EDGE(CFG_EDGE_CALL, cached->result.targets[j],
                         CFG_EDGE_STATIC);
                }
            } else {
                EDGE(CFG_EDGE_RUNTIME, 0, CFG_EDGE_RUNTIME_RESOLVED);
                if (result->status != CFG_FUNCTION_ERROR)
                    result->status = CFG_FUNCTION_OPEN;
            }
            if (next < fn->addr + fn->size)
                EDGE(CFG_EDGE_CALL_RETURN, next, CFG_EDGE_STATIC);
            break;
        }
        case INSN_JCC:
            if (last->has_target) EDGE(CFG_EDGE_TRUE, last->target, CFG_EDGE_STATIC);
            if (next < fn->addr + fn->size) EDGE(CFG_EDGE_FALSE, next, CFG_EDGE_STATIC);
            break;
        case INSN_JMP:
            if (last->has_target) EDGE(CFG_EDGE_JUMP, last->target, CFG_EDGE_STATIC);
            break;
        case INSN_IJMP: {
            IjmpCache *cached = ijmp_cache ? ijmp_cache[chunk_ei - 1] : NULL;
            bool found = cached && cached->found;
            if (found) {
                out->resolved_jump_tables++;
                out->resolved_jump_table_targets += cached->result.count;
                for (size_t j = 0; j < cached->result.count; j++)
                    EDGE(CFG_EDGE_CASE, cached->result.targets[j],
                         CFG_EDGE_STATIC);
            } else {
                EDGE(CFG_EDGE_RUNTIME, 0, CFG_EDGE_RUNTIME_RESOLVED);
                if (result->status != CFG_FUNCTION_ERROR)
                    result->status = CFG_FUNCTION_OPEN;
            }
            break;
        }
        case INSN_RET:
            EDGE(CFG_EDGE_RUNTIME, 0, CFG_EDGE_RUNTIME_RESOLVED);
            break;
        case INSN_SYSCALL:
            EDGE(CFG_EDGE_RUNTIME, 0, CFG_EDGE_RUNTIME_RESOLVED);
            if (next < fn->addr + fn->size) EDGE(CFG_EDGE_FALLTHROUGH, next, CFG_EDGE_STATIC);
            break;
        case INSN_NORMAL:
            if (next < fn->addr + fn->size) EDGE(CFG_EDGE_FALLTHROUGH, next, CFG_EDGE_STATIC);
            break;
        case INSN_STOP:
            break;
            }
#undef EDGE
            tb.edge_count = out->edge_count - tb.first_edge;
            if (!push_tb(out, tb_cap, tb)) goto done;
            chunk_si = chunk_ei;
        }
    }
    result->tb_count = out->tb_count - result->first_tb;
    rc = 0;
done:
    if (ijmp_cache) {
        for (size_t i = 0; i < insns.n; i++) free(ijmp_cache[i]);
    }
    free(ijmp_cache);
    free(leader_bitmap);
    free(leaders.v);
    return rc;
}

typedef struct {
    const ElfFile *elf;
    const ElfPointerIndex *pointers;
} ReturnCode;

static bool return_proof_code(const void *data, uint64_t pc, uint8_t bytes[15],
                               size_t *size)
{
    const ReturnCode *source = data;
    const ElfFile *elf = source->elf;
    unsigned section;
    uint64_t offset;
    if (!elf_find_exec_section_for_range(elf, pc, 1, &section)) return false;
    *size = elf->sh[section].sh_size - (pc - elf->sh[section].sh_addr);
    if (*size > 15) *size = 15;
    if (!elf_function_file_offset(elf, pc, *size, section, &offset)) return false;
    size_t available = *size;
    *size = 0;
    while (*size < available &&
           elf_read_immutable_byte(source->pointers, pc + *size, bytes + *size))
        (*size)++;
    return *size != 0;
}

static bool immutable_transfer_target(const ReturnCode *source, const CfgTb *tb,
                                      const AddrVec *insns, uint64_t *target)
{
    if (tb->terminator != CFG_TB_INDIRECT_CALL &&
        tb->terminator != CFG_TB_INDIRECT_JUMP) return false;

    uint8_t bytes[15];
    size_t size;
    uint64_t pc = tb->terminator_pc;
    if (tb->end - pc != 6 || !return_proof_code(source, pc, bytes, &size) ||
        size < 6 || bytes[0] != 0xff ||
        bytes[1] != (tb->terminator == CFG_TB_INDIRECT_CALL ? 0x15 : 0x25))
        return false;

    /* Only the prefix-free RIP-relative near transfer is proven here. */
    uint32_t disp = (uint32_t)bytes[2] | (uint32_t)bytes[3] << 8 |
                    (uint32_t)bytes[4] << 16 | (uint32_t)bytes[5] << 24;
    uint64_t slot = tb->end + (int64_t)(int32_t)disp;
    if (!elf_read_immutable_pointer(source->pointers, slot, target) ||
        !return_proof_code(source, *target, bytes, &size)) return false;

    Insn first = cfg_decode_insn(bytes, size, *target, 0);
    if (first.kind == INSN_STOP || !cfg_insn_valid(bytes, first.len))
        return false;

    /* A relocation is not evidence for an overlapping instruction stream. */
    size_t at = addr_lower_bound(insns, *target);
    if (at < insns->n && insns->v[at] == *target) return true;
    if (at < insns->n && insns->v[at] - *target < first.len) return false;
    while (at && *target - insns->v[at - 1] < sizeof(bytes)) {
        uint64_t prev = insns->v[--at];
        if (!return_proof_code(source, prev, bytes, &size) ||
            cfg_decode_insn(bytes, size, prev, 0).len > *target - prev)
            return false;
    }
    return true;
}

static bool scan_root_range(RootScanRange *range, IjmpContext context)
{
    const uint8_t *code = range->code;
    size_t size = range->size;
    uint64_t base = range->addr;
    size_t constant_window = range->start, local_window = range->start;
    IjmpEntryScan entry_scan = {0};
    for (size_t off = range->start; off < range->end;) {
        Insn in = cfg_decode_insn(code, size, base, off);
        if (!in.len || in.len > range->end - off) return false;
        context.func_addr = in.addr;
        IjmpResult resolved;
        if (ijmp_resolve_next_bounded_pic_entry(&context, code + off,
                size - off, &entry_scan, &resolved)) {
            if (!addr_push(&range->roots, in.addr)) return false;
            for (size_t j = 0; j < resolved.count; j++) {
                if (!addr_push(&range->roots, resolved.targets[j])) return false;
            }
        }
        if (context.pointer_data && ijmp_resolve_cfi_entry(&context, code + off,
                                                    size - off, &resolved)) {
            for (size_t j = 0; j < resolved.count; j++) {
                if (!addr_push(&range->roots, resolved.targets[j])) return false;
            }
        }
        /* Expensive all-path analysis is demand-driven by a wide register
         * copy followed by RIP-relative LEA. Keep a bounded, aligned prefix
         * rather than guessing a function start from a prologue. */
        while (off - constant_window > 1024) {
            Insn first = cfg_decode_insn(code, size, base, constant_window);
            constant_window += first.len;
        }
        if (context.pointer_data && in.len == 3 && code[off] >= 0x48 &&
            code[off] <= 0x4f &&
            (code[off + 1] == 0x89 || code[off + 1] == 0x8b) &&
            (code[off + 2] >> 6) == 3 && size - off >= 10 &&
            code[off + 3] >= 0x48 && code[off + 3] <= 0x4f &&
            code[off + 4] == 0x8d && (code[off + 5] & 0xc7) == 5) {
            context.func_addr = base + constant_window;
            bool found = ijmp_resolve_split_cfi_entry(&context,
                    code + constant_window, size - constant_window,
                    off - constant_window, &resolved);
            size_t fallback = local_window > constant_window ?
                               local_window : constant_window;
            if (!found && fallback != constant_window) {
                context.func_addr = base + fallback;
                found = ijmp_resolve_split_cfi_entry(&context,
                        code + fallback, size - fallback,
                        off - fallback, &resolved);
            }
            if (found) {
                for (size_t j = 0; j < resolved.count; j++) {
                    if (!addr_push(&range->roots, resolved.targets[j])) return false;
                }
            }
        }
        off += in.len;
        if (resets_root_windows(in.kind)) {
            constant_window = off;
            local_window = off;
        }
        if (in.kind == INSN_CALL) local_window = off;
    }
    return true;
}

typedef struct {
    const IjmpContext *context;
    GArray *ranges;
    GMutex lock;
    guint next;
} RootScanWork;

static gpointer scan_root_ranges(gpointer data)
{
    RootScanWork *work = data;
    while (true) {
        g_mutex_lock(&work->lock);
        if (work->next == work->ranges->len) {
            g_mutex_unlock(&work->lock);
            break;
        }
        guint i = work->next++;
        g_mutex_unlock(&work->lock);
        RootScanRange *range = &g_array_index(work->ranges, RootScanRange, i);
        range->ok = scan_root_range(range, *work->context);
    }
    return NULL;
}

static bool collect_range_roots(GArray *ranges, const IjmpContext *context,
                                unsigned workers, AddrVec *roots)
{
    RootScanWork work = {.context = context, .ranges = ranges};
    GThread *threads[ROOT_SCAN_MAX_WORKERS - 1];
    guint count = 0;
    g_mutex_init(&work.lock);
    workers = MIN(MIN(workers, ROOT_SCAN_MAX_WORKERS), ranges->len);
    while (count + 1 < workers) {
        GThread *thread = g_thread_try_new("latc-cfg-root", scan_root_ranges,
                                          &work, NULL);
        if (!thread) break;
        threads[count++] = thread;
    }
    scan_root_ranges(&work);
    for (guint i = 0; i < count; i++) g_thread_join(threads[i]);
    g_mutex_clear(&work.lock);
    /* Merge after all proofs complete; scheduling never determines order. */
    for (guint i = 0; i < ranges->len; i++) {
        const RootScanRange *range = &g_array_index(ranges, RootScanRange, i);
        if (!range->ok) return false;
        for (size_t j = 0; j < range->roots.n; j++) {
            if (!addr_push(roots, range->roots.v[j])) return false;
        }
    }
    return true;
}

static void root_scan_range_clear(gpointer data)
{
    RootScanRange *range = data;
    free(range->roots.v);
}

static int discover_bounded_pic_roots(const ElfFile *elf,
                                      const IjmpSection *sections,
                                      size_t section_count,
                                      const AddrVec *program_insns, CfgProgram *out,
                                      size_t *tb_cap, AddrVec *proven_roots,
                                      GArray *ranges, unsigned workers)
{
    AddrVec roots = {0}, existing = {0};
    ElfPointerIndex *pointers = elf_pointer_index_new(elf);
    roots.cap = roots.n = elf_collect_ibt_lazy_plt(pointers, &roots.v);
    ReturnCode return_code = {elf, pointers};
    CfgReturnContext returns = {.read_code = return_proof_code, .data = &return_code,
                                .instruction_budget = 512, .call_depth = 4};
    int rc = -1;
    IjmpContext context = {
        .file = elf->data, .file_size = elf->size,
        .sections = sections, .section_count = section_count,
        .inbound = out->inbound, .inbound_count = out->inbound_count,
        .inbound_complete = true,
        .read_immutable_pointer = elf_read_immutable_pointer,
        .read_immutable_byte = elf_read_immutable_byte,
        .pointer_data = pointers,
        .return_context = &returns,
    };
    for (size_t i = 0; i < out->tb_count; i++) {
        const CfgTb *tb = &out->tbs[i];
        uint64_t target;
        if (!addr_push(&existing, tb->start) ||
            (pointers && immutable_transfer_target(&return_code, tb, program_insns,
                                                    &target) &&
             !addr_push(&roots, target))) goto done;
    }
    sort_unique(&existing);
    if (!collect_range_roots(ranges, &context, workers, &roots)) goto done;
    sort_unique(&roots);
    for (size_t i = 0; i < roots.n; i++) {
        uint64_t pc = roots.v[i];
        size_t at = addr_lower_bound(&existing, pc);
        if (at < existing.n && existing.v[at] == pc) {
            continue;
        }
        CfgTb tb = {
            .start = pc, .end = pc + 1, .terminator_pc = pc,
            .semantic_flags = CFG_TB_CODE64,
            .terminator = CFG_TB_FALLTHROUGH,
        };
        if (!push_tb(out, tb_cap, tb)) {
            goto done;
        }
    }
    if (proven_roots) {
        *proven_roots = roots;
        roots = (AddrVec){0};
    }
    rc = 0;
done:
    elf_pointer_index_free(pointers);
    free(roots.v);
    free(existing.v);
    return rc;
}

/* A terminal stack-failure call does not make the alignment gap executable.
 * Keep a decoded gap TB when an independent root or control-flow edge reaches
 * it, including code that calls or branches to other TBs in the same gap. */
static void mark_gap_tb(GHashTable *gaps, bool *unrooted, GArray *queue,
                        uint64_t pc)
{
    uintptr_t slot = (uintptr_t)g_hash_table_lookup(gaps, &pc);
    if (slot && unrooted[slot - 1]) {
        size_t i = slot - 1;
        unrooted[i] = false;
        g_array_append_val(queue, i);
    }
}

static void follow_gap_edges(const CfgProgram *p, size_t i, GHashTable *gaps,
                             bool *unrooted, GArray *queue)
{
    const CfgTb *tb = &p->tbs[i];
    for (size_t j = 0; j < tb->edge_count; j++) {
        const CfgProgramEdge *edge = &p->edges[tb->first_edge + j];
        if (edge->resolution == CFG_EDGE_STATIC) {
            mark_gap_tb(gaps, unrooted, queue, edge->to);
        }
    }
}

static void prune_noreturn_gaps(CfgProgram *p, const AddrVec *candidates,
                               const AddrVec *proven_roots)
{
    if (!candidates->n) return;
    GHashTable *gaps = g_hash_table_new(g_int64_hash, g_int64_equal);
    bool *unrooted = g_new0(bool, p->tb_count);
    GArray *queue = g_array_new(false, false, sizeof(size_t));
    for (size_t j = 0; j < candidates->n; j++) {
        size_t i = candidates->v[j];
        g_hash_table_insert(gaps, &p->tbs[i].start, (gpointer)(uintptr_t)(i + 1));
        unrooted[i] = true;
    }
    for (size_t i = 0; i < p->tb_count; i++) {
        if (!unrooted[i]) {
            mark_gap_tb(gaps, unrooted, queue, p->tbs[i].start);
            follow_gap_edges(p, i, gaps, unrooted, queue);
        }
    }
    for (size_t i = 0; i < proven_roots->n; i++) {
        mark_gap_tb(gaps, unrooted, queue, proven_roots->v[i]);
    }
    for (size_t j = 0; j < queue->len; j++) {
        follow_gap_edges(p, g_array_index(queue, size_t, j), gaps, unrooted, queue);
    }
    g_array_free(queue, true);
    g_hash_table_destroy(gaps);

    size_t out = 0, edges = 0, fn_at = 0, dropped = 0;
    for (size_t i = 0; i < p->tb_count; i++) {
        while (fn_at < p->function_count && p->functions[fn_at].first_tb <= i) {
            p->functions[fn_at++].first_tb -= dropped;
        }
        if (unrooted[i]) {
            p->functions[fn_at - 1].tb_count--;
            dropped++;
            continue;
        }
        CfgTb tb = p->tbs[i];
        if (tb.edge_count) {
            memmove(&p->edges[edges], &p->edges[tb.first_edge],
                    tb.edge_count * sizeof(*p->edges));
        }
        tb.first_edge = edges;
        edges += tb.edge_count;
        p->tbs[out++] = tb;
    }
    while (fn_at < p->function_count) p->functions[fn_at++].first_tb -= dropped;
    p->tb_count = out;
    p->edge_count = edges;
    g_free(unrooted);
}

static int load_exec_ranges(const ElfFile *elf, CfgProgram *program)
{
    program->exec_ranges = calloc(elf->eh->e_shnum,
                                  sizeof(*program->exec_ranges));
    if (!program->exec_ranges) return -1;
    for (unsigned i = 0; i < elf->eh->e_shnum; i++) {
        const Elf64_Shdr *section = &elf->sh[i];
        if (!elf_executable_section(elf, i) || !section->sh_size ||
            section->sh_type == SHT_NOBITS) continue;
        program->exec_ranges[program->exec_range_count++] = (CfgExecRange){
            .start = section->sh_addr,
            .size = section->sh_size,
        };
    }
    return 0;
}

int cfg_load_exec_ranges(const char *path, CfgProgram *program,
                          char *error, size_t error_size)
{
    if (!path || !program) return -1;
    memset(program, 0, sizeof(*program));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    bool pe = fd >= 0 && lat_pe_image_has_magic_fd_v2(fd);
    if (pe) {
        LatPeImageV2 image;
        int rc = lat_pe_image_read_x86_fd_v2(fd, &image, error, error_size);
        close(fd);
        if (rc) return rc;
        program->exec_ranges = calloc(image.section_count,
                                       sizeof(*program->exec_ranges));
        if (!program->exec_ranges) return -1;
        for (uint16_t i = 0; i < image.section_count; i++) {
            const LatPeSectionV2 *section = &image.sections[i];
            uint32_t size = lat_pe_section_exec_size_v2(section);
            if (!size) continue;
            program->exec_ranges[program->exec_range_count++] = (CfgExecRange) {
                .start = image.preferred_base + section->rva, .size = size,
            };
        }
        return 0;
    }
    if (fd >= 0) close(fd);
    ElfFile elf = {0};
    elf_load(path, &elf);
    int rc = load_exec_ranges(&elf, program);
    elf_free(&elf);
    if (rc) {
        if (error && error_size) {
            snprintf(error, error_size, "ELF executable ranges: %s",
                     strerror(errno));
        }
        cfg_program_destroy(program);
    }
    return rc;
}

static uint64_t cfg_phase_time(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static uint64_t cfg_phase_elapsed(uint64_t *start)
{
    if (!*start) return 0;
    uint64_t now = cfg_phase_time();
    uint64_t elapsed = now ? now - *start : 0;
    *start = now;
    return elapsed;
}

int cfg_analyze_elf(const char *path, const CfgAnalyzeOptions *options,
                    CfgProgram *program, char *error, size_t error_size)
{
    if (!path || !program) return -1;
    memset(program, 0, sizeof(*program));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    bool pe = fd >= 0 && lat_pe_image_has_magic_fd_v2(fd);
    if (fd >= 0) close(fd);
    if (pe) {
        if (error && error_size) {
            snprintf(error, error_size,
                     "PE compilation requires an explicit exact TB set; static CFG is unsupported");
        }
        errno = ENOTSUP;
        return -1;
    }
    ElfFile elf = {0};
    FuncVec funcs = {0};
    AddrVec program_insns = {0}, direct_targets = {0};
    AddrVec gap_candidates = {0}, proven_roots = {0};
    PltLookup plt = {0};
    DecodedFunction *decoded = NULL;
    IjmpSection *sections = NULL;
    g_autoptr(GArray) root_ranges = NULL;
    bool resolve_tables = !options || options->resolve_jump_tables;
    unsigned root_workers = options ? options->root_workers : 0;
    const char *source = NULL;
    size_t function_cap = 0, tb_cap = 0, edge_cap = 0;
    const char *phase_timing = getenv("LATC_CFG_PHASE_TIMING");
    uint64_t phase = phase_timing && !strcmp(phase_timing, "1") ?
        cfg_phase_time() : 0;
    uint64_t load_us = 0, decode_us = 0, inbound_us = 0, ranges_us = 0;
    uint64_t functions_us = 0, roots_us = 0;
    int rc = -1;

    /* The imported ELF reader reports malformed input fatally. Validated callers
     * use this API today; converting parser failures to diagnostics is tracked
     * before exposing latc to untrusted files. */
    elf_load(path, &elf);
    funcs_load_all(&elf, &funcs, &source);
    (void)source;
    load_us = cfg_phase_elapsed(&phase);
    decoded = calloc(funcs.n, sizeof(*decoded));
    if (!decoded && funcs.n) goto out;
    if (collect_program_insns_and_direct_targets(
            &elf, &funcs, decoded, &program_insns, &direct_targets, &plt)) goto out;
    decode_us = cfg_phase_elapsed(&phase);
    if (resolve_tables) {
        root_ranges = g_array_new(FALSE, FALSE, sizeof(RootScanRange));
        g_array_set_clear_func(root_ranges, root_scan_range_clear);
    }
    if (collect_inbound(&elf, &funcs, decoded, program, root_ranges,
                        resolve_tables && root_workers > 1)) {
        goto out;
    }
    inbound_us = cfg_phase_elapsed(&phase);
    size_t section_count = 0;
    sections = elf_build_ijmp_sections(&elf, &section_count);
    if (load_exec_ranges(&elf, program)) goto out;
    ranges_us = cfg_phase_elapsed(&phase);

    for (size_t i = 0; i < funcs.n; i++) {
        CfgProgramFunction fn = {
            .name = strdup(funcs.v[i].name),
            .start = funcs.v[i].addr,
            .size = funcs.v[i].size,
        };
        if (!fn.name) goto out;
        int ar = analyze_function(&elf, &funcs, sections, section_count,
                                  &program_insns, &direct_targets, &funcs.v[i],
                                  &decoded[i],
                                  resolve_tables,
                                  program, &tb_cap, &edge_cap, &fn);
        if (ar < 0) { free(fn.name); goto out; }
        if (ar > 0) { free(fn.name); continue; }
        if (decoded[i].noreturn_gap) {
            for (size_t j = fn.first_tb; j < fn.first_tb + fn.tb_count; j++) {
                if (program->tbs[j].start >= decoded[i].noreturn_gap &&
                    !addr_push(&gap_candidates, j)) {
                    free(fn.name);
                    goto out;
                }
            }
        }
        if (fn.status == CFG_FUNCTION_OPEN) program->open_function_count++;
        if (fn.status == CFG_FUNCTION_ERROR) program->error_function_count++;
        if (!push_function(program, &function_cap, fn)) { free(fn.name); goto out; }
    }
    functions_us = cfg_phase_elapsed(&phase);
    if (resolve_tables &&
        discover_bounded_pic_roots(&elf, sections, section_count, &program_insns,
                                   program, &tb_cap,
                                   gap_candidates.n ? &proven_roots : NULL,
                                   root_ranges, root_workers)) {
        goto out;
    }
    prune_noreturn_gaps(program, &gap_candidates, &proven_roots);
    roots_us = cfg_phase_elapsed(&phase);
    rc = 0;
out:
    if (decoded) {
        for (size_t i = 0; i < funcs.n; i++) {
            free(decoded[i].insns.v);
            free(decoded[i].insn_addrs.v);
            free(decoded[i].insn_bitmap);
        }
    }
    free(decoded);
    free(program_insns.v);
    free(direct_targets.v);
    free(gap_candidates.v);
    free(proven_roots.v);
    gotplt_free_symbols(&plt.symbols);
    free(plt.entries.v);
    free(sections);
    funcs_free(&funcs);
    elf_free(&elf);
    if (!rc && phase) {
        uint64_t cleanup_us = cfg_phase_elapsed(&phase);
        fprintf(stderr, "latc: cfg_phases pid=%ld load_us=%" PRIu64
                " decode_us=%" PRIu64 " inbound_us=%" PRIu64
                " ranges_us=%" PRIu64 " functions_us=%" PRIu64
                " roots_us=%" PRIu64 " cleanup_us=%" PRIu64 "\n",
                (long)getpid(), load_us, decode_us, inbound_us, ranges_us,
                functions_us, roots_us, cleanup_us);
    }
    if (rc && error && error_size) {
        snprintf(error, error_size, "CFG analysis failed: %s", strerror(errno));
        cfg_program_destroy(program);
    }
    return rc;
}

void cfg_program_destroy(CfgProgram *p)
{
    if (!p) return;
    for (size_t i = 0; i < p->function_count; i++) free(p->functions[i].name);
    free(p->functions); free(p->tbs); free(p->edges); free(p->exec_ranges);
    free(p->inbound);
    memset(p, 0, sizeof(*p));
}

bool cfg_program_address_is_executable(const CfgProgram *p, uint64_t address)
{
    for (size_t i = 0; i < p->exec_range_count; i++) {
        const CfgExecRange *range = &p->exec_ranges[i];
        if (address >= range->start && address - range->start < range->size)
            return true;
    }
    return false;
}

const char *cfg_tb_term_name(CfgTbTerm t)
{
    static const char *names[] = {"fallthrough", "call", "icall", "jcc", "jmp",
        "ijmp", "ret", "syscall", "stop"};
    return (unsigned)t < sizeof(names) / sizeof(names[0]) ? names[t] : "unknown";
}

const char *cfg_program_edge_kind_name(CfgProgramEdgeKind k)
{
    static const char *names[] = {"fall", "true", "false", "jmp", "call",
        "return", "case", "runtime"};
    return (unsigned)k < sizeof(names) / sizeof(names[0]) ? names[k] : "unknown";
}

const char *cfg_function_status_name(CfgFunctionStatus s)
{
    static const char *names[] = {"ok", "open", "error"};
    return (unsigned)s < sizeof(names) / sizeof(names[0]) ? names[s] : "unknown";
}
