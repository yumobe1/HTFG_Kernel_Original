# 检测面

目标不是“任何手段都检测不到”，而是把**自编内核 + root 方案**留下的明显痕迹清掉，并把无法消除的残余登记清楚。

## 0. 开发与修改红线（风控 / 暴露风险）

**所有功能开发和修改都必须把“被各类 App 风控检测”和“暴露面扩大”作为前置约束评估**，不能只看功能是否可用。任何新 op / 新路径合入前至少逐项确认：

- **可观测面零新增**：不新增 `/proc`、`/sys`、debugfs、设备节点、文件、定时器、工作队列名、内核线程、sysfs 属性或 `ioctl`；确需新增时必须在本文登记原因与暴露面。
- **日志零新增**：`htfg` 自身不写 `printk`/`pr_info`/`WARN`/`BUG`；改动不得让 vendor 驱动产生原本没有的日志（会触发 vendor 日志的路径要在本文登记为“stock 行为”并说明是否可归因）。
- **符号与字符串最小化**：避免新增全局符号、`System.map`/kallsyms 可见名、OEM 符号名/DT 路径字符串、容易归因的 `htfg` 字样（包括函数名、结构体名、字符串常量、panic 信息）；无法避免的必须在本文 §1/§2 登记。
- **进程与系统状态零可归因变化**：不改调用者线程凭据/调度/优先级，不产生可见的离群耗时（syscall 延迟、卡顿、CPU 份额）；不改变目标进程 RSS、`min_flt`/`maj_flt`、swap、atime、`/proc/<pid>` 可读差异或 SELinux 上下文；不留下常驻内存/引用/设备引用差异（新分配要释放、不缓存裸指针）。
- **行为对普通 App 与 stock 不可区分**：未授权的 prctl/通道返回 `-EINVAL`（与 stock 未知 option 一致，不返回 `-EPERM`/`-ENOSYS` 等指纹）；不新增 SELinux 规则；不引入新的标准广播/uevent/属性/文件副作用；不改原厂可见的 `/proc/version`、`/proc/config.gz`、kheaders、BTF、`KALLSYMS_ALL` 等公开面。
- **权限与持久化克制**：生产构建不保留 uid 0/2000 白名单（`DEBUG_TOOL_UID=false`）、不写任何 App 静态 uid；不落盘持久化状态；不在 clean boot 上保留 root 调试。
- **核心路径检查**：功能开关、有效期门闩、错误分支、日志分支都不得在检测面留下“只有开启该功能才出现”的痕迹（例如新符号、新字符串、新节点）；新增 op 不得让 stock 路径产生不同时机/顺序的系统调用或文件访问。
- **文档与仓库暴露**：仓库为 public，源码/`docs/`/commit message 本身也是可读暴露面；新增功能的同时同步更新 `docs/detection-surface.md` 的公开面表、残余列表与本节评估结论，不要只写“功能说明”而不写风控影响。
- **验收口径**：提交前对照本文 §1/§3/§4 复核；任何新暴露面必须要么消除，要么在本文明确登记为残余并说明无法消除的原因，不允许静默新增。

## 1. 公开面逐项

