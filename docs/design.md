# 设计说明（clean / no-root）

## 1. 范围

本仓库只负责**内核侧**：HTFG 驱动、`prctl` 入口、注入/校验脚本、独立构建 workflow 和原厂基线。App/reader/JNI 不在本仓库；它们继续使用旧项目 `UI_Fetch_KM` / `NEW_AI_JiaoBen`。

2026-11-12 起新增 `SCREEN`（op 7/8/9，区域截屏）：复用 vendor mediatek-drm 的 CWB/WDMA 通路，按 (x,y,w,h) 只回写屏幕上的指定矩形；固定上限分配（首次按屏幕模式分配全屏缓冲，之后恒定），细节见 §4.1。

2026-11-15 起新增 `CHARGE`（op 10，充电控制）：内核侧**无状态执行器**，查询/停止/恢复 vendor 充电栈的 MMI 用户开关（不是电量阈值）；不读电量、不做定时器/持久化，策略在 App。停止为“彻底停充”两步：先停 MMI（电池不充），再切断充电器输入（v2 `WIRED_CHARGE_SUSPEND` votable，兜底 charger_class power path），手机改由电池供电、电量真实下降；停充期间同时把充电器类 `power_supply` 的 `ONLINE` 在用户态读取时上报为 0（内核线程仍读真实值），让 ColorOS 的图标/动画与 `BatteryManager` 和真正拔线一致。细节见 §4.3。

与旧 root 方案的区别：

- 不编译 KSU/SUSFS/KPM/BakaSU；不装管理器/模块；不保留 root 用户态；
- 身份门生产只认 **htai APK 签名证书**；uid 0/2000 仅在显式调试构建（`CONFIG_HTFG_ALLOW_TOOL_UID`）存在；
- 内核 Image 是“原厂基线 + HTFG 一个 bool 驱动”，不是“root 内核 + 隐藏”。

## 2. 运行时链路

1. App（htai 签名）经 `prctl(HTFG_PRCTL_MAGIC, op, ...)` 进 `htfg_kernel_entry`；
2. op 1 = ping；op 2/3/4 = `READ_MEM`/`FIND_PID`/`GET_VMAS`；op 5/6 = `TOUCH_DEV`/`TOUCH_SEND`；op 7/8/9 = `SCREEN_CAPTURE`/`SCREEN_READ`/`SCREEN_FREE`（区域截屏）；op 10 = `CHARGE_CTRL`（充电控制）；
3. 读内存走 present-only：`find_get_task_by_vpid` → `get_task_mm` → `mmap_read_lock` → `find_vma`/`follow_page(FOLL_GET|FOLL_FORCE)` → `kmap`/`memcpy` 到内核缓冲 → unlock → `copy_to_user` → `mmput`/`put_task_struct`；
4. 触摸注入：`class_for_each_device` 定位真实触摸屏 `input_dev`（持引用、用完 `put_device`），`input_event()` 注入其管线；不注册 handler、不新建设备、不建 proc/sysfs；
5. 充电控制：按 DT `/soc/oplus_chg_core` 的 `oplus,chg_framework_v2` 选择 v2/v1；v2 调 `find_votable("CHG_DISABLE")` + `vote("MMI_CHG_VOTER", ...)`/`get_client_vote`，v1 调 `mmi_charging_enable()`/`oplus_chg_get_mmi_value()`（`g_charger_chip`）；停止时再切断输入（v2 `WIRED_CHARGE_SUSPEND` votable，兜底 `charger_dev_enable_powerpath()`），停充期间替换充电器类 `power_supply` 的 `get_property`，让用户态读到 ONLINE=0（内核线程仍读真实值）；set 成功后对 battery/usb 补发标准 `power_supply_changed()`；不写 sysfs、无文件/定时器/持久化；
6. 失败统一 fail-closed：身份门未授权返回 `-EINVAL`（与 stock 未知 prctl option 不可区分）；冷验签投 `system_wq`，客户端短重试。

协议定义、结构体布局、字段偏移、App/reader 细节见旧项目：

