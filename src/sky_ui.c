/*
 * sky_ui.c - iOS 悬浮球 + 参数面板
 *
 * 纯 C 通过 Objective-C 运行时直接驱动 UIKit（objc_msgSend），无需 Apple SDK、
 * 无需 Objective-C 源码编译，因此 Linux 交叉编译链与 Theos 真机链均可直接构建。
 *
 * 特性：
 *   - 可拖动悬浮球（点击展开/收起面板）
 *   - 面板实时调节 ENABLED / SCALE / YAW / PITCH / ROLL / DX / DY / DZ
 *   - 实时状态显示（armed / hits / applied / threads / scale）
 *   - 保存配置到 placehook.cfg（0.3s 热重载）、恢复默认、隐藏面板
 *   - 独立 UIWindow（windowLevel=3000），窗口非交互区域触摸穿透到游戏
 */
#ifndef _DEFAULT_SOURCE
#  define _DEFAULT_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "sky_entry.h"
#include "sky_config.h"
#include "sky_hwbrk.h"
#include "sky_ui.h"
#include "sky_libc.h"

/* ------------------------------------------------------------------ Objective-C 运行时 ABI */
typedef struct objc_class *Class;
typedef struct objc_object { Class isa; } *id;
typedef struct objc_selector *SEL;
typedef void (*IMP)(void);

extern Class     objc_getClass(const char *);
extern SEL       sel_registerName(const char *);
/*
 * 关键修复：objc_msgSend 必须是「函数」声明。
 * 若写成 extern void *objc_msgSend;（变量），编译器会先从 GOT 取出符号地址，
 * 再把这个地址处的机器码前 8 字节当成函数指针读取并 blr -> 任何 UI 调用立即崩溃。
 */
extern void      objc_msgSend(void);
extern Class     objc_allocateClassPair(Class, const char *, unsigned long);
extern int       class_addMethod(Class, SEL, IMP, const char *);
extern void      objc_registerClassPair(Class);
/*
 * 关键：dispatch_get_main_queue() 在 iOS 上不是导出函数，而是宏：
 *   #define dispatch_get_main_queue() (&_dispatch_main_q)
 * 若按函数导入 _dispatch_get_main_queue，dyld 会报 Symbol not found 直接崩溃。
 * 正确做法是直接引用 libdispatch 导出的数据符号 _dispatch_main_q（Mach-O: __dispatch_main_q）。
 */
extern char      _dispatch_main_q;
extern void      dispatch_async_f(void *, void *, void (*)(void *));
static inline void *main_queue(void) { return (void *)&_dispatch_main_q; }

typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;

static inline CGRect mkrect(double x, double y, double w, double h)
{
    CGRect r = {{x, y}, {w, h}};
    return r;
}
static inline SEL S(const char *n) { return sel_registerName(n); }
static inline Class C(const char *n) { return objc_getClass(n); }

static inline id msg0(id o, const char *s) {
    return ((id (*)(id, SEL))objc_msgSend)(o, S(s));
}
static inline id msg_cls(Class c, const char *s) {
    return ((id (*)(Class, SEL))objc_msgSend)(c, S(s));
}
static inline id msg_rect(id o, const char *s, CGRect r) {
    return ((id (*)(id, SEL, CGRect))objc_msgSend)(o, S(s), r);
}
static inline __attribute__((unused)) void vmsg0(id o, const char *s) {
    ((void (*)(id, SEL))objc_msgSend)(o, S(s));
}
static inline void vmsg1(id o, const char *s, id a) {
    ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a);
}
static inline void vmsg_d(id o, const char *s, double a) {
    ((void (*)(id, SEL, double))objc_msgSend)(o, S(s), a);
}
/* UISlider 的 value/minimumValue/maximumValue 是 float 而非 CGFloat(double)，
 * 用 double 签名调用会读错浮点寄存器导致值恒为 0。 */
