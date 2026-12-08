# 麦克风采集替换（op 13/14/15）

> 2026-12-07 新增。目标：指定一个预录音频文件，当目标 App 启用麦克风时，用该音频作为音源代替真实麦克风输入。当前只覆盖 **App 内录音**（语音消息、录音机、App 内 VoIP）；系统电话通话上行不保证。

## 1. 数据路径与补丁点

```
App(AudioRecord/MediaRecorder)
  → AudioFlinger RecordThread
  → MTK audio HAL → tinyalsa pcm_read
  → sound/core/pcm_lib.c: __snd_pcm_lib_xfer（释放 stream lock 后调用 transfer）
  → substream->ops->copy_user
  → sound/soc/soc-component.c: snd_soc_pcm_component_copy_user()
  → MTK AFE vendor .ko 的 mtk_afe_pcm_copy_user()
  ← 返回后，Bridge 末尾调用 htg_mic_post_copy() 覆盖用户缓冲
```

本 pinned 内核的桥函数**直接在 `for_each_rtd_components()` 循环内返回** vendor copy 的结果（不是先落到 `ret` 再到函数末尾 `return 0`）：

```c
for_each_rtd_components(rtd, i, component)
	if (component->driver->copy_user)
		return soc_component_ret(
			component,
			component->driver->copy_user(
				component, substream, channel,
				pos, buf, bytes));
return -EINVAL;
```

因此 `patch_snd.py` 把这条 `return` 改写为「先保存结果 → 成功且 capture 时后处理 → 返回原结果」：

```c
if (component->driver->copy_user)
	{
	int __htg_ret = soc_component_ret(
		component,
		component->driver->copy_user(
			component, substream, channel,
			pos, buf, bytes));
#if IS_ENABLED(CONFIG_HTFG) && IS_BUILTIN(CONFIG_SND_SOC)
	if (__htg_ret == 0 &&
	    substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		htg_mic_post_copy(substream, buf, bytes);
#endif
	return __htg_ret;
}
```

这样 vendor copy 的错误语义原样保留；只有 vendor 返回 0（已把真实帧写入 `buf`）且 stream 为 capture 时才覆盖。

另外两处只做诊断计数：

- `sound/core/pcm_native.c` 的 `snd_pcm_mmap_data()`：capture 数据区 mmap 次数；
- `sound/core/pcm_lib.c` 的 `snd_pcm_update_hw_ptr0()`：capture hw_ptr 更新次数。

这三处由 `htfg/patch_snd.py` 注入。脚本 all-or-nothing、幂等；锚点失配直接让 CI 红，不产出未打补丁的内核。

## 2. ABI

### op 13 `HTFG_OP_MIC_CTRL`

```c
#define HTFG_MIC_F_ENABLE  (1u << 0)
#define HTFG_MIC_F_LOOP    (1u << 1)
#define HTFG_MIC_F_FLUSH   (1u << 2)
#define HTFG_MIC_F_AMBIENT (1u << 3)
#define HTFG_MIC_F_UPDATE  (1u << 4)
#define HTFG_MIC_F_REWIND  (1u << 5)

struct htfg_mic_cfg {   /* 32 字节 */
	uint32_t size;         /* 32 */
	uint32_t flags;
	uint32_t rate;         /* 源采样率 4000..192000 */
	uint32_t channels;     /* v1 必须 1 */
	uint32_t format;       /* v1 必须 2 = S16_LE */
	uint32_t timeout_ms;   /* 0=不自动关闭；上限 24h */
	uint32_t ambient_gain; /* 0..1000，默认 0 */
	uint32_t file_gain;    /* 0..1000，默认 1000 */
};
```

