/*
 * sky_hwbrk.c - ARM64 硬件断点引擎 + Mach 异常接管
 *
 * 原理与 PC 版 sky_cage 严格对等，区别仅在 CPU/异常通道：
 *   Windows: DR0 + AddVectoredExceptionHandler(EXCEPTION_SINGLE_STEP) + EFlags.RF
 *   iOS:     DBGBVR[n]/DBGBCR[n] (ARM_DEBUG_STATE64) + Mach EXC_BREAKPOINT
 *            + 临时清 BCR.EN 并置 MDSCR_EL1.SS 单步越过原指令后重新武装
 *
 * 不修改目标代码段任何字节，不使用 inline patch。
 *
 * 稳定性要点（v1.3.55 修复）：
 *   - 默认 SITE_RVA=0 时不注册 Mach 异常端口、不改任何线程状态（零侵入）；
 *   - 仅在配置/热重载得到有效站点后才懒注册 EXC_MASK_BREAKPOINT 端口；
 *   - 线程枚举用 thread_identifier_info 精确跳过自身/异常线程/看门狗线程，避免自挂起；
 *   - 释放 task_threads 返回的每个线程 send right，避免端口泄漏；
 *   - 不再调用 stat()（手写 Darwin struct stat 尺寸错误会栈溢出），改用 access()/fopen()。
 */
#include "sky_hwbrk.h"
#include "sky_libc.h"
#if SKY_HAS_APPLE_SDK || !defined(SKY_CROSS_IOS)
#  include <string.h>
#endif

/* ================================================================== 纯逻辑核心 */

static void core_log_apply(const SkyHookEnv *env, uint64_t seq, const float before[16],
                           const float after[16], uint32_t thread_port, uint64_t B, uint64_t M)
{
    if (!env || !env->cfg || !env->cfg->log_path[0]) return;
    FILE *fp = fopen(env->cfg->log_path, "a");
    if (!fp) return;
    fprintf(fp, "APPLY #%llu tid=%u x%u=%016llX mtx=%016llX\n",
            (unsigned long long)seq, (unsigned)thread_port,
            env->cfg->obj_reg, (unsigned long long)B, (unsigned long long)M);
    fprintf(fp, "  before r0=(%.4f,%.4f,%.4f) r1=(%.4f,%.4f,%.4f) r2=(%.4f,%.4f,%.4f) t=(%.4f,%.4f,%.4f)\n",
            before[0], before[1], before[2], before[4], before[5], before[6],
            before[8], before[9], before[10], before[12], before[13], before[14]);
    fprintf(fp, "  after  r0=(%.4f,%.4f,%.4f) r1=(%.4f,%.4f,%.4f) r2=(%.4f,%.4f,%.4f) t=(%.4f,%.4f,%.4f)\n",
            after[0], after[1], after[2], after[4], after[5], after[6],
            after[8], after[9], after[10], after[12], after[13], after[14]);
    fprintf(fp, "  cfg scale=%.4f (%.3f,%.3f,%.3f) yaw=%.2f pitch=%.2f roll=%.2f off=(%.3f,%.3f,%.3f)\n",
            env->cfg->scale, env->cfg->sx, env->cfg->sy, env->cfg->sz,
            env->cfg->yaw, env->cfg->pitch, env->cfg->roll,
            env->cfg->dx, env->cfg->dy, env->cfg->dz);
    fflush(fp);
    fclose(fp);
}

