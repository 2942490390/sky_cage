/*
 * sky_hwbrk.h - ARM64 硬件断点 + Mach 异常引擎
 *
 * 与 PC 版「DR0 + VEH」严格对等：
 *   DR0 / SetThreadContext        -> BVR[n] / BCR[n] / ARM_DEBUG_STATE64
 *   VEH / EXCEPTION_SINGLE_STEP   -> task exception port / EXC_BREAKPOINT
 *   CONTEXT->Rcx / Rdx            -> arm_thread_state64_t.__x[OBJ_REG] / [MTX_REG]
 *   EFlags |= 0x10000 (RF)        -> 临时清 BCR.EN + MDSCR_EL1.SS 单步越过原指令后重新武装
 *
 * 纯逻辑入口 sky_handle_breakpoint() 不依赖 Mach，可在 Linux 宿主单元测试中直接驱动。
 */
#ifndef SKY_HWBRK_H
#define SKY_HWBRK_H

#include <stddef.h>
#include "sky_config.h"
#include "sky_matrix.h"

typedef struct {
    uint64_t x[29];
    uint64_t fp, lr, sp, pc;
    uint32_t cpsr;
    uint32_t thread_port;
    int32_t  exception;
} SkyRegs;

typedef int (*sky_mem_read_fn)(uintptr_t addr, void *out, size_t len);
typedef int (*sky_mem_write_fn)(uintptr_t addr, const void *in, size_t len);

typedef struct {
    SkyCfg       *cfg;
    SkyState     *state;
    SkyMatrixCtx  mctx;
    uint64_t      site_addr;
    uint64_t      image_base;
    sky_mem_read_fn  mem_read;
    sky_mem_write_fn mem_write;
} SkyHookEnv;

/* 纯核心：返回 1 表示已处理且需要单步越过原指令；0 表示放行 */
int  sky_handle_breakpoint(SkyHookEnv *env, const SkyRegs *regs, int *reason);

/* 运行期（仅 iOS/Mach 目标有效） */
#if SKY_TARGET_APPLE
int      sky_hwbrk_start(SkyHookEnv *env);
const char *sky_hwbrk_diag(void);
void       sky_engine_kick(void);
void     sky_hwbrk_stop(void);
int      sky_hwbrk_arm_all(SkyHookEnv *env);
uint64_t sky_resolve_site(const SkyCfg *cfg, uint64_t *image_base_out);
#endif

#endif /* SKY_HWBRK_H */
