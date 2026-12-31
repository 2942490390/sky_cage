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
#include "sky_entry.h"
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

#define SKY_STEP_MAX          128
#define SKY_HW_SLOTS          16
#define SKY_PROBE_MAX         32
#define SKY_PROBE_SLOTS       6
#define SKY_PROBE_WIN_MS      1200
#define SKY_PROBE_TIMEOUT_MS  180000

typedef struct {
    uint64_t key;
    uint64_t site;
    int32_t  slot;
    uint32_t pad;
    uint64_t stamp;
} SkyStepSlot;

/* 候选“世界矩阵 setter”站点（自动探测用） */
typedef struct {
    uint64_t rva;          /* 相对 image base（即 __TEXT vmaddr）的 RVA */
    uint64_t site;         /* 运行期绝对地址 */
    volatile uint64_t hits;
    int      have_prop;
    int      prop_prio;    /* 0..3 见 obj_name_prio（3=PuzzleCage，2=Cage，1=Puzzle，0=其它 Prop_*） */
    int      hot;          /* 命中过频，放弃该候选（保护性能） */
    int      samples;      /* 已做过的重采样次数 */
    uint64_t b_vt_rva;
    uint64_t q_vt_rva;
    uint32_t q_off;
    uint32_t name_off;
    char     name[48];
} SkyProbeCand;

static SkyHookEnv  *g_env = NULL;
static mach_port_t  g_exc_port = MACH_PORT_NULL;
static volatile int g_exc_ready = 0;
static volatile int g_exc_starting = 0;
static volatile int g_exc_mode = 0;   /* 0=task/EXCEPTION_DEFAULT 1=task/IDENTITY_PROTECTED 2=thread-level */
static volatile int g_stop_flag = 0;
static pthread_t    g_exc_thread;
static pthread_t    g_watch_thread;
static uint64_t     g_exc_tid = 0;
static uint64_t     g_watch_tid = 0;
static SkyStepSlot  g_step[SKY_STEP_MAX];
static volatile int g_step_n = 0;
static uint64_t     g_start_ms = 0;

/* 当前生效的槽位→站点表（异常线程读、看门狗写；64 位对齐访问原子） */
static uint64_t g_slot_site[SKY_HW_SLOTS];

/* 自动探测状态 */
static SkyProbeCand  g_cand[SKY_PROBE_MAX];
static volatile int  g_cand_n = 0;
static volatile int  g_probe_on = 0;
static volatile int  g_probe_transition = 0;
static volatile int  g_probe_locked = 0;
static volatile int  g_probe_group = 0;
static volatile int  g_probe_cycles = 0;
static volatile uint64_t g_probe_t0 = 0;
static volatile uint64_t g_probe_win_t0 = 0;
static int           g_slot_cand[SKY_PROBE_SLOTS];
static volatile int  g_probe_timeout = 0;   /* 探测超时后不再自动重试 */
static volatile int  g_probe_starting = 0;  /* probe_init 重入保护 */
static int           g_probe_tries = 0;
static uint64_t      g_probe_last_try = 0;
static char          g_diag[128] = "init";
static char          g_imginfo[128] = "img: -";

static void write_state(SkyHookEnv *env);
static int  ensure_exc_port(void);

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

static int step_mark(uint64_t key, uint64_t site, int slot)
{
    for (int i = 0; i < SKY_STEP_MAX; i++) {
        if (g_step[i].key == key) {
            g_step[i].site = site;
            g_step[i].slot = slot;
            g_step[i].stamp = now_ms();
            return 1;
        }
    }
    int idx = g_step_n % SKY_STEP_MAX;
    g_step[idx].key = key;
    g_step[idx].site = site;
    g_step[idx].slot = slot;
    g_step[idx].stamp = now_ms();
    g_step_n++;
    return 1;
}

static int step_take(uint64_t key, uint64_t *site_out, int *slot_out)
{
    if (!key) return 0;
    for (int i = 0; i < SKY_STEP_MAX; i++) {
        if (g_step[i].key == key) {
            if (site_out) *site_out = g_step[i].site;
            if (slot_out) *slot_out = g_step[i].slot;
            g_step[i].key = 0;
            g_step[i].site = 0;
            g_step[i].slot = -1;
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

static int is_own_thread(uint64_t tid, thread_t th)
{
    uint64_t my = cur_tid();
    if (tid && (tid == my || tid == g_exc_tid || tid == g_watch_tid)) return 1;
    if (th && th == pthread_mach_thread_np(pthread_self())) return 1;
    return 0;
}

/*
 * 把 sites[] 描述的多槽位硬件断点应用到所有线程。
 *   sites[s] == 0 表示该槽清空；force=1 时强制重写并清 MDSCR.SS（切换/解锁时用）。
 * 返回成功武装的线程数。
 */
static int apply_slots_all(SkyHookEnv *env, const uint64_t sites[SKY_HW_SLOTS], int force)
{
    if (!env || !env->cfg || !env->state) return 0;
    thread_t *threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || !threads) return 0;
    uint64_t ok = 0, fail = 0;
    uint64_t bcr = env->cfg->bcr_value;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_t th = threads[i];
        uint64_t tid = tid_of_port(th);
        if (is_own_thread(tid, th)) { port_dealloc(th); continue; }

        /* 任务级异常端口被拒时退化到逐线程注册：新线程在这里补装 */
        if (g_exc_mode == 2 && g_exc_port) {
            thread_set_exception_ports(th, EXC_MASK_BREAKPOINT, g_exc_port,
                                       EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
        }

        arm_debug_state64_t dbg;
        mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
        if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) != KERN_SUCCESS) {
            fail++;
            port_dealloc(th);
            continue;
        }
        int need = force ? 1 : 0;
        if (!need) {
            for (int s = 0; s < SKY_HW_SLOTS; s++) {
                uint64_t want = sites[s];
                if (want) {
                    if (dbg.__bvr[s] == want && (dbg.__bcr[s] & SKY_BCR_EN)) continue;
                    /* 该槽正处在“断点命中→单步越过”的临时禁用态：先不动它 */
                    if (dbg.__bvr[s] == want && dbg.__bcr[s] != 0 && !(dbg.__bcr[s] & SKY_BCR_EN)) continue;
                    need = 1;
                    break;
                } else if (dbg.__bcr[s] != 0 || dbg.__bvr[s] != 0) {
                    need = 1;
                    break;
                }
            }
        }
        if (!need) { ok++; port_dealloc(th); continue; }

        thread_suspend(th);
        dcnt = ARM_DEBUG_STATE64_COUNT;
        if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS) {
            for (int s = 0; s < SKY_HW_SLOTS; s++) {
                if (sites[s]) {
                    dbg.__bvr[s] = sites[s];
                    dbg.__bcr[s] = bcr;
                } else {
                    dbg.__bvr[s] = 0;
                    dbg.__bcr[s] = 0;
                }
            }
            if (force) dbg.__mdscr_el1 &= ~SKY_MDSCR_SS;
            if (thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg,
                                 ARM_DEBUG_STATE64_COUNT) == KERN_SUCCESS) ok++;
            else fail++;
        } else {
            fail++;
        }
        thread_resume(th);
        port_dealloc(th);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                  (vm_size_t)(count * sizeof(thread_t)));
    env->state->armed_threads = ok;
    env->state->arm_fails += fail;
    return (int)ok;
}