int sky_handle_breakpoint(SkyHookEnv *env, const SkyRegs *regs, int *reason)
{
    if (!env || !regs || !env->cfg || !env->state) return 0;
    SkyCfg *cf = env->cfg;
    SkyState *st = env->state;

    st->hits++;
    /* 站点 PC 门控：与 PC 版 rip == g_site_va 一致 */
    if (env->site_addr && regs->pc != env->site_addr) return 0;

    uint64_t B = regs->x[cf->obj_reg];
    uint64_t mtx = regs->x[cf->mtx_reg];
    if (cf->matrix_mode == 1) mtx += cf->mtx_off;

    /* 绑定表记录（仅对符合白名单的笼子对象） */
    if (env->mem_read && B > 0x10000ULL && (B & 7) == 0) {
        uint64_t vt = 0;
        if (env->mem_read((uintptr_t)B, &vt, 8) && env->image_base &&
            vt >= env->image_base && vt < env->image_base + 0x10000000ULL) {
            uint64_t vtrva = vt - env->image_base;
            int cage_ok = (!cf->cage_b_vt_rva || vtrva == cf->cage_b_vt_rva);
            if (cage_ok && cf->cage_q_vt_rva) {
                uint64_t Q = 0, qvt = 0;
                cage_ok = env->mem_read((uintptr_t)(B + cf->q_off), &Q, 8) && Q > 0x10000ULL &&
                          env->mem_read((uintptr_t)Q, &qvt, 8) &&
                          (qvt - env->image_base) == cf->cage_q_vt_rva;
            }
            if (cage_ok) {
                st->objB = B;
                if (st->binds < SKY_BIND_MAX) st->binds++;
                /* FILTER 名称子串过滤（Q+Q_NAME_OFF，最多 40B） */
                if (cf->filter_en) {
                    char nm[41];
                    memset(nm, 0, sizeof(nm));
                    uint64_t Q = 0;
                    if (!env->mem_read((uintptr_t)(B + cf->q_off), &Q, 8) || Q <= 0x10000ULL ||
                        !env->mem_read((uintptr_t)(Q + cf->q_name_off), nm, 40)) {
                        st->skip_filter++;
                        return 1;
                    }
                    if (!sky_name_match(nm, cf->filter)) {
                        st->skip_filter++;
                        return 1;
                    }
                }
            } else if (cf->filter_en) {
                st->skip_filter++;
                return 1;
            }
        }
    } else if (cf->filter_en) {
        st->skip_filter++;
        return 1;
    }

    if (!cf->enabled) { st->skip_disabled++; return 1; }
    if (!env->mem_read || !env->mem_write || !mtx) { st->bad++; return 1; }

    float m[16], before[16];
    if (!env->mem_read((uintptr_t)mtx, m, 64)) { st->bad++; return 1; }
    if (!sky_matrix_valid(m)) { st->bad++; return 1; }
    memcpy(before, m, 64);

    int r = 0;
    if (sky_transform(m, cf, &env->mctx, &r)) {
        if (env->mem_write((uintptr_t)mtx, m, 64)) {
            uint64_t n = ++st->applied;
            sky_record_last(&env->mctx, m);
            if (n <= (uint64_t)cf->log_apply) {
                core_log_apply(env, n, before, m, regs->thread_port, B, mtx);
            }
        } else st->wrfail++;
    } else {
        if (r == SKY_REASON_NOTFRESH) st->skip_notfresh++;
        else if (r == SKY_REASON_ORIENT) st->skip_orient++;
        else if (r == SKY_REASON_NOOP) st->skip_noop++;
    }
    if (reason) *reason = r;
    return 1;   /* 命中本站 -> 需要单步越过原指令，防止重复触发 */
}

/* ================================================================== iOS Mach 运行期 */

#if SKY_TARGET_APPLE

#include "sky_rebind.h"
#include "sky_ui.h"

#define SKY_STEP_MAX 128

typedef struct {
    uint64_t key;      /* thread identifier（稳定，不随 port name 变化） */
    uint64_t site;
    uint64_t stamp;
} SkyStepSlot;

static SkyHookEnv  *g_env = NULL;
static mach_port_t  g_exc_port = MACH_PORT_NULL;
static volatile int g_exc_ready = 0;
static volatile int g_exc_starting = 0;
static volatile int g_stop_flag = 0;
static pthread_t    g_exc_thread;
static pthread_t    g_watch_thread;
static uint64_t     g_exc_tid = 0;
static uint64_t     g_watch_tid = 0;
static SkyStepSlot  g_step[SKY_STEP_MAX];
static volatile int g_step_n = 0;
static uint64_t     g_start_ms = 0;

