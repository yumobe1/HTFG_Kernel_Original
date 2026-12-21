# HTFG_Kernel_Original

只带 HTFG 的**无 root** 内核独立构建项目。目标设备：一加 Ace 竞速版（Android 15，GKI 5.10.236，原厂内核 `5.10.236-android12-9-o-g38e2c85bc7af`）。

本项目与旧 `HT_Frame_Grab_Kernel_CC` 的 App/reader/协议 **ABI 完全一致**：`UI_Fetch_KM` / `NEW_AI_JiaoBen` 不需要改代码；变化只在内核侧——去掉 KSU / SUSFS / KPM / BakaSU 管理器 / SUSFS 模块 / root 用户态，只保留 HTFG 的 `READ_MEM` / `FIND_PID` / `GET_VMAS` / `TOUCH_DEV` / `TOUCH_SEND` / `SCREEN_CAPTURE` / `SCREEN_READ` / `SCREEN_FREE` / `CHARGE_CTRL`、2026-12-07 新增的 `MIC_CTRL` / `MIC_FEED` / `MIC_STATUS`（op 13/14/15），以及 2026-12-13 新增的摄像头诊断 `CAM_CTRL` / `CAM_STATUS`（op 16/18；`CAM_FEED` op 17 预留给阶段 1）。

区域截屏（op 7/8/9）见上级项目的 `docs/第6步_区域截屏.md`；充电控制（op 10）见本仓库 `docs/charge-control.md`（无状态执行器：App 决定策略，内核查询/停止/恢复 MMI 用户开关；停止为“彻底停充”——再切断充电器输入，手机改用电池供电、电量下降；停充期间把充电器类 `power_supply` 的 `ONLINE` 对用户态上报为 0，让系统 UI 与 API 同真正拔线一致）。

麦克风替换（op 13/14/15）见本仓库 `docs/mic-substitute.md`：App 把预录音频解码为单声道 S16 后上传，内核在 ASoC `snd_soc_pcm_component_copy_user()` 返回后按 runtime 样本格式（S16/S24/S32_LE）覆盖 capture 数据；启用期间全局生效，默认纯替换，环境声混音为可选开关（内核默认关闭；UI_Fetch_KM 页面默认开启，增益 200）。源默认不循环，`AMBIENT` 关闭时尾部叠加“每帧共享符号 + 每声道独立幅度”的随机抖动（S16 1..4、S24 256..511、S32 65536..131071）避免全 0 被误判为麦克风无数据，同时避免 mono 下混抵消；纯替换的文件段也叠加每声道独立的 runtime 域 LSB 抖动以消除低位/声道指纹；`AMBIENT` 开启时尾部保持环境声混音（不叠加抖动）；调用方每次新录音前用 `REWIND` 把位置归零（内核不自动判断录音边界）。

摄像头数据替换（op 16/17/18）见本仓库 `docs/camera-substitute.md`：阶段 0 是只读诊断——在 Image 的 `vb2_core_dqbuf()` 中挂钩，识别 mtk-cam（P1）与 imgsys（P2）的 videobuf2 队列，并记录所有 vb2 队列（未识别队列写 `q->ops` 符号名，最多 32 个），记录 dqbuf 次数、节点 active_fmt、buffer 类型/vaddr 可用性；`CAM_FEED`（op 17）提供写探针（ARM，填充固定值）与帧替换布防（LIVE）；`CAM_FRAME`（op 19）上传原始 plane0 帧，`CAM_TARGET`（op 20）返回目标队列的 `active_fmt`/`plane0_len` 供客户端缩放与打包。真机 A/B 已证实 App 预览的像素来源是 **yuvo-2（node 10，960×720/960×722 `12CP`）**，不是 yuvo-1；阶段 1 按该队列做帧替换（写后 `DMA_TO_DEVICE` clean），尺寸/格式以运行时 `active_fmt` 为准。

> 状态：**仓库保持 public 进行云构建**。公开 runner 为 4 vCPU / 16 GiB；full LTO + KASAN 需要这个配置（私有 Free 计划只有 2 vCPU / 7.7 GiB，链接会被打挂，实测 63 分钟后在 `Build Kernel Stock` 被杀）。原厂 `boot.img` 被 `.gitignore` 排除，不随仓库上传。由用户自行构建、刷机、真机验证。

## 目标

