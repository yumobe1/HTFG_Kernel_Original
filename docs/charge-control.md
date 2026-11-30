# 充电控制（CHARGE_CTRL，op 10）

- 状态：**2026-11-16 第三轮：停止充电升级为“彻底停充”（MMI 停充 + 切断充电器输入，手机改用电池供电、电量下降）；第二轮的上报屏蔽已真机验收；待云构建 + 刷机 + 真机验收**
- 载体：**clean**（`HTFG_Kernel_Original/`）；`kernel/intree/`（root）不动
- App：由用户自行集成（本文给最小调用示例；`NEW_AI_JiaoBen` / `UI_Fetch_KM` 的 App 侧代码不在本仓库）
- 关联：`docs/design.md` §4.3、`docs/detection-surface.md` §2、`htfg/htfg.h` CHARGE 段

## 1. 需求与定案

需求是**运行时控制手机是否可以充电**，且**不能是固定电量设定**。定案：

1. 内核只提供**无状态原语**：查询 / 停止 / 恢复 vendor 充电栈的 MMI 用户开关；
2. 内核**不读电量、不做阈值、不做定时器、不做重启持久化**；
3. Android App（htai 签名）负责策略：何时停、何时恢复、电量读数、重试、重启后重发；
4. 不写 `/sys`、不建文件/设备/定时器；直接调用 vendor 已加载模块的 MMI 控制函数/votable；
5. **停充时必须让系统同步进入“未充电”**：只停 MMI 时 ColorOS 仍按“插线在线”画充电图标（`BatteryManager.isCharging()/isPlugged()` 也随插线），所以停充期间内核把充电器类 `power_supply` 的 `ONLINE` 在用户态读取时上报为 0，health HAL 读到“无充电器”，框架按真正拔线处理（状态栏无充电图标/动画，API 显示未插线/未充电）。
6. **“停止”是彻底停充**：只停 MMI 时电池不充，但手机仍由适配器供电、电量不下降（用户实测确认这不算“真正停掉”）；因此再切断充电器输入（v2 `WIRED_CHARGE_SUSPEND` votable；兜底 charger_class `charger_dev_enable_powerpath()`），系统改由电池供电、电量真实下降。USB 数据只依赖 VBUS 在线与 USB PHY，不受输入切断影响（需真机复核）。

这样“按电量/时间/场景自动停充”的任何规则都在 App 侧，内核侧没有固定 SOC，也没有文件残留。

## 2. 协议（`htfg/htfg.h`）

复用 40 字节 `struct htfg_op`（`HTFG_ABI_TAG` 不变），新增 op 10：

```c
#define HTFG_OP_CHARGE_CTRL 10
#define HTFG_CHARGE_QUERY    0   /* pid = 0：查询 */
#define HTFG_CHARGE_DISABLE  1   /* pid = 1：停止充电 */
#define HTFG_CHARGE_ENABLE   2   /* pid = 2：恢复充电 */
```

| 项 | 语义 |
|---|---|
| 入 `pid` | 命令：0 查询 / 1 停止 / 2 恢复 |
| 出 `count` bit0 | 当前**用户控制状态**：1 = 允许充电，0 = 已禁止 |
| 出 `count` bit1 | 内核已把充电器 `ONLINE` 上报屏蔽为 0（用户态看到“未插线”） |
| 出 `count` bit2 | 内核已切断充电器输入（手机由电池供电，电量应开始下降） |
| 出 `out` | 0 或负 errno（按 int32 读） |
| `-EINVAL` | 命令非法；或时间窗过期（与其他 op 相同） |
| `-ENODEV` | DT 选中的 vendor 路径不可用/未就绪；可重试 |
| `-ENOMEM`/`-EIO`/其他负值 | vendor 返回的 errno 原样传播 |
| 通道级 `-EINVAL` | 身份门未命中（冷验签；正结果缓存 5 分钟滑动、命中续期）；按既有逻辑短重试（约 10×5 ms），不要与 op 级 `out=-EINVAL` 混淆 |

`count` bit0 是 **MMI 用户控制状态**，不是最终有效充电状态：温控、满电、充电上限等其他 voter/逻辑仍可能断开实际充电。bit1 表示内核当前是否装着“ONLINE=0”上报屏蔽（停止成功后应为 1，恢复后为 0）。bit2 表示输入切断控制点是否生效（停止成功后应为 1，恢复后为 0）；输入切断失败只影响 bit2（退化为“电池不充、适配器供电”），不改变 op 成功与否。实际状态请用 `BatteryManager` / `dumpsys battery` 看。

