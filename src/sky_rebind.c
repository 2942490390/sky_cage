/*
 * sky_rebind.c - Mach-O 惰性符号表重绑定（仅 iOS/Mach 目标）
 *
 * 原理：遍历 _dyld_image_count() 得到的所有镜像，解析 LC_SYMTAB / LC_DYSYMTAB，
 *       在主可执行文件的 __la_symbol_ptr / __nl_symbol_ptr / __got 中定位目标符号
 *       的间接指针并替换（用于向反检测查询隐藏 EXC_MASK_BREAKPOINT）。
 *       不修改任何代码段，仅修改数据段指针。
 *
 * v1.3.55 安全加固（修复注入/运行期崩溃）：
 *   - 仅处理主可执行文件（MH_EXECUTE），不触碰系统库；
 *   - 跳过带 LC_DYLD_CHAINED_FIXUPS 的镜像（此时 reserved1/indirect table 语义
 *     不再是传统间接符号表，按其下标读取会越界读到垃圾符号名导致段错误）；
 *   - 跳过 __auth_got（arm64e 指针带 PAC 签名，写入裸指针会在调用时崩溃）；
 *   - 所有下标/字符串偏移严格边界校验，不再用 strcmp 读越界指针；
 *   - vm_protect 失败则不写入，避免向只读页写入触发 SIGSEGV；
 *   - 默认配置 ANTI_DETECT=0，仅在用户显式开启且站点已配置时才会执行。
 */
#include "sky_mach.h"
#include "sky_rebind.h"
#include "sky_libc.h"

#if SKY_TARGET_APPLE

#ifndef LC_DYLD_CHAINED_FIXUPS
#define LC_DYLD_CHAINED_FIXUPS 0x80000034
#endif

#define SKY_REBIND_SLOTS 64

typedef kern_return_t (*get_ports_fn)(mach_port_t, exception_mask_t, exception_mask_array_t,
                                      mach_msg_type_number_t *, exception_behavior_array_t,
                                      exception_flavor_array_t, mach_port_array_t);

static get_ports_fn g_orig_task_get = NULL;
static get_ports_fn g_orig_thread_get = NULL;
static int          g_rebound = 0;
static void       **g_task_slots[SKY_REBIND_SLOTS];
static int          g_task_nslot = 0;
static void       **g_thread_slots[SKY_REBIND_SLOTS];
static int          g_thread_nslot = 0;

static kern_return_t hooked_task_get_exception_ports(
    task_t task, exception_mask_t mask, exception_mask_array_t masks,
    mach_msg_type_number_t *maskCnt, exception_behavior_array_t behaviors,
    exception_flavor_array_t flavors, mach_port_array_t ports)
{
    if (!g_orig_task_get) return KERN_FAILURE;
    kern_return_t kr = g_orig_task_get(task, mask, masks, maskCnt, behaviors, flavors, ports);
    if (kr != KERN_SUCCESS || !masks || !maskCnt) return kr;
    for (mach_msg_type_number_t i = 0; i < *maskCnt; i++) {
        if (masks[i] & EXC_MASK_BREAKPOINT) {
            masks[i] &= ~EXC_MASK_BREAKPOINT;
            if (ports) ports[i] = MACH_PORT_NULL;
            if (behaviors) behaviors[i] = EXCEPTION_DEFAULT;
            if (flavors) flavors[i] = THREAD_STATE_NONE;
        }
    }
    return kr;
}

static kern_return_t hooked_thread_get_exception_ports(
    thread_t thread, exception_mask_t mask, exception_mask_array_t masks,
    mach_msg_type_number_t *maskCnt, exception_behavior_array_t behaviors,
    exception_flavor_array_t flavors, mach_port_array_t ports)
{
    if (!g_orig_thread_get) return KERN_FAILURE;
    kern_return_t kr = g_orig_thread_get(thread, mask, masks, maskCnt, behaviors, flavors, ports);
    if (kr != KERN_SUCCESS || !masks || !maskCnt) return kr;
    for (mach_msg_type_number_t i = 0; i < *maskCnt; i++) {
        if (masks[i] & EXC_MASK_BREAKPOINT) {
            masks[i] &= ~EXC_MASK_BREAKPOINT;
            if (ports) ports[i] = MACH_PORT_NULL;
            if (behaviors) behaviors[i] = EXCEPTION_DEFAULT;
            if (flavors) flavors[i] = THREAD_STATE_NONE;
        }
    }
    return kr;
}

