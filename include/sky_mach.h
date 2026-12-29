/*
 * sky_mach.h - 自包含 Mach / AArch64 调试 ABI 声明
 *
 * 两个正交条件：
 *   SKY_TARGET_APPLE  是否为 Apple 目标平台（clang -target *-apple-ios 会定义 __APPLE__）。
 *                     决定「是否编译运行期 Mach/UI 实现」。
 *   SKY_HAS_APPLE_SDK 是否可包含真实 Apple SDK 头文件（<mach/mach.h> 存在）。
 *                     仅决定「使用 SDK 头文件还是使用本文件内联的等价 ABI 声明」。
 *
 * 这样 Linux 交叉编译（无 SDK 但目标是 iOS）也能编出完整运行期逻辑的 Mach-O dylib。
 */
#ifndef SKY_MACH_H
#define SKY_MACH_H

#include <stdint.h>
#include <stddef.h>

#if defined(__APPLE__) || defined(__MACH__)
#  define SKY_TARGET_APPLE 1
#else
#  define SKY_TARGET_APPLE 0
#endif

#if SKY_TARGET_APPLE && __has_include(<mach/mach.h>)
#  define SKY_HAS_APPLE_SDK 1
#else
#  define SKY_HAS_APPLE_SDK 0
#endif

#if SKY_HAS_APPLE_SDK
#  include <mach/mach.h>
#  include <mach/mach_error.h>
#  include <mach/exception_types.h>
#  include <mach/arm/thread_status.h>
#  include <mach/thread_act.h>
#  include <mach/vm_map.h>
#  include <mach-o/dyld_images.h>
#  include <mach-o/loader.h>
#  include <mach-o/nlist.h>
#  include <dlfcn.h>
#  include <pthread.h>
#  include <unistd.h>
#  include <sys/stat.h>
#  include <sys/sysctl.h>
#  include <sys/mman.h>
#else
/* ------------------------------------------------------------------ 无 SDK：手写 XNU ABI 声明 */
typedef int32_t  kern_return_t;
typedef uint32_t mach_port_t;
typedef mach_port_t mach_port_name_t;
typedef mach_port_t task_t;
typedef mach_port_t thread_t;
typedef uint32_t mach_msg_bits_t;
typedef uint32_t mach_msg_size_t;
typedef uint32_t mach_msg_id_t;
typedef uint32_t mach_msg_type_number_t;
typedef uint32_t exception_type_t;
typedef uint32_t exception_mask_t;
typedef int32_t  exception_behavior_t;
typedef uint32_t thread_state_flavor_t;
typedef uint32_t *thread_state_t;
typedef int32_t  vm_prot_t;
typedef int      boolean_t;
typedef int      mach_port_right_t;
typedef uint32_t *exception_mask_array_t;
typedef int      *exception_behavior_array_t;
typedef int      *exception_flavor_array_t;
typedef mach_port_t *mach_port_array_t;
typedef task_t   vm_map_t;
typedef uintptr_t vm_address_t;
typedef uintptr_t vm_size_t;
typedef void    *pthread_t;

#define KERN_SUCCESS                 0
#define KERN_INVALID_ARGUMENT        4
#define KERN_FAILURE                 5
#define MACH_PORT_NULL               0
#define MACH_PORT_DEAD               0xffffffffu

#define MACH_PORT_RIGHT_RECEIVE      1
#define MACH_MSG_TYPE_MAKE_SEND      0x11
#define MACH_MSG_TYPE_MOVE_SEND      0x12
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 0x15
#define MACH_MSG_PORT_DESCRIPTOR     0

#define MACH_MSGH_BITS(remote, local) (((remote) & 0x1fu) | (((local) & 0x1fu) << 8))
#define MACH_MSGH_BITS_REMOTE(bits)   ((bits) & 0x1fu)
#define MACH_RCV_MSG                 0x00000002u
#define MACH_SEND_MSG                0x00000001u
#define MACH_RCV_TIMEOUT             0x00000100u
#define MACH_SEND_TIMEOUT            0x00000040u
#define MACH_MSG_SUCCESS             0

#define VM_PROT_NONE                 0
#define VM_PROT_READ                 1
#define VM_PROT_WRITE                2
#define VM_PROT_EXECUTE              4
#define VM_PROT_COPY                 0x10

#define EXC_BREAKPOINT               6
#define EXC_MASK_BREAKPOINT          (1u << EXC_BREAKPOINT)
#define EXCEPTION_DEFAULT            1
#define EXCEPTION_STATE              2
#define EXCEPTION_STATE_IDENTITY     3
#define THREAD_STATE_NONE            13
#define MACH_EXCEPTION_CODES         0x80000000u

#define ARM_THREAD_STATE64           6
#define ARM_DEBUG_STATE64            15

/* 与 XNU __darwin_arm_thread_state64 一致：272 bytes = 68 uint32_t */
typedef struct {
    uint64_t __x[29];
    uint64_t __fp;
    uint64_t __lr;
    uint64_t __sp;
    uint64_t __pc;
    uint32_t __cpsr;
    uint32_t __pad;
} arm_thread_state64_t;