## 3. v1/v2 选择（DT）

vendor 自己用 DT 节点 `/soc/oplus_chg_core` 的 `oplus,chg_framework_v2` 属性选择充电框架：

- 属性为真 → v2（`oplus_chg_v2.ko`）；
- 属性为假或节点缺失 → v1（`oplus_chg.ko`）。

内核用**同一个属性**选择，选中后只走该框架，不“先试 v2 再回退 v1”。v2 选中但 `CHG_DISABLE` 尚未创建时返回 `-ENODEV`，App 重试即可；不会误走 v1。

| 项目 | v1（旧框架） | v2（新框架） |
|---|---|---|
| 控制对象 | `chip->mmi_chg` 单标志 | `CHG_DISABLE` votable 的 `MMI_CHG_VOTER` 客户端 |
| 停止/恢复 | `mmi_charging_enable(chip, 0/1)` | `vote(votable, "MMI_CHG_VOTER", !val, !val, false)` |
| 查询 | `oplus_chg_get_mmi_value()` → `g_charger_chip->mmi_chg` | `get_client_vote(votable, "MMI_CHG_VOTER")`，`state = !vote` |
| 原厂 sysfs | 同名节点 `mmi_charging_enable` 读写 `chip->mmi_chg` | 同名节点 store 调 `vote`、show 用 `!get_client_vote` |
| 日志/tracking | 函数内部有 `chg_err("set mmi_chg")` + tracking upload（stock sysfs 同样） | 直接 `vote` 主要是 `pr_debug`；跳过 sysfs store 的 tracking MMS |
| 符号 | 全局函数 + static `g_charger_chip` | 全局 `find_votable`/`vote`/`get_client_vote`（非 EXPORT_SYMBOL） |
| 输入切断 | 无框架内 votable → 走 charger_class 兜底 | `WIRED_CHARGE_SUSPEND` votable（`VOTE_SET_ANY`）的 `MMI_CHG_VOTER` 客户端 |

输入切断在两种框架下共用兜底：`get_charger_by_name("primary_chg")` + `charger_dev_enable_powerpath(chg, false/true)`（MTK `charger_class`，`mt6375` 驱动实现为 buck 使能开关）。`get_charger_by_name()` 内部会 `get_device()` 持一个 device 引用，因此每次调用都在返回后立即 `put_device()` 归还，**不缓存 `charger_device` 指针**——引用计数回到基线，内核里不留常驻差异（`put_device` 是内核内建函数，内建驱动直接调用，无需 kallsyms）。v2 优先投票 `WIRED_CHARGE_SUSPEND`：vendor 回调会禁 power path、置 `chip->charge_suspend`（后续 ICL 写入被联动压 0），恢复时还会自动重跑 ICL 选举。

本机（OnePlus PGZ110 / Android 15 / PGZ110_15.0.0.1600）大概率 v2；v1 路径是给 v1 framework 的兼容。

## 4. 内核实现

只改 `htfg/htfg.h`、`htfg/htfg.c`、`htfg/Kconfig`：

