/*
 * SPDX-FileCopyrightText: 2021-2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/**
 * @file aot.c
 * @author wwq <weiwenqiang@mail.ustc.edu.cn>
 * @brief AOT optimization
 */
#include "tb-dump.h"
#include "qemu-def.h"
#include "segment.h"
#include "aot.h"
#include "aot-version.h"
#include "aot_exit.h"
#include <stdlib.h>
#include <math.h>
#include "latx-options.h"
#include "translate.h"
#include "tunnel_lib.h"
#include "qemu.h"
#include "lsenv.h"
#include "file_ctx.h"
#include "aot_reader.h"
#include "aot_merge.h"
#include "aot_recover_tb.h"
#include "aot_smc.h"
#include "latc_native_export.h"
#include "aot_page.h"
#include "../translator/tr-vpaes.h"
#include "crypto/aes.h"
#include<sys/syscall.h>
#include "exec/translate-all.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "tcg/tcg.h"
#include "latx-config.h"
#include "latx-disassemble-trace.h"
#include "latx-smc.h"
#ifdef CONFIG_LATX_AOT
/* Tbs vector with @tb_num@ elements. */
static TranslationBlock **tb_vector;
static int tb_num;
static GArray *compile_keys;
static int curr_lib_tb_num;
/* TB insertion/recovery is serialized; flush resets under exclusive. */
static uint64_t aot_dynamic_tb_count;
static uint64_t aot_total_tb_count;
/* Compare function used to sort tb_vector. */
static int tb_cmp(const void *a, const void *b)
{
    TranslationBlock *pa = *(TranslationBlock **)a;
    TranslationBlock *pb = *(TranslationBlock **)b;
    if (pa->pc > pb->pc) {
        return 1;
    } else if (pa->pc < pb->pc) {
        return -1;
    }
    uint32_t a_cflags = pa->cflags & CF_PARALLEL;
    uint32_t b_cflags = pb->cflags & CF_PARALLEL;
    return a_cflags > b_cflags ? 1 : (a_cflags < b_cflags ? -1 : 0);
}

/* Segment info vector with @seg_num@ elements. */
seg_info **seg_info_vector;
static int seg_info_num;
static int curr_lib_seg_num;
static char *curr_lib_name;
static char curr_aot_file_name[PATH_MAX];
uintptr_t table_end_addr;
const char *aot_process_profile = "browser";

void aot_compile_key_add(target_ulong pc, uint32_t cflags,
                         uint16_t bool_flags)
{
    if (!compile_keys) {
        compile_keys = g_array_new(FALSE, FALSE, sizeof(tb_tmp_message));
    }
    tb_tmp_message message = {
        .pc = pc,
        .cflags = cflags,
        .bool_flags = bool_flags,
    };
    g_array_append_val(compile_keys, message);
}

static uint64_t latc_monotonic_ns(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) ? 0 :
        (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void aot_set_process_profile(int argc, char **argv)
{
    bool gpu = false;
    bool renderer = false;
    bool utility = false;

    aot_process_profile = "browser";
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--type=gpu-process")) {
            gpu = true;
        } else if (!strcmp(argv[i], "--type=renderer")) {
            renderer = true;
        } else if (!strcmp(argv[i], "--type=utility")) {
            utility = true;
        }
    }
    if (gpu) {
        aot_process_profile = "gpu";
        return;
    }
    if (renderer) {
        aot_process_profile = "renderer";
        return;
    }
    if (!utility) {
        return;
    }
    aot_process_profile = "utility";
    for (int i = 0; i < argc; i++) {
        if (!strncmp(argv[i], "--utility-sub-type=", 19)) {
            if (strstr(argv[i], "NetworkService")) {
                aot_process_profile = "utility-network";
            } else if (strstr(argv[i], "StorageService")) {
                aot_process_profile = "utility-storage";
            }
            return;
        }
    }
}

/* Helper functions used to dump tbs in hash table to a vector */
static void do_tb_count(void *p, uint32_t hash, void *userp)
{
    tb_num++;
}

static char not_required_tb(TranslationBlock *tb) 
{
    if (tb == NULL
            || tb->icount == 0
            || (tb->bool_flags & (IS_AOT_TB | IS_TUNNEL_LIB))
            || (tb->cflags & CF_INVALID)) {
        return true;
    }
    if (page_get_page_state(tb->pc) == PAGE_SMC) {
        return true;
    }
    return false;
}

static int record_index;
/* static target_ulong pre_tb_pc; */
static void do_tb_record(void *p, uint32_t hash, void *userp)
{
    assert(record_index < tb_num);
    TranslationBlock *tb = (TranslationBlock *)p;
    if (not_required_tb(tb)) {
        tb_num--;
        return;
    }
    tb_vector[record_index++] = (TranslationBlock *)p;
}

/* Basic Block relocation table with @rel_entry_num elements. */
__thread aot_rel *rel_table;
static __thread int rel_entry_num;
static __thread int rel_table_capacity;
int add_rel_entry(aot_rel_kind kind, uint32_t **tc_offset,
                  uint32_t **rel_slots_num, uint32_t x86_rip_offset,
                  target_ulong extra_addend)
{
    if (!in_pre_translate) {
        assert(0);
    }
    if (rel_table_capacity == 0) {
        rel_table_capacity = 10000;
        rel_entry_num = 0;
        rel_table = (aot_rel *)malloc(rel_table_capacity * sizeof(aot_rel));
        assert(rel_table);
    } else if (rel_table_capacity == rel_entry_num) {
        rel_table_capacity <<= 1;
        rel_table =
            (aot_rel *)realloc(rel_table, rel_table_capacity * sizeof(aot_rel));
    }
    int i = rel_entry_num++;
    assert(rel_entry_num <= rel_table_capacity);
    rel_table[i].kind = kind;
    rel_table[i].x86_rip_offset = x86_rip_offset;
    rel_table[i].extra_addend = extra_addend;
    /* wait for patching by "ir2_relocate" */
    *tc_offset = &rel_table[i].tc_offset;
    *rel_slots_num = &rel_table[i].rel_slots_num;
    return i;
}

int aot_rel_table_checkpoint(void)
{
    return rel_entry_num;
}

void aot_rel_table_rollback(int checkpoint)
{
    assert(checkpoint >= 0 && checkpoint <= rel_entry_num);
    rel_entry_num = checkpoint;
}

aot_rel *aot_rel_table_release(int *count)
{
    aot_rel *entries = rel_table;
    *count = rel_entry_num;
    rel_table = NULL;
    rel_entry_num = 0;
    rel_table_capacity = 0;
    return entries;
}

void aot_rel_table_merge(aot_rel *entries, int count,
                         TranslationBlock **tbs, int tb_count)
{
    if (!count) {
        free(entries);
        return;
    }
    int base = rel_entry_num;
    int required = base + count;
    if (rel_table_capacity < required) {
        int capacity = rel_table_capacity ? rel_table_capacity : 10000;
        while (capacity < required) {
            capacity <<= 1;
        }
        rel_table = realloc(rel_table, capacity * sizeof(*rel_table));
        assert(rel_table);
        rel_table_capacity = capacity;
    }
    memcpy(rel_table + base, entries, count * sizeof(*entries));
    rel_entry_num = required;
    for (int i = 0; i < tb_count; i++) {
        if (tbs[i]->s_data->rel_start >= 0) {
            tbs[i]->s_data->rel_start += base;
            tbs[i]->s_data->rel_end += base;
        }
    }
    free(entries);
}

#ifdef CONFIG_LATX_TU
void fix_rel_entry(int fix_id, uint32_t tc_offset)
{
    rel_table[fix_id].tc_offset = tc_offset;
}
#endif

/* Position where aot file is loaded. */
void *aot_buffer;
aot_file_info *aot_buffer_all;
int aot_buffer_all_num;
/* Where the aot relocation table is loaded in buffer. */
aot_rel *aot_rel_table;
uint32_t aot_rel_entry_num;

/* Integration tests use this marker to reject JIT fallback on hot AOT runs. */
static void aot_test_mark_loaded(const char *lib_name)
{
    const char *marker = getenv("LATX_TEST_AOT_LOAD_MARKER");
    int fd;

    if (!marker) {
        return;
    }
    fd = open(marker, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        return;
    }
    if (write(fd, lib_name, strlen(lib_name)) < 0 ||
        write(fd, "\n", 1) < 0) {
        close(fd);
        return;
    }
    close(fd);
}

void mk_aot_dir(char * pathname)
{
    for (int i = 0; i < strlen(pathname); i++) {
	if (pathname[i] == '/') {
	    int ret = 0;
	    pathname[i] = '\0';
	    if (strlen(pathname) && access(pathname, R_OK) < 0) {
	    	ret = mkdir(pathname, 0777);
		if (ret) {
		    qemu_log_mask(LAT_LOG_AOT, "%s errno %d, pathname %s\n",
		    __func__, errno, pathname);
	    	}
	    }
	    pathname[i] = '/';
	}
    }
}

/*
 * Prepare all TBs which will be handled later.
 * 1. Calculate TBs number.
 * 2. Allocate memory to store these TBs.
 * 3. Sort this vector and remove SMC.
 * 4. Remove duplicate TB.
*/
static void get_tb(void)
{
    tb_num = 0;
    record_index = 0;
    qht_iter(&tb_ctx.htable, do_tb_count, NULL);
    tb_vector =
        (TranslationBlock **)malloc(tb_num * sizeof(TranslationBlock *));
    assert(tb_vector);
    qht_iter(&tb_ctx.htable, do_tb_record, NULL);
    if (tb_num == 0) {
        return;
    }
    qsort(tb_vector, tb_num, sizeof(TranslationBlock *), tb_cmp);
}

/* Prepare segment infomation. */ 
static void get_seg_infomation(void)
{
    seg_info_num = get_segment_num();
    if (seg_info_num == 0) {/*not need create aot*/
       return;
    }
    seg_info_vector = (seg_info **)malloc(seg_info_num * sizeof(seg_info *));
    assert(seg_info_vector);
    do_segment_record(seg_info_vector);
}

static int page_count;
static page_table_info *aot_page_table;
static const size_t aot_max_page_count = 204800;

static struct aot_header *get_aot_buffer(int first_seg_in_lib,
        int end_seg_in_lib)
{
    curr_lib_seg_num = end_seg_in_lib - first_seg_in_lib;
    page_count = 0;
    for (int i = first_seg_in_lib; i < end_seg_in_lib; i++) {
        seg_info *seg = seg_info_vector[i];
        page_count += (seg->seg_end - seg->seg_begin + TARGET_PAGE_SIZE)
            / TARGET_PAGE_SIZE;
    }
    if (page_count > aot_max_page_count) {
        qemu_log_mask(LAT_LOG_AOT,
            "aot page count %d exceeds limit %zu, skip aot\n",
            page_count, aot_max_page_count);
        page_count = aot_max_page_count;
        return NULL;
    }
    /*
     * Allocate memory to store aot infomation(metadata infomation, code cache
     * excluded). Then we will write entire buffer into aot file. */
    size_t aot_buffer_size =
        sizeof(struct aot_header) +                 /* AOT header size */
        sizeof(struct aot_segment) * curr_lib_seg_num + /* AOT segment table size */
        sizeof(struct page_table_info) * page_count + /* AOT page table */
        PATH_MAX * curr_lib_seg_num +                   /* AOT segment name size */
        sizeof(struct aot_tb) * tb_num +            /* AOT tb table size */
        sizeof(struct aot_rel) * rel_entry_num +/* AOT rel table size */
        256;                                      /* extra alignment bytes. */
    return (struct aot_header *)malloc(aot_buffer_size);
}

