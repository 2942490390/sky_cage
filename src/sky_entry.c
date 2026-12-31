/*
 * sky_entry.c - dylib 注入入口
 *
 * 通过 __attribute__((constructor)) 在 dyld 加载本 dylib 时自动执行；
 * Theos 构建下 Tweak.xm 的 %ctor 也直接调用 sky_cage_main()。
 */
#include "sky_entry.h"
#include "sky_config.h"
#include "sky_hwbrk.h"
#include "sky_ui.h"
#include "sky_libc.h"
#if SKY_HAS_APPLE_SDK || !defined(SKY_CROSS_IOS)
#  include <string.h>
#endif



static SkyCfg   g_cfg;
static SkyState g_state;
static SkyHookEnv g_env;
static int      g_inited = 0;
static int      g_cfg_loaded = 0;
static char     g_dir_base[24] = "plugin";

const char *sky_cage_version(void) { return SKY_VER; }
const char *sky_dir_note(void)
{
    static char buf[48];
    snprintf(buf, sizeof(buf), "dir=%s cfg=%s", g_dir_base, g_cfg_loaded ? "ok" : "missing");
    return buf;
}

/*
 * v1.3.58：插件目录可能不可写（fopen 静默失败 -> 没有任何日志文件）。
 * 依次尝试：dylib 同目录 -> 沙盒 HOME/Documents -> /tmp，用真实写文件探测。
 */
static void ensure_writable_paths(SkyCfg *c)
{
    FILE *fp = fopen(c->state_path, "w");
    if (fp) { fclose(fp); strcpy(g_dir_base, "plugin"); return; }

    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(c->cfg_path,   sizeof(c->cfg_path),   "%s/Documents/placehook.cfg", home);
        snprintf(c->log_path,   sizeof(c->log_path),   "%s/Documents/placehook.log", home);
        snprintf(c->state_path, sizeof(c->state_path), "%s/Documents/placehook_state.txt", home);
        fp = fopen(c->state_path, "w");
        if (fp) { fclose(fp); strcpy(g_dir_base, "HOME/Documents"); return; }
    }
    snprintf(c->cfg_path,   sizeof(c->cfg_path),   "/tmp/placehook.cfg");
    snprintf(c->log_path,   sizeof(c->log_path),   "/tmp/placehook.log");
    snprintf(c->state_path, sizeof(c->state_path), "/tmp/placehook_state.txt");
    fp = fopen(c->state_path, "w");
    if (fp) { fclose(fp); strcpy(g_dir_base, "tmp"); return; }
    strcpy(g_dir_base, "none");
}
int sky_cage_armed(void) { return (int)g_state.armed; }
SkyCfg *sky_cage_get_cfg(void) { return &g_cfg; }
SkyState *sky_cage_get_state(void) { return &g_state; }

static void resolve_paths(SkyCfg *c)
{
    char dir[480];
    dir[0] = 0;
#if SKY_TARGET_APPLE
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *nm = _dyld_get_image_name(i);
        if (!nm) continue;
        if (strstr(nm, "sky_cage") || strstr(nm, "SkyCage")) {
            const char *slash = strrchr(nm, '/');
            if (slash) {
                size_t len = (size_t)(slash - nm);
                if (len < sizeof(dir)) {
                    memcpy(dir, nm, len);
                    dir[len] = 0;
                }
            }
            break;
        }
    }
#endif
    if (!dir[0]) strcpy(dir, "/var/mobile/Documents/sky_cage");
    snprintf(c->cfg_path,   sizeof(c->cfg_path),   "%s/placehook.cfg", dir);
    snprintf(c->log_path,   sizeof(c->log_path),   "%s/placehook.log", dir);
    snprintf(c->state_path, sizeof(c->state_path), "%s/placehook_state.txt", dir);
}

#if SKY_TARGET_APPLE
/*
 * 延迟引导线程：constructor 执行时进程往往处于 dlopen/dyld 加载上下文，
 * 直接在这里注册 Mach 异常端口 / 创建 UI 风险较高。统一延后 250ms 在独立线程里启动，
 * constructor 本身只做配置文件读取（纯 libc 文件 IO）。
 */
static void *sky_bootstrap_thread(void *arg)
{
    (void)arg;
    usleep(250000);
    sky_hwbrk_start(&g_env);
    sky_ui_start();
    return NULL;
}
#endif

int sky_cage_main(void)
{
    if (g_inited) return 1;
    g_inited = 1;

    sky_cfg_init(&g_cfg);
    resolve_paths(&g_cfg);
    ensure_writable_paths(&g_cfg);
    char rej[96];
    g_cfg_loaded = sky_cfg_load(&g_cfg, g_cfg.cfg_path, rej, sizeof(rej)) ? 1 : 0;
    if (!g_cfg_loaded) {
        /* 配置文件不存在时仍以默认值运行，但不武装断点（SITE_RVA=0） */
        strcpy(g_cfg.rej, "cfg missing");
    } else {
        strcpy(g_cfg.rej, rej);
    }


    memset(&g_state, 0, sizeof(g_state));
    memset(&g_env, 0, sizeof(g_env));
    g_env.cfg = &g_cfg;
    g_env.state = &g_state;

#if SKY_TARGET_APPLE
    pthread_t th = NULL;
    if (pthread_create(&th, NULL, sky_bootstrap_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        sky_hwbrk_start(&g_env);
        sky_ui_start();
    }
    return 1;
#else
    return 1;
#endif
}

__attribute__((constructor))
static void sky_cage_ctor(void)
{
    sky_cage_main();
}
