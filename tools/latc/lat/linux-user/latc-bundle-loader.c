#include "qemu/osdep.h"

#include "latc-bundle-loader.h"
#include "latc-bundle-format.h"
#include "lat-aot-v2.h"
#include "lat-file-digest.h"
#include "lat-tb-key-set.h"
#include "native-image.h"

#include "accel/tcg/internal.h"
#include "exec/exec-all.h"
#include "aot.h"
#include "latx-config.h"
#include "jrra.h"
#include "tcg/tcg.h"
#include "latc-aot-v2-runner.h"
#include "auto-config.h"
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
#include "pe-image.h"
#endif

#include <elf.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int bundle_self_fd = -1;
static int bundle_pe_source_fd = -1;
static LatcDiskFooter bundle_footer;
static int sealed_guest_fd = -1;
static int sealed_pe_view_fd = -1;
static struct stat sealed_pe_view_stat;
static int sealed_export_ready_fd = -1;
static int sealed_export_gate_fd = -1;
static int sealed_translation_slots = -1;
static int sealed_translation_unstarted;
static int sealed_translation_announced;
static int sealed_native_output = -1;
static uint64_t sealed_native_limit;
static struct stat sealed_guest_stat;
static char sealed_guest_label[PATH_MAX];
static bool pretranslation_complete;
static uint64_t stat_cfg_tbs, stat_selected, stat_pretranslated, stat_failed;
static uint64_t stat_continuation_tbs, stat_edge_target_tbs;
static uint64_t stat_same_extent, stat_shorter_extent, stat_longer_extent;
static uint64_t stat_runtime_tb_gen_calls, stat_runtime_first_pc;
static uint64_t stat_runtime_tb_gen_attempts;
static uint64_t stat_runtime_program_tb_gen_calls;
static uint64_t stat_runtime_system_tb_gen_calls;
static uint64_t stat_runtime_program_tb_gen_attempts;
static uint64_t stat_runtime_system_tb_gen_attempts;
static uint64_t stat_runtime_file_tb_gen_calls;
static uint64_t stat_runtime_nonfile_tb_gen_calls;
static uint64_t stat_runtime_file_tb_gen_attempts;
static uint64_t stat_runtime_nonfile_tb_gen_attempts;
static uint32_t stat_runtime_first_cflags;
static bool strict_aot;
static bool strict_program_aot;
static bool strict_file_aot;
static bool generated_tb_diagnostics;
static char *stats_output_pattern;

static bool stat_pretranslation_disabled;
static bool stat_aot_cache_hit;
static uint64_t stat_bundle_verify_ns, stat_guest_extract_ns;
static uint64_t stat_aot_prepare_ns;
static LatcDiskExecRange *bundle_exec_ranges;
static uint64_t bundle_exec_range_count;
static LatTbKeySet bundle_ranges_keys;
static uint64_t bundle_ranges_guest_base;

static void prepare_ranges_only_bundle(void);

static char *expand_pid_path(const char *pattern)
{
    GString *path = g_string_new(NULL);
    char pid[32];
    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    for (const char *p = pattern; *p; p++) {
        if (p[0] == '%' && p[1] == 'p') {
            g_string_append(path, pid);
            p++;
        } else {
            g_string_append_c(path, *p);
        }
    }
    return g_string_free(path, false);
}

static void write_stats(void)
{
    const char *stats_pattern = stats_output_pattern;
    if (!stats_pattern || !*stats_pattern) return;
    char *stats_path = expand_pid_path(stats_pattern);
    FILE *stats = fopen(stats_path, "w");
    if (!stats) {
        g_free(stats_path);
        return;
    }
    fprintf(stats, "{\"pid\":%ld,\"cfg_tbs\":%llu,\"selected_tbs\":%llu,"
            "\"pretranslated\":%llu,\"continuation_tbs\":%llu,"
            "\"edge_target_tbs\":%llu,"
            "\"failed\":%llu,"
            "\"same_extent\":%llu,\"shorter_than_cfg\":%llu,"
            "\"longer_than_cfg\":%llu,\"runtime_tb_gen_calls\":%llu,"
            "\"runtime_tb_gen_attempts\":%llu,"
            "\"runtime_program_tb_gen_calls\":%llu,"
            "\"runtime_system_tb_gen_calls\":%llu,"
            "\"runtime_program_tb_gen_attempts\":%llu,"
            "\"runtime_system_tb_gen_attempts\":%llu,"
            "\"runtime_file_tb_gen_calls\":%llu,"
            "\"runtime_nonfile_tb_gen_calls\":%llu,"
            "\"runtime_file_tb_gen_attempts\":%llu,"
            "\"runtime_nonfile_tb_gen_attempts\":%llu,"
            "\"runtime_first_pc\":%llu,\"runtime_first_cflags\":%u,"
            "\"pretranslation_disabled\":%s,\"aot_cache_hit\":%s,"
            "\"bundle_verify_ns\":%llu,\"guest_extract_ns\":%llu,"
            "\"aot_prepare_ns\":%llu}\n",
            (long)getpid(), (unsigned long long)stat_cfg_tbs,
            (unsigned long long)stat_selected,
            (unsigned long long)stat_pretranslated,
            (unsigned long long)stat_continuation_tbs,
            (unsigned long long)stat_edge_target_tbs,
            (unsigned long long)stat_failed,
            (unsigned long long)stat_same_extent,
            (unsigned long long)stat_shorter_extent,
            (unsigned long long)stat_longer_extent,
            (unsigned long long)stat_runtime_tb_gen_calls,
            (unsigned long long)stat_runtime_tb_gen_attempts,
            (unsigned long long)stat_runtime_program_tb_gen_calls,
            (unsigned long long)stat_runtime_system_tb_gen_calls,
            (unsigned long long)stat_runtime_program_tb_gen_attempts,
            (unsigned long long)stat_runtime_system_tb_gen_attempts,
            (unsigned long long)stat_runtime_file_tb_gen_calls,
            (unsigned long long)stat_runtime_nonfile_tb_gen_calls,
            (unsigned long long)stat_runtime_file_tb_gen_attempts,
            (unsigned long long)stat_runtime_nonfile_tb_gen_attempts,
            (unsigned long long)stat_runtime_first_pc,
            stat_runtime_first_cflags,
            stat_pretranslation_disabled ? "true" : "false",
            stat_aot_cache_hit ? "true" : "false",
            (unsigned long long)stat_bundle_verify_ns,
            (unsigned long long)stat_guest_extract_ns,
            (unsigned long long)stat_aot_prepare_ns);
    fclose(stats);
    g_free(stats_path);
}

void latc_bundle_flush_stats(void)
{
    write_stats();
}

static bool program_address(uint64_t guest_pc)
{
    for (uint64_t i = 0; i < bundle_exec_range_count; i++) {
        LatcDiskExecRange *range = &bundle_exec_ranges[i];
        if (guest_pc >= range->start && guest_pc - range->start < range->size)
            return true;
    }
    return false;
}

static bool runtime_stats_enabled(void)
{
    const char *path = stats_output_pattern;
    return (bundle_self_fd >= 0 && pretranslation_complete) ||
           (bundle_self_fd < 0 && path && *path);
}

static uint32_t tbset_cflags(uint32_t base, uint32_t semantic_flags)
{
    uint32_t result = base & ~CF_PARALLEL;
    if (semantic_flags & LAT_AOT_TB_PARALLEL) result |= CF_PARALLEL;
    return result;
}

typedef struct LatcPendingTb {
    target_ulong pc;
    uint32_t cflags;
} LatcPendingTb;

static guint pending_tb_hash(gconstpointer pointer)
{
    const LatcPendingTb *tb = pointer;
    uint64_t pc = tb->pc;
    return (guint)(pc ^ (pc >> 32) ^
                   ((tb->cflags & CF_PARALLEL) ? 0x9e3779b9U : 0));
}

static gboolean pending_tb_equal(gconstpointer left, gconstpointer right)
{
    const LatcPendingTb *a = left;
    const LatcPendingTb *b = right;
    return a->pc == b->pc &&
           (a->cflags & CF_PARALLEL) == (b->cflags & CF_PARALLEL);
}

static void mark_pretranslate_scheduled(GHashTable *scheduled,
                                        target_ulong pc, uint32_t cflags)
{
    LatcPendingTb candidate = { .pc = pc, .cflags = cflags };
    if (g_hash_table_contains(scheduled, &candidate)) {
        return;
    }
    LatcPendingTb *key = g_new(LatcPendingTb, 1);
    *key = candidate;
    g_hash_table_add(scheduled, key);
}

static void queue_pretranslate_target(GArray *pending, GHashTable *scheduled,
                                      target_ulong pc, uint32_t cflags)
{
    LatcPendingTb item = { .pc = pc, .cflags = cflags };
    if (!pc || !program_address(pc) ||
        g_hash_table_contains(scheduled, &item)) {
        return;
    }
    mark_pretranslate_scheduled(scheduled, pc, cflags);
    g_array_append_val(pending, item);
}

static void queue_pretranslate_successors(GArray *pending,
                                          GHashTable *scheduled,
                                          TranslationBlock *tb)
{
    if (tb->s_data) {
        switch (tb->s_data->last_ir1_type) {
        case IR1_TYPE_BRANCH:
            queue_pretranslate_target(pending, scheduled,
                                      tb->s_data->next_pc, tb->cflags);
            /* fall through */
        case IR1_TYPE_CALL:
            if (tb->s_data->last_ir1_type == IR1_TYPE_CALL) {
                queue_pretranslate_target(pending, scheduled,
                                          tb->s_data->next_pc, tb->cflags);
            }
            /* fall through */
        case IR1_TYPE_JUMP:
            queue_pretranslate_target(pending, scheduled,
                                      tb->s_data->target_pc, tb->cflags);
            break;
        case IR1_TYPE_CALLIN:
        case IR1_TYPE_JUMPIN:
        case IR1_TYPE_SYSCALL:
            queue_pretranslate_target(pending, scheduled,
                                      tb->s_data->next_pc, tb->cflags);
            break;
        default:
            break;
        }
    }
}

void latc_bundle_note_tb_attempt(uint64_t guest_pc, uint32_t cflags)
{
    bool program_pc = program_address(guest_pc);
    if (!runtime_stats_enabled()) return;
    if (!stat_runtime_tb_gen_attempts) {
        stat_runtime_first_pc = guest_pc;
        stat_runtime_first_cflags = cflags;
    }
    stat_runtime_tb_gen_attempts++;
    if (program_pc) stat_runtime_program_tb_gen_attempts++;
    else stat_runtime_system_tb_gen_attempts++;
    if (latc_aot_v2_is_file_pc(guest_pc)) stat_runtime_file_tb_gen_attempts++;
    else stat_runtime_nonfile_tb_gen_attempts++;
    const char *profile_path = getenv("LATC_PROFILE_OUT");
    if (profile_path && *profile_path) {
        FILE *profile = fopen(profile_path, "a");
        if (profile) {
            fprintf(profile, "0x%llx 1\n", (unsigned long long)guest_pc);
            fclose(profile);
        }
    }
    /* Keep the evidence valid even when the guest terminates via _exit. */
    write_stats();
}

