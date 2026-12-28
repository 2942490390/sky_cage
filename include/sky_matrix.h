/*
 * sky_matrix.h - 4x4 世界矩阵变换（移植自 PC 版 plh_transform）
 *
 * 逐行执行 缩放 -> YAW(绕竖直) -> PITCH -> ROLL，再对平移行 [12..14] 加增量；
 * 附带 PC 版相同的「新鲜判定」与「上次输出反馈」幂等保护，防止重复叠加。
 */
#ifndef SKY_MATRIX_H
#define SKY_MATRIX_H

#include "sky_config.h"

/* reason: 1=notfresh 2=bad 3=feedback/orient 4=noop */
#define SKY_REASON_NOTFRESH  1
#define SKY_REASON_BAD       2
#define SKY_REASON_ORIENT    3
#define SKY_REASON_NOOP      4

typedef struct {
    int   have_last;
    float last_orient[9];
    float last_t[3];
} SkyMatrixCtx;

int  sky_matrix_valid(const float m[16]);
int  sky_transform(float m[16], const SkyCfg *cf, SkyMatrixCtx *ctx, int *reason);
void sky_record_last(SkyMatrixCtx *ctx, const float m[16]);
int  sky_name_match(const char *name, const char *filt);
float sky_clampf(float v, float lo, float hi);

#endif /* SKY_MATRIX_H */
