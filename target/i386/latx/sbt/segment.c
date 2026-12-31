/*
 * SPDX-FileCopyrightText: 2021-2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/**
 * @file segment.c
 * @author wwq <weiwenqiang@mail.ustc.edu.cn>
 * @brief AOT optimization
 */
#include "segment.h"
#include "ts.h"
#include "latx-options.h"

#ifdef CONFIG_LATX_AOT
static GTree *segment_tree;
static GTree *wine_sec_tree;

int segment_get_aot_file_name(const seg_info *seg, char *name,
                              size_t name_size)
{
    char *path_hash;
    const char *base;
    const char *profile_suffix = "";
    /* These modes can emit different code for the same guest image. */
    static const char *const tags[3][2] = {
        { "ymmh4-off-", "ymmh4-off-z-" },
        { "ymmh4-save-", "ymmh4-save-z-" },
        { "ymmh4-split-", "ymmh4-split-z-" },
    };
    int mode = option_sse_ymmh ? 1 + option_sse_ymmh_opt : 0;
    const char *ymmh_tag = tags[mode][option_avx_zero_opt];
    int len;

    if (!seg || !seg->file_name || !name || !name_size) {
        return -EINVAL;
    }
    path_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                              seg->file_name, -1);
    if (!path_hash) {
        return -ENOMEM;
    }
    base = strrchr(seg->file_name, '/');
    base = base ? base + 1 : seg->file_name;
    if (option_aot_pe_profile && !strcasecmp(base, "libcef.dll")) {
        profile_suffix = aot_process_profile;
    }
    if (seg->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) {
        len = snprintf(name, name_size, "v2-%02x-%s%s-%" PRIx64 "%s%s",
                       seg->aot_file_type, ymmh_tag, path_hash,
                       (uint64_t)seg->seg_begin,
                       profile_suffix[0] ? "-" : "", profile_suffix);
    } else {
        len = snprintf(name, name_size, "v2-%02x-%s%s",
                       seg->aot_file_type, ymmh_tag, path_hash);
    }
    g_free(path_hash);
    if (len < 0 || (size_t)len >= name_size) {
        return -ENAMETOOLONG;
    }
    return 0;
}

static void seg_delete(gconstpointer a) {
    seg_info *oldkey = (seg_info *)a;
    char aot_file_name[PATH_MAX];

    lsassert(oldkey);
    lsassert(oldkey->file_name);
    if ((oldkey->seg_flag & SEG_AOT_LOADED) && oldkey->buffer &&
        (oldkey->aot_file_type & (PE_AOT_FILE | CACHE_AOT_FILE)) &&
        segment_get_aot_file_name(oldkey, aot_file_name,
                                  sizeof(aot_file_name)) == 0) {
        lib_tree_remove(aot_file_name);
    }
    free(oldkey->file_name);
    free(oldkey);
}

static gint seg_cmp(gconstpointer a, gconstpointer b)
{
    seg_info *pa = (seg_info *)a;
    seg_info *pb = (seg_info *)b;

    assert(pa && pb);
    if (pa->seg_end && pb->seg_end) {
        if ((pa->seg_begin < pb->seg_end)
            && (pa->seg_end > pb->seg_begin)) {
                return 0;
        }
        return pa->seg_begin > pb->seg_begin ? 1 : -1;
    } else if (pa->seg_end == 0) {
        if (pa->seg_begin >= pb->seg_begin &&
                pa->seg_begin < pb->seg_end) {
            return 0;
        }
    }else if (pb->seg_end == 0) {
        if (pb->seg_begin >= pa->seg_begin &&
                pb->seg_begin < pa->seg_end) {
            return 0;
        }
    }
    return pa->seg_begin > pb->seg_begin ? 1 : -1;

}

void segment_tree_init(void)
{
    segment_tree = g_tree_new_full((GCompareDataFunc)seg_cmp,
        NULL, NULL, (GDestroyNotify)seg_delete);
    lsassert(segment_tree);
}

static gboolean dump_segment_tree_node(gpointer key, gpointer val,
                                       gpointer data)
{
    static int index;
    seg_info **vec = (seg_info **)data;
    seg_info *seg = (seg_info *)val;
    if ((seg->seg_end - seg->seg_begin) / TARGET_PAGE_SIZE > 204800) {
        qemu_log_mask(LAT_LOG_AOT, "seg %s is too large\n", seg->file_name);
        return 0;
    }
    seg->first_tb_id = -1;
    seg->last_tb_id = -2;
    vec[index++] = seg;
    return 0;
}

