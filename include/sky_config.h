/*
 * sky_config.h - sky_cage iOS 配置 / 状态结构
 *
 * 键名与 PC 版 placehook.cfg 保持兼容（ENABLED / SCALE / SCALE_X/Y/Z / YAW / PITCH /
 * ROLL / DX / DY / DZ / FILTER / ACT / ACT_* / BIND_* / PRESET_* / LOCK_* ...），
 * 另增加 iOS 硬件断点定位所需的 IMAGE_NAME / SITE_RVA / PATTERN / OBJ_REG / MTX_REG 等键。
 */
#ifndef SKY_CONFIG_H
#define SKY_CONFIG_H

#include <stdint.h>
#include "sky_mach.h"

#define SKY_VER          "1.3.58-ios"
#define SKY_FRESH_TOL    0.05f
#define SKY_BIND_MAX     32
#define SKY_MAXLD        4096
#define SKY_NEW_WIN_MS   3000

/* ACT 动作枚举（与 PC 版 sky_placehook.cpp 一致） */
enum {
    SKY_ACT_NONE = 0,
    SKY_ACT_MOVE,
    SKY_ACT_FREEZE,
    SKY_ACT_SPACE,
    SKY_ACT_RESTORE,
    SKY_ACT_UP,
    SKY_ACT_SELF,
    SKY_ACT_TRACK,
    SKY_ACT_PRESET,
    SKY_ACT_SEEK,
    SKY_ACT_CYCLE
};

typedef struct {
    /* ---- 核心 4x4 世界矩阵变换（与 PC 版 plh_transform 完全等价） ---- */
    int   enabled;
    float scale;
    float sx, sy, sz;
    float yaw, pitch, roll;
    float dx, dy, dz;
    int   filter_en;
    char  filter[64];
    int   log_apply;

    /* ---- iOS 硬件断点定位 / 上下文解析 ---- */
    char     image_name[128];      /* 目标主镜像名，默认 "Sky-iOS-Gold"；空=任意 MH_EXECUTE */
    uint64_t site_rva;             /* 矩阵写入入口指令的 RVA（相对 __TEXT vmaddr）；0 且 AUTO_SITE=1 时自动探测 */
    char     pattern[256];         /* 可选字节模式："??" 通配，优先于 SITE_RVA */
    int      obj_reg;              /* 承载对象 base(B) 的寄存器 xN，默认 0 */
    int      mtx_reg;              /* 承载矩阵地址的寄存器 xN，默认 1 */
    int      matrix_mode;          /* 0=MTX_REG 直接为 4x4 指针；1=MTX_REG+MTX_OFF */
    uint64_t mtx_off;
    uint64_t q_off;                /* B+Q_OFF -> Q，默认 0x128 */
    uint64_t q_name_off;           /* Q+Q_NAME_OFF -> 名字内联串，默认 0x70 */
    uint64_t cage_b_vt_rva;        /* 笼子 B 的 vtable RVA 白名单 */
    uint64_t cage_q_vt_rva;        /* 笼子 Q 的 vtable RVA 白名单 */
    int      brk_slot;             /* 使用 BVR[n]/BCR[n]，默认 0 */
    uint64_t bcr_value;            /* 默认 0x1e5 */
    int      anti_detect;          /* 1=重绑定 task/thread_get_exception_ports */
    int      auto_site;            /* 1=未配置 SITE_RVA 时自动扫描并探测矩阵 setter 站点（默认 1） */

    /* ---- 行为层（ACT / 绑定 / 校验 / 门控） ---- */
    int   act;
    float ax, ay, az;
    float aheight;
    int   adelay;
    int   alocal;
    int   atarget;
    int   acycle_ms;
    uint64_t act_off_t;            /* B+ACT_OFF_T 世界平移三元组，默认 0x60 */
    uint64_t q_local_off;          /* Q+Q_LOCAL_OFF 本地坐标，默认 0x1D0 */
    int   bind_idx;
    int   bind_auto_new;
    int   bind_clr;
    int   fg_only;
    int   verify;
    float speed;
    float px, py, pz;

    /* ---- PC 版菜单/快捷键/锁定/骑乘/ESP 兼容键（在 iOS 上用于状态与矩阵/行为层） ---- */
    float track_radius;
    uint32_t lock_id;
    int   preview, size_shell, size_doll, size_local, spin;
    float cage_slider;
    int   hk_enable, hk_fg_only, hk_f1, hk_r, hk_f, hk_v, hk_f4, hk_f5, hk_f7, hk_g;
    int   lockx, locky, lockz;
    float lockxv, lockyv, lockzv;
    int   lock_follow;
    int   ride_on, ride_princess;
    uint32_t ride_id;
    float ride_dy, ride_fwd;
    int   nosit_on, antikick_on;
    float antikick_r, nosit_lift;
    int   esp_cage, esp_self, esp_players, esp_draw_all, esp_box, esp_name, esp_dist;
    int   esp_effect_flags, esp_room, esp_slotinfo, esp_center, esp_info;
    float esp_thick, esp_loc, esp_ratio, esp_height, esp_max_dist, esp_range;
    int   fc_on;
    float fc_speed;

    char  rej[96];
    char  cfg_path[512];
    char  log_path[512];
    char  state_path[512];
} SkyCfg;

typedef struct {
    volatile uint64_t hits;
    volatile uint64_t applied;
    volatile uint64_t skip_notfresh;
    volatile uint64_t skip_orient;
    volatile uint64_t skip_disabled;
    volatile uint64_t skip_filter;
    volatile uint64_t skip_noop;
    volatile uint64_t bad;
    volatile uint64_t wrfail;
    volatile uint64_t verify_fail;
    volatile uint64_t rej_target;
    volatile uint64_t rej_bind;
    volatile uint64_t act_writes;
    volatile uint64_t act_fails;
    volatile uint64_t armed_threads;
    volatile uint64_t arm_fails;
    volatile int      exc_ready;      /* Mach 异常端口是否就绪 */
    volatile int      cand_n;         /* 自动探测扫描到的候选站点数 */
    volatile int      probe_on;       /* 探测层是否运行 */
    volatile int      probe_locked;   /* 是否已锁定站点 */
    volatile int      probe_timeout;  /* 探测超时已放弃 */
    volatile uint64_t exc_received;
    volatile uint64_t exc_stepover;
    volatile uint64_t exc_unhandled;
    volatile uint64_t cfg_gen;
    volatile uint64_t uptime_ms;
    volatile uint64_t binds;
    volatile int      bind_idx;
    volatile uint64_t objB;
    volatile uint64_t last_site;
    volatile int      armed;
    volatile int      stopping;
} SkyState;

void sky_cfg_init(SkyCfg *c);           /* 填充默认值（等价于 PC 版 cfg_default） */
int  sky_cfg_load(SkyCfg *c, const char *path, char *rej, size_t rejsz);
int  sky_cfg_reload_if_changed(SkyCfg *c, uint64_t *gen);
int  sky_cfg_save(const SkyCfg *c, const char *path);
const char *sky_act_name(int act);

#endif /* SKY_CONFIG_H */