static inline void vmsg_f(id o, const char *s, float a) {
    ((void (*)(id, SEL, float))objc_msgSend)(o, S(s), a);
}
static inline float fmsg0(id o, const char *s) {
    return ((float (*)(id, SEL))objc_msgSend)(o, S(s));
}
static inline void vmsg_i(id o, const char *s, long a) {
    ((void (*)(id, SEL, long))objc_msgSend)(o, S(s), a);
}
static inline long lmsg0(id o, const char *s) {
    return ((long (*)(id, SEL))objc_msgSend)(o, S(s));
}
static inline CGRect rectmsg0(id o, const char *s) {
    return ((CGRect (*)(id, SEL))objc_msgSend)(o, S(s));
}
static inline id msg_rgb(double r, double g, double b, double a) {
    Class uc = C("UIColor");
    return ((id (*)(Class, SEL, double, double, double, double))objc_msgSend)(
        uc, S("colorWithRed:green:blue:alpha:"), r, g, b, a);
}
static inline id str(const char *s) {
    return ((id (*)(Class, SEL, const char *))objc_msgSend)(C("NSString"), S("stringWithUTF8String:"), s);
}

#define UIControlEventTouchUpInside (1UL << 6)
#define UIControlEventValueChanged  (1UL << 12)
#define UIWindowLevelAlert          2000.0

/* ------------------------------------------------------------------ 控件标识 tag */
enum {
    TAG_ENABLED = 1,
    TAG_SCALE, TAG_YAW, TAG_PITCH, TAG_ROLL,
    TAG_DX, TAG_DY, TAG_DZ,
    TAG_BTN_SAVE, TAG_BTN_RESET, TAG_BTN_HIDE
};

#define SKY_SLIDER_N 7
static const struct { int tag; const char *label; } k_sliders[SKY_SLIDER_N] = {
    {TAG_SCALE, "SCALE"}, {TAG_YAW, "YAW"}, {TAG_PITCH, "PITCH"}, {TAG_ROLL, "ROLL"},
    {TAG_DX, "DX"}, {TAG_DY, "DY"}, {TAG_DZ, "DZ"}
};

static id g_window = NULL;
static id g_ball = NULL;
static id g_panel = NULL;
static id g_status = NULL;
static id g_diag_label = NULL;
static id g_controller = NULL;
static id g_val_label[SKY_SLIDER_N];
static id g_pan_ball = NULL;
static id g_tap_ball = NULL;
static id g_pan_panel = NULL;
static int g_ui_ready = 0;
static int g_ui_stopping = 0;
static int g_panel_visible = 0;
static int g_ui_attempts = 0;
static char g_ui_diag[192] = "not-started";

const char *sky_ui_diag(void) { return g_ui_diag; }
static void ui_diag(const char *s)
{
    if (strcmp(g_ui_diag, s) == 0) return;   /* 状态未变化不重复写文件 */
    snprintf(g_ui_diag, sizeof(g_ui_diag), "%s", s);
    /* 独立诊断文件：即使硬件断点看门狗未启动也能看到 UI 初始化卡在哪一步 */
    SkyCfg *cfg = sky_cage_get_cfg();
    if (cfg && cfg->cfg_path[0]) {
        char path[560];
        snprintf(path, sizeof(path), "%s", cfg->cfg_path);
        char *p = strstr(path, "placehook.cfg");
        if (p) { memcpy(p, "placehook_ui.txt", 16); p[16] = 0; }
        FILE *fp = fopen(path, "w");
        if (fp) { fprintf(fp, "%s\n", s); fflush(fp); fclose(fp); }
    }
}

/* IMP：悬浮球拖动 */
static void imp_pan_ball(id self, SEL _cmd, id gesture)
{
    (void)self; (void)_cmd;
    if (!g_ball || !gesture) return;
    CGPoint tr = ((CGPoint (*)(id, SEL, id))objc_msgSend)(gesture, S("translationInView:"), g_window);
    CGPoint ctr = ((CGPoint (*)(id, SEL))objc_msgSend)(g_ball, S("center"));
    ctr.x += tr.x; ctr.y += tr.y;
    ((void (*)(id, SEL, CGPoint))objc_msgSend)(g_ball, S("setCenter:"), ctr);
    ((void (*)(id, SEL, CGPoint, id))objc_msgSend)(gesture, S("setTranslation:inView:"), (CGPoint){0, 0}, g_window);
}