- `../HT_Frame_Grab_内核直读UI数据方案.md`
- `../docs/第3步_M0.5校准.md` / `第3步_M1根定位.md` / `第3步_M2全键JSON.md`
- `../docs/第4步_所见帧.md`
- `../docs/第5步_内核触控注入.md`

本仓库不重复偏移表；内核侧只依赖 `include/linux/htfg.h` 的 ABI。

## 3. 身份门

```
if (!htfg_identity_allowed()) return -EINVAL;
```

`htfg_identity_allowed()`：

- 生产：只查 TTL 缓存；未命中投 `system_wq` 冷验签并返回 false；worker 用 system_server 凭据读 `/data/system/packages.list` → `/data/app` → `base.apk`，解析 v2 签名块第一张证书 SHA-256，与内置 htai 指纹比对；
- 调试：`#ifdef CONFIG_HTFG_ALLOW_TOOL_UID` 时允许 uid 0/2000；生产 defconfig 不设置，verify 断言不是 `y`；
- 文件打开一律 `__FMODE_NONOTIFY`；`packages.list`/`base.apk` 带 `O_NOATIME`；`/data/app` 及子目录经 `htfg_kopen_noatime()`，`-EPERM` 回退不带 `O_NOATIME`。

威胁模型：设备上无 root 的其他 App 无法伪造证书；持有 htai 私钥 == 可通过身份门（与读内存同级）。

## 4. 内核源码改动

`htfg/` 七个内核文件：

- `htfg.c`：驱动主体；`htfg_kernel_entry` noinline；present-only；触摸；SCREEN 分发；身份门；零 printk；
- `htfg.h`：ABI 头（内核/用户态共用）；
- `htg_screen.c` / `htg_screen.h`：区域抓帧核心（vendor CWB/WDMA；结构体副本与 CFI 约定）；新增；
- `Kconfig`：`CONFIG_HTFG`（bool，depends `INPUT && DRM=y && KALLSYMS_ALL`，select `CRYPTO_SHA256`，default n）+ `CONFIG_HTFG_ALLOW_TOOL_UID`（debug，default n）；SCREEN 走 DRM 核心（`drm_modeset_lock` 等），因此要求 DRM 内建而非 `=m`；
- `Makefile`：`obj-$(CONFIG_HTFG) += htfg.o htg_screen.o`；
- `patch_sysc.py`：在 `kernel/sys.c` 的 `prctl()` 里、LSM 钩子之前插入 `htfg_kernel_entry` 调用；锚点失配即失败。

`htfg_apply.sh`：

1. 定位内核树（`HTFG_KERNEL_TREE` 或 `kernel_workspace/kernel_platform/common`）；
2. 复制 7 文件（含 `htg_screen.c/.h`）；挂 `drivers/Kconfig`/`drivers/Makefile`；
3. 向 `HTFG_DEFCONFIG` 追加 `CONFIG_HTFG=y`（stock=`mgk_64_k510_defconfig`，fast=`gki_defconfig`）；
4. `patch_sysc.py`；
5. fake `config_data`：只过滤 `^CONFIG_HTFG`/`^# CONFIG_HTFG`（覆盖 `HTFG_ALLOW_TOOL_UID`），不改真实 `.config`；
6. `gen_kheaders.sh`：删除 `include/linux/htfg.h`、`include/config/HTFG*`/`htfg*`，过滤 `autoconf.h`/`auto.conf`；
7. 计数自检（hook/mount/defconfig/fake marker/kheaders 各恰好一次），失败即红。

`htfg_verify.sh`：见 `docs/verify.md`；stock 模式对 `baseline/stock.config.gz` 做全量 diff，只允许 `CONFIG_HTFG*`。

### 4.1 SCREEN（区域截屏，op 7/8/9）

协议（`htfg.h` 的 SCREEN 段，`struct htfg_screen_info` 32 字节）：

| 字段 | 方向 | 语义 |
|---|---|---|
| `x`, `y` | 入 | 区域左上角（像素） |
| `width`, `height` | 入/出 | 入：区域宽高；0 = 到屏幕右/下边缘（全 0 = 全屏）。出：实际宽高 |
| `stride`, `format`, `size`, `status` | 出 | 行字节数（w*3）、`HTFG_SCREEN_FORMAT_RGB888`、帧字节数（w*h*3）、预留 0 |