/* 切到单站点模式（显式 SITE_RVA / 探测锁定后）；site=0 表示全部摘除 */
static void apply_single_site(SkyHookEnv *env, uint64_t site)
{
    int slot = env->cfg->brk_slot;
    if (slot < 0 || slot >= SKY_HW_SLOTS) slot = 0;
    g_probe_transition = 1;
    __sync_synchronize();
    for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
    if (site) __atomic_store_n(&g_slot_site[slot], site, __ATOMIC_RELEASE);
    env->site_addr = site;
    uint64_t sites[SKY_HW_SLOTS];
    memset(sites, 0, sizeof(sites));
    sites[slot] = site;
    apply_slots_all(env, sites, 1);   /* 一次遍历直接重写为单站点 */
    env->state->armed = site ? 1 : 0;
    usleep(12000);
    g_probe_transition = 0;
}

/* ============================================================== 自动探测矩阵 setter 站点 */

static int image_text_range(uint64_t base, uint64_t *addr_out, uint64_t *size_out)
{
    if (!base) return 0;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)(uintptr_t)base;
    if (mh->magic != MH_MAGIC_64) return 0;
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (lc->cmdsize < 8) break;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            if (strcmp(sg->segname, "__TEXT") == 0) {
                /*
                 * 关键（v1.3.56 修复）：section.addr 是链接期未加 slide 的 vmaddr。
                 * Sky-iOS-Gold 被 LiveContainer 以 MH_DYLIB dlopen 到随机地址时，
                 * 必须用 base - __TEXT.vmaddr 求 slide，再换算运行期绝对地址；
                 * 旧代码直接拿 0x100004000 去扫，读到的是宿主自身镜像，永远找不到候选。
                 */
                uint64_t slide = base - sg->vmaddr;
                const struct section_64 *sec = (const struct section_64 *)(sg + 1);
                for (uint32_t k = 0; k < sg->nsects; k++, sec++) {
                    if (strcmp(sec->sectname, "__text") == 0) {
                        *addr_out = (uint64_t)sec->addr + slide;
                        *size_out = sec->size;
                        return *size_out >= 16;
                    }
                }
            }
        }
        lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
    }
    return 0;
}

static uint32_t ins_fld(uint32_t w, int lo, int width) { return (w >> lo) & ((1u << width) - 1u); }
static int ins_imm7s(uint32_t w) { int v = (int)ins_fld(w, 15, 7); return v >= 64 ? v - 128 : v; }

/* ldp qA, qA+1, [x1, #imm]（64-bit SIMD 对） */
static int is_ldp_q_x1(uint32_t w, int *imm_out)
{
    if ((w & 0xFFC00000u) != 0xAD400000u) return 0;
    if (ins_fld(w, 5, 5) != 1) return 0;
    int rt = (int)ins_fld(w, 0, 5), rt2 = (int)ins_fld(w, 10, 5);
    if ((rt & 1) || rt2 != rt + 1) return 0;
    if (imm_out) *imm_out = ins_imm7s(w) * 16;
    return 1;
}

/* stp qA, qA+1, [x0, #imm] */
static int is_stp_q_x0(uint32_t w, int *imm_out)
{
    if ((w & 0xFFC00000u) != 0xAD000000u) return 0;
    if (ins_fld(w, 5, 5) != 0) return 0;
    int rt = (int)ins_fld(w, 0, 5), rt2 = (int)ins_fld(w, 10, 5);
    if ((rt & 1) || rt2 != rt + 1) return 0;
    if (imm_out) *imm_out = ins_imm7s(w) * 16;
    return 1;
}

/* 校验某个站点地址是否仍是 4 条指令的 setter 序列（游戏更新后旧 SITE_RVA 会失效） */
static int site_looks_valid(uint64_t site)
{
    if (!site) return 0;
    uint32_t w[4];
    if (!ios_mem_read((uintptr_t)site, w, sizeof(w))) return 0;
    int i0 = 0, i1 = 0, i2 = 0, i3 = 0;
    if (!is_ldp_q_x1(w[0], &i0) || i0 != 0) return 0;
    if (!is_ldp_q_x1(w[1], &i1) || i1 != 32) return 0;
    if (!is_stp_q_x0(w[2], &i2) || !is_stp_q_x0(w[3], &i3)) return 0;
    return (i2 == 80 && i3 == 48) || (i2 == 48 && i3 == 80);
}

/*
 * 在 __TEXT,__text 扫描“世界矩阵 setter 克隆”指令序列：
 *   ldp q0,q1,[x1] ; ldp q2,q3,[x1,#0x20] ; stp ...,[x0,#0x50] ; stp ...,[x0,#0x30]
 * 站点取第一条 ldp 地址（此时 x0=对象B、x1=4x4 矩阵指针）。
 * 该形态在 Sky-iOS-Gold 中对应 24 个虚拟 setter 克隆，无需硬编码 RVA，版本更新也可重新扫描。
 */