/* IMP：面板标题栏拖动 */
static void imp_pan_panel(id self, SEL _cmd, id gesture)
{
    (void)self; (void)_cmd;
    if (!g_panel || !gesture) return;
    CGPoint tr = ((CGPoint (*)(id, SEL, id))objc_msgSend)(gesture, S("translationInView:"), g_window);
    CGPoint ctr = ((CGPoint (*)(id, SEL))objc_msgSend)(g_panel, S("center"));
    ctr.x += tr.x; ctr.y += tr.y;
    ((void (*)(id, SEL, CGPoint))objc_msgSend)(g_panel, S("setCenter:"), ctr);
    ((void (*)(id, SEL, CGPoint, id))objc_msgSend)(gesture, S("setTranslation:inView:"), (CGPoint){0, 0}, g_window);
}

/* IMP：点击悬浮球切换面板 */
static void imp_tap_ball(id self, SEL _cmd, id gesture)
{
    (void)self; (void)_cmd; (void)gesture;
    g_panel_visible = !g_panel_visible;
    if (g_panel) ((void (*)(id, SEL, int))objc_msgSend)(g_panel, S("setHidden:"), g_panel_visible ? 0 : 1);
}

/* IMP：滑块变动 -> 更新内存配置与数值标签 */
static void imp_slider(id self, SEL _cmd, id sender)
{
    (void)self; (void)_cmd;
    SkyCfg *cfg = sky_cage_get_cfg();
    if (!cfg || !sender) return;
    /*
     * 关键修复（v1.3.58）：make_slider 用 setTag:100+TAG_x 存 tag（SCALE=102...），
     * 这里必须先减回 100；旧代码直接拿 102..108 与 TAG_SCALE(2)..TAG_DZ(8) 比较，
     * 永远落入 default:return -> 滑块拖动后 cfg 与数值标签都永远不变。
     */
    long tag = lmsg0(sender, "tag");
    if (tag >= 100) tag -= 100;
    float v = fmsg0(sender, "value");
    switch (tag) {
        case TAG_SCALE: cfg->scale = v; break;
        case TAG_YAW:   cfg->yaw   = v; break;
        case TAG_PITCH: cfg->pitch = v; break;
        case TAG_ROLL:  cfg->roll  = v; break;
        case TAG_DX:    cfg->dx    = v; break;
        case TAG_DY:    cfg->dy    = v; break;
        case TAG_DZ:    cfg->dz    = v; break;
        default: return;
    }
    for (int i = 0; i < SKY_SLIDER_N; i++) {
        if (k_sliders[i].tag == tag && g_val_label[i]) {
            char buf[48];
            snprintf(buf, sizeof(buf), "%.2f", v);
            vmsg1(g_val_label[i], "setText:", str(buf));
        }
    }
}

/* IMP：开关 ENABLED */
static void imp_switch(id self, SEL _cmd, id sender)
{
    (void)self; (void)_cmd;
    SkyCfg *cfg = sky_cage_get_cfg();
    if (!cfg || !sender) return;
    if (lmsg0(sender, "tag") == TAG_ENABLED) {
        int on = ((int (*)(id, SEL))objc_msgSend)(sender, S("isOn"));
        cfg->enabled = (on != 0);
    }
}