| 面 | 原厂 | clean 内核 | 处理 |
|---|---|---|---|
| `/proc/version` / `uname` | `5.10.236-android12-9-o-g38e2c85bc7af (build-user@build-host) ... #1 SMP PREEMPT Mon Jan 12 09:35:58 UTC 2026` | 同左 | `KBUILD_BUILD_USER/HOST/VERSION/TIMESTAMP` + `setlocalversion` + `mkcompile_h` |
| `linux_banner` 的 user@host | `build-user@build-host` | 同左 | 不再出现 `runner@...` |
| `/proc/config.gz` | 无 KSU/SUSFS/KPM/BBG/HTFG | **与原厂逐字节一致**（报告层把 thermal 名对齐为 REALME；真实 `.config` 仍是 OPLUS，见 §4.1） | fake `config_data` 过滤 `^CONFIG_HTFG`/`^# CONFIG_HTFG`，并把 `CONFIG_MTK_OPLUS_THERMAL=m` 报告为 `CONFIG_MTK_REALME_THERMAL=m` |
| `/sys/kernel/kheaders.tar.xz` | 无 HTFG；REALME 热符号 | 无 HTFG；REALME 热符号（报告对齐） | `gen_kheaders.sh` 删除 `include/linux/htfg.h`、`include/config/HTFG*`，过滤 `autoconf.h`/`auto.conf`，并把 OPLUS 热符号替换为 REALME |
| `/sys/kernel/btf/vmlinux` | 无（BTF 关闭） | 无 | 不启用 `CONFIG_DEBUG_INFO_BTF` |
| `/proc/kallsyms` | 无 `ksu_`/`susfs`/`kpm`；有原厂符号 | 有 `htfg_kernel_entry`/`htfg_*`/`htg_screen_*`；时间门闩不再新增 `htfg_time_expired`（复用验签缓存保留末槽，见 §2） | 本 ROM 普通 App/shell 读不了；root/特权可读，属残余 |
| `System.map` / `vmlinux` | 无 HTFG | 有 `htfg_kernel_entry` | 只存在于构建产物/特权读取面 |
| 内核模块 ABI | 原厂 CRC | 依赖源码/config 一致性 | 首启看 vendor 模块；失败回滚 |
| build ID / Image SHA-256 | 原厂值 | 必然不同 | 不可消除；不要伪造 |
| bootloader / TEE / AVB / Play Integrity | 原厂 | 未改 | 用户自有方案；本项目不处理 |

## 2. 最近两个 HTFG 版本的检测结论

2026-10-19 的改动是**减少**痕迹：

- 目标内存读取改为 present-only（`follow_page(FOLL_GET|FOLL_FORCE)`，不 fault-in/换入），目标 RSS / `min_flt` / `maj_flt` / swap 不回增；
- 冷验签投 `system_wq` 异步执行，不在调用者线程 `override_creds`/文件 I/O，去掉调用者线程 1.7–5.1 ms 的离群和 system_server 凭据暴露；
- 未授权统一 `-EINVAL`，与 stock 未知 prctl option 不可区分，去掉 `-EPERM` 指纹。

仍在外围、本 clean 项目处理/登记的：