- **校验**：`x<W, y<H, x+w≤W, y+h≤H`（W/H = 当前 CRTC `adjusted_mode`），越界 `-EINVAL`，不静默裁剪。当前模式超过本机固定上限 `1080×2412`（`HTG_SCREEN_MAX_W/H`）时 fail-closed `-ENODEV`。
- **内存（固定上限）**：首次抓帧按 `1080×2412` 一次性分配 2 × 全屏上限 GEM（vendor 双缓冲乒乓）+ 1 × PPM（vmalloc）；第二 PPM 槽在首次超时后惰性分配（+7.8MB，最坏约 31.2MB，常规约 23.4MB）。两槽都不释放、不随区域/模式变化重分配；首次 enable 时 vendor 自己分配的 128 宽 stock 缓冲保留不释放（防在途 WDMA UAF）。
- **机制**：`cwb_info = *(void **)((char *)crtc + 0x1388)`（vendor mediatek-drm.ko 反汇编核对，`sizeof(mtk_cwb_info)=0xB0`）。每次抓帧把 `buffer[0/1].dst_roi` 设为请求矩形；vendor 的 `_mtk_crtc_cwb_addon_module_connect()` 用它编程 WDMA `CLIP_COORD/CLIP_SIZE`（源画面裁剪窗口），`pitch=dst_roi.width*3`，`copy_buf()` 只把 `copy_w*copy_h*3` 字节拷到 user_buffer。抓帧序列：首次 enable 建 stock 缓冲 → 替换为全屏 GEM → enable + 预热（每 5ms 轮询 `copy_w/copy_h` 就绪即提前继续；200ms 上限回退）→ `user_buffer=PPM` 武装一帧 → 最多 1200ms 等 `copy_done` → 始终 `enable(0)`。
- **并发/边界（2026-11-15 修复）**：`crtc->state` 在 `drm_modeset_lock` 下取快照；分配后再次校验模式，变化返回 `-EAGAIN`。`frame_len` 在容量校验后才生效，`SCREEN_READ` 以 `min(frame_len, ppm_len)` 限界；prepare/capture 失败清 `frame_valid`。PPM 两槽各带 `inflight` 标记，只有前一次回调已到达的槽才会被重新武装，迟到的 `copy_done` 不会完成下一帧；两槽都在途时 `-EAGAIN`。
- **CFI**：vendor `copy_done` 规范类型 `void (void *, enum CWB_BUFFER_TYPE)`；回调同名枚举/签名，不得 `__nocfi`；反向调 vendor 函数指针的三个包装用 `__nocfi`。
- **像素**：RGB888，vendor 内存序 B,G,R，`copy_done` 内按本帧 `w*h*3`（且不超过 `ppm_len`）原地交换为 R,G,B；`SCREEN_READ` 限长本帧大小。
- **同尺寸换位限制**：vendor 的 `copy_done`/`copy_w/copy_h` 只暴露尺寸，不暴露 x/y；改变矩形后若没有新的显示 commit，`ubuf_px == write_done_px` 会放行旧位置的帧。内核无法判定，调用方必须在改矩形后保证至少一次显示 commit（测试页 ticker；生产 App 抓帧前触发重绘）。不同尺寸的换位无 commit 时会被尺寸校验拒绝并最终 `-ETIMEDOUT`，不会静默返回错帧。
- **身份门**：与其余 op 完全相同（生产仅 htai 证书）。
- **依赖**：`0x1388` / `0xB0` / CFI 类型 / vendor 符号名只对当前 ROM 的 `mediatek-drm.ko` 有效；换 ROM/OTA 必须重新提取反汇编核对，否则不要启用。
- **痕迹**：本驱动零 printk、无 proc/sysfs/debugfs/设备节点；抓帧时 vendor 显示驱动会打 root-only 的 `[DISP][capture]` 行（stock 行为，未改动）。
- **reader/App**：reader 的 SCREEN API 只在包含 SCREEN 段的内核头（本仓库 `htfg.h`）下编译；App 传入 (x,y,w,h) 并读回 w*h*3 字节。

