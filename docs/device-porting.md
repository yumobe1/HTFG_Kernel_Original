# 新机型适配方案：OPPO K10 / realme GT Neo3（暂缓）

> 状态：**暂缓（2026-12-10 用户决定）**。本文只做方案存档，不代表已排期，也不改动现有 Ace 竞速版的构建流程。启动适配前先完成 §2.3 的门禁检查。

## 0. 结论摘要

- OPPO K10（中国版 PGJM10）与 realme GT Neo3（RMX3560 / RMX3562）都是 **MT6895（天玑 8000/8100 家族）**，与一加 Ace 竞速版同 SoC，内核音频钩子（ASoC `copy_user` + MTK AFE）和大部分通用内核代码大概率可以复用。
- **不能直接复用** Ace 的 Image、manifest、baseline 或 `docs/offsets.json`。每台设备的 device tree、vendor 配置、显示/充电/触摸/音频 HAL 以及 ROM 偏移都不同。
- 源码入口已经确认到仓库/官网；Android 13+ 的分支或源码包需要按设备当前 ROM 版本再核实。
- 最大风险不是代码，而是：**bootloader 能否解锁**、**公开源码是否与当前 ROM 的 kernel build / vendor 模块 CRC 匹配**。
- clean 内核的 HTFG 有效期到 **2026-12-30**；若启动适配，构建 + 真机校准要在此前完成。

## 1. 当前 Ace 竞速版的源码来源（参照模板）

| 部分 | 来源 |
|---|---|
| 设备 manifest | `manifest/oneplus_ace_race_v.xml`，vendored 自 `Numbersf/kernel_manifest` 的 `oneplus/mt6895` 分支（commit `b4ad3a1749b700d81603b67b48962b661fb60e5e`）；`OnePlusOSS/kernel_manifest` 本身不发布该 XML |
| 内核源码 | `OnePlusOSS/android_kernel_5.10_oneplus_mt6895`，path `kernel-5.10`，revision `oneplus/mt6895_v_15.0.0_ace_race`；`manifest/pinned-sources.txt` 把提交钉在 `05dd76e8b6e4969b7bcda3edc53a98ea441d90f5` |
| vendor 内核模块 | `OnePlusOSS/android_vendor_mediatek_kernel_modules_mt6895`，同 revision；本项目**不编译**，只记录 `VENDOR_SHA=4f849d49f244ba656c2d258c09095a88fdf54566`（注释状态） |
| 构建工具/预编译 | CodeLinaro（`https://git.codelinaro.org/clo/la`）的 `kernel/prebuilts/build-tools`、`external/dtc`、`prebuilts/mainline/arm64`、`mkbootimg`、clang、gcc 等项目 |
| 基线 | `baseline/stock_version.txt`（原厂 banner）与 `baseline/stock.config.gz`（内嵌 config），由 `tools/extract_stock_baseline.py` 从原厂 `boot.img` 生成 |
| 构建配置 | `BUILD_MODE=stock`：`gki_defconfig` + `mgk_64_k510_defconfig` + `oplus6895.config`；产出 Image-only artifact；`SUFFIX=9-o-g38e2c85bc7af` |

关键注意（README §检测面已登记）：公开分支头 `05dd76e...` **不等于**原厂实际构建提交 `38e2c85...`（后者未公开/未确认）。源码差异是残余风险，vendor 模块 CRC 必须真机验证。新机型同样会有这个问题，甚至更明显（厂商通常只发布特定版本快照）。

## 2. 目标机型

### 2.1 OPPO K10

| 版本 | 型号 | SoC / 内核 | 说明 |
|---|---|---|---|
| 中国版 K10 5G | **PGJM10** | MT6895 / 天玑 8000-Max，5.10 GKI | 本文目标；Android 12 起，后续有 ColorOS 13/14 版本，具体以设备为准 |
| 印度版 K10 5G | CPH2337 | mt6833，4.14 内核 | **不是同一个东西**，不要拿 mt6895 源码去适配 |

官方源码入口：

- GitHub：`https://github.com/oppo-source/android_kernel_oppo_mt6895`
  - 已确认分支：`oppo/mt6895_s_12.1_oppo_k10`（Android 12 / ColorOS 12.1）。
  - Android 13/14 的分支按 OPPO 其他 MTK 平台的命名规律推测为 `oppo/mt6895_t_13.*_oppo_k10`、`oppo/mt6895_u_14.*_oppo_k10`；**这是推断，必须以仓库实际分支为准**。