- `htfg/htfg.c` 新增 `htfg_charge_*` 静态函数/数据、`__nocfi` 包装、`htfg_charge_lock` 互斥锁；
- **输入切断**（`htfg_charge_input_cut` / `htfg_charge_input_restore`）：v2 先 `find_votable("WIRED_CHARGE_SUSPEND")` 并以 `MMI_CHG_VOTER` 投 true（`VOTE_SET_ANY`）；投票失败或 votable 不存在时，`kallsyms_lookup_name` 解析 `get_charger_by_name`/`charger_dev_enable_powerpath`，由 `htfg_charge_powerpath()` 现取 `primary_chg`、调用 `enable_powerpath(false/true)`、再 `put_device()` 归还引用（不缓存指针）。用枚举 `cut_mode` 记录生效方式（votable / powerpath / 无），恢复时按原路撤销；`count` bit2 由 `cut_mode` 得出；
- 新增 `htfg_ps_*` 上报屏蔽段：`class_for_each_device(power_supply_class, ...)` 枚举充电器类 psy（`MAINS`/`USB*`/`WIRELESS`），为每个 psy `kmemdup` 一份 `power_supply_desc`、把 `get_property` 换成 `htfg_ps_get_property`（只在该 psy 的 `ONLINE` 且 `current->mm` 非空时返回 0），停充时把 shadow 换进 `psy->desc`、恢复时换回原 desc；shadow 常驻不释放，避免恢复后的并发 UAF；
- 只影响用户态读取；内核线程（vendor 充电栈/workqueue/uevent 构造）`current->mm` 为空，仍读真实值，避免干扰充电逻辑；
- set 成功后对 `battery`/`usb` 调用标准 `power_supply_changed()`（取不到对象跳过），并逐个通知被替换的充电器 psy，触发正常的 `ACTION_BATTERY_CHANGED`/uevent；通知不改变 op 返回值；
- 用 `kallsyms_lookup_name()` 解析选中框架的 vendor 符号；成功才缓存，失败下次重试（`get_charger_by_name`/`charger_dev_enable_powerpath` 只在输入切断兜底时解析）；
- `of_find_node_by_path("/soc/oplus_chg_core")` + `of_property_read_bool(..., "oplus,chg_framework_v2")` 选择 v1/v2（内存读取，不读文件）；
- 零 printk；无文件/设备/定时器/cred 切换；不写 sysfs；
- `Kconfig` 的 `depends` 增加 `OF && POWER_SUPPLY`（stock `CONFIG_OF=y`、`CONFIG_POWER_SUPPLY=y`），help 增加 Step 7。

## 5. 查询到底查什么

- 查 vendor 充电驱动的 **MMI 用户开关状态**（1 允许 / 0 禁止），不是电量/电流/电压/温度，也不读文件；
- v2 首次查询会在 vendor votable 的客户端表里新建 `MMI_CHG_VOTER` 客户端（`kstrdup`，value 0/enabled=false），**不投票、不改变有效投票、不影响充电**；原厂 sysfs show 同样会创建；
- 客户端表满或分配失败时查询返回负 errno；
- 为什么需要查询：内核无状态，App 需要读当前开关（重启默认值、其他服务改过、设置后回读）。

## 6. App 侧最小调用

### 6.1 JNI / C

App 的 `htfg.h` 副本需要同步本仓库 `htfg/htfg.h` 的 CHARGE 段（或直接 include clean 头）。最小调用：

```c
#include <errno.h>
#include <sys/prctl.h>
#include <linux/htfg.h>   /* App 内的同步副本 */

/*
 * 返回 0 成功（*state = 状态位：bit0 允许/禁止，bit1 屏蔽已装，bit2 输入已切断）；负 errno 失败。
 * 通道级 -EINVAL（冷验签）按 App 既有逻辑短重试。
 */
int htfg_charge_ctrl(unsigned int cmd, int *state)
{
	struct htfg_op op = { 0 };
	long ret;

	op.op = HTFG_OP_CHARGE_CTRL;
	op.pid = cmd;
	op.tag = HTFG_ABI_TAG;
	ret = prctl(HTFG_PRCTL_MAGIC, (unsigned long)&op, 0, 0, 0);
	if (ret != 0)
		return -errno;		/* 通道级失败（含冷验签 -EINVAL） */
	if ((int32_t)op.out < 0)
		return (int32_t)op.out;	/* op 级失败 */
	*state = (int)op.count;
	return 0;
}
```

- App 必须用 htai 证书签名（身份门；不限定包名）。
- 调用放在后台线程/服务，不在 UI 线程阻塞。
- `prctl` 通道级 `-EINVAL` 可短重试（冷验签）；`op.out=-EINVAL` 是 op 级错误（非法命令/时间窗），不要重试。

### 6.2 Android 策略示例（任意动态规则）

```java
BatteryManager bm = context.getSystemService(BatteryManager.class);
int cap = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);

// 示例：用户设定“到 N% 停充、低于 M% 恢复”；N/M 由 App 任意决定，
// 内核没有固定阈值。也可以在充电场景/时间/温度等条件下调用。
if (cap >= stopAt) {
    htfgChargeCtrl(HTFG_CHARGE_DISABLE);
} else if (cap <= resumeAt) {
    htfgChargeCtrl(HTFG_CHARGE_ENABLE);
}
```

