/* Plan conditional fallthrough chains, check relocation reachability and
 * move code and PC maps together. Included by module-pack.c. */

#define FALLTHROUGH_COLD_WORDS 16
#define LA_NOP 0x03400000u

typedef struct FallthroughLayout {
    uint64_t entry;
    uint64_t hot_end;
    uint64_t cold_begin;
    uint64_t cold_end;
    uint64_t cold_entry;
    int fall_relocation;
    int taken_target;
    uint32_t condition;
    uint32_t branch_word;
    bool clear_taken_flags;
    bool joins_next;
} FallthroughLayout;

static bool has_direct_exit(const ModulePack *pack,
                            const LatNativeRelocationV1 *rel, int target,
                            bool allow_leading_nop)
{
    uint32_t words[2];
    memcpy(words, pack->code + rel->code_offset, sizeof(words));
    if (patch_tb_target_pair(words, rel->code_offset,
                             pack->tbs[target].code_offset, rel->reserved)) {
        return false;
    }
    return (words[0] >> 26 == 0x14 && words[1] == LA_NOP) ||
        (allow_leading_nop && words[0] == LA_NOP && words[1] >> 26 == 0x14);
}

static bool plan_fallthrough(const ModulePack *pack, int owner,
                             const LatNativeTbV1 *next,
                             const int *first_rel, const int *next_rel,
                             FallthroughLayout *layout)
{
    const LatNativeTbV1 *tb = &pack->tbs[owner];
    uint64_t begin = tb->code_offset;
    uint64_t end = begin + tb->code_size;
    if (!tb->conditional_exit_offset || tb->indirect_exit_offset ||
        tb->eflags_stub_offset[0] || tb->eflags_stub_offset[1] ||
        tb->flags != (LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL) ||
        tb->flags != next->flags || next->code_offset - end > 64 ||
        !pack->supported[owner] || !pack->supported[next - pack->tbs]) {
        return false;
    }

    int fall = -1, taken = -1;
    for (int i = first_rel[owner]; i >= 0; i = next_rel[i]) {
        const LatNativeRelocationV1 *rel = &pack->relocations[i];
        if (rel->kind != LAT_NATIVE_RELOC_TB_TARGET || rel->slots != 2) {
            continue;
        }
        if (rel->reserved == LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0 &&
            pack->relocation_patch_targets[i] == next - pack->tbs) {
            if (fall >= 0) {
                return false;
            }
            fall = i;
        } else if (rel->reserved == LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1) {
            if (taken >= 0) {
                return false;
            }
            taken = i;
        }
    }
    if (fall < 0 || taken < 0) {
        return false;
    }

    int target = pack->relocation_patch_targets[taken];
    bool taken_fallback = target < 0 && pack->fallback_relocations[taken] &&
        !g_getenv("LATC_DIAG_SKIP_TAKEN_FALLBACK");
    if (!taken_fallback &&
        (target < 0 || !pack->supported[target] ||
         pack->tbs[target].flags != tb->flags)) {
        return false;
    }
    const LatNativeRelocationV1 *fall_exit = &pack->relocations[fall];
    const LatNativeRelocationV1 *taken_exit = &pack->relocations[taken];
    uint64_t condition = begin + tb->conditional_exit_offset - 1;
    const uint32_t *words = (const void *)pack->code;
    uint32_t branch = words[condition / 4];
    uint64_t cold_begin;
    if (!lat_native_is_conditional_branch(branch) ||
        condition + 4 > fall_exit->code_offset ||
        fall_exit->code_offset + 8 > taken_exit->code_offset ||
        taken_exit->code_offset + 8 > end ||
        !lat_native_decode_local_branch_target(&branch, 1, condition,
            pack->header->code_size, &cold_begin) ||
        cold_begin < fall_exit->code_offset + 8 ||
        cold_begin > taken_exit->code_offset ||
        !has_direct_exit(pack, fall_exit, (int)(next - pack->tbs), true) ||
        (!taken_fallback && !has_direct_exit(pack, taken_exit, target, false))) {
        return false;
    }

    bool fall_flags_dead = next->optimization_flags & LAT_NATIVE_TB_ENTRY_FLAGS_DEAD;
    bool taken_flags_dead = !taken_fallback &&
        (pack->tbs[target].optimization_flags & LAT_NATIVE_TB_ENTRY_FLAGS_DEAD);
    uint64_t hot_end = condition + 4;
    uint64_t fall_flags = tb->eflags_offset[0] ?
        begin + tb->eflags_offset[0] - 1 : 0;
    uint64_t taken_flags = tb->eflags_offset[1] ?
        begin + tb->eflags_offset[1] - 1 : 0;
    if ((fall_flags && (fall_flags < hot_end || fall_flags >= fall_exit->code_offset)) ||
        (taken_flags && (taken_flags < cold_begin || taken_flags >= taken_exit->code_offset))) {
        return false;
    }
    for (uint64_t pc = hot_end; pc < fall_exit->code_offset; pc += 4) {
        if (words[pc / 4] != LA_NOP) {
            if (pc != fall_flags || words[pc / 4] != tb->eflags_instruction) {
                return false;
            }
            if (!fall_flags_dead) {
                hot_end = pc + 4;
            }
        }
    }
    bool have_taken_flags = false;
    for (uint64_t pc = cold_begin; pc < taken_exit->code_offset; pc += 4) {
        if (words[pc / 4] != LA_NOP) {
            if (pc != taken_flags || words[pc / 4] != tb->eflags_instruction) {
                return false;
            }
            have_taken_flags = true;
        }
    }
    uint64_t cold_end = taken_exit->code_offset + 8;
    uint64_t entry = next->code_offset - (hot_end - begin);
    if (entry <= begin || cold_end - cold_begin > entry - begin ||
        cold_end - cold_begin > FALLTHROUGH_COLD_WORDS * 4) {
        return false;
    }

    /* Every other patch must be wholly within the retained hot instructions.
     * The reference audit rejects unrecorded cross-TU code/data references.
     * Internal branches here must stay inside the uniformly moved hot slice. */
    uint64_t pc = begin;
    for (int i = first_rel[owner]; i >= 0; i = next_rel[i]) {
        const LatNativeRelocationV1 *rel = &pack->relocations[i];
        if (i == fall || i == taken) {
            continue;
        }
        if (rel->code_offset + rel->slots * 4 > condition ||
            rel->kind == LAT_NATIVE_RELOC_JRRA_TARGET) {
            return false;
        }
    }
    int index = first_rel[owner];
    while (pc < condition) {
        if (index >= 0 && pc == pack->relocations[index].code_offset) {
            pc += pack->relocations[index].slots * 4;
            index = next_rel[index];
            continue;
        }
        uint32_t word = words[pc / 4];
        uint32_t opcode = word >> 26;
        if (opcode >= 0x10 && opcode <= 0x1b) {
            uint64_t destination;
            if (opcode == 0x15 || (word & 0xfc000200u) == 0x48000200u ||
                !lat_native_decode_local_branch_target(&word, 1, pc,
                    pack->header->code_size, &destination) ||
                destination < begin || destination >= hot_end) {
                return false;
            }
        } else if ((word & 0xfe000000u) >= 0x18000000u &&
                   (word & 0xfe000000u) <= 0x1e000000u) {
            return false;
        }
        pc += 4;
    }

    *layout = (FallthroughLayout) {
        .entry = entry, .hot_end = hot_end,
        .cold_begin = cold_begin, .cold_end = cold_end, .cold_entry = begin,
        .fall_relocation = fall,
        .taken_target = !have_taken_flags || taken_flags_dead ? target : -1,
        .condition = (uint32_t)(condition - begin),
        .clear_taken_flags = have_taken_flags && taken_flags_dead,
    };
    return true;
}

