/*
 * sky_config.c - placehook.cfg 解析 / 热重载 / 参数夹取
 *
 * 键名与 PC 版 v1.3.54 placehook.cfg 一致；缺失键保持 sky_cfg_init() 的默认值，
 * 因此旧 cfg 无需修改也可加载。
 */
#include "sky_config.h"
#include "sky_libc.h"
#include "sky_matrix.h"

static int parse_act(const char *v)
{
    static const struct { const char *name; int id; } tbl[] = {
        {"NONE", SKY_ACT_NONE}, {"MOVE", SKY_ACT_MOVE}, {"FREEZE", SKY_ACT_FREEZE},
        {"SPACE", SKY_ACT_SPACE}, {"RESTORE", SKY_ACT_RESTORE}, {"UP", SKY_ACT_UP},
        {"SELF", SKY_ACT_SELF}, {"TRACK", SKY_ACT_TRACK}, {"PRESET", SKY_ACT_PRESET},
        {"SEEK", SKY_ACT_SEEK}, {"CYCLE", SKY_ACT_CYCLE},
        {"0", SKY_ACT_NONE}, {"1", SKY_ACT_MOVE}, {"2", SKY_ACT_FREEZE},
        {"3", SKY_ACT_SPACE}, {"4", SKY_ACT_RESTORE}, {"5", SKY_ACT_UP},
        {"9", SKY_ACT_PRESET}, {"10", SKY_ACT_SEEK}, {"11", SKY_ACT_CYCLE}
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (strcmp(v, tbl[i].name) == 0) return tbl[i].id;
    }
    return SKY_ACT_NONE;
}

const char *sky_act_name(int act)
{
    static const char *names[] = {
        "NONE", "MOVE", "FREEZE", "SPACE", "RESTORE", "UP",
        "SELF", "TRACK", "PRESET", "SEEK", "CYCLE"
    };
    if (act < 0 || act > SKY_ACT_CYCLE) return "NONE";
    return names[act];
}

void sky_cfg_init(SkyCfg *c)
{
    memset(c, 0, sizeof(*c));
    /* PC 版 placehook.cfg v1.3.54 默认值 */
    c->enabled = 1;
    c->scale = 1.2100f;
    c->sx = c->sy = c->sz = 0.0f;
    c->yaw = c->pitch = c->roll = 0.0f;
    c->dx = c->dy = c->dz = 0.0f;
    c->log_apply = 16;
    c->act = SKY_ACT_CYCLE;
    c->aheight = -1.5f;
    c->adelay = 100;
    c->acycle_ms = 1000;
    c->bind_idx = 0;
    c->bind_auto_new = 1;
    c->fg_only = 0;
    c->verify = 1;
    c->speed = 8.0f;
    c->px = -179.0003509521f;
    c->py = 20.0782451630f;
    c->pz = -824.2474365234f;
    c->track_radius = 57.0f;
    c->spin = 1;
    c->cage_slider = 1.0f;
    c->hk_enable = 1;
    c->hk_fg_only = 1;
    c->hk_f4 = c->hk_f1 = c->hk_r = c->hk_f = c->hk_v = 1;
    c->hk_f5 = 1;
    c->hk_g = 1;
    c->ride_on = 1;
    c->ride_dy = 1.45f;
    c->ride_fwd = 0.55f;
    c->nosit_lift = 0.35f;
    c->antikick_r = 2.5f;
    c->esp_thick = 1.71f;
    c->esp_loc = 0.74f;
    c->esp_ratio = 0.62f;
    c->esp_height = 1.65f;
    c->fc_speed = 0.5f;

    /* iOS 硬件断点默认定位参数（需按目标 App 版本在 cfg 中覆盖） */
    strcpy(c->image_name, "Sky-iOS-Gold");  /* LiveContainer 下游戏主镜像名 */
    c->site_rva = 0;                 /* 0 且 AUTO_SITE=1 时由运行期自动探测 setter 站点 */
    c->pattern[0] = 0;
    c->obj_reg = 0;                  /* x0 = 对象 base B */
    c->mtx_reg = 1;                  /* x1 = 世界 4x4 指针 */
    c->matrix_mode = 0;
    c->mtx_off = 0;
    c->q_off = 0x128;
    c->q_name_off = 0x70;
    c->cage_b_vt_rva = 0x23EFF30ULL;
    c->cage_q_vt_rva = 0x241B510ULL;
    c->brk_slot = 0;
    c->bcr_value = SKY_BCR_IOS_DEFAULT;
    /* 默认关闭 GOT 重绑定反检测：对 chained fixups/arm64e 镜像存在风险，需显式开启 */
    c->anti_detect = 0;
    c->auto_site = 1;                /* 自动探测矩阵 setter 站点（SITE_RVA=0 时生效） */
    c->act_off_t = 0x60;
    c->q_local_off = 0x1D0;
}