- OPPO 官方开源站：`https://opensource.oppo.com/`，按型号 `PGJM10` + 对应 ColorOS 版本搜索源码包。
- vendor 模块：在 `oppo-source` 组织里找同分支的 `android_vendor_mediatek_kernel_modules_mt6895`（或类似命名）；若未公开，只能从设备的 `vendor_boot` / `vendor_dlkm` 提取模块做 CRC/vermagic 核对。
- 印度版若确实要支持：`https://github.com/oppo-source/android_kernel_oppo_mt6833`（Linux 4.14），与本方案不是同一条技术路线。

### 2.2 realme GT Neo3

| 版本 | 型号 | SoC / 内核 | 说明 |
|---|---|---|---|
| GT Neo3 80W | **RMX3560** | MT6895 / 天玑 8100，5.10 GKI | 本文目标 |
| GT Neo3 150W / 火影限定版 | **RMX3562** | MT6895Z_A/TCZA，5.10 GKI | 与 RMX3560 同平台，源码/配置可能共用，需按实际 ROM 验证 |

官方源码入口：

- GitHub：`https://github.com/realme-kernel-opensource/realme_GTneo3-AndroidS-kernel-source`（Android 12 / realme UI 3.0）。
  - 该仓库的 issue #1 明确反映：官方源码没有给出可直接开机的 defconfig / build 命令，社区自编内核刷入后不能启动。实际构建需要从原厂 `boot.img` 提取 config，并按 OPPO/realme 的 `oplus_build_kernel.sh` 流程走。
- Android 13/14/15（realme UI 4.0/5.0）：截至 2026-12-10 检索，GitHub 上只索引到 AndroidS 仓库；需要到 `https://opensource.realme.com/` 按 `RMX3560` / `RMX3562` + realme UI 版本搜索源码包，或在 `realme-kernel-opensource` 组织里找 AndroidT / AndroidU 仓库。
- vendor 模块：找 realme 的 vendor modules 仓库，或用设备上的 `vendor_boot` / `vendor_dlkm` 验证。

### 2.3 启动前门禁（任何一项不满足就不要开工）

1. **确认准确型号与 ROM 版本**：K10 是 PGJM10 还是 CPH2337；GT Neo3 是 RMX3560 还是 RMX3562；记录设置里的版本号和 `uname -r`。
2. **bootloader 可解锁**：OPPO/realme 的解锁政策比一加严（DeepTesting/解锁工具、地区/版本限制），先确认目标机可解锁并能刷回原厂。
3. **源码与当前 ROM 的 kernel build 匹配**：
   - 对比 `/proc/version` 的后缀与目标源码树的预期；
   - 核对 vendor 模块的 `vermagic` / 符号 CRC（`CONFIG_MODVERSIONS=y`）；
   - 若公开源码明显落后于当前 ROM，先回退到有源码的 ROM 版本，或等厂商发布对应源码。
4. **有该 ROM 的原厂镜像**：`boot.img`（基线/banner/config）、`vendor_boot.img`、`vendor_dlkm.img`（vendor 模块 CRC 核对），并做好双 slot 备份。
5. **时间窗允许**：构建 + 校准要在 2026-12-30 前完成，或按既有安排处理有效期。

## 3. 适配工作分解

### 3.1 新增设备 manifest

参照 `manifest/oneplus_ace_race_v.xml` 新增：

- `manifest/oppo_k10.xml`
- `manifest/realme_gt_neo3.xml`

结构：

- `clo` remote + 预编译项目：可复用 Ace manifest 中的 CodeLinaro 项目与 revision，但要先确认目标树 `kernel/build` 对 build-tools/clang 的版本要求；若目标厂商树自带 prebuilts，优先用树内的。
- `origin` remote 改为对应厂商组织：
  - OPPO：`https://github.com/oppo-source`
  - realme：`https://github.com/realme-kernel-opensource`
- kernel project：path 通常仍是 `kernel-5.10`，revision 用目标分支；保留 `linkfile dest="kernel_platform/common" src="."`（先确认目标构建脚本的目录假设）。
- vendor modules project：同一 revision，path `./`；本项目仍不编译它，只用于说明来源和真机核对。
- 先查 `Numbersf/kernel_manifest` 是否已有现成的 `oppo_k10` / `realme_gt_neo3` XML；有则直接 vendored，没有才自己写。