static int probe_scan_sites(SkyHookEnv *env, uint64_t text_addr, uint64_t text_size)
{
    uint8_t buf[65536 + 16];
    uint64_t off = 0;
    while (off + 16 <= text_size) {
        uint64_t take = text_size - off;
        if (take > 65536) take = 65536;
        uint64_t rd = take + 16;
        if (off + rd > text_size) rd = text_size - off;
        mach_msg_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)(text_addr + off),
                              (mach_msg_size_t)rd, (vm_address_t)(uintptr_t)buf, &got) != KERN_SUCCESS ||
            got < (mach_msg_size_t)rd) {
            off += take;
            continue;
        }
        for (uint64_t i = 0; i + 16 <= take; i += 4) {
            uint32_t w0, w1;
            memcpy(&w0, buf + i, 4);
            memcpy(&w1, buf + i + 4, 4);
            int imm0 = 0, imm1 = 0;
            if (!is_ldp_q_x1(w0, &imm0) || imm0 != 0) continue;
            if (!is_ldp_q_x1(w1, &imm1) || imm1 != 32) continue;
            int hit = 0;
            for (uint64_t j = i + 8; j + 8 <= i + 28 && j + 8 <= take; j += 4) {
                uint32_t wa, wb;
                int ia = 0, ib = 0;
                memcpy(&wa, buf + j, 4);
                memcpy(&wb, buf + j + 4, 4);
                if (is_stp_q_x0(wa, &ia) && is_stp_q_x0(wb, &ib) &&
                    ((ia == 80 && ib == 48) || (ia == 48 && ib == 80))) {
                    hit = 1;
                    break;
                }
            }
            if (!hit) continue;
            if (g_cand_n < SKY_PROBE_MAX) {
                SkyProbeCand *c = &g_cand[g_cand_n];
                memset(c, 0, sizeof(*c));
                c->site = text_addr + off + i;
                c->rva = c->site - env->image_base;
                __sync_synchronize();
                g_cand_n++;
            }
            i += 12;
            if (g_cand_n >= SKY_PROBE_MAX) return g_cand_n;
        }
        off += take;
    }
    return g_cand_n;
}

static int name_char_ok(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* 在长度 n 的标识符里做大小写不敏感的 contains */
static int token_contains_ci(const char *s, size_t n, const char *needle)
{
    size_t nl = strlen(needle);
    if (!needle || !nl || n < nl) return 0;
    for (size_t i = 0; i + nl <= n; i++) {
        size_t k = 0;
        while (k < nl) {
            char a = s[i + k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            k++;
        }
        if (k == nl) return 1;
    }
    return 0;
}

/*
 * 在对象内存里找内联对象名（NUL 结尾的标识符 token）：
 *   1) "Prop_*"（PC 版命名）；
 *   2) 任意包含 Cage / Puzzle 的 token（iOS 版可能是 PlaceCage / PuzzleCage 等）。
 * 返回 1 表示找到，name/off_out 有效；优先级 Cage > Puzzle > 其他 Prop_*。
 */
static int find_obj_name(const char *buf, size_t len, uint32_t *off_out, char *name, size_t nsz)
{
    int best_off = -1, best_prio = -1;
    char best[64];
    memset(best, 0, sizeof(best));
    for (size_t i = 0; i + 4 < len; i++) {
        if (i > 0 && name_char_ok(buf[i - 1])) continue;   /* 必须落在 token 起始处 */
        if (!name_char_ok(buf[i])) continue;
        size_t j = i;
        while (j < len && (j - i) < 48 && name_char_ok(buf[j])) j++;
        size_t n = j - i;
        if (n < 4 || j >= len || buf[j] != 0) continue;
        int is_prop = (n >= 5 && memcmp(buf + i, "Prop_", 5) == 0);
        int is_cage = token_contains_ci(buf + i, n, "Cage");
        int is_puzzle = token_contains_ci(buf + i, n, "Puzzle");
        if (!is_prop && !is_cage && !is_puzzle) continue;
        int prio = is_cage ? 2 : (is_puzzle ? 1 : 0);
        if (prio > best_prio) {
            size_t cp = n < nsz - 1 ? n : nsz - 1;
            memcpy(best, buf + i, cp);
            best[cp] = 0;
            best_off = (int)i;
            best_prio = prio;
            if (prio == 2) break;      /* 已是最优，直接返回 */
        }
    }
    if (best_off < 0) return 0;
    size_t bl = strlen(best);
    if (bl >= nsz) bl = nsz - 1;
    memcpy(name, best, bl);
    name[bl] = 0;
    if (off_out) *off_out = (uint32_t)best_off;
    return 1;
}

/*
 * 对象名优先级：
 *   3 = PuzzleCage（真正的可放置笼子）
 *   2 = 其它 Cage（PlaceCage 等），排除 Door / Collision / Ui*
 *   1 = Puzzle 但不含 Cage
 *   0 = 其它 Prop_*
 */
static int obj_name_prio(const char *nm)
{
    if (!nm || !*nm) return 0;
    size_t n = strlen(nm);
    int cage = token_contains_ci(nm, n, "Cage");
    int puzzle = token_contains_ci(nm, n, "Puzzle");
    int exclude = token_contains_ci(nm, n, "Door") ||
                  token_contains_ci(nm, n, "Collision") ||
                  (nm[0] == 'U' && nm[1] == 'i');
    if (cage && puzzle && !exclude) return 3;
    if (cage && !exclude) return 2;
    if (cage) return 1;
    if (puzzle) return 1;
    return 0;
}

/* 命中样本分析：读取 B 的 vtable、在 B / 其指针成员 Q 中寻找内联 "Prop_*" 名称 */
static void probe_handle_hit(int slot, const SkyRegs *regs)
{
    if (slot < 0 || slot >= SKY_PROBE_SLOTS) return;
    int ci = g_slot_cand[slot];
    if (ci < 0 || ci >= SKY_PROBE_MAX || ci >= g_cand_n) return;
    SkyProbeCand *c = &g_cand[ci];
    c->hits++;
    if (c->hits > 1500) { c->hot = 1; return; }
    if (c->have_prop && c->prop_prio >= 2) return;
    /*
     * 高频 setter 每次命中都做内存采样会拖慢游戏：
     * 前 24 次逐次采样，之后每 32 次采样一次，最多 800 次；
     * 之前只采样 6 次，若前 6 个对象不是笼子就永远错过。
     */
    if (c->hits > 24 && (c->hits & 31u) != 0) return;
    if (c->samples >= 800) return;
    c->samples++;

    SkyHookEnv *env = g_env;
    if (!env || !env->image_base) return;
    uint64_t base = env->image_base, lim = base + 0x8000000ULL;
    uint64_t B = regs->x[0], M = regs->x[1];
    if (B <= 0x10000ULL || (B & 7)) return;

    float m[16];
    if (!ios_mem_read((uintptr_t)M, m, sizeof(m))) return;
    for (int i = 0; i < 16; i++) {
        if (!(m[i] > -1.0e7f && m[i] < 1.0e7f)) return;
    }
    uint64_t vt = 0;
    if (!ios_mem_read((uintptr_t)B, &vt, 8)) return;
    if (vt < base || vt >= lim) return;
    c->b_vt_rva = vt - base;

    char buf[1024];
    size_t blen = sizeof(buf);
    if (!ios_mem_read((uintptr_t)B, buf, blen)) {
        blen = 256;
        if (!ios_mem_read((uintptr_t)B, buf, blen)) return;
    }
    uint32_t noff = 0;
    if (find_obj_name(buf, blen, &noff, c->name, sizeof(c->name))) {
        c->q_off = 0;
        c->q_vt_rva = 0;
        c->name_off = noff;
        c->have_prop = 1;
    } else {
        for (size_t uoff = 0x20; uoff + 8 <= blen; uoff += 8) {
            uint64_t Q = 0;
            memcpy(&Q, buf + uoff, 8);
            if (Q < 0x100000ULL || Q == B) continue;
            if (Q >= base && Q < lim) continue;
            uint64_t qvt = 0;
            if (!ios_mem_read((uintptr_t)Q, &qvt, 8)) continue;
            if (qvt < base || qvt >= lim) continue;
            char qbuf[768];
            if (!ios_mem_read((uintptr_t)Q, qbuf, sizeof(qbuf))) continue;
            uint32_t qnoff = 0;
            if (find_obj_name(qbuf, sizeof(qbuf), &qnoff, c->name, sizeof(c->name))) {
                c->q_off = (uint32_t)uoff;
                c->q_vt_rva = qvt - base;
                c->name_off = qnoff;
                c->have_prop = 1;
                break;
            }
        }
    }
    if (c->have_prop) c->prop_prio = obj_name_prio(c->name);
}

static void probe_set_group(int base)
{
    for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) {
        int ci = base + s;
        if (ci >= 0 && ci < g_cand_n && !g_cand[ci].hot) {
            g_slot_cand[s] = ci;
            __atomic_store_n(&g_slot_site[s], g_cand[ci].site, __ATOMIC_RELEASE);
        } else {
            g_slot_cand[s] = -1;
        }
    }
}

static void probe_arm_current(SkyHookEnv *env, int force)
{
    uint64_t sites[SKY_HW_SLOTS];
    memset(sites, 0, sizeof(sites));
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) sites[s] = g_slot_site[s];
    apply_slots_all(env, sites, force);
}