/* 1. Fill segment table. */ 
/* 2. Save lib name to string table */
/* return the end address of string table */
static void fill_seg_table(int seg_info_begin, int seg_info_end,
        struct aot_header *p_header, struct aot_segment *p_segments)
{
    uint8_t aot_file_type = p_header->aot_file_type;
    int seg_num_in_file = seg_info_end - seg_info_begin;
    p_header->segments_num = seg_num_in_file;
    p_header->segment_table_offset =
        (uintptr_t)p_segments - (uintptr_t)p_header;
    aot_page_table = (page_table_info *)(p_segments + seg_num_in_file);
    /* aot_page_table = (page_table_info *)ROUND_UP((uintptr_t)aot_page_table, 8); */
    char *aot_x86_lib_names = (char *)(aot_page_table + page_count);
    /* @last_name: Temp pointer points last handled x86 lib file name.
     * @curr_name: Temp pointer points current handled x86 lib file name. */
    char *last_name = aot_x86_lib_names;
    char *curr_name = aot_x86_lib_names;
    int page_index = 0;
    for (int i = seg_info_begin; i < seg_info_end; i++) {
        seg_info *curr_seg_info = seg_info_vector[i];
        int seg_id_in_lib = i - seg_info_begin;
        memcpy(&p_segments[seg_id_in_lib].details, curr_seg_info, sizeof(seg_info));
        if (option_debug_aot) {
            fprintf(
                    stderr,
                    "Gen seg name %s offset 0x" TARGET_FMT_lx
                    ", p_segments.details %p details.file_offset 0x"
                    TARGET_FMT_lx "\n",
                    curr_seg_info->file_name, curr_seg_info->file_offset,
                    &p_segments[seg_id_in_lib].details, 
                    p_segments[seg_id_in_lib].details.file_offset);
        }

        if (last_name == curr_name ||
            strcmp(last_name, curr_seg_info->file_name)) {
            strcpy(curr_name, curr_seg_info->file_name);
            last_name = curr_name;
            curr_name += strlen(curr_seg_info->file_name) + 1;
        }

        p_segments[seg_id_in_lib].aot_file_type = aot_file_type;
        p_segments[seg_id_in_lib].lib_name_offset =
            (uintptr_t)last_name - (uintptr_t)p_header;
        p_segments[seg_id_in_lib].segment_tbs_num = 0;
        p_segments[seg_id_in_lib].page_table_offset = 
            (uintptr_t)(aot_page_table + page_index) - (uintptr_t)p_header;
        page_index += (curr_seg_info->seg_end - curr_seg_info->seg_begin
                + TARGET_PAGE_SIZE) / TARGET_PAGE_SIZE;
    }
    table_end_addr = (uintptr_t)curr_name;
}

static aot_segment *find_seg(target_ulong target_seg_begin,
        aot_segment *p_segments)
{
    aot_segment *curr_seg;
    curr_seg = p_segments;
    int jj;
    for (jj = 0; jj < curr_lib_seg_num; jj++) {
        if (curr_seg->details.seg_begin == target_seg_begin) {
            break;
        }
        curr_seg++;
    }
    if (jj == curr_lib_seg_num) {
        return NULL;
    }
    return curr_seg;
}

static inline int create_aot_tb(aot_tb *curr_aot_tb, TranslationBlock *tb, 
        aot_segment *curr_seg, aot_segment *p_segments)
{
#ifdef CONFIG_LATX_TU
    curr_aot_tb->tu_id = tb->s_data->tu_id;
    curr_aot_tb->offset_in_tu = tb->s_data->offset_in_tu;
    if (is_tu_tb(tb)) {
        curr_aot_tb->tu_search_addr_offset = tb->tu_search_addr_offset;
    }
#endif
    curr_aot_tb->curr_pc = tb->pc;
    curr_aot_tb->lazypc[0] = tb->lazypc[0];
    curr_aot_tb->lazypc[1] = tb->lazypc[1];
    curr_aot_tb->canlink[0] = tb->canlink[0];
    curr_aot_tb->canlink[1] = tb->canlink[1];
    curr_aot_tb->jmp_stub_target_arg[0] = tb->jmp_stub_target_arg[0];
    curr_aot_tb->jmp_stub_target_arg[1] = tb->jmp_stub_target_arg[1];
    curr_aot_tb->next_tb_pc_offset = -1;
    curr_aot_tb->target_tb_pc_offset = -1;
    if (use_tu_jmp(tb)) {
        curr_aot_tb->tu_jmp[0] = tb->tu_jmp[0];
        curr_aot_tb->tu_jmp[1] = tb->tu_jmp[1];
        curr_aot_tb->tu_unlink.ins = tb->tu_unlink.ins;
        curr_aot_tb->tu_unlink.stub_offset = tb->tu_unlink.stub_offset;
    } else {
        curr_aot_tb->jmp_indirect = tb->jmp_indirect;
        curr_aot_tb->jmp_target_arg[0] = tb->jmp_target_arg[0];
        curr_aot_tb->jmp_target_arg[1] = tb->jmp_target_arg[1];
        curr_aot_tb->jmp_reset_offset[0] = tb->jmp_reset_offset[0];
        curr_aot_tb->jmp_reset_offset[1] = tb->jmp_reset_offset[1];
        curr_aot_tb->jmp_stub_reset_offset[0] = tb->jmp_stub_reset_offset[0];
        curr_aot_tb->jmp_stub_reset_offset[1] = tb->jmp_stub_reset_offset[1];
        if (!use_indirect_jmp(tb)) {
            uint8_t last_ir1_type = tb->s_data->last_ir1_type;
            if ((last_ir1_type == IR1_TYPE_BRANCH)
                    && tb->s_data->next_pc < curr_seg->details.seg_end
                    && tb->s_data->next_pc >= curr_seg->details.seg_begin) {
                curr_aot_tb->next_tb_pc_offset =
                    tb->s_data->next_pc - curr_seg->details.seg_begin;
            }
            if ((last_ir1_type == IR1_TYPE_BRANCH
                        || last_ir1_type == IR1_TYPE_CALL
                        || last_ir1_type == IR1_TYPE_JUMP)
                    && tb->s_data->target_pc < curr_seg->details.seg_end
                    && tb->s_data->target_pc >= curr_seg->details.seg_begin) {
                curr_aot_tb->target_tb_pc_offset =
                    tb->s_data->target_pc - curr_seg->details.seg_begin;
            }
        }
    }

    curr_aot_tb->icount = tb->icount;
#ifdef CONFIG_LATX_PROFILER
    curr_aot_tb->profile_nr_code = GET_TB_PROFILE(tb, nr_code);
#endif
    curr_aot_tb->tu_size = tb->s_data->tu_size;
    curr_aot_tb->offset_in_segment =
        tb->pc - curr_seg->details.seg_begin;
    assert(curr_aot_tb->offset_in_segment < 
            curr_seg->details.seg_end - curr_seg->details.seg_begin);
    curr_aot_tb->tb_cache_addr = (void *)tb->tc.ptr;
    curr_aot_tb->tb_cache_size = tb->tc.size;
    curr_aot_tb->size = tb->size;
    curr_aot_tb->flags = tb->flags;
    curr_aot_tb->cflags = tb->cflags;
    curr_aot_tb->rel_start_index = tb->s_data->rel_start;
    curr_aot_tb->rel_end_index = tb->s_data->rel_end;
    curr_aot_tb->first_jmp_align = tb->first_jmp_align;
    curr_aot_tb->last_ir1_type = tb->s_data->last_ir1_type;
    /* AOT_STATS_COUNTED is runtime-only state. */
    curr_aot_tb->bool_flags =
        (tb->bool_flags & ~AOT_STATS_COUNTED) | IS_AOT_TB;
    curr_aot_tb->eflag_use = tb->eflag_use;
    #ifdef CONFIG_LATX_INSTS_PATTERN
    curr_aot_tb->eflags_target_arg[0] = tb->eflags_target_arg[0];
    curr_aot_tb->eflags_target_arg[1] = tb->eflags_target_arg[1];
    curr_aot_tb->eflags_target_arg[2] = tb->eflags_target_arg[2];
    #endif
#if defined(CONFIG_LATX_JRRA) || defined(CONFIG_LATX_JRRA_STACK)
    if ((tb->bool_flags & IS_ENABLE_JRRA) && tb->return_target_ptr) {
        curr_aot_tb->return_target_ptr_offset =
            (uintptr_t)tb->return_target_ptr -
                (uintptr_t)tb->tc.ptr;
    } else {
        curr_aot_tb->return_target_ptr_offset = 0;
    }
    curr_aot_tb->next_86_pc_offset =
        tb->next_86_pc - curr_seg->details.seg_begin;
#endif
    /* Dump this tb info for debug */
    if (option_debug_aot) {
        qemu_log_mask(LAT_LOG_AOT, "Tb 0x" TARGET_FMT_lx
                " offset_in_seg 0x%-8x tc_size 0x%x\n",
                tb->pc, curr_aot_tb->offset_in_segment,
                curr_aot_tb->tb_cache_size);
    }
#ifndef CONFIG_LATX_LAZYLINK
    for (int k = 0; k < 2; k++) {
        if (!use_tu_jmp(tb) && (curr_aot_tb->jmp_reset_offset[k] !=
                    TB_JMP_RESET_OFFSET_INVALID)) {
            uint32_t *p_insn =
                (uint32_t *)(curr_aot_tb->tb_cache_addr +
                        curr_aot_tb->jmp_target_arg[k]);
            if (((*p_insn) & 0xfc000000) != 0x50000000 &&
                    !(((*p_insn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
                        (*(p_insn + 1) & 0xfc000000) == 0x4c000000)) {/* jirl */
                qemu_log_mask(LAT_LOG_AOT,
                        "Error! jmp_reset_offset is not B or jirl insn\n");
                return -1;
            }
        }
    }
#endif
    return 0;
}

static void init_page_table(struct aot_segment *p_segments, aot_header *p_header) 
{
    aot_segment curr_seg;
    for (int i = 0; i < curr_lib_seg_num; i++) {
        curr_seg = p_segments[i];
        int curr_seg_page_num = (curr_seg.details.seg_end
                - curr_seg.details.seg_begin
                + TARGET_PAGE_SIZE) / TARGET_PAGE_SIZE;
        page_table_info *pt = 
            (page_table_info *)(curr_seg.page_table_offset + (uintptr_t)p_header);
        for (int j = 0; j < curr_seg_page_num; j++) {
            pt[j].tb_num_in_page = 0;
            pt[j].tb_num_in_page_parallel = 0;
        }
    }
}

static void fill_page_table(struct aot_segment *curr_seg, aot_header *p_header,
        struct aot_tb *curr_aot_tb)
{
    page_table_info *pt = (page_table_info *)(curr_seg->page_table_offset + (uintptr_t)p_header);
    int curr_page_id = curr_aot_tb->offset_in_segment / TARGET_PAGE_SIZE;
    assert(curr_aot_tb->offset_in_segment <
            (curr_seg->details.seg_end - curr_seg->details.seg_begin));
    if (curr_aot_tb->cflags & CF_PARALLEL) {
        if (pt[curr_page_id].tb_num_in_page_parallel++ == 0) {
            pt[curr_page_id].page_tbs_offset_parallel = 
                (uintptr_t) curr_aot_tb - (uintptr_t)p_header;
        }
    } else {
        if (pt[curr_page_id].tb_num_in_page++ == 0) {
            pt[curr_page_id].page_tbs_offset = 
                (uintptr_t) curr_aot_tb - (uintptr_t)p_header;
        }
    }
}

static unsigned long fill_tb_table(struct aot_tb *p_aot_tbs, 
        aot_header *p_header, aot_segment *p_segments)
{
    /* fill in aot tbs table. We use two pointers to finish this work,
     * @curr_seg points current segment where current tbs will store.
     * @curr_tb points current handled aot_tb, if it's in the range of @curr_seg
     * then we can mark it as the element of @curr_seg. Otherwise we should
     * move @curr_seg to the next one. */

    struct aot_segment *curr_seg = p_segments;
    struct aot_tb *curr_aot_tb = p_aot_tbs;
    unsigned long total_code_cache_size = 0;

    curr_lib_tb_num = 0;
    uint32_t parallel_tb_num = 0;
    for (int i = 0; i < tb_num;) {
        if (tb_vector[i] == NULL) {
            i++;
            continue;
        }
        if (tb_vector[i]->cflags & CF_PARALLEL) {
            parallel_tb_num++;
        }
        seg_info *curr_tb_seg = segment_tree_lookup(tb_vector[i]->pc);
        /* Tbs in tb_vector are sorted according to it's x86 pc, and segments
         * in seg_info_table are also sorted according to pc. So if we handle
         * tb increasingly, current tb can ONLY be in `curr_seg` or after
         * `curr_seg` */
        if (!curr_tb_seg) {
            i++;
            continue;
        }
        curr_seg = find_seg(curr_tb_seg->seg_begin, p_segments);
        if (curr_seg == NULL) {
            i++;
            continue;
        }

        assert(curr_tb_seg->seg_begin >= curr_seg->details.seg_begin);

        /* If current tb is in current seg, there are two cases:
         * 1. current tb(tb_vector[i]) is the first tb in curr_seg, we should
         *    fill in curr_seg->segment_tbs_offset.
         * 2. Oherwise.
         * In both two cases we should update curr_seg->segment_tb_num. */
        if (curr_tb_seg->seg_begin == curr_seg->details.seg_begin) {
            curr_lib_tb_num++;
            if (curr_seg->segment_tbs_num++ == 0) {
                curr_seg->segment_tbs_offset =
                    (uintptr_t)curr_aot_tb - (uintptr_t)p_header;
                /* Dump this segment info for debug. */
                if (option_debug_aot) {
                    qemu_log_mask(LAT_LOG_AOT, "-----------------------------------------\n");
                    qemu_log_mask(LAT_LOG_AOT,
                            "Seg: %-20s file_off_addr %p file_offset:0x" TARGET_FMT_lx
                            " tbs_offset %x\n",
                            (char *)p_header + curr_seg->lib_name_offset,
                            &curr_seg->details,
                            curr_seg->details.file_offset,
                            curr_seg->segment_tbs_offset);
                    qemu_log_mask(LAT_LOG_AOT, "-----------------------------------------\n");
                }
            }
            /* Construct a aot_tb. */
            if(create_aot_tb(curr_aot_tb, tb_vector[i], curr_seg, p_segments)) {
                return 0;
            }
            assert(tb_vector[i]->pc >= curr_seg->details.seg_begin && 
                    tb_vector[i]->pc < curr_seg->details.seg_end);

            fill_page_table(curr_seg, p_header, curr_aot_tb);

#ifdef CONFIG_LATX_TU
            if (curr_aot_tb->is_first_tb) {
                total_code_cache_size += curr_aot_tb->tu_size;
            }
#else
            total_code_cache_size += curr_aot_tb->tu_size;
#endif
            curr_aot_tb++;
            i++;
        } else {
            if (option_debug_aot)
                qemu_log_mask(LAT_LOG_AOT, "Warning! tb " TARGET_FMT_lx
                        " is jmp over seg %s:" TARGET_FMT_lx "\n",
                        tb_vector[i]->pc, curr_seg->details.file_name,
                        curr_seg->details.file_offset);
            curr_seg++;
        }
    }
    p_header->parallel_tb_num = parallel_tb_num;
    p_header->unparallel_tb_num = tb_num - parallel_tb_num;
    table_end_addr = (uintptr_t) curr_aot_tb;
    if (curr_aot_tb == p_aot_tbs) {
        return 0;
    }

    return total_code_cache_size;
}

/* fill in relocation table, we simply copy the whole rel_table into
* AOT file. */
static void fill_rel_table(aot_header *p_header)
{
    struct aot_rel *p_aot_rel =
        (struct aot_rel *)ROUND_UP(table_end_addr, 8);
    p_header->rel_table_offset = (uintptr_t)p_aot_rel - (uintptr_t)p_header;
    uint32_t total_rel_entry_num = rel_entry_num;
    memcpy(p_aot_rel, rel_table, rel_entry_num * sizeof(struct aot_rel));
    p_header->rel_entry_num = total_rel_entry_num;
    table_end_addr = (uintptr_t)(p_aot_rel + total_rel_entry_num);
}

static void latc_write_relocation_stats(const aot_header *p_header,
        const aot_tb *p_aot_tbs, uintptr_t tb_table_end,
        unsigned long total_code_cache_size)
{
    const char *path = getenv("LATC_AOT_RELOC_STATS");
    if (!path || !*path) {
        return;
    }

    int max_kind = -1;
    for (uint32_t i = 0; i < p_header->rel_entry_num; i++) {
        if ((int)rel_table[i].kind > max_kind) {
            max_kind = rel_table[i].kind;
        }
    }
    uint64_t *counts = max_kind >= 0 ?
        calloc((size_t)max_kind + 1, sizeof(*counts)) : NULL;
    if (max_kind >= 0 && !counts) {
        fprintf(stderr, "latc: cannot allocate AOT relocation statistics\n");
        return;
    }
    for (uint32_t i = 0; i < p_header->rel_entry_num; i++) {
        counts[rel_table[i].kind]++;
    }

    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "latc: cannot write AOT relocation statistics %s: %s\n",
                path, strerror(errno));
        free(counts);
        return;
    }
    uint64_t tb_count = ((uintptr_t)p_aot_tbs <= tb_table_end) ?
        (tb_table_end - (uintptr_t)p_aot_tbs) / sizeof(*p_aot_tbs) : 0;
    fprintf(fp, "{\"tb_count\":%llu,\"code_size\":%lu,"
            "\"relocation_count\":%u,\"kinds\":{",
            (unsigned long long)tb_count, total_code_cache_size,
            p_header->rel_entry_num);
    bool first = true;
    for (int kind = 0; kind <= max_kind; kind++) {
        if (!counts[kind]) {
            continue;
        }
        fprintf(fp, "%s\"%d\":%llu", first ? "" : ",", kind,
                (unsigned long long)counts[kind]);
        first = false;
    }
    fprintf(fp, "}}\n");
    if (fclose(fp)) {
        fprintf(stderr, "latc: cannot close AOT relocation statistics %s\n",
                path);
    }
    free(counts);
}