static void join_fallthrough_chain(const ModulePack *pack, guint first,
                                   guint end, FallthroughLayout *layouts)
{
    const LatNativeTbV1 *destination = g_array_index(
        pack->code_order, const LatNativeTbV1 *, end);
    uint64_t entry = destination->code_offset;
    for (guint i = end; i-- > first; ) {
        const LatNativeTbV1 *tb = g_array_index(
            pack->code_order, const LatNativeTbV1 *, i);
        FallthroughLayout *layout = &layouts[tb - pack->tbs];
        entry -= layout->hot_end - tb->code_offset;
        layout->entry = entry;
        layout->joins_next = i + 1 < end;
    }

    const LatNativeTbV1 *head = g_array_index(
        pack->code_order, const LatNativeTbV1 *, first);
    uint64_t stub = head->code_offset;
    for (guint i = first; i < end; i++) {
        const LatNativeTbV1 *tb = g_array_index(
            pack->code_order, const LatNativeTbV1 *, i);
        FallthroughLayout *layout = &layouts[tb - pack->tbs];
        layout->cold_entry = stub;
        stub += layout->cold_end - layout->cold_begin;
    }
    /* Each accepted block has enough space before its hot slice for its
     * own stub. Packing all those stubs at the start retains that space. */
    g_assert(stub <= entry);
}