static uint64_t now_ms(void)
{
    struct timeval tv;
    memset(&tv, 0, sizeof(tv));
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
}

static int ios_mem_read(uintptr_t addr, void *out, size_t len)
{
    mach_msg_size_t outsz = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)addr, (mach_msg_size_t)len,
                             (vm_address_t)(uintptr_t)out, &outsz) == KERN_SUCCESS && outsz == len;
}

static int ios_mem_write(uintptr_t addr, const void *in, size_t len)
{
    return vm_write(mach_task_self(), (vm_address_t)addr, (vm_address_t)(uintptr_t)in,
                    (mach_msg_size_t)len) == KERN_SUCCESS;
}

static uint64_t cur_tid(void)
{
    uint64_t t = 0;
    pthread_threadid_np(NULL, &t);
    return t;
}

static uint64_t tid_of_port(thread_t th)
{
    sky_thread_ident_info_t info;
    memset(&info, 0, sizeof(info));
    mach_msg_type_number_t cnt = (mach_msg_type_number_t)(sizeof(info) / sizeof(int));
    if (thread_info(th, THREAD_IDENTIFIER_INFO, (int *)&info, &cnt) != KERN_SUCCESS) return 0;
    return info.thread_id;
}

static void port_dealloc(thread_t th)
{
    if (th) mach_port_deallocate(mach_task_self(), th);
}

static int step_mark(uint64_t key, uint64_t site)
{
    for (int i = 0; i < SKY_STEP_MAX; i++) {
        if (g_step[i].key == key && g_step[i].site == site) {
            g_step[i].stamp = now_ms();
            return 1;
        }
    }
    int idx = g_step_n % SKY_STEP_MAX;
    g_step[idx].key = key;
    g_step[idx].site = site;
    g_step[idx].stamp = now_ms();
    g_step_n++;
    return 1;
}

static int step_take(uint64_t key)
{
    for (int i = 0; i < SKY_STEP_MAX; i++) {
        if (g_step[i].key == key) {
            g_step[i].key = 0;
            g_step[i].site = 0;
            return 1;
        }
    }
    return 0;
}

static void send_exc_reply(const sky_exc_request_t *req, kern_return_t ret)
{
    sky_exc_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.head.msgh_remote_port = req->head.msgh_local_port;
    rep.head.msgh_local_port = MACH_PORT_NULL;
    rep.head.msgh_voucher_port = 0;
    rep.head.msgh_id = req->head.msgh_id + SKY_MIG_REPLY_ID;
    /* NDR_PROTOCOL_2_0, little endian int/float, ASCII char */
    rep.ndr.mig_vers = 0;
    rep.ndr.if_vers = 0;
    rep.ndr.reserved1 = 0;
    rep.ndr.mig_encoding = 0;
    rep.ndr.int_rep = 1;
    rep.ndr.char_rep = 0;
    rep.ndr.float_rep = 0;
    rep.ndr.reserved2 = 0;
    rep.retCode = ret;
    mach_msg(&rep.head, MACH_SEND_MSG, (mach_msg_size_t)sizeof(rep), 0,
             MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

static void regs_from_state(const arm_thread_state64_t *s, SkyRegs *r)
{
    memset(r, 0, sizeof(*r));
    for (int i = 0; i < 29; i++) r->x[i] = s->__x[i];
    r->fp = (uint64_t)(uintptr_t)s->__fp;
    r->lr = (uint64_t)(uintptr_t)s->__lr;
    r->sp = (uint64_t)(uintptr_t)s->__sp;
    r->pc = sky_state_pc(s);
    r->cpsr = s->__cpsr;
}

static int arm_thread_debug(thread_t th, uint64_t site, uint64_t bcr_value, int slot)
{
    arm_debug_state64_t dbg;
    memset(&dbg, 0, sizeof(dbg));
    mach_msg_type_number_t cnt = ARM_DEBUG_STATE64_COUNT;
    if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &cnt) != KERN_SUCCESS) {
        return 0;
    }
    dbg.__bvr[slot] = site;
    dbg.__bcr[slot] = bcr_value;
    return thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg,
                            ARM_DEBUG_STATE64_COUNT) == KERN_SUCCESS;
}