/* we now write tranlsation code cache to memory. First we use
 * another buffer to store code cache, and fixup all @tb_cache_offset of
 * Tbs. Then we write aot_buffer and insn_buffer into aot file. */
static uint32_t *fill_ins_buff(uint64_t insn_table_offset, aot_tb *p_aot_tbs, 
        uintptr_t tb_table_end, unsigned long total_code_cache_size)
{
    uint32_t *insn_buffer = (uint32_t *)malloc(total_code_cache_size);
    assert(insn_buffer && "insn_buffer malloc failed!");
    uint32_t *curr_insn = insn_buffer;
#ifdef CONFIG_LATX_TU
    uint32_t *new_pos = insn_buffer;
#endif
    /* Fixup all tb_cache_offset. */
    for (struct aot_tb *p = p_aot_tbs; p < (aot_tb *)tb_table_end; ++p) {
#ifdef CONFIG_LATX_TU
        if (p->is_first_tb) {
            curr_insn = new_pos;
            memcpy(curr_insn, p->tb_cache_addr, p->tu_size);
            new_pos += p->tu_size >> 2;
        }
        p->tb_cache_offset = (uintptr_t)curr_insn - (uintptr_t)insn_buffer 
            + insn_table_offset + p->offset_in_tu;
#else
        memcpy(curr_insn, p->tb_cache_addr, p->tu_size);
        /* TODO! unlink this TB. */
        p->tb_cache_offset =
            (uintptr_t)curr_insn - (uintptr_t)insn_buffer + insn_table_offset;
        curr_insn += p->tu_size >> 2;
#endif
   }
#ifdef CONFIG_LATX_TU
    assert((void *)new_pos - (void *)insn_buffer == total_code_cache_size);
#else
    assert((void *)curr_insn - (void *)insn_buffer == total_code_cache_size);
#endif
    return insn_buffer;
}

static uint8_t *fill_ir1_buff(uint64_t ir1_table_offset, aot_tb *p_aot_tbs,
        uintptr_t tb_table_end, int *ir1_size)
{
    /* Count ir1 code size. */
    for (struct aot_tb *p = p_aot_tbs; p < (aot_tb *)tb_table_end; ++p) {
        *ir1_size += p->size;
    }
    uint8_t *ir1_buffer = (uint8_t *)malloc(*ir1_size);
    assert(ir1_buffer && "insn_buffer malloc failed!");
    uint8_t *p_curr_ir1 = ir1_buffer;

    for (struct aot_tb *p = p_aot_tbs; p < (aot_tb *)tb_table_end; ++p) {
        memcpy(p_curr_ir1, (void *)(uintptr_t)p->curr_pc, p->size);
        p->ir1_code_offset =
            (uintptr_t)p_curr_ir1 - (uintptr_t)ir1_buffer + ir1_table_offset;
        p_curr_ir1 += p->size;
   }

    return ir1_buffer;
}

static long get_fileSize(FILE* file) 
{
    long fileSize = -1;
    if (file != NULL) {
        if (fseek(file, 0L, SEEK_END) == 0) {
            fileSize = ftell(file);
        }
        rewind(file);
    }
    return fileSize / 1024;
}

static bool generated_aot_file;

static int write_aot_file(int *lockfd, aot_header *p_header, uint32_t *p_insn, 
        uint32_t *insn_buffer, unsigned long total_code_cache_size,
        uint8_t *p_ir1, uint8_t *ir1_buffer, int ir1_size)
{
    char tmp_file_path[PATH_MAX];
    FILE *pfile;
    size_t write_size;
    int fd;

    if (get_aot_path(curr_aot_file_name, aot_file_path,
                     PATH_MAX) < 0) {
        qemu_log_mask(LAT_LOG_AOT, "AOT path is too long\n");
        return -1;
    }
    if (aot_file_get_tmp_path(aot_file_path, tmp_file_path,
                              sizeof(tmp_file_path)) < 0) {
        qemu_log_mask(LAT_LOG_AOT, "AOT temporary path is too long\n");
        return -1;
    }

    /* Write file metadata infomation(aot_buffer) into aot. */
    fd = open(tmp_file_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) {
        qemu_log_mask(LAT_LOG_AOT, "open AOT temporary file failed: %s\n",
                      strerror(errno));
        return -1;
    }
    pfile = fdopen(fd, "w");
    if (!pfile) {
        close(fd);
        unlink(tmp_file_path);
        return -1;
    }
    write_size = (uintptr_t)p_insn - (uintptr_t)p_header;

    /* FILE *tp = pfile; */
    if (fwrite(p_header, write_size, 1, pfile) != 1) {
        qemu_log_mask(LAT_LOG_AOT, "Error! write aot metadata failed!\n");
        goto write_error;
    }
    if (fwrite(insn_buffer, total_code_cache_size, 1, pfile) != 1) {
        qemu_log_mask(LAT_LOG_AOT, "Error! write aot translated code failed!\n");
        goto write_error;
    }
    if (ir1_buffer && fwrite(ir1_buffer, ir1_size, 1, pfile) != 1) {
        qemu_log_mask(LAT_LOG_AOT, "Error! write aot ir1 code failed!\n");
        goto write_error;
    }
    if (fwrite(AOT_VERSION, strlen(AOT_VERSION), 1, pfile) != 1) {
        qemu_log_mask(LAT_LOG_AOT, "Error! write aot AOT_VERSION failed!\n");
        goto write_error;
    }
    if (option_debug_aot) {
        qemu_log_mask(LAT_LOG_AOT, "!!!! name %s size %ld curr_tb_num %d pid %d!!!\n",
                tmp_file_path, get_fileSize(pfile), curr_lib_tb_num, getpid());
    }
    if (aot_file_complete_write(pfile, tmp_file_path) < 0) {
        qemu_log_mask(LAT_LOG_AOT, "Error! sync aot file failed\n");
        return -1;
    }
    return 0;

write_error:
    fclose(pfile);
    unlink(tmp_file_path);
    return -1;
}