static int probe_init(SkyHookEnv *env)
{
    if (g_probe_on || !env || !env->image_base) return 0;
    if (g_probe_starting) return 0;          /* 看门狗与 UI 引导线程可能并发调用 */
    g_probe_starting = 1;
    memset(g_cand, 0, sizeof(g_cand));
    g_cand_n = 0;
    for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) g_slot_cand[s] = -1;
    uint64_t ta = 0, ts = 0;
    if (!image_text_range(env->image_base, &ta, &ts)) {
        snprintf(g_diag, sizeof(g_diag), "probe: no __text (base=%llX)",
                 (unsigned long long)env->image_base);
        g_probe_starting = 0;
        return 0;
    }
    probe_scan_sites(env, ta, ts);
    env->state->cand_n = g_cand_n;
    if (g_cand_n <= 0) {
        snprintf(g_diag, sizeof(g_diag), "probe: 0 candidates (text=%llX size=%llX)",
                 (unsigned long long)ta, (unsigned long long)ts);
        g_probe_starting = 0;
        return 0;
    }
    g_probe_group = 0;
    g_probe_cycles = 0;
    g_probe_timeout = 0;
    g_probe_tries = 0;
    probe_set_group(0);
    g_probe_t0 = now_ms();
    g_probe_win_t0 = g_probe_t0;
    __sync_synchronize();
    g_probe_on = 1;
    env->state->probe_on = 1;
    probe_arm_current(env, 1);
    env->state->armed = 1;
    g_probe_starting = 0;
    snprintf(g_diag, sizeof(g_diag), "probe on: cand=%d rva0=%06llX thr=%llu fail=%llu",
             g_cand_n, (unsigned long long)g_cand[0].rva,
             (unsigned long long)env->state->armed_threads,
             (unsigned long long)env->state->arm_fails);
    return 1;
}

/*
 * v1.3.59：独立于看门狗的第二条启动通道。
 * UI 引导线程在界面就绪后每 2s 调用一次：异常端口还没就绪就再试一次，
 * 成功且需要自动探测时直接启动 probe（避免看门狗线程异常导致引擎永不启动）。
 */
void sky_engine_kick(void)
{
    SkyHookEnv *env = g_env;
    if (!env || !env->cfg || !env->state) return;
    if (g_exc_ready || g_probe_on || g_probe_locked || g_probe_timeout) return;
    if (!env->cfg->auto_site || env->site_addr) return;
    if (!ensure_exc_port()) return;
    uint64_t ib = 0;
    uint64_t ns = sky_resolve_site(env->cfg, &ib);
    if (ib) env->image_base = ib;
    if (ns && site_looks_valid(ns)) {
        apply_single_site(env, ns);
    } else if (env->image_base) {
        probe_init(env);
    }
}

static void probe_abort(SkyHookEnv *env)
{
    if (!g_probe_on) return;
    g_probe_on = 0;
    __sync_synchronize();
    g_probe_transition = 1;
    for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) g_slot_cand[s] = -1;
    uint64_t zero[SKY_HW_SLOTS];
    memset(zero, 0, sizeof(zero));
    apply_slots_all(env, zero, 1);
    if (env->state) {
        env->state->armed = 0;
        env->state->probe_on = 0;
    }
    usleep(12000);
    g_probe_transition = 0;
}

static void probe_rotate(SkyHookEnv *env)
{
    int n = g_cand_n;
    if (n <= 0) return;
    int next = g_probe_group + SKY_PROBE_SLOTS;
    if (next >= n) { next = 0; g_probe_cycles++; }
    g_probe_transition = 1;
    __sync_synchronize();
    probe_set_group(next);
    probe_arm_current(env, 1);   /* 一次遍历直接改写为下一组 */
    g_probe_group = next;
    g_probe_win_t0 = now_ms();
    usleep(12000);
    g_probe_transition = 0;
}