static int is_own_thread(uint64_t tid, thread_t th)
{
    uint64_t my = cur_tid();
    if (tid && (tid == my || tid == g_exc_tid || tid == g_watch_tid)) return 1;
    if (th && th == pthread_mach_thread_np(pthread_self())) return 1;
    return 0;
}

int sky_hwbrk_arm_all(SkyHookEnv *env)
{
    if (!env || !env->cfg || !env->state || !env->site_addr) return 0;
    thread_t *threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || !threads) return 0;

    uint64_t ok = 0, fail = 0;
    int slot = env->cfg->brk_slot;
    uint64_t bcr = env->cfg->bcr_value;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_t th = threads[i];
        uint64_t tid = tid_of_port(th);
        if (is_own_thread(tid, th)) { port_dealloc(th); continue; }

        /* 先无侵入读取：已正确武装的线程直接跳过，不 suspend */
        arm_debug_state64_t dbg;
        mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
        if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS &&
            dbg.__bvr[slot] == env->site_addr && dbg.__bcr[slot] == bcr) {
            ok++;
            port_dealloc(th);
            continue;
        }
        thread_suspend(th);
        if (arm_thread_debug(th, env->site_addr, bcr, slot)) ok++;
        else fail++;
        thread_resume(th);
        port_dealloc(th);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                  (vm_size_t)(count * sizeof(thread_t)));
    env->state->armed_threads = ok;
    env->state->arm_fails += fail;
    if (ok) env->state->armed = 1;
    return ok > 0;
}

static void clear_debug_all(int slot)
{
    thread_t *threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || !threads) return;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_t th = threads[i];
        uint64_t tid = tid_of_port(th);
        if (is_own_thread(tid, th)) { port_dealloc(th); continue; }
        thread_suspend(th);
        arm_debug_state64_t dbg;
        mach_msg_type_number_t cnt = ARM_DEBUG_STATE64_COUNT;
        if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &cnt) == KERN_SUCCESS) {
            dbg.__bcr[slot] = 0;
            dbg.__bvr[slot] = 0;
            thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, ARM_DEBUG_STATE64_COUNT);
        }
        thread_resume(th);
        port_dealloc(th);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                  (vm_size_t)(count * sizeof(thread_t)));
}

/* 异常服务线程：接收 Mach 异常消息，调用纯核心，构造 MIG 回复 */
static void *exc_server_thread(void *arg)
{
    (void)arg;
    g_exc_tid = cur_tid();
    sky_exc_request_t req;
    for (;;) {
        if (g_stop_flag) break;
        memset(&req, 0, sizeof(req));
        kern_return_t kr = mach_msg(&req.head, MACH_RCV_MSG, 0, (mach_msg_size_t)sizeof(req),
                                    g_exc_port, 0, MACH_PORT_NULL);
        if (kr != MACH_MSG_SUCCESS) {
            usleep(10000);
            continue;
        }
        SkyHookEnv *env = g_env;
        thread_t th = (thread_t)req.thread.name;
        thread_t task_port = (thread_t)req.task.name;

        if (!env || !env->state || env->state->stopping) {
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }
        env->state->exc_received++;
        if (req.head.msgh_id != SKY_EXC_MSG_ID || req.exception != EXC_BREAKPOINT) {
            env->state->exc_unhandled++;
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }

        arm_thread_state64_t s64;
        mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
        int have_state = (th != MACH_PORT_NULL) &&
            thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&s64, &cnt) == KERN_SUCCESS;
        if (!have_state) {
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }

        SkyRegs regs;
        regs_from_state(&s64, &regs);
        regs.thread_port = req.thread.name;
        regs.exception = req.exception;

        uint64_t site = env->site_addr;
        int slot = env->cfg->brk_slot;
        uint64_t tid = tid_of_port(th);
        uint64_t key = tid ? tid : (uint64_t)req.thread.name;

        if (key && step_take(key)) {
            /* 单步越过原指令完成：重新武装 BCR.EN，清 MDSCR.SS */
            arm_debug_state64_t dbg;
            mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
            if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS) {
                dbg.__bvr[slot] = site;
                dbg.__bcr[slot] = env->cfg->bcr_value;
                dbg.__mdscr_el1 &= ~SKY_MDSCR_SS;
                thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, ARM_DEBUG_STATE64_COUNT);
            }
            env->state->exc_stepover++;
            send_exc_reply(&req, KERN_SUCCESS);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }
        if (site == 0 || regs.pc != site) {
            /* 非本站断点（BRK 指令 / 调试器）-> 交还系统 */
            env->state->exc_unhandled++;
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }

        int reason = 0;
        sky_handle_breakpoint(env, &regs, &reason);

        /* 关键：临时禁用当前线程该断点 + 置硬件单步，让原指令执行一次后回到本服务重新武装 */
        arm_debug_state64_t dbg;
        mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
        if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS) {
            dbg.__bcr[slot] &= ~SKY_BCR_EN;
            dbg.__mdscr_el1 |= SKY_MDSCR_SS;
            thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, ARM_DEBUG_STATE64_COUNT);
        }
        step_mark(key, site);
        send_exc_reply(&req, KERN_SUCCESS);
        port_dealloc(th);
        port_dealloc(task_port);
    }
    return NULL;
}