void latc_bundle_note_tb_generated(uint64_t guest_pc, uint32_t cflags,
                                  uint32_t guest_size)
{
    latc_aot_v2_trace_jit_generated(guest_pc, cflags, guest_size);
    /* Read-only warm runs cannot submit keys from the generated TB. */
    if (lat_aot_read_only() && !generated_tb_diagnostics &&
        !strict_aot && !strict_program_aot && !strict_file_aot &&
        !runtime_stats_enabled()) {
        return;
    }
    bool program_pc = program_address(guest_pc);
    bool file_pc = latc_aot_v2_is_file_pc(guest_pc);
    if (file_pc && getenv("LATC_TRACE_GENERATED_KEY")) {
        fprintf(stderr,
                "latx: generated file TB pc=0x%llx pid=%d cflags=0x%x\n",
                (unsigned long long)guest_pc, getpid(), cflags);
    }
    const char *trace_pc = getenv("LATC_TRACE_TB_PC");
    uint64_t trace_target = trace_pc && *trace_pc ?
        strtoull(trace_pc, NULL, 0) : 0;
    const char *trace_mask_text = getenv("LATC_TRACE_TB_MASK");
    uint64_t trace_mask = trace_mask_text && *trace_mask_text ?
        strtoull(trace_mask_text, NULL, 0) : UINT64_MAX;
    if (trace_pc && *trace_pc &&
        (guest_pc & trace_mask) == (trace_target & trace_mask)) {
        void *frames[16];
        int count = backtrace(frames, 16);
        fprintf(stderr,
                "latc: tb-gen trace pc=0x%llx cflags=0x%x pid=%d frames=%d\n",
                (unsigned long long)guest_pc, cflags, getpid(), count);
        CPUX86State *env = thread_cpu ? thread_cpu->env_ptr : NULL;
        if (env) {
            uint64_t stack0 = 0;
            struct iovec local = { &stack0, sizeof(stack0) };
            struct iovec remote = {
                (void *)(uintptr_t)g2h_untagged(env->regs[R_ESP]),
                sizeof(stack0),
            };
            bool stack0_ok = process_vm_readv(
                getpid(), &local, 1, &remote, 1, 0) == sizeof(stack0);
            fprintf(stderr,
                    "latx: AOT v2 PE registers stage=jit pid=%d pc=0x%llx "
                    "eip=0x%llx stack0=0x%llx stack0_ok=%d "
                    "rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx "
                    "rsi=0x%llx rdi=0x%llx rbp=0x%llx rsp=0x%llx "
                    "r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx "
                    "r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx "
                    "eflags=0x%llx\n",
                    getpid(), (unsigned long long)guest_pc,
                    (unsigned long long)env->eip,
                    (unsigned long long)stack0, stack0_ok,
                    (unsigned long long)env->regs[R_EAX],
                    (unsigned long long)env->regs[R_EBX],
                    (unsigned long long)env->regs[R_ECX],
                    (unsigned long long)env->regs[R_EDX],
                    (unsigned long long)env->regs[R_ESI],
                    (unsigned long long)env->regs[R_EDI],
                    (unsigned long long)env->regs[R_EBP],
                    (unsigned long long)env->regs[R_ESP],
                    (unsigned long long)env->regs[R_R8],
                    (unsigned long long)env->regs[R_R9],
                    (unsigned long long)env->regs[R_R10],
                    (unsigned long long)env->regs[R_R11],
                    (unsigned long long)env->regs[R_R12],
                    (unsigned long long)env->regs[R_R13],
                    (unsigned long long)env->regs[R_R14],
                    (unsigned long long)env->regs[R_R15],
                    (unsigned long long)env->eflags);
        }
        for (int i = 0; i < count; i++) {
            fprintf(stderr, "latc: tb-gen frame[%d]=%p\n", i, frames[i]);
        }
    }
    if (strict_aot || (program_pc && strict_program_aot) ||
        (file_pc && strict_file_aot)) {
        if (file_pc && getenv("LATX_AOT_V2_DUMP_STRICT_BYTES")) {
            const unsigned char *bytes = g2h_untagged(guest_pc);
            fprintf(stderr, "latx: strict bytes pid=%d pc=0x%llx data=",
                    getpid(), (unsigned long long)guest_pc);
            for (unsigned int i = 0; i < 16; i++) {
                fprintf(stderr, "%02x", bytes[i]);
            }
            fputc('\n', stderr);
        }
        if (getenv("LATX_AOT_V2_TRACE_STRICT_GENERATED")) {
            void *frames[16];
            int count = backtrace(frames, 16);
            fprintf(stderr,
                    "latx: strict generated trace pid=%d pc=0x%llx frames=%d\n",
                    getpid(), (unsigned long long)guest_pc, count);
            for (int i = 0; i < count; i++) {
                fprintf(stderr, "latx: strict generated frame[%d]=%p\n", i,
                        frames[i]);
            }
        }
        if (!getenv("LATC_STRICT_AOT_COLLECT_TRACE_ONLY")) {
            fprintf(stderr,
                    "latc: strict AOT rejected generated JIT TB at 0x%llx "
                    "cflags=0x%x file=%d program=%d pid=%d\n",
                    (unsigned long long)guest_pc, cflags, file_pc, program_pc,
                    getpid());
        }
        if (!getenv("LATC_STRICT_AOT_COLLECT")) {
            _exit(125);
        }
    }
    if (file_pc) {
        latc_aot_v2_trace_generated_file_tb(guest_pc, cflags);
        latc_aot_v2_note_jit_key(guest_pc, cflags);
    }
    if (!runtime_stats_enabled()) return;
    stat_runtime_tb_gen_calls++;
    if (program_pc) stat_runtime_program_tb_gen_calls++;
    else stat_runtime_system_tb_gen_calls++;
    if (file_pc) stat_runtime_file_tb_gen_calls++;
    else stat_runtime_nonfile_tb_gen_calls++;
    write_stats();
}

static int copy_range(int src, uint64_t offset, uint64_t size, int dst)
{
    unsigned char buffer[64 * 1024];
    while (size) {
        size_t want = size < sizeof(buffer) ? (size_t)size : sizeof(buffer);
        ssize_t got = pread(src, buffer, want, (off_t)offset);
        if (got <= 0) return -1;
        size_t done = 0;
        while (done < (size_t)got) {
            ssize_t put = write(dst, buffer + done, (size_t)got - done);
            if (put <= 0) return -1;
            done += (size_t)put;
        }
        offset += (uint64_t)got;
        size -= (uint64_t)got;
    }
    return lseek(dst, 0, SEEK_SET) < 0 ? -1 : 0;
}

#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
static LatPeImageV2 bundle_pe_image;
static GArray *bundle_pe32_fixups;

static void prepare_pe32_highlow(int fd, const LatPeImageV2 *image)
{
    uint64_t offset;
    size_t size = image->relocation_size;
    if (image->machine != LAT_PE_MACHINE_I386 || !size ||
        !getenv("LATC_SINGLE_GEN_CONFIG_VERIFY") ||
        !lat_pe_image_data_offset_v2(image, image->relocation_rva, size, &offset)) {
        return;
    }
    g_autofree uint8_t *data = g_try_malloc(size);
    if (!data) {
        return;
    }
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, data + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return;
        }
        done += n;
    }
    LatPeHighlowCursorV2 cursor;
    if (!lat_pe_highlow_begin_v2(&cursor, image, data, size)) {
        return;
    }
    g_autoptr(GArray) fixups = g_array_new(FALSE, FALSE, sizeof(uint32_t));
    uint32_t rva;
    int status;
    while ((status = lat_pe_highlow_next_v2(&cursor, &rva)) > 0) {
        g_array_append_val(fixups, rva);
    }
    if (!status) {
        bundle_pe32_fixups = g_steal_pointer(&fixups);
    }
}

static bool trace_pe_worker_view(void)
{
    const char *trace = getenv("LATC_TRACE_PE_WORKER");
    return trace && *trace;
}

/* Only the translation worker needs an ELF loading view. The source bytes
 * that are verified, exported, and used as the cache identity remain PE.
 */
static int write_pe_worker_view(int src, int dst, const LatPeImageV2 *image)
{
    Elf64_Phdr phdrs[LAT_PE_MAX_SECTIONS + 1] = {0};
    Elf64_Ehdr eh = {
        .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3,
                     ELFCLASS64, ELFDATA2LSB, EV_CURRENT },
        .e_type = ET_EXEC,
        .e_machine = EM_X86_64,
        .e_version = EV_CURRENT,
        .e_entry = image->preferred_base + image->entry_rva,
        .e_phoff = sizeof(eh),
        .e_ehsize = sizeof(eh),
        .e_phentsize = sizeof(phdrs[0]),
        .e_phnum = 1,
    };
    if (!image->preferred_base ||
        (image->preferred_base & (TARGET_PAGE_SIZE - 1)) ||
        !guest_range_valid_untagged(image->preferred_base, image->image_size) ||
        !lat_pe_image_exec_offset_v2(image, image->entry_rva, NULL, NULL)) {
        if (trace_pe_worker_view()) {
            fprintf(stderr, "latc: PE worker rejected header base=0x%llx size=0x%llx entry=0x%llx\n",
                    (unsigned long long)image->preferred_base,
                    (unsigned long long)image->image_size,
                    (unsigned long long)image->entry_rva);
        }
        errno = ENOEXEC;
        return -1;
    }
    for (uint16_t i = 0; i < image->section_count; i++) {
        const LatPeSectionV2 *section = &image->sections[i];
        if (!section->virtual_size) {
            continue;
        }
        if (!section->rva || (section->rva & (TARGET_PAGE_SIZE - 1)) ||
            ((section->characteristics & LAT_PE_SECTION_EXECUTE) &&
             (section->characteristics & LAT_PE_SECTION_WRITE))) {
            if (trace_pe_worker_view()) {
                fprintf(stderr, "latc: PE worker rejected section=%u rva=0x%x flags=0x%x\n",
                        i, section->rva, section->characteristics);
            }
            errno = ENOEXEC;
            return -1;
        }
        Elf64_Phdr *ph = &phdrs[eh.e_phnum++];
        ph->p_type = PT_LOAD;
        ph->p_flags = (section->characteristics & LAT_PE_SECTION_READ ? PF_R : 0) |
                      (section->characteristics & LAT_PE_SECTION_WRITE ? PF_W : 0) |
                      (section->characteristics & LAT_PE_SECTION_EXECUTE ? PF_X : 0);
        ph->p_offset = section->rva;
        ph->p_vaddr = ph->p_paddr = image->preferred_base + section->rva;
        uint32_t copy_size = MIN(section->raw_size, section->virtual_size);
        ph->p_filesz = copy_size;
        ph->p_memsz = section->virtual_size;
        ph->p_align = TARGET_PAGE_SIZE;
        /* The ELF loader cannot clear a partial page of a read-only segment.
         * Supply the PE zero-fill tail from the sparse view instead. */
        if (copy_size && !(ph->p_flags & PF_W)) {
            ph->p_filesz = ph->p_memsz;
        }
        if (copy_size && (lseek(dst, ph->p_offset, SEEK_SET) < 0 ||
            copy_range(src, section->raw_offset, copy_size, dst))) {
            if (trace_pe_worker_view()) {
                fprintf(stderr, "latc: PE worker section copy failed section=%u raw=0x%x rva=0x%x size=0x%llx errno=%d\n",
                        i, section->raw_offset, section->rva,
                        (unsigned long long)copy_size, errno);
            }
            return -1;
        }
    }
    size_t phdr_size = eh.e_phnum * sizeof(phdrs[0]);
    if (sizeof(eh) + phdr_size > TARGET_PAGE_SIZE) {
        if (trace_pe_worker_view()) {
            fprintf(stderr, "latc: PE worker header overflow sections=%u\n",
                    eh.e_phnum);
        }
        errno = ENOEXEC;
        return -1;
    }
    phdrs[0] = (Elf64_Phdr) {
        .p_type = PT_LOAD,
        .p_flags = PF_R,
        .p_vaddr = image->preferred_base,
        .p_paddr = image->preferred_base,
        .p_filesz = sizeof(eh) + phdr_size,
        .p_memsz = sizeof(eh) + phdr_size,
        .p_align = TARGET_PAGE_SIZE,
    };
    if (ftruncate(dst, image->image_size) ||
        pwrite(dst, &eh, sizeof(eh), 0) != sizeof(eh) ||
        pwrite(dst, phdrs, phdr_size, sizeof(eh)) != phdr_size) {
        if (trace_pe_worker_view()) {
            fprintf(stderr, "latc: PE worker header write failed errno=%d\n", errno);
        }
        return -1;
    }
    return 0;
}