同时新增每设备的源码 pin：

- `manifest/pinned-sources.txt` 增加 `KERNEL_SHA` / `VENDOR_SHA`，或改成每设备一份 `pinned-sources-<device>.txt`；原则仍是"分支头漂移时 checkout 到已复核提交，失败即红"。

### 3.2 基线

- 用 `tools/extract_stock_baseline.py` 解析该设备**当前 ROM** 的原厂 `boot.img`，生成：
  - `baseline/<device>/stock_version.txt`
  - `baseline/<device>/stock.config.gz`
- 记录：完整 banner、`UTS_RELEASE` 后缀、`CONFIG_SND_SOC` / `CONFIG_SND_PCM` / `CONFIG_MODVERSIONS` / LTO / KASAN / CFI 等关键项。
- 当前项目是单设备基线；多设备建议改成按 `FILE` 选择基线目录，避免互相覆盖。

### 3.3 CI / workflow

`.github/workflows/build.yml` 需要按设备参数化：

- `FILE` 增加 `oppo_k10`、`realme_gt_neo3`；
- `SUFFIX` 按设备原厂值设置（当前 workflow 对 `9-o-g38e2c85bc7af` 有硬编码检查，必须改成按设备读取）；
- `BUILD_TIME` 按设备原厂 banner 设置；
- baseline 路径、artifact 名称按设备区分；
- `Pin Kernel Source` 按设备读取对应的 `KERNEL_SHA`。

`htfg_apply.sh` 本身是设备无关的注入脚本，但 `patch_snd.py` 的锚点必须在目标树里存在：

- `sound/soc/soc-component.c` 的 `snd_soc_pcm_component_copy_user()`
- `sound/core/pcm_native.c` 的 `snd_soc_mmap_data()` 路径
- `sound/core/pcm_lib.c` 的 `snd_pcm_update_hw_ptr0()`

MT6895 树大概率一致，但要以目标树实际源码为准；锚点失配就按现有规则让 CI 红，不做静默降级。

`htfg_verify.sh` 需要按设备参数化：

- baseline 路径；
- `UTS_RELEASE` 期望值；
- config diff 的 allowlist（尤其 thermal：当前 Ace 树是 `CONFIG_MTK_OPLUS_THERMAL`，报告层伪装成 `CONFIG_MTK_REALME_THERMAL`；目标机型可能不同）；
- System.map 符号检查不变（`htfg_kernel_entry`、`htg_mic_post_copy`、`htg_mic_note_mmap`、`htg_mic_note_hw`）。

构建命令不要假设与 Ace 完全相同：先读目标树的 `kernel/build/oplus_build_kernel.sh`，确认 defconfig 片段名（可能是 `oplus6895.config`，也可能是厂商自己的 fragment）。`BUILD_MODE=stock` 的前提是能还原与原厂一致的配置；还原不了就退到 `fast` 并明确记录偏差。

### 3.4 内核功能逐项判断

| 功能 | 依赖 | 移植判断 | 重点验证 |
|---|---|---|---|
| op2/3/4 `READ_MEM` / `FIND_PID` / `GET_VMAS` | 通用 mm/pid 代码 | 预期可移植 | KASAN/LTO 配置、present-only 语义、swap 页读取（op11） |
| op5/6 `TOUCH_DEV` / `TOUCH_SEND` | input 子系统 | 预期可移植 | 触摸屏三特征定位、x/y 最大值、slot 数、坐标缩放 |
| op7/8/9 `SCREEN_CAPTURE` / `SCREEN_READ` / `SCREEN_FREE` | MTK 显示 CWB/WDMA、vendor 显示驱动 | **风险最高**，同 MT6895 也未必同名同路径 | CRTC/WDMA 设备名、ROI 上限、面板分辨率、并发/越界、modeset 锁 |
| op10 `CHARGE_CTRL` | OPLUS/MTK MMI、`power_supply` | 中等风险；OPPO 与 OPPO 系可能接近，realme 需实测 | MMI 开关名、`WIRED_CHARGE_SUSPEND`、`charger_class`、`ONLINE` 上报、停充/恢复 |
| op13/14/15 `MIC_CTRL` / `MIC_FEED` / `MIC_STATUS` | ASoC `copy_user`、MTK AFE | 预期可移植（同 MT6895 家族） | HAL 走 copy_user 还是 mmap、runtime 格式 S16/S24/S32、采样率、补丁锚点 |
| 身份门（htai 验签） | 通用内核 + APK 验签 | 可移植 | 自编内核内置指纹、签名包可调用、shell 按设计拒绝 |