static int set_str(char *dst, size_t sz, const char *v)
{
    size_t n = strlen(v);
    if (n >= sz) n = sz - 1;
    memcpy(dst, v, n);
    dst[n] = 0;
    return 0;
}

static void rej_note(char *rej, size_t sz, const char *fmt, ...)
{
    /* 保持最后一条拒绝原因，便于 state.txt 回显 */
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (rej && sz) set_str(rej, sz, buf);
}

int sky_cfg_load(SkyCfg *c, const char *path, char *rej, size_t rejsz)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    if (rej && rejsz) rej[0] = 0;
    char line[1024];
    uint64_t line_no = 0;

    while (fgets(line, sizeof(line), fp)) {
        line_no++;
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == ';' || *s == '\n' || *s == '\r' || !*s) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        /* 去掉 key 尾部空白 */
        char *ke = eq - 1;
        while (ke >= s && (*ke == ' ' || *ke == '\t')) *ke-- = 0;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        size_t vl = strlen(v);
        while (vl && (v[vl - 1] == '\n' || v[vl - 1] == '\r' || v[vl - 1] == ' ' || v[vl - 1] == '\t')) {
            v[--vl] = 0;
        }
        const char *k = s;
        float fv = (float)atof(v);
        int iv = atoi(v);
        uint64_t uv = strtoul(v, NULL, 0);