/* 锁定候选：把观测到的站点/vtable/偏移写进内存 cfg，并切换到单站点变换模式 */
static void probe_lock(SkyHookEnv *env, int idx)
{
    if (idx < 0 || idx >= g_cand_n) return;
    SkyProbeCand *c = &g_cand[idx];
    SkyCfg *cfg = env->cfg;
    g_probe_on = 0;
    __sync_synchronize();
    g_probe_transition = 1;

    if (c->b_vt_rva) cfg->cage_b_vt_rva = c->b_vt_rva;
    if (c->q_vt_rva) {
        cfg->cage_q_vt_rva = c->q_vt_rva;
        if (c->q_off) cfg->q_off = c->q_off;
    } else {
        /* 名字直接内联在 B 中（无 Q 子对象）：关闭 Q vtable 白名单，避免沿用 PC 版旧默认值 */
        cfg->cage_q_vt_rva = 0;
    }
    if (c->name_off) cfg->q_name_off = c->name_off;
    cfg->site_rva = c->rva;

    g_probe_locked = 1;
    env->state->probe_on = 0;
    env->state->probe_locked = 1;
    env->site_addr = c->site;
    int slot = cfg->brk_slot;
    if (slot < 0 || slot >= SKY_HW_SLOTS) slot = 0;
    for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) g_slot_cand[s] = -1;
    __atomic_store_n(&g_slot_site[slot], c->site, __ATOMIC_RELEASE);
    uint64_t sites[SKY_HW_SLOTS];
    memset(sites, 0, sizeof(sites));
    sites[slot] = c->site;
    apply_slots_all(env, sites, 1);
    env->state->armed = 1;
    usleep(12000);
    g_probe_transition = 0;
    snprintf(g_diag, sizeof(g_diag), "locked: rva=%06llX name='%s' hits=%llu",
             (unsigned long long)c->rva, c->name, (unsigned long long)c->hits);
    write_state(env);
}

static void probe_tick(SkyHookEnv *env)
{
    if (!g_probe_on) return;
    /*
     * 锁定门槛按轮次降低：
     *   第 0 轮只接受 prio>=2（Cage 类，最佳为 PuzzleCage）；
     *   第 1 轮起接受 prio>=1（Puzzle 类）；
     *   第 2 轮起接受任意 Prop_*（prio 0）。
     * 避免某候选恰好采到无关 Prop_* 就立刻误锁。
     */
    int need = (g_probe_cycles >= 2) ? 0 : (g_probe_cycles >= 1 ? 1 : 2);
    int best = -1, prio = -1;
    for (int i = 0; i < g_cand_n; i++) {
        if (g_cand[i].have_prop && g_cand[i].prop_prio >= need &&
            g_cand[i].prop_prio > prio) {
            prio = g_cand[i].prop_prio;
            best = i;
        }
    }
    if (best >= 0) { probe_lock(env, best); return; }
    if (now_ms() - g_probe_t0 > SKY_PROBE_TIMEOUT_MS) {
        g_probe_timeout = 1;
        if (env->state) env->state->probe_timeout = 1;
        snprintf(g_diag, sizeof(g_diag), "probe timeout: no cage hit in %d candidates", g_cand_n);
        probe_abort(env);
        return;
    }
    if (now_ms() - g_probe_win_t0 >= SKY_PROBE_WIN_MS) {
        probe_rotate(env);
    } else {
        probe_arm_current(env, 0);   /* 给新线程补装当前组槽位 */
    }
}

/* ============================================================== Mach 异常服务线程 */

/* EXCEPTION_IDENTITY_PROTECTED 消息只有 thread_id：在 task_threads 里按 tid 反查线程端口 */
static thread_t thread_port_by_id(uint64_t tid)
{
    thread_t *threads = NULL;
    mach_msg_type_number_t cnt = 0;
    thread_t found = MACH_PORT_NULL;
    if (task_threads(mach_task_self(), &threads, &cnt) != KERN_SUCCESS || !threads) {
        return MACH_PORT_NULL;
    }
    for (mach_msg_type_number_t i = 0; i < cnt; i++) {
        thread_t t = threads[i];
        if (found == MACH_PORT_NULL && tid_of_port(t) == tid) found = t;
        else port_dealloc(t);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                  (vm_size_t)(cnt * sizeof(thread_t)));
    return found;
}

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
            usleep(5000);
            continue;
        }
        SkyHookEnv *env = g_env;
        thread_t th = MACH_PORT_NULL;
        thread_t task_port = MACH_PORT_NULL;
        int32_t exc_type = 0;
        int msg_ok = 0;

        if (g_exc_mode == 1) {
            /* identity_protected：消息里只有 thread_id + task_id_token 端口，没有 thread 端口 */
            const sky_exc_prot_req_t *pr = (const sky_exc_prot_req_t *)&req;
            exc_type = pr->exception;
            task_port = (thread_t)pr->task_token.name;
            if (exc_type == EXC_BREAKPOINT) {
                th = thread_port_by_id(pr->thread_id);
                msg_ok = (th != MACH_PORT_NULL);
            }
        } else {
            th = (thread_t)req.thread.name;
            task_port = (thread_t)req.task.name;
            exc_type = req.exception;
            msg_ok = (req.head.msgh_id == SKY_EXC_MSG_ID && exc_type == EXC_BREAKPOINT);
        }

        if (!env || !env->state || env->state->stopping) {
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }
        env->state->exc_received++;
        if (!msg_ok) {
            env->state->exc_unhandled++;
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }

        arm_thread_state64_t s64;
        mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
        if (th == MACH_PORT_NULL ||
            thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&s64, &cnt) != KERN_SUCCESS) {
            send_exc_reply(&req, KERN_FAILURE);
            port_dealloc(th);
            port_dealloc(task_port);
            continue;
        }

        SkyRegs regs;
        regs_from_state(&s64, &regs);
        regs.thread_port = (uint32_t)req.thread.name;
        regs.exception = exc_type;

        uint64_t tid = tid_of_port(th);
        uint64_t key = tid ? tid : (uint64_t)req.thread.name;

        int slot = -1;
        for (int i = 0; i < SKY_HW_SLOTS; i++) {
            uint64_t ss = __atomic_load_n(&g_slot_site[i], __ATOMIC_ACQUIRE);
            if (ss && ss == regs.pc) { slot = i; break; }
        }
        if (slot >= 0) {
            (void)step_take(key, NULL, NULL);   /* 清掉该线程可能残留的旧单步标记 */
            if (g_probe_on) {
                probe_handle_hit(slot, &regs);
            } else if (env->site_addr && regs.pc == env->site_addr) {
                int reason = 0;
                sky_handle_breakpoint(env, &regs, &reason);
            }
            /* 临时禁用命中槽 + 置硬件单步，让原指令执行一次后回到本服务 */
            arm_debug_state64_t dbg;
            mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
            if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS) {
                dbg.__bcr[slot] &= ~SKY_BCR_EN;
                dbg.__mdscr_el1 |= SKY_MDSCR_SS;
                thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, ARM_DEBUG_STATE64_COUNT);
            }
            step_mark(key, regs.pc, slot);
            send_exc_reply(&req, KERN_SUCCESS);
        } else {
            uint64_t step_site = 0;
            int step_slot = -1;
            if (step_take(key, &step_site, &step_slot)) {
                /* 单步越过原指令完成：清 MDSCR.SS，槽位仍属于该站点则重新武装 */
                arm_debug_state64_t dbg;
                mach_msg_type_number_t dcnt = ARM_DEBUG_STATE64_COUNT;
                if (thread_get_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, &dcnt) == KERN_SUCCESS) {
                    dbg.__mdscr_el1 &= ~SKY_MDSCR_SS;
                    if (step_slot >= 0 && step_slot < SKY_HW_SLOTS && step_site &&
                        __atomic_load_n(&g_slot_site[step_slot], __ATOMIC_ACQUIRE) == step_site) {
                        dbg.__bvr[step_slot] = step_site;
                        dbg.__bcr[step_slot] = env->cfg->bcr_value;
                    }
                    thread_set_state(th, ARM_DEBUG_STATE64, (thread_state_t)&dbg, ARM_DEBUG_STATE64_COUNT);
                }
                env->state->exc_stepover++;
                send_exc_reply(&req, KERN_SUCCESS);
            } else if (g_probe_transition) {
                /* 探测组切换期间的滞留异常：忽略放行，避免误报未处理异常 */
                send_exc_reply(&req, KERN_SUCCESS);
            } else {
                env->state->exc_unhandled++;
                send_exc_reply(&req, KERN_FAILURE);
            }
        }
        port_dealloc(th);
        port_dealloc(task_port);
    }
    return NULL;
}

