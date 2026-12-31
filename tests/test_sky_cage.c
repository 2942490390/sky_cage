/*
 * test_sky_cage.c - 宿主可运行的插件核心逻辑单元测试
 *
 * 覆盖：配置解析/热重载夹取、4x4 矩阵变换（与 PC 版公式逐项对齐）、
 *       新鲜判定/反馈幂等、硬件断点命中回调全路径（过滤/白名单/坏矩阵/写失败）。
 * 编译： make test (或参考 Makefile 中的测试命令)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "sky_config.h"
#include "sky_matrix.h"
#include "sky_hwbrk.h"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d] %s\n", __FILE__, __LINE__, msg); } \
} while (0)
#define NEAR(a, b) (fabsf((a) - (b)) < 1e-3f)

static void identity(float m[16])
{
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* 模拟游戏内存：1 个 B 对象 + 1 个 Q 对象 + 1 个 4x4 矩阵 + 名字串 */
static uint8_t  g_mem[4096];
static int      g_fail_write = 0;
static int      g_reads = 0, g_writes = 0;

static int mock_read(uintptr_t addr, void *out, size_t len)
{
    g_reads++;
    if (addr >= 0x10000ULL && addr - 0x10000ULL + len <= sizeof(g_mem)) {
        memcpy(out, g_mem + (addr - 0x10000ULL), len);
        return 1;
    }
    return 0;
}
static int mock_write(uintptr_t addr, const void *in, size_t len)
{
    g_writes++;
    if (g_fail_write) return 0;
    if (addr >= 0x10000ULL && addr - 0x10000ULL + len <= sizeof(g_mem)) {
        memcpy(g_mem + (addr - 0x10000ULL), in, len);
        return 1;
    }
    return 0;
}

static void test_config(void)
{
    SkyCfg c;
    sky_cfg_init(&c);
    CHECK(c.enabled == 1 && NEAR(c.scale, 1.21f), "cfg default enabled/scale");
    CHECK(c.brk_slot == 0 && c.bcr_value == 0x1e5ULL, "cfg default BCR");
    CHECK(strcmp(c.image_name, "Sky-iOS-Gold") == 0 && c.auto_site == 1, "cfg default image name/auto_site");
    CHECK(c.act == SKY_ACT_CYCLE && NEAR(c.aheight, -1.5f), "cfg default ACT");

    const char *path = "/tmp/sky_cage_test.cfg";
    FILE *fp = fopen(path, "w");
    fprintf(fp,
        "# test cfg\n"
        "ENABLED=1\nSCALE=1.5\nSCALE_X=2.0\nSCALE_Y=0\nSCALE_Z=3.0\n"
        "YAW=90\nPITCH=0\nROLL=0\nDX=1.25\nDY=-2.5\nDZ=3.75\n"
        "FILTER=PuzzleCage\nLOG_APPLY=8\nACT=SEEK\nACT_SPEED=99\n"
        "IMAGE_NAME=SkyApp\nSITE_RVA=0x123456\nOBJ_REG=2\nMTX_REG=3\n"
        "BCR_VALUE=0x79\nANTI_DETECT=0\nUNKNOWN_KEY=42\n");
    fclose(fp);
    char rej[96];
    int ok = sky_cfg_load(&c, path, rej, sizeof(rej));
    CHECK(ok == 1, "cfg_load returns 1");
    CHECK(NEAR(c.scale, 1.5f) && NEAR(c.sx, 2.0f) && c.sy == 0.0f && NEAR(c.sz, 3.0f),
          "cfg non-uniform scale (SCALE_Y=0 uses SCALE at transform time)");
    CHECK(NEAR(c.yaw, 90.0f) && NEAR(c.dx, 1.25f) && NEAR(c.dy, -2.5f) && NEAR(c.dz, 3.75f),
          "cfg rotation/translation");
    CHECK(c.filter_en && strcmp(c.filter, "PuzzleCage") == 0, "cfg filter");
    CHECK(c.act == SKY_ACT_SEEK, "cfg ACT=SEEK");
    CHECK(NEAR(c.speed, 20.0f), "cfg ACT_SPEED clamped to 20");
    CHECK(strcmp(c.image_name, "SkyApp") == 0 && c.site_rva == 0x123456, "cfg iOS site");
    CHECK(c.obj_reg == 2 && c.mtx_reg == 3 && c.bcr_value == 0x79, "cfg ARM64 regs/BCR");
    CHECK(c.anti_detect == 0, "cfg ANTI_DETECT=0");

    /* SCALE 越界夹取 */
    fp = fopen(path, "w");
    fprintf(fp, "SCALE=999\n");
    fclose(fp);
    sky_cfg_load(&c, path, rej, sizeof(rej));
    CHECK(NEAR(c.scale, 1.0f) && strstr(rej, "SCALE") != NULL, "SCALE out-of-range -> 1.0 + rej");
    remove(path);
}

