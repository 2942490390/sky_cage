# sky_cage (iOS dylib)

基于 [sangjie-stack/sky_cage](https://github.com/sangjie-stack/sky_cage)（PC 版 `sky_placehook` v1.3.54）的**零字节硬件断点**原理移植的 iOS dylib 插件（当前版本 **v1.3.59-ios**，内置对 `Sky-iOS-Gold` 的自动站点探测；修复了 MH_DYLIB slide 寻址、`ex=0` 三级回退、滑块 tag 错位、日志目录回退，并把诊断行移到面板顶部、压缩面板适配矮屏，见 §5.3 ~ §5.7）。

> **仅限学习与安全研究用途。** 请勿用于盈利、作弊或破坏其他玩家的游戏体验；使用产生的一切后果由使用者自负。本项目与上游作者及游戏厂商无隶属关系。

---

## 1. 原理与等价映射

PC 版的核心链路是「**在放置物品写世界矩阵的入口设置 DR0 硬件执行断点 → VEH 捕获 `EXCEPTION_SINGLE_STEP` → 从 `CONTEXT.Rdx` 取 4×4 矩阵指针并施加缩放/旋转/位移 → 置 `EFlags.RF` 单步越过原指令**」。本仓库在越狱 iOS（AArch64 + XNU）上用完全等价的硬件机制复现该链路，**不修改目标 App 代码段任何字节、不使用 inline patch**。

| 环节 | PC 版 sky_cage（x86-64 / Windows） | 本仓库 iOS 版（ARM64 / XNU） | 实现文件 |
|---|---|---|---|
| 硬件断点寄存器 | `DR0` / `DR7`（`SetThreadContext`） | `DBGBVR[n]` / `DBGBCR[n]`（`ARM_DEBUG_STATE64` + `thread_set_state`） | `src/sky_hwbrk.c` |
| 线程枚举武装 | `CreateToolhelp32Snapshot` + `ApplyDr` 遍历全部线程 | `task_threads` + `thread_suspend/set_state/resume`，看门狗为新线程补装 | `src/sky_hwbrk.c` |
| 异常接管 | `AddVectoredExceptionHandler` + `EXCEPTION_SINGLE_STEP` | `mach_port_allocate` + `task_set_exception_ports(EXC_MASK_BREAKPOINT)` + 专用 Mach 异常服务线程 | `src/sky_hwbrk.c` |
| 上下文获取 | `CONTEXT.Rcx`（对象 B）/ `CONTEXT.Rdx`（矩阵） | `arm_thread_state64_t.__x[OBJ_REG]` / `__x[MTX_REG]`（可在 cfg 配置） | `src/sky_hwbrk.c` |
| 断点递归避免 | `Dr6 = 0; EFlags |= 0x10000 (RF)` | 临时清 `BCR.EN` + 置 `MDSCR_EL1.SS`（硬件单步），原指令执行后再重新武装 | `src/sky_hwbrk.c` |
| 矩阵变换 | `plh_transform()` 逐行 缩放→YAW→PITCH→ROLL + 平移行 | `sky_transform()` **逐公式一致移植**，含 1±5% 新鲜判定与上次输出反馈幂等保护 | `src/sky_matrix.c` |
| 配置与热重载 | `placehook.cfg`，~0.5s | `placehook.cfg`，~0.3s，键名兼容 | `src/sky_config.c` |
| 反检测 | 无（Windows VEH 不明显） | fishhook 风格重绑定 `task/thread_get_exception_ports`，脱敏 `EXC_MASK_BREAKPOINT` | `src/sky_rebind.c` |
| 菜单 / Overlay | Dear ImGui + DX11 | 悬浮球 + 参数面板（纯 C 经 Objective-C 运行时驱动 UIKit，见 `src/sky_ui.c`） | `src/sky_ui.c` |

```text
目标 App 执行放置物品写矩阵入口 (PC = SITE_RVA)
        │  CPU 命中 BVR[slot]（不改一字节代码）
        ▼
XNU 投递 EXC_BREAKPOINT → 本 dylib 的 Mach 异常端口
        │  thread_get_state(ARM_THREAD_STATE64)
        ▼
sky_handle_breakpoint()
   ├─ 白名单/名称过滤 ──→ 从 x[MTX_REG] 解析 4×4 矩阵
   ├─ sky_transform()：缩放 / YAW / PITCH / ROLL / DX,DY,DZ
   ├─ 幂等：行模长 1±5% 判定 + 上次输出反馈比对
   └─ vm_write() 写回变换后的矩阵
        │  清 BCR.EN + 置 MDSCR_EL1.SS，MIG 回复 KERN_SUCCESS
        ▼
原指令正常执行，游戏渲染管线使用已变换的世界矩阵
        │  单步异常回到异常服务 → 重新武装 BCR.EN
        ▼
继续运行
```

---

## 2. 目录结构

| 路径 | 说明 |
|---|---|
| `sky_cage.dylib` | 构建产物：arm64 + arm64e universal (FAT) iOS dylib |
| `include/sky_mach.h` | 自包含 Mach / AArch64 调试 ABI 声明（有 Apple SDK 时用真实头文件，无 SDK 时用 XNU 等价 ABI） |
| `include/sky_config.h` | 配置与状态结构 |
| `include/sky_matrix.h` | 4×4 变换数学接口 |
| `include/sky_hwbrk.h` | 硬件断点引擎接口（纯逻辑 + Mach 运行期） |
| `include/sky_rebind.h` | 异常端口检测对抗接口 |
| `include/sky_entry.h` | dylib 入口导出符号 |
| `src/sky_config.c` | `placehook.cfg` 解析、参数夹取、热重载 |
| `src/sky_matrix.c` | 与 PC 版 `plh_transform` 等价的变换与幂等判定 |
| `src/sky_hwbrk.c` | Mach 异常服务、BVR/BCR 武装、单步越过、站点定位（RVA / 模式扫描）、看门狗、状态日志 |
| `src/sky_rebind.c` | `__la_symbol_ptr/__nl_symbol_ptr/__got` 符号重绑定 |
| `src/sky_ui.c` | iOS 悬浮球 + 参数面板（objc_msgSend 直驱 UIKit，实时调参/保存/状态显示） |
| `src/sky_entry.c` | `__attribute__((constructor))` 注入入口、路径解析 |
| `placehook.cfg` | 默认配置（键名兼容 PC 版） |
| `build.sh` / `Makefile` | Linux 交叉编译一键构建 + 单元测试 + 产物校验 |
| `theos/` | Theos Tweak 工程（`Makefile` / `SkyCage.plist` / `Tweak.xm`），真机编译安装 |
| `tests/test_sky_cage.c` | 宿主可运行的 46 项核心逻辑单元测试 |
| `tools/make_fat.py` | 合并 arm64 / arm64e 为 FAT Mach-O |
| `tools/verify_dylib.py` | 校验架构、安装名、最低系统、构造入口 |

---

## 3. 环境搭建与构建

### 3.1 方式 A：Linux 交叉编译（无需 Apple SDK，仓库默认产物）

依赖：`clang >= 15`、`lld`、`python3`。构建脚本使用 `-target arm64/arm64e-apple-ios14.0 -nostdinc -nostdlib -undefined dynamic_lookup`，配合 `include/sky_mach.h` 中按 XNU 源码核对的 ABI 声明，直接链接出真实 Mach-O dylib；所有系统符号由 iOS dyld 在运行时动态解析。

```bash
# Ubuntu / Debian
sudo apt-get install -y clang lld python3

git clone https://github.com/2942490390/sky_cage.git
cd sky_cage
make test      # 46 项核心逻辑单元测试
./build.sh     # 生成 arm64 + arm64e universal sky_cage.dylib
make verify    # 校验 Mach-O 头、Load Commands、构造入口
```

构建结果（本仓库已附带，可直接取用；两个切片均已 **ad-hoc 代码签名**）：

```text
FAT dylib: sky_cage.dylib (2 slices, 271419 bytes)
  arm64:  cputype=0x100000c subtype=0x0 install_name=@rpath/sky_cage.dylib min_ios=14.0.0
          constructor=True sig=ad-hoc(sky_cage.dylib, 26 pages, 106496B)
  arm64e: cputype=0x100000c subtype=0x2 install_name=@rpath/sky_cage.dylib min_ios=14.0.0
          constructor=True sig=ad-hoc(sky_cage.dylib, 26 pages, 106496B)
VERIFY OK
```

`tools/sign_adhoc.py` 依据 XNU `osfmk/kern/cs_blobs.h` 与 Darwin 链接器同源算法（Go `cmd/internal/codesign`）生成 `LC_CODE_SIGNATURE` + 大端 `CS_CodeDirectory`（`flags=0x20002(adhoc|linkerSigned)`、SHA-256 逐页哈希、单 Blob SuperBlob），等价于设备上的 `ldid -S` / `codesign -s -`，无需 Apple SDK 或开发者证书。

### 3.2 方式 B：Theos 真机编译（推荐用于实际越狱设备）

在已配置 Theos 的 iOS / macOS 环境：

```bash
cd theos
make package      # 生成 deb
make install      # 安装到设备，由 ElleKit / MobileSubstrate 自动加载
```

`theos/SkyCage.plist` 中的 Bundle Filter 默认为 `com.tgc.sky.ios`，请按目标 App 实际 Bundle ID 修改。`theos/Makefile` 直接复用 `../src` 下的核心源码，并用真实 iOS SDK 头文件编译（自动启用 `SKY_HAS_APPLE_SDK=1` 分支）。

---

## 4. 配置说明

dylib 加载后在自身所在目录查找 `placehook.cfg`（找不到时回退 `/var/mobile/Documents/sky_cage/placehook.cfg`）。保存后约 0.3s 自动热重载，无需重启 App。

### 4.1 iOS 硬件断点定位（必须按目标版本配置）

| 键 | 默认值 | 说明 |
|---|---|---|
| `IMAGE_NAME` | `Sky` | 目标主可执行镜像名（取 `_dyld_get_image_name` 的 basename）；留空匹配任意 `MH_EXECUTE` |
| `SITE_RVA` | `0` | 写世界矩阵入口指令相对 Mach-O 镜像基址的 RVA；**为 0 时不会武装断点** |
| `PATTERN` | 空 | 字节模式（如 `55 48 89 E5 ?? ??`），`??` 通配，命中后自动反推 `SITE_RVA`，优先于 `SITE_RVA` |
| `OBJ_REG` / `MTX_REG` | `0` / `1` | 命中时承载对象 base(B) 与世界矩阵指针的 ARM64 寄存器 `xN`，**以实际反汇编为准** |
| `MATRIX_MODE` / `MTX_OFF` | `0` / `0` | `0`=`x[MTX_REG]` 直接是 4×4 指针；`1`=`x[MTX_REG] + MTX_OFF` |
| `Q_OFF` / `Q_NAME_OFF` | `0x128` / `0x70` | `B+Q_OFF -> Q`，`Q+Q_NAME_OFF` 为内联对象名（用于 `FILTER`）；自动探测锁定后会按实测值覆盖 |
| `CAGE_B_VT_RVA` / `CAGE_Q_VT_RVA` | PC r63 参考值 | 笼子类 B/Q vtable RVA 白名单；**对 `Sky-iOS-Gold` 不适用**，自动探测锁定后会替换为实测 vtable RVA（置 0 可关闭白名单） |
| `ACT_OFF_T` / `Q_LOCAL_OFF` | `0x60` / `0x1D0` | 行为层写坐标的对象内偏移 |
| `BRK_SLOT` / `BCR_VALUE` | `0` / `0x1e5` | 使用 `BVR[n]/BCR[n]`（0..15）；`0x1e5` 为 iOS 用户态已验证控制字（EL0 断点 + SS 语义），亦可用 `0x79` |
| `ANTI_DETECT` | `0` | 重绑定主程序 `task_get_exception_ports` / `thread_get_exception_ports`，隐藏 `EXC_MASK_BREAKPOINT`。默认关闭；仅在经典绑定（无 chained fixups）且站点已配置时生效，详见 §5.2 / §7 |

> iOS 游戏二进制与 PC r63 完全不同：PC 的 RVA / vtable 不能照搬。v1.3.55 起默认自动扫描并探测 `Sky-iOS-Gold` 的 setter 站点与对象布局（§5.3），通常无需手工填表；也可显式写入 `SITE_RVA` 关闭自动探测。

### 4.2 核心矩阵变换（与 PC 版一致）

| 键 | 说明 |
|---|---|
| `ENABLED` | 总开关（0/1） |
| `SCALE` | 统一缩放倍率，安全夹取 `[0.01, 50]`，越界回退 `1.0` |
| `SCALE_X/Y/Z` | 非均匀分轴倍率，为 0 时回退到 `SCALE` |
| `YAW` / `PITCH` / `ROLL` | 旋转角度（度）；YAW 绕竖直轴，与 PC 版 `x'=x·c+z·s, z'=-x·s+z·c` 同号 |
| `DX` / `DY` / `DZ` | 世界平移行 `[12..14]` 增量 |
| `FILTER` | 非空时按 `Q+Q_NAME_OFF` 对象名做忽略大小写子串过滤 |
| `LOG_APPLY` | 前 N 次变换详录到 `placehook.log` |

**幂等保护（与 PC 版完全相同）**：3 行 3D 模长偏离 `1 ± 5%` 判定为「已被改过的反馈矩阵」跳过；3×3 与上次输出相等且平移相等（或含旋转时 3×3 相等）跳过，避免重复叠加。

### 4.3 行为层与兼容键

保留 PC 版 `ACT`（`NONE/MOVE/FREEZE/SPACE/RESTORE/UP/SELF/TRACK/PRESET/SEEK/CYCLE`）、`ACT_X/Y/Z`、`ACT_HEIGHT`、`ACT_DELAY_MS`、`ACT_SPEED`、`BIND_IDX/BIND_AUTO_NEW/BIND_CLR`、`VERIFY`、`FG_ONLY`、`PRESET_X/Y/Z`、`LOCK_X/Y/Z` 及 `LOCK_*V`、`LOCK_FOLLOW`、`PREVIEW`、`SIZE_*`、`SPIN`、`CAGE_SLIDER`、`RIDE_*`、`ESP_*`、`FC_*` 等键的解析与状态回显，确保旧 cfg 兼容。

### 4.4 运行期文件

与 dylib 同目录：

| 文件 | 说明 |
|---|---|
| `placehook.cfg` | 配置文件，保存即热重载 |
| `placehook.log` | `LOG_APPLY` 次变换前后 3×3 + 平移行详录 |
| `placehook_state.txt` | ~0.5s 刷新一次的状态快照（站点、武装线程数、命中/跳过计数、当前配置、拒绝原因等）；v1.3.56 增加 `auto=on:.. locked:.. group:.. cycles:.. cands:.. timeout:..`、`diag='...'`、`candN rva=.. hits=.. vt=.. qvt=.. qoff=.. noff=.. name='...'` 探测诊断行 |
| `placehook_stop.txt` | 创建后安全摘除全部硬件断点与异常端口并停止 |

---

## 4.5 悬浮球与参数面板

dylib 注入后在游戏画面左上角显示绿色圆角悬浮球「SC」：

- **拖动悬浮球**：移动到屏幕任意位置；
- **点击悬浮球**：展开 / 收起参数面板（面板标题栏也可拖动）；
- **面板控件**：
  - `ENABLED` 开关：即时启停矩阵变换；
  - `SCALE / YAW / PITCH / ROLL / DX / DY / DZ` 七个滑条：实时修改当前内存配置，数值即时显示；
  - `保存`：把当前参数写入 `placehook.cfg`（随后热重载生效）；
  - `重置`：恢复 `SCALE=1`、旋转与位移全 0；
  - `隐藏`：收起面板（悬浮球仍在，可再次点击展开）；
- 状态行每 0.5s 刷新 `arm=armed hit=hits ap=applied thr=armed_threads f=arm_fails c=候选数 ex=异常端口就绪`；面板底部**诊断行**（3 行）实时显示：`img n=.. pick=.. base=.. auto=..`、`dir=<实际日志目录> cfg=<ok|missing>`、`exc ok:.. / exc FAIL:.. / probe on:.. / locked:..`；
- 与已验证的 iOS Sky 悬浮窗方案一致：**不新建 UIWindow**，而是定位游戏当前 `keyWindow`（Scene 前台激活 → `isKeyWindow` → `windowLevel == Normal` 回退），把圆形按钮与面板 `addSubview` 到宿主窗口，并每 0.5s `bringSubviewToFront` 保持置顶；
- 关于 0.5s 定时器：**悬浮球/窗口首次显示不依赖它**（由 `ui_init_thread` 等到 UIKit 就绪后经主队列 `build_ui` 直接挂载）；定时器只用于宿主切换场景/重建窗口时自动重新挂载与置顶，单次开销仅一次主线程轻量比较；
- 若界面未出现，可查看同目录 `placehook_ui.txt`（记录 UI 初始化每一步状态）与 `placehook_state.txt` 中的 `ui=` 字段；
- 交叉编译用 `SKY_TARGET_APPLE` 控制运行期代码、`SKY_HAS_APPLE_SDK` 只控制是否包含 SDK 头文件，两者不可混用（否则运行期实现会被整体裁掉）。

> 界面通过 Objective-C 运行时直接调用 UIKit（`objc_msgSend`），无需 Apple SDK 或 Objective-C 源文件；若宿主进程未加载 UIKit，界面会自动跳过，不影响核心 Hook 功能。

## 5. 部署方式

1. **Theos / ElleKit（推荐）**：按 §3.2 `make package && make install`，注入到目标进程后 `%ctor` 自动调用 `sky_cage_main()`。
2. **手动注入**：将 `sky_cage.dylib` 放入 App 的 `Frameworks/` 或 `/usr/lib/`，使用 `insert_dylib` / `yololib` 写入 `LC_LOAD_DYLIB` 并重签名（越狱环境），或使用越狱注入器加载。
3. 按目标 App 版本反汇编，填写 `SITE_RVA`（或 `PATTERN`）、`OBJ_REG`、`MTX_REG`、vtable RVA 等参数后启动 App。
4. 观察 `placehook_state.txt` 中 `hits` / `applied` 是否增长；若 `arm_fails` 增长说明当前进程无 `ARM_DEBUG_STATE64` 写入权限，需要 root 注入或 `get-task-allow` / `task_for_pid-allow` 权限。

---

### 5.1 排错：OSStatus -67048 / -67045 / 代码签名错误

这两个错误码均属于 Apple Code Signing Services 错误域：

| 错误码 | 常量 | 含义 |
|---|---|---|
| `-67048` | `errSecCSInternalError` | 无 `LC_CODE_SIGNATURE` 或签名结构不完整 |
| `-67045` | `errSecCSSignatureInvalid` | 签名格式无效（如 CodeDirectory 字节序错误、Blob 结构不受支持） |

`tools/sign_adhoc.py` 已按 Darwin 链接器同源算法生成 **大端 CodeDirectory + 单 Blob SuperBlob**，两种错误均已修复。若自行编译或仍遇签名报错，按以下顺序排查：

1. **确认签名存在**：设备上执行 `codesign -dv --verbose=2 sky_cage.dylib`，应看到 `flags=0x20002(adhoc,linker-signed)`、`Signature size=955` 与 `CodeDirectory v=20400`。
2. **本地重新签名**：
   ```bash
   ldid -S sky_cage.dylib          # 越狱设备
   # 或 macOS: codesign -f -s - sky_cage.dylib
   ```
3. **确认没有破坏签名**：任何对 Mach-O 的修改（`install_name_tool`、`insert_dylib`、手工改 cpusubtype）都会使签名失效，修改后必须重新签名。
4. **库校验（Library Validation）**：若宿主 App 带 `CS_REQUIRE_LV` 且未由越狱环境绕过，则只允许加载 Apple 平台库或**同 Team ID** 的 dylib；ad-hoc 签名没有 Team ID，此时需要用与目标 App 相同证书签名，或关闭宿主库校验。
5. **架构匹配**：本产物为 `arm64 + arm64e` 通用二进制；arm64e 切片设为 `CPU_SUBTYPE_ARM64E(2)`（不含 PTRAUTH ABI 标志 `0x80000000`），避免 dyld 按 PAC ABI 严格校验时拒绝。

### 5.2 排错：注入后打开进程立即崩溃（v1.3.55 已修复）

如果注入后 App 启动即闪退（而非仅界面不显示），根因在运行期代码与 ABI 声明，而不是签名。此版本逐项修复了以下 9 处致命问题（第 8 项为符号缺失导致的加载/首次调用崩溃，第 9 项为真机日志确认的按钮构造崩溃）：

| # | 位置 | 问题 | 后果 | 修复 |
|---|---|---|---|---|
| 1 | `sky_mach.h` | 把 `mach_task_self()` 声明成函数，导入 `_mach_task_self` | iOS 上只有数据符号 `_mach_task_self_`（宏展开），`dyld` 在加载时 **Symbol not found 直接 abort** | 改为 `extern mach_port_t mach_task_self_;` + 宏 |
| 2 | `sky_ui.c` | `extern void *objc_msgSend;` 声明为变量 | 编译器先取 GOT 再解引用，把 `objc_msgSend` 机器码前 8 字节当函数指针调用 → 任意 UI 调用即崩溃 | 改为函数声明 `extern void objc_msgSend(void);` |
| 3 | `sky_mach.h` / `sky_hwbrk.c` / `sky_config.c` | 手写 Darwin `struct stat` 仅 88 字节（真实 144 字节） | `stat()` 写越界破坏线程栈；构造函数后的配置加载与看门狗 300ms 即触发 | 彻底移除 `stat()`：改用 `access()` 判存在、`fopen/fread` 内容哈希热重载 |
| 4 | `sky_rebind.c` | 默认 `ANTI_DETECT=1`，构造函数内遍历所有镜像 GOT；未校验 indirect 下标、字符串偏移，未跳过 `__auth_got` 与 chained fixups | 读越界/写坏 GOT → 加载即崩溃或后续调用崩溃 | 默认关闭；重写为安全版：仅 `MH_EXECUTE`、跳过 chained fixups 与 `__auth_got`、全边界校验、`vm_protect` 失败不写 |
| 5 | `sky_mach.h` / `sky_hwbrk.c` | Mach 常量错误（`MAKE_SEND=0x11` 应为 20、`MOVE_SEND_ONCE=0x15` 应为 18）、`mach_msg_header_t` 缺 `msgh_voucher_port`（20 vs 24 字节）、MIG 请求端口描述符偏移错位（name 在 0x1C/0x28 而非 0x20/0x2C） | 异常端口权利传递失败、接收缓冲区尺寸错误、`thread_get_state` 用错端口 → 一旦装断点即崩/挂死 | 按 XNU `message.h` / MIG 生成结构逐字段修正，请求 88B、回复 36B |
| 6 | `sky_hwbrk.c` | 构造即注册 `EXC_MASK_BREAKPOINT`；`task_threads` 返回的线程端口从未释放；用 `pthread_equal(pthread_self, (pthread_t)port)` 跳自身无效 | 端口 table 泄漏；看门狗可能 suspend 自己导致挂死；默认无站点也接管异常 | 仅在 `site_addr != 0` 时懒注册异常端口（默认零侵入）；用 `pthread_threadid_np` + `thread_info` 精确跳过自身/异常/看门狗线程；逐个 `mach_port_deallocate` |
| 7 | `sky_ui.c` | UISlider `setValue/setMinimumValue/setMaximumValue` 是 `float`，却按 `CGFloat(double)` 调用；`value` 按 double 读回 | 参数/返回值错位（值恒为 0 或 NaN），UI 数值异常 | 新增 `vmsg_f/fmsg0` 按 `float` 调用与读回 |
| 8 | `sky_ui.c` | **`dispatch_get_main_queue()` 被当作导出函数导入**（实际是宏 `(&_dispatch_main_q)`，iOS 根本没有 `_dispatch_get_main_queue` 符号） | 加载器 `RTLD_NOW` 时 dlopen 阶段直接 Symbol not found；懒绑定时首次调用（引导线程启动 250ms 后调 `ui_classes_ready`）立即崩溃 —— 表现为"打开就闪退" | 改为引用 libdispatch 导出的数据符号 `_dispatch_main_q`（Mach-O `__dispatch_main_q`）取地址作为主队列 |
| 9 | `sky_ui.c` `make_button` | 调用了不存在的单参数 **`-[UIButton setTitleColor:]`**（正确 API 是两参数 `setTitleColor:forState:`） | 面板构建到第一个按钮时抛 `unrecognized selector sent to instance` 闪退（真机崩溃栈：`make_button + 420 → build_ui`） | 改为 `setTitleColor:forState:`（state=0），并逐一审计全部 85 个动态 selector |

另外两项稳定性改造：

- **构造函数只做文件 IO**：`sky_cage_main()` 读取配置后创建 `sky_bootstrap_thread`，延后 250ms 再启动硬件断点看门狗与 UI 初始化线程，避免在 `dlopen`/`dyld` 加载上下文内注册 Mach 异常端口或操作 Objective-C；
- **零侵入默认档**：`SITE_RVA=0`（默认）且无 `PATTERN` 时，只运行配置热重载看门狗与状态输出，不注册异常端口、不改任何线程、不动任何 GOT —— 即使偏移未配置也能正常悬浮球与面板。

验证方式（仓库 `tools/verify_dylib.py` 已内置）：

```text
每个切片检查导入符号（全部 60 个符号已对照 iPhoneOS 14.5 与 18.6 SDK 的 .tbd 全量核对存在）：
  - 禁止出现 _mach_task_self / _stat / _vm_page_size / _pthread_equal / _dispatch_get_main_queue
  - 必须包含 _mach_task_self_ / _objc_msgSend / _pthread_threadid_np / _access /
    _task_set_exception_ports / _thread_info / __dispatch_main_q
  - 导入符号白名单 ALLOWED_UNDEFS：出现任何新增未验证符号直接 VERIFY FAILED
反汇编确认 objc_msgSend 调用于 __la_symbol_ptr 处单次装载后直接 br（无二次解引用）。
```

若仍崩溃，请查看设备崩溃日志（`/var/mobile/Library/Logs/CrashReporter/` 或 `idevicesyslog`）中 `Termination Reason` / `Exception Type` 与 `symbol not found` 行，并附同目录 `placehook_ui.txt`、`placehook_state.txt` 内容。

### 5.3 Sky-iOS-Gold 适配与自动站点探测（v1.3.55）

对目标任务主执行文件 `Sky-iOS-Gold`（76,932,960 B，SHA256 `1042377958ada5e92f1382d75d0a707c55e2117b823981ea328b9b810ca6e6a1`）的分析结论：

- 该文件是 **LiveContainer 处理后的 `MH_DYLIB`**（非 `MH_EXECUTE`）：`LC_ID_DYLIB=Sky-iOS-Gold`、`LC_MAIN entryoff=0x1EF0A08`、额外依赖 `@loader_path/../../Tweaks/TweakLoader.dylib`、arm64 only、min iOS 15.0、`LC_DYLD_CHAINED_FIXUPS`、已解密（cryptid=0），导出符号仅 116 个（游戏逻辑已剥离符号，C++ 自研引擎 + FMOD，非 Unity/IL2CPP）；
- **默认 PC 参数对不上**：`IMAGE_NAME=Sky` 与运行时 basename `Sky-iOS-Gold` 不符；`CAGE_B_VT_RVA=0x23EFF30` / `CAGE_Q_VT_RVA=0x241B510` 在该二进制中落在 `__TEXT,__text`（是函数代码，不是 vtable）；`SITE_RVA=0` 未配置；`Prop_PuzzleCage` 独立字符串不存在（仅有 `PlaceCage`、`Prop_PuzzleCageDoor`、`Prop_PuzzleCage_Collision`、`DoM2025_CageOpen`、`UiOutfitPropPuzzleCage`）；
- **结构上能对上的部分**：扫描整个 `__TEXT,__text`（`0x3736F78` 字节）找到 **23 个**同构的“世界矩阵 setter 克隆”序列：
  `ldp q0,q1,[x1] ; ldp q2,q3,[x1,#0x20] ; stp ...,[x0,#0x50] ; stp ...,[x0,#0x30]`（入口 `x0=B、x1=4×4 矩阵指针`，矩阵落在 `B+0x30`，与 PC `PLH_MTX_OFF=0x30` 一致）；其中 6 个克隆被 prop 类 vtable 引用。静态无法判断放置预览调用哪一个克隆，因此内置运行期自动探测：

自动探测流程（默认 `SITE_RVA=0` 且 `AUTO_SITE=1`）：

1. 启动后 `scan_text_sites` 扫描上述 4 指令模式得到候选表（本二进制为 23 个，**不硬编码地址**，游戏更新后自动重扫）；
2. 用 6 个硬件断点槽（BVR0..5/BCR0..5）每 ~1.2s 轮换一组候选（共 4 组，约 5s 一轮），切换时单次遍历所有线程重写调试寄存器；单候选 2s 内命中超过 1500 次判定为 hot 并跳过（保护性能）；
3. 每个候选命中做只读采样（前 24 次逐次采样，之后每 32 次采样一次、最多 800 次）：校验 `x1` 矩阵、`[x0]` 为镜像内 vtable，然后在对象 B（前 0x400 字节）及其指针成员 Q 中查找内联对象名（支持 `Prop_*`、`PlaceCage`、`PuzzleCage` 等）；优先级 `PuzzleCage(3) > 其它 Cage(2，排除 Door/Collision/Ui) > Puzzle(1) > 其它 Prop_*(0)`。第 0 轮只接受 `prio≥2`，第 1 轮起接受 `prio≥1`，第 2 轮起才接受任意 `Prop_*`，避免误锁；
4. 锁定后把观测值写入内存 `SkyCfg` 并切成单站点变换模式：`SITE_RVA`、`CAGE_B_VT_RVA=[B]-base`、`CAGE_Q_VT_RVA=[Q]-base`、`Q_OFF`、`Q_NAME_OFF`（若 `Prop_*` 名字直接内联在 B 中则 Q vtable 校验置 0 关闭）；
5. 面板点「保存」会把自动探测到的参数写回 `placehook.cfg`，下次启动直接走显式站点；显式 `SITE_RVA` 若在新版本失效（4 指令校验失败）且 `AUTO_SITE=1` 也会自动回退探测；180s 未锁定则摘除全部探测槽并写状态（`timeout:1`，不再每轮重试）；
6. 兼容旧 cfg：`IMAGE_NAME` 为旧默认 `Sky` 或留空时，按 `Sky-iOS-Gold` → `Sky`/`Sky-iOS*` → 最大 `__TEXT` 镜像回退定位游戏镜像；
7. **v1.3.56 起**：启动期若镜像尚未加载或异常端口注册瞬时失败，看门狗会持续重试（前 6 次每 1s，之后每 10s）直到进入探测，不再“只尝试一次就永久 armed=0”。

使用方式：启动游戏（默认 `ENABLED=1`、`SCALE=1.21`），进入放置模式**拿起笼子并保持放置预览约 6 秒**（覆盖 4 组候选）。锁定后 `placehook_state.txt` 变为 `auto=on:0 locked:1`，并出现 `site=... vt_rva=... q_vt_rva=... q_name_off=...`；正在预览/放置的笼子随后按 `SCALE` 缩放。探测期间只读采样、不写矩阵；可在状态文件 `auto=` / `candN ...` 行查看每个候选命中与采样情况。

### 5.4 v1.3.56：为什么之前还是 `armed=0 / thr=0`（MH_DYLIB slide 寻址修复）

真机 v1.3.55 截图显示面板正常、`armed=0 hits=0 applied=0 thr=0`。逐项排除符号/ABI/异常端口之后，定位到**扫描器没有加 ASLR slide**：

- `Sky-iOS-Gold` 是 `MH_DYLIB`，`__TEXT.vmaddr = 0x100000000`、`__text.addr = 0x100004000`（链接期地址）。LiveContainer 用 `dlopen` 把它加载到**随机 slide 地址**（如 `0x104a00000`），此时 `_dyld_get_image_header()` 返回的是 slid 后的基址；
- 旧 `image_text_range()` 直接把 `section.addr`（`0x100004000`，未 slid）当运行期地址交给 `vm_read_overwrite`。而 `0x100000000` 处实际是 **LiveContainer 自身的主可执行镜像**（或不可读内存），扫到的是别人的代码 → 候选数 0 → `probe_init()` 返回 0 → 从未武装任何线程 → `armed=0 thr=0`（且没有任何崩溃，与截图完全一致）；
- 修复：`slide = base - __TEXT.vmaddr`，`runtime_text = section.addr + slide`（等价于 `base + (section.addr - __TEXT.vmaddr)`）。用真实二进制模拟 `base=0x104a00000` 验证：`runtime_text=0x104a04000`，扫描命中 **23 个候选**（RVA 与静态分析逐个一致：`0x47e8e4, 0x5637c8, …, 0x1b205c0`）。

Windows 原版 vs iOS 版的关键差异（为什么不能照搬）：

| 环节 | Windows 原版（x86-64） | iOS 版（arm64 / LiveContainer） |
|---|---|---|
| 目标模块 | `MH_EXECUTE` 主程序，代码地址 = 固定基址 + RVA | `MH_DYLIB` 被 `dlopen`，**基址随机（slide）**，所有 section/RVA 必须做 slide 换算 |
| 站点定位 | 固定 RVA `0x100BF90`（特征 `55 48 89 E5 C5 FC 10 02`） | 运行期扫描 4 指令 setter 克隆（23 个，不硬编码地址） |
| 触发机制 | `DR0` 执行断点 + VEH | `BVR/BCR` + Mach 异常端口 + `MDSCR_EL1.SS` 单步 |
| 寄存器 | `rcx`=对象、`rdx`=矩阵 | `x0`=对象、`x1`=矩阵（`OBJ_REG=0/MTX_REG=1`） |
| 绕过原指令 | `EFLAGS.RF` | 清 `BCR.EN` + 置 `SS` 单步，单步异常后再恢复 |
| 对象识别 | 固定 vtable RVA + `Q_NAME_OFF` | 采样 `[B]` vtable 并在 B/Q 内存里匹配内联对象名（`Cage/Puzzle` 优先） |

因此 iOS 版多出两个 Windows 没有的环节：**slide 换算**与**运行期站点/对象布局探测**；前者是本次 `armed=0` 的直接原因，后者依赖真机放置预览时的实际命中采样。

### 5.5 v1.3.57：`ex=0` 的含义、异常端口注册的三级回退与面板诊断

真机 v1.3.56 截图：`arm=0 hit=0 ap=0 thr=0 f=0 c=0 ex=0`。`ex` 是 `state->exc_ready`，为 0 说明 `ensure_exc_port()` 从未成功，后续扫描/武装自然全部为 0。`ensure_exc_port()` 依次做四步：`mach_port_allocate` → `mach_port_insert_right` → `task_set_exception_ports` → `pthread_create`。任一步失败现在都会把返回码写进面板诊断行：

- `exc FAIL: port_allocate kr=..` / `exc FAIL: insert_right kr=..`：创建接收端口失败；
- `exc FAIL: task_set=.. prot_set=.. thr=0/N`：任务级端口两种 behavior 均被拒、线程级也全部失败（kr 为内核返回码，如 `9=KERN_DENIED`、`4=KERN_INVALID_ARGUMENT`、`5=KERN_FAILURE`、`-301=KERN_NO_ACCESS`）；
- `exc FAIL: pthread_create`：异常服务线程创建失败。

**三级回退（v1.3.57）**：

1. 首选 `task_set_exception_ports(EXC_MASK_BREAKPOINT, port, EXCEPTION_DEFAULT|MACH_EXCEPTION_CODES, THREAD_STATE_NONE)` —— 与 KSCrash 等 crash reporter 相同的标准做法；消息格式 `mach_exception_raise`（含 thread/task 端口描述符）。
2. 若被策略拒绝，改用 **`EXCEPTION_IDENTITY_PROTECTED|MACH_EXCEPTION_CODES`** —— 这是 XNU 在 hardened IPC 策略下明确允许的 behavior（`behavior_is_identity_protected` 只放行 `EXCEPTION_STATE / EXCEPTION_IDENTITY_PROTECTED / EXCEPTION_STATE_IDENTITY_PROTECTED`）。该模式的请求为 80 字节 `mach_exception_raise_identity_protected`：`head(24)+body(4)+task_id_token desc(12)+NDR(8)+thread_id(8@0x30)+exception(4@0x38)+codeCnt(4@0x3C)+code[2](16@0x40)`，没有 thread 端口，异常线程用 `task_threads + thread_info` 按 `thread_id` 反查线程端口后再 `thread_get_state/set_state`（已加入 `tests/abi_check.c` 编译期断言）。
3. 若任务级仍失败，**退化为逐线程注册** `thread_set_exception_ports(th, EXC_MASK_BREAKPOINT, port, EXCEPTION_DEFAULT|MACH_EXCEPTION_CODES, NONE)`：`ensure_exc_port` 先对现有线程逐个注册，之后每次 `apply_slots_all`（每 300ms 与探测换组）给新线程补装。

配套诊断：

- `sky_resolve_site()` 每次解析后写入 `img n=<镜像数> pick=name|gold|prefix|big|none base=<hex> auto=<0|1>`，一眼看出镜像是否选中、是否退化为最大镜像、`AUTO_SITE` 是否被配置成 0；
- `sky_hwbrk_start()` 写 `start site=.. base=.. auto=..`；看门狗启动写 `watchdog running`；看门狗重试写 `waiting game image (try N)` / `exc port not ready (try N)`；探测成功写 `probe on: cand=N rva0=.. thr=.. fail=..`；锁定写 `locked: rva=.. name='..' hits=..`；超时写 `probe timeout: ...`；
- 这些文字同时写入 `placehook_state.txt` 的 `diag='...'` 行，并显示在面板底部诊断行（UILabel numberOfLines=2）。

为什么与 Windows 原版不同：Windows 上 `AddVectoredExceptionHandler` 是进程内注册、无端口/策略概念，也不涉及 `MH_DYLIB`/ASLR；iOS 必须通过 Mach 异常端口接管 `EXC_BREAKPOINT`，这一步受任务 IPC 策略与端口权限约束，所以需要上述回退与显式诊断。

### 5.6 v1.3.58：滑块不生效的 tag 错位 bug 与日志目录回退

- **滑块 tag 错位（确凿 bug）**：`make_slider` 用 `setTag:100+TAG_x` 存 tag（SCALE=102…），而 `imp_slider` 的 `switch` 比较的是原始 `TAG_SCALE(2)..TAG_DZ(8)`，102..108 永远落入 `default: return` —— 拖动滑块后内存配置与数值标签**都**不会更新（开关/按钮的 tag 是原始值，所以它们一直正常）。修复：回调里先 `tag -= 100`。
- **日志目录回退**：若插件目录不可写，`placehook_state.txt / placehook_ui.txt / placehook.cfg` 的 `fopen` 会静默失败，表现为“没有任何日志文件”。现在启动时用真实写文件探测，依次回退：dylib 同目录 → 沙盒 `HOME/Documents` → `/tmp`；实际使用的目录与 cfg 是否加载成功显示在诊断行 `dir=.. cfg=..`，`placehook_ui.txt` / `placehook_state.txt` / `placehook.log` 都写在同一目录。
- 注意：`placehook.log`（变换前后矩阵详录）只有 `LOG_APPLY` 次变换真正发生时才会创建；`placehook_state.txt` 由看门狗每 0.5s 刷新；没有这两者中的前者属正常，两者都没有则看诊断行的 `dir=`。

### 5.7 v1.3.59：诊断行置顶、面板压缩与引擎第二启动通道

- 真机 v1.3.58 截图证明滑块修复生效（SCALE/YAW 等可拖动），但 `ex=0` 依旧且诊断行被面板底部裁掉——该设备上 508pt 面板超出可视区域。v1.3.59：面板压缩到 **448pt**（状态行 38 / 诊断行 64 / ENABLED 114 / 滑条 150+37i / 按钮 406），矮屏不再溢出；
- **诊断行移到面板顶部**（状态行正下方，3 行），任何截图都能看到；并同步 0.5s 覆盖写入 `placehook_ui.txt`（`img ...` / `dir=.. cfg=..` / `exc ...` / `probe ...`），拿不到截图时直接发这个文件；
- 新增 **`sky_engine_kick()`** 第二启动通道：UI 引导线程在界面就绪后每 2s 检查 `exc_ready`，为 0 就再试一次异常端口注册并按需启动探测（`probe_init` 加了重入保护）——即使看门狗线程异常，引擎也能启动；
- 配置兜底：`SITE_RVA=0` 且 `AUTO_SITE=0` 的矛盾配置（会让插件完全惰性）自动按 `AUTO_SITE=1` 运行并在 `rej` 中记录。

## 6. 测试与验证结果

```text
$ ./build.sh
  [交叉期 ABI 断言] tests/abi_check.c：Mach 消息头 24B / 异常请求 88B / 回复 36B /
                  端口描述符 12B(name@0x1C,0x28) / 线程状态 272B / 调试状态 520B /
                  MACH_MSG_TYPE_* 常量全部通过
$ make test
test_sky_cage: 46 passed, 0 failed

覆盖：配置解析/夹取、非均匀缩放、YAW/PITCH/ROLL 与 PC 版公式一致性、
      新鲜判定、缩放反馈与纯旋转反馈幂等、名字过滤、白名单绑定、
      坏矩阵拒绝、写失败计数、MATRIX_MODE=1、PC 门控、ENABLED/FILTER 跳过。

$ make verify
VERIFY OK: 真实 iOS Mach-O dylib，架构/安装名/最低系统/构造入口/签名页哈希均符合预期
  arm64:  ... constructor=True sig=ad-hoc(..., 31 pages, 126976B) imports=63
  arm64e: ... constructor=True sig=ad-hoc(..., 31 pages, 126976B) imports=63
  # 63 个导入符号已对照 iPhoneOS 14.5 / 18.6 SDK tbd 全量核对（新增 _thread_set_exception_ports、_getenv）
  # 用与固件完全相同的判定条件对 Sky-iOS-Gold 做 C 版扫描复验：命中 23 个 setter 候选站点
  # v1.3.56：模拟 MH_DYLIB 非零 slide（base=0x104a00000）复验 image_text_range：
  #   runtime_text = base+0x4000，扫描候选 = 23（与静态分析 RVA 一致）
```

受当前沙箱为 Linux 环境所限，**真机 ARM64 硬件断点异常闭环无法在宿主机执行**；核心矩阵/配置/命中处理逻辑已由 46 项单元测试覆盖，Mach-O 产物结构与 XNU ABI 已按 Apple 开源 XNU 源码逐项核对。真机首次使用建议按「高频已知函数装断点只计数 → 打印寄存器 → 只读矩阵 → 施加微小变换」顺序验证（与 DeepSeek 方案中的分阶段验证一致）。

---

## 7. 已知限制

- **注入前提**：必须能把 dylib 加载进游戏进程（越狱，或 LiveContainer / TrollStore 等注入式环境）；`ARM_DEBUG_STATE64` 与 Mach 异常端口针对自身进程时一般无需额外 root。纯 App Store 原版进程受代码签名/Library Validation 限制，无法直接加载外部 dylib。
- **版本相关偏移**：显式模式仍依赖 `SITE_RVA` / `PATTERN` / 寄存器号 / vtable RVA；v1.3.55 的自动探测会在版本更新后重扫 23 个 setter 候选并重新采样对象布局，但**依赖放置预览对象能读到 `Prop_*` 内联名**（`Cage/Puzzle` 优先）。若新版改了对象结构或取消预览对象，需要手动在 IDA 中重新定位 `SITE_RVA` 并填写 `CAGE_*`/`Q_*`（或发 `placehook_state.txt` 的 `auto=`/`candN` 诊断行以扩展探测规则）。
- **自动探测使用方式与限制**：需在启动后 180 秒内进入放置模式并保持预览约 6 秒；单个候选累计命中 >1500 次的会被标记 hot 跳过（保护性能，采样窗口内已做过最多 70 次采样）；探测期间只读不写矩阵，锁定后才生效；若 180s 超时，状态文件 `diag='probe timeout: ...'`、`candN hits=...` 可用来判断是“候选没被调用”还是“对象名没匹配”。
- **硬件断点数量**：AArch64 提供 16 组 BVR/BCR，XNU 用户态通常开放前 6 组；自动探测使用 BVR0..5 / BCR0..5 六槽，锁定后单站点使用 `BRK_SLOT`（默认 0）。
- **arm64e PAC / 链式修复**：`ANTI_DETECT` 的符号重绑定仅支持经典绑定（无 `LC_DYLD_CHAINED_FIXUPS`）的主可执行文件，并跳过 `__auth_got`；现代 arm64e 进程会自动跳过该功能（返回 0，不影响核心功能）。默认 `ANTI_DETECT=0`。
- **GUI 范围**：已提供悬浮球 + 核心变换参数面板；PC 版的 ImGui/Esp/快捷键菜单尚未逐项移植，高级行为层（ACT / LOCK / RIDE / ESP）仍通过 `placehook.cfg` 配置。

---

## 8. 参考与致谢

- [sangjie-stack/sky_cage](https://github.com/sangjie-stack/sky_cage) — 原版 PC 实现（DR0 + VEH、矩阵变换公式、配置项与功能设计）
- [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu) — `ARM_DEBUG_STATE64` / Mach 异常消息 ABI
- [LiveContainer](https://github.com/LiveContainer/LiveContainer) / [libspecter](https://github.com/batchhh/libspecter) — iOS 用户态 ARM64 硬件断点与 Mach 异常实践（`BCR=0x1e5`）
- DeepSeek 分享对话《iOS dylib 插件落地实现方案》

## 9. 许可

MIT，见 `LICENSE`。