- 内核不读电量；`cap` 来自 `BatteryManager`。
- App 可在前台服务/定时任务/用户点击时调用；没有 root、没有无障碍。
- **重启后 vendor 状态复位为允许**：App 需要保存自己的策略（App 私有数据）并在开机后重新下发；内核不写文件、不持久化。
- App 进程被杀后，vendor 里的最后一次状态仍保持（例如停止），直到恢复/重启；App 应明确处理这一点。

## 7. 检测面与文件边界

- **设备侧不写、不建、不改任何文件**：无 `/sys` 写、无 `/proc`/debugfs/设备节点、无 `/data`、无配置/分区/时钟；无脚本/模块/容器；无持久化标记。
- set 后的 `power_supply_changed()` 只触发标准电源状态通知（正常 uevent/`ACTION_BATTERY_CHANGED`），不是 HTFG 自造的用户态痕迹；原厂 sysfs store 同样会通知。普通 App 只看到电池/充电状态变化，无法归因到 HTFG。
- 停充期间的 ONLINE 屏蔽对**用户态**（health HAL、App、shell）一致生效：`/sys/class/power_supply/*/online` 读 0、`dumpsys battery` 的 AC/USB powered=false、`BatteryManager` plugged=0/isCharging=false，与真实拔线不可区分；内核线程（workqueue/uevent 构造）仍读真实值，`/sys/kernel` 的 netlink uevent 里 `POWER_SUPPLY_ONLINE` 仍是 1——这是已知口径差，普通 App 读不到内核 uevent（需 root）；vendor `oplus_chg` 节点（如 `mmi_charging_enable`、`usb/otg_online`）也仍是真实状态，普通 App 受 SELinux 限制大多读不到。
- DT 读取是内存操作；vendor 状态在内存，重启/模块重载复位。
- HTFG 本身零 printk；v2 直接 `vote` 跳过 sysfs store 的 tracking MMS；v1 路径（DT 选中 v1 时）触发 vendor 自己的 `set mmi_chg`/`[OPLUS_CHG]` 日志与 tracking（stock sysfs 控制同样），不是 HTFG printk。**输入切断会触发 vendor `WIRED_CHARGE_SUSPEND` 回调自己的 `chg_info` 日志**（如 `charger suspend change to true by MMI_CHG_VOTER`、`disable wired input`；恢复时 `rerun icl vote`）——stock 行为（原厂接电源/协商路径同样打印），不是 HTFG printk。
- 普通 App：无新增 `/proc`/`/sys`/debugfs/设备/定时器/文件；无新 SELinux denial/audit；充电状态变化本身对 `BatteryManager` 可见（需求本身），但无法归因到 HTFG。
- root/特权：Image 里新增静态代码/`.rodata` vendor 符号名与 DT 路径/属性字符串（新增 `WIRED_CHARGE_SUSPEND`、`primary_chg`、`get_charger_by_name`、`charger_dev_enable_powerpath`）、`System.map`/kallsyms 的 `htfg_charge_*` 本地符号；与既有 `htfg_kernel_entry`/`htg_screen_*` 同级。公开仓库/commit/docs 可读。
- 时间窗：op 10 与其他 op 一样受 `docs/design.md` §4.2 的有效期限制；窗口外返回 `-EINVAL`。时间功能未来删除时，按 `docs/功能到期_回退说明.md` 的“只回退时间”补丁保留充电控制。

## 8. 验证矩阵（用户构建后执行）