- `/data/app`/子目录 open 补 `O_NOATIME`（`htfg_kopen_noatime`，`-EPERM` 时回退不带，避免验签被目录 atime 保护打断）；`packages.list`/`base.apk` 原有 `O_NOATIME` 保留；
- `CONFIG_IKHEADERS` 泄漏（kheaders 补丁 + 产物校验）；
- `ksu_htfg_prctl` 符号名（改为 `htfg_kernel_entry`，源码不再含 `ksu` 字面量）；
- 原厂 BTF 本就关闭（不启用）；
- `CONFIG_CRYPTO_SHA256=m` 会触发模块自动加载（dmesg）；clean 构建要求 `y`（Kconfig 的 `HTFG` 会 `select CRYPTO_SHA256`，verify 断言）。
- 2026-11-15 的时间门闩不再新增独立符号：占用 `htfg_vslots[]` 的保留末槽（`struct htfg_vslot.reserved`），`System.map`/`kallsyms` 中不再出现 `htfg_time_expired`；`htfg_verify.sh` 的成功日志也不再打印语义符号名（grep 检查不变）。既有 `htfg_kernel_entry`/`htg_screen_*` 仍保留（功能本身，见 §4 第 3 条）。
- SCREEN（区域截屏）不新增任何 proc/sysfs/debugfs/设备节点，驱动零 printk；抓帧瞬间 vendor 显示驱动会打 root-only 的 `[DISP][capture]` 行（stock CWB 行为，未改 vendor）。常驻内存常规 23.4MB（2×全屏 GEM + 1×PPM），首次超时后第二 PPM +7.8MB（最坏 31.2MB）；在 App 侧只能表现为全局 `meminfo` 的几 MB 波动，无法归因；`/proc/vmallocinfo` 对本 ROM 的 App/shell 不可读。
- CHARGE_CTRL（op 10，充电控制）不新增任何 proc/sysfs/debugfs/设备节点/定时器/文件；DT 读取（`of_find_node_by_path`/`of_property_read_bool`）是内存操作，不读文件、不走 VFS/SELinux。v2 路径直接 `vote`，跳过 vendor sysfs store 的 tracking MMS；v1 路径（DT 选中 v1 时）触发 vendor 自己的 `set mmi_chg`/`[OPLUS_CHG]` 日志与 tracking（stock sysfs 控制同样），不是 HTFG printk。**彻底停充的输入切断**会走 vendor `WIRED_CHARGE_SUSPEND` 回调，触发其自带的 `[OPLUS_CHG]` `chg_info` 日志（`charger suspend change to ...`、`disable wired input`、恢复时 `rerun icl vote`）——stock 行为，不是 HTFG printk。HTFG 自身零 printk。set 成功后只对 battery/usb 补发标准 `power_supply_changed()`（正常 uevent/`ACTION_BATTERY_CHANGED`；原厂 sysfs store 同样通知；普通 App 只看到充电状态变化，无法归因；不是 HTFG 自造痕迹）。**停充期间**替换充电器类 `power_supply` 的 `get_property`：用户态读 `ONLINE` 一律 0（health HAL 因此按真正拔线刷新，`/sys/class/power_supply/*/online`、`dumpsys battery`、`BatteryManager` 全部一致）；只影响用户态读取（`current->mm` 非空），内核线程/workqueue/uevent 构造仍读真实值，vendor `oplus_chg` 节点也仍是真实状态——root 可交叉比对，普通 App 受 SELinux 限制大多读不到。Image 新增 vendor 符号名与 DT 路径/属性字符串（root-only；本轮新增 `WIRED_CHARGE_SUSPEND`、`primary_chg`、`get_charger_by_name`、`charger_dev_enable_powerpath`）、`System.map`/kallsyms 的 `htfg_charge_*`/`htfg_ps_*` 本地符号（与既有 htf 符号同级）；公开仓库可见。vendor 状态在内存，重启/模块重载复位，无持久化。兜底路径的 `charger_device` 引用在用完后立即 `put_device()` 归还（不缓存指针），不在内核里留下常驻的 device 引用差异。持有 htai 私钥 == 可控制充电（与读内存/触摸同级）。
- SENSOR（op 21/22，传感器读流诊断/改写；op 23 仅测试用事件注入探针）不新增 proc/sysfs/debugfs/设备节点/定时器/线程/文件，零 printk；仅在 `vfs_read()` 返回前增加一次 `file->f_op` 指针比较，开启 DIAG/TEST/SWEEP 时才对匹配的 `hf_manager` read 缓冲做 `copy_from_user`/`copy_to_user`。`System.map`/kallsyms 新增本地符号（`htg_sensor_*`、`htg_sensor_sweep_*`、静态向量表），公开仓库源码/`docs/sensor-substitute.md`、`docs/sensor-phase2-event-feasibility.md` 可见；与既有传感器 op 同级残余。TEST/SWEEP 为真机验证用开关，生产不启用时为零行为变化。op 23（`SENSOR_EVTEST`）仅在测试开启且已有 hf_manager read 返回时，通过 `kallsyms_lookup_name` 解析并调用 `hf_manager` 的 static 上报函数（`hf_manager_find_client` 或 `hf_manager_find_manager`+`hf_manager_io_report`）向真实客户端 FIFO 注入测试 DATA 事件；会触发原厂 `hf_manager` 自身的 FIFO 满/时间戳重复 `pr_err_ratelimited`（仅异常/重复时，非 HTFG printk），不新增唤醒源；默认关闭，生产不启用。该路径依赖 vendor 模块符号名（`hfcore`、`hf_manager_find_client`、`hf_manager_find_manager`、`hf_manager_io_report`），换 ROM 需重新核对并 fail-closed（符号缺失时 `no_sym` 并自动停止）。

## 3. 容易误判的点