static int set_slot(void **slot, void *value)
{
    if (!slot) return 0;
    uintptr_t page = ((uintptr_t)slot) & ~(uintptr_t)(SKY_PAGE_SIZE - 1);
    if (vm_protect(mach_task_self(), (vm_address_t)page, (mach_msg_size_t)SKY_PAGE_SIZE,
                   0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        return 0;
    }
    *slot = value;
    return 1;
}

/* 边界内安全比较 C 字符串：off 必须落在 strtab 的 [0, strsize) 内且完整包含 NUL */
static int name_eq(const char *strtab, uint32_t strsize, uint32_t off, const char *want)
{
    if (!strtab || off >= strsize) return 0;
    size_t wl = strlen(want) + 1;
    if ((uint64_t)off + wl > (uint64_t)strsize) return 0;
    for (size_t i = 0; i < wl; i++) {
        if (strtab[off + i] != want[i]) return 0;
    }
    return 1;
}

static void collect_symbols(void)
{
    uint32_t nimg = _dyld_image_count();
    for (uint32_t i = 0; i < nimg; i++) {
        const struct mach_header_64 *mh =
            (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        if (mh->filetype != MH_EXECUTE) continue;   /* 仅主程序，不碰系统库 */
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);

        const struct symtab_command *symtab = NULL;
        const struct dysymtab_command *dysym = NULL;
        const struct segment_command_64 *linkedit = NULL;
        int has_chained = 0;
        const struct load_command *lc = (const struct load_command *)(mh + 1);
        for (uint32_t j = 0; j < mh->ncmds; j++) {
            if (lc->cmdsize < 8) break;
            if (lc->cmd == LC_SYMTAB) symtab = (const struct symtab_command *)lc;
            else if (lc->cmd == LC_DYSYMTAB) dysym = (const struct dysymtab_command *)lc;
            else if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
                if (strcmp(sg->segname, "__LINKEDIT") == 0) linkedit = sg;
            } else if (lc->cmd == LC_DYLD_CHAINED_FIXUPS) {
                has_chained = 1;
            }
            lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
        }
        if (has_chained) continue;          /* 新格式：间接符号表下标语义不同，直接跳过 */
        if (!symtab || !dysym || !linkedit) continue;
        if (symtab->nsyms == 0 || symtab->strsize == 0 || dysym->nindirectsyms == 0) continue;

        uintptr_t symoff = (uintptr_t)linkedit->vmaddr + (uintptr_t)slide +
                           symtab->symoff - linkedit->fileoff;
        uintptr_t stroff = (uintptr_t)linkedit->vmaddr + (uintptr_t)slide +
                           symtab->stroff - linkedit->fileoff;
        uintptr_t indiroff = (uintptr_t)linkedit->vmaddr + (uintptr_t)slide +
                             dysym->indirectsymoff - linkedit->fileoff;
        const struct nlist_64 *nl = (const struct nlist_64 *)symoff;
        const char *strtab = (const char *)stroff;
        const uint32_t *indirect = (const uint32_t *)indiroff;

        lc = (const struct load_command *)(mh + 1);
        for (uint32_t j = 0; j < mh->ncmds; j++) {
            if (lc->cmdsize < 8) break;
            if (lc->cmd != LC_SEGMENT_64) {
                lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
                continue;
            }
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            const struct section_64 *sec = (const struct section_64 *)(sg + 1);
            for (uint32_t k = 0; k < sg->nsects; k++, sec++) {
                /* 不处理 __auth_got：arm64e PAC 签名指针，替换为裸函数指针会在调用时崩 */
                int is_ptr = (strcmp(sec->sectname, "__la_symbol_ptr") == 0 ||
                              strcmp(sec->sectname, "__nl_symbol_ptr") == 0 ||
                              strcmp(sec->sectname, "__got") == 0);
                if (!is_ptr) continue;
                uint32_t idx0 = sec->reserved1;
                uint32_t nents = (uint32_t)(sec->size / 8);
                if (idx0 >= dysym->nindirectsyms) continue;
                uintptr_t secaddr = (uintptr_t)sec->addr + slide;
                for (uint32_t e = 0; e < nents; e++) {
                    uint32_t ii = idx0 + e;
                    if (ii >= dysym->nindirectsyms) break;
                    uint32_t raw = indirect[ii];
                    if (raw & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) continue;
                    uint32_t symidx = raw;
                    if (symidx >= symtab->nsyms) continue;
                    uint32_t strx = nl[symidx].n_strx;
                    void **slot = (void **)(secaddr + (uintptr_t)e * 8);
                    if (name_eq(strtab, symtab->strsize, strx, "_task_get_exception_ports")) {
                        if (!g_orig_task_get) g_orig_task_get = (get_ports_fn)(*slot);
                        if (g_task_nslot < SKY_REBIND_SLOTS) g_task_slots[g_task_nslot++] = slot;
                    } else if (name_eq(strtab, symtab->strsize, strx, "_thread_get_exception_ports")) {
                        if (!g_orig_thread_get) g_orig_thread_get = (get_ports_fn)(*slot);
                        if (g_thread_nslot < SKY_REBIND_SLOTS) g_thread_slots[g_thread_nslot++] = slot;
                    }
                }
            }
            lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
        }
    }
}

int sky_rebind_exception_ports(int enable)
{
    if (!g_rebound) {
        if (enable) collect_symbols();
        if (!g_orig_task_get && !g_orig_thread_get) return 0;
        g_rebound = 1;
    }
    void *task_fn = enable ? (void *)hooked_task_get_exception_ports : (void *)g_orig_task_get;
    void *thread_fn = enable ? (void *)hooked_thread_get_exception_ports : (void *)g_orig_thread_get;
    for (int i = 0; i < g_task_nslot; i++) set_slot(g_task_slots[i], task_fn);
    for (int i = 0; i < g_thread_nslot; i++) set_slot(g_thread_slots[i], thread_fn);
    return 1;
}

#else

int sky_rebind_exception_ports(int enable) { (void)enable; return 0; }

#endif