static int ensure_exc_port(void)
{
    if (g_exc_ready) return 1;
    if (g_exc_starting) return 0;
    g_exc_starting = 1;
    mach_port_t port = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
        g_exc_starting = 0;
        return 0;
    }
    if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        mach_port_destroy(mach_task_self(), port);
        g_exc_starting = 0;
        return 0;
    }
    if (task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, port,
                                 EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE) != KERN_SUCCESS) {
        mach_port_destroy(mach_task_self(), port);
        g_exc_starting = 0;
        return 0;
    }
    g_exc_port = port;
    g_exc_ready = 1;
    if (pthread_create(&g_exc_thread, NULL, exc_server_thread, NULL) != 0) {
        task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, MACH_PORT_NULL,
                                 EXCEPTION_DEFAULT, THREAD_STATE_NONE);
        g_exc_port = MACH_PORT_NULL;
        g_exc_ready = 0;
        g_exc_starting = 0;
        return 0;
    }
    pthread_detach(g_exc_thread);
    g_exc_starting = 0;
    return 1;
}

/* 从 __TEXT 段解析指定长度，供模式扫描使用 */
static int parse_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_pattern(const char *pat, uint8_t *bytes, uint8_t *mask, int maxlen)
{
    int n = 0;
    const char *p = pat;
    while (*p && n < maxlen) {
        while (*p == ' ' || *p == '\t' || *p == '-') p++;
        if (!*p) break;
        if (p[0] == '?' && p[1] == '?') {
            bytes[n] = 0; mask[n] = 0; n += 1; p += 2;
        } else if (*p == '?') {
            bytes[n] = 0; mask[n] = 0; n += 1; p += 1;
        } else {
            int hi = parse_hex_nibble(p[0]);
            int lo = (p[1] ? parse_hex_nibble(p[1]) : -1);
            if (hi < 0 || lo < 0) return -1;
            bytes[n] = (uint8_t)((hi << 4) | lo);
            mask[n] = 0xFF;
            n += 1;
            p += 2;
        }
    }
    return n;
}

static uint64_t scan_pattern(uint64_t base, uint64_t len, const uint8_t *pat,
                             const uint8_t *mask, int plen)
{
    if (plen <= 0 || len < (uint64_t)plen) return 0;
    uint8_t chunk[4096 + 256];
    uint64_t off = 0;
    while (off + (uint64_t)plen <= len) {
        uint64_t take = len - off;
        if (take > 4096 + (uint64_t)plen - 1) take = 4096 + (uint64_t)plen - 1;
        uint64_t scan_n = take - (uint64_t)plen + 1;
        if (scan_n > 4096) scan_n = 4096;
        mach_msg_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)(base + off), (mach_msg_size_t)take,
                              (vm_address_t)(uintptr_t)chunk, &got) == KERN_SUCCESS &&
            got >= (mach_msg_size_t)(scan_n + (uint64_t)plen - 1)) {
            for (uint64_t i = 0; i < scan_n; i++) {
                int ok = 1;
                for (int k = 0; k < plen; k++) {
                    if (mask[k] && chunk[i + k] != pat[k]) { ok = 0; break; }
                }
                if (ok) return base + off + i;
            }
        }
        off += scan_n;
    }
    return 0;
}