- `ENABLE`：启用，位置归零；`AMBIENT=0` 或 `ambient_gain=0` 为纯替换。
- `UPDATE`：只热更新 `LOOP`/`AMBIENT`/两个 gain，不改启用状态、不重置位置；不需要重传 PCM。
- `FLUSH`：清空已上传 PCM/位置/替换计数；启用中返回 `-EBUSY`；不能与 `ENABLE`/`UPDATE` 组合。
- `REWIND`：只把源位置归零，不改启用状态/`LOOP`/`AMBIENT`/gain/timeout；启用中调用从下一次采集开始从头播放；不能与 `ENABLE`/`UPDATE`/`FLUSH` 组合。**每次新录音前由调用方显式调用**；内核不自动判断录音边界。
- 不带 `ENABLE`/`UPDATE`/`REWIND`：关闭（保留已上传 PCM，下次 ENABLE 从 0 开始）。

### op 14 `HTFG_OP_MIC_FEED`

- `addr` = 写入偏移，必须等于当前已上传字节数；
- `buf` = 用户 PCM 块；`len` = 2 的倍数，1..1 MiB；
- 出 `count` = 追加后的总字节数；容量 16 MiB。

### op 15 `HTFG_OP_MIC_STATUS`

160 字节状态，关键字段：

| 字段 | 含义 |
|---|---|
| `src_pos_frames` | 源已消费帧；`REWIND` 后为 0 |
| `copy_calls` | 桥后处理被调用的次数（无论是否启用） |
| `substituted_calls/bytes` | 实际替换次数/字节数 |
| `mismatch_calls` | 格式不支持（strict 静音） |
| `fault_calls` | `copy_to/from_user` 失败 |
| `silence_frames` | 源耗尽帧数（`AMBIENT` 关闭时为 ±1 LSB 抖动；开启时为环境声混音） |
| `mmap_seen` / `hw_calls` | 诊断 HAL 走 mmap / hw_ptr 的次数 |
| `last_rate/channels/format/access/bytes` | 最近一次 capture 参数 |
| `state/flags/staged_bytes/capacity/timeout_left_ms/gen` | 配置状态 |

**路径判读**：

- `copy_calls > 0`：read 路径，主方案生效；
- `copy_calls == 0 && mmap_seen > 0`：HAL 走 mmap，需要 `snd_pcm_update_hw_ptr0`/dma_area 兜底（本轮未实现）；
- `copy_calls == 0 && mmap_seen == 0 && hw_calls > 0`：桥未被使用但 capture 在跑，检查 `soc_new_pcm` 的 `copy_user` 条件；
- 三者全 0：测试没有真正录音。

## 3. 内核实现要点

- `drivers/htfg/htg_mic.c`：16 MiB vmalloc 源 PCM（懒分配）+ 1 MiB 输出缓冲；mutex 保护配置/源/位置；计数器 atomic64。
- 源固定单声道 S16；按 runtime 声道复制，Q32.32 线性插值重采样到 runtime 采样率；`LOOP` 源尾回绕；不循环且 `AMBIENT` 关闭时，文件声部为静音，尾部输出 ±1 LSB 源域（S16）抖动（S24/S32 等比缩放），避免全 0 被目标 App 当成麦克风无数据；`AMBIENT` 开启时尾部继续按 `ambient_gain` 混入真实环境声，不再叠加抖动。
- 支持 runtime `S16_LE` / `S24_LE` / `S32_LE` + `RW_INTERLEAVED`；其他格式或非 interleaved 走 strict 模式 `clear_user` 静音并计 mismatch，不回退真实麦克风。
- 环境声（可选）：先 `copy_from_user` 读回 vendor 刚写入的真实帧，按 `file_gain`/`ambient_gain` 相加、饱和限幅；`AMBIENT=0` 时零额外读回。
- 防御：`in_interrupt()` / `in_atomic()` 直接返回；`htg_mic_note_mmap/hw` 只做 atomic64_inc，可在 irq disabled 下调用。
- 超时：`timeout_ms` 到点后下一次 copy/status 自动关闭，返回真实数据。
- 零 printk、零新设备/文件/proc/sysfs/线程；vmalloc 仅 root 可见。