static uint64_t fallthrough_patch_offset(const LatNativeTbV1 *tb,
                                         const FallthroughLayout *layout,
                                         uint64_t offset)
{
    return offset < layout->hot_end ?
        layout->entry + offset - tb->code_offset :
        layout->cold_entry + offset - layout->cold_begin;
}

static bool fallthrough_relocations_fit(const ModulePack *pack,
                                        const ModulePack *trial,
                                        const FallthroughLayout *layouts)
{
    for (uint64_t i = 0; i < pack->header->relocation_count; i++) {
        int owner = pack->relocation_owners[i];
        if (!pack->supported[owner]) {
            continue;
        }
        LatNativeRelocationV1 rel = pack->relocations[i];
        const FallthroughLayout *layout = &layouts[owner];
        if (layout->entry && (int)i == layout->fall_relocation) {
            continue;
        }
        uint64_t old = rel.code_offset;
        if (layout->entry) {
            rel.code_offset = fallthrough_patch_offset(&pack->tbs[owner], layout, old);
        }
        int target = rel.kind == LAT_NATIVE_RELOC_TB_TARGET ?
            pack->relocation_patch_targets[i] : pack->relocation_targets[i];
        if (rel.code_offset == old && (target < 0 || !layouts[target].entry)) {
            continue;
        }
        uint32_t words[4] = {0};
        memcpy(words, pack->code + old, rel.slots * 4);
        int linked_tb;
        if (encode_relocation(trial, &rel, words, i, &linked_tb)) {
            return false;
        }
    }
    return true;
}

static void append_fallthrough_map(GArray *maps, GArray *owners,
                                  LatNativePcMapV2 map, int owner,
                                  uint64_t begin, uint64_t end, uint64_t offset)
{
    uint64_t first = MAX(map.host_offset_begin, begin);
    uint64_t last = MIN(map.host_offset_end, end);
    if (first < last) {
        map.host_offset_begin = offset + first - begin;
        map.host_offset_end = offset + last - begin;
        g_array_append_val(maps, map);
        g_array_append_val(owners, owner);
    }
}

static void move_fallthrough_code(ModulePack *pack,
                                  const FallthroughLayout *layouts)
{
    uint32_t *code = (void *)pack->code;
    g_autofree uint8_t *cold = NULL;
    size_t cold_capacity = 0;
    for (guint i = 0; i < pack->code_order->len; ) {
        const LatNativeTbV1 *head = g_array_index(pack->code_order,
                                                   const LatNativeTbV1 *, i);
        const FallthroughLayout *first = &layouts[head - pack->tbs];
        if (!first->entry) {
            i++;
            continue;
        }
        guint end = i + 1;
        const FallthroughLayout *last = first;
        while (last->joins_next) {
            const LatNativeTbV1 *tb = g_array_index(
                pack->code_order, const LatNativeTbV1 *, end++);
            last = &layouts[tb - pack->tbs];
        }
        size_t cold_size = last->cold_entry - head->code_offset +
            last->cold_end - last->cold_begin;
        if (cold_size > cold_capacity) {
            cold_capacity = cold_size;
            cold = g_renew(uint8_t, cold, cold_capacity);
        }

        /* The hot slices move toward higher addresses. Copy the later
         * slice first, and save each stub before its old code is moved. */
        for (guint j = end; j-- > i; ) {
            const LatNativeTbV1 *tb = g_array_index(pack->code_order,
                                                    const LatNativeTbV1 *, j);
            const FallthroughLayout *layout = &layouts[tb - pack->tbs];
            uint8_t *scratch = cold + (layout->cold_entry - head->code_offset);
            memcpy(scratch, pack->code + layout->cold_begin,
                   layout->cold_end - layout->cold_begin);
            if (layout->clear_taken_flags) {
                uint64_t site = tb->code_offset + tb->eflags_offset[1] - 1;
                uint32_t nop = LA_NOP;
                memcpy(scratch + (site - layout->cold_begin), &nop, sizeof(nop));
            }
            memmove(pack->code + layout->entry, pack->code + tb->code_offset,
                    layout->hot_end - tb->code_offset);
        }
        memset(pack->code + head->code_offset, 0,
               first->entry - head->code_offset);
        for (guint j = i; j < end; j++) {
            const LatNativeTbV1 *tb = g_array_index(pack->code_order,
                                                    const LatNativeTbV1 *, j);
            const FallthroughLayout *layout = &layouts[tb - pack->tbs];
            memcpy(pack->code + layout->cold_entry,
                   cold + (layout->cold_entry - head->code_offset),
                   layout->cold_end - layout->cold_begin);
            code[(layout->entry + layout->condition) / 4] = layout->branch_word;
        }
        i = end;
    }
}