/* IMP：按钮（保存 / 重置 / 隐藏） */
static void imp_button(id self, SEL _cmd, id sender)
{
    (void)self; (void)_cmd;
    SkyCfg *cfg = sky_cage_get_cfg();
    if (!cfg || !sender) return;
    long tag = lmsg0(sender, "tag");
    if (tag == TAG_BTN_HIDE) {
        g_panel_visible = 0;
        if (g_panel) ((void (*)(id, SEL, int))objc_msgSend)(g_panel, S("setHidden:"), 1);
    } else if (tag == TAG_BTN_RESET) {
        cfg->scale = 1.0f;
        cfg->yaw = cfg->pitch = cfg->roll = 0.0f;
        cfg->dx = cfg->dy = cfg->dz = 0.0f;
        for (int i = 0; i < SKY_SLIDER_N; i++) {
            id slider = ((id (*)(id, SEL, long))objc_msgSend)(g_panel, S("viewWithTag:"), 100 + k_sliders[i].tag);
            double v = 0.0;
            if (k_sliders[i].tag == TAG_SCALE) v = 1.0;
            if (slider) vmsg_f(slider, "setValue:", (float)v);
            if (g_val_label[i]) {
                char buf[48]; snprintf(buf, sizeof(buf), "%.2f", v);
                vmsg1(g_val_label[i], "setText:", str(buf));
            }
        }
    } else if (tag == TAG_BTN_SAVE) {
        sky_cfg_save(cfg, cfg->cfg_path);
        if (g_status) vmsg1(g_status, "setText:", str("saved -> placehook.cfg"));
    }
}

static id make_label(const char *text, double x, double y, double w, double h, double font)
{
    id lb = msg_rect(msg_cls(C("UILabel"), "alloc"), "initWithFrame:", mkrect(x, y, w, h));
    vmsg1(lb, "setText:", str(text));
    vmsg1(lb, "setFont:", ((id (*)(Class, SEL, double))objc_msgSend)(C("UIFont"), S("systemFontOfSize:"), font));
    vmsg1(lb, "setTextColor:", msg_rgb(0.92, 0.95, 0.98, 1.0));
    vmsg_i(lb, "setTextAlignment:", 1);
    return lb;
}