static void wine_sec_tree_remove(wine_sec_info *sec)
{
    g_tree_remove(wine_sec_tree, sec);
}

uint64_t deal_seg(wine_sec_info *wine_sec, bool is_pread, uint64_t aot_offset,
        char *buf, int fd, int target_prot, abi_long len, abi_long start)
{
    char path[PATH_MAX];
    int pathname_len;

    if (fd <= 2) {
       return aot_offset;
    }

    sprintf(path, "/proc/self/fd/%d", fd);
    pathname_len = readlink(path, buf, PATH_MAX);
    assert(pathname_len >= 0 && pathname_len + 1 <= PATH_MAX);
    buf[pathname_len] = '\0';

    if (is_pread && !is_pe_file(buf)) {
        return aot_offset;
    }

    if (wine_sec) {
	if (strcmp(buf, wine_sec->file_name)) {
	    wine_sec_tree_remove(wine_sec);
	} else {
	    aot_offset = wine_sec->offset;
	}
	assert(pathname_len >= 0 && pathname_len + 1 <= PATH_MAX);
    }
    if (pathname_len > 5) {
        segment_tree_insert(buf, aot_offset, start, start + len);
    }
    if (option_aot_wine && !wine_sec) {
        wine_dll_handle(buf, pathname_len, target_prot, start, len,
            aot_offset, fd);
    }
    /* debug info */
    if (option_debug_aot)
        qemu_log_mask(LAT_LOG_AOT,
                "file: %-50s\toffset: 0x%" PRIx64 "\tlen: 0x"
                TARGET_ABI_FMT_lx "\tva 0x" TARGET_ABI_FMT_lx "\n",
                buf, aot_offset, len, start);
    return aot_offset;

}

#include "ts.h"
#include <syscall.h>
void segment_tree_insert(char *name, target_ulong offset, target_ulong begin,
        target_ulong end)
{
    struct stat statbuf;
    if(stat(name, &statbuf)) {
        qemu_log_mask(LAT_LOG_AOT, "segment_tree_insert stat %s failed\n", name);
        return;
    }

    seg_info *seg = (seg_info *)malloc(sizeof(seg_info));
    if (seg == NULL) {
        qemu_log_mask(LAT_LOG_AOT, "Error! No memory for segment_tree_insert alloc!\n");
        _exit(-1);
    }

    seg->file_name = (char *)malloc(strlen(name) + 1);
    if (seg->file_name == NULL) {
        qemu_log_mask(LAT_LOG_AOT, "Error! No memory for segment_tree_insert alloc!\n");
        _exit(-1);
    }
    strncpy(seg->file_name, name, strlen(name) + 1);

    seg->file_offset = offset;
    seg->seg_begin = begin;
    seg->seg_end = end;
    seg->tv_sec = statbuf.st_mtim.tv_sec;
    seg->lib_size = statbuf.st_size;
    seg->buffer = NULL;
    seg->p_segment = NULL;
    seg->seg_flag = 0;
    seg->aot_file_type = get_file_type(name);
    if (is_elf_file(name)) {
       seg->seg_flag = IS_ELF_SEG;
    }
    segment_tree_remove_range(begin, end);
    /* Now insert this new segment into segment_tree */
    g_tree_replace(segment_tree, seg, seg);
}

static void wine_sec_delete(gconstpointer a) {
    wine_sec_info *oldkey = (wine_sec_info *)a;
    lsassert(oldkey);
    lsassert(oldkey->file_name);
    free(oldkey->file_name);
    free(oldkey);
}

static gint wine_sec_cmp(gconstpointer a, gconstpointer b)
{
    wine_sec_info *pa = (wine_sec_info *)a;
    wine_sec_info *pb = (wine_sec_info *)b;

    if (pa->addr < pb->addr) {
        return -1;
    } else if (pb->addr < pa->addr) {
        return 1;
    } else {
        return 0;
    }
}
void wine_sec_tree_init(void)
{
    wine_sec_tree = g_tree_new_full((GCompareDataFunc)wine_sec_cmp,
        NULL, NULL, (GDestroyNotify)wine_sec_delete);
    lsassert(wine_sec_tree);
}