static void test_matrix(void)
{
    SkyCfg c; sky_cfg_init(&c);
    SkyMatrixCtx ctx; memset(&ctx, 0, sizeof(ctx));
    float m[16];
    int reason;

    /* 1) 均匀缩放 */
    identity(m);
    c.scale = 1.21f; c.sx = c.sy = c.sz = 0; c.yaw = c.pitch = c.roll = 0; c.dx = c.dy = c.dz = 0;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "uniform scale applied");
    CHECK(NEAR(m[0], 1.21f) && NEAR(m[5], 1.21f) && NEAR(m[10], 1.21f), "uniform scale values");
    sky_record_last(&ctx, m);

    /* 2) 反馈幂等：把上次输出回灌 -> 必须拒绝 */
    float before[16]; memcpy(before, m, 64);
    CHECK(sky_transform(m, &c, &ctx, &reason) == 0 && reason == SKY_REASON_NOTFRESH,
          "scaled feedback rejected by freshness check (first line of defense)");
    CHECK(memcmp(before, m, 64) == 0, "feedback matrix untouched");

    /* 3) 新鲜判定：行模长偏离 1 超过 5% */
    identity(m); m[0] = 1.20f;
    memset(&ctx, 0, sizeof(ctx));
    CHECK(sky_transform(m, &c, &ctx, &reason) == 0 && reason == SKY_REASON_NOTFRESH,
          "not-fresh rejected");

    /* 4) 非均匀缩放 + 平移 */
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.scale = 1.0f; c.sx = 2.0f; c.sy = 1.5f; c.sz = 0.5f;
    c.dx = 10.0f; c.dy = -3.0f; c.dz = 7.0f;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "non-uniform + offset applied");
    CHECK(NEAR(m[0], 2.0f) && NEAR(m[5], 1.5f) && NEAR(m[10], 0.5f), "non-uniform values");
    CHECK(NEAR(m[12], 10.0f) && NEAR(m[13], -3.0f) && NEAR(m[14], 7.0f), "offset values");

    /* 5) YAW=90° 与 PC 版公式一致：x'=x*c+z*s, z'=-x*s+z*c */
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.sx = c.sy = c.sz = 0; c.dx = c.dy = c.dz = 0;
    c.yaw = 90.0f; c.pitch = c.roll = 0;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "yaw applied");
    CHECK(NEAR(m[0], 0.0f) && NEAR(m[2], -1.0f) && NEAR(m[8], 1.0f) && NEAR(m[10], 0.0f),
          "yaw 90 matches PC rotation convention");

    /* 6) PITCH / ROLL */
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.yaw = 0; c.pitch = 90.0f; c.roll = 0;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "pitch applied");
    CHECK(NEAR(m[5], 0.0f) && NEAR(m[6], 1.0f) && NEAR(m[9], -1.0f) && NEAR(m[10], 0.0f),
          "pitch 90 values");
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.pitch = 0; c.roll = 90.0f;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "roll applied");
    CHECK(NEAR(m[0], 0.0f) && NEAR(m[1], 1.0f) && NEAR(m[4], -1.0f) && NEAR(m[5], 0.0f),
          "roll 90 values");

    /* 6b) 纯旋转反馈：行模长仍为 1，由上次输出比对拦截（skip_orient） */
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.yaw = 90.0f;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 1, "rotation feedback setup");
    sky_record_last(&ctx, m);
    CHECK(sky_transform(m, &c, &ctx, &reason) == 0 && reason == SKY_REASON_ORIENT,
          "rotation-only feedback rejected (skip_orient)");

    /* 7) noop */
    identity(m); memset(&ctx, 0, sizeof(ctx));
    c.yaw = c.pitch = c.roll = 0;
    CHECK(sky_transform(m, &c, &ctx, &reason) == 0 && reason == SKY_REASON_NOOP, "noop skip");

    /* 8) 名字过滤 */
    CHECK(sky_name_match("Prop_PuzzleCage_07", "puzzlecage") == 1, "case-insensitive substring");
    CHECK(sky_name_match("Prop_Table", "cage") == 0, "non-matching name");
    CHECK(sky_name_match("Anything", "") == 1, "empty filter matches all");
}