static void exc_clear_ports(void)
{
    if (g_exc_mode == 2) {
        thread_t *threads = NULL;
        mach_msg_type_number_t cnt = 0;
        if (task_threads(mach_task_self(), &threads, &cnt) == KERN_SUCCESS && threads) {
            for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                thread_set_exception_ports(threads[i], EXC_MASK_BREAKPOINT, MACH_PORT_NULL,
                                           EXCEPTION_DEFAULT, THREAD_STATE_NONE);
                port_dealloc(threads[i]);
            }
            vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                          (vm_size_t)(cnt * sizeof(thread_t)));
        }
    } else {
        task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, MACH_PORT_NULL,
                                 EXCEPTION_DEFAULT, THREAD_STATE_NONE);
    }
}

static int ensure_exc_port(void)
{
    if (g_exc_ready) return 1;
    if (g_exc_starting) return 0;
    g_exc_starting = 1;
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t ka = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (ka != KERN_SUCCESS) {
        snprintf(g_diag, sizeof(g_diag), "exc FAIL: port_allocate kr=%d", (int)ka);
        g_exc_starting = 0;
        return 0;
    }
    kern_return_t ki = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (ki != KERN_SUCCESS) {
        snprintf(g_diag, sizeof(g_diag), "exc FAIL: insert_right kr=%d", (int)ki);
        mach_port_destroy(mach_task_self(), port);
        g_exc_starting = 0;
        return 0;
    }

    int mode = -1;
    kern_return_t ks = task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, port,
                                                EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES,
                                                THREAD_STATE_NONE);
    if (ks == KERN_SUCCESS) {
        mode = 0;
    } else {
        /* 回退 1：IDENTITY_PROTECTED（hardened IPC 策略下允许的 behavior） */
        kern_return_t kp = task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, port,
                                                    EXCEPTION_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES,
                                                    THREAD_STATE_NONE);
        if (kp == KERN_SUCCESS) {
            mode = 1;
        } else {
            /* 回退 2：任务级被拒 → 逐线程注册（新线程由 apply_slots_all 补装） */
            thread_t *threads = NULL;
            mach_msg_type_number_t cnt = 0, i;
            int tn = 0, ok = 0;
            if (task_threads(mach_task_self(), &threads, &cnt) == KERN_SUCCESS && threads) {
                for (i = 0; i < cnt; i++) {
                    thread_t t = threads[i];
                    tn++;
                    if (thread_set_exception_ports(t, EXC_MASK_BREAKPOINT, port,
                                                   EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES,
                                                   THREAD_STATE_NONE) == KERN_SUCCESS) ok++;
                    port_dealloc(t);
                }
                vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads,
                              (vm_size_t)(cnt * sizeof(thread_t)));
            }
            if (ok > 0) {
                mode = 2;
                snprintf(g_diag, sizeof(g_diag), "exc thread-level %d/%d (task=%d prot=%d)",
                         ok, tn, (int)ks, (int)kp);
            } else {
                snprintf(g_diag, sizeof(g_diag), "exc FAIL: task_set=%d prot_set=%d thr=0/%d",
                         (int)ks, (int)kp, tn);
                mach_port_destroy(mach_task_self(), port);
                g_exc_starting = 0;
                return 0;
            }
        }
    }

    g_exc_port = port;
    g_exc_mode = mode;
    g_exc_ready = 1;
    if (g_env && g_env->state) g_env->state->exc_ready = 1;
    if (pthread_create(&g_exc_thread, NULL, exc_server_thread, NULL) != 0) {
        exc_clear_ports();
        mach_port_destroy(mach_task_self(), port);
        g_exc_port = MACH_PORT_NULL;
        g_exc_ready = 0;
        g_exc_mode = 0;
        g_exc_starting = 0;
        if (g_env && g_env->state) g_env->state->exc_ready = 0;
        snprintf(g_diag, sizeof(g_diag), "exc FAIL: pthread_create");
        return 0;
    }
    pthread_detach(g_exc_thread);
    g_exc_starting = 0;
    if (mode == 0) snprintf(g_diag, sizeof(g_diag), "exc ok: task/EXCEPTION_DEFAULT");
    else if (mode == 1) snprintf(g_diag, sizeof(g_diag), "exc ok: task/IDENTITY_PROTECTED");
    return 1;
}