static id make_slider(int tag, double x, double y, double w, double minv, double maxv, double val)
{
    id sl = msg_rect(msg_cls(C("UISlider"), "alloc"), "initWithFrame:", mkrect(x, y, w, 26));
    vmsg_i(sl, "setTag:", 100 + tag);
    vmsg_f(sl, "setMinimumValue:", (float)minv);
    vmsg_f(sl, "setMaximumValue:", (float)maxv);
    vmsg_f(sl, "setValue:", (float)val);
    ((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
        sl, S("addTarget:action:forControlEvents:"), g_controller,
        S("sliderChanged:"), (unsigned long)UIControlEventValueChanged);
    return sl;
}

static id make_button(const char *title, int tag, double x, double y, double w, double h)
{
    id btn = msg_rect(msg_cls(C("UIButton"), "alloc"), "initWithFrame:", mkrect(x, y, w, h));
    ((void (*)(id, SEL, id, unsigned long))objc_msgSend)(btn, S("setTitle:forState:"), str(title), 0UL);
    vmsg1(btn, "setBackgroundColor:", msg_rgb(0.16, 0.42, 0.34, 0.95));
    /*
     * 注意：UIButton 没有单参数 setTitleColor:，必须调用两参数 setTitleColor:forState:。
     * 之前写成 vmsg1(btn, "setTitleColor:", color) 会在首次构建按钮时抛出
     * "-[UIButton setTitleColor:]: unrecognized selector sent to instance" 直接闪退。
     */
    ((void (*)(id, SEL, id, unsigned long))objc_msgSend)(
        btn, S("setTitleColor:forState:"), msg_rgb(1.0, 1.0, 1.0, 1.0), 0UL);
    vmsg_i(btn, "setTag:", tag);
    vmsg_d(msg0(btn, "layer"), "setCornerRadius:", 8.0);
    ((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
        btn, S("addTarget:action:forControlEvents:"), g_controller,
        S("buttonTapped:"), (unsigned long)UIControlEventTouchUpInside);
    return btn;
}

/*
 * 与已验证的 iOS Sky 悬浮窗方案一致：不新建 UIWindow，而是把悬浮球和面板
 * 直接挂到游戏当前的 keyWindow 上，并由定时器持续 bringSubviewToFront 置顶。
 * 这样避免 Scene 绑定、窗口层级和触摸穿透等所有兼容性问题。
 */
static id active_window(void)
{
    if (!C("UIApplication")) return NULL;
    id app = ((id (*)(Class, SEL))objc_msgSend)(C("UIApplication"), S("sharedApplication"));
    if (!app) return NULL;
    Class wsc = C("UIWindowScene");
    if (wsc) {
        id scenes = msg0(app, "connectedScenes");
        id it = scenes ? msg0(scenes, "objectEnumerator") : NULL;
        id scene = NULL;
        while (it && (scene = msg0(it, "nextObject")) != NULL) {
            /* UISceneActivationStateForegroundActive = 3 */
            long st = ((long (*)(id, SEL))objc_msgSend)(scene, S("activationState"));
            if (st != 3) continue;
            if (!((int (*)(id, SEL, Class))objc_msgSend)(scene, S("isKindOfClass:"), wsc)) continue;
            id wins = msg0(scene, "windows");
            id wit = wins ? msg0(wins, "objectEnumerator") : NULL;
            id w = NULL;
            while (wit && (w = msg0(wit, "nextObject")) != NULL) {
                int key = ((int (*)(id, SEL))objc_msgSend)(w, S("isKeyWindow"));
                int hid = ((int (*)(id, SEL))objc_msgSend)(w, S("isHidden"));
                if (key && !hid) return w;
            }
        }
    }
    id key = msg0(app, "keyWindow");
    if (key && !((int (*)(id, SEL))objc_msgSend)(key, S("isHidden"))) return key;
    id all = msg0(app, "windows");
    id ait = all ? msg0(all, "objectEnumerator") : NULL;
    id w = NULL;
    while (ait && (w = msg0(ait, "nextObject")) != NULL) {
        int hid = ((int (*)(id, SEL))objc_msgSend)(w, S("isHidden"));
        double lvl = ((double (*)(id, SEL))objc_msgSend)(w, S("windowLevel"));
        if (!hid && lvl == 0.0) return w;
    }
    return NULL;
}

static int ui_classes_ready(void)
{
    static const char *names[] = {
        "UIApplication", "UIWindow", "UIView", "UILabel", "UIButton", "UISlider",
        "UISwitch", "UIScreen", "UIFont", "UIColor", "NSString",
        "UIPanGestureRecognizer", "UITapGestureRecognizer"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!objc_getClass(names[i])) return 0;
    }
    return main_queue() != NULL;
}

static void build_ui(void *unused)
{
    (void)unused;
    if (g_ui_ready) return;
    if (!ui_classes_ready()) { ui_diag("UIKit classes not ready"); return; }
    Class cls_view = C("UIView"), cls_ns = C("NSObject");
    if (!cls_view || !cls_ns) { ui_diag("missing UIKit classes"); return; }
    ui_diag("build_ui: controller");
    g_ui_attempts++;

    /* 动态创建 target controller 类，挂上 IMP */
    cls_ns = objc_getClass("NSObject");
    Class ctrl_cls = objc_getClass("SkyCageUIController");
    if (!ctrl_cls) {
        ctrl_cls = objc_allocateClassPair(cls_ns, "SkyCageUIController", 0);
        if (ctrl_cls) {
            class_addMethod(ctrl_cls, S("panBall:"),         (IMP)imp_pan_ball,  "v24@0:8@16");
            class_addMethod(ctrl_cls, S("panPanel:"),        (IMP)imp_pan_panel, "v24@0:8@16");
            class_addMethod(ctrl_cls, S("tapBall:"),         (IMP)imp_tap_ball,  "v24@0:8@16");
            class_addMethod(ctrl_cls, S("sliderChanged:"),   (IMP)imp_slider,    "v24@0:8@16");
            class_addMethod(ctrl_cls, S("switchChanged:"),   (IMP)imp_switch,    "v24@0:8@16");
            class_addMethod(ctrl_cls, S("buttonTapped:"),    (IMP)imp_button,    "v24@0:8@16");
            objc_registerClassPair(ctrl_cls);
        }
    }
    g_controller = msg0(msg_cls(ctrl_cls ? ctrl_cls : cls_ns, "alloc"), "init");

    /* 屏幕尺寸 */
    id screen = msg_cls(C("UIScreen"), "mainScreen");
    if (!screen) { ui_diag("no UIScreen"); return; }
    CGRect sb = rectmsg0(screen, "bounds");
    if (sb.size.width < 100.0 || sb.size.height < 100.0) { ui_diag("bad screen bounds"); return; }

    /* 直接挂载到游戏当前 keyWindow（参考已验证的 FloatingWindowDylib 方案） */
    ui_diag("build_ui: find active window");
    g_window = active_window();
    if (!g_window) { ui_diag("no active keyWindow"); return; }
    ui_diag("build_ui: host keyWindow found");

    /* 悬浮球 */
    double ball_s = 56.0;
    g_ball = msg_rect(msg_cls(cls_view, "alloc"), "initWithFrame:",
                      mkrect(16, 120, ball_s, ball_s));
    if (!g_ball) { ui_diag("ball alloc failed"); return; }
    vmsg1(g_ball, "setBackgroundColor:", msg_rgb(0.08, 0.10, 0.12, 0.88));
    vmsg_i(g_ball, "setUserInteractionEnabled:", 1);
    id ball_layer = msg0(g_ball, "layer");
    vmsg_d(ball_layer, "setCornerRadius:", 28.0);
    vmsg_d(ball_layer, "setBorderWidth:", 2.0);
    id border_col = msg0(msg_rgb(0.15, 0.95, 0.55, 1.0), "CGColor");
    vmsg1(ball_layer, "setBorderColor:", border_col);
    id ball_txt = make_label("SC", 0, 15, ball_s, 26, 16.0);
    if (ball_txt) vmsg1(g_ball, "addSubview:", ball_txt);

    g_pan_ball = ((id (*)(id, SEL, id, SEL))objc_msgSend)(
        msg_cls(C("UIPanGestureRecognizer"), "alloc"), S("initWithTarget:action:"),
        g_controller, S("panBall:"));
    g_tap_ball = ((id (*)(id, SEL, id, SEL))objc_msgSend)(
        msg_cls(C("UITapGestureRecognizer"), "alloc"), S("initWithTarget:action:"),
        g_controller, S("tapBall:"));
    vmsg1(g_ball, "addGestureRecognizer:", g_pan_ball);
    vmsg1(g_ball, "addGestureRecognizer:", g_tap_ball);
    vmsg1(g_window, "addSubview:", g_ball);

    /* 参数面板 */
    /*
     * v1.3.59：面板压缩到 448pt（旧 508pt 在部分设备上超出屏幕、底部诊断被裁掉）。
     */
    double pw = 296.0, ph = 448.0;
    double px = (sb.size.width - pw) / 2.0;
    double py = (sb.size.height - ph) / 2.0;
    g_panel = msg_rect(msg_cls(cls_view, "alloc"), "initWithFrame:", mkrect(px, py, pw, ph));
    if (!g_panel) { ui_diag("panel alloc failed"); return; }
    vmsg1(g_panel, "setBackgroundColor:", msg_rgb(0.07, 0.08, 0.10, 0.94));
    vmsg_i(g_panel, "setUserInteractionEnabled:", 1);
    vmsg_d(msg0(g_panel, "layer"), "setCornerRadius:", 14.0);
    ((void (*)(id, SEL, int))objc_msgSend)(g_panel, S("setHidden:"), 1);

    /* 标题栏（可拖动） */
    id hdr = msg_rect(msg_cls(cls_view, "alloc"), "initWithFrame:", mkrect(0, 0, pw, 44));
    if (!hdr) { ui_diag("header alloc failed"); return; }
    vmsg1(hdr, "setBackgroundColor:", msg_rgb(0.12, 0.28, 0.24, 0.95));
    vmsg_i(hdr, "setUserInteractionEnabled:", 1);
    vmsg1(hdr, "addSubview:", make_label("sky_cage iOS  v1.3.56", 8, 8, pw - 16, 28, 15.0));
    g_pan_panel = ((id (*)(id, SEL, id, SEL))objc_msgSend)(
        msg_cls(C("UIPanGestureRecognizer"), "alloc"), S("initWithTarget:action:"),
        g_controller, S("panPanel:"));
    vmsg1(hdr, "addGestureRecognizer:", g_pan_panel);
    vmsg1(g_panel, "addSubview:", hdr);

    /* 状态行 */
    g_status = make_label("arm=0 hit=0 ap=0 thr=0 f=0 c=0 ex=0", 10, 38, pw - 20, 24, 11.0);
    vmsg1(g_panel, "addSubview:", g_status);

    /*
     * 诊断行（3 行）紧贴状态行放在面板顶部：
     *   img n=.. pick=.. base=.. auto=..   镜像解析
     *   dir=.. cfg=..                      日志实际目录
     *   exc ok:.. / exc FAIL:.. / probe..  异常端口与探测状态
     * 旧版放在面板底部，在屏幕较矮的设备上被裁掉，导致拿不到失败原因。
     */
    g_diag_label = make_label("diag", 8, 64, pw - 16, 46, 9.0);
    if (g_diag_label) {
        vmsg_i(g_diag_label, "setNumberOfLines:", 3L);
        vmsg1(g_panel, "addSubview:", g_diag_label);
    }

    /* ENABLED 开关 */
    id en_lb = make_label("ENABLED", 12, 114, 120, 26, 13.0);
    vmsg1(g_panel, "addSubview:", en_lb);
    SkyCfg *cfg = sky_cage_get_cfg();
    id en_sw = msg_rect(msg_cls(C("UISwitch"), "alloc"), "initWithFrame:", mkrect(pw - 74, 112, 54, 30));
    vmsg_i(en_sw, "setTag:", TAG_ENABLED);
    ((void (*)(id, SEL, int))objc_msgSend)(en_sw, S("setOn:"), cfg ? cfg->enabled : 1);
    ((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
        en_sw, S("addTarget:action:forControlEvents:"), g_controller,
        S("switchChanged:"), (unsigned long)UIControlEventValueChanged);
    vmsg1(g_panel, "addSubview:", en_sw);

    /* 7 个参数滑条 */
    for (int i = 0; i < SKY_SLIDER_N; i++) {
        double y = 150.0 + i * 37.0;
        id nm = make_label(k_sliders[i].label, 12, y, 70, 22, 12.0);
        vmsg1(g_panel, "addSubview:", nm);
        double minv = -10.0, maxv = 10.0, val = 0.0;
        switch (k_sliders[i].tag) {
            case TAG_SCALE: minv = 0.05; maxv = 5.0;  val = cfg ? cfg->scale : 1.0; break;
            case TAG_YAW:   minv = -180; maxv = 180;  val = cfg ? cfg->yaw : 0; break;
            case TAG_PITCH: minv = -180; maxv = 180;  val = cfg ? cfg->pitch : 0; break;
            case TAG_ROLL:  minv = -180; maxv = 180;  val = cfg ? cfg->roll : 0; break;
            case TAG_DX:    val = cfg ? cfg->dx : 0; break;
            case TAG_DY:    val = cfg ? cfg->dy : 0; break;
            case TAG_DZ:    val = cfg ? cfg->dz : 0; break;
        }
        id sl = make_slider(k_sliders[i].tag, 82, y - 2, 152, minv, maxv, val);
        vmsg1(g_panel, "addSubview:", sl);
        char buf[48]; snprintf(buf, sizeof(buf), "%.2f", val);
        g_val_label[i] = make_label(buf, 238, y, 48, 22, 11.0);
        vmsg1(g_panel, "addSubview:", g_val_label[i]);
    }

    /* 底部 3 个按钮 */
    double by = 150.0 + (SKY_SLIDER_N - 1) * 37.0 + 34.0;
    vmsg1(g_panel, "addSubview:", make_button("保存", TAG_BTN_SAVE,   10, by, 86, 34));
    vmsg1(g_panel, "addSubview:", make_button("重置", TAG_BTN_RESET, 105, by, 86, 34));
    vmsg1(g_panel, "addSubview:", make_button("隐藏", TAG_BTN_HIDE,  200, by, 86, 34));

    vmsg1(g_window, "addSubview:", g_panel);
    vmsg1(g_window, "addSubview:", g_ball);
    g_ui_ready = 1;
    snprintf(g_ui_diag, sizeof(g_ui_diag), "OK (attached to game keyWindow)");
    ui_diag(g_ui_diag);
}

static void refresh_status(void *unused);

/* 0.5s 定时置顶，与参考方案 keepInterfaceInFront 一致 */
static void keep_in_front(void *unused)
{
    (void)unused;
    if (!g_ui_ready || g_ui_stopping) return;
    id host = active_window();
    if (!host) return;
    if (g_window != host) {
        g_window = host;
        vmsg1(host, "addSubview:", g_panel);
        vmsg1(host, "addSubview:", g_ball);
    }
    if (g_panel_visible) vmsg1(host, "bringSubviewToFront:", g_panel);
    vmsg1(host, "bringSubviewToFront:", g_ball);
    refresh_status(NULL);
}

static void refresh_status(void *unused)
{
    (void)unused;
    if (!g_ui_ready || !g_status) return;
    SkyState *st = sky_cage_get_state();
    SkyCfg *cfg = sky_cage_get_cfg();
    if (!st || !cfg) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "arm=%d hit=%llu ap=%llu thr=%llu f=%llu c=%d ex=%d",
             (int)st->armed, (unsigned long long)st->hits,
             (unsigned long long)st->applied, (unsigned long long)st->armed_threads,
             (unsigned long long)st->arm_fails, (int)st->cand_n, (int)st->exc_ready);
    vmsg1(g_status, "setText:", str(buf));
    if (g_diag_label) {
        const char *d = sky_hwbrk_diag();
        vmsg1(g_diag_label, "setText:", str(d));
        /* 同步写入 placehook_ui.txt：截图之外也有诊断记录（0.5s 一次，覆盖写） */
        SkyCfg *cf = sky_cage_get_cfg();
        if (cf && cf->cfg_path[0]) {
            char path[560];
            snprintf(path, sizeof(path), "%s", cf->cfg_path);
            char *p = strstr(path, "placehook.cfg");
            if (p) {
                memcpy(p, "placehook_ui.txt", 16); p[16] = 0;
                FILE *fp = fopen(path, "w");
                if (fp) { fprintf(fp, "%s\n", d); fflush(fp); fclose(fp); }
            }
        }
    }
}

static void *status_thread(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(500000);
        if (g_ui_stopping) break;
        if (!g_ui_ready) continue;
        dispatch_async_f(main_queue(), NULL, keep_in_front);
    }
    return NULL;
}