int do_generate_aot(int first_seg_in_lib, int end_seg_in_lib)
{
    int lockfd = -1;
    int success;
    uint64_t aot_started = latc_monotonic_ns();

    if (tb_num == 0) {
        return false;
    }
    TaskState *ts = (TaskState *)thread_cpu->opaque;
    sigset_t oldmask, mask;
    sigfillset(&mask);
    sigdelset(&mask, SIGSEGV);
    sigprocmask(SIG_BLOCK, &mask, &oldmask);
    qatomic_xchg(&ts->signal_pending, 1);
    reset_all_locks(&tb_ctx.htable);
    struct aot_header *p_header =
        get_aot_buffer(first_seg_in_lib, end_seg_in_lib);
    if (!p_header) {
        qemu_log_mask(LAT_LOG_AOT,
            "skip aot generation for %s due to buffer preparation failure\n",
            curr_lib_name);
        return false;
    }

    p_header->aot_file_type =
        seg_info_vector[first_seg_in_lib]->aot_file_type;

    if (p_header->aot_file_type & (ELF_AOT_FILE | PE_AOT_FILE)) {
        struct stat statbuf;
        if (stat(curr_lib_name, &statbuf)) {
            qemu_log_mask(LAT_LOG_AOT, "ERROR stat %s failed\n", curr_lib_name);
            free(p_header);
            return false;
        }
        for (int i = first_seg_in_lib; i < end_seg_in_lib; i++) {
            seg_info *seg = seg_info_vector[i];
            if (seg->lib_size != statbuf.st_size ||
                    seg->tv_sec != statbuf.st_mtim.tv_sec) {
                fprintf(stderr, "error, orignal lib changed %s\n", curr_lib_name);
                free(p_header);
                return false;
            }
        }
        p_header->lib_size = statbuf.st_size;
        p_header->last_modify_time = statbuf.st_mtim;
    }

    struct aot_segment *p_segments;
    p_segments =
        (struct aot_segment *)ROUND_UP((uintptr_t)(p_header + 1), 8);
    /* Fill segment table and save lib name to string table */
    fill_seg_table(first_seg_in_lib, end_seg_in_lib, p_header, p_segments);
    init_page_table(p_segments, p_header);
    struct aot_tb *p_aot_tbs; 
    p_aot_tbs = (struct aot_tb *)ROUND_UP(table_end_addr, 8);
    /* Fill aot table */
    unsigned long total_code_cache_size = 
        fill_tb_table(p_aot_tbs, p_header, p_segments);
    uintptr_t tb_table_end = table_end_addr;
    if(total_code_cache_size == 0) {
        free(p_header);
        return false;
    }
    /* fill relocation table */
    fill_rel_table(p_header);
    /* fill ins buffer */
    uint32_t *p_insn = (uint32_t *)ROUND_UP(table_end_addr, 8);
    uint32_t *insn_buffer = fill_ins_buff((void *)p_insn - (void *)p_header,
            p_aot_tbs, tb_table_end, total_code_cache_size);

    latc_write_relocation_stats(p_header, p_aot_tbs, tb_table_end,
            total_code_cache_size);
    const char *native_output = getenv("LATC_NATIVE_IMAGE_OUT");
    if (native_output && *native_output) {
        uint64_t export_started = latc_monotonic_ns();
        int native_result = latc_native_export(
                native_output, curr_lib_name, p_header, p_segments,
                p_aot_tbs, tb_table_end, insn_buffer, total_code_cache_size,
                (uintptr_t)p_insn - (uintptr_t)p_header);
        if (getenv("LATC_COMPILE_TIMING")) {
            uint64_t finished = latc_monotonic_ns();
            fprintf(stderr,
                    "latc: compile timing aot_prepare_ms=%llu native_export_ms=%llu\n",
                    (unsigned long long)((export_started - aot_started) /
                                         1000000),
                    (unsigned long long)((finished - export_started) /
                                         1000000));
        }
        free(insn_buffer);
        free(p_header);
        return native_result == 0;
    }

    /* fill ir1 buffer */
    table_end_addr = (uintptr_t)p_insn + total_code_cache_size;
    uint8_t *p_ir1 = (uint8_t *)ROUND_UP(table_end_addr, 8);
    int ir1_size = 0;
    uint8_t *ir1_buffer = NULL;
    if (!(p_header->aot_file_type & ELF_AOT_FILE)) {
        ir1_buffer = fill_ir1_buff((void *)p_ir1 - (void *)p_header,
            p_aot_tbs, tb_table_end, &ir1_size);
    }

    success = write_aot_file(&lockfd, p_header, p_insn,
            insn_buffer, total_code_cache_size,
            p_ir1, ir1_buffer, ir1_size) == 0;
    free(insn_buffer);
    free(ir1_buffer);
    free(p_header);
    return success;
}

static const char lib_black_list[][PATH_MAX] =
{
    {"end"},
};

static const char lib_white_list[][PATH_MAX] =
{
    {"end"},
};

static bool in_list(char *lib, const char lib_list[][PATH_MAX]) 
{
    for(int i = 0; strcmp(lib_list[i], "end"); i++) {
        if (strcmp(lib, lib_list[i]) == 0) {
            return true;
        }
    }
    return false;
}

char in_black_list(char *lib) 
{
    return in_list(lib, lib_black_list);
}

char in_white_list(char *lib) 
{
    return in_list(lib, lib_white_list);
}

typedef struct AotTranslateWorker {
    QemuThread thread;
    CPUState *cpu;
    X86CPU *cpu_copy;
    tb_tmp_message *messages;
    seg_info *segments;
    seg_info **segment_ptrs;
    int segment_count;
    TranslationBlock **tbs;
    int tb_count;
    aot_rel *relocations;
    int relocation_count;
    bool register_thread;
} AotTranslateWorker;

static gpointer aot_tb_key(target_ulong pc, uint32_t cflags)
{
    /* Linux-user guest addresses have bit 63 clear.  Use it for the only
     * cflag distinction in an AOT key and avoid one heap allocation per TB. */
    return (gpointer)(uintptr_t)(pc |
        ((cflags & CF_PARALLEL) ? UINT64_C(1) << 63 : 0));
}

static bool aot_tb_key_add(GHashTable *keys, target_ulong pc, uint32_t cflags)
{
    return g_hash_table_add(keys, aot_tb_key(pc, cflags));
}

static void *aot_translate_worker(void *opaque)
{
    AotTranslateWorker *worker = opaque;
    if (worker->register_thread) {
        rcu_register_thread();
        tcg_register_thread();
        latx_lsenv_init_translation_thread(worker->cpu->env_ptr);
        gitcapstone_thread_init();
    }
    aot_parallel_translate = true;
    clear_rel_table();
    worker->tb_count = translate_lib(worker->segment_ptrs, 0,
                                     worker->segment_count, worker->cpu,
                                     worker->messages);
    worker->tbs = ts_vector;
    worker->relocations = aot_rel_table_release(&worker->relocation_count);
    aot_parallel_translate = false;
    if (worker->register_thread) {
        rcu_unregister_thread();
    }
    return NULL;
}

static int configured_aot_threads(void)
{
    const char *value = getenv("LATC_AOT_THREADS");
    unsigned long threads;
    if (value && *value) {
        threads = strtoul(value, NULL, 10);
    } else {
        long online = sysconf(_SC_NPROCESSORS_ONLN);
        threads = online > 0 ? MIN(online, 8) : 1;
    }
    return MIN(MAX(threads, 1ul), 32ul);
}

static bool same_tu_group(const tb_tmp_message *left,
                          const tb_tmp_message *right)
{
    return (left->pc & TARGET_PAGE_MASK) == (right->pc & TARGET_PAGE_MASK) &&
           ((left->cflags ^ right->cflags) & CF_PARALLEL) == 0;
}

static int compare_aot_message(const void *left, const void *right)
{
    const tb_tmp_message *a = left;
    const tb_tmp_message *b = right;
    uint32_t a_parallel = a->cflags & CF_PARALLEL;
    uint32_t b_parallel = b->cflags & CF_PARALLEL;
    if (a_parallel != b_parallel) {
        return a_parallel < b_parallel ? -1 : 1;
    }
    return a->pc < b->pc ? -1 : a->pc > b->pc;
}

static int parallel_translate_lib(seg_info **segments, int segment_count,
                                  CPUState *cpu, bool use_threads,
                                  tb_tmp_message *messages)
{
    int threads = use_threads ? configured_aot_threads() : 1;
    int first_tb = segments[0]->first_tb_id;
    int last_tb = segments[segment_count - 1]->last_tb_id;
    int total = last_tb - first_tb + 1;
    if (threads == 1 || total < 4096) {
        aot_parallel_translate = true;
        int count = translate_lib(segments, 0, segment_count, cpu,
                                  messages);
        aot_parallel_translate = false;
        tb_vector = ts_vector;
        return count;
    }
    for (int i = 0; i < segment_count; i++) {
        int count = segments[i]->last_tb_id - segments[i]->first_tb_id + 1;
        qsort(messages + segments[i]->first_tb_id, count,
              sizeof(*messages), compare_aot_message);
    }
    threads = MIN(threads, total);
    AotTranslateWorker *workers = g_new0(AotTranslateWorker, threads);
    int *cuts = g_new(int, threads + 1);
    cuts[0] = first_tb;
    cuts[threads] = last_tb + 1;
    for (int i = 1; i < threads; i++) {
        int cut = first_tb + (int)((int64_t)total * i / threads);
        while (cut <= last_tb && same_tu_group(&messages[cut - 1],
                                                &messages[cut])) {
            cut++;
        }
        cuts[i] = MAX(cut, cuts[i - 1]);
    }
    int active = 0;
    for (int i = 0; i < threads; i++) {
        if (cuts[i] == cuts[i + 1]) {
            continue;
        }
        AotTranslateWorker *worker = &workers[active];
        if (active == 0) {
            worker->cpu = cpu;
        } else {
            worker->cpu_copy = g_new(X86CPU, 1);
            memcpy(worker->cpu_copy, (X86CPU *)cpu, sizeof(X86CPU));
            worker->cpu_copy->parent_obj.env_ptr = &worker->cpu_copy->env;
            worker->cpu = &worker->cpu_copy->parent_obj;
        }
        worker->messages = messages;
        worker->segments = g_new0(seg_info, segment_count);
        worker->segment_ptrs = g_new0(seg_info *, segment_count);
        for (int j = 0; j < segment_count; j++) {
            int begin = MAX(segments[j]->first_tb_id, cuts[i]);
            int end = MIN(segments[j]->last_tb_id + 1, cuts[i + 1]);
            if (begin >= end) {
                continue;
            }
            seg_info *copy = &worker->segments[worker->segment_count];
            *copy = *segments[j];
            copy->first_tb_id = begin;
            copy->last_tb_id = end - 1;
            worker->segment_ptrs[worker->segment_count++] = copy;
        }
        worker->register_thread = active != 0;
        active++;
    }
    for (int i = 1; i < active; i++) {
        qemu_thread_create(&workers[i].thread, "latc-aot",
                           aot_translate_worker, &workers[i],
                           QEMU_THREAD_JOINABLE);
    }
    aot_translate_worker(&workers[0]);
    for (int i = 1; i < active; i++) {
        qemu_thread_join(&workers[i].thread);
    }
    int combined = 0;
    for (int i = 0; i < active; i++) {
        combined += workers[i].tb_count;
        if (getenv("LATC_COMPILE_TIMING")) {
            fprintf(stderr, "latc: AOT worker %d tbs=%d relocations=%d\n",
                    i, workers[i].tb_count, workers[i].relocation_count);
        }
    }
    tb_vector = g_new(TranslationBlock *, combined);
    int offset = 0;
    for (int i = 0; i < active; i++) {
        aot_rel_table_merge(workers[i].relocations,
                            workers[i].relocation_count,
                            workers[i].tbs, workers[i].tb_count);
        memcpy(tb_vector + offset, workers[i].tbs,
               workers[i].tb_count * sizeof(*tb_vector));
        offset += workers[i].tb_count;
        g_free(workers[i].segments);
        g_free(workers[i].segment_ptrs);
        g_free(workers[i].cpu_copy);
    }
    g_free(cuts);
    g_free(workers);
    return combined;
}

static bool aot_pc_in_segments(target_ulong pc, seg_info **segments,
                               int segment_count)
{
    for (int i = 0; i < segment_count; i++) {
        if (pc >= segments[i]->seg_begin && pc < segments[i]->seg_end) {
            return true;
        }
    }
    return false;
}

static void aot_queue_successor(GArray *pending, GHashTable *keys,
                                target_ulong pc, TranslationBlock *source,
                                seg_info **segments, int segment_count)
{
    if (!pc || !aot_pc_in_segments(pc, segments, segment_count) ||
        !aot_tb_key_add(keys, pc, source->cflags)) {
        return;
    }
    tb_tmp_message message = {
        .pc = pc,
        .cflags = source->cflags,
        .bool_flags = source->bool_flags & ~IS_AOT_TB,
        .tb = NULL,
    };
    g_array_append_val(pending, message);
}

static void aot_collect_successors(TranslationBlock **tbs, int count,
                                   GArray *pending, GHashTable *keys,
                                   seg_info **segments, int segment_count)
{
    for (int i = 0; i < count; i++) {
        TranslationBlock *tb = tbs[i];
        if (!tb || !tb->s_data) {
            continue;
        }
        if (tb->bool_flags & IS_AOT_BOUNDED) {
            /* CFG selection already emitted every block in this function.
             * Following either semantic edges or translator continuations
             * here can escape through calls and pull in the whole call graph. */
            continue;
        }
        switch (tb->s_data->last_ir1_type) {
        case IR1_TYPE_BRANCH:
            aot_queue_successor(pending, keys, tb->s_data->next_pc, tb,
                                segments, segment_count);
            /* fall through */
        case IR1_TYPE_JUMP:
            aot_queue_successor(pending, keys, tb->s_data->target_pc, tb,
                                segments, segment_count);
            break;
        case IR1_TYPE_CALL:
            aot_queue_successor(pending, keys, tb->s_data->target_pc, tb,
                                segments, segment_count);
            /* fall through */
        case IR1_TYPE_CALLIN:
        case IR1_TYPE_NORMAL:
        case IR1_TYPE_SYSCALL:
            aot_queue_successor(pending, keys, tb->s_data->next_pc, tb,
                                segments, segment_count);
            break;
        default:
            break;
        }
        aot_queue_successor(pending, keys, tb->next_86_pc, tb,
                            segments, segment_count);
    }
}