| 项 | 输入/操作 | 期望 |
|---|---|---|
| 查询默认 | op 10 `pid=0` | `count` bit0=1、bit1=0、bit2=0；无错误 |
| 停止 | `pid=1` | `count` bit0=0、bit1=1、**bit2=1**；插线时电池净电流转为放电（与拔线相当）、状态=放电中、电量开始下降；`dumpsys battery` **USB powered=false**；`BatteryManager.isCharging()=false`、`isPlugged()=0`；状态栏充电图标消失、无充电动画/通知 |
| 恢复 | `pid=2` | `count` bit0=1、bit1=0、bit2=0；`USB powered=true`、plugged=2、充电恢复（快充可能重新协商）、图标出现 |
| 回读 | 停止后再查询 | `count` bit0=0、bit1=1、bit2=1；恢复后 bit0=1、bit1=0、bit2=0 |
| 电量下降 | 停止后保持插线 5–10 分钟 | 电量百分比真实下降（与拔线放置同速；直播等高负载更快） |
| 拔插充电器 | 停止状态拔插 | 停止状态保持（vendor 状态 + 屏蔽 + 输入切断投票）；重插后电量仍不上升；恢复后正常充电 |
| 重启 | 停止后重启 | 屏蔽/输入切断随 BSS 清零、vendor 复位为允许（查询 bit0=1、bit1=0、bit2=0）；App 重新下发 |
| USB 数据 | 停充期间 adb/文件传输 | 保持可用（VBUS 在线与 USB PHY 不依赖输入限流；恢复时可能出现一次“USB 用途”弹窗，等同重插，以真机为准） |
| 多电量点 | 50%/80% 等 | 查询/设置均正常；无固定 SOC 逻辑 |
| 快充适配器 | 用 VOOC 充电器停止/恢复 | 停止后同样断电（功率路径关闭）、恢复后快充重新协商；若异常需记录 vendor 日志 |
| 非法命令 | `pid=3` | op 级 `-EINVAL` |
| 时间窗 | 窗口外调用 | 通道级/op 级 `-EINVAL`（与其他 op 一致） |
| 冷验签 | App 冷启动首调 | 通道级 `-EINVAL` 后短重试成功（既有逻辑） |
| 并发 | 多线程查询/停止/恢复 | 无 oops/CFI/KASAN；状态一致（内核互斥锁） |
| 日志 | 设备侧 | 无 HTFG printk；输入切断/恢复会看到 vendor `[OPLUS_CHG]` 的 `chg_info` 行（stock 行为，非 HTFG） |
| 节点 | `/proc`/`/sys`/debugfs | 无新增 HTFG 条目 |

像素/帧相关回归（UI 拉取、截屏、触摸）不应受影响：op 10 只在被调用时执行。

## 9. 限制

- vendor 符号/DT 节点是 ROM 特定依赖；换 ROM/OTA 必须重新核对，失败 `-ENODEV`。
- v1 的 `g_charger_chip` 是 static 数据；`KALLSYMS_ALL=y` 下应可解析，但若厂商模块裁掉本地符号，v1 路径可能不可用（v2 为主路径）。
- v2 其他 voter/系统服务可覆盖：`count` 只是 MMI 用户控制状态，不是最终有效充电状态。
- v1 的 `unwakelock_chg==1` 会返回 `-EINVAL`（与非法命令同码）；按 op 级错误处理。
- 无低电量保护、无重启持久化：由 App 策略负责；重启后必须重新下发。
- vendor 模块 unload/reload 会使缓存的函数指针/votable 指针失效；正常充电模块不卸载，未处理。
- **输入切断的稳定性依赖 vendor 投票体系**：`WIRED_CHARGE_SUSPEND` 是 `VOTE_SET_ANY`，我们的 true 票不会被其他 voter 覆盖；但 vendor 在 QC/PD 协商等流程里会用 `vote_override` 临时强制结果，可能出现短暂（毫秒级）重新上电窗口；重启/快充重新协商后以 bit2 与实测电流为准。若换 ROM 后 `WIRED_CHARGE_SUSPEND` 不存在，兜底直接关 power path；再失败则退化为“电池不充、适配器供电”（bit2=0）。
- 输入切断只断充电器的输出供电（buck/power path），不动 USB gadget 与 VBUS 检测；若个别 ROM 的 PHY 供电跟随 power path，USB 数据可能受影响——以真机验证为准（本 ROM 预期不受影响）。
- `power_supply_changed()` 是标准通知；屏蔽基于 health HAL 读 `/sys/class/power_supply/*/online` 的路径。若换 ROM 后 health HAL 改读 vendor 自有节点（不复用 power_supply），UI 可能仍不刷新，需要按该 ROM 的读取路径调整屏蔽对象。
- 屏蔽只影响用户态读取（`current->mm` 非空）；内核线程/workqueue 仍读真实 ONLINE，所以内核 netlink uevent 的 `POWER_SUPPLY_ONLINE` 与 vendor `oplus_chg` 节点仍是真实值（root 可交叉比对）。
- 公开仓库/文档/commit 会暴露本功能和 vendor 依赖；root/特权可读 kallsyms/dmesg；不承诺整机不可检测。