- **不要用裸 `grep -i ksu`**：`CHECKSUM` 包含子串 `KSU`，会把正常 Image 判红。verify 对原始 Image 只查强标记 `kernelsu|bakasu|ksu_htfg|ksu_susfs|htfg_prctl|config_ksu|config_kpm|config_susfs`；独立的 `ksu`/`kpm` 词边界检查只放在**解压后的** kheaders 内容上——Image 里内嵌的 gzip/xz 压缩字节是随机噪声，2026-11-07 曾因压缩流随机出现 `t,r.KSu` 等片段导致误报。
- `CONFIG_NETFILTER_XT_TARGET_CHECKSUM` 是 fake config 过滤器的“未误删”哨兵：只在 `^CONFIG_HTFG`/`^# CONFIG_HTFG` 前缀上过滤，不能把 `CHECKSUM` 一起删掉。
- kheaders 的 `include/config/HTFG` 可能是**无 `.h` 后缀**的 Kconfig 空文件；补丁同时删除 `HTFG*`/`htfg*`，verify 检查 tar 成员名和内容，而不是只看源码 marker。
- `htfg_kernel_entry` 在 `System.map` 中出现是**预期**的；不能以“存在 htfg 符号”判红。App/shell 读不了 kallsyms 是 ROM 策略，不是本项目引入。
- `CONFIG_KALLSYMS_ALL=y` 是原厂配置，不要为了隐藏 `htfg` 去关闭它——那会造成 config 差异，反而更可疑。

## 4. 不可消除的残余

1. **源码基线**：公开分支（现由 `manifest/pinned-sources.txt` 钉在 `05dd76e8...`）不等于原厂 `38e2c85...`；即使 banner/config 完全一致，代码级差异仍可能存在。vendor 模块 CRC/vermagic 是首要风险。
   - 已实测到 1 个具体 config 差异：公开分支把原厂 vendor 树的 `CONFIG_MTK_REALME_THERMAL=m` 换成了 `CONFIG_MTK_OPLUS_THERMAL=m`；realme 热驱动源码未公开，无法精确还原。**真实 `.config`** 保留 OPLUS，`htfg_verify` 只对这一精确配对放行并打印 warning，其他任何差异仍判红。
   - **报告层已对齐**：fake `/proc/config.gz` 与 kheaders 把该符号报告为 stock 的 `CONFIG_MTK_REALME_THERMAL`，实测替换后 `/proc/config.gz` 与 baseline 逐字节相同（232546 字节、sha256 `7d939635...`）；`htfg_verify` 在 stock 模式下对 `config_data.gz` 和最终 Image 内嵌 IKCONFIG 都做逐字节 `cmp`。
   - **App 可见性（本 ROM 实测 SELinux 策略）**：`untrusted_app` 对 `config_gz` 是 **neverallow**，普通 App 读不到 `/proc/config.gz`；可读的是 `adbd`/`shell`/`dumpstate`/`system_server`/`gmscore_app`。`/proc/version` 也没有 `untrusted_app` 的 allow（App 只能走 uname()/`os.version`，内容与 stock 一致）；`/proc/kallsyms`、`/proc/cmdline`（0440 root:radio）、`dmesg`、`/sys/kernel/kheaders.tar.xz` 对 shell/App 均拒绝。
2. **Image build ID/hash**：任何改动都无法与原厂一致；普通 App 读不到，root/特权可读。
3. **`htfg_*` 符号**：本 ROM App/shell 读不了 `/proc/kallsyms`；root/特权可读。2026-11-15 已消除时间功能新增的 `htfg_time_expired`（门闩并入验签缓存保留末槽）；既有 `htfg_kernel_entry`/`htg_screen_*`/`htfg_charge_*` 仍是功能本身的符号。若威胁模型包含“设备上已有 root 的检测器”，这一项无解（除非整体改符号名/裁 KALLSYMS，但那会破坏 `htfg_verify.sh` 且不隐藏功能，本项目不做）。
4. **bootloader/TEE/AVB/Play Integrity**：不在本项目范围（用户刷完自行上锁）。
5. **fast 模式的 config 偏差**：fast 不应用 OPLUS fragments，`/proc/config.gz` 会与原厂不同；只能作为工程 fallback，不能当 stock 证明。
6. **公开仓库/文档/commit**：GitHub 仓库为跑 CI 保持 public，源码、`docs/`、commit message 与回退补丁都写明时间窗常量与语义；能访问仓库的接收方可直接读到。这是确认的暴露面，代码层无法消除（除非私有化仓库/改写历史）；本次不处理。

## 5. 不做的事

- 不伪造 `/sys/kernel/notes`/build ID/Image 哈希；
- 不关闭 `CONFIG_KALLSYMS_ALL`、不删除 `System.map` 来“隐藏”符号；
- 不保留 uid 0/2000 生产通道；
- 不在 clean boot 上保留 root 去“修” vendor 模块问题；
- 不把 `CHECKSUM` 误删/误报。