static void aot_append_batch(TranslationBlock ***all_tbs, int *all_tb_count,
                             aot_rel **all_relocations,
                             int *all_relocation_count,
                             TranslationBlock **batch_tbs, int batch_tb_count,
                             aot_rel *batch_relocations,
                             int batch_relocation_count)
{
    int rel_base = *all_relocation_count;
    *all_relocations = g_realloc_n(*all_relocations,
                                   rel_base + batch_relocation_count,
                                   sizeof(**all_relocations));
    if (batch_relocation_count) {
        memcpy(*all_relocations + rel_base, batch_relocations,
               batch_relocation_count * sizeof(**all_relocations));
    }
    free(batch_relocations);
    for (int i = 0; i < batch_tb_count; i++) {
        if (batch_tbs[i]->s_data->rel_start >= 0) {
            batch_tbs[i]->s_data->rel_start += rel_base;
            batch_tbs[i]->s_data->rel_end += rel_base;
        }
    }
    *all_relocation_count += batch_relocation_count;
    *all_tbs = g_realloc_n(*all_tbs, *all_tb_count + batch_tb_count,
                           sizeof(**all_tbs));
    memcpy(*all_tbs + *all_tb_count, batch_tbs,
           batch_tb_count * sizeof(**all_tbs));
    *all_tb_count += batch_tb_count;
}

static void aot_page_slot_add(GHashTable *page_slots,
                              TranslationBlock *tb, int slot)
{
    gpointer page = aot_tb_key(tb->pc & TARGET_PAGE_MASK, tb->cflags);
    GArray *slots = g_hash_table_lookup(page_slots, page);
    if (!slots) {
        slots = g_array_new(FALSE, FALSE, sizeof(int));
        g_hash_table_insert(page_slots, page, slots);
    }
    g_array_append_val(slots, slot);
}

static int complete_aot_successors(seg_info **segments, int segment_count,
                                   CPUState *cpu, tb_tmp_message *messages,
                                   int message_begin, int message_count,
                                   int initial_tb_count)
{
    GHashTable *keys = g_hash_table_new(g_direct_hash, g_direct_equal);
    GArray *pending = g_array_new(FALSE, FALSE, sizeof(tb_tmp_message));
    TranslationBlock **all_tbs = NULL;
    int all_tb_count = 0;
    aot_rel *all_relocations = NULL;
    int all_relocation_count = 0;
    int batch_relocation_count;
    aot_rel *batch_relocations =
        aot_rel_table_release(&batch_relocation_count);
    GHashTable *page_slots = g_hash_table_new_full(g_direct_hash,
        g_direct_equal, NULL, (GDestroyNotify)g_array_unref);

    for (int i = 0; i < message_count; i++) {
        aot_tb_key_add(keys, messages[message_begin + i].pc,
                       messages[message_begin + i].cflags);
    }
    for (int i = 0; i < initial_tb_count; i++) {
        if (tb_vector[i]) {
            aot_tb_key_add(keys, tb_vector[i]->pc, tb_vector[i]->cflags);
        }
    }
    aot_append_batch(&all_tbs, &all_tb_count, &all_relocations,
                     &all_relocation_count, tb_vector, initial_tb_count,
                     batch_relocations, batch_relocation_count);
    for (int i = 0; i < all_tb_count; i++) {
        if (all_tbs[i]) {
            aot_page_slot_add(page_slots, all_tbs[i], i);
        }
    }
    aot_collect_successors(all_tbs, all_tb_count, pending, keys,
                           segments, segment_count);

    int batches = 0;
    while (pending->len) {
        GArray *batch = pending;
        pending = g_array_new(FALSE, FALSE, sizeof(tb_tmp_message));
        GHashTable *pages = g_hash_table_new(g_direct_hash, g_direct_equal);
        for (guint i = 0; i < batch->len; i++) {
            tb_tmp_message *message = &g_array_index(batch, tb_tmp_message, i);
            aot_tb_key_add(pages, message->pc & TARGET_PAGE_MASK,
                           message->cflags);
        }
        GHashTableIter page_iter;
        gpointer page;
        g_hash_table_iter_init(&page_iter, pages);
        while (g_hash_table_iter_next(&page_iter, &page, NULL)) {
            GArray *slots = g_hash_table_lookup(page_slots, page);
            if (!slots) {
                continue;
            }
            for (guint j = 0; j < slots->len; j++) {
                int slot = g_array_index(slots, int, j);
                TranslationBlock *tb = all_tbs[slot];
                if (!tb) {
                    continue;
                }
                tb_tmp_message message = {
                    .pc = tb->pc,
                    .cflags = tb->cflags,
                    .bool_flags = tb->bool_flags & ~IS_AOT_TB,
                    .tb = NULL,
                };
                g_array_append_val(batch, message);
                all_tbs[slot] = NULL;
            }
        }
        for (int i = 0; i < segment_count; i++) {
            segments[i]->first_tb_id = -1;
            segments[i]->last_tb_id = -1;
        }
        int accepted = aot_set_dynamic_tb_messages(
            (const tb_tmp_message *)batch->data, batch->len,
            segments, segment_count);
        GPtrArray *active_segments = g_ptr_array_new();
        for (int i = 0; i < segment_count; i++) {
            if (segments[i]->first_tb_id != -1) {
                g_ptr_array_add(active_segments, segments[i]);
            }
        }
        int batch_tb_count = 0;
        if (accepted && active_segments->len) {
            clear_rel_table();
            batch_tb_count = parallel_translate_lib(
                (seg_info **)active_segments->pdata, active_segments->len,
                cpu, false, aot_dynamic_tb_messages());
        }
        batch_relocations = aot_rel_table_release(&batch_relocation_count);
        int first_new_tb = all_tb_count;
        aot_append_batch(&all_tbs, &all_tb_count, &all_relocations,
                         &all_relocation_count, tb_vector, batch_tb_count,
                         batch_relocations, batch_relocation_count);
        for (int i = first_new_tb; i < all_tb_count; i++) {
            if (all_tbs[i]) {
                aot_tb_key_add(keys, all_tbs[i]->pc, all_tbs[i]->cflags);
                aot_page_slot_add(page_slots, all_tbs[i], i);
            }
        }
        aot_collect_successors(all_tbs + first_new_tb,
                               all_tb_count - first_new_tb, pending, keys,
                               segments, segment_count);
        batches++;
        g_hash_table_destroy(pages);
        g_ptr_array_free(active_segments, TRUE);
        g_array_free(batch, TRUE);
    }
    int retained = 0;
    for (int i = 0; i < all_tb_count; i++) {
        if (all_tbs[i]) {
            all_tbs[retained++] = all_tbs[i];
        }
    }
    all_tb_count = retained;
    if (getenv("LATC_COMPILE_TIMING")) {
        fprintf(stderr, "latc: AOT successor batches=%d added_tbs=%d\n",
                batches, all_tb_count - initial_tb_count);
    }
    tb_vector = all_tbs;
    clear_rel_table();
    aot_rel_table_merge(all_relocations, all_relocation_count,
                        all_tbs, all_tb_count);
    g_array_free(pending, TRUE);
    g_hash_table_destroy(page_slots);
    g_hash_table_destroy(keys);
    return all_tb_count;
}

#define PROLIFERATION_RATE 10
static inline int need_gen_aot(CPUState *cpu,
        char *lib_name, char *aot_file_name, int *lockfd, uint32_t tb_count)
{
    lib_info *lib = lib_tree_lookup(aot_file_name);
    int aim_tb_num = 0;
    if (lib) {
        aot_header *p_head = (aot_header *)lib->buffer;
        if (cpu->tcg_cflags & CF_PARALLEL) {
            aim_tb_num = p_head->parallel_tb_num;
        } else {
            aim_tb_num = p_head->unparallel_tb_num;
        }
    } else {
        aim_tb_num = aot_get_tb_num(lib_name, aot_file_name, cpu);
    }
    /* Too few tb number. */
    if (tb_count * PROLIFERATION_RATE < aim_tb_num) {
        return -1;
    }
    if (get_aot_path(aot_file_name, aot_file_path, PATH_MAX) < 0) {
        return -1;
    }
    if (aot_file_get_lock_path(aot_file_path, aot_file_lock,
                               PATH_MAX) < 0) {
        return -1;
    }
    
    if (file_lock(aot_file_lock, lockfd, F_WRLCK, false) < 0) {
        return -1;
    }

    if (lib && lib->is_unmapped) {
        flock_set(*lockfd, F_UNLCK, true);
        close(*lockfd);
        return -1;
    }

    return *lockfd;
}

void pre_translate(int begin_id, int end_id, CPUState *cpu,
		tb_tmp_message *tb_message_vector)
{
    if ((tcg_ctx->code_gen_ptr + tcg_ctx->code_gen_buffer_size / 2
            > tcg_ctx->code_gen_highwater) && tcg_enabled()) {
        unsigned tb_flush_count = qatomic_mb_read(&tb_ctx.tb_flush_count);
        if (cpu_in_exclusive_context(cpu)) {
            do_tb_flush(cpu, RUN_ON_CPU_HOST_INT(tb_flush_count));
        } else {
            assert(0);
            async_safe_run_on_cpu(cpu, do_tb_flush,
                                  RUN_ON_CPU_HOST_INT(tb_flush_count));
        }
    }
    uintptr_t flush_ptr = (uintptr_t)tcg_ctx->code_gen_buffer;
    qatomic_set(&tcg_ctx->code_gen_ptr, (void *)
    			ROUND_UP(flush_ptr, CODE_GEN_HTABLE_BITS));
    qatomic_set(&tcg_ctx->tb_gen_ptr, tcg_ctx->tb_gen_buffer);
    clear_rel_table();

    if (get_aot_path(curr_aot_file_name, aot_file_path,
                     PATH_MAX) < 0) {
        tb_num = 0;
        return;
    }
    if (access(aot_file_path, 0) >= 0) {
        char tmp_file_path[PATH_MAX];

        if (aot_file_get_tmp_path(aot_file_path, tmp_file_path,
                                  sizeof(tmp_file_path)) < 0 ||
            access(tmp_file_path, 0) >= 0) {
            tb_num = 0;
            return;
        }
    }

    tb_tmp_message *messages = tb_message_vector ? tb_message_vector :
                               aot_dynamic_tb_messages();
    /* Reclaim regions consumed while collecting the final TB set. */
    tcg_region_reset_all();
    seg_info **segments = seg_info_vector + begin_id;
    int segment_count = end_id - begin_id;
    int message_begin = seg_info_vector[begin_id]->first_tb_id;
    int message_count = seg_info_vector[end_id - 1]->last_tb_id -
                        message_begin + 1;
    tb_num = parallel_translate_lib(segments, segment_count, cpu, true,
                                    messages);
    tb_num = complete_aot_successors(segments, segment_count, cpu, messages,
                                     message_begin, message_count, tb_num);
}

static bool rename_aot_file(char *lib_name)
{
    char tmp_file_path[PATH_MAX];
    int ret;

    if (get_aot_path(lib_name, aot_file_path, PATH_MAX) < 0) {
        return false;
    }
    if (aot_file_get_tmp_path(aot_file_path, tmp_file_path,
                              sizeof(tmp_file_path)) < 0) {
        return false;
    }
    if (access(tmp_file_path, 0) < 0) {
        return false;
    }
    ret = aot_file_publish(tmp_file_path, aot_file_path);
    if (ret < 0) {
        qemu_log_mask(LAT_LOG_AOT, "publish AOT file failed: %s\n",
                      strerror(-ret));
        return false;
    }
    if (ret > 0) {
        qemu_log_mask(LAT_LOG_AOT,
                      "AOT file published without directory sync: %s\n",
                      strerror(ret));
    }
    return true;
}