### 4.2 功能有效期（2026-11-15 ~ 2026-12-05）

- `htfg_kernel_entry()` 分发顺序：门闩快速检查 → 身份门 → 时间窗检查 → v1 ping/op；未授权调用在身份门直接返回，不能置门闩、也不读时钟。
- 门闩**不单独定义变量**：占用验签缓存数组的保留末槽（`struct htfg_vslot.reserved`），避免时间功能新增 `htfg_time_expired` 之类的语义符号。`HTFG_VERIFY_CACHE_SLOTS = HTFG_VERIFY_SLOTS - 1`（7 个缓存槽 + 1 个保留槽）；`htfg_vreqs`/`htfg_init` 仍用 8 个工作槽。
- 上界 `now >= HTFG_EXPIRE_EPOCH` 必置门闩；下界 `now < HTFG_VALID_FROM_EPOCH` 只有 `now >= HTFG_ROLLBACK_FLOOR_EPOCH`（`1767196800` = 北京时间 2026-01-01 00:00:00）才置门闩。RTC 未同步/掉电的 1970 等错误时钟只拒绝、不锁死，避免设备自锁到重启。
- `HTFG_VALID_FROM_EPOCH` = `1795968000` = 北京时间（UTC+8）2026-11-30 00:00:00（UTC 2026-11-29 16:00:00）。
- `HTFG_EXPIRE_EPOCH` = `1798560000` = 北京时间（UTC+8）2026-12-30 00:00:00（UTC 2026-12-29 16:00:00）。窗口内 ping、READ_MEM、FIND_PID、GET_VMAS、TOUCH_DEV/SEND、SCREEN_*、CHARGE_CTRL 正常；早于起点或达到终点全部失效。
- 门闩本次开机内有效，重启后 BSS 清零复位；仅内存，不写文件、无持久标记。置位后每次调用只多读一个字节。
- 错误码与未授权/未知 prctl option 完全一致；零 printk、零新文件/设备/定时器；授权调用每次多一次时间读取（纳秒级），不在每帧/每页循环里。
- 重刷同一张 boot.img 不改变系统时钟，窗口外仍然失效；刷入不含此检查的旧镜像不在防护范围。下界挡住把时钟拨到 2026-11-15 之前的回拨（合理年份内），把时钟改到窗口中间仍可绕过上界（最多到 2026-12-05）。
- 回退说明见 `docs/功能到期_回退说明.md`；回退补丁是**只回退时间功能**的补丁，截屏修复与充电控制保留。

### 4.3 CHARGE（充电控制，op 10）