## 4. 构建与注入

1. `htfg/htfg_apply.sh` 会把 `htg_mic.c/h` 复制到 `drivers/htfg/`，并在 `patch_sysc.py` 之后执行 `patch_snd.py`；
2. 自检要求：`htg_mic.c/h` 存在；三个 patch 点各恰好 1 次；三个 `#include <linux/htfg.h>` 各 1 次；
3. `htfg_verify.sh` 额外要求 `CONFIG_SND_PCM=y`、`CONFIG_SND_SOC=y`，System.map 有 `htg_mic_post_copy`、`htg_mic_note_mmap`、`htg_mic_note_hw`，且 `drivers/htfg/htg_mic.o` 存在。

## 5. Android 客户端

- 主实现：`UI_Fetch_KM`
  - `com.huantian.kernelcontrol.mic.HT_MicSubstitute`：纯 Java `Os.mmap` + `Os.prctl`，三个内部映射文件（op/cfg+status/1 MiB PCM）；`enable()` 不循环，`rewind()` 只把源位置归零。
  - `com.huantian.kernelcontrol.mic.AudioFileDecoder`：`MediaExtractor` + `MediaCodec` 解码为单声道 S16 PCM；保留源采样率；上限 16 MiB。
  - `com.huantian.activity.MicSubstituteActivity`：页面打开自动加载 `assets/音源文件.m4a`（或 `SOURCE_FILE_OVERRIDE`）、解码、上传、启用、环境声开关/增益、`回到开头`、状态、15 秒自录验证（自录前自动 rewind，用于覆盖音源结束后的尾部）。
- **每次新录音从开头**由调用方显式保证：脚本在触发目标录音手势前调用 `rewind()`；测试页在每次微信长按前点「回到开头」。内核不做 START 自动归零，避免超长录音中途重启输入流时重播音源。
- 测试页：`MyApplication` 的 `MicSubstituteTestActivity`（`--ez auto true --ei ambient 0|1`）自动跑 diag/substitute/control，写 `mic_truth.json` 与 WAV。
- 分析：`tools/calib/mic_check.py <calib_dir>`，纯 stdlib，检查路径计数、440Hz 能量占比、control 负样本。

## 6. 验证矩阵

| 项 | 操作 | 判据 |
|---|---|---|
| 构建 | clean stock CI | apply 自检全 1；System.map 有 3 个符号；config 仅差 CONFIG_HTFG |
| 路径诊断 | diag 录 2s | `copy_calls>0`（read）或 `mmap_seen>0`（转兜底） |
| 替换 | substitute 5s | `substituted_calls>0`；440Hz 能量占优 |
| 环境声（可选） | `AMBIENT=1/ambient_gain=200` 与 0 对比 | 开启后背景 RMS 变大；`UPDATE` 热切换不重置位置 |
| 负样本 | control 3s | 440Hz 不占优 |
| 循环（可选 LOOP） | 2s 源 + 5s 录音，带 LOOP | 440Hz 持续、接缝可接受 |
| 不循环尾段 | 2s 源 + 5s 录音，不带 LOOP | 前 2s 有音源，后 3s 接近静音但不是全 0（±1 LSB 抖动）；`silence_frames>0` |
| 尾段环境声 | 同上 + `AMBIENT=1/ambient_gain=200` | 后 3s 为环境声混音，不叠加抖动 |
| 微信超长不报错 | 10s 源 + 15s 微信语音，AMBIENT=0 | 第 10 秒后不出现“录制错误”；尾部听感静音 |
| 每次回到开头 | 录 5s → `REWIND` → 再录 5s | 第二段开头与源 0 相关；REWIND 后 `srcPosFrames=0` |
| 无自动归零 | 不调用 REWIND，连续两段 | 第二段接着上一段位置（确认内核没有按 START 自动归零） |
| 关闭恢复 | disable 后 3s | 回到真实环境声 |
| Android 集成 | UI_Fetch_KM 真实文件 | 页面 `substituted_calls>0`；开关/增益立即生效；禁用恢复 |
| 回归 | 拉帧/播放音乐/其他 op | 未启用时音频完全不受影响 |
| 痕迹 | dmesg / /proc | 无新增 htg 输出、无新 proc/sysfs 条目 |