1. 内核 Image 中不再有 KSU/SUSFS/KPM/BakaSU；`/proc/version`、`/proc/config.gz`、`/sys/kernel/kheaders.tar.xz` 等公开面与原厂一致（`CONFIG_HTFG` 本身被 fake config/kheaders 过滤）。
2. 生产身份门只保留 **htai APK 签名证书** 路径；uid 0/2000 只在显式 `DEBUG_TOOL_UID=true` 的调试构建中存在，默认不编译。
3. 保留“自定义后缀 + 自定义构建时间”能力，但默认值就是原厂值；`KBUILD_BUILD_USER/HOST` 也固定为原厂的 `build-user@build-host`，不再出现 `runner@...`。
4. 构建过程不 clone `Numbersf/Action-Build`，不依赖作者仓库；设备 manifest 已作为小 XML 放在 `manifest/` 中（原因见 `manifest/SOURCE.md`）。

## 原厂基线

完整 banner 见 `baseline/stock_version.txt`（从 `原厂镜像/boot.img` 的内核中逐字提取）：

```
Linux version 5.10.236-android12-9-o-g38e2c85bc7af (build-user@build-host) (... clang version 12.0.5 ...) #1 SMP PREEMPT Mon Jan 12 09:35:58 UTC 2026
```

关键 config（完整内嵌 config 见 `baseline/stock.config.gz`）：

| 项 | 原厂值 | 本项目处理 |
|---|---|---|
| `CONFIG_LTO_CLANG_FULL` | `y` | stock 路径保持 full LTO；fast 路径也保持 full，不再强制 thin |
| `CONFIG_LTO_CLANG_THIN` | `n` | 不设置 |
| `CONFIG_TMPFS_XATTR` / `_POSIX_ACL` | `n` / `n` | 不设置（旧 Action-Build 无条件设 `y`，已去掉） |
| `CONFIG_STACKPROTECTOR_STRONG` | `y` | 保留；去掉旧 FAST 路径的 `-fno-stack-protector` |
| `CONFIG_DEBUG_INFO_BTF` | `n` | 保持关闭 |
| `CONFIG_IKHEADERS` | `y` | 保留；在 `gen_kheaders.sh` 中剔除 HTFG 头/配置 |
| `CONFIG_KALLSYMS_ALL` | `y` | 保留（本 ROM 普通 App/shell 读不了） |
| `CONFIG_CRYPTO_SHA256` | `y` | 依赖 `y`；不能是 `m`（避免首次验签触发模块加载） |
| `CONFIG_MODVERSIONS` | `y` | 保留；vendor 模块 CRC 依赖 |
| `CONFIG_KSU/SUSFS/KPM/BBG` | 不存在 | 全部移除；`CONFIG_HTFG` 是唯一新增项 |

## 目录

```
htfg/                     HTFG 内核源码（htfg.c/h、htg_screen.c/h、htg_mic.c/h、htg_cam.c/h、Kconfig、Makefile、patch_sysc.py、patch_snd.py、patch_vb2.py）
htfg/htfg_apply.sh        注入脚本（复制内核文件、挂 Kconfig/Makefile、patch sys.c/ALSA、fake config、kheaders）
htfg/htfg_verify.sh       构建后校验（config、banner、符号、kheaders、BTF、Image 字符串）
.github/workflows/build.yml  独立 clean workflow（OnePlusOSS + HTFG，无 Action-Build）
manifest/                 本设备 manifest 小 XML + 构建命令（vendored，见 SOURCE.md）
baseline/                 原厂 banner 与内嵌 config（构建后 diff 用）
scripts/                  maximize-build-space.sh（独立实现的 runner 空间扩展）
tools/extract_stock_baseline.py  只读解析 boot.img，重新生成 baseline
docs/                     设计、构建、验证、检测面说明
原厂镜像/boot.img         本地原厂 boot（.gitignore 排除，不随项目上传）
```

## 构建

由用户在 GitHub Actions 手动运行 `.github/workflows/build.yml`：

- `FILE=oneplus_ace_race_v`
- `SUFFIX=9-o-g38e2c85bc7af`
- `BUILD_TIME=Mon Jan 12 09:35:58 UTC 2026`
- `BUILD_MODE=stock`（默认；直接 `make`，配置片段与原厂 `kernel/build/oplus_build_kernel.sh unknown gki` 相同：`gki_defconfig` + `mgk_64_k510_defconfig` + `oplus6895.config`）
- `DEBUG_TOOL_UID=false`（生产必须 false）
- `BUILD_NOCACHE=false`

源码 pin：`manifest/pinned-sources.txt` 的 `KERNEL_SHA`。`Pin Kernel Source` 在 `repo sync` 后校验内核树，漂移时尝试 fetch/checkout 该提交，失败即红并提示更新 pin。报告层对齐：fake `/proc/config.gz` 与 kheaders 里的 thermal 符号报告为 stock 的 `CONFIG_MTK_REALME_THERMAL`；真实 `.config` 仍是 `CONFIG_MTK_OPLUS_THERMAL`（公开分支无 realme 驱动），verify 的 allowlist 保留。

