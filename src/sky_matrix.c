/*
 * sky_matrix.c - 4x4 世界矩阵变换（逐行移植自 PC 版 plh_transform）
 */
#if SKY_HAS_APPLE_SDK || !defined(SKY_CROSS_IOS)
#  include <math.h>
#  include <string.h>
#endif
#include "sky_libc.h"
#include "sky_matrix.h"

#define SKY_DEG2RAD 0.01745329252f

float sky_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int sky_matrix_valid(const float m[16])
{
    for (int i = 0; i < 16; i++) {
        if (!(m[i] >= -1.0e7f && m[i] <= 1.0e7f)) return 0;
    }
    return 1;
}

int sky_transform(float m[16], const SkyCfg *cf, SkyMatrixCtx *ctx, int *reason)
{
    float sx = cf->sx > 0.0f ? cf->sx : cf->scale;
    float sy = cf->sy > 0.0f ? cf->sy : cf->scale;
    float sz = cf->sz > 0.0f ? cf->sz : cf->scale;
    int rot = (cf->yaw != 0.0f || cf->pitch != 0.0f || cf->roll != 0.0f);
    int off = (cf->dx != 0.0f || cf->dy != 0.0f || cf->dz != 0.0f);

    int dummy_reason = 0;
    if (!reason) reason = &dummy_reason;
    if (sx == 1.0f && sy == 1.0f && sz == 1.0f && !rot && !off) {
        *reason = SKY_REASON_NOOP;
        return 0;
    }

    /* 1) 新鲜判定：3 行 3D 模长都在 1 ± 5% */
    for (int r = 0; r < 3; r++) {
        float x = m[r * 4], y = m[r * 4 + 1], z = m[r * 4 + 2];
        float n = sqrtf(x * x + y * y + z * z);
        if (n < 1.0f - SKY_FRESH_TOL || n > 1.0f + SKY_FRESH_TOL) {
            *reason = SKY_REASON_NOTFRESH;
            return 0;
        }
    }

    /* 2) 上次输出反馈 -> 跳过（与 PC 版判定条件完全一致） */
    if (ctx && ctx->have_last) {
        int oeq = 1;
        for (int i = 0; i < 9; i++) {
            if (m[(i / 3) * 4 + (i % 3)] != ctx->last_orient[i]) { oeq = 0; break; }
        }
        if (oeq) {
            int teq = (m[12] == ctx->last_t[0] &&
                       m[13] == ctx->last_t[1] &&
                       m[14] == ctx->last_t[2]);
            if (teq) { *reason = SKY_REASON_ORIENT; return 0; }
            if (rot) { *reason = SKY_REASON_ORIENT; return 0; }
        }
    }

    /* 3) 逐行 缩放 -> YAW -> PITCH -> ROLL */
    float cy = cosf(cf->yaw * SKY_DEG2RAD),  sy_ = sinf(cf->yaw * SKY_DEG2RAD);
    float cp = cosf(cf->pitch * SKY_DEG2RAD), sp  = sinf(cf->pitch * SKY_DEG2RAD);
    float cr = cosf(cf->roll * SKY_DEG2RAD),  sr  = sinf(cf->roll * SKY_DEG2RAD);

    for (int r = 0; r < 3; r++) {
        float x = m[r * 4] * sx;
        float y = m[r * 4 + 1] * sy;
        float z = m[r * 4 + 2] * sz;
        if (rot) {
            if (cf->yaw != 0.0f) {
                float nx = x * cy + z * sy_;
                float nz = -x * sy_ + z * cy;
                x = nx; z = nz;
            }
            if (cf->pitch != 0.0f) {
                float ny = y * cp - z * sp;
                float nz = y * sp + z * cp;
                y = ny; z = nz;
            }
            if (cf->roll != 0.0f) {
                float nx = x * cr - y * sr;
                float ny = x * sr + y * cr;
                x = nx; y = ny;
            }
        }
        m[r * 4] = x; m[r * 4 + 1] = y; m[r * 4 + 2] = z;
    }
    if (off) {
        m[12] += cf->dx;
        m[13] += cf->dy;
        m[14] += cf->dz;
    }
    return 1;
}

void sky_record_last(SkyMatrixCtx *ctx, const float m[16])
{
    if (!ctx) return;
    for (int i = 0; i < 9; i++) ctx->last_orient[i] = m[(i / 3) * 4 + (i % 3)];
    ctx->last_t[0] = m[12];
    ctx->last_t[1] = m[13];
    ctx->last_t[2] = m[14];
    ctx->have_last = 1;
}

int sky_name_match(const char *name, const char *filt)
{
    if (!filt || !filt[0]) return 1;
    if (!name) return 0;
    size_t fl = strlen(filt);
    for (const char *p = name; *p; p++) {
        size_t k = 0;
        while (k < fl && p[k]) {
            char a = p[k], b = filt[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            k++;
        }
        if (k == fl) return 1;
    }
    return 0;
}