/* 与 XNU __darwin_arm_debug_state64 一致：520 bytes = 130 uint32_t */
typedef struct {
    uint64_t __bvr[16];
    uint64_t __bcr[16];
    uint64_t __wvr[16];
    uint64_t __wcr[16];
    uint64_t __mdscr_el1;
} arm_debug_state64_t;

#define ARM_THREAD_STATE64_COUNT ((mach_msg_type_number_t)(sizeof(arm_thread_state64_t) / sizeof(uint32_t)))
#define ARM_DEBUG_STATE64_COUNT  ((mach_msg_type_number_t)(sizeof(arm_debug_state64_t) / sizeof(uint32_t)))

/* NDR_record_t 在 MIG 消息中为 8 字节紧凑布局 */
typedef struct __attribute__((packed)) {
    uint8_t mig_vers;
    uint8_t if_vers;
    uint8_t reserved1;
    uint8_t mig_encoding;
    uint8_t int_rep;
    uint8_t char_rep;
    uint8_t float_rep;
    uint8_t reserved2;
} sky_ndr_t;

/* ---- Mach-O 结构（供 dyld / 符号重绑定使用） ---- */
struct mach_header {
    uint32_t magic;
    int32_t  cputype;
    int32_t  cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
};
struct mach_header_64 {
    uint32_t magic;
    int32_t  cputype;
    int32_t  cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};
struct load_command { uint32_t cmd; uint32_t cmdsize; };
struct segment_command_64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char     segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    int32_t  maxprot;
    int32_t  initprot;
    uint32_t nsects;
    uint32_t flags;
};
struct section_64 {
    char     sectname[16];
    char     segname[16];
    uint64_t addr;
    uint64_t size;
    uint32_t offset;
    uint32_t align;
    uint32_t reloff;
    uint32_t nreloc;
    uint32_t flags;
    uint32_t reserved1;
    uint32_t reserved2;
    uint32_t reserved3;
};
struct symtab_command {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
};
struct dysymtab_command {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t ilocalsym;
    uint32_t nlocalsym;
    uint32_t iextdefsym;
    uint32_t nextdefsym;
    uint32_t iundefsym;
    uint32_t nundefsym;
    uint32_t tocoff;
    uint32_t ntoc;
    uint32_t modtaboff;
    uint32_t nmodtab;
    uint32_t extrefsymoff;
    uint32_t nextrefsyms;
    uint32_t indirectsymoff;
    uint32_t nindirectsyms;
    uint32_t extreloff;
    uint32_t nextrel;
    uint32_t locreloff;
    uint32_t nlocrel;
};
struct nlist_64 {
    uint32_t n_strx;
    uint8_t  n_type;
    uint8_t  n_sect;
    uint16_t n_desc;
    uint64_t n_value;
};

#define MH_MAGIC_64   0xfeedfacf
#define MH_EXECUTE    2
#define LC_SEGMENT_64 0x19
#define LC_SYMTAB     0x02
#define LC_DYSYMTAB   0x0b
#define INDIRECT_SYMBOL_LOCAL 0x80000000
#define INDIRECT_SYMBOL_ABS   0x40000000

/* ---- libc 补充声明（-nostdlib 交叉编译时使用） ---- */
struct timeval { long tv_sec; long tv_usec; };
extern int gettimeofday(struct timeval *, void *);

/* ---- Mach / dyld 函数 ---- */
extern task_t    mach_task_self(void);
extern kern_return_t mach_port_allocate(task_t, mach_port_right_t, mach_port_name_t *);
extern kern_return_t mach_port_insert_right(task_t, mach_port_name_t, mach_port_t, uint32_t);
extern int mach_msg(void *, uint32_t, mach_msg_size_t, mach_msg_size_t,
                    mach_port_t, uint32_t, uint32_t);
extern kern_return_t task_threads(task_t, thread_t **, mach_msg_type_number_t *);
extern kern_return_t thread_get_state(thread_t, thread_state_flavor_t, thread_state_t,
                                      mach_msg_type_number_t *);
extern kern_return_t thread_set_state(thread_t, thread_state_flavor_t, thread_state_t,
                                      mach_msg_type_number_t);
extern kern_return_t thread_suspend(thread_t);
extern kern_return_t thread_resume(thread_t);
extern kern_return_t task_set_exception_ports(task_t, exception_mask_t, mach_port_t,
                                              exception_behavior_t, thread_state_flavor_t);
extern kern_return_t task_get_exception_ports(task_t, exception_mask_t, exception_mask_array_t,
                                              mach_msg_type_number_t *, exception_behavior_array_t,
                                              exception_flavor_array_t, mach_port_array_t);
extern kern_return_t thread_get_exception_ports(thread_t, exception_mask_t, exception_mask_array_t,
                                                mach_msg_type_number_t *, exception_behavior_array_t,
                                                exception_flavor_array_t, mach_port_array_t);