uint64_t sky_resolve_site(const SkyCfg *cfg, uint64_t *image_base_out)
{
    uint32_t n = _dyld_image_count();
    const struct mach_header_64 *target = NULL;
    uint64_t base = 0, text_size = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        const char *nm = _dyld_get_image_name(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        int match = 0;
        if (cfg->image_name[0] == 0) match = (mh->filetype == MH_EXECUTE);
        else {
            const char *bn = nm ? strrchr(nm, '/') : NULL;
            bn = bn ? bn + 1 : nm;
            match = (bn && strcmp(bn, cfg->image_name) == 0);
        }
        if (!match) continue;
        base = (uint64_t)(uintptr_t)mh;
        /* 找 __TEXT 段大小 */
        const struct load_command *lc = (const struct load_command *)(mh + 1);
        for (uint32_t j = 0; j < mh->ncmds; j++) {
            if (lc->cmdsize < 8) break;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
                if (strcmp(sg->segname, "__TEXT") == 0) text_size = sg->vmsize;
            }
            lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
        }
        target = mh;
        break;
    }
    if (image_base_out) *image_base_out = base;
    if (!target) return 0;

    if (cfg->pattern[0]) {
        uint8_t pat[256], mask[256];
        int plen = parse_pattern(cfg->pattern, pat, mask, 256);
        if (plen <= 0) return 0;
        return scan_pattern(base, text_size ? text_size : 0x400000, pat, mask, plen);
    }
    return cfg->site_rva ? (base + cfg->site_rva) : 0;
}

/* 看门狗线程：新线程补装断点 + 配置热重载 + 停止文件检测 + state 输出 */
static void write_state(SkyHookEnv *env)
{
    if (!env->cfg->state_path[0]) return;
    FILE *fp = fopen(env->cfg->state_path, "w");
    if (!fp) return;
    const SkyCfg *c = env->cfg;
    const SkyState *s = env->state;
    fprintf(fp, "ver=%s site=%016llX image=%s base=%016llX armed=%d armed_threads=%llu arm_fails=%llu\n",
            SKY_VER, (unsigned long long)env->site_addr, c->image_name,
            (unsigned long long)env->image_base, (int)s->armed,
            (unsigned long long)s->armed_threads, (unsigned long long)s->arm_fails);
    fprintf(fp, "hits=%llu applied=%llu skip_notfresh=%llu skip_orient=%llu skip_disabled=%llu skip_filter=%llu skip_noop=%llu bad=%llu wrfail=%llu\n",
            (unsigned long long)s->hits, (unsigned long long)s->applied,
            (unsigned long long)s->skip_notfresh, (unsigned long long)s->skip_orient,
            (unsigned long long)s->skip_disabled, (unsigned long long)s->skip_filter,
            (unsigned long long)s->skip_noop, (unsigned long long)s->bad, (unsigned long long)s->wrfail);
    fprintf(fp, "exc_received=%llu exc_stepover=%llu exc_unhandled=%llu cfg_gen=%llu uptime_ms=%llu\n",
            (unsigned long long)s->exc_received, (unsigned long long)s->exc_stepover,
            (unsigned long long)s->exc_unhandled, (unsigned long long)s->cfg_gen,
            (unsigned long long)s->uptime_ms);
    fprintf(fp, "enabled=%d scale=%.3f (%.3f,%.3f,%.3f) yaw=%.2f pitch=%.2f roll=%.2f dx=%.3f dy=%.3f dz=%.3f filter='%s'\n",
            c->enabled, c->scale, c->sx, c->sy, c->sz, c->yaw, c->pitch, c->roll,
            c->dx, c->dy, c->dz, c->filter);
    fprintf(fp, "act=%s bind_idx=%d binds=%llu objB=%016llX anti_detect=%d rej='%s'\n",
            sky_act_name(c->act), c->bind_idx, (unsigned long long)s->binds,
            (unsigned long long)s->objB, c->anti_detect, c->rej);
    fprintf(fp, "exc_port=%d\n", (int)g_exc_ready);
    fprintf(fp, "ui='%s'\n", sky_ui_diag());
    fflush(fp);
    fclose(fp);
}