#define K(name) (strcmp(k, name) == 0)
        if      K("ENABLED")        c->enabled = iv != 0;
        else if K("SCALE")          c->scale = fv;
        else if K("SCALE_X")        c->sx = fv;
        else if K("SCALE_Y")        c->sy = fv;
        else if K("SCALE_Z")        c->sz = fv;
        else if K("YAW")            c->yaw = fv;
        else if K("PITCH")          c->pitch = fv;
        else if K("ROLL")           c->roll = fv;
        else if K("DX")             c->dx = fv;
        else if K("DY")             c->dy = fv;
        else if K("DZ")             c->dz = fv;
        else if K("FILTER") {       c->filter_en = (v[0] != 0); set_str(c->filter, sizeof(c->filter), v); }
        else if K("LOG_APPLY")      c->log_apply = iv;
        else if K("ACT")            c->act = parse_act(v);
        else if K("ACT_X")          c->ax = fv;
        else if K("ACT_Y")          c->ay = fv;
        else if K("ACT_Z")          c->az = fv;
        else if K("ACT_HEIGHT")     c->aheight = fv;
        else if K("ACT_DELAY_MS")   c->adelay = iv;
        else if K("ACT_LOCAL")      c->alocal = iv != 0;
        else if K("ACT_TARGET")     c->atarget = iv;
        else if K("ACT_CYCLE_MS")   c->acycle_ms = iv;
        else if K("ACT_SPEED")      c->speed = fv;
        else if K("ACT_OFF_T")      c->act_off_t = uv;
        else if K("Q_LOCAL_OFF")    c->q_local_off = uv;
        else if K("BIND_IDX")       c->bind_idx = iv;
        else if K("BIND_AUTO_NEW")  c->bind_auto_new = iv != 0;
        else if K("BIND_CLR")       c->bind_clr = iv != 0;
        else if K("FG_ONLY")        c->fg_only = iv != 0;
        else if K("VERIFY")         c->verify = iv != 0;
        else if K("PRESET_X")       c->px = fv;
        else if K("PRESET_Y")       c->py = fv;
        else if K("PRESET_Z")       c->pz = fv;
        else if K("TRACK_RADIUS_PX") c->track_radius = fv;
        else if K("LOCK_ID")        c->lock_id = (uint32_t)uv;
        else if K("PREVIEW")        c->preview = iv != 0;
        else if K("SIZE_SHELL")     c->size_shell = iv != 0;
        else if K("SIZE_DOLL")      c->size_doll = iv != 0;
        else if K("SIZE_LOCAL")     c->size_local = iv != 0;
        else if K("SPIN")           c->spin = iv != 0;
        else if K("CAGE_SLIDER")    c->cage_slider = fv;
        else if K("HK_ENABLE")      c->hk_enable = iv != 0;
        else if K("HK_FG_ONLY")     c->hk_fg_only = iv != 0;
        else if K("HK_F1")          c->hk_f1 = iv != 0;
        else if K("HK_R")           c->hk_r = iv != 0;
        else if K("HK_F")           c->hk_f = iv != 0;
        else if K("HK_V")           c->hk_v = iv != 0;
        else if K("HK_F4")          c->hk_f4 = iv != 0;
        else if K("HK_F5")          c->hk_f5 = iv != 0;
        else if K("HK_F7")          c->hk_f7 = iv != 0;
        else if K("HK_G")           c->hk_g = iv != 0;
        else if K("LOCK_X")         c->lockx = iv != 0;
        else if K("LOCK_Y")         c->locky = iv != 0;
        else if K("LOCK_Z")         c->lockz = iv != 0;
        else if K("LOCK_XV")        c->lockxv = fv;
        else if K("LOCK_YV")        c->lockyv = fv;
        else if K("LOCK_ZV")        c->lockzv = fv;
        else if K("LOCK_FOLLOW")    c->lock_follow = iv != 0;
        else if K("RIDE_ON")        c->ride_on = iv != 0;
        else if K("RIDE_PRINCESS")  c->ride_princess = iv != 0;
        else if K("RIDE_ID")        c->ride_id = (uint32_t)uv;
        else if K("RIDE_DY")        c->ride_dy = fv;
        else if K("RIDE_FWD")       c->ride_fwd = fv;
        else if K("NO_SIT")         c->nosit_on = iv != 0;
        else if K("ANTI_KICK")      c->antikick_on = iv != 0;
        else if K("ANTI_KICK_R")    c->antikick_r = fv;
        else if K("ESP_CAGE")       c->esp_cage = iv != 0;
        else if K("ESP_SELF")       c->esp_self = iv != 0;
        else if K("ESP_PLAYERS")    c->esp_players = iv != 0;
        else if K("ESP_DRAW_ALL")   c->esp_draw_all = iv != 0;
        else if K("ESP_BOX")        c->esp_box = iv != 0;
        else if K("ESP_NAME")       c->esp_name = iv != 0;
        else if K("ESP_DIST")       c->esp_dist = iv != 0;
        else if K("FC_ON")          c->fc_on = iv != 0;
        else if K("FC_SPEED")       c->fc_speed = fv;
        /* ---- iOS 硬件断点定位参数 ---- */
        else if K("IMAGE_NAME")     set_str(c->image_name, sizeof(c->image_name), v);
        else if K("SITE_RVA")       c->site_rva = uv;
        else if K("PATTERN")        set_str(c->pattern, sizeof(c->pattern), v);
        else if K("OBJ_REG")        c->obj_reg = iv;
        else if K("MTX_REG")        c->mtx_reg = iv;
        else if K("MATRIX_MODE")    c->matrix_mode = iv;
        else if K("MTX_OFF")        c->mtx_off = uv;
        else if K("Q_OFF")          c->q_off = uv;
        else if K("Q_NAME_OFF")     c->q_name_off = uv;
        else if K("CAGE_B_VT_RVA")  c->cage_b_vt_rva = uv;
        else if K("CAGE_Q_VT_RVA")  c->cage_q_vt_rva = uv;
        else if K("BRK_SLOT")       c->brk_slot = iv;
        else if K("BCR_VALUE")      c->bcr_value = uv;
        else if K("ANTI_DETECT")    c->anti_detect = iv != 0;
        else if K("AUTO_SITE")      c->auto_site = iv != 0;