stock 路径的 full LTO + KASAN/CFI 对 runner 内存/时间要求高；失败时可显式改用 `BUILD_MODE=fast`（直接 `make gki_defconfig`），但 fast 不应用 OPLUS fragments，`htfg_verify` 会跳过全量 config diff 并给出偏差提示。详见 `docs/build.md`。

## 验证

构建后先看 `HTFG Verify` 是否 PASS。它检查：

- `.config` 只有 `CONFIG_HTFG*` 相对原厂有差异（stock 模式；fast 模式跳过全量 diff）；
- fake `/proc/config.gz`（`config_data.gz`）与最终 Image 内嵌 IKCONFIG 都与 `baseline/stock.config.gz` 逐字节相同（stock 模式）；
- kheaders 报告 stock 的 thermal 符号集（无 `CONFIG_MTK_OPLUS_THERMAL`）；
- `UTS_RELEASE` 精确等于 `5.10.236-android12-9-o-g38e2c85bc7af`；
- `System.map` 有 `htfg_kernel_entry`、`htg_mic_post_copy`、`htg_mic_note_mmap`、`htg_mic_note_hw`、`htg_cam_on_dqbuf`，无 `ksu_`；
- `Image` 中有完整原厂 banner/编译器串/构建时间，且无 `runner@`、无 KSU/SUSFS/KPM/BakaSU；
- `/sys/kernel/kheaders.tar.xz` 的成员名/内容不含 HTFG；
- BTF 关闭。

产物是 **Image-only** artifact：artifact 名为 `HTFG_Image_oneplus_ace_race_v_<stock|fast>_9-o-g38e2c85bc7af`，zip 根目录只有 `Image`、`htfg-build-info.txt`、`SHA256SUMS`。紫罗兰“制作 GKI 镜像”直接选 `Image` + 原厂 `boot.img`；不再包含 AnyKernel3 的 `tools/`、`META-INF`、`anykernel.sh`，也不能直接当 AK3 刷机包刷。刷机、真机 vendor 模块/App 回归和检测面记录见 `docs/verify.md`。

下载产物后先跑 `python tools/check_artifact.py <zip> --boot <boot-new.img> --stock-boot 原厂镜像/boot.img`；刷机前/后的完整检查清单见 `docs/构建后验证清单.md`。

## 刷机顺序（重要）

**先清 root，再刷 clean boot。** 刷入后设备没有 root，`/data/adb` 就再也清不掉了。建议：

1. 备份原厂 `boot.img` 和当前 root `boot.img`；
2. 在旧内核上停用/卸载 KSU 管理器、SUSFS 模块，清理 `/data/adb/ksu`、`/data/adb/modules`、`ksud`、`su` 包装、Magisk 残留；
3. 用紫罗兰“制作 GKI 镜像”把 clean artifact 的 `Image` 打进原厂 `boot.img`，解包核对 `sha256sum`；
4. 刷入 boot（A/B 两个 slot 都备份）；
5. 首启验证 `uname -r` / `/proc/version`、vendor 模块、App 拉取、触摸注入、Native Detector 基线。

## 检测面与边界

本项目解决的是“自编内核的明显 root 痕迹”：`runner@`、KSU/SUSFS/KPM 符号与 config、kheaders 泄漏、BTF、uid 0/2000 通道。它**不承诺整机不可检测**：

- `htfg_kernel_entry` / `htfg_*` 仍会出现在 `/proc/kallsyms`（本 ROM 普通 App/shell 读不了；root/特权可读）；
- Image 的 build ID / 哈希不可能与原厂一致；
- 公开 manifest 分支头（`05dd76e...`）不等于原厂内核提交 `38e2c85...`（后者未公开/未确认）；源码差异是残余风险，vendor 模块 CRC 必须在真机验证；
- bootloader / TEE / AVB / Play Integrity 由用户自有方案处理。

**开发红线**：所有功能开发和修改都必须先评估被各类 App 风控检测的风险与暴露风险——不新增可观测面（`/proc`/`/sys`/设备节点/文件等）、不新增日志、不新增可归因符号/字符串、不改变调用者与目标进程状态、未授权统一 `-EINVAL`、生产不保留调试通道；新增暴露面必须要么消除、要么在检测面文档中明确登记为残余。详见 `docs/detection-surface.md` §0。