static void wine_sec_tree_insert(target_ulong addr, uint64_t offset, char* file_name)
{
    wine_sec_info *sec = (wine_sec_info *)malloc(sizeof(wine_sec_info));
    if (sec == NULL) {
        qemu_log_mask(LAT_LOG_AOT, "Error! No memory for segment_tree_insert alloc!\n");
        _exit(-1);
    }

    sec->addr = addr;
    sec->offset = offset;
    sec->file_name = (char *)malloc(strlen(file_name) + 1);
    if (sec->file_name == NULL) {
        qemu_log_mask(LAT_LOG_AOT, "Error! No memory for segment_tree_insert alloc!\n");
        _exit(-1);
    }
    strncpy(sec->file_name, file_name, strlen(file_name) + 1);
    g_tree_replace(wine_sec_tree, sec, sec);
}

wine_sec_info *wine_sec_tree_lookup(target_ulong pc)
{
    if (option_aot) {
        wine_sec_info key = {.addr = pc, .offset = 0, .file_name = NULL};
        return (wine_sec_info *)g_tree_lookup(wine_sec_tree, &key);
    }
    return NULL;
}

static bool wine_dll_is_code(char * type)
{
    const char * code_type [] = {".text", "_text32"};
    for (int i = 0; i < sizeof(code_type) / sizeof(const char *); i++) {
        if(!strncmp(type, code_type[i], 8)) {
            return true;
        }
    }
    return false;
}