static int test_breakpoint_handler(void)
{
    SkyCfg c; sky_cfg_init(&c);
    SkyState st; memset(&st, 0, sizeof(st));
    SkyHookEnv env; memset(&env, 0, sizeof(env));
    env.cfg = &c; env.state = &st;
    env.mem_read = mock_read; env.mem_write = mock_write;
    env.site_addr = 0x1000;
    env.image_base = 0x8000;

    /* 布置模拟内存 */
    memset(g_mem, 0, sizeof(g_mem));
    uintptr_t B = 0x10000 + 0x100;
    uintptr_t Q = 0x10000 + 0x200;
    uintptr_t M = 0x10000 + 0x400;
    uintptr_t NM = 0x10000 + 0x500;
    *(uint64_t *)(g_mem + (B - 0x10000)) = env.image_base + c.cage_b_vt_rva;
    *(uint64_t *)(g_mem + (B + c.q_off - 0x10000)) = Q;
    *(uint64_t *)(g_mem + (Q - 0x10000)) = env.image_base + c.cage_q_vt_rva;
    strcpy((char *)(g_mem + (Q + c.q_name_off - 0x10000)), "Prop_PuzzleCage");
    float ident[16]; identity(ident);
    memcpy(g_mem + (M - 0x10000), ident, 64);

    SkyRegs r; memset(&r, 0, sizeof(r));
    r.pc = env.site_addr;
    r.thread_port = 1234;
    r.x[c.obj_reg] = B;
    r.x[c.mtx_reg] = M;
    c.scale = 1.5f; c.dx = 2.0f;

    /* 1) 正常命中 */
    int reason = 0;
    CHECK(sky_handle_breakpoint(&env, &r, &reason) == 1, "breakpoint handled");
    CHECK(st.hits == 1 && st.applied == 1, "hits/applied counters");
    float out[16];
    memcpy(out, g_mem + (M - 0x10000), 64);
    CHECK(NEAR(out[0], 1.5f) && NEAR(out[12], 2.0f), "matrix transformed in memory");
    CHECK(st.binds == 1 && st.objB == B, "cage bound via vt whitelist");

    /* 2) 回灌防重复（新构造一份同样的 fresh 矩阵，但上次输出相同 -> orient 跳过） */
    memcpy(g_mem + (M - 0x10000), out, 64);
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.skip_notfresh == 1 && st.applied == 1, "scaled feedback skip on second hit");

    /* 3) PC 不匹配 -> 放行 */
    r.pc = 0x2000;
    CHECK(sky_handle_breakpoint(&env, &r, &reason) == 0, "other PC passed through");

    /* 4) ENABLED=0 */
    r.pc = env.site_addr; c.enabled = 0;
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.skip_disabled == 1, "disabled skip");
    c.enabled = 1;

    /* 5) FILTER 不匹配 */
    c.filter_en = 1; strcpy(c.filter, "Table");
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.skip_filter == 1, "filter skip");
    c.filter_en = 0;

    /* 6) 坏矩阵 */
    memcpy(g_mem + (M - 0x10000), ident, 64);
    ((float *)(g_mem + (M - 0x10000)))[0] = 1e9f;
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.bad == 1, "bad matrix rejected");

    /* 7) 写失败 */
    memcpy(g_mem + (M - 0x10000), ident, 64);
    env.mctx.have_last = 0;
    g_fail_write = 1;
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.wrfail == 1, "write failure counted");
    g_fail_write = 0;

    /* 8) MATRIX_MODE=1 基址+偏移 */
    c.matrix_mode = 1; c.mtx_off = 0x10;
    env.mctx.have_last = 0;
    r.x[c.mtx_reg] = M - 0x10;
    memcpy(g_mem + (M - 0x10000), ident, 64);
    sky_handle_breakpoint(&env, &r, &reason);
    CHECK(st.applied == 2, "matrix_mode=1 base+offset resolved");

    (void)NM;
    CHECK(strcmp(sky_act_name(SKY_ACT_SEEK), "SEEK") == 0, "act name SEEK");
    printf("test_sky_cage: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

int main(void)
{
    test_config();
    test_matrix();
    return test_breakpoint_handler();
}