static inline void gen_aot_by_lib(int first_seg_id, int end_seg_id,
		CPUState *cpu, uint32_t tb_count)
{
    char tmp_file_path[PATH_MAX];
    AOTMergeResult merge_result;
    int lockfd = -1;

    curr_lib_name = seg_info_vector[first_seg_id]->file_name;
    if (segment_get_aot_file_name(seg_info_vector[first_seg_id],
                                  curr_aot_file_name,
                                  sizeof(curr_aot_file_name)) < 0) {
        return;
    }

    if (need_gen_aot(cpu, curr_lib_name, curr_aot_file_name,
                     &lockfd, tb_count) >= 0) {
        if (get_aot_path(curr_aot_file_name, aot_file_path,
                         PATH_MAX) < 0) {
            goto unlock;
        }
        if (aot_file_get_tmp_path(aot_file_path, tmp_file_path,
                                  sizeof(tmp_file_path)) < 0) {
            goto unlock;
        }
        if (unlink(tmp_file_path) && errno != ENOENT) {
            goto unlock;
        }
        if (aot_file_remove_legacy_fragments(aot_file_path) < 0) {
            goto unlock;
        }
        pre_translate(first_seg_id, end_seg_id, cpu, NULL);
        if (do_generate_aot(first_seg_id, end_seg_id)) {
            merge_result =
                aot2_merge(curr_aot_file_name, first_seg_id, end_seg_id, cpu);
            if (merge_result == AOT_MERGE_NO_BASE ||
                merge_result == AOT_MERGE_READY) {
                generated_aot_file |= rename_aot_file(curr_aot_file_name);
            } else {
                unlink(tmp_file_path);
            }
        }
unlock:
        flock_set(lockfd, F_UNLCK, true);
        close(lockfd);
    }
}

static void generate_aot_v2(CPUState *cpu) 
{
    generated_aot_file = false;
    int first_seg_in_lib = 0;
    uint32_t tb_count = seg_info_vector[0]->last_tb_id - 
        seg_info_vector[0]->first_tb_id + 1;
    for (int i = 1; i < seg_info_num; i++) {
        if (strcmp(seg_info_vector[i]->file_name, 
                    seg_info_vector[first_seg_in_lib]->file_name) ||
            (seg_info_vector[first_seg_in_lib]->aot_file_type &
             (PE_AOT_FILE | CACHE_AOT_FILE))) {
            gen_aot_by_lib(first_seg_in_lib, i, cpu, tb_count);
            first_seg_in_lib = i;
            tb_count = seg_info_vector[i]->last_tb_id 
                - seg_info_vector[i]->first_tb_id + 1;
        } else {
            tb_count += seg_info_vector[i]->last_tb_id 
                - seg_info_vector[i]->first_tb_id + 1;
        }
    }
    gen_aot_by_lib(first_seg_in_lib, seg_info_num, cpu, tb_count);
    if (generated_aot_file) {
        /* If the total size of the aot file exceeds 11.5 GB, */
        /* it will be deleted to 6 GB. */
        aot_file_ctx(12 * 1024 , 500);
    }
}

void clear_rel_table(void)
{
    free(rel_table);
    rel_table = NULL;
    rel_entry_num = 0;
    rel_table_capacity = 0;
}

void aot_generate(CPUState *cpu)
{
    char tmp_file[2] = "t";
    if (get_aot_path(tmp_file, aot_file_path, PATH_MAX) < 0) {
        qemu_log_mask(LAT_LOG_AOT, "AOT path is too long\n");
        return;
    }
    int fd = open(aot_file_path, O_CREAT | O_RDONLY, 0777);
    /* make fd > 2. */
    while(fd <= 2) {
	if (fd < 0) {
	    qemu_log_mask(LAT_LOG_AOT, "aot_generate failed: open %s failed\n", aot_file_path);
	    exit(EXIT_FAILURE);
	}
    	fd = open(aot_file_path, O_CREAT | O_RDONLY, 0777);
    }
    close(fd);
    reset_all_locks(&tb_ctx.htable);
    get_seg_infomation();

    if (compile_keys && compile_keys->len) {
        tb_num = aot_set_dynamic_tb_messages(
            (const tb_tmp_message *)compile_keys->data, compile_keys->len,
            seg_info_vector, seg_info_num);
    } else {
        get_tb();
        if (tb_num && seg_info_num) {
            get_dynamic_message(tb_vector, tb_num, seg_info_vector,
                                &seg_info_num);
        }
    }

    if (tb_num == 0 || seg_info_num == 0) {
        return;
    }

    generate_aot_v2(cpu);
}

int aot_get_file_init(char *aot_file)
{
    int count = 0;
    char pathtmp[PATH_MAX] = {0};
    if (access(aot_file, 0) >= 0) {
        strncpy(pathtmp, aot_file, PATH_MAX - 1);
        pathtmp[PATH_MAX - 1] = '\0';
        strcat(pathtmp, "A");
        for (int jj = 1; jj < 100; jj++) {
            if (access(pathtmp, 0) < 0) {
                count = jj;
                break;
            }
            pathtmp[strlen(pathtmp) - 1]++;
        }

    }
    lsassert(count > 0);
    aot_buffer_all = (aot_file_info *)malloc(count * sizeof(aot_file_info));
    assert(aot_buffer_all);
    aot_buffer_all_num = count;
    return count;
}

int aot_get_file_name(char *aot_file, char *buff, int index)
{
    lsassert(index >= 0);
    if (index == 0) {
        strcpy(buff, aot_file);
        goto out;
    }
    strcpy(buff, aot_file);
    strcat(buff, "A");
    buff[strlen(buff) - 1] += (index - 1);
out:
    if (access(buff, 0) < 0) {
        return -1;
    }
    return 0;
}

void dump_seg(aot_segment *p_segment, aot_header *p_header) 
{
    int pt_num = 
            (p_segment->details.seg_end - p_segment->details.seg_begin) / TARGET_PAGE_SIZE;
    fprintf(stderr, " --------seg start %lx tb_num %d pt_num %d env parallel %d ------\n", 
            p_segment->details.seg_begin, p_segment->segment_tbs_num,
            pt_num, tcg_ctx->tb_cflags & CF_PARALLEL);

    fprintf(stderr, "parallel:\n");
    aot_tb *p_aot_tbs;
    page_table_info *pt = (page_table_info *)((uintptr_t)p_header 
                + (uintptr_t)(p_segment->page_table_offset));
    for (int i = 0; i < pt_num; i++) {
        fprintf(stderr,"page %d:\n", i);
        p_aot_tbs = (aot_tb *)((uintptr_t)p_header + 
                (uintptr_t)pt[i].page_tbs_offset_parallel);
        int tb_num = pt[i].tb_num_in_page_parallel;
        for (int j = 0; j < tb_num; j++){
            fprintf(stderr, "j %d offset_in_segment %x\n", 
                    j, p_aot_tbs[j].offset_in_segment);
        }
    }

    fprintf(stderr, "unparallel:\n");
    for (int i = 0; i < pt_num; i++) {
        fprintf(stderr,"page %d:\n", i);
        pt = (page_table_info *)((uintptr_t)p_header 
                    + (uintptr_t)(p_segment->page_table_offset));
        p_aot_tbs = (aot_tb *)((uintptr_t)p_header + (uintptr_t)pt[i].page_tbs_offset);
        tb_num = pt[i].tb_num_in_page;
        for (int j = 0; j < tb_num; j++){
            fprintf(stderr, "j %d offset_in_segment %x\n", 
                    j, p_aot_tbs[j].offset_in_segment);
        }
    }
}

void dump_aot_buffer(aot_header *p_header)
{
    aot_segment *p_segment =
        (aot_segment *)((uintptr_t)p_header + p_header->segment_table_offset);
    for (int i = 0; i < p_header->segments_num; i++) {
        fprintf(stderr, "segments %d details:\n start %lx end %lx  page_table %lx \n",
                i, p_segment[i].details.seg_begin, p_segment[i].details.seg_end,
                p_segment[i].segment_tbs_num + (uintptr_t)p_header);
    }

    for (int i = 0; i < p_header->segments_num; i++) {
        dump_seg(&p_segment[i], p_header);
    }

}

time_t aot_st_ctime;

struct aot_segment *aot_find_segment(char *path, int offset, void *curr_aot_buffer)
{
    struct aot_header *p_header = (struct aot_header *)curr_aot_buffer;
    struct aot_segment *p_segment =
        (struct aot_segment *)(curr_aot_buffer + p_header->segment_table_offset);
    for (int i = 0; i < p_header->segments_num; i++) {
        if (p_segment[i].segment_tbs_num == 0) {
            continue;
        }
        char *lib_name = (char *)(curr_aot_buffer + p_segment[i].lib_name_offset);
        int seg_off_in_file = p_segment[i].details.file_offset;
        if (strcmp(path, lib_name) == 0 && seg_off_in_file == offset) {
            return &p_segment[i];
        } 
    }
    return NULL;
}

extern void trace_session_begin(uint64_t ins_length, uint64_t reg_store_addr,
    uint64_t eip, uint64_t mem_access_count);