static void *watchdog_thread(void *arg)
{
    SkyHookEnv *env = (SkyHookEnv *)arg;
    g_watch_tid = cur_tid();
    uint64_t gen = 0;
    uint64_t last_state = 0;
    char stop_path[560];
    snprintf(stop_path, sizeof(stop_path), "%s", env->cfg->state_path);
    /* state_path 形如 .../placehook_state.txt -> stop 文件 .../placehook_stop.txt */
    char *p = strstr(stop_path, "placehook_state.txt");
    if (p) memcpy(p, "placehook_stop.txt", 18);

    while (!env->state->stopping && !g_stop_flag) {
        env->state->uptime_ms = now_ms() - g_start_ms;
        /* 停止文件（用 access 判断存在，避免手写 struct stat 造成栈溢出） */
        if (access(stop_path, 0) == 0) {
            sky_hwbrk_stop();
            break;
        }
        /* 热重载配置 ~0.5s */
        uint64_t old_site = env->site_addr;
        if (sky_cfg_reload_if_changed(env->cfg, &gen)) {
            env->state->cfg_gen = gen;
            uint64_t ib = 0;
            uint64_t new_site = sky_resolve_site(env->cfg, &ib);
            env->site_addr = new_site;
            if (new_site) env->image_base = ib;
        }
        if (env->site_addr != old_site) {
            if (old_site) clear_debug_all(env->cfg->brk_slot);
            if (env->site_addr) {
                /* 首次得到有效站点：懒注册异常端口（默认 SITE_RVA=0 时完全不注册） */
                if (ensure_exc_port() && env->cfg->anti_detect) sky_rebind_exception_ports(1);
            }
        }
        /* 新线程补装硬件断点 */
        if (env->site_addr && g_exc_ready) {
            sky_hwbrk_arm_all(env);
        }
        uint64_t t = now_ms();
        if (t - last_state >= 500) {
            write_state(env);
            last_state = t;
        }
        usleep(300000);   /* 300ms */
    }
    write_state(env);
    return NULL;
}

int sky_hwbrk_start(SkyHookEnv *env)
{
    if (!env || !env->cfg || !env->state) return 0;
    if (g_env) return 1;
    g_env = env;
    g_start_ms = now_ms();
    g_stop_flag = 0;
    memset(g_step, 0, sizeof(g_step));

    env->mem_read = ios_mem_read;
    env->mem_write = ios_mem_write;
    env->site_addr = sky_resolve_site(env->cfg, &env->image_base);

    /* 默认 SITE_RVA=0：不注册 Mach 异常端口、不触碰任何线程，仅启动配置热重载看门狗 */
    if (env->site_addr) {
        if (ensure_exc_port() && env->cfg->anti_detect) sky_rebind_exception_ports(1);
    }

    if (pthread_create(&g_watch_thread, NULL, watchdog_thread, env) != 0) return 0;
    pthread_detach(g_watch_thread);
    return 1;
}

void sky_hwbrk_stop(void)
{
    SkyHookEnv *env = g_env;
    g_stop_flag = 1;
    if (!env) return;
    env->state->stopping = 1;
    if (env->site_addr) clear_debug_all(env->cfg->brk_slot);
    if (g_exc_ready) {
        task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT,
                                 MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
        sky_rebind_exception_ports(0);
        g_exc_ready = 0;
    }
    env->state->armed = 0;
}

#endif /* SKY_TARGET_APPLE */