## 7. 边界与风险

- **全局生效**：启用期间所有走该 ASoC PCM 的 capture 都替换；无法按目标 App 区分。自动化应在目标录音前后 enable/disable，并设置 `timeout_ms`。
- **系统电话上行**不保证；只覆盖 App 内录音。
- **格式**：runtime 支持 S16_LE/S24_LE/S32_LE interleaved；其他格式/非 interleaved strict 静音。真机 MTK HAL 实测为 S24_LE（48k stereo），因此必须支持 24-bit 容器。
- **mmap**：若诊断 `copy_calls==0 && mmap_seen>0`，再实现 hw_ptr/dma_area 兜底（irq 上下文、spinlock/原地转换，复杂度和风险更高）。
- **不能承诺绝对不可检测**：自定义内核本身已影响 verified boot/Play Integrity；新增符号 `htg_mic_*` 会出现在 kallsyms（普通 App 通常只看到名字、地址被 kptr_restrict 隐藏），与既有 `htfg_*` 同级。没有 kprobe/ftrace/运行时 hook、没有新设备/文件/proc/sysfs/printk。
- **显式重置**：内核不自动判断录音边界；调用方忘记在每次新录音前 `REWIND` 时，第二段会接着上一段位置。这是刻意设计，用来避免超长录音中途输入流重启时重播音源。
- **内容层**：固定文件重复、多录音同源属于内容分析，不在本方案处理范围。

## 8. 真机测试记录（2026-12-07）

- **身份/通道**：以 `run-as com.baidu.myapplicationtest` 的 app_process 运行测试 harness，`PING` 返回 `1213482567`；`MIC_CTRL/FEED/STATUS` 可用（内核验签按 uid→packages.list→/data/app 的 base.apk，不要求 APK 映射进进程）。
- **diag（2s，不启用）**：`copy_calls=107`、`mmap_seen=1`、`hw_calls=107`、`last=48000Hz/2ch/fmt6(S24_LE)/acc3/7680B` → ASoC `copy_user` 主路径确认（mmap 计数不改变结论）。
- **文件解码/上传**：`/sdcard/约定时长约十来秒.m4a` → 48 kHz 单声道 S16 `987136 B`（493568 帧，约 10.28 s）；分块 FEED 后 `staged_bytes=987136`，无 EFAULT/ENOSPC。
- **首版 strict S16（commit ddb6ed2）**：enable 成功、`state=1`；507 次 capture copy 全部 `mismatch_calls=507`、`substituted_calls=0`；`substitute.wav` 全 0（RMS 0.00），`control.wav` 为真实环境声（RMS 22.55）→ 根因确认为 runtime `S24_LE`，不是权限、通道或解码问题。
- **本地修复（待重编刷入）**：`htg_mic.c` 增加 `S24_LE`/`S32_LE` 输出支持——源单声道 S16 分别左移 8/16 位放入 32-bit 容器的低 24 位/32 位，环境声按对应格式读回、混音、饱和限幅。依据：ALSA `S24_LE` 定义为 32-bit 容器低 3 字节；MTK `default_read_copy` 对 DMA 区做原样 `copy_to_user`，HAL 按 `S24_LE` 解释，故按低 24 位写入。
- **复测判据**：`substituted_calls>0`、`mismatch_calls=0`；`substitute.wav` 与 `source.pcm` 相关且 RMS 量级一致；`control.wav` 不相关；`state` 在录音期间保持 1。
