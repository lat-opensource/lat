#include "qemu/osdep.h"
#include "lat-file-digest.h"

#include "latc_native_export.h"

#include <fcntl.h>
#include "lat-aot-v2.h"
#include "lat-native-image.h"
#include "lat-eflags-link.h"
#include "latc-build-id.h"
#include "latc-bundle-loader.h"
#include "latx-config.h"
#include "lat-translation-config.h"
#include "pe-image.h"
#include "translate.h"
#include "crypto/aes.h"
#include "../translator/tr-vpaes.h"

#include <elf.h>
#include <glib.h>
#include <sys/mman.h>

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static uint32_t native_semantic_flags(const aot_tb *tb)
{
    return ((tb->bool_flags & IS_CODE64) ? LAT_AOT_TB_CODE64 : 0) |
        ((tb->cflags & CF_PARALLEL) ? LAT_AOT_TB_PARALLEL : 0);
}

static gint compare_native_tb(gconstpointer left, gconstpointer right)
{
    const LatNativeTbV1 *a = left;
    const LatNativeTbV1 *b = right;
    if (a->guest_pc != b->guest_pc) {
        return a->guest_pc < b->guest_pc ? -1 : 1;
    }
    if (a->flags != b->flags) {
        return a->flags < b->flags ? -1 : 1;
    }
    return 0;
}

static void sort_native_tbs(GArray *native_tbs)
{
    g_array_sort(native_tbs, compare_native_tb);
}

static gint compare_native_tb_code(gconstpointer left, gconstpointer right)
{
    const LatNativeTbV1 *a = *(const LatNativeTbV1 *const *)left;
    const LatNativeTbV1 *b = *(const LatNativeTbV1 *const *)right;
    if (a->code_offset != b->code_offset) {
        return a->code_offset < b->code_offset ? -1 : 1;
    }
    return 0;
}

static int native_tb_index_for_code(const GArray *native_tbs,
                                    const GArray *code_order,
                                    uint64_t code_offset)
{
    guint left = 0;
    guint right = code_order->len;
    while (left < right) {
        guint middle = left + (right - left) / 2;
        const LatNativeTbV1 *tb = g_array_index(
            code_order, const LatNativeTbV1 *, middle);
        if (tb->code_offset <= code_offset) {
            left = middle + 1;
        } else {
            right = middle;
        }
    }
    if (!left) {
        return -1;
    }
    const LatNativeTbV1 *tb = g_array_index(
        code_order, const LatNativeTbV1 *, left - 1);
    if (code_offset >= tb->code_offset + tb->code_size) {
        return -1;
    }
    return (int)(tb - &g_array_index(native_tbs, LatNativeTbV1, 0));
}