static void apply_fallthrough_layout(ModulePack *pack,
                                     LatNativeImageHeaderV2 *header,
                                     const FallthroughLayout *layouts,
                                     const LatNativeTbV1 *new_tbs,
                                     const int *first_rel, const int *next_rel)
{
    move_fallthrough_code(pack, layouts);
    for (uint64_t i = 0; i < header->tb_count; i++) {
        const FallthroughLayout *layout = &layouts[i];
        const LatNativeTbV1 *tb = &pack->tbs[i];
        if (!layout->entry) {
            continue;
        }
        for (int r = first_rel[i]; r >= 0; r = next_rel[r]) {
            LatNativeRelocationV1 *rel = &pack->relocations[r];
            if (r == layout->fall_relocation) {
                pack->relocation_owners[r] = -1;
            } else {
                rel->code_offset = fallthrough_patch_offset(tb, layout,
                                                            rel->code_offset);
            }
        }
    }

    GArray *maps = g_array_sized_new(FALSE, FALSE, sizeof(LatNativePcMapV2),
                                     header->pc_map_count);
    GArray *owners = g_array_sized_new(FALSE, FALSE, sizeof(int),
                                       header->pc_map_count);
    for (uint64_t i = 0; i < header->pc_map_count; i++) {
        LatNativePcMapV2 map = pack->pc_maps[i];
        int owner = pack->pc_map_owners[i];
        if (owner < 0 || !layouts[owner].entry) {
            g_array_append_val(maps, map);
            g_array_append_val(owners, owner);
            continue;
        }
        const FallthroughLayout *layout = &layouts[owner];
        uint64_t begin = pack->tbs[owner].code_offset;
        append_fallthrough_map(maps, owners, map, owner,
                              begin, layout->hot_end, layout->entry);
        /* The moved stub stays in the module-wide PC map, outside the TB's
         * entry range. Signal recovery can reach it only through this TB. */
        append_fallthrough_map(maps, owners, map, -1,
                              layout->cold_begin, layout->cold_end,
                              layout->cold_entry);
    }
    g_free(pack->pc_maps);
    g_free(pack->pc_map_owners);
    header->pc_map_count = maps->len;
    pack->pc_maps = (void *)g_array_free(maps, FALSE);
    pack->pc_map_owners = (void *)g_array_free(owners, FALSE);
    memcpy(pack->tbs, new_tbs, header->tb_count * sizeof(*new_tbs));
    /* The TB order is unchanged. Table emission sorts the PC maps by host code. */
    pack->profiled_layout = true;
}

