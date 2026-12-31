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
#  include <mach/thread_info.h>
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
/* 以下必须与 XNU osfmk/mach/message.h 完全一致（16..22），写错会导致端口权限传递失败 */
#define MACH_MSG_TYPE_MOVE_RECEIVE   16
#define MACH_MSG_TYPE_MOVE_SEND      17
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 18
#define MACH_MSG_TYPE_COPY_SEND      19
#define MACH_MSG_TYPE_MAKE_SEND      20
#define MACH_MSG_TYPE_MAKE_SEND_ONCE 21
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
#define EXCEPTION_IDENTITY_PROTECTED 4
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

/* ---- 补充 libc 声明（-nostdlib 交叉编译时使用） ----
 * 注意 arm64 Darwin 的 struct timeval：tv_sec 为 8 字节，tv_usec 为 4 字节 + 4 字节对齐填充。
 * 之前写成两个 long 会读错 tv_usec 的高 32 位。 */
#ifdef SKY_CROSS_IOS
struct timeval { long tv_sec; int32_t tv_usec; int32_t _sky_pad; };
extern int gettimeofday(struct timeval *, void *);
extern int access(const char *, int);
#endif

/* ---- Mach / dyld 函数 ---- *
 * 关键：XNU 中 mach_task_self() 是宏，展开为全局变量 mach_task_self_（libSystem 导出数据符号）。
 * 不存在 _mach_task_self 函数，声明成函数会让 dyld 在加载期报 Symbol not found 直接崩溃。 */
extern mach_port_t mach_task_self_;
#ifndef mach_task_self
#define mach_task_self() mach_task_self_
#endif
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
extern kern_return_t thread_set_exception_ports(thread_t, exception_mask_t, mach_port_t,
                                                exception_behavior_t, thread_state_flavor_t);
extern kern_return_t thread_get_exception_ports(thread_t, exception_mask_t, exception_mask_array_t,
                                                mach_msg_type_number_t *, exception_behavior_array_t,
                                                exception_flavor_array_t, mach_port_array_t);
extern kern_return_t vm_read_overwrite(vm_map_t, vm_address_t, mach_msg_size_t, vm_address_t,
                                       mach_msg_size_t *);
extern kern_return_t vm_write(vm_map_t, vm_address_t, vm_address_t, mach_msg_size_t);
extern kern_return_t vm_protect(vm_map_t, vm_address_t, mach_msg_size_t, boolean_t, vm_prot_t);
extern kern_return_t vm_deallocate(vm_map_t, vm_address_t, vm_size_t);
extern kern_return_t mach_port_deallocate(task_t, mach_port_name_t);
extern kern_return_t mach_port_destroy(task_t, mach_port_name_t);
extern kern_return_t mach_port_mod_refs(task_t, mach_port_name_t, int, int);
extern thread_t      mach_thread_self(void);

extern pthread_t pthread_self(void);
extern int pthread_equal(pthread_t, pthread_t);
extern int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_detach(pthread_t);
extern int pthread_threadid_np(pthread_t, uint64_t *);
extern thread_t pthread_mach_thread_np(pthread_t);
extern kern_return_t thread_info(thread_t, int, int *, mach_msg_type_number_t *);
extern uint32_t _dyld_image_count(void);
extern const struct mach_header *_dyld_get_image_header(uint32_t);
extern const char *_dyld_get_image_name(uint32_t);
extern intptr_t _dyld_get_image_vmaddr_slide(uint32_t);
extern int sysctlbyname(const char *, void *, size_t *, const void *, size_t);
/* 注意：不声明 struct stat —— Linux 交叉编译下手写 Darwin stat 极易尺寸错误导致栈溢出，
 * 运行期改用 access()/fopen() 判断文件，彻底不调用 stat()。 */
#endif /* SKY_HAS_APPLE_SDK */