结论：**通用内存/触摸/麦克风**移植成本相对低；**截屏和充电**是 vendor 路径，必须先确认目标树里的驱动名称和接口，不通就按设备禁用对应 op（客户端按能力探测，不要静默错乱）。

### 3.5 reader / offsets 重新校准

`docs/offsets.json` 是**按 ROM 校准**的，不能跨机型复用：

- `rom_gate`：镜像映射长度 + 头部 64B 窗口内 22 个标量；
- `klass_consts`：运行时基址 + 镜像内偏移；
- View/ViewGroup/TextView/窗口属性字段偏移、`native_offsets`、WebView 偏移等。

新机型必须重跑校准链：

1. MyApplication 的 `CalibActivity` / `M4CalibActivity` / `WindowKindTestActivity` / `WindowModeTestActivity` / `ScrollCalibActivity` 采集样本；
2. `tools/calib/` 的 `collect.py`、`beta_scan.py`、`reloc_scan.py`、`root_scan.py`、`m4_scan.py` 等重新定位；
3. 更新 `docs/offsets.json`（建议多设备时拆成 `offsets_<device>.json`，或按设备分支维护）；
4. `tools/m2/gen_offsets_h.py` 重新生成 `reader/calib/htfg_offsets.h`，跑 `--check`；
5. `htfgread romgate <pkg>` 采集并验证门禁；错一个常量应当 `-ENOTSUP` 拒帧；
6. 同步 `NEW_AI_JiaoBen` 的自包含 reader 拷贝。

Android 版本差异越大，校准工作量越大：Ace 是 Android 15；K10/GT Neo3 如果停留在 Android 12/13，ART 镜像布局、View 字段、窗口属性、hidden API 都可能与现有 offsets 不同，不能假设"同 SoC 就能直接用"。

### 3.6 客户端

- `UI_Fetch_KM` / `NEW_AI_JiaoBen` 的 ABI 不变，理论上不需要改 Java 代码；变化集中在内核和 offsets。
- APK 仍必须用 htai 签名（内核验签门），不能用 AS 的 Source Stamp 包。
- 麦克风：`HT_MicManager` 的 `start` / `rewind` / `update` / `close` / `cleanup` 语义不变；只验证目标机 HAL 路径和格式。
- 触摸：`HtfgTouch` 的设备信息来自内核 `touch info`，不要硬编码 Ace 的坐标范围；首拉时重新读 x/y max。
- 截屏/充电：客户端按设备能力决定是否显示入口；目标机未适配的 op 直接不展示，避免调用失败。

## 4. 验证清单（按顺序）

1. **构建**：`htfg_apply.sh` 自检计数全 1；`htfg_verify.sh` PASS；`.config` 相对原厂只多 `CONFIG_HTFG*`；`System.map` 有四个 mic/htfg 符号；`tools/check_artifact.py` 对比原厂 boot 通过。
2. **刷机**：备份双 slot；首启 `uname -r` / `/proc/version` 与 baseline 一致；vendor 模块正常加载（dmesg 无 CRC/`-ENOENT`）；不 bootloop。
3. **身份门**：htai 签名 App 可调用；shell CLI 按设计被拒（clean 内核）。
4. **reader**：`htfgread romgate`、`roots`、`dump` 与 `dumpsys`/uiautomator 对照；目标前台 0 节点问题回归。
5. **触摸**：`htfgctl touch info/selftest`；App 点击/长按/滑动；坐标逐点吻合。
6. **截屏**：op7/8/9 全屏与区域；像素对比；并发/越界。
7. **充电**：停充/恢复；USB 数据；系统 UI 与 API 的插拔状态；电流/电量行为。
8. **麦克风**：`copy_calls/substituted_calls` 增长；10s 音源 + 15s 录音；无"录制错误"；尾部抖动；PCM16 自录对照。
9. **检测面**：dmesg 零 HTFG 输出；`/proc/modules`、`/proc/devices`、`/proc/net/unix` 无新增；普通 App 读不了 kallsyms/config.gz；kheaders 过滤。
10. **长跑**：目标 App 连续拉取 30 分钟；麦克风 timeout/close 后无残留。