static void *ui_init_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (g_ui_ready || g_ui_stopping) break;
        if (ui_classes_ready()) {
            ui_diag("UIKit ready -> main queue");
            dispatch_async_f(main_queue(), NULL, build_ui);
            /* 等待 build_ui 在主线程完成 */
            for (int i = 0; i < 20 && !g_ui_ready && !g_ui_stopping; i++) usleep(100000);
            if (g_ui_ready) break;
        } else {
            ui_diag("waiting for UIKit");
        }
        usleep(300000);   /* 持续重试：插件可能先于 UIKit 初始化被加载 */
    }
    /*
     * v1.3.59：界面就绪后作为引擎的第二条启动通道。
     * 若看门狗/异常端口因任何原因未启动，这里每 2s 补一次（exc_ready 为 0 时）。
     */
    for (;;) {
        if (g_ui_stopping) break;
        SkyState *st = sky_cage_get_state();
        if (st && !st->exc_ready) sky_engine_kick();
        usleep(2000000);
    }
    return NULL;
}

int sky_ui_start(void)
{
    ui_diag("starting");
    void *th = NULL;
    if (pthread_create(&th, NULL, ui_init_thread, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, status_thread, NULL) == 0) pthread_detach(th);
    return 1;
}

void sky_ui_stop(void)
{
    g_ui_stopping = 1;
    if (g_ball) vmsg0(g_ball, "removeFromSuperview");
    if (g_panel) vmsg0(g_panel, "removeFromSuperview");
    g_ui_ready = 0;
    ui_diag("stopped");
}