/* ---- 两种构建（交叉 / Apple SDK）共用的常量与结构 ---- */
/* arm64 iOS 页大小固定 16KB；不引用 vm_page_size 数据符号以减少动态依赖 */
#ifndef SKY_PAGE_SIZE
#define SKY_PAGE_SIZE 0x4000ULL
#endif
#ifndef THREAD_IDENTIFIER_INFO
#define THREAD_IDENTIFIER_INFO 4
#endif
/* 与 XNU struct thread_identifier_info 一致（24 字节） */
typedef struct {
    uint64_t thread_id;
    uint64_t thread_handle;
    uint64_t dispatch_qaddr;
} sky_thread_ident_info_t;

/* ------------------------------------------------------------------ 通用 Mach 消息布局 */
/* 与 XNU mach_msg_header_t 完全一致：24 字节（含 msgh_voucher_port） */
typedef struct {
    mach_msg_bits_t   msgh_bits;        /* 0x00 */
    mach_msg_size_t   msgh_size;        /* 0x04 */
    mach_port_t       msgh_remote_port; /* 0x08 */
    mach_port_t       msgh_local_port;  /* 0x0C */
    mach_port_t       msgh_voucher_port;/* 0x10 */
    mach_msg_id_t     msgh_id;          /* 0x14 */
} sky_mach_msg_header_t;                /* 0x18 */

/*
 * catch_mach_exception_raise (EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES) 请求，
 * 与 MIG 生成的 __Request__mach_exception_raise_t 完全一致：
 *   head(24) + body(4) + thread desc(12) + task desc(12) + NDR(8) + exception(4)
 *   + codeCnt(4) + pad(4) + int64_t code[2](16) = 88 字节。
 * mach_msg_port_descriptor_t 布局：name(4) + pad1(4) + pad2:16|disposition:8|type:8(4)
 */
typedef struct {
    uint32_t name;          /* port name */
    uint32_t pad1;
    uint32_t disp_type;     /* pad2:16 | disposition:8 | type:8 */
} sky_msg_port_desc_t;      /* 12 bytes */

typedef struct {
    sky_mach_msg_header_t head;     /* 0x00 */
    uint32_t              msgh_body_count; /* 0x18 */
    sky_msg_port_desc_t   thread;   /* 0x1C (name @ 0x1C) */
    sky_msg_port_desc_t   task;     /* 0x28 (name @ 0x28) */
    sky_ndr_t             ndr;      /* 0x34 */
    int32_t               exception;/* 0x3C */
    uint32_t              codeCnt;  /* 0x40 */
    uint32_t              pad0;     /* 0x44 */
    int64_t               code[2];  /* 0x48 */
} sky_exc_request_t;                /* 0x58 = 88 bytes */

/*
 * EXCEPTION_IDENTITY_PROTECTED 行为下的请求（mach_exception_raise_identity_protected）：
 *   head(24) + body(4) + task_id_token desc(12, name@0x1C) + NDR(8)
 *   + thread_id(8 @0x30) + exception(4 @0x38) + codeCnt(4 @0x3C) + code[2](16 @0x40) = 80 字节
 * 与默认行为不同：消息里没有 thread/task 端口，只有 thread_id，需要用 task_threads 反查线程端口。
 */
typedef struct {
    sky_mach_msg_header_t head;      /* 0x00 */
    uint32_t              body_count;/* 0x18 */
    sky_msg_port_desc_t   task_token;/* 0x1C */
    sky_ndr_t             ndr;       /* 0x28 */
    uint64_t              thread_id; /* 0x30 */
    int32_t               exception; /* 0x38 */
    uint32_t              codeCnt;   /* 0x3C */
    int64_t               code[2];   /* 0x40 */
} sky_exc_prot_req_t;                /* 0x50 = 80 bytes */

/* MIG 回复：__Reply__mach_exception_raise_t = head(24) + NDR(8) + retCode(4) */
typedef struct {
    sky_mach_msg_header_t head;     /* 0x00 */
    sky_ndr_t             ndr;      /* 0x18 */
    kern_return_t         retCode;  /* 0x20 */
} sky_exc_reply_t;                  /* 0x24 = 36 bytes */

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