static int create_pe_worker_view(int src, const LatcDiskFooter *footer,
                                 int guest)
{
    const char *emit = getenv("LATC_EMIT_AOT");
    const char *native_out = getenv("LATC_NATIVE_IMAGE_OUT");
    if (footer->aot_size || !emit || strcmp(emit, "1") ||
        !native_out || !*native_out) {
        if (trace_pe_worker_view()) {
            fprintf(stderr, "latc: PE worker rejected footer aot=0x%llx emit=%s native_out=%s\n",
                    (unsigned long long)footer->aot_size,
                    emit ? emit : "-", native_out ? native_out : "-");
        }
        errno = ENOEXEC;
        return -1;
    }

    int source = memfd_create("latc-pe-source", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (source < 0) {
        return -1;
    }
    if (copy_range(src, footer->guest_offset, footer->guest_size, source) ||
        fcntl(source, F_ADD_SEALS,
              F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ||
        lat_pe_image_read_x86_fd_v2(source, &bundle_pe_image, NULL, 0) ||
        write_pe_worker_view(source, guest, &bundle_pe_image)) {
        if (trace_pe_worker_view()) {
            fprintf(stderr, "latc: PE worker build failed guest=0x%llx size=0x%llx errno=%d\n",
                    (unsigned long long)footer->guest_size,
                    (unsigned long long)footer->guest_size, errno);
        }
        close(source);
        return -1;
    }
    bundle_pe_source_fd = source;
    prepare_pe32_highlow(source, &bundle_pe_image);
    return 0;
}
#endif

static int verify_range(int fd, uint64_t offset, uint64_t size,
                        const char expected[64])
{
    unsigned char buffer[64 * 1024];
    LatFileDigest *sum = lat_file_digest_new();
    while (size) {
        size_t want = size < sizeof(buffer) ? (size_t)size : sizeof(buffer);
        ssize_t got = pread(fd, buffer, want, (off_t)offset);
        if (got != (ssize_t)want) {
            lat_file_digest_free(sum);
            return -1;
        }
        lat_file_digest_update(sum, buffer, want);
        offset += want;
        size -= want;
    }
    int match = memcmp(lat_file_digest_get_hex(sum), expected, 64) == 0;
    lat_file_digest_free(sum);
    return match ? 0 : -1;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) ? 0 :
        (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define SEALED_GUEST_LIMIT (512 * 1024 * 1024)
#define SEALED_GUEST_SEALS (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)
#define SEALED_REQUEST_MAX (5 * PATH_MAX)

int latc_bundle_sealed_guest_fd(const char *label)
{
    return !label || !strcmp(label, sealed_guest_label) ? sealed_guest_fd : -1;
}

const char *latc_bundle_sealed_guest_label(int fd)
{
    struct stat st;
    const struct stat *expected = &sealed_guest_stat;
    if (sealed_pe_view_fd >= 0) {
        expected = &sealed_pe_view_stat;
    }
    if (sealed_guest_fd < 0 || fstat(fd, &st) ||
        st.st_dev != expected->st_dev || st.st_ino != expected->st_ino ||
        st.st_size != expected->st_size ||
        fcntl(fd, F_GET_SEALS) != SEALED_GUEST_SEALS) {
        return NULL;
    }
    return sealed_guest_label;
}

int latc_bundle_open_sealed_guest(void)
{
    char path[32];
    snprintf(path, sizeof(path), "/proc/self/fd/%d",
             sealed_pe_view_fd >= 0 ? sealed_pe_view_fd : sealed_guest_fd);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && !latc_bundle_sealed_guest_label(fd)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

static int prepare_sealed_guest(void)
{
    g_autofree char *digest = NULL;
    const char *expected = getenv("LATC_TRUSTED_SOURCE_BLAKE3_256");
    int self = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    int fd = -1, result = -1;
    struct stat st;
    LatcDiskFooter footer;
    uint64_t start = monotonic_ns();

    if (self < 0) {
        return -1;
    }
    errno = EINVAL;
    if (!expected || strlen(expected) != 64 || fstat(self, &st) ||
        st.st_size < sizeof(footer) ||
        pread(self, &footer, sizeof(footer), st.st_size - sizeof(footer)) !=
            sizeof(footer) || memcmp(footer.magic, LATC_BUNDLE_MAGIC, 8) ||
        footer.version != LATC_BUNDLE_RANGES_ONLY_VERSION ||
        footer.footer_size != sizeof(footer) || footer.aot_size ||
        footer.function_count || footer.tb_count || footer.edge_count ||
        footer.selected_tb_count || !footer.guest_size ||
        footer.guest_size > SEALED_GUEST_LIMIT ||
        footer.guest_offset != footer.runner_size ||
        footer.guest_offset > st.st_size - sizeof(footer) ||
        footer.guest_size > st.st_size - sizeof(footer) - footer.guest_offset ||
        footer.cfg_offset != footer.guest_offset + footer.guest_size ||
        footer.cfg_size != st.st_size - sizeof(footer) - footer.cfg_offset ||
        footer.aot_offset != footer.cfg_offset + footer.cfg_size) {
        goto out;
    }
    digest = g_ascii_strdown(expected, 64);
    if (memcmp(digest, footer.guest_sha256, 64)) {
        goto out;
    }

    const struct timespec times[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_sec = 1 } };
    fd = syscall(SYS_memfd_create, "latc-stage1-guest", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0 || copy_range(self, footer.guest_offset, footer.guest_size, fd) ||
        futimens(fd, times) || fcntl(fd, F_ADD_SEALS, SEALED_GUEST_SEALS) ||
        fstat(fd, &sealed_guest_stat) || sealed_guest_stat.st_size != footer.guest_size ||
        fcntl(fd, F_GET_SEALS) != SEALED_GUEST_SEALS) {
        goto out;
    }
    uint64_t extracted = monotonic_ns();
    if (verify_range(fd, 0, footer.guest_size, digest)) {
        errno = EINVAL;
        goto out;
    }
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    if (lat_pe_image_has_magic_fd_v2(fd)) {
        int view = syscall(SYS_memfd_create, "latc-stage1-pe-view",
                           MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (view < 0 || lat_pe_image_read_x86_fd_v2(fd, &bundle_pe_image, NULL, 0) ||
            write_pe_worker_view(fd, view, &bundle_pe_image) ||
            fcntl(view, F_ADD_SEALS, SEALED_GUEST_SEALS) ||
            fstat(view, &sealed_pe_view_stat)) {
            if (view >= 0) close(view);
            goto out;
        }
        sealed_pe_view_fd = view;
        bundle_pe_source_fd = fd;
        prepare_pe32_highlow(fd, &bundle_pe_image);
    }
#endif
    bundle_footer = footer;
    bundle_self_fd = self;
    sealed_guest_fd = fd;
    if (getenv("LATC_COMPILE_TIMING")) {
        fprintf(stderr, "latc: sealed Stage1 verified_bytes=%" PRIu64
                " prepare_ns=%" PRIu64 " verify_ns=%" PRIu64 "\n",
                (uint64_t)footer.guest_size, extracted - start, monotonic_ns() - extracted);
    }
    return 0;
out:
    result = errno;
    if (fd >= 0) {
        close(fd);
    }
    close(self);
    errno = result;
    return -1;
}

static int sealed_control_socket(const char *directory, bool listen_socket)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int dirfd = open(directory, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) {
        return -1;
    }
    /* The private job path can exceed sun_path, but this alias cannot. */
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/sealed.sock", dirfd);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (listen_socket ? bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
                                   listen(fd, 1) :
                                   connect(fd, (struct sockaddr *)&addr, sizeof(addr)))) {
        int saved = errno;
        close(fd);
        fd = -1;
        errno = saved;
    }
    int saved = errno;
    close(dirfd);
    errno = saved;
    return fd;
}

static int sealed_send(int fd, const void *data, size_t size)
{
    return TEMP_FAILURE_RETRY(send(fd, data, size, MSG_NOSIGNAL)) == size ? 0 : -1;
}

static int sealed_connect(const char *directory, pid_t supervisor)
{
    struct ucred peer;
    socklen_t length = sizeof(peer);
    int fd = -1;
    for (int i = 0; i < 500; i++) {
        fd = sealed_control_socket(directory, false);
        if (fd >= 0 || (errno != ENOENT && errno != ECONNREFUSED) ||
            kill(supervisor, 0)) {
            break;
        }
        g_usleep(10000);
    }
    if (fd >= 0 && (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) ||
                   peer.pid != supervisor || peer.uid != geteuid())) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static int sealed_request(int argc, char **argv, pid_t supervisor)
{
    int status = EXIT_FAILURE;
    g_autoptr(GByteArray) request = g_byte_array_new();

    for (int i = 4; i < argc; i++) {
        size_t size = strlen(argv[i]) + 1;
        if (size > PATH_MAX) {
            return EXIT_FAILURE;
        }
        g_byte_array_append(request, (const guint8 *)argv[i], size);
    }
    if (!request->len) {
        g_byte_array_append(request, (const guint8 *)"", 1);
    }
    int fd = sealed_connect(argv[2], supervisor);
    unsigned char reply;
    if (fd >= 0 &&
        !sealed_send(fd, request->data, request->len) &&
        TEMP_FAILURE_RETRY(recv(fd, &reply, sizeof(reply), MSG_TRUNC)) == sizeof(reply)) {
        status = reply;
    } else {
        fprintf(stderr, "latc: sealed Stage1 supervisor connection failed\n");
    }
    if (fd >= 0) {
        close(fd);
    }
    return status;
}

static int sealed_wait_worker(int channel, pid_t child)
{
    struct pollfd p = { .fd = channel, .events = POLLIN };
    int status;
    pid_t reaped;

    do {
        reaped = TEMP_FAILURE_RETRY(waitpid(child, &status, WNOHANG));
        if (reaped || TEMP_FAILURE_RETRY(poll(&p, 1, 10)) == 0) {
            continue;
        }
        kill(child, SIGKILL);
        TEMP_FAILURE_RETRY(waitpid(child, &status, 0));
        return -1;
    } while (!reaped);
    if (reaped != child) {
        return EXIT_FAILURE;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) :
           WIFSIGNALED(status) ? 128 + WTERMSIG(status) : EXIT_FAILURE;
}

static bool sealed_worker_environment(char *const fields[5])
{
    bool is_static = !strcmp(fields[4], "exact-static");
    g_autofree char *directory = g_path_get_dirname(fields[0]);
    g_autofree char *label = g_build_filename(directory, "x86-guest", NULL);
    return (is_static || !strcmp(fields[4], "exact")) &&
        g_strlcpy(sealed_guest_label, label, sizeof(sealed_guest_label)) < sizeof(sealed_guest_label) &&
        !setenv("HOME", fields[0], 1) &&
        !unsetenv("LATC_NAMED_GUEST") &&
        !setenv("LATC_BUNDLE_TBSET", fields[1], 1) &&
        !setenv("LATC_NATIVE_IMAGE_OUT", fields[2], 1) &&
        !setenv("LATC_NATIVE_MISSING_OUT", fields[3], 1) &&
        !setenv("LATC_TBSET_SELECTION", fields[4], 1) &&
        !(is_static ? setenv("LATC_NATIVE_STATIC_CHECK", "1", 1) :
                      unsetenv("LATC_NATIVE_STATIC_CHECK")) &&
        !setenv("LATX_AOT", "1", 1) && !setenv("LATX_AOT_V2", "0", 1) &&
        !setenv("LATX_AOT_V2_AUTOSTART", "0", 1) && !setenv("LATC_EMIT_AOT", "1", 1);
}

enum { SEALED_EXPORT_READY = 1, SEALED_TRANSLATION_READY = 2 };

void latc_bundle_translation_batch(unsigned workers)
{
    if (sealed_translation_slots >= 0 &&
        !g_atomic_int_get(&sealed_translation_announced)) {
        g_atomic_int_set(&sealed_translation_unstarted, workers);
    }
}

void latc_bundle_translation_enter(void)
{
    if (sealed_translation_slots < 0) {
        return;
    }
    if (TEMP_FAILURE_RETRY(eventfd_read(sealed_translation_slots,
                                       &(eventfd_t){0}))) {
        _exit(EXIT_FAILURE);
    }
    if (!g_atomic_int_get(&sealed_translation_announced) &&
        g_atomic_int_dec_and_test(&sealed_translation_unstarted)) {
        char ready = SEALED_TRANSLATION_READY;
        g_atomic_int_set(&sealed_translation_announced, 1);
        if (TEMP_FAILURE_RETRY(write(sealed_export_ready_fd, &ready, 1)) != 1) {
            _exit(EXIT_FAILURE);
        }
    }
}

void latc_bundle_translation_leave(void)
{
    if (sealed_translation_slots >= 0 &&
        TEMP_FAILURE_RETRY(eventfd_write(sealed_translation_slots, 1))) {
        _exit(EXIT_FAILURE);
    }
}

void latc_bundle_note_export_start(void)
{
    if (sealed_export_gate_fd >= 0) {
        char unused;
        if (TEMP_FAILURE_RETRY(read(sealed_export_gate_fd, &unused, 1))) {
            _exit(EXIT_FAILURE);
        }
        close(sealed_export_gate_fd);
        sealed_export_gate_fd = -1;
    }
    if (sealed_export_ready_fd >= 0) {
        if (sealed_translation_slots < 0) {
            char ready = SEALED_EXPORT_READY;
            if (TEMP_FAILURE_RETRY(write(sealed_export_ready_fd, &ready, 1)) != 1) {
                _exit(EXIT_FAILURE);
            }
        }
        close(sealed_export_ready_fd);
        sealed_export_ready_fd = -1;
    }
}

typedef struct SealedShard {
    pid_t pid;
    int ready_fd;
    int done_fd;
    int gate_fd;
    int native_fd;
    unsigned index;
    char *image;
} SealedShard;

/* Budget the serialized shard images, not the compiler's process RSS. */
#define NATIVE_SHARD_BUDGET (UINT64_C(5) << 30)
#define NATIVE_SHARD_MIN_AVAILABLE_KIB (UINT64_C(10) << 20)
#define NATIVE_SHARD_SEALS (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)
#define NATIVE_SHARD_LIMIT 1023

typedef struct SealedNativeShards {
    int lock_fd;
    int fds[NATIVE_SHARD_LIMIT];
    unsigned count;
    uint64_t per_shard;
} SealedNativeShards;

int latc_bundle_native_output_fd(uint64_t size)
{
    return sealed_native_output >= 0 && size && size <= sealed_native_limit ?
        fcntl(sealed_native_output, F_DUPFD_CLOEXEC, 3) : -1;
}

static void sealed_native_clear(SealedNativeShards *memory)
{
    for (unsigned i = 0; i < memory->count; i++) {
        if (memory->fds[i] >= 0) {
            close(memory->fds[i]);
            memory->fds[i] = -1;
        }
    }
    memory->count = 0;
    memory->per_shard = 0;
    if (memory->lock_fd >= 0) {
        close(memory->lock_fd);
        memory->lock_fd = -1;
    }
}

static bool sealed_native_admit(SealedNativeShards *memory, FILE *parts)
{
    if (g_strcmp0(getenv("LATC_NATIVE_SHARD_MEMORY"), "0") == 0) {
        return false;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    FILE *info = fopen("/proc/meminfo", "re");
    if (page_size <= 0 || !info) {
        if (info) {
            fclose(info);
        }
        return false;
    }
    char row[256];
    uint64_t available = 0;
    while (fgets(row, sizeof(row), info)) {
        if (sscanf(row, "MemAvailable: %" SCNu64 " kB", &available) == 1) {
            break;
        }
    }
    fclose(info);
    if (available < NATIVE_SHARD_MIN_AVAILABLE_KIB) {
        return false;
    }
    g_autofree char *line = NULL;
    size_t size = 0;
    unsigned count = 0;
    while (count <= NATIVE_SHARD_LIMIT && getline(&line, &size, parts) >= 0) {
        count++;
    }
    bool valid = !ferror(parts) && count && count <= NATIVE_SHARD_LIMIT;
    rewind(parts);
    if (!valid) {
        return false;
    }
    /* Active supervisors using the same compiler inode share one reservation. */
    int lock = open(getenv("LATC_STAGE1_PACK_COMPILER"), O_RDONLY | O_CLOEXEC);
    if (lock < 0) {
        return false;
    }
    if (flock(lock, LOCK_EX | LOCK_NB)) {
        close(lock);
        return false;
    }
    memory->lock_fd = lock;
    memory->per_shard = NATIVE_SHARD_BUDGET / count / page_size * page_size;
    for (unsigned i = 0; i < count; i++) {
        int fd = syscall(SYS_memfd_create, "latc-native-shard",
                         MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0) {
            sealed_native_clear(memory);
            return false;
        }
        memory->fds[memory->count++] = fd;
    }
    return true;
}

static int sealed_start_shard(SealedShard *shard, bool has_previous,
                              int listener, int channel, FILE *parts,
                              char *fields[5], pid_t supervisor, unsigned index,
                              int native_fd, uint64_t native_limit)
{
    int ready[2], done[2], gate[2] = { -1, -1 };
    if (pipe2(ready, O_CLOEXEC)) {
        return EXIT_FAILURE;
    }
    if (pipe2(done, O_CLOEXEC)) {
        close(ready[0]);
        close(ready[1]);
        return EXIT_FAILURE;
    }
    if (has_previous && pipe2(gate, O_CLOEXEC)) {
        close(ready[0]);
        close(ready[1]);
        close(done[0]);
        close(done[1]);
        return EXIT_FAILURE;
    }
    pid_t child = fork();
    if (!child) {
        close(ready[0]);
        close(done[0]);
        if (has_previous) {
            close(gate[1]);
        }
        close(channel);
        close(listener);
        close(fileno(parts));
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != supervisor ||
            !sealed_worker_environment(fields)) {
            _exit(EXIT_FAILURE);
        }
        /* Keep done[1] open until exit so the supervisor can observe overlap. */
        sealed_export_ready_fd = ready[1];
        sealed_export_gate_fd = gate[0];
        sealed_native_output = native_fd;
        sealed_native_limit = native_limit;
        return -1;
    }
    close(ready[1]);
    close(done[1]);
    if (has_previous) {
        close(gate[0]);
    }
    if (child < 0) {
        close(ready[0]);
        close(done[0]);
        if (has_previous) {
            close(gate[1]);
        }
        return EXIT_FAILURE;
    }
    *shard = (SealedShard) {
        .pid = child,
        .ready_fd = ready[0],
        .done_fd = done[0],
        .gate_fd = gate[1],
        .native_fd = native_fd,
        .index = index,
        .image = g_strdup(fields[2]),
    };
    return 0;
}

static int sealed_shard_finished(SealedShard *shard, int channel,
                                 SealedNativeShards *memory)
{
    if (!shard->pid) {
        return 0;
    }
    int status = sealed_wait_worker(channel, shard->pid);
    struct stat image;
    int seals = shard->native_fd >= 0 ? fcntl(shard->native_fd, F_GET_SEALS) : -1;
    bool from_memory = status == 0 && shard->native_fd >= 0 &&
        seals >= 0 && (seals & NATIVE_SHARD_SEALS) == NATIVE_SHARD_SEALS &&
        !fstat(shard->native_fd, &image) && image.st_size > 0 &&
        (uint64_t)image.st_size <= memory->per_shard;
    if (shard->native_fd >= 0 && !from_memory) {
        close(shard->native_fd);
        memory->fds[shard->index] = -1;
    }
    if (!from_memory && status == 0 && (lstat(shard->image, &image) ||
                        !S_ISREG(image.st_mode) || image.st_size <= 0)) {
        fprintf(stderr, "latc: missing shard output: %s\n", shard->image);
        status = EXIT_FAILURE;
    }
    g_clear_pointer(&shard->image, g_free);
    close(shard->done_fd);
    if (shard->gate_fd >= 0) {
        close(shard->gate_fd);
    }
    shard->pid = 0;
    return status < 0 ? EXIT_FAILURE : status;
}

static int sealed_compile_shards(const char *work, const char *plan,
                                 int listener, int channel, pid_t supervisor,
                                 bool overlap, SealedNativeShards *memory)
{
    g_autofree char *parts_path = g_build_filename(work, "parts", NULL);
    FILE *parts = fopen(parts_path, "re");
    if (!parts) {
        return EXIT_FAILURE;
    }
    if (!sealed_native_admit(memory, parts) && !overlap) {
        fclose(parts);
        return 76;
    }
    if (overlap && memory->count &&
        !g_strcmp0(getenv("LATC_AOT_THREADS"), "4") &&
        !g_strcmp0(getenv("LATC_SHARD_WORKER_PREFETCH"), "1")) {
        sealed_translation_slots = eventfd(4, EFD_CLOEXEC | EFD_SEMAPHORE);
    }
    bool prefetch = sealed_translation_slots >= 0;
    char expected_ready = prefetch ? SEALED_TRANSLATION_READY : SEALED_EXPORT_READY;
    SealedShard previous = { .done_fd = -1 };
    SealedShard current = { .done_fd = -1 };
    g_autofree char *line = NULL;
    size_t length = 0;
    int status = 0;
    unsigned index = 0;
    unsigned export_notices = 0;
    unsigned overlapped_starts = 0;
    while (getline(&line, &length, parts) >= 0) {
        char *name = strchr(g_strchomp(line), ' ');
        if (!name || index >= NATIVE_SHARD_LIMIT ||
            (memory->count && index >= memory->count)) {
            status = EXIT_FAILURE;
            break;
        }
        *name++ = 0;
        if ((strcmp(line, "exact") && strcmp(line, "exact-static")) ||
            strchr(name, '/') || !g_str_has_suffix(name, ".tbset") ||
            (!g_str_has_prefix(name, "required-") &&
             !g_str_has_prefix(name, "static-"))) {
            status = EXIT_FAILURE;
            break;
        }
        g_autofree char *directory = g_strdup_printf("%s/part-%u", work, index);
        g_autofree char *home = g_build_filename(directory, "home", NULL);
        g_autofree char *part = g_build_filename(plan, name, NULL);
        g_autofree char *image = g_strdup_printf("%s/shard-%u.native", work, index);
        g_autofree char *missing = g_build_filename(directory, "missing.tbset", NULL);
        char *fields[] = { home, part, image, missing, line };
        if (mkdir(directory, 0700)) {
            status = EXIT_FAILURE;
            break;
        }
        if (previous.pid) {
            struct pollfd done = { .fd = previous.done_fd, .events = POLLIN };
            overlapped_starts += poll(&done, 1, 0) == 0;
        }
        status = sealed_start_shard(&current, previous.pid != 0,
                                    listener, channel, parts, fields,
                                    supervisor, index,
                                    memory->count ? memory->fds[index] : -1,
                                    memory->per_shard);
        if (status < 0) {
            return -1;
        }
        if (status || (status = sealed_shard_finished(&previous, channel, memory))) {
            break;
        }
        /* Do not let the next shard export unless the previous child succeeded. */
        if (current.gate_fd >= 0) {
            close(current.gate_fd);
            current.gate_fd = -1;
        }
        struct pollfd p[] = {
            { .fd = current.ready_fd, .events = POLLIN },
            { .fd = channel, .events = POLLIN },
        };
        char ready;
        if (TEMP_FAILURE_RETRY(poll(p, ARRAY_SIZE(p), -1)) < 0 ||
            p[1].revents) {
            status = EXIT_FAILURE;
            break;
        }
        ssize_t n = TEMP_FAILURE_RETRY(read(current.ready_fd, &ready, 1));
        if (n < 0 || (n == 1 && ready != expected_ready)) {
            status = EXIT_FAILURE;
            break;
        }
        close(current.ready_fd);
        if (n == 0) {
            status = sealed_shard_finished(&current, channel, memory);
            status = status ? status : EXIT_FAILURE;
            break;
        }
        export_notices++;
        previous = current;
        current.pid = 0;
        index++;
        if (!overlap && (status = sealed_shard_finished(&previous, channel, memory))) {
            break;
        }
    }
    if (!status && (ferror(parts) || !index ||
                    (memory->count && index != memory->count))) {
        status = EXIT_FAILURE;
    }
    fclose(parts);
    if (status && previous.pid) {
        kill(previous.pid, SIGKILL);
    }
    if (current.pid) {
        kill(current.pid, SIGKILL);
        close(current.ready_fd);
        sealed_shard_finished(&current, channel, memory);
    }
    int last = sealed_shard_finished(&previous, channel, memory);
    if (prefetch) {
        close(sealed_translation_slots);
        sealed_translation_slots = -1;
        fprintf(stderr, "latc: bounded shard worker prefetch shards=%u "
                "start_notices=%u starts_during_previous=%u slots=4\n",
                index, export_notices, overlapped_starts);
    } else if (overlap) {
        fprintf(stderr, "latc: bounded shard overlap shards=%u export_notices=%u "
                "starts_during_export=%u\n", index, export_notices, overlapped_starts);
    }
    if (status || last) {
        sealed_native_clear(memory);
    }
    return status ? status : last;
}

static int sealed_native_operation(const char *directory,
                                   char *const fields[5], size_t count,
                                   const SealedNativeShards *memory)
{
    uint8_t digest[32];
    char error[256] = {0};
    if (g_strcmp0(getenv("LATC_STAGE1_PRIVATE_NATIVE"), "1") ||
        latc_bundle_verified_guest_digest(digest) != 1) {
        return EXIT_FAILURE;
    }
    /* The child inherits the supervisor's verified fd and digest. Neither
     * identity can come from a socket request or a caller-supplied fd. */
    int rc;
    bool materialize = !strcmp(fields[0], "merge-materialize-native");
    if (count == 3 && !strcmp(fields[0], "emit-module-sources")) {
        const char *latc = getenv("LATC_STAGE1_PACK_COMPILER");
        const char *guest = getenv("LATC_STAGE1_PACK_GUEST");
        const char *tbset = getenv("LATC_STAGE1_PACK_TBSET");
        const char *plan = getenv("LATC_STAGE1_PACK_PLAN");
        const char *config = getenv("LATC_SINGLE_GEN_CONFIG_VERIFY");
        bool exact_pe = !plan && bundle_pe_source_fd >= 0 &&
            g_strcmp0(getenv("LATC_TBSET_SELECTION"), "exact-static") == 0;
        if (!latc || !*latc || !guest || !*guest || !tbset || !*tbset ||
            (!exact_pe && (!plan || !*plan)) || !config || !*config) {
            return EXIT_FAILURE;
        }
        /* Only the exec child gets a non-CLOEXEC copy of the trusted fd. */
        int fd = fcntl(sealed_guest_fd, F_DUPFD, 3);
        if (fd < 0) {
            return EXIT_FAILURE;
        }
        char fd_text[32], source[65];
        snprintf(fd_text, sizeof(fd_text), "%d", fd);
        for (size_t i = 0; i < sizeof(digest); i++) {
            snprintf(source + 2 * i, 3, "%02x", digest[i]);
        }
        unsetenv("LATC_STAGE1_SHARD_FDS");
        if (memory->count) {
            GString *fds = g_string_new(NULL);
            unsigned backed = 0;
            if (g_ascii_strtoull(fields[1], NULL, 10) != memory->count) {
                return EXIT_FAILURE;
            }
            for (unsigned i = 0; i < memory->count; i++) {
                int shard_fd = memory->fds[i];
                if (shard_fd >= 0) {
                    if (fcntl(shard_fd, F_SETFD, 0)) {
                        return EXIT_FAILURE;
                    }
                    backed++;
                }
                g_string_append_printf(fds, "%s%d", i ? "," : "", shard_fd);
            }
            if (backed && setenv("LATC_STAGE1_SHARD_FDS", fds->str, 1)) {
                return EXIT_FAILURE;
            }
            g_string_free(fds, TRUE);
            if (getenv("LATC_COMPILE_TIMING")) {
                fprintf(stderr, "latc: native shard storage memory=%u disk=%u\n",
                        backed, memory->count - backed);
            }
        }
        if (exact_pe) {
            execl(latc, latc, "emit-aot-v2-shards", directory, fields[2],
                  fields[1], fd_text, source, "--guest", guest, "--tbset", tbset,
                  "--translation-config", config, (char *)NULL);
        } else {
            execl(latc, latc, "emit-aot-v2-shards", directory, fields[2],
                  fields[1], fd_text, source, "--guest", guest, "--tbset", tbset,
                  "--plan-directory", plan, "--translation-config", config,
                  (char *)NULL);
        }
        fprintf(stderr, "latc: cannot exec direct pack compiler: %s\n", strerror(errno));
        close(fd);
        return EXIT_FAILURE;
    } else if (count == 4 && (materialize || !strcmp(fields[0], "merge-native"))) {
        rc = lat_native_image_merge_private(fields[1], fields[2], fields[3],
                                             sealed_guest_fd, digest, materialize,
                                             error, sizeof(error));
    } else if (count == 3 && !strcmp(fields[0], "materialize-native")) {
        rc = lat_native_image_materialize_private(fields[1], fields[2],
                                                   sealed_guest_fd, digest, error, sizeof(error));
    } else {
        return EXIT_FAILURE;
    }
    if (rc) {
        fprintf(stderr, "latc: %s\n", error);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static int sealed_supervise(int *argc, char **argv, pid_t owner)
{
    SealedNativeShards memory = { .lock_fd = -1 };
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != owner) {
        return EXIT_FAILURE;
    }
    int listener = sealed_control_socket(argv[2], true);
    if (listener < 0 || prepare_sealed_guest()) {
        fprintf(stderr, "latc: sealed Stage1 preparation failed: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    pid_t supervisor = getpid();
    for (;;) {
        int channel = TEMP_FAILURE_RETRY(accept4(listener, NULL, NULL, SOCK_CLOEXEC));
        if (channel < 0) {
            return EXIT_FAILURE;
        }
        char request[SEALED_REQUEST_MAX];
        ssize_t size = TEMP_FAILURE_RETRY(recv(channel, request, sizeof(request), MSG_TRUNC));
        unsigned char status = EXIT_FAILURE;
        if (size == 1 && request[0] == 0) {
            uint64_t start = monotonic_ns();
            if (sealed_pe_view_fd >= 0) close(sealed_pe_view_fd);
            close(sealed_guest_fd);
            close(bundle_self_fd);
            if (getenv("LATC_COMPILE_TIMING")) {
                fprintf(stderr, "latc: sealed Stage1 cleanup_ns=%" PRIu64 "\n",
                        monotonic_ns() - start);
            }
            status = EXIT_SUCCESS;
            return sealed_send(channel, &status, sizeof(status)) ? EXIT_FAILURE : status;
        }
        if (size > 0 && size <= sizeof(request)) {
            char *fields[5], *cursor = request, *end = request + size;
            size_t count = 0;
            while (cursor < end && count < ARRAY_SIZE(fields)) {
                char *next = memchr(cursor, 0, end - cursor);
                if (!next || next == cursor || next - cursor >= PATH_MAX) {
                    break;
                }
                fields[count++] = cursor;
                cursor = next + 1;
            }
            if (cursor == end && count == 1 && !strcmp(fields[0], "ready")) {
                status = EXIT_SUCCESS;
            } else if (cursor == end && count >= 3) {
                if (count == 3 && !strcmp(fields[0], "compile-shards") &&
                    (!strcmp(fields[2], "direct") || !strcmp(fields[2], "serial")) &&
                    g_strcmp0(getenv("LATC_STAGE1_PRIVATE_NATIVE"), "1") == 0 &&
                    getenv("LATC_STAGE1_PACK_COMPILER")) {
                    sealed_native_clear(&memory);
                    int result = sealed_compile_shards(argv[2], fields[1],
                                                       listener, channel, supervisor,
                                                       !strcmp(fields[2], "direct"),
                                                       &memory);
                    if (result < 0) {
                        *argc = 1;
                        argv[1] = NULL;
                        return -1;
                    }
                    status = result;
                    if (sealed_send(channel, &status, sizeof(status))) {
                        return EXIT_FAILURE;
                    }
                    close(channel);
                    continue;
                }
                pid_t child = fork();
                if (!child) {
                    close(channel);
                    close(listener);
                    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != supervisor) {
                        _exit(EXIT_FAILURE);
                    }
                    if (count != ARRAY_SIZE(fields)) {
                        _exit(sealed_native_operation(argv[2], fields, count, &memory));
                    }
                    if (!sealed_worker_environment(fields)) {
                        _exit(EXIT_FAILURE);
                    }
                    *argc = 1;
                    argv[1] = NULL;
                    return -1;
                }
                if (child > 0) {
                    bool packing = count == 3 && !strcmp(fields[0], "emit-module-sources");
                    if (packing) {
                        for (unsigned i = 0; i < memory.count; i++) {
                            if (memory.fds[i] >= 0) {
                                close(memory.fds[i]);
                                memory.fds[i] = -1;
                            }
                        }
                    }
                    int result = sealed_wait_worker(channel, child);
                    if (packing) {
                        sealed_native_clear(&memory);
                    }
                    if (result < 0) {
                        return EXIT_FAILURE;
                    }
                    status = result;
                }
            }
        }
        if (sealed_send(channel, &status, sizeof(status))) {
            return EXIT_FAILURE;
        }
        close(channel);
    }
}

int latc_bundle_sealed_dispatch(int *argc, char **argv)
{
    if (*argc < 2) {
        return -1;
    }
    bool supervise = !strcmp(argv[1], "--latc-sealed-stage1-supervise");
    if (!supervise && strcmp(argv[1], "--latc-sealed-stage1-request")) {
        return -1;
    }
    bool readiness = !supervise && *argc == 5 && !strcmp(argv[4], "ready");
    if (*argc != 4 && !readiness && (supervise || *argc < 7 || *argc > 9)) {
        return EXIT_FAILURE;
    }
    char *end;
    long pid = strtol(argv[3], &end, 10);
    if (*end || pid <= 1 || pid > INT_MAX) {
        return EXIT_FAILURE;
    }
    return supervise ? sealed_supervise(argc, argv, pid) : sealed_request(*argc, argv, pid);
}

static bool cached_aot_matches(const char *path, const char *marker_path,
                               const LatcDiskFooter *footer)
{
    struct stat aot_st, marker_st;
    if (lstat(path, &aot_st) || lstat(marker_path, &marker_st) ||
        !S_ISREG(aot_st.st_mode) || !S_ISREG(marker_st.st_mode) ||
        aot_st.st_uid != geteuid() || marker_st.st_uid != geteuid() ||
        (aot_st.st_mode & 0222) || aot_st.st_size != (off_t)footer->aot_size)
        return false;
    FILE *marker = fopen(marker_path, "r");
    if (!marker) return false;
    char digest[65] = {0};
    unsigned long long dev, ino, size, sec, nsec;
    int fields = fscanf(marker, "%64s %llu %llu %llu %llu %llu",
                        digest, &dev, &ino, &size, &sec, &nsec);
    fclose(marker);
    return fields == 6 && !memcmp(digest, footer->aot_sha256, 64) &&
        dev == (unsigned long long)aot_st.st_dev &&
        ino == (unsigned long long)aot_st.st_ino &&
        size == (unsigned long long)aot_st.st_size &&
        sec == (unsigned long long)aot_st.st_mtim.tv_sec &&
        nsec == (unsigned long long)aot_st.st_mtim.tv_nsec;
}

static int install_cached_aot(int self, const LatcDiskFooter *footer,
                              const char *path, const char *marker_path)
{
    char *tmp = g_strdup_printf("%s.tmp.%ld", path, (long)getpid());
    char *marker_tmp = g_strdup_printf("%s.tmp.%ld", marker_path,
                                       (long)getpid());
    int fd = -1, marker_fd = -1, rc = -1;
    unlink(tmp);
    unlink(marker_tmp);
    fd = open(tmp, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || copy_range(self, footer->aot_offset,
                             footer->aot_size, fd) || fsync(fd) ||
        fchmod(fd, 0400) || close(fd)) {
        if (fd >= 0) close(fd);
        fd = -1;
        goto out;
    }
    fd = -1;
    if (rename(tmp, path)) goto out;
    struct stat st;
    if (stat(path, &st)) goto out;
    marker_fd = open(marker_tmp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                     0600);
    if (marker_fd < 0 ||
        dprintf(marker_fd, "%.64s %llu %llu %llu %llu %llu\n",
                footer->aot_sha256,
                (unsigned long long)st.st_dev,
                (unsigned long long)st.st_ino,
                (unsigned long long)st.st_size,
                (unsigned long long)st.st_mtim.tv_sec,
                (unsigned long long)st.st_mtim.tv_nsec) < 0 ||
        fsync(marker_fd) || fchmod(marker_fd, 0400) || close(marker_fd)) {
        if (marker_fd >= 0) close(marker_fd);
        marker_fd = -1;
        goto out;
    }
    marker_fd = -1;
    if (rename(marker_tmp, marker_path)) goto out;
    rc = 0;
out:
    if (fd >= 0) close(fd);
    if (marker_fd >= 0) close(marker_fd);
    if (rc) {
        unlink(tmp);
        unlink(marker_tmp);
    }
    g_free(tmp);
    g_free(marker_tmp);
    return rc;
}

static int inject_guest_arg(int *argc, char ***argv, char *guest_path)
{
    char **old = *argv;
    char **next = calloc((size_t)*argc + 3, sizeof(*next));
    if (!next) {
        free(guest_path);
        return -1;
    }
    next[0] = old[0];
    next[1] = strdup("--");
    next[2] = guest_path;
    for (int i = 1; i < *argc; i++) next[i + 2] = old[i];
    if (!next[1]) {
        free(next);
        free(guest_path);
        return -1;
    }
    *argc += 2;
    *argv = next;
    return 1;
}

int latc_bundle_inject_argv(int *argc, char ***argv)
{
    generated_tb_diagnostics = getenv("LATC_TRACE_GENERATED_KEY") ||
        getenv("LATC_TRACE_TB_PC") || getenv("LATC_TRACE_KEY") ||
        getenv("LATX_AOT_V2_TRACE_MISSES") || getenv("LATX_AOT_V2_TRACK_MISSES") ||
        getenv("LATX_AOT_V2_TRACE_PE_COLLECT");
    strict_aot = getenv("LATC_STRICT_AOT") != NULL;
    strict_program_aot = getenv("LATC_STRICT_PROGRAM_AOT") != NULL;
    strict_file_aot = getenv("LATC_STRICT_FILE_AOT") != NULL;
    const char *stats = getenv("LATC_STATS_OUT");
    stats_output_pattern = stats && *stats ? g_strdup(stats) : NULL;
    unsetenv("LATC_STATS_OUT");

    if (sealed_guest_fd >= 0) {
        uint64_t started = monotonic_ns();
        int load_fd = sealed_pe_view_fd >= 0 ? sealed_pe_view_fd : sealed_guest_fd;
        if (!latc_bundle_sealed_guest_label(load_fd)) {
            errno = EINVAL;
            return -1;
        }
        if (getenv("LATC_COMPILE_TIMING")) {
            fprintf(stderr, "latc: sealed Stage1 shard_binding_ns=%" PRIu64 "\n",
                    monotonic_ns() - started);
        }
        prepare_ranges_only_bundle();
        char *path = strdup(sealed_guest_label);
        return path ? inject_guest_arg(argc, argv, path) : -1;
    }

    int self = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (self < 0) return 0;
    struct stat st;
    LatcDiskFooter footer;
    int rc = 0;
    if (fstat(self, &st) || st.st_size < (off_t)sizeof(footer) ||
        pread(self, &footer, sizeof(footer), st.st_size - (off_t)sizeof(footer)) !=
            (ssize_t)sizeof(footer)) goto out;
    if (memcmp(footer.magic, LATC_BUNDLE_MAGIC, 8) != 0) goto out;
    if ((footer.version != LATC_BUNDLE_VERSION &&
         footer.version != LATC_BUNDLE_RANGES_ONLY_VERSION) ||
        (footer.version == LATC_BUNDLE_RANGES_ONLY_VERSION &&
         (footer.aot_size || footer.function_count || footer.tb_count ||
          footer.edge_count || footer.selected_tb_count)) ||
        footer.footer_size != sizeof(footer) ||
        footer.guest_offset != footer.runner_size ||
        footer.cfg_offset != footer.guest_offset + footer.guest_size ||
        footer.aot_offset != footer.cfg_offset + footer.cfg_size ||
        footer.aot_offset + footer.aot_size + sizeof(footer) != (uint64_t)st.st_size ||
        (footer.aot_size && (!footer.aot_name[0] ||
                            footer.aot_name[sizeof(footer.aot_name) - 1] ||
                            strchr(footer.aot_name, '/')))) {
        errno = EINVAL; rc = -1; goto out;
    }
    uint64_t started = monotonic_ns();
    if (verify_range(self, footer.guest_offset, footer.guest_size,
                     footer.guest_sha256)) {
        errno = EINVAL; rc = -1; goto out;
    }
    stat_bundle_verify_ns = monotonic_ns() - started;
    char automatic_guest[PATH_MAX];
    const char *named_guest = getenv("LATC_NAMED_GUEST");
    if ((!named_guest || !*named_guest) && footer.aot_size) {
        snprintf(automatic_guest, sizeof(automatic_guest),
                 "/tmp/latc-%.16s-x86-guest", footer.guest_sha256);
        named_guest = automatic_guest;
    }
    started = monotonic_ns();
    bool pe = false;
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    char magic[2];
    pe = footer.guest_size >= sizeof(magic) &&
        pread(self, magic, sizeof(magic), footer.guest_offset) == sizeof(magic) &&
        !memcmp(magic, "MZ", sizeof(magic));
#endif
    int guest = named_guest && *named_guest ?
        open(named_guest, O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0700) :
        (int)syscall(SYS_memfd_create, "latc-x86-guest", 0);
    int guest_error = guest < 0 ? -1 : 0;
    if (!guest_error && !pe) {
        guest_error = copy_range(self, footer.guest_offset, footer.guest_size, guest);
    }
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    if (!guest_error && pe) {
        guest_error = create_pe_worker_view(self, &footer, guest);
    }
#endif
    if (guest_error) {
        if (guest >= 0) close(guest);
        rc = -1; goto out;
    }
    if (named_guest && *named_guest) {
        const struct timespec times[2] = {
            { .tv_nsec = UTIME_OMIT },
            { .tv_sec = 1, .tv_nsec = 0 },
        };
        if (futimens(guest, times)) {
            close(guest); rc = -1; goto out;
        }
    }
    stat_guest_extract_ns = monotonic_ns() - started;
    if (footer.version == LATC_BUNDLE_RANGES_ONLY_VERSION && getenv("LATC_COMPILE_TIMING")) {
        fprintf(stderr, "latc: Stage1 verified_bytes=%" PRIu64
                " prepare_ns=%" PRIu64 " verify_ns=%" PRIu64 "\n",
                (uint64_t)footer.guest_size, stat_guest_extract_ns, stat_bundle_verify_ns);
    }
    bundle_footer = footer;
    bundle_self_fd = self;
    self = -1;
    if (footer.version == LATC_BUNDLE_RANGES_ONLY_VERSION) {
        prepare_ranges_only_bundle();
    }
    if (footer.aot_size) {
        started = monotonic_ns();
        const char *home = getenv("HOME");
        char *cache_dir = home && *home ?
            g_build_filename(home, ".cache", "latx", NULL) : NULL;
        char *aot_path = cache_dir ?
            g_build_filename(cache_dir, footer.aot_name, NULL) : NULL;
        char *marker_path = aot_path ?
            g_strdup_printf("%s.latc-cache", aot_path) : NULL;
        if (!cache_dir || !aot_path || !marker_path ||
            g_mkdir_with_parents(cache_dir, 0700) ||
            strlen(aot_path) >= PATH_MAX || strlen(marker_path) >= PATH_MAX) {
            g_free(marker_path);
            g_free(cache_dir); g_free(aot_path); close(guest); rc = -1; goto out;
        }
        stat_aot_cache_hit = cached_aot_matches(aot_path, marker_path, &footer);
        if (!stat_aot_cache_hit &&
            (verify_range(bundle_self_fd, footer.aot_offset, footer.aot_size,
                          footer.aot_sha256) ||
             install_cached_aot(bundle_self_fd, &footer, aot_path,
                                marker_path))) {
            g_free(marker_path); g_free(cache_dir); g_free(aot_path);
            close(guest); rc = -1; goto out;
        }
        stat_aot_prepare_ns = monotonic_ns() - started;
        g_free(marker_path);
        g_free(cache_dir);
        g_free(aot_path);
        setenv("LATX_AOT", "1", 1);
        setenv("LATC_DISABLE_PRETRANSLATE", "1", 1);
    }
    char *guest_path = named_guest && *named_guest ? strdup(named_guest) : NULL;
    if (!guest_path && asprintf(&guest_path, "/proc/self/fd/%d", guest) < 0) {
        close(guest); rc = -1; goto out;
    }
    rc = inject_guest_arg(argc, argv, guest_path);
    if (rc < 0) {
        close(guest);
    }
out:
    if (self >= 0) close(self);
    return rc;
}

static int hex_nibble(char value)
{
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    return -1;
}

bool latc_bundle_native_export_eligible(void)
{
    return bundle_self_fd >= 0 && !bundle_footer.aot_size;
}

int latc_bundle_pe_source_fd(void)
{
    return bundle_pe_source_fd;
}

bool latc_bundle_pe32_highlow_field(uint64_t field_pc, uint32_t value,
                                   uint32_t *field_rva)
{
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    uint64_t base = bundle_pe_image.preferred_base;
    uint32_t size = bundle_pe_image.image_size;
    if (bundle_pe32_fixups && field_pc >= base && field_pc - base < size &&
        value >= base && value - base < size) {
        uint32_t rva = field_pc - base;
        guint left = 0, right = bundle_pe32_fixups->len;
        while (left < right) {
            guint mid = left + (right - left) / 2;
            uint32_t candidate = g_array_index(bundle_pe32_fixups, uint32_t, mid);
            if (candidate == rva) {
                *field_rva = rva;
                return true;
            }
            if (candidate < rva) {
                left = mid + 1;
            } else {
                right = mid;
            }
        }
    }
#endif
    return false;
}

int latc_bundle_verified_guest_digest(uint8_t digest[32])
{
    if (!digest) {
        errno = EINVAL;
        return -1;
    }
    if (bundle_self_fd < 0) {
        return 0;
    }
    for (size_t i = 0; i < 32; i++) {
        int high = hex_nibble(bundle_footer.guest_sha256[i * 2]);
        int low = hex_nibble(bundle_footer.guest_sha256[i * 2 + 1]);
        if (high < 0 || low < 0) {
            errno = ENOEXEC;
            return -1;
        }
        digest[i] = (uint8_t)((high << 4) | low);
    }
    return 1;
}

static ssize_t pread_bundle_guest(void *buffer, size_t size, uint64_t offset)
{
    if (offset > bundle_footer.guest_size || size > bundle_footer.guest_size - offset) {
        errno = EINVAL;
        return -1;
    }
    return sealed_guest_fd >= 0 ? pread(sealed_guest_fd, buffer, size, offset) :
        pread(bundle_self_fd, buffer, size, bundle_footer.guest_offset + offset);
}

int latc_bundle_verified_guest(uint8_t digest[32], uint64_t *guest_begin,
                               uint64_t *guest_end)
{
    if (!digest || !guest_begin || !guest_end) {
        errno = EINVAL;
        return -1;
    }
    if (bundle_self_fd < 0) {
        return 0;
    }
    Elf64_Ehdr header;
    if (bundle_footer.guest_size < sizeof(header) ||
        pread_bundle_guest(&header, sizeof(header), 0) != sizeof(header) ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_machine != EM_X86_64 || header.e_type != ET_EXEC ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phoff > bundle_footer.guest_size ||
        header.e_phnum > (bundle_footer.guest_size - header.e_phoff) /
                             sizeof(Elf64_Phdr)) {
        errno = ENOEXEC;
        return -1;
    }
    size_t phdr_size = header.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = g_malloc(phdr_size);
    if (pread_bundle_guest(phdrs, phdr_size, header.e_phoff) !=
        (ssize_t)phdr_size) {
        g_free(phdrs);
        errno = ENOEXEC;
        return -1;
    }
    uint64_t begin = UINT64_MAX;
    uint64_t end = 0;
    for (uint16_t i = 0; i < header.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) {
            continue;
        }
        if (phdrs[i].p_vaddr > UINT64_MAX - phdrs[i].p_memsz) {
            g_free(phdrs);
            errno = ENOEXEC;
            return -1;
        }
        begin = MIN(begin, phdrs[i].p_vaddr);
        end = MAX(end, phdrs[i].p_vaddr + phdrs[i].p_memsz);
    }
    g_free(phdrs);
    if (begin == UINT64_MAX || end <= begin) {
        errno = ENOEXEC;
        return -1;
    }
    if (latc_bundle_verified_guest_digest(digest) != 1) return -1;
    *guest_begin = begin;
    *guest_end = end;
    return 1;
}

static int read_cfg(void *buffer, size_t size, uint64_t offset)
{
    return bundle_self_fd >= 0 &&
           pread(bundle_self_fd, buffer, size,
                 (off_t)(bundle_footer.cfg_offset + offset)) == (ssize_t)size ? 0 : -1;
}

static int embedded_guest_base(const Elf64_Ehdr *elf, uint64_t *guest_base)
{
    if (!elf || !guest_base || elf->e_phentsize != sizeof(Elf64_Phdr) ||
        !elf->e_phnum || elf->e_phoff > bundle_footer.guest_size ||
        elf->e_phnum > (bundle_footer.guest_size - elf->e_phoff) /
                           sizeof(Elf64_Phdr) ||
        bundle_footer.guest_offset > UINT64_MAX - elf->e_phoff) {
        return -1;
    }

    uint64_t base = UINT64_MAX;
    for (uint16_t i = 0; i < elf->e_phnum; i++) {
        Elf64_Phdr program;
        uint64_t offset = elf->e_phoff + i * sizeof(program);
        if (pread_bundle_guest(&program, sizeof(program), offset) !=
            (ssize_t)sizeof(program)) {
            return -1;
        }
        if (program.p_type == PT_LOAD && program.p_memsz) {
            base = MIN(base, program.p_vaddr);
        }
    }
    if (base == UINT64_MAX) {
        return -1;
    }
    *guest_base = base;
    return 0;
}

static void prepare_ranges_only_bundle(void)
{
    const char *path = getenv("LATC_BUNDLE_TBSET");
    LatcDiskCfgHeader header;
    Elf64_Ehdr elf;
    uint8_t digest[32];
    char error[256] = {0};

    if (!path || !*path || !getenv("LATC_EMIT_AOT") ||
        getenv("LATC_DISABLE_PRETRANSLATE")) {
        fprintf(stderr, "latc: ranges-only bundle requires an external TB set and AOT pretranslation\n");
        exit(EXIT_FAILURE);
    }
    if (bundle_footer.cfg_size < sizeof(header) ||
        read_cfg(&header, sizeof(header), 0) ||
        memcmp(header.magic, LATC_CFG_MAGIC, 8) ||
        header.version != LATC_CFG_VERSION || header.record_size != sizeof(header) ||
        header.function_count || header.tb_count || header.edge_count ||
        header.string_size || !header.exec_range_count ||
        header.exec_range_count > SIZE_MAX / sizeof(*bundle_exec_ranges) ||
        (bundle_footer.cfg_size - sizeof(header)) % sizeof(*bundle_exec_ranges) ||
        header.exec_range_count !=
            (bundle_footer.cfg_size - sizeof(header)) / sizeof(*bundle_exec_ranges)) {
        fprintf(stderr, "latc: invalid ranges-only CFG\n");
        exit(EXIT_FAILURE);
    }
    size_t range_size = header.exec_range_count * sizeof(*bundle_exec_ranges);
    bundle_exec_ranges = malloc(range_size);
    if (!bundle_exec_ranges || read_cfg(bundle_exec_ranges, range_size, sizeof(header))) {
        fprintf(stderr, "latc: cannot read embedded executable ranges\n");
        exit(EXIT_FAILURE);
    }
    bundle_exec_range_count = header.exec_range_count;
    for (size_t i = 0; i < bundle_exec_range_count; i++) {
        const LatcDiskExecRange *range = &bundle_exec_ranges[i];
        if (!range->size || range->size - 1 > UINT64_MAX - range->start) {
            fprintf(stderr, "latc: invalid embedded executable range\n");
            exit(EXIT_FAILURE);
        }
    }
    bool valid_guest;
    uint32_t key_flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    if (bundle_pe_source_fd >= 0) {
        bundle_ranges_guest_base = bundle_pe_image.preferred_base;
        if (bundle_pe_image.machine == LAT_PE_MACHINE_I386) {
            key_flags &= ~LAT_AOT_TB_CODE64;
        }
        valid_guest = true;
    } else
#endif
    {
        valid_guest = bundle_footer.guest_size >= sizeof(elf) &&
            pread_bundle_guest(&elf, sizeof(elf), 0) == sizeof(elf) &&
            !memcmp(elf.e_ident, ELFMAG, SELFMAG) &&
            elf.e_ident[EI_CLASS] == ELFCLASS64 && elf.e_machine == EM_X86_64 &&
            (elf.e_type == ET_EXEC || elf.e_type == ET_DYN) &&
            !embedded_guest_base(&elf, &bundle_ranges_guest_base);
    }
    if (!valid_guest || latc_bundle_verified_guest_digest(digest) != 1) {
        fprintf(stderr, "latc: cannot identify embedded guest for external TB set\n");
        exit(EXIT_FAILURE);
    }

    /* This snapshot is the sole input to metadata sizing and translation. */
    if (lat_tb_key_set_read_file_mode(path, digest, NULL, key_flags,
                                     &bundle_ranges_keys, error, sizeof(error))) {
        fprintf(stderr, "latc: invalid external TB set: %s\n", error);
        exit(EXIT_FAILURE);
    }
    if (!bundle_ranges_keys.count) {
        fprintf(stderr, "latc: external TB set is empty\n");
        exit(EXIT_FAILURE);
    }
    for (size_t i = 0; i < bundle_ranges_keys.count; i++) {
        uint64_t rva = bundle_ranges_keys.keys[i].guest_rva;
        if (rva > UINT64_MAX - bundle_ranges_guest_base ||
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
            (bundle_pe_source_fd >= 0 &&
             !lat_pe_image_exec_offset_v2(&bundle_pe_image, rva, NULL, NULL)) ||
#endif
            !program_address(bundle_ranges_guest_base + rva)) {
            fprintf(stderr, "latc: external TB key 0x%" PRIx64
                    " is outside embedded executable ranges\n", rva);
            exit(EXIT_FAILURE);
        }
    }
}

uint64_t latc_bundle_tb_count(void)
{
    LatcDiskCfgHeader header;
    uint64_t remaining;

    if (bundle_self_fd < 0) {
        return 0;
    }
    if (bundle_footer.version == LATC_BUNDLE_RANGES_ONLY_VERSION) {
        return bundle_ranges_keys.count;
    }
    if (bundle_footer.cfg_size < sizeof(header) ||
        read_cfg(&header, sizeof(header), 0) ||
        memcmp(header.magic, LATC_CFG_MAGIC, 8) ||
        header.version != LATC_CFG_VERSION ||
        header.record_size != sizeof(header)) {
        goto invalid;
    }
    remaining = bundle_footer.cfg_size - sizeof(header);
#define CHECK_CFG_ARRAY(count, type) do { \
    if ((count) > remaining / sizeof(type)) { \
        goto invalid; \
    } \
    remaining -= (count) * sizeof(type); \
} while (0)
    CHECK_CFG_ARRAY(header.function_count, LatcDiskFunction);
    CHECK_CFG_ARRAY(header.exec_range_count, LatcDiskExecRange);
    CHECK_CFG_ARRAY(header.tb_count, LatcDiskTb);
    CHECK_CFG_ARRAY(header.edge_count, LatcDiskEdge);
#undef CHECK_CFG_ARRAY
    if (header.string_size != remaining) {
        goto invalid;
    }
    return header.tb_count;

invalid:
    fprintf(stderr, "latc: invalid embedded CFG allocation bounds\n");
    exit(EXIT_FAILURE);
}

void latc_bundle_pretranslate(struct CPUState *cpu, uint64_t guest_entry)
{
    if (bundle_self_fd < 0 || !cpu) return;
    bool ranges_only = bundle_footer.version == LATC_BUNDLE_RANGES_ONLY_VERSION;
    Elf64_Ehdr elf = {0};
    uint64_t load_bias = 0;
#if defined(CONFIG_LATX_AOT) && defined(TARGET_X86_64)
    if (bundle_pe_source_fd >= 0) {
        if (guest_entry != bundle_pe_image.preferred_base + bundle_pe_image.entry_rva) {
            fprintf(stderr, "latc: PE worker did not map its fixed entry\n");
            return;
        }
    } else
#endif
    {
        if (bundle_footer.guest_size < sizeof(elf) ||
            pread_bundle_guest(&elf, sizeof(elf), 0) != sizeof(elf) ||
            (elf.e_type != ET_EXEC && elf.e_type != ET_DYN) ||
            (elf.e_type == ET_DYN && guest_entry < elf.e_entry)) {
            fprintf(stderr, "latc: invalid embedded ELF load bias\n");
            if (ranges_only) exit(EXIT_FAILURE);
            return;
        }
        load_bias = elf.e_type == ET_DYN ? guest_entry - elf.e_entry : 0;
    }
    LatcDiskCfgHeader header;
    if (!ranges_only && (read_cfg(&header, sizeof(header), 0) ||
        memcmp(header.magic, LATC_CFG_MAGIC, 8) ||
        header.version != LATC_CFG_VERSION || header.record_size != sizeof(header))) {
        fprintf(stderr, "latc: invalid embedded CFG\n");
        return;
    }
    if (!ranges_only) {
        uint64_t range_offset = sizeof(header) +
            header.function_count * sizeof(LatcDiskFunction);
        bundle_exec_range_count = header.exec_range_count;
        bundle_exec_ranges = calloc(header.exec_range_count,
                                    sizeof(*bundle_exec_ranges));
        if (header.exec_range_count && (!bundle_exec_ranges ||
            read_cfg(bundle_exec_ranges,
                     header.exec_range_count * sizeof(*bundle_exec_ranges),
                     range_offset))) {
            free(bundle_exec_ranges);
            bundle_exec_ranges = NULL;
            bundle_exec_range_count = 0;
            fprintf(stderr, "latc: invalid embedded executable ranges\n");
            return;
        }
    }
    for (uint64_t i = 0; i < bundle_exec_range_count; i++) {
        LatcDiskExecRange *range = &bundle_exec_ranges[i];
        if (range->start > UINT64_MAX - load_bias ||
            (ranges_only && range->size - 1 > UINT64_MAX - load_bias - range->start)) {
            free(bundle_exec_ranges);
            bundle_exec_ranges = NULL;
            bundle_exec_range_count = 0;
            fprintf(stderr, "latc: embedded executable range overflows\n");
            if (ranges_only) exit(EXIT_FAILURE);
            return;
        }
        range->start += load_bias;
    }
    if (ranges_only) {
#ifdef CONFIG_LATX_AOT
        uint32_t cflags = curr_cflags(cpu);
        stat_selected = stat_pretranslated = bundle_ranges_keys.count;
        for (size_t i = 0; i < bundle_ranges_keys.count; i++) {
            const LatTbKey *key = &bundle_ranges_keys.keys[i];
            uint64_t pc = bundle_ranges_guest_base + key->guest_rva + load_bias;
            uint16_t bool_flags = IS_AOT_BOUNDED;
            if (key->flags & LAT_AOT_TB_CODE64) bool_flags |= IS_CODE64;
            aot_compile_key_add(pc, tbset_cflags(cflags, key->flags), bool_flags);
        }
        lat_tb_key_set_destroy(&bundle_ranges_keys);
        pretranslation_complete = true;
        write_stats();
        return;
#else
        fprintf(stderr, "latc: this runner was built without AOT export\n");
        exit(EXIT_FAILURE);
#endif
    }
    if (getenv("LATC_DISABLE_PRETRANSLATE")) {
        stat_cfg_tbs = header.tb_count;
        stat_pretranslation_disabled = true;
        pretranslation_complete = true;
        write_stats();
        return;
    }
    uint64_t tb_offset = sizeof(header) +
        header.function_count * sizeof(LatcDiskFunction) +
        header.exec_range_count * sizeof(LatcDiskExecRange);
    CPUArchState *env = (CPUArchState *)cpu->env_ptr;
    target_ulong current_pc, cs_base;
    uint32_t flags;
    cpu_get_tb_cpu_state(env, &current_pc, &cs_base, &flags);
    (void)current_pc;
    uint32_t cflags = curr_cflags(cpu);
    uint64_t translated = 0, continuations = 0, edge_targets = 0;
    uint64_t failed = 0, selected = 0;
    uint64_t same_extent = 0, shorter_extent = 0, longer_extent = 0;
    GHashTable *translated_pcs = g_hash_table_new(g_direct_hash,
                                                  g_direct_equal);
    GHashTable *scheduled_pcs = g_hash_table_new_full(
        pending_tb_hash, pending_tb_equal, g_free, NULL);
    GArray *pending = g_array_new(FALSE, FALSE, sizeof(LatcPendingTb));
    uint64_t pretranslate_started = monotonic_ns();

    if (getenv("LATC_EMIT_AOT")) {
#ifdef CONFIG_LATX_AOT
        uint8_t replay_digest[32];
        bool replay = latx_translation_config_native_replay_digest(replay_digest);
        const char *external_tbset = getenv("LATC_BUNDLE_TBSET");
        if (external_tbset) {
            uint8_t source_digest[32];
            uint64_t guest_base;
            LatTbKeySet keys = {0};
            char error[256] = {0};
            if (memcmp(elf.e_ident, ELFMAG, SELFMAG) ||
                latc_bundle_verified_guest_digest(source_digest) != 1 ||
                embedded_guest_base(&elf, &guest_base)) {
                fprintf(stderr,
                        "latc: cannot identify embedded guest for external TB set\n");
                exit(EXIT_FAILURE);
            }
            if (lat_tb_key_set_read_file(external_tbset, source_digest, &keys,
                                         error, sizeof(error))) {
                fprintf(stderr, "latc: invalid external TB set: %s\n", error);
                exit(EXIT_FAILURE);
            }
            if (!keys.count) {
                lat_tb_key_set_destroy(&keys);
                fprintf(stderr, "latc: external TB set is empty\n");
                exit(EXIT_FAILURE);
            }
            for (size_t i = 0; i < keys.count; i++) {
                const LatTbKey *key = &keys.keys[i];
                if (key->guest_rva > UINT64_MAX - guest_base ||
                    key->guest_rva + guest_base > UINT64_MAX - load_bias) {
                    lat_tb_key_set_destroy(&keys);
                    fprintf(stderr,
                            "latc: external TB key address overflows\n");
                    exit(EXIT_FAILURE);
                }
                uint64_t pc = guest_base + key->guest_rva + load_bias;
                if (!program_address(pc)) {
                    lat_tb_key_set_destroy(&keys);
                    fprintf(stderr,
                            "latc: external TB key 0x%" PRIx64
                            " is outside embedded executable ranges\n",
                            key->guest_rva);
                    exit(EXIT_FAILURE);
                }
                if (replay && !(key->flags & LAT_AOT_TB_PARALLEL)) {
                    lat_tb_key_set_destroy(&keys);
                    fprintf(stderr,
                            "latc: native replay requires parallel TB keys\n");
                    exit(EXIT_FAILURE);
                }
                uint32_t tb_cflags = tbset_cflags(cflags, key->flags);
                aot_compile_key_add(pc, tb_cflags,
                                    IS_CODE64 | IS_AOT_BOUNDED);
            }
            stat_cfg_tbs = header.tb_count;
            stat_selected = keys.count;
            stat_pretranslated = keys.count;
            stat_failed = 0;
            lat_tb_key_set_destroy(&keys);
            pretranslation_complete = true;
            write_stats();
            return;
        }
        for (uint64_t i = 0; i < header.tb_count; i++) {
            LatcDiskTb disk_tb;
            if (read_cfg(&disk_tb, sizeof(disk_tb),
                         tb_offset + i * sizeof(disk_tb))) {
                failed++;
                continue;
            }
            if (!disk_tb.selected) {
                continue;
            }
            uint16_t bool_flags = IS_CODE64;
#if defined(TARGET_X86_64)
            if (bundle_pe_source_fd >= 0 &&
                bundle_pe_image.machine == LAT_PE_MACHINE_I386) {
                if (disk_tb.semantic_flags !=
                    (LAT_AOT_TB_PARALLEL | LATC_CFG_TB_BOUNDED) ||
                    disk_tb.start < bundle_pe_image.preferred_base ||
                    !lat_pe_image_exec_offset_v2(&bundle_pe_image,
                        disk_tb.start - bundle_pe_image.preferred_base, NULL, NULL)) {
                    fprintf(stderr, "latc: invalid embedded PE32 TB key\n");
                    exit(EXIT_FAILURE);
                }
                bool_flags = 0;
            }
#endif
            if (replay && !(disk_tb.semantic_flags & LAT_AOT_TB_PARALLEL)) {
                fprintf(stderr, "latc: native replay requires parallel TB keys\n");
                exit(EXIT_FAILURE);
            }
            selected++;
            uint64_t pc = disk_tb.start + load_bias;
            if (pc < disk_tb.start || !program_address(pc)) {
                failed++;
                continue;
            }
            uint32_t tb_cflags = tbset_cflags(cflags,
                                              disk_tb.semantic_flags);
            if (disk_tb.semantic_flags & LATC_CFG_TB_BOUNDED) {
                bool_flags |= IS_AOT_BOUNDED;
            }
            aot_compile_key_add(pc, tb_cflags, bool_flags);
        }
        stat_cfg_tbs = header.tb_count;
        stat_selected = selected;
        stat_pretranslated = selected;
        stat_failed = failed;
        pretranslation_complete = true;
        write_stats();
        return;
#else
        fprintf(stderr, "latc: this runner was built without AOT export\n");
        exit(EXIT_FAILURE);
#endif
    }

    /* The TB set is authoritative.  Do not compile the rest of the static CFG. */
    for (uint64_t i = 0; i < header.tb_count; i++) {
            LatcDiskTb disk_tb;
            if (read_cfg(&disk_tb, sizeof(disk_tb),
                         tb_offset + i * sizeof(disk_tb))) {
                failed++;
                continue;
            }
            if (!disk_tb.selected) continue;
            selected++;
            if (disk_tb.end < disk_tb.start ||
                disk_tb.end > UINT64_MAX - load_bias) {
                failed++;
                continue;
            }
            uint64_t translated_start = disk_tb.start + load_bias;
            uint64_t translated_end = disk_tb.end + load_bias;
            target_ulong pc = translated_start;
            uint32_t tb_cflags = tbset_cflags(cflags,
                                              disk_tb.semantic_flags);
            bool first = true;
            while (pc < translated_end) {
                mmap_lock();
                TranslationBlock *tb = tb_gen_code(cpu, pc, cs_base,
                                                   flags, tb_cflags);
                if (tb) {
                    mark_pretranslate_scheduled(scheduled_pcs, pc,
                                                tb_cflags);
                    queue_pretranslate_successors(pending, scheduled_pcs, tb);
                    jrra_pre_translate((void **)&tb, 1, cpu, flags,
                                       tb_cflags);
                }
                mmap_unlock();
                if (!tb) {
                    failed++;
                    break;
                }
                translated++;
                g_hash_table_add(translated_pcs,
                                 (gpointer)(uintptr_t)pc);
                uint64_t tb_end = (uint64_t)pc + tb->size;
                if (first) {
                    uint64_t cfg_size = translated_end - translated_start;
                    if (tb->size == cfg_size) {
                        same_extent++;
                    } else if (tb->size < cfg_size) {
                        shorter_extent++;
                        if (getenv("LATC_DEBUG_CFG")) {
                            fprintf(stderr, "latc: shorter TB pc=0x%llx cfg=%llu lat=%u\n",
                                    (unsigned long long)translated_start,
                                    (unsigned long long)cfg_size, tb->size);
                        }
                    } else {
                        /* CFG blocks stop at incoming targets; LAT TBs need not. */
                        longer_extent++;
                    }
                    first = false;
                }
                if (tb_end >= translated_end) {
                    break;
                }
                if (!tb->size) {
                    break;
                }
                pc = tb_end;
                continuations++;
            }
    }
    for (guint i = 0; i < pending->len; i++) {
        LatcPendingTb item = g_array_index(pending, LatcPendingTb, i);
        mmap_lock();
        TranslationBlock *tb = tb_gen_code(cpu, item.pc, cs_base,
                                           flags, item.cflags);
        if (tb) {
            queue_pretranslate_successors(pending, scheduled_pcs, tb);
            jrra_pre_translate((void **)&tb, 1, cpu, flags, item.cflags);
        }
        mmap_unlock();
        if (!tb) {
            failed++;
            continue;
        }
        translated++;
        edge_targets++;
        g_hash_table_add(translated_pcs, (gpointer)(uintptr_t)item.pc);
    }
    uint64_t edge_offset = tb_offset +
        header.tb_count * sizeof(LatcDiskTb);
    uint64_t previous_count;
    do {
        previous_count = g_hash_table_size(translated_pcs);
        for (uint64_t i = 0; i < header.edge_count; i++) {
        LatcDiskEdge edge;
        if (read_cfg(&edge, sizeof(edge),
                     edge_offset + i * sizeof(edge))) {
            failed++;
            continue;
        }
        if (!edge.from || !edge.to ||
            edge.from > UINT64_MAX - load_bias ||
            edge.to > UINT64_MAX - load_bias) {
            continue;
        }
        uint64_t source_pc = edge.from + load_bias;
        uint64_t edge_pc = edge.to + load_bias;
        if (!g_hash_table_contains(translated_pcs,
                                  (gpointer)(uintptr_t)source_pc) ||
            !program_address(edge_pc) ||
            g_hash_table_contains(translated_pcs,
                                  (gpointer)(uintptr_t)edge_pc)) {
            continue;
        }
        target_ulong pc = edge_pc;
        mmap_lock();
        TranslationBlock *tb = tb_gen_code(cpu, pc, cs_base,
                                           flags, cflags);
        if (tb) {
            jrra_pre_translate((void **)&tb, 1, cpu, flags, cflags);
        }
        mmap_unlock();
        if (!tb) {
            failed++;
            continue;
        }
        translated++;
        edge_targets++;
        g_hash_table_add(translated_pcs, (gpointer)(uintptr_t)pc);
        }
    } while (g_hash_table_size(translated_pcs) != previous_count);
    if (getenv("LATC_COMPILE_TIMING")) {
        fprintf(stderr, "latc: compile timing tb_translate_ms=%llu\n",
                (unsigned long long)
                ((monotonic_ns() - pretranslate_started) / 1000000));
    }
    g_hash_table_destroy(translated_pcs);
    g_hash_table_destroy(scheduled_pcs);
    g_array_free(pending, TRUE);
    stat_cfg_tbs = header.tb_count;
    stat_selected = selected;
    stat_pretranslated = translated;
    stat_continuation_tbs = continuations;
    stat_edge_target_tbs = edge_targets;
    stat_failed = failed;
    stat_same_extent = same_extent;
    stat_shorter_extent = shorter_extent;
    stat_longer_extent = longer_extent;
    pretranslation_complete = true;
    write_stats();
}