extern kern_return_t vm_read_overwrite(vm_map_t, vm_address_t, mach_msg_size_t, vm_address_t,
                                       mach_msg_size_t *);
extern kern_return_t vm_write(vm_map_t, vm_address_t, vm_address_t, mach_msg_size_t);
extern kern_return_t vm_protect(vm_map_t, vm_address_t, mach_msg_size_t, boolean_t, vm_prot_t);
extern void vm_deallocate(vm_map_t, vm_address_t, vm_size_t);
extern vm_size_t vm_page_size;

extern pthread_t pthread_self(void);
extern int pthread_equal(pthread_t, pthread_t);
extern int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_detach(pthread_t);
extern uint32_t _dyld_image_count(void);
extern const struct mach_header *_dyld_get_image_header(uint32_t);
extern const char *_dyld_get_image_name(uint32_t);
extern intptr_t _dyld_get_image_vmaddr_slide(uint32_t);
extern int sysctlbyname(const char *, void *, size_t *, const void *, size_t);
#ifdef SKY_CROSS_IOS
struct stat {
    uint64_t st_dev; uint64_t st_ino; uint64_t st_nlink; uint32_t st_mode;
    uint32_t st_uid; uint32_t st_gid; uint64_t st_rdev; uint64_t st_size;
    uint64_t st_atime; uint64_t st_mtime; uint64_t st_ctime;
};
extern int stat(const char *, struct stat *);
#endif
#endif /* SKY_HAS_APPLE_SDK */

/* ------------------------------------------------------------------ 通用 Mach 消息布局 */
typedef struct {
    mach_msg_bits_t   msgh_bits;
    mach_msg_size_t   msgh_size;
    mach_port_t       msgh_remote_port;
    mach_port_t       msgh_local_port;
    mach_msg_id_t     msgh_id;
} sky_mach_msg_header_t;

/*
 * catch_mach_exception_raise (EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES) 请求：
 *   head(24) + body(4) + thread desc(12) + task desc(12) + NDR(8) ...
 * thread 端口名固定在 offset 0x20，不依赖 int64 code 的对齐方式。
 */
typedef struct {
    sky_mach_msg_header_t head;        /* 0x00 */
    uint32_t msgh_body_count;          /* 0x18 */
    uint32_t thread_desc_type;         /* 0x1C (pad1:24 | type:8) */
    uint32_t thread_port;              /* 0x20 */
    uint32_t thread_disp;              /* 0x24 */
    uint32_t task_desc_type;           /* 0x28 */
    uint32_t task_port;                /* 0x2C */
    uint32_t task_disp;                /* 0x30 */
    sky_ndr_t ndr;                     /* 0x34 */
    int32_t  exception;                /* 0x3C */
    uint32_t codeCnt;                  /* 0x40 */
    uint8_t  code[16];                 /* 0x44 (int64 code[2]) */
} sky_exc_request_t;

/* MIG 回复：__Reply__mach_exception_raise_t */
typedef struct {
    sky_mach_msg_header_t head;        /* 0x00 */
    sky_ndr_t ndr;                     /* 0x18 */
    kern_return_t retCode;             /* 0x20 */
} sky_exc_reply_t;

#define SKY_EXC_MSG_ID      2405       /* mach_exc subsystem 2405, routine 0 */
#define SKY_MIG_REPLY_ID    100

/* ------------------------------------------------------------------ AArch64 调试寄存器 */
/* DBGBCR<n>_EL0: E[0] | PMC[2:1] | BAS[6:3] | HMC[7] | SS[8] | LBN[12:9] ... */
#define SKY_BCR_EN          (1ULL << 0)
#define SKY_BCR_BAS_ALL     (0xFull << 3)
/* 0x1e5 为 iOS 用户态已验证值（LiveContainer / libspecter 同款：EL0 断点 + SS 语义） */
#define SKY_BCR_IOS_DEFAULT 0x1e5ULL
/* MDSCR_EL1 bit0 = SS (Hardware Single Step) */
#define SKY_MDSCR_SS        (1ULL << 0)

static inline uint64_t sky_state_pc(const arm_thread_state64_t *s) {
#if SKY_HAS_APPLE_SDK
    return (uint64_t)arm_thread_state64_get_pc(*s);
#else
    return s->__pc;
#endif
}
static inline void sky_state_set_pc(arm_thread_state64_t *s, uint64_t pc) {
#if SKY_HAS_APPLE_SDK
    arm_thread_state64_set_pc_fptr(*s, (void (*)(void))(uintptr_t)pc);
#else
    s->__pc = pc;
#endif
}
static inline uint64_t sky_state_sp(const arm_thread_state64_t *s) {
#if SKY_HAS_APPLE_SDK
    return (uint64_t)arm_thread_state64_get_sp(*s);
#else
    return s->__sp;
#endif
}

#endif /* SKY_MACH_H */