static void layout_conditional_fallthrough(ModulePack *pack,
                                            LatNativeImageHeaderV2 *header,
                                            const void *image, size_t image_size)
{
    if (!image_size || pack->runtime_prefix ||
        !header->tu_count || header->tu_count != header->tb_count ||
        header->tb_count > G_MAXINT || header->relocation_count > G_MAXINT ||
        header->pc_map_count > G_MAXUINT - header->tb_count ||
        header->flags & LAT_NATIVE_IMAGE_PIE) {
        return;
    }

    const LatNativeImageHeaderV2 *original = image;
    const uint8_t *bytes = image;
    const LatNativeTbV1 *tbs = (const void *)(bytes + original->tb_table_offset);
    const LatNativeTuV1 *tus = (const void *)(bytes + original->tu_table_offset);
    g_autofree bool *seen = g_new0(bool, header->tu_count);
    for (uint64_t i = 0; i < header->tb_count; i++) {
        const LatNativeTbV1 *tb = &tbs[i];
        const LatNativeTuV1 *tu = &tus[tb->tu_index];
        if (seen[tb->tu_index] || tb->code_offset != tu->code_offset ||
            tb->code_offset + tb->code_size != tu->search_offset) {
            return;
        }
        seen[tb->tu_index] = true;
    }
    g_autofree int *first = g_new(int, header->tb_count);
    g_autofree int *next_rel = g_new(int, header->relocation_count);
    memset(first, -1, header->tb_count * sizeof(*first));
    /* Index the windows in code order within each TB. The audit below
     * rejects overlapping or unowned code references before applying moves. */
    for (uint64_t i = header->relocation_count; i-- > 0;) {
        int owner = pack->relocation_owners[i];
        const LatNativeRelocationV1 *rel = &pack->relocations[i];
        if (owner < 0 || rel->kind == LAT_NATIVE_RELOC_IMAGE_DATA ||
            (first[owner] >= 0 && rel->code_offset + rel->slots * 4 >
             pack->relocations[first[owner]].code_offset)) {
            return;
        }
        next_rel[i] = first[owner];
        first[owner] = (int)i;
    }

    g_autofree FallthroughLayout *layouts = g_new0(FallthroughLayout, header->tb_count);
    const bool allow_longer = !g_getenv("LATC_DIAG_LIMIT_FALLTHROUGH_PAIR");
    size_t count = 0;
    guint longest = 0;
    for (guint i = 0; i + 1 < pack->code_order->len; i++) {
        const LatNativeTbV1 *tb = g_array_index(
            pack->code_order, const LatNativeTbV1 *, i);
        if (i) {
            const LatNativeTbV1 *prev = g_array_index(pack->code_order,
                                                     const LatNativeTbV1 *, i - 1);
            if (prev->code_offset + prev->code_size == tb->code_offset &&
                (prev->code_size < 4 ||
                 instruction_falls_through(((const uint32_t *)pack->code)[tb->code_offset / 4 - 1]))) {
                continue;
            }
        }

        guint end = i;
        while (end + 1 < pack->code_order->len) {
            const LatNativeTbV1 *current = g_array_index(
                pack->code_order, const LatNativeTbV1 *, end);
            const LatNativeTbV1 *next = g_array_index(
                pack->code_order, const LatNativeTbV1 *, end + 1);
            /* Every conditional jump can reach its own cold stub within
             * the packed chain's smallest branch displacement range. */
            if (end > i && ((!allow_longer && end - i >= 2) ||
                            next->code_offset - tb->code_offset > (1u << 17))) {
                break;
            }
            int owner = current - pack->tbs;
            if (!plan_fallthrough(pack, owner, next, first, next_rel,
                                  &layouts[owner])) {
                break;
            }
            end++;
        }
        if (end > i) {
            join_fallthrough_chain(pack, i, end, layouts);
            count += end - i;
            longest = MAX(longest, end - i);
            i = end; /* The final destination retains its original entry. */
        }
    }
    LatNativeTuReferenceAudit audit;
    if (!count || lat_native_tu_audit_references(image, image_size,
                                                &audit, NULL, 0) ||
        audit.local_addresses) {
        return;
    }

    g_autofree LatNativeTbV1 *new_tbs = g_memdup2(pack->tbs,
        header->tb_count * sizeof(*pack->tbs));
    for (uint64_t i = 0; i < header->tb_count; i++) {
        if (layouts[i].entry) {
            new_tbs[i].code_offset = layouts[i].entry;
            new_tbs[i].code_size = layouts[i].hot_end - pack->tbs[i].code_offset;
            new_tbs[i].conditional_exit_offset = 0;
            memset(new_tbs[i].eflags_offset, 0, sizeof(new_tbs[i].eflags_offset));
        }
    }
    for (uint64_t i = 0; i < header->tb_count; i++) {
        FallthroughLayout *layout = &layouts[i];
        if (!layout->entry) {
            continue;
        }
        uint64_t begin = pack->tbs[i].code_offset;
        uint64_t site = layout->entry + layout->condition;
        uint32_t branch = ((const uint32_t *)pack->code)[(begin + layout->condition) / 4];
        int target = layout->taken_target;
        if ((target < 0 || patch_branch(&branch, site, new_tbs[target].code_offset)) &&
            patch_branch(&branch, site, layout->cold_entry)) {
            return;
        }
        layout->branch_word = branch;
    }
    ModulePack trial = *pack;
    trial.tbs = new_tbs;
    if (!fallthrough_relocations_fit(pack, &trial, layouts)) {
        return;
    }
    apply_fallthrough_layout(pack, header, layouts, new_tbs, first, next_rel);
    if (g_getenv("LATC_COMPILE_TIMING")) {
        fprintf(stderr, "latc: conditional fallthroughs=%zu\n", count);
        fprintf(stderr, "latc: longest conditional fallthrough chain=%u\n",
                longest);
    }
}