#undef K
    }
    fclose(fp);

    /* 夹取与合法性检查（对齐 PC 版 v1.3.0 安全夹取） */
    if (!(c->scale >= 0.01f && c->scale <= 50.0f)) {
        rej_note(rej, rejsz, "SCALE=%.3f out of [0.01,50] -> 1.0", c->scale);
        c->scale = 1.0f;
    }
    c->speed = sky_clampf(c->speed, 0.01f, 20.0f);
    c->track_radius = sky_clampf(c->track_radius, 1.0f, 2000.0f);
    c->adelay = (c->adelay < 20) ? 20 : ((c->adelay > 5000) ? 5000 : c->adelay);
    c->acycle_ms = (c->acycle_ms < 50) ? 50 : ((c->acycle_ms > 60000) ? 60000 : c->acycle_ms);
    c->obj_reg = (c->obj_reg >= 0 && c->obj_reg < 29) ? c->obj_reg : 0;
    c->mtx_reg = (c->mtx_reg >= 0 && c->mtx_reg < 29) ? c->mtx_reg : 1;
    c->brk_slot = (c->brk_slot >= 0 && c->brk_slot < 16) ? c->brk_slot : 0;
    c->matrix_mode = (c->matrix_mode == 1) ? 1 : 0;
    if (c->site_rva == 0 && !c->auto_site) {
        /* SITE_RVA=0 且 AUTO_SITE=0 会让插件完全惰性（ex/armed 永远为 0）；按自动探测运行 */
        c->auto_site = 1;
        rej_note(rej, rejsz, "AUTO_SITE=0 with SITE_RVA=0 -> auto on");
    }
    (void)line_no;
    return 1;
}

int sky_cfg_save(const SkyCfg *c, const char *path)
{
    if (!c || !path || !path[0]) return 0;
    FILE *fp = fopen(path, "w");
    if (!fp) return 0;
    fprintf(fp, "# placehook.cfg - sky_cage iOS %s (saved by panel)\n", SKY_VER);
    fprintf(fp, "IMAGE_NAME=%s\nSITE_RVA=0x%llX\nPATTERN=%s\n", c->image_name,
            (unsigned long long)c->site_rva, c->pattern);
    fprintf(fp, "OBJ_REG=%d\nMTX_REG=%d\nMATRIX_MODE=%d\nMTX_OFF=0x%llX\n",
            c->obj_reg, c->mtx_reg, c->matrix_mode, (unsigned long long)c->mtx_off);
    fprintf(fp, "Q_OFF=0x%llX\nQ_NAME_OFF=0x%llX\nCAGE_B_VT_RVA=0x%llX\nCAGE_Q_VT_RVA=0x%llX\n",
            (unsigned long long)c->q_off, (unsigned long long)c->q_name_off,
            (unsigned long long)c->cage_b_vt_rva, (unsigned long long)c->cage_q_vt_rva);
    fprintf(fp, "BRK_SLOT=%d\nBCR_VALUE=0x%llX\nANTI_DETECT=%d\nAUTO_SITE=%d\n",
            c->brk_slot, (unsigned long long)c->bcr_value, c->anti_detect, c->auto_site);
    fprintf(fp, "ENABLED=%d\nSCALE=%.4f\nSCALE_X=%.4f\nSCALE_Y=%.4f\nSCALE_Z=%.4f\n",
            c->enabled, c->scale, c->sx, c->sy, c->sz);
    fprintf(fp, "YAW=%.4f\nPITCH=%.4f\nROLL=%.4f\nDX=%.4f\nDY=%.4f\nDZ=%.4f\n",
            c->yaw, c->pitch, c->roll, c->dx, c->dy, c->dz);
    fprintf(fp, "FILTER=%s\nLOG_APPLY=%d\nACT=%s\nACT_X=%.4f\nACT_Y=%.4f\nACT_Z=%.4f\n",
            c->filter, c->log_apply, sky_act_name(c->act), c->ax, c->ay, c->az);
    fprintf(fp, "ACT_HEIGHT=%.4f\nACT_DELAY_MS=%d\nBIND_IDX=%d\nBIND_AUTO_NEW=%d\nVERIFY=%d\n",
            c->aheight, c->adelay, c->bind_idx, c->bind_auto_new, c->verify);
    fflush(fp);
    fclose(fp);
    return 1;
}

int sky_cfg_reload_if_changed(SkyCfg *c, uint64_t *gen)
{
    /*
     * 不再调用 stat()：Linux 交叉编译下手写 Darwin struct stat 尺寸错误（88 vs 144 字节），
     * stat() 会写越界破坏线程栈导致崩溃。改为直接读内容算 FNV-1a 哈希判断是否变化。
     */
    if (!c || !c->cfg_path[0]) return 0;
    FILE *fp = fopen(c->cfg_path, "rb");
    if (!fp) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)(unsigned char)buf[i];
        h *= 1099511628211ULL;
    }
    h ^= (uint64_t)n;
    if (h == 0) h = 1;
    if (*gen && h == *gen) return 0;
    char rej[96];
    if (sky_cfg_load(c, c->cfg_path, rej, sizeof(rej))) {
        *gen = h;
        return 1;
    }
    return 0;
}