static void* relkind_to_fixup_addr[] = {
    [LOAD_PAGEFLAGS_ROOT] = &pageflags_root,
    [LOAD_VPAES_ENC_TABLES] = (void *)latx_vpaes_enc_tables,
    [LOAD_VPAES_DEC_TABLES] = (void *)latx_vpaes_dec_tables,
    [LOAD_VPAES_KEYGEN_TABLES] = (void *)latx_vpaes_keygen_tables,
    [LOAD_VPAES_ENC_TABLES_XV] = (void *)latx_vpaes_enc_tables_xv,
    [LOAD_VPAES_DEC_TABLES_XV] = (void *)latx_vpaes_dec_tables_xv,
    [LOAD_HELPER_TRACE_SESSION_BEGIN] = trace_session_begin,
    [LOAD_HELPER_UPDATE_MXCSR_STATUS] = update_mxcsr_status,
    [LOAD_HELPER_FPATAN] = helper_fpatan,
    [LOAD_HELPER_FPTAN] = helper_fptan,
    [LOAD_HELPER_FPREM] = helper_fprem,
    [LOAD_HELPER_FPREM1] = helper_fprem1,
    [LOAD_HELPER_FRNDINT] = helper_frndint,
    [LOAD_HELPER_F2XM1] = helper_f2xm1,
    [LOAD_HELPER_FXTRACT] = helper_fxtract,
    [LOAD_HELPER_FYL2X] = helper_fyl2x,
    [LOAD_HELPER_FYL2XP1] = helper_fyl2xp1,
    [LOAD_HELPER_FSINCOS] = helper_fsincos,
    [LOAD_HELPER_FSIN] = helper_fsin,
    [LOAD_HELPER_FCOS] = helper_fcos,
    [LOAD_HELPER_FBLD_ST0] = helper_fbld_ST0,
    [LOAD_HELPER_FBST_ST0] = helper_fbst_ST0,
    [LOAD_HELPER_FXSAVE] = helper_fxsave,
    [LOAD_HELPER_FXRSTOR] = helper_fxrstor,
    [LOAD_HELPER_UPDATE_FP_STATUS] = update_fp_status,
    [LOAD_HELPER_CONVERT_FPREGS_64_TO_X80] = convert_fpregs_64_to_x80,
    [LOAD_HELPER_CONVERT_FPREGS_X80_TO_64] = convert_fpregs_x80_to_64,
    [LOAD_HELPER_CPUID] = helper_cpuid,
    [LOAD_HELPER_RAISE_INT] = helper_raise_int,
    [LOAD_HELPER_RAISE_ILLOP] = helper_raise_illop,
    [LOAD_HELPER_RAISE_TRAPOP] = helper_raise_trapop,
    [LOAD_HELPER_RAISE_GPF] = helper_raise_gpf,
    [LOAD_HELPER_RAISE_INTO] = helper_raise_into,
    [LOAD_HELPER_RAISE_BOUND] = helper_raise_bound,
#ifdef TARGET_X86_64
    [LOAD_HELPER_RAISE_SYSCALL] = helper_raise_syscall,
#endif

    [LOAD_HELPER_SMC_ST] = smc_store_helper_st,
    [LOAD_HELPER_SMC_VST] = smc_store_helper_vst,
    [LOAD_HELPER_SMC_VST_X4] = smc_store_helper_vst_x4,
#if defined(CONFIG_LATX_KZT)
    [LOAD_HELPER_KZT_GET_ALTERNATE] = (void *)kzt_get_alternate_pc,
#endif

    [LOAD_HOST_POW] = pow,
    [LOAD_HOST_SIN] = sin,
    [LOAD_HOST_COS] = cos,
    [LOAD_HOST_ATAN2] = atan2,
    [LOAD_HOST_LOGB] = logb,
    [LOAD_HOST_LOG2] = log2,
    [LOAD_HOST_SINCOS] = sincos,
    [LOAD_HOST_PFTABLE] = pf_table,
    [LOAD_HOST_LATLOCK] = lat_lock,
    [LOAD_HOST_RAISE_EX] = helper_raise_exception,
    [LOAD_HELPER_XGETBV] = helper_xgetbv,
    [LOAD_HELPER_EFLAGTF] = helper_eflagtf,
    [LOAD_HELPER_PCMPESTRI_XMM] = helper_pcmpestri_xmm,
    [LOAD_HELPER_PCMPESTRM_XMM] = helper_pcmpestrm_xmm,
    [LOAD_HELPER_PCMPISTRI_XMM] = helper_pcmpistri_xmm,
    [LOAD_HELPER_PCMPISTRM_XMM] = helper_pcmpistrm_xmm,
    [LOAD_HELPER_AESIMC_XMM] = helper_aesimc_xmm,
    [LOAD_HELPER_AESKEYGENASSIST_XMM] = helper_aeskeygenassist_xmm,
    [LOAD_HELPER_AESDEC_XMM] = helper_aesdec_xmm,
    [LOAD_HELPER_AESDECLAST_XMM] = helper_aesdeclast_xmm,
    [LOAD_HOST_AES_TE_LATX] = (void *)AES_Te_latx,
    [LOAD_HOST_AES_SBOX_LATX] = (void *)AES_sbox_latx,
    [LOAD_HOST_AES_VPAES_LASX] = (void *)AES_vpaes_lasx,
    [LOAD_HELPER_SHA1NEXTE] = helper_sha1nexte,
    [LOAD_HELPER_SHA1MSG1] = helper_sha1msg1,
    [LOAD_HELPER_SHA1MSG2] = helper_sha1msg2,
    [LOAD_HELPER_SHA256MSG1] = helper_sha256msg1,
    [LOAD_HELPER_SHA256MSG2] = helper_sha256msg2,
    [LOAD_HELPER_SHA1RNDS4_F0] = helper_sha1rnds4_f0,
    [LOAD_HELPER_SHA1RNDS4_F1] = helper_sha1rnds4_f1,
    [LOAD_HELPER_SHA1RNDS4_F2] = helper_sha1rnds4_f2,
    [LOAD_HELPER_SHA1RNDS4_F3] = helper_sha1rnds4_f3,
    [LOAD_HELPER_SHA256RNDS2_XMM0] = helper_sha256rnds2_xmm0,
    [LOAD_HELPER_XSETBV] = helper_xsetbv,
    [LOAD_HELPER_XSAVE] = helper_xsave,
    [LOAD_HELPER_XSAVEOPT] = helper_xsaveopt,
    [LOAD_HELPER_XRSTOR] = helper_xrstor,
#ifdef CONFIG_LATX_AVX_OPT
    [LOAD_HELPER_VPCLMULQDQ_YMM] = helper_vpclmulqdq_ymm,
    [LOAD_HELPER_VPCLMULQDQ_XMM] = helper_vpclmulqdq_xmm,
    [LOAD_HELPER_VAESDEC_YMM] = helper_vaesdec_ymm,
    [LOAD_HELPER_VAESDEC_XMM] = helper_vaesdec_xmm,
    [LOAD_HELPER_VAESDECLAST_YMM] = helper_vaesdeclast_ymm,
    [LOAD_HELPER_VAESDECLAST_XMM] = helper_vaesdeclast_xmm,
    [LOAD_HELPER_VAESENC_YMM] = helper_vaesenc_ymm,
    [LOAD_HELPER_VAESENC_XMM] = helper_vaesenc_xmm,
    [LOAD_HELPER_VAESENCLAST_YMM] = helper_vaesenclast_ymm,
    [LOAD_HELPER_VAESENCLAST_XMM] = helper_vaesenclast_xmm,
    [LOAD_HELPER_CVTPH2PS_YMM] = helper_cvtph2ps_ymm,
    [LOAD_HELPER_CVTPH2PS_XMM] = helper_cvtph2ps_xmm,
    [LOAD_HELPER_CVTPS2PH_YMM] = helper_cvtps2ph_ymm,
    [LOAD_HELPER_CVTPS2PH_XMM] = helper_cvtps2ph_xmm,
#endif


};