/* ============================================================== 显式站点解析（SITE_RVA / PATTERN） */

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

static uint64_t mh_text_vmsize(const struct mach_header_64 *mh)
{
    if (!mh || mh->magic != MH_MAGIC_64) return 0;
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t j = 0; j < mh->ncmds; j++) {
        if (lc->cmdsize < 8) break;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            if (strcmp(sg->segname, "__TEXT") == 0) return sg->vmsize;
        }
        lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
    }
    return 0;
}

uint64_t sky_resolve_site(const SkyCfg *cfg, uint64_t *image_base_out)
{
    uint32_t n = _dyld_image_count();
    uint64_t exact = 0, gold = 0, prefix = 0, biggest = 0, biggest_sz = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        const char *nm = _dyld_get_image_name(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        const char *bn = nm ? strrchr(nm, '/') : NULL;
        bn = bn ? bn + 1 : nm;
        uint64_t base = (uint64_t)(uintptr_t)mh;
        uint64_t tsz = mh_text_vmsize(mh);
        if (bn && strcmp(bn, "Sky-iOS-Gold") == 0) gold = base;
        if (bn && (strcmp(bn, "Sky") == 0 || strncmp(bn, "Sky-iOS", 7) == 0)) prefix = base;
        if (tsz > biggest_sz) { biggest_sz = tsz; biggest = base; }
        if (cfg->image_name[0] == 0) {
            if (mh->filetype == MH_EXECUTE) { exact = base; break; }
        } else if (bn && strcmp(bn, cfg->image_name) == 0) {
            exact = base;
            break;
        }
    }
    uint64_t base = exact;
    if (!base && cfg->auto_site) {
        /* 兼容旧 cfg（IMAGE_NAME=Sky / 留空）与 LiveContainer 改名后的 Sky-iOS-Gold */
        if (gold) base = gold;
        else if (prefix) base = prefix;
        else if (biggest && biggest_sz >= 0x1800000ULL) base = biggest;   /* >24MB __TEXT 的最大镜像 */
    }
    const char *pick = "none";
    if (base) {
        if (exact && base == exact) pick = "name";
        else if (gold && base == gold) pick = "gold";
        else if (prefix && base == prefix) pick = "prefix";
        else pick = "big";
    }
    snprintf(g_imginfo, sizeof(g_imginfo), "img n=%u pick=%s base=%llX auto=%d",
             (unsigned)n, pick, (unsigned long long)base, (int)cfg->auto_site);
    if (image_base_out) *image_base_out = base;
    if (!base) return 0;

    if (cfg->pattern[0]) {
        uint8_t pat[256], mask[256];
        int plen = parse_pattern(cfg->pattern, pat, mask, 256);
        if (plen <= 0) return 0;
        uint64_t tsz = mh_text_vmsize((const struct mach_header_64 *)(uintptr_t)base);
        return scan_pattern(base, tsz ? tsz : 0x400000, pat, mask, plen);
    }
    return cfg->site_rva ? (base + cfg->site_rva) : 0;
}

/* ============================================================== 看门狗 / 状态输出 */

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
    fprintf(fp, "act=%s bind_idx=%d binds=%llu objB=%016llX anti_detect=%d auto_site=%d rej='%s'\n",
            sky_act_name(c->act), c->bind_idx, (unsigned long long)s->binds,
            (unsigned long long)s->objB, c->anti_detect, c->auto_site, c->rej);
    fprintf(fp, "exc_port=%d vt_rva=%llX q_vt_rva=%llX q_off=%llX q_name_off=%llX\n",
            (int)g_exc_ready, (unsigned long long)c->cage_b_vt_rva,
            (unsigned long long)c->cage_q_vt_rva,
            (unsigned long long)c->q_off, (unsigned long long)c->q_name_off);
    fprintf(fp, "auto=on:%d locked:%d group:%d cycles:%d cands:%d timeout:%d\n",
            (int)g_probe_on, (int)g_probe_locked, (int)g_probe_group,
            (int)g_probe_cycles, (int)g_cand_n, (int)g_probe_timeout);
    fprintf(fp, "diag='%s'\n", g_diag);
    int printed = 0;
    for (int i = 0; i < g_cand_n && i < SKY_PROBE_MAX; i++) {
        const SkyProbeCand *pc = &g_cand[i];
        if (pc->hits || pc->have_prop) {
            fprintf(fp, "cand%d rva=%06llX hits=%llu vt=%llX qvt=%llX qoff=%llX noff=%llX prop=%d prio=%d name='%s'\n",
                    i, (unsigned long long)pc->rva, (unsigned long long)pc->hits,
                    (unsigned long long)pc->b_vt_rva, (unsigned long long)pc->q_vt_rva,
                    (unsigned long long)pc->q_off, (unsigned long long)pc->name_off,
                    pc->have_prop, pc->prop_prio, pc->name);
            if (++printed >= 10) break;
        }
    }
    fprintf(fp, "ui='%s'\n", sky_ui_diag());
    fflush(fp);
    fclose(fp);
}