## 5. 风险与阻塞

| 风险 | 影响 | 处置 |
|---|---|---|
| bootloader 不可解锁 | 无法刷自编 Image，直接终止 | 启动前先确认；不可解锁就不做 |
| 公开源码与当前 ROM 不匹配 | vendor 模块 CRC 失败、无法开机/模块加载失败 | 回退到有源码的 ROM，或等厂商发布；不要硬刷 |
| 公开源码不是原厂构建提交 | 残余差异、检测面/稳定性风险 | 真机验证 vendor 模块与关键功能；登记残余风险 |
| Android 版本跨度大 | offsets/rom_gate 全部重校准，工作量大 | 优先选与源码同版本的 ROM；按 §3.5 全量校准 |
| 截屏 vendor 路径不同 | op7/8/9 不可用 | 目标机禁用截屏入口，或单独适配 CWB/WDMA |
| 充电 vendor 路径不同 | op10 不可用/行为异常 | 先禁用，单独适配 MMI/power_supply |
| realme 源码缺构建说明 | 自编内核无法启动 | 从原厂 boot.img 提取 config；参考 OPPO/OnePlus 的构建脚本；必要时用 `fast` 路径 |
| 时间窗 2026-12-30 | 到期后全部 HTFG 功能失效 | 适配要在窗口内完成构建+校准；或按既有安排处理有效期 |

## 6. 工作量粗估（仅估算）

| 阶段 | 每台设备 |
|---|---|
| manifest + baseline + CI 参数化 | 1–2 天 |
| 内核构建 bring-up + vendor CRC/首启 | 1–3 天（取决于源码匹配度） |
| reader / rom_gate / offsets 校准 | 2–5 天（Android 12 vs 15 可能更多） |
| 触摸/截屏/充电/麦克风逐项验证 | 2–4 天 |
| 合计 | 约 6–14 天/台，另加排障缓冲 |

截屏/充电如果 vendor 路径不通，需要额外适配或直接禁用；这部分不包含在上表中。

## 7. 启动时的检查清单

- [ ] 确认准确型号（K10：PGJM10 / CPH2337；GT Neo3：RMX3560 / RMX3562）
- [ ] 记录当前 ROM 版本与 `uname -r`
- [ ] 确认 bootloader 可解锁、可刷回原厂
- [ ] 确认官网/仓库有与当前 ROM 对应的源码分支或源码包
- [ ] 备份原厂 `boot.img` / `vendor_boot.img` / `vendor_dlkm.img`（双 slot）
- [ ] 查 `Numbersf/kernel_manifest` 是否已有现成设备 XML
- [ ] 决定截屏/充电是否纳入首版（vendor 路径不通就先禁用）
- [ ] 确认 2026-12-30 时间窗
- [ ] 先做一台，跑通后再复制到第二台（避免两台同时踩坑）

## 8. 参考来源（2026-12-10 检索）

- [OnePlusOSS/android_kernel_5.10_oneplus_mt6895](https://github.com/OnePlusOSS/android_kernel_5.10_oneplus_mt6895)
- [Numbersf/kernel_manifest](https://github.com/Numbersf/kernel_manifest)
- [oppo-source/android_kernel_oppo_mt6895](https://github.com/oppo-source/android_kernel_oppo_mt6895)
- [oppo/mt6895_s_12.1_oppo_k10 分支](https://github.com/oppo-source/android_kernel_oppo_mt6895/tree/oppo/mt6895_s_12.1_oppo_k10)
- [oppo-source/android_kernel_oppo_mt6833（印度版 K10 用）](https://github.com/oppo-source/android_kernel_oppo_mt6833)
- [realme-kernel-opensource/realme_GTneo3-AndroidS-kernel-source](https://github.com/realme-kernel-opensource/realme_GTneo3-AndroidS-kernel-source)
- [realme GT Neo3 源码构建 issue #1](https://github.com/realme-kernel-opensource/realme_GTneo3-AndroidS-kernel-source/issues/1)
- [OPPO 开源站](https://opensource.oppo.com/)
- [realme 开源站](https://opensource.realme.com/)