void aot_do_tb_reloc(TranslationBlock *tb, struct aot_tb *stb,
    target_ulong seg_begin, target_ulong seg_end)
{
    uint32_t *pinsn;
    uint64_t offset;
    uintptr_t helper_address;
    int lib_method_index;
    ADDR loacl_indirect_jmp_glue = indirect_jmp_glue;

    aot_rel_table = aot_buffer +
        ((aot_header *)aot_buffer)->rel_table_offset;
    for (int i = stb->rel_start_index; i != -1 && i <= stb->rel_end_index; i++) {
        pinsn = (uint32_t *)(tb->tc.ptr + aot_rel_table[i].tc_offset);
        switch (aot_rel_table[i].kind) {
        case B_PROLOGUE:
            assert(((*pinsn) & 0xfc000000) == 0x50000000);
            offset = (context_switch_bt_to_native - (uintptr_t)pinsn) >> 2;
            *pinsn = (0x50000000 | ((offset & 0xffff) << 10) |
                      ((offset >> 16) & 0x3ff));
            break;
        case B_EPILOGUE:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt);
            break;
        case B_EPILOGUE_RET_ID_3:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_id_3);
            break;
        case B_EPILOGUE_RET_ID_1:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_id_1);
            break;
        case B_EPILOGUE_RET_ID_0:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_id_0);
            break;
        case JIRL_EPILOGUE_RET_ID_1:
            lsassert((((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            reset_pcaddu18i_jirl_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_id_1);
            break;
        case JIRL_EPILOGUE_RET_ID_0:
            lsassert((((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            reset_pcaddu18i_jirl_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_id_0);
            break;
        case B_EPILOGUE_RET_0:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, context_switch_native_to_bt_ret_0);
            break;
        case B_NATIVE_JMP_GLUE2:
            lsassert(((*pinsn) & 0xfc000000) == 0x50000000 ||
            (((*pinsn) & 0xfe000000) == 0x1e000000 &&/* pcaddu18i */
            (*(pinsn + 1) & 0xfc000000) == 0x4c000000));
            light_tb_target_set_jmp_target((uintptr_t)tb->tc.ptr,
            (uintptr_t)pinsn, (uintptr_t)pinsn, loacl_indirect_jmp_glue);
            break;
        case LOAD_TB_ADDR:
            lsassert(aot_rel_table[i].rel_slots_num == 3);
            lsassert((*pinsn & 0xfe000000) == 0x14000000); /* lu12i.w */
            *pinsn &= 0xfe00001f;
            *pinsn |= (((uintptr_t)tb >> 12) & 0xfffff) << 5;

            pinsn++;
            lsassert((*pinsn & 0xffc00000) == 0x03800000); /* ori */
            *pinsn &= 0xffc003ff;
            *pinsn |= ((uintptr_t)tb & 0xfff) << 10;

            pinsn++;
            lsassert((*pinsn & 0xfe000000) == 0x16000000); /* lu32i.d */
            *pinsn &= 0xfe00001f;
            *pinsn |= (((uintptr_t)tb >> 32) & 0xfffff) << 5;

            break;
        case LOAD_CALL_TARGET:
            lsassert((seg_begin <= tb->pc) && (seg_end >= tb->pc));
            uintptr_t call_target = aot_rel_table[i].extra_addend + seg_begin;
            lsassert((*pinsn & 0xfe000000) == 0x14000000); /* lu12i.w */
            *pinsn &= 0xfe00001f;
            *pinsn |= ((call_target >> 12) & 0xfffff) << 5;

            pinsn++;
            lsassert((*pinsn & 0xffc00000) == 0x03800000); /* ori */
            *pinsn &= 0xffc003ff;
            *pinsn |= (call_target & 0xfff) << 10;

            pinsn++;
            if (aot_rel_table[i].rel_slots_num == 3) {
                *pinsn &= 0xfe00001f;
                *pinsn |= ((call_target >> 32) & 0xfffff) << 5;
            }else if(aot_rel_table[i].rel_slots_num == 2) {
               if (call_target >> 31) {
                    qemu_log_mask(LAT_LOG_AOT, "call_target %lx h32 no zero, but only have two slot\n",
                            call_target);
                    exit(-1);
               }
            }
            break;
        case LOAD_HELPER_BEGIN ... LOAD_HELPER_END:
            helper_address = (uintptr_t)relkind_to_fixup_addr[aot_rel_table[i].kind];
            lsassert(helper_address);
            lsassert((*pinsn & 0xfe000000) == 0x14000000); /* lu12i.w */
            *pinsn &= 0xfe00001f;
            *pinsn |= ((helper_address >> 12) & 0xfffff) << 5;

            pinsn++;
            lsassert((*pinsn & 0xffc00000) == 0x03800000); /* ori */
            *pinsn &= 0xffc003ff;
            *pinsn |= (helper_address & 0xfff) << 10;

            pinsn++;
            lsassert((*pinsn & 0xfe000000) == 0x16000000); /* lu32i.d */
            *pinsn &= 0xfe00001f;
            *pinsn |= ((helper_address >> 32) & 0xfffff) << 5;

            break;
        default:
            lib_method_index = aot_rel_table[i].kind - LOAD_TUNNEL_ADDR_BEGIN;
            lsassert(lib_method_index >= 0 &&
                lib_method_index < method_table_size);
            helper_address =
                (uintptr_t)method_table[lib_method_index].loongarch_addr;
            lsassert(helper_address);
            lsassert((*pinsn & 0xfe000000) == 0x14000000); /* lu12i.w */
            *pinsn &= 0xfe00001f;
            *pinsn |= ((helper_address >> 12) & 0xfffff) << 5;

            pinsn++;
            lsassert((*pinsn & 0xffc00000) == 0x03800000); /* ori */
            *pinsn &= 0xffc003ff;
            *pinsn |= (helper_address & 0xfff) << 10;

            pinsn++;
            lsassert((*pinsn & 0xfe000000) == 0x16000000); /* lu32i.d */
            *pinsn &= 0xfe00001f;
            *pinsn |= ((helper_address >> 32) & 0xfffff) << 5;

            break;
        }
    }
}
static aot_segment *get_segment(seg_info *seg, char *lib_name,
        uint64_t aot_offset, abi_long start, abi_long end,
        void **curr_aot_buffer)
{
    char aot_file_name[PATH_MAX];
    aot_segment *p_segment;
    lib_info *lib;

    if (segment_get_aot_file_name(seg, aot_file_name,
                                  sizeof(aot_file_name)) < 0) {
        return NULL;
    }
    const char *debug_pc_text = getenv("LATC_DEBUG_PC");
    bool debug_segment = debug_pc_text && *debug_pc_text &&
        strtoull(debug_pc_text, NULL, 0) >= (target_ulong)start &&
        strtoull(debug_pc_text, NULL, 0) < (target_ulong)end;
    if (debug_segment) {
        fprintf(stderr, "latc-aot: segment file=%s aot=%s offset=0x%lx start=0x%lx end=0x%lx\n",
                lib_name, aot_file_name, (unsigned long)aot_offset,
                (unsigned long)start, (unsigned long)end);
    }
    lib = lib_tree_lookup(aot_file_name);
    if (lib == NULL) {
        *curr_aot_buffer = NULL;
        lib = aot_load(lib_name, aot_file_name, curr_aot_buffer);
    } else if (!lib->is_unmapped){
        *curr_aot_buffer = lib->buffer;
    } else if (seg->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) {
        lib_tree_remove(aot_file_name);
        *curr_aot_buffer = NULL;
        return NULL;
    }
    if (*curr_aot_buffer == NULL) {
        if (debug_segment) {
            fprintf(stderr, "latc-aot: segment aot_load failed file=%s aot=%s\n",
                    lib_name, aot_file_name);
        }
        return NULL;
    }
    p_segment = aot_find_segment(lib_name, aot_offset, *curr_aot_buffer);
    if (debug_segment) {
        fprintf(stderr, "latc-aot: segment buffer=%p record=%p\n",
                *curr_aot_buffer, p_segment);
    }
    if (p_segment == NULL) {
        if (seg->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) {
            lib_tree_remove(aot_file_name);
            *curr_aot_buffer = NULL;
        }
        return NULL;
    }
    if (p_segment->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) {
        if (p_segment->details.seg_begin != start ||
            p_segment->details.seg_end != end) {
            lib_tree_remove(aot_file_name);
            *curr_aot_buffer = NULL;
            return NULL;
        }
    }
    if ((p_segment->details.seg_begin >> 31 == 0)
            && (((uint64)(end) >> 31) != 0)
            && (start > p_segment->details.seg_begin)){
        qemu_log_mask(LAT_LOG_AOT, "seg start h32 not zero\n");
        assert(lib);
        if (seg->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) {
            lib_tree_remove(aot_file_name);
            *curr_aot_buffer = NULL;
        } else {
            lib->is_unmapped = 1;
        }
        return NULL;
    }
        
    return p_segment;
}

static void aot_guest_code_protect(target_ulong seg_begin,
        target_ulong seg_end, aot_segment *p_segment, void * curr_aot_buffer)
{
    page_table_info *pt = (page_table_info *)
        (p_segment->page_table_offset + (uintptr_t)curr_aot_buffer);
    int pt_num =
        (p_segment->details.seg_end - p_segment->details.seg_begin) >> TARGET_PAGE_BITS;
#ifdef CONFIG_LATX_DEBUG
    struct aot_tb *p_aot_tbs =
        (struct aot_tb *)(curr_aot_buffer + p_segment->segment_tbs_offset);
    assert((uintptr_t)pt + (pt_num - 1) * sizeof(page_table_info) < (uintptr_t)p_aot_tbs);
#endif
    for (int i = 0; i < pt_num; i++) {
        if (pt[i].tb_num_in_page || pt[i].tb_num_in_page_parallel) {
            tb_page_addr_t page_addr = seg_begin + i * TARGET_PAGE_SIZE;
            int flags = page_get_flags(page_addr);
            if (flags & PAGE_WRITE) {
                target_ulong addr;
                int flags2;
                int prot;
                page_addr &= qemu_host_page_mask;
                prot = 0;
                for (addr = page_addr; addr < page_addr + qemu_host_page_size;
                        addr += TARGET_PAGE_SIZE) {
                    flags2 = page_get_flags(addr);
                    prot |= flags2;
                    page_set_flags(addr, addr + TARGET_PAGE_SIZE, flags2 & ~PAGE_WRITE);
                }
                mprotect(g2h_untagged(page_addr), qemu_host_page_size,
                        (prot & PAGE_BITS) & ~PAGE_WRITE);
            }

        }
    }
}

void recover_aot_tb(char *lib_name, uint64_t aot_offset, abi_long start,
        abi_long len) 
{
    seg_info *seg;
    void *curr_aot_buffer = NULL;
    struct aot_segment *p_segment;

    if (!option_load_aot) {
        return;
    }
    if (tcg_ctx->code_gen_ptr - tcg_ctx->code_gen_buffer >
        AOT_MAX_CODE_GEN_BUFFER_SIZE) {
        #ifdef CONFIG_LATX_DEBUG
        qemu_log_mask(LAT_LOG_AOT, "code buff is too large, no need aot.\n");
        #endif
        return;
    }
    seg = segment_tree_lookup2(start, start + len);
    const char *debug_pc_text = getenv("LATC_DEBUG_PC");
    bool debug_segment = debug_pc_text && *debug_pc_text &&
        strtoull(debug_pc_text, NULL, 0) >= (target_ulong)start &&
        strtoull(debug_pc_text, NULL, 0) < (target_ulong)(start + len);
    if (debug_segment) {
        fprintf(stderr, "latc-aot: recover file=%s offset=0x%lx start=0x%lx len=0x%lx seg=%p\n",
                lib_name, (unsigned long)aot_offset, (unsigned long)start,
                (unsigned long)len, seg);
    }
    if (!seg) {
        return;
    }
    if (strcmp(seg->file_name, lib_name)) {
        return;
    }
    if ((seg->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) &&
        (seg->seg_begin != start || seg->seg_end != start + len)) {
        return;
    }

    /* First, we should identify whether this segment is in aot. */
    p_segment = get_segment(seg, lib_name, aot_offset, start, start + len,
                            &curr_aot_buffer);
    if (debug_segment) {
        fprintf(stderr, "latc-aot: recover buffer=%p record=%p\n",
                curr_aot_buffer, p_segment);
    }

    if (p_segment == NULL) {
        return;
    }

    /* Dump this segment info */
    if (option_debug_aot) {
        qemu_log_mask(LAT_LOG_AOT, "---------------------------------------------\n");
        qemu_log_mask(LAT_LOG_AOT,"buff %s\n", lib_name);
        qemu_log_mask(LAT_LOG_AOT, "---------------------------------------------\n");
    }

    if ((seg->seg_begin == start) && (seg->seg_end == start + len)) {
        seg->buffer = curr_aot_buffer;
        seg->p_segment = p_segment;
        seg->seg_flag |= SEG_AOT_LOADED;
        aot_test_mark_loaded(lib_name);
    }
    if (p_segment->aot_file_type & ELF_AOT_FILE) {
        aot_guest_code_protect(start, start + len, p_segment, curr_aot_buffer);
    }
}

static void close_all_fd(void) 
{
    DIR *dir;
    struct dirent *entry;
    int retval, fd;
    
    dir = opendir("/dev/fd");
    if (dir == NULL) {
    	return;
    }
    /* rewind = 0; */
    while ((entry = readdir(dir)) != NULL) {
    	if (entry->d_name[0] == '.') {
    		continue;
    	}
    	fd = atoi(entry->d_name);
    	if (dirfd(dir) == fd) {
    		continue;
    	}
    	if (fd < 3) {
    		continue;
    	}
    
    	retval = close(fd);
    	if (retval) {
    		break;
    	}
    }
    
    closedir(dir);
    return;
}

static void creat_daemon(bool is_end)
{
    pid_t ppid = getpid();
    pid_t pid1 = fork();
    if (pid1) {
    	_exit(0);
    }
    close_all_fd();
    if (setsid() < 0) {
    	qemu_log_mask(LAT_LOG_AOT, "setid failed\n");
    	_exit(0);
    }
    /* chdir("~/"); */
    while (getppid() == ppid) {};
    umask(0);
}

#define AOT_EXIT_EXCLUSIVE_TIMEOUT_MS 1000

#define AOT_GENERATION_RATIO_DENOMINATOR 20

static bool aot_should_generate(void)
{
    uint64_t dynamic_tbs = aot_dynamic_tb_count;
    uint64_t total_tbs = aot_total_tb_count;
    uint64_t threshold;

    if (dynamic_tbs == 0 || total_tbs == 0) {
        return false;
    }
    threshold = total_tbs / AOT_GENERATION_RATIO_DENOMINATOR;
    threshold += total_tbs % AOT_GENERATION_RATIO_DENOMINATOR != 0;
    return dynamic_tbs >= threshold;
}

void aot_exit_entry(CPUState *cpu, AOTExitReason reason)
{
    TaskState *ts = cpu->opaque;
    bool daemonize = aot_exit_worker_should_daemonize(
        ts && ts->ipc_namespace_isolated);

    if (!option_aot) {
        return;
    }
    if (option_aot_generate == 0) {
        return;
    }
    if (option_aot_generate < 0 && !aot_should_generate()) {
        return;
    }
    if (in_pre_translate) {
	qemu_log_mask(LAT_LOG_AOT, "FIXME: tb flush in pre translate\n");
	_exit(0);
    }

    bool exclusive_started = false;
    bool in_exclusive_context = cpu_in_exclusive_context(cpu);
    if (!in_exclusive_context) {
        if (reason == AOT_EXIT_FINAL) {
            if (!start_exclusive_timeout(AOT_EXIT_EXCLUSIVE_TIMEOUT_MS)) {
                qemu_log_mask(LAT_LOG_AOT,
                              "skip final aot: exclusive wait timeout\n");
                return;
            }
        } else {
            start_exclusive();
        }
        exclusive_started = true;
    }

    sigset_t sigset;
    int signum = SIGCHLD;
    struct sigaction old_sa;

    /* Get sigset. */
    if (sigprocmask(0, NULL, &sigset) < 0) {
	qemu_log_mask(LAT_LOG_AOT, "get sigprocmask error\n");
        goto parent_exit;
    }

    /* Get old_sa. */
    if (sigaction(signum, NULL, &old_sa) < 0) {
        qemu_log_mask(LAT_LOG_AOT, "get sigaction error\n");
        goto parent_exit;
    }

    if (old_sa.sa_handler != SIG_DFL) {
        struct sigaction new_sa;
        new_sa.sa_handler = SIG_DFL;
        sigemptyset(&new_sa.sa_mask);
        new_sa.sa_flags = 0;
        if (sigaction(signum, &new_sa, NULL) < 0) {
            qemu_log_mask(LAT_LOG_AOT, "sigaction new_sa error\n");
            goto parent_exit;
        }
    }

    if (sigismember(&sigset, signum)) {
        sigset_t unblock_set;
        sigemptyset(&unblock_set);
        sigaddset(&unblock_set, signum);
        if (sigprocmask(SIG_UNBLOCK, &unblock_set, NULL) < 0) {
            qemu_log_mask(LAT_LOG_AOT, "unblock SIGCHLD error\n");
            goto parent_exit;
        }
    }

    pid_t pid = fork();
    if (pid) {
        if (pid > 0) {
            waitpid(pid, NULL, 0);
            if (old_sa.sa_handler != SIG_DFL) {
                sigaction(signum, &old_sa, NULL);
            }
            if (sigismember(&sigset, signum)) {
                sigemptyset(&sigset);
                sigaddset(&sigset, signum);
                sigprocmask(SIG_BLOCK, &sigset, NULL);
            }
        } else {
            qemu_log_mask(LAT_LOG_AOT, "fork 0 failed\n");
        }

parent_exit:
        if (exclusive_started) {
            end_exclusive();
        }
        return;
    }

    if (daemonize) {
        creat_daemon(reason == AOT_EXIT_FINAL);
    } else {
        close_all_fd();
    }

    aot_generate(cpu);
    _exit(EXIT_SUCCESS);
}

void aot_mark_dynamic_tb(TranslationBlock *tb)
{
    if (!option_aot || option_aot_generate >= 0 || in_pre_translate ||
        (tb->bool_flags & IS_TUNNEL_LIB) ||
        page_get_page_state(tb->pc) == PAGE_SMC) {
        return;
    }
    if (tb->bool_flags & AOT_STATS_COUNTED) {
        return;
    }
    tb->bool_flags |= AOT_STATS_COUNTED;
    aot_dynamic_tb_count++;
    aot_total_tb_count++;
}

void aot_mark_recovered_tb(TranslationBlock *tb)
{
    (void)tb;
    if (!option_aot || option_aot_generate >= 0 || in_pre_translate) {
        return;
    }
    if (tb->bool_flags & AOT_STATS_COUNTED) {
        return;
    }
    tb->bool_flags |= AOT_STATS_COUNTED;
    aot_total_tb_count++;
}

void aot_unmark_tb(TranslationBlock *tb)
{
    if (!(tb->bool_flags & AOT_STATS_COUNTED)) {
        return;
    }
    tb->bool_flags &= ~AOT_STATS_COUNTED;
    assert(aot_total_tb_count > 0);
    aot_total_tb_count--;
    if (!(tb->bool_flags & IS_AOT_TB)) {
        assert(aot_dynamic_tb_count > 0);
        aot_dynamic_tb_count--;
    }
}

void aot_reset_tb_stats(void)
{
    aot_dynamic_tb_count = 0;
    aot_total_tb_count = 0;
}

void aot_init(void)
{
    if (!option_aot) {
        return;
    }
    segment_tree_init();
    wine_sec_tree_init();
    smc_tree_init();
    if (option_load_aot) {
        aot_link_tree_init();
        merge_segment_tree_init();
        lib_tree_init();
        page_tree_init();
    }
}

target_ulong aot_get_call_offset(ADDRX addr)
{
    TranslationBlock *tb = lsenv->tr_data->curr_tb;
    target_ulong call_offset = 0;
    seg_info *curr_tb_seg = segment_tree_lookup(tb->pc);
    if (curr_tb_seg) {
        call_offset = addr - curr_tb_seg->seg_begin;
    }
    return call_offset;
}
#else
target_ulong aot_get_call_offset(ADDRX addr)
{
    return 0;
}
#endif