static bool wine_dll_inset_sec(abi_ulong map_start, abi_ulong map_len, int map_fd)
{
    wine_dos_mz_head dos_head;
    wine_pe_nt_head pe_head;
    wine_sec_head sec[WINE_PE_H_SEC_MAX_NUMS];
    struct stat st;
    uint32_t signature;
    off_t nt_offset, sec_offset;
    size_t optional_min;
    size_t section_bytes;
    char path[PATH_MAX], buf[PATH_MAX];
    int pathname_len;
    bool has_code_section = false;

    if (fstat(map_fd, &st) < 0 || st.st_size < sizeof(dos_head) ||
        pread(map_fd, &dos_head, sizeof(dos_head), 0) != sizeof(dos_head)) {
        return false;
    }
    if (dos_head.e_magic != IMAGE_DOS_SIGNATURE) {
        qemu_log_mask(LAT_LOG_AOT, "err magic %x\n", dos_head.e_magic);
        return false;
    }
    nt_offset = dos_head.e_lfanew;
    if (nt_offset < 0 || nt_offset > st.st_size ||
        st.st_size - nt_offset < sizeof(pe_head) ||
        (off_t)nt_offset > map_len ||
        sizeof(pe_head) > map_len - nt_offset ||
        pread(map_fd, &signature, sizeof(signature), nt_offset) !=
            sizeof(signature) ||
        pread(map_fd, &pe_head, sizeof(pe_head), nt_offset) !=
            sizeof(pe_head) ||
        signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    if (pe_head.NumberOfSections == 0 ||
        pe_head.NumberOfSections > WINE_PE_H_SEC_MAX_NUMS) {
        return false;
    }
    section_bytes = pe_head.NumberOfSections;
    section_bytes *= sizeof(wine_sec_head);
    if (pe_head.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        optional_min = WINE_PE_H_OPT32_FIXED_SIZE;
    } else if (pe_head.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        optional_min = WINE_PE_H_OPT64_FIXED_SIZE;
    } else {
        return false;
    }
    /* Data directories are variable in number and are not read here. */
    if (pe_head.SizeOfOptionalHeader < optional_min) {
        return false;
    }
    sec_offset = nt_offset + PE_OPTIONAL_HEADER_OFFSET +
                 pe_head.SizeOfOptionalHeader;
    if (sec_offset < nt_offset || sec_offset > st.st_size ||
        sec_offset > map_len ||
        section_bytes > st.st_size - sec_offset ||
        section_bytes > map_len - sec_offset) {
        return false;
    }
    if (pread(map_fd, sec, section_bytes, sec_offset) != section_bytes) {
        return false;
    }
    for (int i = 0; i < pe_head.NumberOfSections; i++) {
        if (wine_dll_is_code(sec[i].Name)) {
            if (sec[i].VirtualAddress > (abi_ulong)-1 - map_start) {
                return false;
            }
            has_code_section = true;
        }
    }
    if (!has_code_section) {
        return true;
    }
    if (snprintf(path, sizeof(path), "/proc/self/fd/%d", map_fd) >=
        sizeof(path)) {
        return false;
    }
    pathname_len = readlink(path, buf, sizeof(buf) - 1);
    if (pathname_len < 0 || pathname_len == sizeof(buf) - 1) {
        return false;
    }
    buf[pathname_len] = '\0';
    for (int i = 0; i < pe_head.NumberOfSections; i++) {
        if (wine_dll_is_code(sec[i].Name)) {
            wine_sec_info info = {0};
            info.addr = map_start + sec[i].VirtualAddress;
            info.offset = sec[i].VirtualAddress;
            wine_sec_tree_insert(info.addr, info.offset, buf);
        }
    }
    return true;
}

enum { WINE_PE_SUFFIX_LEN = sizeof(".dll") - 1 };

bool wine_dll_handle(char *file_name, int name_len, int target_prot,
    abi_ulong map_start, abi_ulong map_len, int map_offset, int map_fd)
{
    char name_type[WINE_PE_SUFFIX_LEN + 1] = {0};
    const char * pe_file [] = {".dll", ".exe", ".sys", ".drv"};
    bool is_pe = false;
    if (name_len < WINE_PE_SUFFIX_LEN) {
        return false;
    }
    for (int i = 0; i < WINE_PE_SUFFIX_LEN; i++) {
        name_type[i] = tolower(file_name[name_len - WINE_PE_SUFFIX_LEN + i]);
    }
    for (int i = 0; i < sizeof(pe_file) / sizeof(const char *); i++) {
        if(strstr(name_type, pe_file[i])) {
           is_pe = true;
           break;
        }
    }
    if (is_pe && map_offset == 0) {
        return wine_dll_inset_sec(map_start, map_len, map_fd);
    }

    return false;
}

bool wine_dll_track_sections(abi_ulong map_start, abi_ulong map_len,
                             int map_offset, int map_fd)
{
    char path[64];
    char file_name[PATH_MAX];
    int name_len;

    if (map_fd <= 2 || map_offset != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "/proc/self/fd/%d", map_fd);
    name_len = readlink(path, file_name, sizeof(file_name) - 1);
    if (name_len <= WINE_PE_SUFFIX_LEN) {
        return false;
    }
    file_name[name_len] = '\0';
    return wine_dll_handle(file_name, name_len, 0, map_start, map_len,
                           map_offset, map_fd);
}

seg_info *segment_tree_lookup(target_ulong pc)
{
    if (option_aot) {
        seg_info key = {.file_name = NULL, .file_offset = 0,
                        .seg_begin = pc, .seg_end = 0};
        return (seg_info *)g_tree_lookup(segment_tree, &key);
    }
    return NULL;
}

seg_info *segment_tree_lookup2(target_ulong begin, target_ulong end)
{
    if (option_aot) {
        seg_info key = {.file_name = NULL, .file_offset = 0,
                        .seg_begin = begin, .seg_end = end};
        return (seg_info *)g_tree_lookup(segment_tree, &key);
    }
    return NULL;
}

void segment_tree_remove(seg_info* val)
{
    g_tree_remove(segment_tree, val);
}

void segment_tree_remove_range(target_ulong begin, target_ulong end)
{
    seg_info *seg;

    if (begin >= end) {
        return;
    }
    /* A segment describes one mapping identity; partial replacement also
     * invalidates that identity, as in segment_tree_insert(). */
    while ((seg = segment_tree_lookup2(begin, end))) {
        segment_tree_remove(seg);
    }
}

static bool check_winepe_segment(seg_info * res) {
    char *file_name = basename(res->file_name);
    for (int i = 0; i < 100; i++) {
        if (!latx_aot_wine_pefiles_cache[i]) {
            return false;
        }
        if (!strcmp(latx_aot_wine_pefiles_cache[i], file_name)) {
            return true;
        }
    }
    return false;
}

bool segment_tree_winepe_lookup(target_ulong pc)
{
    if (!option_aot || !latx_aot_wine_pefiles_cache)
        return false;
    seg_info * res;
    seg_info key = {.file_name = NULL, .file_offset = 0, .seg_begin = pc,
                    .seg_end = 0};
    res = (seg_info *)g_tree_lookup(segment_tree, &key);
    if(res) {
        if(check_winepe_segment(res))
            return true;
    }
    return false;
}

gint get_segment_num(void)
{
    return g_tree_nnodes(segment_tree);
}

void do_segment_record(seg_info **seg_info_vector)
{
    g_tree_foreach(segment_tree, dump_segment_tree_node, seg_info_vector);
}
#endif