static gint compare_uint64(gconstpointer left, gconstpointer right)
{
    uint64_t a = *(const uint64_t *)left;
    uint64_t b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

static gint compare_native_pc_map(gconstpointer left, gconstpointer right)
{
    const LatNativePcMapV2 *a = left;
    const LatNativePcMapV2 *b = right;
    if (a->host_offset_begin != b->host_offset_begin) {
        return a->host_offset_begin < b->host_offset_begin ? -1 : 1;
    }
    if (a->host_offset_end != b->host_offset_end) {
        return a->host_offset_end < b->host_offset_end ? -1 : 1;
    }
    return 0;
}

static void sort_native_pc_maps(GArray *maps)
{
    for (guint i = 1; i < maps->len; i++) {
        if (compare_native_pc_map(&g_array_index(maps, LatNativePcMapV2, i - 1),
                                  &g_array_index(maps, LatNativePcMapV2, i)) > 0) {
            g_array_sort(maps, compare_native_pc_map);
            return;
        }
    }
}

static bool native_tb_target_exists(const GArray *tbs, uint64_t guest_pc,
                                    uint32_t flags)
{
    guint left = 0;
    guint right = tbs->len;
    while (left < right) {
        guint middle = left + (right - left) / 2;
        const LatNativeTbV1 *tb = &g_array_index(
            tbs, LatNativeTbV1, middle);
        if (tb->guest_pc < guest_pc ||
            (tb->guest_pc == guest_pc && tb->flags < flags)) {
            left = middle + 1;
        } else {
            right = middle;
        }
    }
    if (left < tbs->len) {
        const LatNativeTbV1 *tb = &g_array_index(
            tbs, LatNativeTbV1, left);
        if (tb->guest_pc == guest_pc && tb->flags == flags) {
            return true;
        }
    }

    left = 0;
    right = tbs->len;
    while (left < right) {
        guint middle = left + (right - left) / 2;
        const LatNativeTbV1 *tb = &g_array_index(
            tbs, LatNativeTbV1, middle);
        if (tb->guest_pc < guest_pc) {
            left = middle + 1;
        } else {
            right = middle;
        }
    }
    if (left >= tbs->len) {
        return false;
    }
    const LatNativeTbV1 *tb = &g_array_index(tbs, LatNativeTbV1, left);
    if (tb->guest_pc != guest_pc) {
        return false;
    }
    return left + 1 == tbs->len ||
        g_array_index(tbs, LatNativeTbV1, left + 1).guest_pc != guest_pc;
}

static GArray *pe32_highlow_rvas(const GByteArray *guest, LatPeImageV2 *pe)
{
    uint64_t offset;
    if (guest->len < 2 || memcmp(guest->data, "MZ", 2) ||
        lat_pe_image_parse_x86_v2(guest->data, guest->len, pe, NULL, 0) ||
        pe->machine != LAT_PE_MACHINE_I386 ||
        !lat_pe_image_data_offset_v2(pe, pe->relocation_rva,
                                     pe->relocation_size, &offset) ||
        offset > guest->len || pe->relocation_size > guest->len - offset) {
        return NULL;
    }
    LatPeHighlowCursorV2 cursor;
    if (!lat_pe_highlow_begin_v2(&cursor, pe, guest->data + offset,
                                 pe->relocation_size)) {
        return NULL;
    }
    g_autoptr(GArray) fixups = g_array_new(FALSE, FALSE, sizeof(uint32_t));
    uint32_t rva;
    int state;
    while ((state = lat_pe_highlow_next_v2(&cursor, &rva)) > 0) {
        g_array_append_val(fixups, rva);
    }
    return state == 0 ? g_steal_pointer(&fixups) : NULL;
}

static bool pe32_tb_rebase_safe(const GArray *fixups, const LatPeImageV2 *pe,
                                 const GByteArray *guest, uint64_t pc,
                                 const aot_tb *tb, uint32_t code_size,
                                 uint64_t segment_base, const aot_rel *relocations)
{
    uint32_t size = tb->size;
    size_t available;
    if (!fixups || !size || pc < pe->preferred_base) {
        return false;
    }
    uint64_t rva = pc - pe->preferred_base;
    if (!lat_pe_image_exec_offset_v2(pe, rva, NULL, &available) ||
        size > available) {
        return false;
    }
    guint first = 0, last = fixups->len;
    while (first < last) {
        guint mid = first + (last - first) / 2;
        if ((uint64_t)g_array_index(fixups, uint32_t, mid) + 4 <= rva) {
            first = mid + 1;
        } else {
            last = mid;
        }
    }
    for (guint i = first; i < fixups->len; i++) {
        uint64_t field = g_array_index(fixups, uint32_t, i);
        if (field >= rva + size) {
            break;
        }

        uint64_t file_offset;
        if (field < rva || field + 4 > rva + size || tb->rel_start_index < 0 ||
            code_size < 12 ||
            !lat_pe_image_exec_offset_v2(pe, field, &file_offset, &available) ||
            available < 4 || file_offset > guest->len || guest->len - file_offset < 4) {
            return false;
        }
        const uint8_t *raw = guest->data + file_offset;
        uint64_t preferred = (uint32_t)raw[0] | (uint32_t)raw[1] << 8 |
            (uint32_t)raw[2] << 16 | (uint32_t)raw[3] << 24;
        if (preferred < pe->preferred_base ||
            preferred - pe->preferred_base >= pe->image_size) {
            return false;
        }
        bool fixed = false;
        for (int j = tb->rel_start_index; j <= tb->rel_end_index; j++) {
            const aot_rel *rel = &relocations[j];
            if (rel->kind == LOAD_CALL_TARGET && rel->x86_rip_offset == field &&
                rel->rel_slots_num == 3 && rel->tc_offset <= code_size - 12 &&
                rel->extra_addend + segment_base == preferred) {
                fixed = true;
                break;
            }
        }
        if (!fixed) {
            return false;
        }
    }
    return true;
}

typedef struct NativeTargetIndex {
    const GArray *tbs;
    guint *entries;
    size_t mask;
} NativeTargetIndex;

static size_t native_target_bucket(uint64_t pc, size_t mask)
{
    pc ^= pc >> 33;
    pc *= UINT64_C(0xff51afd7ed558ccd);
    return (pc ^ (pc >> 33)) & mask;
}

static void native_target_index_init(NativeTargetIndex *index, const GArray *tbs)
{
    size_t size = 1;
    while (size < (size_t)tbs->len * 2) {
        size *= 2;
    }
    index->entries = g_try_new0(guint, size);
    if (!index->entries) {
        return;
    }
    index->tbs = tbs;
    index->mask = size - 1;
    const LatNativeTbV1 *rows = (const void *)tbs->data;
    for (guint i = 0; i < tbs->len; ++i) {
        if (i && rows[i - 1].guest_pc == rows[i].guest_pc) {
            continue;
        }
        size_t slot = native_target_bucket(rows[i].guest_pc, index->mask);
        while (index->entries[slot]) {
            slot = (slot + 1) & index->mask;
        }
        index->entries[slot] = i + 1;
    }
}

static bool native_index_target_exists(const NativeTargetIndex *index,
                                       uint64_t pc, uint32_t flags)
{
    const LatNativeTbV1 *rows = (const void *)index->tbs->data;
    guint count = index->tbs->len;
    size_t slot = native_target_bucket(pc, index->mask);
    while (index->entries[slot]) {
        guint i = index->entries[slot] - 1;
        if (rows[i].guest_pc == pc) {
            if (i + 1 == count || rows[i + 1].guest_pc != pc) {
                return true;
            }
            do {
                if (rows[i].flags == flags) {
                    return true;
                }
            } while (++i < count && rows[i].guest_pc == pc);
            return false;
        }
        slot = (slot + 1) & index->mask;
    }
    return false;
}

static bool guest_executable_address(const GByteArray *guest, uint64_t pc,
                                     uint64_t load_bias)
{
    if (pc < load_bias) {
        return false;
    }
    pc -= load_bias;
    if (guest->len >= 2 && !memcmp(guest->data, "MZ", 2)) {
        LatPeImageV2 image;
        return !lat_pe_image_parse_x86_v2(guest->data, guest->len, &image, NULL, 0) &&
               pc >= image.preferred_base &&
               lat_pe_image_exec_offset_v2(&image, pc - image.preferred_base,
                                           NULL, NULL);
    }
    const Elf64_Ehdr *elf = (const void *)guest->data;
    const Elf64_Phdr *program_headers =
        (const void *)(guest->data + elf->e_phoff);
    for (uint16_t i = 0; i < elf->e_phnum; i++) {
        const Elf64_Phdr *header = &program_headers[i];
        if (header->p_type == PT_LOAD && (header->p_flags & PF_X) &&
            pc >= header->p_vaddr && pc - header->p_vaddr < header->p_memsz) {
            return true;
        }
    }
    return false;
}

static bool guest_image_address(const GByteArray *guest, uint64_t pc,
                                uint64_t load_bias)
{
    if (pc < load_bias) {
        return false;
    }
    pc -= load_bias;
    if (guest->len >= 2 && !memcmp(guest->data, "MZ", 2)) {
        LatPeImageV2 image;
        return !lat_pe_image_parse_x86_v2(guest->data, guest->len, &image, NULL, 0) &&
               pc >= image.preferred_base &&
               pc - image.preferred_base < image.image_size;
    }
    const Elf64_Ehdr *elf = (const void *)guest->data;
    const Elf64_Phdr *program_headers =
        (const void *)(guest->data + elf->e_phoff);
    for (uint16_t i = 0; i < elf->e_phnum; i++) {
        const Elf64_Phdr *header = &program_headers[i];
        if (header->p_type == PT_LOAD &&
            pc >= header->p_vaddr && pc - header->p_vaddr < header->p_memsz) {
            return true;
        }
    }
    return false;
}

static int runtime_symbol(aot_rel_kind kind)
{
    switch (kind) {
    case B_EPILOGUE_RET_ID_1: return LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_1;
    case B_EPILOGUE_RET_ID_0: return LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_0;
    case JIRL_EPILOGUE_RET_ID_1:
        return LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1;
    case JIRL_EPILOGUE_RET_ID_0:
        return LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0;
    case B_EPILOGUE_RET_0: return LAT_NATIVE_SYMBOL_EPILOGUE_RET_0;
    case LOAD_HELPER_UPDATE_MXCSR_STATUS:
        return LAT_NATIVE_SYMBOL_UPDATE_MXCSR_STATUS;
    case LOAD_HELPER_FXSAVE: return LAT_NATIVE_SYMBOL_FXSAVE;
    case LOAD_HELPER_FXRSTOR: return LAT_NATIVE_SYMBOL_FXRSTOR;
    case LOAD_HELPER_CONVERT_FPREGS_X80_TO_64:
        return LAT_NATIVE_SYMBOL_FPREGS_X80_TO_64;
    case LOAD_HELPER_CONVERT_FPREGS_64_TO_X80:
        return LAT_NATIVE_SYMBOL_FPREGS_64_TO_X80;
    case LOAD_HELPER_UPDATE_FP_STATUS:
        return LAT_NATIVE_SYMBOL_UPDATE_FP_STATUS;
    case LOAD_HELPER_CPUID: return LAT_NATIVE_SYMBOL_CPUID;
    case LOAD_HELPER_RAISE_ILLOP: return LAT_NATIVE_SYMBOL_RAISE_ILLOP;
    case LOAD_HELPER_RAISE_GPF: return LAT_NATIVE_SYMBOL_RAISE_GPF;
    case LOAD_HELPER_RAISE_SYSCALL: return LAT_NATIVE_SYMBOL_RAISE_SYSCALL;
    case LOAD_HOST_PFTABLE: return LAT_NATIVE_SYMBOL_PFTABLE;
    case LOAD_HELPER_PCMPISTRI_XMM:
        return LAT_NATIVE_SYMBOL_PCMPISTRI_XMM;
    case LOAD_HELPER_PCMPISTRM_XMM:
        return LAT_NATIVE_SYMBOL_PCMPISTRM_XMM;
    case LOAD_HELPER_EFLAGTF: return LAT_NATIVE_SYMBOL_EFLAGTF;
    case LOAD_HOST_LOG2: return LAT_NATIVE_SYMBOL_LOG2;
    case LOAD_HOST_POW: return LAT_NATIVE_SYMBOL_POW;
    case LOAD_HOST_SIN: return LAT_NATIVE_SYMBOL_SIN;
    case LOAD_HOST_COS: return LAT_NATIVE_SYMBOL_COS;
    case LOAD_HOST_ATAN2: return LAT_NATIVE_SYMBOL_ATAN2;
    case LOAD_HOST_LOGB: return LAT_NATIVE_SYMBOL_LOGB;
    case LOAD_HOST_SINCOS: return LAT_NATIVE_SYMBOL_SINCOS;
    case LOAD_HELPER_FPATAN: return LAT_NATIVE_SYMBOL_FPATAN;
    case LOAD_HELPER_FPTAN: return LAT_NATIVE_SYMBOL_FPTAN;
    case LOAD_HELPER_FPREM: return LAT_NATIVE_SYMBOL_FPREM;
    case LOAD_HELPER_FPREM1: return LAT_NATIVE_SYMBOL_FPREM1;
    case LOAD_HELPER_FRNDINT: return LAT_NATIVE_SYMBOL_FRNDINT;
    case LOAD_HELPER_F2XM1: return LAT_NATIVE_SYMBOL_F2XM1;
    case LOAD_HELPER_FXTRACT: return LAT_NATIVE_SYMBOL_FXTRACT;
    case LOAD_HELPER_FYL2X: return LAT_NATIVE_SYMBOL_FYL2X;
    case LOAD_HELPER_FYL2XP1: return LAT_NATIVE_SYMBOL_FYL2XP1;
    case LOAD_HELPER_FSINCOS: return LAT_NATIVE_SYMBOL_FSINCOS;
    case LOAD_HELPER_FSIN: return LAT_NATIVE_SYMBOL_FSIN;
    case LOAD_HELPER_FCOS: return LAT_NATIVE_SYMBOL_FCOS;
    case LOAD_HELPER_FBLD_ST0: return LAT_NATIVE_SYMBOL_FBLD_ST0;
    case LOAD_HELPER_FBST_ST0: return LAT_NATIVE_SYMBOL_FBST_ST0;
    case LOAD_HELPER_AESIMC_XMM: return LAT_NATIVE_SYMBOL_AESIMC_XMM;
    case LOAD_HELPER_AESKEYGENASSIST_XMM:
        return LAT_NATIVE_SYMBOL_AESKEYGENASSIST_XMM;
    case LOAD_HELPER_AESDEC_XMM: return LAT_NATIVE_SYMBOL_AESDEC_XMM;
    case LOAD_HELPER_AESDECLAST_XMM:
        return LAT_NATIVE_SYMBOL_AESDECLAST_XMM;
    case LOAD_HELPER_SHA1NEXTE: return LAT_NATIVE_SYMBOL_SHA1NEXTE;
    case LOAD_HELPER_SHA1MSG1: return LAT_NATIVE_SYMBOL_SHA1MSG1;
    case LOAD_HELPER_SHA1MSG2: return LAT_NATIVE_SYMBOL_SHA1MSG2;
    case LOAD_HELPER_SHA256MSG1: return LAT_NATIVE_SYMBOL_SHA256MSG1;
    case LOAD_HELPER_SHA256MSG2: return LAT_NATIVE_SYMBOL_SHA256MSG2;
    case LOAD_HELPER_SHA1RNDS4_F0: return LAT_NATIVE_SYMBOL_SHA1RNDS4_F0;
    case LOAD_HELPER_SHA1RNDS4_F1: return LAT_NATIVE_SYMBOL_SHA1RNDS4_F1;
    case LOAD_HELPER_SHA1RNDS4_F2: return LAT_NATIVE_SYMBOL_SHA1RNDS4_F2;
    case LOAD_HELPER_SHA1RNDS4_F3: return LAT_NATIVE_SYMBOL_SHA1RNDS4_F3;
    case LOAD_HELPER_SHA256RNDS2_XMM0:
        return LAT_NATIVE_SYMBOL_SHA256RNDS2_XMM0;
    case LOAD_HELPER_RAISE_INT: return LAT_NATIVE_SYMBOL_RAISE_INT;
    case LOAD_HELPER_RAISE_TRAPOP: return LAT_NATIVE_SYMBOL_RAISE_TRAPOP;
    case LOAD_HELPER_RAISE_INTO: return LAT_NATIVE_SYMBOL_RAISE_INTO;
    case LOAD_HELPER_RAISE_BOUND: return LAT_NATIVE_SYMBOL_RAISE_BOUND;
    case LOAD_HELPER_XGETBV: return LAT_NATIVE_SYMBOL_XGETBV;
    case LOAD_HELPER_XSAVE: return LAT_NATIVE_SYMBOL_XSAVE;
    case LOAD_HELPER_XSAVEOPT: return LAT_NATIVE_SYMBOL_XSAVEOPT;
    case LOAD_HELPER_XRSTOR: return LAT_NATIVE_SYMBOL_XRSTOR;
    case LOAD_HELPER_XSETBV: return LAT_NATIVE_SYMBOL_XSETBV;
    case LOAD_HELPER_KZT_GET_ALTERNATE:
        return LAT_NATIVE_SYMBOL_KZT_GET_ALTERNATE;
    default: return LAT_NATIVE_SYMBOL_INVALID;
    }
}

static const aot_segment *find_tb_segment(const aot_header *header,
        const aot_segment *segments, const aot_tb *tb)
{
    uintptr_t address = (uintptr_t)tb;
    for (uint32_t i = 0; i < header->segments_num; i++) {
        uintptr_t first = (uintptr_t)header + segments[i].segment_tbs_offset;
        uintptr_t end = first +
            (uint64_t)segments[i].segment_tbs_num * sizeof(*tb);
        if (address >= first && address < end) {
            return &segments[i];
        }
    }
    return NULL;
}

static const aot_segment *find_tb_segment_forward(
        const aot_header *header, const aot_segment *segments,
        const aot_tb *tb, uint32_t *segment_index)
{
    uintptr_t address = (uintptr_t)tb;
    while (*segment_index < header->segments_num) {
        const aot_segment *segment = &segments[*segment_index];
        uintptr_t first = (uintptr_t)header + segment->segment_tbs_offset;
        uintptr_t end = first +
            (uint64_t)segment->segment_tbs_num * sizeof(*tb);
        if (address < end) {
            return address >= first ? segment : find_tb_segment(
                header, segments, tb);
        }
        (*segment_index)++;
    }
    return find_tb_segment(header, segments, tb);
}

static int read_guest(const char *path, GByteArray *guest,
        uint64_t *entry, uint64_t *base, uint8_t digest[32],
        bool digest_verified, LatNativePrivateGuestV1 *private_guest)
{
    gchar *data = NULL;
    gsize size = 0;
    GError *error = NULL;
    char original_pe[64];
    int pe_fd = latc_bundle_pe_source_fd();
    if (pe_fd >= 0) {
        snprintf(original_pe, sizeof(original_pe), "/proc/self/fd/%d", pe_fd);
        path = original_pe;
    }
    if (latc_bundle_sealed_guest_fd(NULL) >= 0) {
        int fd = pe_fd >= 0 ? pe_fd : latc_bundle_sealed_guest_fd(path);
        struct stat st;
        if (fd < 0 || !digest_verified || fstat(fd, &st) ||
            st.st_size <= 0 || (uint64_t)st.st_size > G_MAXUINT) {
            fprintf(stderr, "latc: invalid sealed native guest binding\n");
            return -1;
        }
        size = st.st_size;
        if (private_guest) {
            data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (data == MAP_FAILED) {
                fprintf(stderr, "latc: cannot map sealed native guest: %s\n", strerror(errno));
                return -1;
            }
            *private_guest = (LatNativePrivateGuestV1){ st.st_dev, st.st_ino };
        } else {
            data = g_malloc(size);
            for (size_t offset = 0; offset < size;) {
                ssize_t got = TEMP_FAILURE_RETRY(pread(fd, data + offset,
                                                      size - offset, offset));
                if (got <= 0) {
                    g_free(data);
                    fprintf(stderr, "latc: cannot read sealed native guest\n");
                    return -1;
                }
                offset += got;
            }
        }
    } else if (private_guest || !g_file_get_contents(path, &data, &size, &error)) {
        fprintf(stderr, "latc: cannot read native guest %s: %s\n", path,
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return -1;
    }
    if (size > G_MAXUINT) {
        g_free(data);
        fprintf(stderr, "latc: native guest is too large\n");
        return -1;
    }
    guest->data = (guint8 *)data;
    guest->len = size;
    if (size >= 2 && !memcmp(data, "MZ", 2)) {
        LatPeImageV2 image;
        if (pe_fd < 0 ||
            lat_pe_image_parse_x86_v2(data, size, &image, NULL, 0)) {
            fprintf(stderr, "latc: invalid original PE native source\n");
            return -1;
        }
        if (latc_bundle_sealed_guest_fd(NULL) < 0) {
            uint8_t actual[32];
            lat_file_digest_bytes(data, size, actual);
            if (digest_verified && memcmp(actual, digest, sizeof(actual))) {
                fprintf(stderr, "latc: original PE source identity changed\n");
                return -1;
            }
            memcpy(digest, actual, sizeof(actual));
        }
        *entry = image.preferred_base + image.entry_rva;
        *base = image.preferred_base;
        return 0;
    }
    if (size < sizeof(Elf64_Ehdr)) {
        fprintf(stderr, "latc: native guest is not ELF64\n");
        return -1;
    }
    const Elf64_Ehdr *elf = (const void *)data;
    if (memcmp(elf->e_ident, ELFMAG, SELFMAG) ||
        elf->e_ident[EI_CLASS] != ELFCLASS64 ||
        elf->e_machine != EM_X86_64) {
        fprintf(stderr, "latc: native guest is not an x86-64 ELF\n");
        return -1;
    }
    if (elf->e_phentsize != sizeof(Elf64_Phdr) ||
        elf->e_phoff > size ||
        (uint64_t)elf->e_phnum * sizeof(Elf64_Phdr) > size - elf->e_phoff) {
        fprintf(stderr, "latc: native guest has an invalid program header table\n");
        return -1;
    }
    const Elf64_Phdr *program_headers =
        (const void *)((const uint8_t *)data + elf->e_phoff);
    *base = UINT64_MAX;
    for (uint16_t i = 0; i < elf->e_phnum; i++) {
        if (program_headers[i].p_type == PT_LOAD &&
            program_headers[i].p_vaddr < *base) {
            *base = program_headers[i].p_vaddr;
        }
    }
    if (*base == UINT64_MAX) {
        fprintf(stderr, "latc: native guest has no loadable segments\n");
        return -1;
    }
    if (!digest_verified) {
        lat_file_digest_bytes(data, size, digest);
    }
    *entry = elf->e_entry;
    return 0;
}

static int find_guest_load_bias(const GByteArray *guest,
                                const aot_header *header,
                                const aot_segment *segments,
                                uint64_t *load_bias)
{
    if (guest->len >= 2 && !memcmp(guest->data, "MZ", 2)) {
        /* PE relocation is introduced while packing the fixed worker view. */
        *load_bias = 0;
        return 0;
    }
    const Elf64_Ehdr *elf = (const void *)guest->data;
    if (elf->e_type == ET_EXEC) {
        *load_bias = 0;
        return 0;
    }
    if (elf->e_type != ET_DYN) {
        return -1;
    }

    const Elf64_Phdr *phdrs =
        (const void *)(guest->data + elf->e_phoff);
    bool found = false;
    uint64_t bias = 0;
    for (uint32_t i = 0; i < header->segments_num; i++) {
        const aot_segment *segment = &segments[i];
        for (uint16_t j = 0; j < elf->e_phnum; j++) {
            const Elf64_Phdr *phdr = &phdrs[j];
            if (phdr->p_type != PT_LOAD ||
                (phdr->p_offset & TARGET_PAGE_MASK) !=
                    segment->details.file_offset) {
                continue;
            }
            uint64_t preferred = phdr->p_vaddr & TARGET_PAGE_MASK;
            if (segment->details.seg_begin < preferred) {
                return -1;
            }
            uint64_t candidate = segment->details.seg_begin - preferred;
            if (found && candidate != bias) {
                return -1;
            }
            bias = candidate;
            found = true;
            break;
        }
    }
    if (!found) {
        return -1;
    }
    *load_bias = bias;
    return 0;
}

static uint32_t native_indirect_exit(const aot_tb *tb, const uint8_t *code)
{
    if (!(tb->bool_flags & IS_INDIRECT_JMP) ||
        (tb->bool_flags & IS_TU_JMP) || tb->jmp_indirect % 4 ||
        tb->jmp_indirect >= tb->tb_cache_size) {
        return 0;
    }
    uint32_t remaining = tb->tb_cache_size - tb->jmp_indirect;
    if (remaining <= LATX_INDIRECT_EXIT_GUARD_SIZE) {
        return 0;
    }
    uint32_t site = tb->jmp_indirect + LATX_INDIRECT_EXIT_GUARD_SIZE;
    remaining -= LATX_INDIRECT_EXIT_GUARD_SIZE;
    unsigned int words = lat_native_indirect_exit_words(
        code + site, remaining);
    if (!words || remaining <= words * 4) {
        return 0;
    }
    return site + 1;
}

static uint32_t native_conditional_exit(const aot_tb *tb,
                                        const uint8_t *code)
{
#ifdef CONFIG_LATX_BNE_B
    if ((tb->bool_flags & IS_TU_JMP) ||
        tb->jmp_reset_offset[0] == UINT16_MAX ||
        tb->jmp_reset_offset[1] == UINT16_MAX ||
        tb->first_jmp_align == UINT16_MAX) {
        return 0;
    }
    uint32_t preceding = 4;
#ifdef CONFIG_LATX_INSTS_PATTERN
    if (tb->eflags_target_arg[0] != UINT16_MAX) {
        preceding += 4;
    }
#endif
    if (tb->first_jmp_align < preceding) {
        return 0;
    }
    uint32_t offset = tb->first_jmp_align - preceding;
    if (offset % 4 || tb->tb_cache_size < 4 ||
        offset > tb->tb_cache_size - 4) {
        return 0;
    }
    uint32_t instruction;
    memcpy(&instruction, code + offset, sizeof(instruction));
    int64_t target = (int64_t)offset + (int16_t)(instruction >> 10) * 4;
    if (instruction >> 26 >= 0x16 && instruction >> 26 <= 0x1b &&
        target >= 0 && target <= tb->tb_cache_size - 4) {
        return offset + 1;
    }
#endif
    return 0;
}

static bool direct_tb_target(const aot_tb *tb, const aot_segment *segment,
        aot_rel_kind kind, uint64_t *guest_pc)
{
    int32_t offset = -1;
    bool exit_id_0 = kind == JIRL_EPILOGUE_RET_ID_0 ||
                     kind == B_EPILOGUE_RET_ID_0;
    bool exit_id_1 = kind == JIRL_EPILOGUE_RET_ID_1 ||
                     kind == B_EPILOGUE_RET_ID_1;
    if (exit_id_0) {
        offset = tb->next_tb_pc_offset >= 0 ?
            tb->next_tb_pc_offset : tb->target_tb_pc_offset;
    } else if (exit_id_1) {
        offset = tb->target_tb_pc_offset >= 0 ?
            tb->target_tb_pc_offset : tb->next_tb_pc_offset;
    }
    if (offset >= 0) {
        *guest_pc = segment->details.seg_begin + (uint32_t)offset;
        return true;
    }
    int exit_id = exit_id_1 ? 1 : 0;
    uint64_t current_pc = segment->details.seg_begin + tb->offset_in_segment;
    int64_t delta = tb->lazypc[exit_id];
    uint64_t target_pc;
    if ((!exit_id_0 && !exit_id_1) ||
        (!delta && tb->tu_jmp[exit_id] == UINT16_MAX)) {
        return false;
    }
    if (delta >= 0) {
        if ((uint64_t)delta > UINT64_MAX - current_pc) {
            return false;
        }
        target_pc = current_pc + (uint64_t)delta;
    } else {
        uint64_t magnitude = (uint64_t)(-(delta + 1)) + 1;
        if (magnitude > current_pc) {
            return false;
        }
        target_pc = current_pc - magnitude;
    }
    *guest_pc = target_pc;
    return true;
}

typedef struct RelocationOffsetSet {
    uint8_t *bits;
    uint64_t maximum;
} RelocationOffsetSet;

static bool relocation_offset_contains(const RelocationOffsetSet *offsets,
                                       uint64_t code_offset)
{
    return code_offset <= offsets->maximum &&
        (offsets->bits[code_offset >> 3] & (1U << (code_offset & 7)));
}

static void relocation_offset_add(RelocationOffsetSet *offsets,
                                  uint64_t code_offset)
{
    if (code_offset <= offsets->maximum) {
        offsets->bits[code_offset >> 3] |= 1U << (code_offset & 7);
    }
}

static void append_native_relocation(GArray *output,
        RelocationOffsetSet *offsets,
        LatNativeRelocationV1 relocation)
{
    g_array_append_val(output, relocation);
    relocation_offset_add(offsets, relocation.code_offset);
}

static const void *native_constant_table(aot_rel_kind kind, size_t *size)
{
#define CONSTANT_TABLE(rel, table) \
    case rel: *size = sizeof(table); return table
    switch (kind) {
    CONSTANT_TABLE(LOAD_HOST_AES_TE_LATX, AES_Te_latx);
    CONSTANT_TABLE(LOAD_HOST_AES_SBOX_LATX, AES_sbox_latx);
    CONSTANT_TABLE(LOAD_HOST_AES_VPAES_LASX, AES_vpaes_lasx);
    CONSTANT_TABLE(LOAD_VPAES_ENC_TABLES, latx_vpaes_enc_tables);
    CONSTANT_TABLE(LOAD_VPAES_DEC_TABLES, latx_vpaes_dec_tables);
    CONSTANT_TABLE(LOAD_VPAES_KEYGEN_TABLES, latx_vpaes_keygen_tables);
    CONSTANT_TABLE(LOAD_VPAES_ENC_TABLES_XV, latx_vpaes_enc_tables_xv);
    CONSTANT_TABLE(LOAD_VPAES_DEC_TABLES_XV, latx_vpaes_dec_tables_xv);
    default: return NULL;
    }
#undef CONSTANT_TABLE
}

static int append_relocation(GArray *output, RelocationOffsetSet *offsets,
        GByteArray *constant_data, GHashTable *constant_offsets,
        uint64_t constant_base,
        const aot_rel *source,
        const aot_tb *tb, uint64_t tb_code_offset,
        const aot_segment *segment, const GByteArray *guest,
        uint64_t load_bias)
{
    LatNativeRelocationV1 relocation = {
        .code_offset = tb_code_offset + source->tc_offset,
        .slots = source->rel_slots_num,
        .physical_target_plus_one = 0,
    };
    uint64_t guest_pc;
    size_t constant_size = 0;
    const void *constant = native_constant_table(source->kind, &constant_size);
    if (constant) {
        gpointer key = GINT_TO_POINTER(source->kind);
        gpointer found = g_hash_table_lookup(constant_offsets, key);
        uint64_t offset;
        if (found) {
            offset = GPOINTER_TO_UINT(found) - 1;
        } else {
            offset = align_up(constant_data->len, 32);
            guint previous_size = constant_data->len;
            g_byte_array_set_size(constant_data, offset + constant_size);
            memset(constant_data->data + previous_size, 0,
                   offset - previous_size);
            memcpy(constant_data->data + offset, constant, constant_size);
            g_hash_table_insert(constant_offsets, key,
                                GUINT_TO_POINTER(offset + 1));
        }
        if ((uint64_t)source->extra_addend >= constant_size) {
            fprintf(stderr, "latc: invalid native constant table addend\n");
            return -1;
        }
        relocation.kind = LAT_NATIVE_RELOC_IMAGE_DATA;
        relocation.addend = constant_base + offset + source->extra_addend;
        relocation.reserved = constant_size - source->extra_addend;
        relocation.data_object_offset = constant_base + offset;
        relocation.data_object_size = constant_size;
        relocation.data_object_alignment = 32;
        relocation.data_object_flags = LAT_NATIVE_DATA_POINTER_FREE;
    } else if (source->kind == LOAD_CALL_TARGET) {
        uint64_t target = segment->details.seg_begin + source->extra_addend;
        if (guest->len >= 2 && !memcmp(guest->data, "MZ", 2)) {
            relocation.kind = guest_image_address(guest, target, load_bias) ?
                LAT_NATIVE_RELOC_GUEST_ADDRESS :
                LAT_NATIVE_RELOC_GUEST_ABSOLUTE;
        } else {
            relocation.kind = LAT_NATIVE_RELOC_GUEST_ADDRESS;
        }
        relocation.addend = target;
    } else if (direct_tb_target(tb, segment, source->kind, &guest_pc)) {
        relocation.kind = LAT_NATIVE_RELOC_TB_TARGET;
        relocation.addend = guest_pc;
        relocation.target = native_semantic_flags(tb);
        relocation.reserved = runtime_symbol(source->kind);
    } else {
        int symbol = runtime_symbol(source->kind);
        if (symbol == LAT_NATIVE_SYMBOL_INVALID) {
            fprintf(stderr, "latc: unsupported native relocation kind %d\n",
                    source->kind);
            return -1;
        }
        relocation.kind = LAT_NATIVE_RELOC_RUNTIME_SYMBOL;
        relocation.target = symbol;
        relocation.addend = source->extra_addend;
    }
    if ((relocation.kind == LAT_NATIVE_RELOC_GUEST_ADDRESS ||
         relocation.kind == LAT_NATIVE_RELOC_TB_TARGET) &&
        relocation.addend < load_bias) {
        fprintf(stderr,
                "latc: native relocation target 0x%llx precedes load bias "
                "0x%llx; keeping TB as JIT-only "
                "source=0x%llx cflags=0x%x kind=%d\n",
                (unsigned long long)relocation.addend,
                (unsigned long long)load_bias,
                (unsigned long long)(segment->details.seg_begin +
                                     tb->offset_in_segment),
                tb->cflags, source->kind);
    }
    if (relocation.kind == LAT_NATIVE_RELOC_GUEST_ADDRESS ||
        relocation.kind == LAT_NATIVE_RELOC_TB_TARGET) {
        relocation.addend -= load_bias;
    }
    append_native_relocation(output, offsets, relocation);
    return 0;
}

static void append_tu_relocations(GArray *output, RelocationOffsetSet *offsets,
        const aot_tb *tb, uint64_t tb_code_offset, uint64_t guest_pc)
{
#ifdef CONFIG_LATX_TU
    /* Non-TU records reuse this union for ordinary jump reset offsets. */
    if (!(tb->bool_flags & IS_TU_JMP)) {
        return;
    }
    for (int edge = 0; edge < 2; edge++) {
        if (tb->tu_jmp[edge] == UINT16_MAX) continue;
        uint64_t code_offset = tb_code_offset + tb->tu_jmp[edge];
        if (relocation_offset_contains(offsets, code_offset)) continue;
        LatNativeRelocationV1 relocation = {
            .code_offset = code_offset,
            .addend = guest_pc + tb->lazypc[edge],
            .kind = LAT_NATIVE_RELOC_TB_TARGET,
            .target = native_semantic_flags(tb),
            .slots = 1,
            .physical_target_plus_one = 0,
        };
        append_native_relocation(output, offsets, relocation);
    }
#else
    (void)output;
    (void)offsets;
    (void)tb;
    (void)tb_code_offset;
    (void)guest_pc;
#endif
}

static void append_jrra_relocation(GArray *output,
        RelocationOffsetSet *offsets,
        const aot_tb *tb, uint64_t tb_code_offset, const aot_segment *segment,
        const GByteArray *guest, uint64_t load_bias)
{
#ifdef CONFIG_LATX_JRRA
    if (!tb->return_target_ptr_offset) {
        return;
    }
    uint64_t target_pc = segment->details.seg_begin + tb->next_86_pc_offset;
    if (!guest_executable_address(guest, target_pc, load_bias) ||
        target_pc < load_bias) {
        return;
    }
    LatNativeRelocationV1 relocation = {
        .code_offset = tb_code_offset + tb->return_target_ptr_offset,
        .addend = target_pc - load_bias,
        .kind = LAT_NATIVE_RELOC_JRRA_TARGET,
        .target = native_semantic_flags(tb),
        .slots = 4,
        .physical_target_plus_one = 0,
    };
    append_native_relocation(output, offsets, relocation);
#else
    (void)output;
    (void)offsets;
    (void)tb;
    (void)tb_code_offset;
    (void)segment;
    (void)guest;
#endif
}

static int decode_sleb128_checked(const uint8_t **cursor, const uint8_t *end,
                                  int64_t *value)
{
    const uint8_t *p = *cursor;
    uint64_t result = 0;
    unsigned int shift = 0;

    for (unsigned int i = 0; i < 10 && p < end; i++) {
        uint8_t byte = *p++;
        uint64_t payload = byte & 0x7f;
        if (shift == 63 && payload != 0 && payload != 0x7f) {
            return -1;
        }
        if (shift < 64) {
            result |= payload << shift;
        }
        shift += 7;
        if (!(byte & 0x80)) {
            if (shift < 64 && (byte & 0x40)) {
                result |= UINT64_MAX << shift;
            }
            *cursor = p;
            *value = (int64_t)result;
            return 0;
        }
    }
    return -1;
}

static int add_signed_u64(uint64_t *value, int64_t delta)
{
    if ((delta >= 0 && (uint64_t)delta > UINT64_MAX - *value) ||
        (delta < 0 && (uint64_t)(-(delta + 1)) + 1 > *value)) {
        return -1;
    }
    *value += delta;
    return 0;
}

static int append_tb_pc_map(GArray *output, const uint8_t *code,
                            uint64_t code_size, const aot_tb *tb,
                            uint64_t code_offset, uint64_t guest_pc,
                            uint64_t decode_limit, uint64_t executable_limit,
                            uint64_t trace_pc)
{
    bool trace = guest_pc == trace_pc;
    if (!tb->icount || !tb->tb_cache_size) {
        if (trace) {
            fprintf(stderr,
                    "latc: pc-map trace pc=0x%llx empty icount=%u size=%u\n",
                    (unsigned long long)guest_pc, tb->icount,
                    tb->tb_cache_size);
        }
        return 0;
    }
    if (code_offset > code_size ||
        tb->tu_search_addr_offset > code_size - code_offset) {
        return -1;
    }
    uint64_t search_offset = code_offset + tb->tu_search_addr_offset;
    if (!(tb->bool_flags & IS_TU_TB) && !tb->tu_search_addr_offset) {
        LatNativePcMapV2 map = {
            .guest_pc = guest_pc,
            .host_offset_begin = code_offset,
            .host_offset_end = executable_limit,
            .state_record_offset = 0,
            .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
        };
        g_array_append_val(output, map);
        return 0;
    }
    if (search_offset >= decode_limit || decode_limit > code_size ||
        executable_limit < code_offset || executable_limit > decode_limit) {
        return -1;
    }
    const uint8_t *cursor = code + search_offset;
    const uint8_t *end = code + decode_limit;
    uint64_t current_guest_pc = guest_pc;
    int64_t current_state = 0;
    uint64_t encoded_host_end = 0;
    guint first_map = output->len;
    bool truncated_unlink_stub = false;
    if (trace) {
        fprintf(stderr,
                "latc: pc-map trace pc=0x%llx code=0x%llx size=%u search=0x%llx "
                "decode_end=0x%llx exec_end=0x%llx icount=%u\n",
                (unsigned long long)guest_pc, (unsigned long long)code_offset,
                tb->tb_cache_size,
                (unsigned long long)tb->tu_search_addr_offset,
                (unsigned long long)decode_limit,
                (unsigned long long)executable_limit, tb->icount);
    }

    for (uint16_t i = 0; i < tb->icount; i++) {
        int64_t guest_delta;
        int64_t state_delta;
        int64_t host_delta;
        if (decode_sleb128_checked(&cursor, end, &guest_delta) ||
            decode_sleb128_checked(&cursor, end, &state_delta) ||
            decode_sleb128_checked(&cursor, end, &host_delta) ||
            host_delta < 0 ||
            add_signed_u64(&current_guest_pc, guest_delta) ||
            (uint64_t)host_delta > UINT64_MAX - encoded_host_end) {
            return -1;
        }
        if (trace) {
            fprintf(stderr,
                    "latc: pc-map trace pc=0x%llx insn=%u guest_delta=%lld "
                    "state_delta=%lld host_delta=%lld\n",
                    (unsigned long long)guest_pc, i, (long long)guest_delta,
                    (long long)state_delta, (long long)host_delta);
        }
        if (state_delta > INT32_MAX || state_delta < INT32_MIN ||
            (state_delta > 0 && current_state > INT32_MAX - state_delta) ||
            (state_delta < 0 && current_state < INT32_MIN - state_delta)) {
            return -1;
        }
        current_state += state_delta;
        if (!host_delta) {
            continue;
        }
        uint64_t host_begin = encoded_host_end;
        encoded_host_end += host_delta;
        uint64_t host_end = encoded_host_end;
        if (host_begin >= tb->tb_cache_size) {
            break;
        }
        if (host_end > tb->tb_cache_size) {
            if (!(tb->bool_flags & IS_TU_TB) || truncated_unlink_stub ||
                host_begin >= tb->tb_cache_size) {
                return -1;
            }
            /* TU construction moves this terminal unlink stub out of the TB. */
            host_end = tb->tb_cache_size;
            truncated_unlink_stub = true;
        }
        if (code_offset + host_begin >= executable_limit) {
            break;
        }
        if (code_offset + host_end > executable_limit) {
            host_end = executable_limit - code_offset;
        }
        LatNativePcMapV2 map = {
            .guest_pc = current_guest_pc,
            .host_offset_begin = code_offset + host_begin,
            .host_offset_end = code_offset + host_end,
            .state_record_offset = (uint32_t)(int32_t)current_state,
            .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE |
                (current_state ? LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA : 0),
        };
        g_array_append_val(output, map);
    }
    if (output->len > first_map) {
        LatNativePcMapV2 *last = &g_array_index(
            output, LatNativePcMapV2, output->len - 1);
        last->host_offset_end = executable_limit;
    } else if (trace) {
        fprintf(stderr,
                "latc: pc-map trace pc=0x%llx produced no maps cursor=0x%llx\n",
                (unsigned long long)guest_pc,
                (unsigned long long)(cursor - code));
    }
    return 0;
}

typedef struct NativeTuRange {
    uint64_t begin;
    uint64_t end;
    uint64_t search_begin;
} NativeTuRange;

static gint compare_native_tu_range(gconstpointer left, gconstpointer right);

static uint32_t native_tb_offset_in_tu(const aot_tb *tb)
{
#ifdef CONFIG_LATX_TU
    return tb->offset_in_tu;
#else
    /* Without TU grouping, each TB owns its code and search data. */
    return 0;
#endif
}

static int collect_native_tu_ranges(const aot_tb *tbs, size_t tb_count,
                                    uint64_t code_size,
                                    uint64_t aot_code_offset,
                                    NativeTuRange *pool,
                                    GPtrArray **storage_out,
                                    GArray **tb_range_indexes_out)
{
    GPtrArray *storage = g_ptr_array_new_with_free_func(pool ? NULL : g_free);
    GArray *tb_range_indexes = g_array_sized_new(
        FALSE, FALSE, sizeof(uint32_t), tb_count);
    GHashTable *fallback_ranges = NULL;
    bool code_sorted = true;
    uint64_t previous_tu_begin = 0;

    for (size_t i = 0; i < tb_count; i++) {
        uint64_t tb_begin = tbs[i].tb_cache_offset >= aot_code_offset ?
            tbs[i].tb_cache_offset - aot_code_offset : 0;
        uint32_t offset_in_tu = native_tb_offset_in_tu(&tbs[i]);
        if (tbs[i].tb_cache_offset < aot_code_offset ||
            tb_begin < offset_in_tu) {
            code_sorted = false;
        } else {
            uint64_t tu_begin = tb_begin - offset_in_tu;
            if (i && tu_begin < previous_tu_begin) code_sorted = false;
            previous_tu_begin = tu_begin;
        }
        if (!tbs[i].is_first_tb) {
            continue;
        }
        if (tbs[i].tb_cache_offset < aot_code_offset ||
            offset_in_tu) {
            goto fail;
        }
        uint64_t end = tb_begin + tbs[i].tu_size;
        if (tb_begin > code_size || end < tb_begin || end > code_size) {
            goto fail;
        }
        NativeTuRange *range = pool ? &pool[storage->len] : g_new(NativeTuRange, 1);
        *range = (NativeTuRange) {
            .begin = tb_begin,
            .end = end,
            .search_begin = end,
        };
        g_ptr_array_add(storage, range);
    }
    for (guint i = 1; i < storage->len; i++) {
        if (compare_native_tu_range(&g_ptr_array_index(storage, i - 1),
                                    &g_ptr_array_index(storage, i)) > 0) {
            g_ptr_array_sort(storage, compare_native_tu_range);
            break;
        }
    }
    for (guint i = 1; i < storage->len; i++) {
        if (compare_native_tu_range(&g_ptr_array_index(storage, i - 1),
                                    &g_ptr_array_index(storage, i)) == 0) {
            goto fail;
        }
    }
    if (!code_sorted) fallback_ranges =
        g_hash_table_new(g_int64_hash, g_int64_equal);
    if (fallback_ranges) {
        for (guint i = 0; i < storage->len; i++) {
            NativeTuRange *range = g_ptr_array_index(storage, i);
            g_hash_table_insert(fallback_ranges, &range->begin,
                                GUINT_TO_POINTER(i + 1));
        }
    }
    guint range_cursor = 0;
    for (size_t i = 0; i < tb_count; i++) {
        if (tbs[i].tb_cache_offset < aot_code_offset) {
            goto fail;
        }
        uint64_t tb_begin = tbs[i].tb_cache_offset - aot_code_offset;
        if (tb_begin < native_tb_offset_in_tu(&tbs[i])) {
            goto fail;
        }
        uint64_t tu_begin = tb_begin - native_tb_offset_in_tu(&tbs[i]);
        guint range_index = G_MAXUINT;
        NativeTuRange *range = NULL;
        if (code_sorted) {
            while (range_cursor < storage->len) {
                NativeTuRange *candidate = g_ptr_array_index(
                    storage, range_cursor);
                if (tu_begin < candidate->end) break;
                range_cursor++;
            }
            if (range_cursor < storage->len) {
                range = g_ptr_array_index(storage, range_cursor);
                range_index = range_cursor;
            }
        } else {
            range_index = GPOINTER_TO_UINT(g_hash_table_lookup(
                fallback_ranges, &tu_begin));
            if (range_index) {
                range_index--;
                range = g_ptr_array_index(storage, range_index);
            }
        }
        uint64_t tb_end = tb_begin + tbs[i].tb_cache_size;
        bool has_search_data = (tbs[i].bool_flags & IS_TU_TB) ||
                               tbs[i].tu_search_addr_offset;
        uint64_t search_begin = has_search_data ?
            tb_begin + tbs[i].tu_search_addr_offset : tb_end;
        if (!range || range->begin != tu_begin ||
            tb_end < tb_begin || tb_end > range->end ||
            search_begin < tb_begin || search_begin > range->end) {
            goto fail;
        }
        range->search_begin = MIN(range->search_begin, search_begin);
        g_array_append_val(tb_range_indexes, range_index);
    }
    if (fallback_ranges) g_hash_table_destroy(fallback_ranges);
    *storage_out = storage;
    *tb_range_indexes_out = tb_range_indexes;
    return 0;

fail:
    if (fallback_ranges) g_hash_table_destroy(fallback_ranges);
    g_ptr_array_free(storage, TRUE);
    g_array_free(tb_range_indexes, TRUE);
    return -1;
}

static gint compare_native_tu_range(gconstpointer left, gconstpointer right)
{
    const NativeTuRange *a = *(const NativeTuRange *const *)left;
    const NativeTuRange *b = *(const NativeTuRange *const *)right;
    if (a->begin != b->begin) {
        return a->begin < b->begin ? -1 : 1;
    }
    return 0;
}

static int extract_native_tus(GArray *output, GPtrArray *storage)
{
    for (guint i = 0; i < storage->len; i++) {
        const NativeTuRange *range = g_ptr_array_index(storage, i);
        LatNativeTuV1 tu = {
            .code_offset = range->begin,
            .code_size = range->end - range->begin,
            .search_offset = range->search_begin,
        };
        g_array_append_val(output, tu);
    }
    return output->len ? 0 : -1;
}

static int native_tu_index_for_offset(const GArray *tus, uint64_t offset)
{
    guint left = 0;
    guint right = tus->len;
    while (left < right) {
        guint middle = left + (right - left) / 2;
        const LatNativeTuV1 *tu = &g_array_index(tus, LatNativeTuV1, middle);
        if (tu->code_offset <= offset) {
            left = middle + 1;
        } else {
            right = middle;
        }
    }
    if (left) {
        const LatNativeTuV1 *tu = &g_array_index(tus, LatNativeTuV1, left - 1);
        if (offset - tu->code_offset < tu->code_size) {
            return (int)(left - 1);
        }
    }
    return -1;
}

static int extract_native_pc_maps(GArray *output, const uint8_t *code,
                                  uint64_t code_size, const aot_header *header,
                                  const aot_segment *segments,
                                  const aot_tb *tbs, size_t tb_count,
                                  uint64_t aot_code_offset,
                                  uint64_t load_bias,
                                  const GPtrArray *tu_ranges,
                                  const GArray *tb_range_indexes)
{
    size_t skipped = 0;
    const char *trace_text = getenv("LATC_TRACE_PCMAP_RVA");
    char *trace_end = NULL;
    uint64_t trace_pc = trace_text && *trace_text ?
        strtoull(trace_text, &trace_end, 0) : UINT64_MAX;
    if (!trace_end || *trace_end) trace_pc = UINT64_MAX;
    uint32_t segment_index = 0;
    for (size_t j = 0; j < tb_count; j++) {
        const aot_segment *segment = find_tb_segment_forward(
            header, segments, &tbs[j], &segment_index);
        if (!segment || tbs[j].tb_cache_offset < aot_code_offset) {
            return -1;
        }
        uint64_t code_offset = tbs[j].tb_cache_offset - aot_code_offset;
        guint range_index = g_array_index(
            tb_range_indexes, uint32_t, j);
        if (range_index >= tu_ranges->len) return -1;
        const NativeTuRange *range = g_ptr_array_index(tu_ranges, range_index);
        uint64_t guest_pc = segment->details.seg_begin +
                            tbs[j].offset_in_segment;
        if (!range || guest_pc < load_bias) {
            return -1;
        }
        guest_pc -= load_bias;
        uint64_t executable_limit = code_offset + tbs[j].tb_cache_size;
        if (tbs[j].tu_search_addr_offset &&
            tbs[j].tu_search_addr_offset < tbs[j].tb_cache_size) {
            executable_limit = code_offset + tbs[j].tu_search_addr_offset;
        }
        guint first_map = output->len;
        if (append_tb_pc_map(output, code, code_size, &tbs[j], code_offset,
                             guest_pc, range->end, executable_limit, trace_pc)) {
            g_array_set_size(output, first_map);
            skipped++;
        }
    }
    if (skipped) {
        fprintf(stderr,
                "latc: skipped %zu native TBs without stable PC maps\n",
                skipped);
    }
    sort_native_pc_maps(output);
    for (guint i = 1; i < output->len; i++) {
        const LatNativePcMapV2 *previous = &g_array_index(
            output, LatNativePcMapV2, i - 1);
        const LatNativePcMapV2 *current = &g_array_index(
            output, LatNativePcMapV2, i);
        if (previous->host_offset_end > current->host_offset_begin) {
            return -1;
        }
    }
    return 0;
}

typedef struct NativePcMapTask {
    GArray *maps;
    const uint8_t *code;
    uint64_t code_size;
    const aot_header *header;
    const aot_segment *segments;
    const aot_tb *tbs;
    size_t tb_count;
    uint64_t code_offset;
    uint64_t load_bias;
    const GPtrArray *ranges;
    const GArray *indexes;
    int result;
} NativePcMapTask;

static gpointer run_native_pc_map_task(gpointer opaque)
{
    NativePcMapTask *task = opaque;
    task->result = extract_native_pc_maps(task->maps, task->code,
        task->code_size, task->header, task->segments, task->tbs,
        task->tb_count, task->code_offset, task->load_bias, task->ranges,
        task->indexes);
    return NULL;
}

static bool native_within_shard_enabled(bool private_guest, size_t tb_count)
{
    /* Bound the extra per-shard TU range pool and the target index. */
    if (!private_guest || tb_count < 65536 || tb_count > 262144 ||
        g_strcmp0(getenv("LATC_SINGLE_GEN_STATIC_REQUESTS"), "1")) {
        return false;
    }
    const char *threads = getenv("LATC_AOT_THREADS");
    char *end;
    long count = threads ? strtol(threads, &end, 10) : 0;
    /* The full-machine budget can already overlap export with another shard. */
    return threads && !*end && count > 0 && count < sysconf(_SC_NPROCESSORS_ONLN);
}

#ifdef CONFIG_LATX_TU
static void strip_process_local_search_data(uint8_t *code,
                                            const GPtrArray *storage)
{
    for (guint i = 0; i < storage->len; i++) {
        const NativeTuRange *range = g_ptr_array_index(storage, i);
        memset(code + range->search_begin, 0,
               range->end - range->search_begin);
    }
}
#endif

static void trace_final_numeric_words(const aot_header *header,
        const aot_segment *segments, const aot_tb *tbs, size_t tb_count,
        const GArray *const *owners, const GArray *tus,
        const GArray *relocations, const uint8_t *code, uint64_t code_size,
        uint64_t aot_code_offset)
{
    const char *trace = getenv("LATC_TRACE_PROVENANCE");
    if (!trace || strcmp(trace, "1") || !owners) {
        return;
    }
    for (size_t i = 0; i < tb_count; i++) {
        const GArray *records = owners[i];
        if (!records) {
            continue;
        }
        const aot_segment *segment = find_tb_segment(header, segments, &tbs[i]);
        if (!segment || tbs[i].tb_cache_offset < aot_code_offset) {
            continue;
        }
        uint64_t base = tbs[i].tb_cache_offset - aot_code_offset;
        int index = native_tu_index_for_offset(tus, base);
        if (index < 0) {
            continue;
        }
        const LatNativeTuV1 *tu = &g_array_index(tus, LatNativeTuV1, index);
        for (guint j = 0; j < records->len; j++) {
            const TrNumericWord *record = &g_array_index(records, TrNumericWord, j);
            uint64_t offset = base + record->offset;
            uint32_t word = 0;
            bool matches = offset >= base && !(offset & 3) &&
                offset >= tu->code_offset && offset < tu->search_offset &&
                tu->search_offset - offset >= 4 &&
                offset <= code_size && code_size - offset >= 4;
            if (matches) {
                memcpy(&word, code + offset, sizeof(word));
                matches = word == record->word;
            }
            for (guint k = 0; matches && k < relocations->len; k++) {
                const LatNativeRelocationV1 *rel = &g_array_index(
                    relocations, LatNativeRelocationV1, k);
                if (offset >= rel->code_offset &&
                    offset - rel->code_offset < (uint64_t)rel->slots * 4) {
                    matches = false;
                }
            }
            fprintf(stderr,
                    "latc: provenance-stage=native-final pc=0x%llx "
                    "offset=%u code_offset=%llu word=0x%08x "
                    "origin=%s certified=0\n",
                    (unsigned long long)(segment->details.seg_begin +
                                         tbs[i].offset_in_segment),
                    record->offset, (unsigned long long)offset, word,
                    matches ? "numeric-bits" : "unknown");
        }
    }
}

int latc_native_export(const char *path, const char *guest_path,
        const aot_header *header, const aot_segment *segments,
        const aot_tb *tbs, uintptr_t tb_table_end,
        const uint64_t *config_dependencies, size_t dependency_count,
        const GArray *const *numeric_words, size_t numeric_owner_count,
        const void *code, uint64_t code_size, uint64_t aot_code_offset)
{
    GByteArray guest_view = {0};
    const GByteArray *guest = &guest_view;
    LatNativePrivateGuestV1 private_identity;
    bool private_guest = g_strcmp0(getenv("LATC_STAGE1_PRIVATE_NATIVE"), "1") == 0;
    GArray *native_tbs = NULL;
    GArray *native_relocations = NULL;
    RelocationOffsetSet relocation_offsets = {0};
    GArray *native_pc_maps = NULL;
    GArray *native_tus = NULL;
    g_autoptr(GArray) tb_range_indexes = NULL;
    g_autofree NativeTuRange *range_pool = NULL;
    g_autoptr(GPtrArray) storage = NULL;
    NativePcMapTask map_task;
    GThread *map_thread = NULL;
    NativeTargetIndex targets = {0};
    uint8_t *native_code = NULL;
    GByteArray *constant_data = g_byte_array_new();
    GHashTable *constant_offsets = g_hash_table_new(g_direct_hash, g_direct_equal);
    uint64_t constant_base = align_up(code_size, 32);
    uint64_t guest_entry = 0;
    uint64_t guest_base = 0;
    uint64_t guest_load_bias = 0;
    uint8_t guest_digest[32];
    g_autoptr(GBytes) pe_config = NULL;
    g_autoptr(GArray) pe_fixups = NULL;
    LatPeImageV2 pe_image;
    int result = -1;

    if (!path || !*path || !guest_path || !header || !segments || !tbs ||
        !code || (uintptr_t)tbs > tb_table_end ||
        (tb_table_end - (uintptr_t)tbs) % sizeof(*tbs)) {
        fprintf(stderr, "latc: invalid native export arguments\n");
        goto out;
    }
    int digest_verified = latc_bundle_verified_guest_digest(guest_digest);
    if (digest_verified < 0 ||
        read_guest(guest_path, &guest_view, &guest_entry, &guest_base,
                   guest_digest, digest_verified == 1,
                   private_guest ? &private_identity : NULL)) {
        goto out;
    }
    if (find_guest_load_bias(guest, header, segments, &guest_load_bias)) {
        fprintf(stderr, "latc: cannot determine native guest load bias\n");
        goto out;
    }
    pe_fixups = pe32_highlow_rvas(guest, &pe_image);
    native_tbs = g_array_new(FALSE, FALSE, sizeof(LatNativeTbV1));
    native_relocations = g_array_new(FALSE, FALSE,
                                     sizeof(LatNativeRelocationV1));
    relocation_offsets.maximum = code_size;
    relocation_offsets.bits = g_malloc0((code_size >> 3) + 1);
    native_tus = g_array_new(FALSE, FALSE, sizeof(LatNativeTuV1));
    size_t tb_count = (tb_table_end - (uintptr_t)tbs) / sizeof(*tbs);
    bool within_shard = native_within_shard_enabled(private_guest, tb_count);
    uint64_t pc_map_capacity = 0;
    for (size_t i = 0; i < tb_count; i++) pc_map_capacity += tbs[i].icount;
    native_pc_maps = g_array_sized_new(FALSE, FALSE, sizeof(LatNativePcMapV2),
        pc_map_capacity > G_MAXUINT ? G_MAXUINT : (guint)pc_map_capacity);
    if (!config_dependencies || dependency_count != tb_count ||
        ((numeric_words || numeric_owner_count) &&
         (!numeric_words || numeric_owner_count != tb_count))) {
        fprintf(stderr, "latc: native configuration dependency count mismatch\n");
        goto out;
    }
    const char *trace_pc_text = getenv("LATC_TRACE_NATIVE_PC");
    uint64_t trace_pc = trace_pc_text && *trace_pc_text ?
                        strtoull(trace_pc_text, NULL, 0) : UINT64_MAX;
    native_code = g_malloc(code_size);
    memcpy(native_code, code, code_size);
    if (trace_pc != UINT64_MAX) {
        size_t matches = 0;
        for (size_t i = 0; i < tb_count; i++) {
            const aot_segment *segment = find_tb_segment(header, segments,
                                                          &tbs[i]);
            uint64_t pc = segment ?
                segment->details.seg_begin + tbs[i].offset_in_segment : 0;
            if (pc != trace_pc) continue;
            fprintf(stderr,
                    "latc: native input pc=0x%llx tb=%zu "
                    "cache_offset=0x%llx cache_size=%u flags=0x%x "
                    "bool_flags=0x%x tu_offset=%u\n",
                    (unsigned long long)pc, i,
                    (unsigned long long)tbs[i].tb_cache_offset,
                    tbs[i].tb_cache_size, tbs[i].cflags,
                    tbs[i].bool_flags, tbs[i].offset_in_tu);
            matches++;
        }
        fprintf(stderr, "latc: native input target=0x%llx matches=%zu\n",
                (unsigned long long)trace_pc, matches);
    }
    if (within_shard) {
        range_pool = g_try_new(NativeTuRange, tb_count);
    }
    if (collect_native_tu_ranges(tbs, tb_count, code_size, aot_code_offset,
                                range_pool, &storage, &tb_range_indexes)) {
        fprintf(stderr, "latc: cannot export stable native PC map\n");
        goto out;
    }
    map_task = (NativePcMapTask) {
        .maps = native_pc_maps, .code = within_shard ? code : native_code,
        .code_size = code_size,
        .header = header, .segments = segments, .tbs = tbs,
        .tb_count = tb_count, .code_offset = aot_code_offset,
        .load_bias = guest_load_bias, .ranges = storage,
        .indexes = tb_range_indexes,
    };
    /* A reserved export slot overlaps one exporter with the next pool. */
    if (within_shard && g_strcmp0(getenv("LATC_SHARD_SCHEDULE"), "overlap")) {
        map_thread = g_thread_try_new("latc-native-map", run_native_pc_map_task,
                                     &map_task, NULL);
    }
    if (!map_thread) {
        run_native_pc_map_task(&map_task);
        if (map_task.result) {
            fprintf(stderr, "latc: cannot export stable native PC map\n");
            goto out;
        }
    }
    if (extract_native_tus(native_tus, storage)) {
        fprintf(stderr, "latc: cannot export stable native PC map\n");
        goto out;
    }
#ifdef CONFIG_LATX_TU
    /* The decoder reads the original buffer, not this writable copy. */
    strip_process_local_search_data(native_code, storage);
#endif
    if (!map_thread) {
        g_clear_pointer(&storage, g_ptr_array_unref);
        g_clear_pointer(&range_pool, g_free);
    }
    const aot_rel *source_relocations =
        (const void *)((const uint8_t *)header + header->rel_table_offset);

    uint32_t segment_index = 0;
    for (size_t i = 0; i < tb_count; i++) {
        const aot_segment *segment = find_tb_segment_forward(
            header, segments, &tbs[i], &segment_index);
        uint64_t pc = segment ?
            segment->details.seg_begin + tbs[i].offset_in_segment : 0;
        if (!segment || pc < guest_load_bias ||
            tbs[i].tb_cache_offset < aot_code_offset) {
            fprintf(stderr, "latc: invalid native TB %zu\n", i);
            goto out;
        }
        uint64_t code_offset = tbs[i].tb_cache_offset - aot_code_offset;
        if (!tbs[i].tb_cache_size) {
            continue;
        }
        if (code_offset > code_size ||
            tbs[i].tb_cache_size > code_size - code_offset) {
            fprintf(stderr, "latc: native TB %zu code range is invalid\n", i);
            goto out;
        }
        guint tu_index = g_array_index(tb_range_indexes, uint32_t, i);
        if (tu_index >= native_tus->len) {
            fprintf(stderr, "latc: native TB %zu is outside a TU\n", i);
            goto out;
        }
        LatNativeTuV1 *native_tu = &g_array_index(native_tus, LatNativeTuV1, tu_index);
        native_tu->config_dependency_version = LAT_TRANSLATION_CONFIG_VERSION;
        native_tu->config_dependencies |= config_dependencies[i];
        uint64_t executable_end = code_offset + tbs[i].tb_cache_size;
        if (tbs[i].tu_search_addr_offset &&
            tbs[i].tu_search_addr_offset < tbs[i].tb_cache_size) {
            executable_end = code_offset + tbs[i].tu_search_addr_offset;
        }
        if (executable_end <= code_offset) {
            fprintf(stderr, "latc: native TB %zu has no executable range\n", i);
            goto out;
        }
        if (tbs[i].rel_start_index != -1 &&
            (tbs[i].rel_start_index < 0 ||
             tbs[i].rel_end_index < tbs[i].rel_start_index ||
             (uint32_t)tbs[i].rel_end_index >= header->rel_entry_num)) {
            fprintf(stderr, "latc: native TB %zu relocation range is invalid\n", i);
            goto out;
        }
        LatNativeTbV1 native_tb = {
            .guest_pc = pc - guest_load_bias,
            .code_offset = code_offset,
            .code_size = executable_end - code_offset,
            .flags = native_semantic_flags(&tbs[i]),
            .conditional_exit_offset = native_conditional_exit(
                &tbs[i], native_code + code_offset),
            .indirect_exit_offset = native_indirect_exit(
                &tbs[i], native_code + code_offset),
            .tu_index = (uint32_t)tu_index,
        };
#ifdef CONFIG_LATX_INSTS_PATTERN
        if (!tbs[i].eflag_use) {
            native_tb.optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD;
        }
        for (int edge = 0; edge < 2; edge++) {
            uint32_t offset = tbs[i].eflags_target_arg[edge];
            uint16_t stub = UINT16_MAX;
#ifdef CONFIG_LATX_XCOMISX_OPT
            stub = tbs[i].jmp_stub_reset_offset[edge];
#endif
            if (tbs[i].bool_flags & IS_TU_JMP) {
                continue;
            }
            unsigned actions = lat_eflags_link_actions(0,
                edge && (tbs[i].bool_flags & OPT_BCC), offset, stub);
            if (actions & LAT_EFLAGS_LINK_NOP) {
                uint32_t backup = tbs[i].eflags_target_arg[EFLAG_BACKUP];
                uint32_t instruction, original;
                if (offset % 4 || offset + 4 > native_tb.code_size ||
                    backup == UINT16_MAX || backup % 4 ||
                    backup + 4 > native_tb.code_size) {
                    fprintf(stderr, "latc: invalid eflags patch site\n");
                    goto out;
                }
                memcpy(&instruction, native_code + code_offset + offset, 4);
                memcpy(&original, native_code + code_offset + backup, 4);
                if (instruction != original) {
                    fprintf(stderr, "latc: eflags patch differs from backup\n");
                    goto out;
                }
                native_tb.eflags_instruction = original;
                native_tb.eflags_offset[edge] = offset + 1;
            }
#ifdef CONFIG_LATX_XCOMISX_OPT
            if (actions & LAT_EFLAGS_LINK_BYPASS) {
                uint64_t site = tbs[i].jmp_stub_target_arg[edge];
                uint32_t instruction;
                if (site % 4 || site + 4 > native_tb.code_size) {
                    fprintf(stderr, "latc: invalid eflags stub site\n");
                    goto out;
                }
                memcpy(&instruction, native_code + code_offset + site, 4);
                if (instruction == 0 &&
                    getenv("LATC_AOT_ALLOW_ZERO_EFLAGS_STUB")) {
                    /* An isolated bounded TU does not emit a link stub when it
                     * has no in-TU successor; leave the default eflags path. */
                    continue;
                }
                if (instruction != 0x03400000u) {
                    fprintf(stderr,
                            "latc: eflags stub is not unlinked pc=0x%llx "
                            "tb=%zu edge=%d site=%llu instruction=0x%x "
                            "actions=0x%x\n",
                            (unsigned long long)pc, i, edge,
                            (unsigned long long)site,
                            instruction, actions);
                    goto out;
                }
                native_tb.eflags_stub_offset[edge] = site + 1;
            }
#endif
        }
#endif
        if (pe32_tb_rebase_safe(pe_fixups, &pe_image, guest, native_tb.guest_pc,
                                &tbs[i], native_tb.code_size,
                                segment->details.seg_begin, source_relocations)) {
            native_tb.optimization_flags |= LAT_NATIVE_TB_PE32_REBASE_SAFE;
        }
        g_array_append_val(native_tbs, native_tb);

        if (tbs[i].rel_start_index == -1) {
            append_tu_relocations(native_relocations, &relocation_offsets,
                                  &tbs[i], code_offset,
                                  pc - guest_load_bias);
            append_jrra_relocation(native_relocations, &relocation_offsets,
                                   &tbs[i], code_offset,
                                   segment, guest, guest_load_bias);
            continue;
        }
        for (int rel = tbs[i].rel_start_index;
             rel <= tbs[i].rel_end_index; rel++) {
            if (append_relocation(native_relocations, &relocation_offsets,
                                  constant_data, constant_offsets, constant_base,
                                  &source_relocations[rel],
                                  &tbs[i], code_offset, segment,
                                  guest, guest_load_bias)) {
                goto out;
            }
        }
        append_tu_relocations(native_relocations, &relocation_offsets,
                              &tbs[i], code_offset,
                              pc - guest_load_bias);
        append_jrra_relocation(native_relocations, &relocation_offsets,
                               &tbs[i], code_offset,
                               segment, guest, guest_load_bias);
    }

    bool tb_sorted = within_shard;
    for (guint i = 1; tb_sorted && i < native_tbs->len; ++i) {
        const LatNativeTbV1 *rows = (const void *)native_tbs->data;
        tb_sorted = compare_native_tb(&rows[i - 1], &rows[i]) <= 0;
    }
    if (!tb_sorted) {
        sort_native_tbs(native_tbs);
    }
    for (guint i = 1; i < native_tbs->len; i++) {
        const LatNativeTbV1 *previous = &g_array_index(
            native_tbs, LatNativeTbV1, i - 1);
        const LatNativeTbV1 *current = &g_array_index(
            native_tbs, LatNativeTbV1, i);
        if (previous->guest_pc == current->guest_pc &&
            previous->flags == current->flags) {
            fprintf(stderr, "latc: duplicate native TB pc=0x%llx flags=0x%x\n",
                    (unsigned long long)current->guest_pc, current->flags);
            goto out;
        }
    }
    GArray *native_tb_code = g_array_sized_new(
        FALSE, FALSE, sizeof(const LatNativeTbV1 *), native_tbs->len);
    bool code_sorted = within_shard;
    for (guint i = 0; i < native_tbs->len; i++) {
        const LatNativeTbV1 *tb = &g_array_index(
            native_tbs, LatNativeTbV1, i);
        if (code_sorted && i) {
            const LatNativeTbV1 *prev = tb - 1;
            code_sorted = prev->code_offset <= tb->code_offset;
        }
        g_array_append_val(native_tb_code, tb);
    }
    if (!code_sorted) {
        g_array_sort(native_tb_code, compare_native_tb_code);
    }
    for (guint i = 0; i < native_relocations->len; i++) {
        LatNativeRelocationV1 *relocation = &g_array_index(
            native_relocations, LatNativeRelocationV1, i);
        if (relocation->kind != LAT_NATIVE_RELOC_TB_TARGET ||
            relocation->slots < 1 || relocation->slots > 2) {
            continue;
        }
        uint32_t words[2] = {0};
        memcpy(words, native_code + relocation->code_offset,
               relocation->slots * sizeof(uint32_t));
        uint64_t local_target = 0;
        if (!lat_native_decode_local_branch_target(
                words, relocation->slots, relocation->code_offset,
                code_size, &local_target)) {
            continue;
        }
        int target_index = native_tb_index_for_code(
            native_tbs, native_tb_code, local_target);
        if (target_index >= 0 &&
            g_array_index(native_tbs, LatNativeTbV1, target_index).code_offset ==
                local_target) {
            relocation->physical_target_plus_one =
                (uint32_t)target_index + 1;
        }
    }
    g_array_free(native_tb_code, TRUE);

    for (guint i = 0; i < native_relocations->len; i++) {
        LatNativeRelocationV1 *relocation = &g_array_index(
            native_relocations, LatNativeRelocationV1, i);
        if (relocation->kind != LAT_NATIVE_RELOC_TB_TARGET ||
            guest_executable_address(guest, relocation->addend, 0)) {
            continue;
        }
        if (relocation->reserved == LAT_NATIVE_SYMBOL_INVALID) {
            fprintf(stderr,
                    "latc: native TB target 0x%llx is outside executable segments\n",
                    (unsigned long long)relocation->addend);
            goto out;
        }
        relocation->kind = LAT_NATIVE_RELOC_RUNTIME_SYMBOL;
        relocation->target = relocation->reserved;
        relocation->reserved = 0;
        relocation->addend = 0;
    }

    if (within_shard) {
        native_target_index_init(&targets, native_tbs);
        if (g_strcmp0(getenv("LATC_COMPILE_TIMING"), "1") == 0) {
            fprintf(stderr, "latc: native within-shard tbs=%zu map_thread=%d "
                    "tb_sorted=%d code_sorted=%d pool=%d index=%d\n",
                    tb_count, !!map_thread, tb_sorted, code_sorted, !!range_pool,
                    !!targets.entries);
        }
    }
    if (map_thread) {
        g_thread_join(map_thread);
        map_thread = NULL;
        if (map_task.result) {
            fprintf(stderr, "latc: cannot export stable native PC map\n");
            goto out;
        }
        g_clear_pointer(&storage, g_ptr_array_unref);
        g_clear_pointer(&range_pool, g_free);
    }

    GArray *missing_targets = g_array_new(FALSE, FALSE, sizeof(uint64_t));
    GHashTable *missing_seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (guint i = 0; i < native_relocations->len; i++) {
        const LatNativeRelocationV1 *relocation = &g_array_index(
            native_relocations, LatNativeRelocationV1, i);
        if ((relocation->kind == LAT_NATIVE_RELOC_TB_TARGET ||
             relocation->kind == LAT_NATIVE_RELOC_JRRA_TARGET) &&
            !(targets.entries ? native_index_target_exists(&targets,
                    (uint64_t)relocation->addend, relocation->target) :
                native_tb_target_exists(native_tbs, (uint64_t)relocation->addend,
                                        relocation->target))) {
            gpointer key = (gpointer)(uintptr_t)relocation->addend;
            if (!g_hash_table_contains(missing_seen, key)) {
                uint64_t pc = relocation->addend;
                g_hash_table_add(missing_seen, key);
                g_array_append_val(missing_targets, pc);
            }
        }
    }
    g_hash_table_destroy(missing_seen);
    if (missing_targets->len) {
        g_array_sort(missing_targets, compare_uint64);
        const char *missing_path = getenv("LATC_NATIVE_MISSING_OUT");
        if (missing_path && *missing_path) {
            FILE *missing = fopen(missing_path, "w");
            if (!missing) {
                fprintf(stderr, "latc: cannot create missing-target list %s: %s\n",
                        missing_path, strerror(errno));
                g_array_free(missing_targets, TRUE);
                goto out;
            }
            for (guint i = 0; i < missing_targets->len; i++) {
                fprintf(missing, "0x%llx 1\n", (unsigned long long)
                        g_array_index(missing_targets, uint64_t, i));
            }
            if (fclose(missing)) {
                fprintf(stderr, "latc: cannot write missing-target list %s\n",
                        missing_path);
                g_array_free(missing_targets, TRUE);
                goto out;
            }
        }
        fprintf(stderr, "latc: native image has %u missing TB targets; first pc=0x%llx\n",
                missing_targets->len, (unsigned long long)
                g_array_index(missing_targets, uint64_t, 0));
        bool allow_missing = getenv("LATC_NATIVE_ALLOW_MISSING") != NULL;
        g_array_free(missing_targets, TRUE);
        if (!allow_missing) {
            goto out;
        }
        fprintf(stderr,
                "latc: preserving unresolved targets for module JIT fallback\n");
    } else {
        g_array_free(missing_targets, TRUE);
    }

    trace_final_numeric_words(header, segments, tbs, tb_count, numeric_words,
                              native_tus, native_relocations, native_code,
                              code_size, aot_code_offset);

    LatNativeImageHeaderV2 native_header = {0};
    memcpy(native_header.magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    native_header.version = LAT_NATIVE_IMAGE_VERSION;
    native_header.header_size = sizeof(native_header);
    bool pe = guest->len >= 2 && !memcmp(guest->data, "MZ", 2);
    const Elf64_Ehdr *guest_elf = (const void *)guest->data;
    bool pie = pe || guest_elf->e_type == ET_DYN;
    native_header.flags = (pie ? LAT_NATIVE_IMAGE_PIE : 0) |
                          LAT_NATIVE_IMAGE_NEEDS_FALLBACK |
                          LAT_NATIVE_IMAGE_LBT | LAT_NATIVE_IMAGE_LSX |
                          LAT_NATIVE_IMAGE_NO_PRECISE_SIGNAL_MAP;
    if (latx_translation_config_native_replay_digest(
            native_header.translation_config_sha256)) {
        if (pe) {
            fprintf(stderr, "latc: PE export does not authorize configuration replay\n");
            goto out;
        }
        native_header.flags |= LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED;
        GBytes *config = latx_translation_config_native_replay_bytes();
        gsize size = g_bytes_get_size(config);
        if (size > LAT_NATIVE_CONFIG_CAPACITY) {
            fprintf(stderr, "latc: native configuration is too large\n");
            goto out;
        }
        native_header.translation_config_projection = 1;
        native_header.translation_config_size = size;
    } else if (pe) {
        LatTranslationConfig config;
        char error[256];
        latx_translation_config_capture(thread_cpu->env_ptr,
                                        thread_cpu->tcg_cflags, &config);
        /* Legacy AOT is enabled only to record native relocations. */
        config.values[LAT_CONFIG_LEGACY_AOT] = 0;
        if (!config.values[LAT_CONFIG_PARALLEL] ||
            lat_translation_config_encode(&config, &pe_config, error, sizeof(error)) ||
            lat_translation_config_digest(&config,
                native_header.translation_config_sha256, error, sizeof(error)) ||
            g_bytes_get_size(pe_config) > LAT_NATIVE_CONFIG_CAPACITY) {
            fprintf(stderr, "latc: cannot record PE worker effective configuration\n");
            goto out;
        }
        native_header.flags |= LAT_NATIVE_IMAGE_PE_CONFIG;
        native_header.translation_config_projection =
            LAT_NATIVE_CONFIG_PROJECTION_PE_FIXED_BASE;
        native_header.translation_config_size = g_bytes_get_size(pe_config);
    }
    if (latx_single_generation_export_digest(
            native_header.translation_config_sha256)) {
        native_header.flags |= LAT_NATIVE_IMAGE_CONFIG_SINGLE_GENERATION;
    }
    if (private_guest) {
        if (!(native_header.flags & LAT_NATIVE_IMAGE_CONFIG_SINGLE_GENERATION)) {
            fprintf(stderr, "latc: private native guest requires single-generation configuration\n");
            goto out;
        }
        native_header.flags |= LAT_NATIVE_IMAGE_PRIVATE_GUEST;
    }
    native_header.guest_entry = guest_entry;
    native_header.preferred_guest_base = guest_base;
    native_header.guest_image_offset = sizeof(native_header);
    native_header.guest_image_size = guest->len;
    size_t stored_guest_size = private_guest ? sizeof(private_identity) : guest->len;
    native_header.code_offset = align_up(native_header.guest_image_offset +
                                         stored_guest_size, 8);
    native_header.code_size = constant_data->len ?
        constant_base + constant_data->len : code_size;
    native_header.tb_table_offset = align_up(native_header.code_offset +
                                             native_header.code_size, 8);
    native_header.tb_count = native_tbs->len;
    native_header.relocation_offset = native_header.tb_table_offset +
        native_tbs->len * sizeof(LatNativeTbV1);
    native_header.relocation_count = native_relocations->len;
    native_header.pc_map_offset = native_header.relocation_offset +
        native_relocations->len * sizeof(LatNativeRelocationV1);
    native_header.pc_map_count = native_pc_maps->len;
    native_header.tu_table_offset = native_header.pc_map_offset +
        native_header.pc_map_count * sizeof(LatNativePcMapV2);
    native_header.tu_count = native_tus->len;
    memcpy(native_header.guest_sha256, guest_digest, sizeof(guest_digest));
    snprintf(native_header.lat_build_id, sizeof(native_header.lat_build_id),
             "%s", LATC_BUILD_ID);

    uint64_t image_size = native_header.tu_table_offset +
        native_header.tu_count * sizeof(LatNativeTuV1) +
        native_header.translation_config_size;
    int native_fd = private_guest ? latc_bundle_native_output_fd(image_size) : -1;
    FILE *output;
open_output:
    output = native_fd >= 0 ? fdopen(native_fd, "wb") : fopen(path, "wb");
    if (!output) {
        if (native_fd >= 0) {
            close(native_fd);
            native_fd = -1;
            goto open_output;
        }
        fprintf(stderr, "latc: cannot create native image %s: %s\n",
                path, strerror(errno));
        goto out;
    }
    if (fwrite(&native_header, sizeof(native_header), 1, output) != 1 ||
        fwrite(private_guest ? (const void *)&private_identity : guest->data,
               stored_guest_size, 1, output) != 1) {
        goto write_error;
    }
    uint64_t position = sizeof(native_header) + stored_guest_size;
    static const uint8_t zero[8] = {0};
    if (native_header.code_offset > position &&
        fwrite(zero, native_header.code_offset - position, 1, output) != 1) {
        goto write_error;
    }
    if (fwrite(native_code, code_size, 1, output) != 1) {
        goto write_error;
    }
    if (constant_data->len) {
        uint8_t zero = 0;
        for (uint64_t i = code_size; i < constant_base; i++) {
            if (fwrite(&zero, 1, 1, output) != 1) goto write_error;
        }
        if (fwrite(constant_data->data, constant_data->len, 1, output) != 1) {
            goto write_error;
        }
    }
    position = native_header.code_offset + native_header.code_size;
    if (native_header.tb_table_offset > position &&
        fwrite(zero, native_header.tb_table_offset - position, 1, output) != 1) {
        goto write_error;
    }
    if ((native_tbs->len && fwrite(native_tbs->data,
            sizeof(LatNativeTbV1), native_tbs->len, output) != native_tbs->len) ||
        (native_relocations->len && fwrite(native_relocations->data,
            sizeof(LatNativeRelocationV1), native_relocations->len, output) !=
            native_relocations->len) ||
        (native_pc_maps->len && fwrite(native_pc_maps->data,
            sizeof(LatNativePcMapV2), native_pc_maps->len, output) !=
            native_pc_maps->len) ||
        (native_tus->len && fwrite(native_tus->data,
            sizeof(LatNativeTuV1), native_tus->len, output) !=
            native_tus->len)) {
        goto write_error;
    }
    if (native_header.translation_config_size) {
        GBytes *config = pe ? pe_config :
                            latx_translation_config_native_replay_bytes();
        gsize size;
        const void *data = g_bytes_get_data(config, &size);
        if (fwrite(data, size, 1, output) != 1) goto write_error;
    }
    if (native_fd >= 0) {
        if (fflush(output) || fcntl(native_fd, F_ADD_SEALS,
                F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) {
            goto write_error;
        }
        fclose(output);
    } else if (fclose(output)) {
        goto write_error_unclosed;
    }
    result = 0;
    goto out;

write_error:
    if (native_fd >= 0) {
        /* Reuse the same translated bytes even if memory allocation failed. */
        fclose(output);
        native_fd = -1;
        goto open_output;
    }
    fclose(output);
write_error_unclosed:
    unlink(path);
    fprintf(stderr, "latc: cannot write native image %s\n", path);
out:
    if (map_thread) {
        g_thread_join(map_thread);
    }
    g_free(targets.entries);
    g_byte_array_unref(constant_data);
    g_hash_table_destroy(constant_offsets);
    g_free(relocation_offsets.bits);
    if (native_tbs) g_array_free(native_tbs, TRUE);
    if (native_relocations) g_array_free(native_relocations, TRUE);
    if (native_pc_maps) g_array_free(native_pc_maps, TRUE);
    if (native_tus) g_array_free(native_tus, TRUE);
    g_free(native_code);
    if (guest->data && private_guest) {
        munmap(guest->data, guest->len);
    } else {
        g_free(guest->data);
    }
    return result;
}
