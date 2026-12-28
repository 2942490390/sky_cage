/*
 * sky_rebind.c - Mach-O 惰性符号表重绑定（仅 iOS/Mach 目标）
 *
 * 原理：遍历 _dyld_image_count() 得到的所有镜像，解析 LC_SYMTAB / LC_DYSYMTAB，
 *       在 __la_symbol_ptr / __nl_symbol_ptr / __got 中定位目标符号的间接指针并替换。
 *       不修改任何代码段，仅修改数据段指针。
 */
#include "sky_mach.h"
#include "sky_rebind.h"
#if SKY_HAS_APPLE_SDK
#  include <string.h>
#  include <sys/mman.h>
#endif

#if SKY_HAS_APPLE_SDK

typedef kern_return_t (*get_ports_fn)(mach_port_t, exception_mask_t, exception_mask_array_t,
                                      mach_msg_type_number_t *, exception_behavior_array_t,
                                      exception_flavor_array_t, mach_port_array_t);

static get_ports_fn g_orig_task_get = NULL;
static get_ports_fn g_orig_thread_get = NULL;
static int          g_rebound = 0;
static void       **g_task_slots[64];
static int          g_task_nslot = 0;
static void       **g_thread_slots[64];
static int          g_thread_nslot = 0;

static kern_return_t hooked_task_get_exception_ports(
    task_t task, exception_mask_t mask, exception_mask_array_t masks,
    mach_msg_type_number_t *maskCnt, exception_behavior_array_t behaviors,
    exception_flavor_array_t flavors, mach_port_array_t ports)
{
    if (!g_orig_task_get) return KERN_FAILURE;
    kern_return_t kr = g_orig_task_get(task, mask, masks, maskCnt, behaviors, flavors, ports);
    if (kr != KERN_SUCCESS || !masks) return kr;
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
    if (kr != KERN_SUCCESS || !masks) return kr;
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
    uintptr_t page = ((uintptr_t)slot) & ~(vm_page_size - 1);
    vm_protect(mach_task_self(), (vm_address_t)page, (mach_msg_size_t)vm_page_size,
               0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    *slot = value;
    return 1;
}

static void collect_symbols(void)
{
    uint32_t nimg = _dyld_image_count();
    for (uint32_t i = 0; i < nimg; i++) {
        const struct mach_header_64 *mh =
            (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);

        const struct symtab_command *symtab = NULL;
        const struct dysymtab_command *dysym = NULL;
        const struct segment_command_64 *linkedit = NULL;
        const struct load_command *lc = (const struct load_command *)(mh + 1);
        for (uint32_t j = 0; j < mh->ncmds; j++) {
            if (lc->cmd == LC_SYMTAB) symtab = (const struct symtab_command *)lc;
            else if (lc->cmd == LC_DYSYMTAB) dysym = (const struct dysymtab_command *)lc;
            else if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
                if (strcmp(sg->segname, "__LINKEDIT") == 0) linkedit = sg;
            }
            lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
        }
        if (!symtab || !dysym || !linkedit) continue;

        uintptr_t symoff = (uintptr_t)(uintptr_t)linkedit->vmaddr + slide + symtab->symoff - linkedit->fileoff;
        uintptr_t stroff = (uintptr_t)(uintptr_t)linkedit->vmaddr + slide + symtab->stroff - linkedit->fileoff;
        uintptr_t indiroff = (uintptr_t)(uintptr_t)linkedit->vmaddr + slide + dysym->indirectsymoff - linkedit->fileoff;
        const struct nlist_64 *nl = (const struct nlist_64 *)symoff;
        const char *strtab = (const char *)stroff;
        const uint32_t *indirect = (const uint32_t *)indiroff;

        lc = (const struct load_command *)(mh + 1);
        for (uint32_t j = 0; j < mh->ncmds; j++) {
            if (lc->cmd != LC_SEGMENT_64) {
                lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
                continue;
            }
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            const struct section_64 *sec = (const struct section_64 *)(sg + 1);
            for (uint32_t k = 0; k < sg->nsects; k++, sec++) {
                int is_ptr = (strcmp(sec->sectname, "__la_symbol_ptr") == 0 ||
                              strcmp(sec->sectname, "__nl_symbol_ptr") == 0 ||
                              strcmp(sec->sectname, "__got") == 0 ||
                              strcmp(sec->sectname, "__auth_got") == 0);
                if (!is_ptr) continue;
                uint32_t idx0 = sec->reserved1;
                if (idx0 >= dysym->nindirectsyms) continue;
                uintptr_t secaddr = (uintptr_t)sec->addr + slide;
                for (uint32_t e = 0; e < sec->size / 8; e++) {
                    uint32_t symidx = indirect[idx0 + e] & 0x7FFFFFFFu;
                    if (symidx >= symtab->nsyms) continue;
                    const char *name = strtab + nl[symidx].n_strx;
                    if (strcmp(name, "_task_get_exception_ports") == 0) {
                        if (!g_orig_task_get) g_orig_task_get = (get_ports_fn)(*(void **)(secaddr + e * 8));
                        if (g_task_nslot < 64) g_task_slots[g_task_nslot++] = (void **)(secaddr + e * 8);
                    } else if (strcmp(name, "_thread_get_exception_ports") == 0) {
                        if (!g_orig_thread_get) g_orig_thread_get = (get_ports_fn)(*(void **)(secaddr + e * 8));
                        if (g_thread_nslot < 64) g_thread_slots[g_thread_nslot++] = (void **)(secaddr + e * 8);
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
        collect_symbols();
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