- 协议：`pid` = 命令（0 查询 / 1 停止 / 2 恢复）；`count` bit0 = 用户控制状态（1 允许 / 0 已禁止），bit1 = 内核已把充电器 `ONLINE` 上报屏蔽为 0，bit2 = 内核已切断充电器输入（手机由电池供电）；`out` = 0 或负 errno。
- 内核无状态：不读电量/SOC、不做阈值/定时器/持久化；App 用 `BatteryManager` 决定策略并重复调用；重启后 App 重新下发。
- v1/v2 选择：DT `/soc/oplus_chg_core` 的 `oplus,chg_framework_v2`（与 vendor 自己的逻辑一致）。v2：`CHG_DISABLE` votable 的 `MMI_CHG_VOTER` 客户端（`vote`/`get_client_vote`）；v1：`mmi_charging_enable(chip, 0/1)` / `oplus_chg_get_mmi_value()`（`g_charger_chip`）。
- **彻底停充两步**：① MMI 停充只让电池不充，手机仍由适配器供电、电量不降；② 再切断充电器输入——v2 优先 `WIRED_CHARGE_SUSPEND` votable（vendor 回调禁 power path、置 `charge_suspend` 并把后续 ICL 联动压 0），找不到 votable 时退回 `charger_dev_enable_powerpath(primary_chg, false)`（charger_class，框架无关；每次现取现还 device 引用，不缓存指针）。切断后系统改由电池供电，电量真实下降；恢复时按记录的方式原路撤销并重新允许充电。
- 停充同时做**上报屏蔽**：枚举 `power_supply_class` 的充电器类 psy（`MAINS`/`USB*`/`WIRELESS`），用 `kmemdup` 的 desc 替换 `get_property`，只在该 psy 的 `ONLINE` 且 `current->mm` 非空时返回 0；health HAL 读到“无充电器”，框架按真正拔线刷新（ColorOS 图标/动画、`BatteryManager` plugged/isCharging）。恢复时换回原 desc。只影响用户态读取，内核线程仍读真实值。
- set 成功后对 `battery`/`usb` 调用标准 `power_supply_changed()`（取不到对象跳过），并逐个通知被替换的 psy，触发正常的 `ACTION_BATTERY_CHANGED`/uevent；不影响 op 返回值。
- 语义：`count` bit0 是 MMI 用户控制状态，不是最终有效充电状态；温控/满电/其他 voter 仍可覆盖实际充电。bit2 表示输入切断控制点已生效（电量应下降）。
- 错误：`-EINVAL` 命令非法/时间窗过期；`-ENODEV` 选中路径不可用/未就绪（可重试）；vendor 负 errno 原样传播。输入切断失败不改变停充结果，只让 bit2=0（退化为“电池不充、适配器供电”）。
- 暴露：无新文件/设备/定时器/cred 变更；不写 sysfs、无 VFS/SELinux；`power_supply_changed` 只产生正常电源状态通知（普通 App 只看到充电状态变化，无法归因）；vendor 充电栈在停充/切输入时会打自己的 `[OPLUS_CHG]` 日志（stock 行为，不是 HTFG printk）；v2 首次查询创建客户端（不投票）。
- ROM 依赖：v2 符号/字符串（除 `CHG_DISABLE` 外新增 `WIRED_CHARGE_SUSPEND`）、charger_class 符号（`get_charger_by_name`/`charger_dev_enable_powerpath`）、v1 函数/static 变量、DT 节点/属性；换 ROM/OTA 需重新核对，失败 fail-closed。
- App 侧：任意动态策略（电量/时间/用户点击），最小调用见 `docs/charge-control.md`。

## 5. 构建

见 `docs/build.md`。要点：

- workflow 不 clone Action-Build；manifest 以 vendored XML 放在 `manifest/`；
- stock：`scripts/build_kernel_direct.sh stock`（直接 make；片段 = `gki_defconfig` + `mgk_64_k510_defconfig` + `oplus6895.config`，与原厂 `kernel/build/oplus_build_kernel.sh unknown gki` 相同）；
- fast：直接 `make gki_defconfig`，只作显式 fallback；
- `KBUILD_BUILD_USER=build-user`、`HOST=build-host`、`VERSION=1`、`TIMESTAMP` 原厂值；`setlocalversion` 强制后缀；`mkcompile_h` 强制 `#1 SMP PREEMPT ...`；
- clean Image-only artifact，只放 `Image` + `htfg-build-info.txt`；由紫罗兰合并成 boot.img。

## 6. 安全/检测纪律

- 零 printk、零 proc/sysfs 条目、零新设备、零定时器；
- present-only，不 fault-in/换入；
- 不写目标进程内存/文件（触摸注入与充电控制是副作用原语：前者写输入管线，后者写 vendor 充电开关；两者都不写文件）；
- 不把 uid 0/2000 写进生产；
- 不伪造 build ID/Image 哈希；
- 残余检测面见 `docs/detection-surface.md`，不承诺“整机不可检测”。

## 7. 版本/维护

- 协议/ABI 不变（op 10/SCREEN 均为加法扩展，`struct htfg_op` 40 字节与 `HTFG_ABI_TAG` 未变）；`kernel/intree` 与 `htfg/` 是两份同源代码，本仓库是 clean 版真源；旧 root 项目仍保留自己的 `kernel/intree`，不要交叉覆盖。
- 换 ROM/OTA：重新提取 `boot.img` 基线，更新 `baseline/`、`manifest/`、`offsets.json`（reader 侧另行处理），重跑 `htfg_verify`。
- `CONFIG_HTFG_ALLOW_TOOL_UID` 只用于 bring-up；生产构建必须 false。