static void *watchdog_thread(void *arg)
{
    SkyHookEnv *env = (SkyHookEnv *)arg;
    g_watch_tid = cur_tid();
    snprintf(g_diag, sizeof(g_diag), "watchdog running");
    uint64_t gen = 0;
    uint64_t last_state = 0;
    char stop_path[560];
    snprintf(stop_path, sizeof(stop_path), "%s", env->cfg->state_path);
    char *p = strstr(stop_path, "placehook_state.txt");
    if (p) memcpy(p, "placehook_stop.txt", 18);

    while (!env->state->stopping && !g_stop_flag) {
        env->state->uptime_ms = now_ms() - g_start_ms;
        if (access(stop_path, 0) == 0) {
            sky_hwbrk_stop();
            break;
        }
        if (sky_cfg_reload_if_changed(env->cfg, &gen)) {
            env->state->cfg_gen = gen;
            uint64_t ib = 0;
            uint64_t new_site = sky_resolve_site(env->cfg, &ib);
            if (new_site && !site_looks_valid(new_site) && env->cfg->auto_site) {
                new_site = 0;   /* 旧 RVA 已失效（游戏更新）→ 回退自动探测 */
            }
            if (ib) env->image_base = ib;
            if (new_site) {
                if (new_site != env->site_addr || g_probe_on) {
                    if (g_probe_on) probe_abort(env);
                    if (ensure_exc_port()) {
                        if (env->cfg->anti_detect) sky_rebind_exception_ports(1);
                        apply_single_site(env, new_site);
                    }
                }
            } else if (g_probe_on) {
                /* 探测进行中：不因配置重载而打断 */
            } else {
                if (env->site_addr) apply_single_site(env, 0);
                if (env->cfg->auto_site && env->image_base && ensure_exc_port()) {
                    probe_init(env);
                }
            }
        }

        /*
         * v1.3.56：启动期可能早于游戏镜像加载，或瞬时注册失败；
         * 只要还没进入探测/锁定，就定期重试“解析镜像 → 扫描候选 → 武装探测”。
         * 修复前只在启动那一刻尝试一次，失败后永远 armed=0。
         */
        if (!g_probe_on && !g_probe_locked && !g_probe_timeout &&
            env->cfg->auto_site && !env->site_addr) {
            uint64_t now = now_ms();
            uint64_t interval = (g_probe_tries < 6) ? 1000ULL : 10000ULL;
            if (now - g_probe_last_try >= interval) {
                g_probe_last_try = now;
                g_probe_tries++;
                if (!g_exc_ready) ensure_exc_port();
                if (g_exc_ready) {
                    uint64_t ib = 0;
                    uint64_t ns = sky_resolve_site(env->cfg, &ib);
                    if (ib) env->image_base = ib;
                    if (!env->image_base) {
                        snprintf(g_diag, sizeof(g_diag), "waiting game image (try %d)", g_probe_tries);
                    } else if (ns && site_looks_valid(ns)) {
                        apply_single_site(env, ns);
                    } else {
                        probe_init(env);
                    }
                } else {
                    snprintf(g_diag, sizeof(g_diag), "exc port not ready (try %d)", g_probe_tries);
                }
            }
        }

        if (g_probe_on) {
            probe_tick(env);
        } else if (env->site_addr && g_exc_ready) {
            /* 单站点模式：给新线程补装断点 */
            int slot = env->cfg->brk_slot;
            if (slot < 0 || slot >= SKY_HW_SLOTS) slot = 0;
            if (__atomic_load_n(&g_slot_site[slot], __ATOMIC_ACQUIRE) != env->site_addr) {
                apply_single_site(env, env->site_addr);
            } else {
                uint64_t sites[SKY_HW_SLOTS];
                memset(sites, 0, sizeof(sites));
                sites[slot] = env->site_addr;
                apply_slots_all(env, sites, 0);
            }
        }

        uint64_t t = now_ms();
        if (t - last_state >= 500) {
            write_state(env);
            last_state = t;
        }
        usleep(300000);
    }
    write_state(env);
    return NULL;
}

int sky_hwbrk_arm_all(SkyHookEnv *env)
{
    if (!env || !env->cfg || !env->state) return 0;
    if (g_probe_on || !env->site_addr) return 0;
    int slot = env->cfg->brk_slot;
    if (slot < 0 || slot >= SKY_HW_SLOTS) slot = 0;
    if (__atomic_load_n(&g_slot_site[slot], __ATOMIC_ACQUIRE) != env->site_addr) {
        apply_single_site(env, env->site_addr);
        return 1;
    }
    uint64_t sites[SKY_HW_SLOTS];
    memset(sites, 0, sizeof(sites));
    sites[slot] = env->site_addr;
    int ok = apply_slots_all(env, sites, 0);
    if (ok > 0) env->state->armed = 1;
    return ok > 0;
}

const char *sky_hwbrk_diag(void)
{
    static char buf[320];
    snprintf(buf, sizeof(buf), "%s\n%s\n%s", g_imginfo, sky_dir_note(), g_diag);
    return buf;
}

int sky_hwbrk_start(SkyHookEnv *env)
{
    if (!env || !env->cfg || !env->state) return 0;
    if (g_env) return 1;
    g_env = env;
    g_start_ms = now_ms();
    g_stop_flag = 0;
    g_probe_on = 0;
    g_probe_locked = 0;
    g_probe_transition = 0;
    g_probe_timeout = 0;
    g_probe_tries = 0;
    g_probe_last_try = 0;
    snprintf(g_diag, sizeof(g_diag), "boot");
    env->state->exc_ready = 0;
    env->state->cand_n = 0;
    env->state->probe_on = 0;
    env->state->probe_locked = 0;
    env->state->probe_timeout = 0;
    memset(g_step, 0, sizeof(g_step));
    memset(g_slot_site, 0, sizeof(g_slot_site));
    for (int s = 0; s < SKY_PROBE_SLOTS; s++) g_slot_cand[s] = -1;

    env->mem_read = ios_mem_read;
    env->mem_write = ios_mem_write;
    env->site_addr = sky_resolve_site(env->cfg, &env->image_base);

    if (env->site_addr && env->cfg->auto_site && !site_looks_valid(env->site_addr)) {
        env->site_addr = 0;   /* 显式 SITE_RVA 与当前二进制不符 → 自动探测 */
    }
    snprintf(g_diag, sizeof(g_diag), "start site=%llX base=%llX auto=%d",
             (unsigned long long)env->site_addr, (unsigned long long)env->image_base,
             (int)env->cfg->auto_site);
    if (env->site_addr) {
        if (ensure_exc_port()) {
            if (env->cfg->anti_detect) sky_rebind_exception_ports(1);
            apply_single_site(env, env->site_addr);
        }
    } else if (env->cfg->auto_site && env->image_base) {
        if (ensure_exc_port()) probe_init(env);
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
    if (g_probe_on) {
        probe_abort(env);
    } else {
        g_probe_transition = 1;
        __sync_synchronize();
        for (int i = 0; i < SKY_HW_SLOTS; i++) __atomic_store_n(&g_slot_site[i], 0, __ATOMIC_RELEASE);
        uint64_t zero[SKY_HW_SLOTS];
        memset(zero, 0, sizeof(zero));
        apply_slots_all(env, zero, 1);
        usleep(12000);
        g_probe_transition = 0;
    }
    if (g_exc_ready) {
        exc_clear_ports();
        sky_rebind_exception_ports(0);
        g_exc_ready = 0;
        g_exc_mode = 0;
        if (env->state) env->state->exc_ready = 0;
    }
    env->state->armed = 0;
}

#endif /* SKY_TARGET_APPLE */
