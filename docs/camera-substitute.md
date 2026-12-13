# 摄像头数据替换（op 16/17/18）

> 2026-12-13 新增。目标：当目标 App 调用摄像头时，它拿到的画面数据被替换为指定数据源；数据源后续由 Android 端传入（可来自网络），开发阶段先用一段视频作为测试源。
>
> **当前为阶段 0（只读诊断 PoC）**：在 Image 的 `vb2_core_dqbuf()` 中挂钩，识别 mtk-cam（P1）与 imgsys（P2）的 videobuf2 队列并记录诊断信息，**不写任何相机帧**。阶段 1（仅预览替换）在阶段 0 判据全部通过后实施。

## 1. 数据路径与钩子点

摄像头与麦克风不同：ALSA 有通用的 `copy_user` 桥，而相机帧由 ISP DMA 直接写入 HAL 提供的 dma-buf，没有 copy_user 桥。本机相机使用标准 V4L2 + videobuf2 路径（`mtk-cam-isp.ko` / `mtk-cam-plat-mt6895.ko` / imgsys），且 **vb2 core 编在 Image 内**（`CONFIG_VIDEOBUF2_CORE=y`），因此可以在 videobuf2 交付 buffer 的公共路径上挂钩：

```
相机 HAL / CameraService
  → V4L2 VIDIOC_DQBUF（video 节点：mtk-cam P1 或 imgsys P2）
  → videobuf2-core.c: vb2_core_dqbuf()
      → call_void_vb_qop(vb, buf_finish, vb)   （mtk-cam 在此做 cache sync for CPU）
      → fill_user_buffer
      → __vb2_dqbuf(vb)                         （buffer 回到 DEQUEUED）
      → htg_cam_on_dqbuf(vb)                    ← 本项目钩子（patch_vb2.py 注入）
  → 返回用户态；HAL 直接读 dma-buf 映射
```

钩子位于 `__vb2_dqbuf(vb)` 之后，此时：

- ISP DMA 已完成；
- `buf_finish` 的 cache 同步（`mtk_cam_vb2_buf_finish` 设置 `need_cache_sync_on_finish`）已执行；
- 用户态尚未拿到 buffer。

即“HAL 取帧前、帧已完整”的时点，阶段 1 的覆盖写就计划放在同一位置。

识别方式（阶段 0 实测校准）：

- **P1（mtk-cam）**：`q->ops == mtk_cam_vb2_ops` 或 `q->mem_ops == mtk_cam_dma_contig_memops`。队列内嵌在 `struct mtk_cam_video_device` 中，可 `container_of(q, struct mtk_cam_video_device, vb2_q)` 读 `desc.name`、`uid.pipe_id`、`uid.id`、`active_fmt`；
- **P2（imgsys）**：`q->ops == mtk_imgsys_vb2_video_ops`（模块内 static 符号）。阶段 0 只计数（格式在 P2 自己的 `vdev_fmt`，不进首期范围）；
- **未识别队列**：也建槽位并记录 `type/memory/num_planes/plane0_len`，`name` 填 `q->ops`（为空时用 `mem_ops`）的符号名（`sprint_symbol` 截断，`kind=0`），用于定位 App 实际读取的队列；
- 三个模块符号用 `kallsyms_lookup_name()` 懒解析。5.10 的实现会继续查模块符号（`kernel/kallsyms.c` 末尾 `module_kallsyms_lookup_name`），因此 Image 内建代码能找到它们；
- buffer 像素地址：`vb2_plane_vaddr(vb, plane)` → `mem_ops->vaddr` → `dma_buf_vmap`（P1）。

## 2. ABI

### op 16 `HTFG_OP_CAM_CTRL`

```c
#define HTFG_CAM_F_RESET    (1u << 0)   /* 清零计数与队列表（gen++） */
#define HTFG_CAM_F_DIAG_ON  (1u << 1)   /* 打开诊断采样（含 vaddr 探测） */
#define HTFG_CAM_F_DIAG_OFF (1u << 2)   /* 关闭诊断采样 */

struct htfg_cam_cfg {   /* 8 字节 */
	uint32_t size;   /* 必须等于 8 */
	uint32_t flags;  /* HTFG_CAM_F_* */
};
```

- `buf` 指向 8 字节 cfg，`len >= 8`；`size != 8` 或未知 flag 位返回 `-EINVAL`；
- `DIAG_ON` 与 `DIAG_OFF` 不能同时置位（`-EINVAL`）；
- `RESET` 清空计数与队列槽位并 `gen++`，但**保留已解析的模块符号**（相机模块没有重载）；
- `DIAG_ON` 会强制重新解析一次模块符号（绕过 1 秒节流）；
- 出 `count` = 当前诊断是否开启（1/0）；不带任何 flag 时等价于查询。

### op 17 `HTFG_OP_CAM_FEED`（写探针 / 帧替换布防，2026-12-13）

`buf` 指向 32 字节 `struct htfg_cam_feed`，`len >= 32`；出 `count` = 剩余帧数（0 = 未布防）。

```c
#define HTFG_CAM_FEED_F_ARM     (1u << 0)
#define HTFG_CAM_FEED_F_OFF     (1u << 1)
#define HTFG_CAM_FEED_F_STATUS  (1u << 2)
#define HTFG_CAM_FEED_F_LIVE    (1u << 3)
#define HTFG_CAM_FEED_ANY_PIPE  0xffffffffu

struct htfg_cam_feed {   /* 32 字节 */
	uint32_t size;      /* 0  必须 = 32 */
	uint32_t flags;     /* 4  ARM / OFF / STATUS / LIVE */
	uint32_t node_id;   /* 8  目标 P1 uid.id（本机预览 yuvo-2 = 10） */
	uint32_t frames;    /* 12 覆盖/填充的 dqbuf 帧数；0 = 撤防 */
	uint32_t offset;    /* 16 写探针 plane0 内偏移（LIVE 忽略） */
	uint32_t length;    /* 20 写探针填充字节数（LIVE 忽略） */
	uint32_t value;     /* 24 写探针填充值（低 8 位；LIVE 忽略） */
	uint32_t pipe_id;   /* 28 0xffffffff = 任意 */
};
```

- `ARM`：写探针布防；命中 `kind=P1` 且 `node_id`/`pipe_id` 匹配的 dqbuf 时，把 `value` 填充到 `offset/length` 范围；
- `LIVE`：帧替换布防；命中的 dqbuf 用 `CAM_FRAME`（op 19）上传的最新帧覆盖；`frames` 必须 >0 作为安全预算；LIVE 会强制打开诊断采样；
- 写后用 `dma_sync_sgtable_for_device(..., DMA_TO_DEVICE)`（clean）flush 给下游设备。**不要用 `q->mem_ops->prepare()`**：capture 队列的 `dma_dir = DMA_FROM_DEVICE`，`prepare()` 走 `__dma_inv_area`（invalidate），会把刚写入的脏行直接丢弃（2026-12-13 真机实证）；
- `OFF` 或 `frames=0`：撤防（同时撤 LIVE）；`CAM_CTRL RESET` 也会撤防；`offset/length` 上限 16 MB；帧数用完自动撤防；
- `STATUS`：只读查询，不改状态；若本会话用过 LIVE → 出 `count` = LIVE 写次数、`out` = 失败+未上传次数；否则出写探针的写/失败次数；

### op 18 `HTFG_OP_CAM_STATUS`

`buf` 指向 3136 字节（`HTFG_CAM_STATUS_SIZE = 64 + 32 × 96`），`len >= 3136`；出 `count = 3136`。

头部（64 字节）：

| 偏移 | 字段 | 含义 |
|---|---|---|
| 0 | `size` | 3136 |
| 4 | `version` | 当前 2 |
| 8 | `flags` | 当前 `HTFG_CAM_F_DIAG_ON` / 0 |
| 12 | `q_count` | 已使用的队列槽位数（≤ 32） |
| 16 | `total_dqbuf` | 诊断开启期间**所有** vb2 dqbuf 次数（含非相机） |
| 20 | `cam_dqbuf` | 已记录队列（P1/P2/未识别）的 dqbuf 次数 |
| 24 | `ident_p1` | 新建的 P1 队列槽位数 |
| 28 | `ident_p2` | 新建的 P2 队列槽位数 |
| 32 | `sym_p1` | `mtk_cam_dma_contig_memops` 已解析 |
| 36 | `sym_p2` | `mtk_imgsys_vb2_video_ops` 已解析 |
| 40 | `last_us` | 最近一次钩子总耗时（微秒） |
| 44 | `atomic_skip` | 原子/中断上下文跳过次数（正常应为 0） |
| 48 | `gen` | RESET 代次 |
| 52 | `slot_overflow` | 槽位满（>32 队列）后未记录的 dqbuf 次数 |
| 56 | `unk_dqbuf` | 未识别队列的 dqbuf 次数 |
| 60 | `sym_p1_ops` | `mtk_cam_vb2_ops` 已解析 |

每队列项（96 字节，共 32 项，从偏移 64 开始）：

| 偏移 | 字段 | 含义 |
|---|---|---|
| 0 | `used` | 槽位已使用 |
| 4 | `dqbuf_calls` | 该队列 dqbuf 次数 |
| 8 | `vaddr_ok` | `vaddr` 可取且前 64 字节可读的次数（每个 plane 计一次） |
| 12 | `vaddr_fail` | `vaddr` 取/读失败次数 |
| 16 | `zero_seen` | 采样到的 plane 前 64 字节全零次数 |
| 20 | `type` | `vb->type`（V4L2 buf type） |
| 24 | `memory` | `vb->memory`（V4L2 memory） |
| 28 | `num_planes` | `vb->num_planes` |
| 32 | `pxfmt` | P1 `active_fmt` 的 pixelformat/dataformat；P2 为 0 |
| 36 | `width` | P1 active_fmt 宽；P2 为 0 |
| 40 | `height` | P1 active_fmt 高；P2 为 0 |
| 44 | `bpl` | P1 `plane_fmt[0].bytesperline` |
| 48 | `sizeimage` | P1 `plane_fmt[0].sizeimage` / meta `buffersize` |
| 52 | `plane0_len` | `vb->planes[0].length`（HAL 分配的实际 buffer 长度） |
| 56 | `last_us` | 该队列最近一次钩子耗时（微秒） |
| 60 | `pipe_id` | P1 `uid.pipe_id`；P2 为 0 |
| 64..79 | `name[16]` | P1 节点 `desc.name`（截断，含 NUL）；P2 固定 `p2-imgsys`；未识别队列为 `q->ops`/`mem_ops` 符号名 |
| 80 | `kind` | 0=未识别、1=P1、2=P2 |
| 84 | `node_id` | P1 `uid.id`；其他为 0 |
| 88 | `qops_p1` | `q->ops == mtk_cam_vb2_ops` |
| 92 | `qmem_p1` | `q->mem_ops == mtk_cam_dma_contig_memops` |

字段判读提示：

- `type`：9 = `VIDEO_CAPTURE_MPLANE`、10 = `VIDEO_OUTPUT_MPLANE`、13 = `META_CAPTURE`、14 = `META_OUTPUT`（1/2 为单平面 CAPTURE/OUTPUT）；
- `memory`：1 = MMAP、2 = USERPTR、4 = DMABUF（相机 HAL 预期为 4）；
- `pxfmt` 是 little-endian fourcc：例如 NV12 = `0x3231564E`、NV21 = `0x3132564E`；meta 节点为 dataformat；
- 队列按 `q` 指针归并，最多记录 32 个；超出后只计入 `total_dqbuf` 与 `slot_overflow`，不建槽位。

### op 19 `HTFG_OP_CAM_FRAME`（帧上传，2026-12-13）

`buf` = 原始 plane0 图像数据、`len` = 字节数（1..16 MB）；出 `count` = 接收字节数。

- 应用按 `CAM_TARGET` 返回的 `plane0_len` 构造帧（字节布局由 fourcc 决定，本机 `12CP` = 12-bit packed NV12）；
- 内核用 `vmalloc` 保存最新一帧（按需扩容）；`LIVE` 布防时，每个命中 dqbuf 拷贝 `min(frame_len, plane0_len)` 字节并 clean；
- 上传与 dqbuf 钩子共用 `htg_cam_lock`；`CAM_CTRL RESET` 会释放帧缓冲；
- 静帧测试可只上传一次（内核每帧复制同一内容）；视频替换按需逐帧上传。

### op 20 `HTFG_OP_CAM_TARGET`（目标队列参数，2026-12-13）

`buf` = 32 字节 `struct htfg_cam_target`；出 `count = 32`。

```c
struct htfg_cam_target {
	uint32_t size;		/* 0  入：必须 = 32 */
	uint32_t node_id;	/* 4  入：目标 P1 uid.id；0 = 当前布防节点 */
	uint32_t width;		/* 8  出：active_fmt 宽 */
	uint32_t height;	/* 12 出：active_fmt 高 */
	uint32_t bytesperline;	/* 16 出：plane0 bytesperline */
	uint32_t pixfmt;	/* 20 出：fourcc */
	uint32_t plane0_len;	/* 24 出：vb->planes[0].length */
	uint32_t seen;		/* 28 出：dqbuf 次数；0 = 尚未出现（重试） */
};
```

- 客户端在 `CAM_CTRL RESET|DIAG_ON` 且相机预览运行后轮询；`seen=0` 表示该节点还没有 dqbuf；
- 返回的宽高/stride/fourcc/plane0_len 用于缩放与打包，**不得写死**（跨机型适配见 §12）。

## 3. 内核实现要点

- `drivers/htfg/htg_cam.c`：
  - 按 pinned 源码镜像 `struct mtk_cam_video_device` 的布局（`uid` / `desc` / `enabled` / `vb2_q` / `vdev` / `pad` / `active_fmt`，只复制到 `active_fmt`；其余成员不影响前面成员的偏移）。`struct vb2_queue`、`struct video_device`、`struct media_pad`、`struct v4l2_format` 直接用内核真实类型，因此容器偏移与模块一致；
  - 模块内存里的 `desc.name` 指针与字符串用 `copy_from_kernel_nofault` 读（容错，不因坏指针 oops）；
  - `active_fmt` 按 `type` 分派读 `pix_mp` / `pix` / `meta`；
  - 所有经过 `vb2_core_dqbuf()` 的队列都建槽位（最多 32 个）；未识别队列用 `sprint_symbol()` 把 `q->ops`（为空时 `mem_ops`）符号名写进 `name`，并逐帧更新 `qops_p1/qmem_p1`，便于定位 App 实际读取的 buffer；
  - 全局 `mutex` 保护计数与槽位；`vb2_plane_vaddr` 首次可能 `dma_buf_vmap` 睡眠，钩子运行在 dqbuf 进程上下文（若在中断/原子上下文则 `atomic_skip++` 并直接返回）；
  - vaddr 采样只在该队列前 5 次 dqbuf 以及每 30 次一次执行，且每个 buffer 最多看 2 个 plane、每 plane 只读前 64 字节，`memchr_inv` 判断全零，开销可忽略；
  - 诊断关闭时钩子只有两次分支判断（`vb` 判空 + `READ_ONCE(htg_cam_diag_on)`）；
  - `RESET` 清计数但保留符号解析结果；`gen` 用于确认读取的状态属于哪一次 RESET；
  - 零 printk、零新设备/文件/proc/sysfs/线程，阶段 0 不分配任何帧缓冲。
- 全局生效（与麦克风一致）：诊断开启期间系统内所有经过 vb2 dqbuf 的队列都会被计数，相机队列会被采样；内核无法区分是哪个 App 打开相机。正式使用时靠 enable/disable 窗口 + 超时控制。

## 4. 构建与注入

1. `htfg/htfg_apply.sh` 把 `htg_cam.c/h` 复制到 `drivers/htfg/`，并在 `patch_snd.py` 之后执行 `patch_vb2.py`；
2. `patch_vb2.py` 对 `drivers/media/common/videobuf2/videobuf2-core.c`：
   - 插入 `#include <linux/htfg.h>`；
   - 在 `vb2_core_dqbuf()` 中唯一的 `__vb2_dqbuf(vb);` 之后插入：

     ```c
     #if IS_ENABLED(CONFIG_HTFG) && IS_BUILTIN(CONFIG_VIDEOBUF2_CORE)
     	htg_cam_on_dqbuf(vb);
     #endif
     ```

   - 幂等、all-or-nothing，锚点失配直接让 CI 红（绝不产出未打补丁的内核）；
3. 自检（`htfg_apply.sh` 末尾）：`htg_cam.c/h` 存在；`videobuf2-core.c` 中 `htg_cam_on_dqbuf` 与 `#include <linux/htfg.h>` 各恰好 1 次（include 循环覆盖 4 个补丁文件）；
4. `htfg_verify.sh`：要求 `CONFIG_VIDEOBUF2_CORE=y`；`System.map`/`vmlinux` 有 `htg_cam_on_dqbuf`；`drivers/htfg/htg_cam.o` 存在；
5. `Kconfig`：`depends on VIDEOBUF2_CORE=y`（vb2 core 必须与 HTFG 编进同一个 Image，钩子才能直接链接；编成模块时 `IS_BUILTIN` 为假，钩子被编译掉）。

## 5. Android 诊断页（MyApplication，一次性测试工程）

`com.baidu.myapplicationtest.CameraDiagActivity`（exported=true，仅供 adb 直达）：

- 纯 Java，`Os.mmap` + `Os.prctl`（magic `0x48544647`，ABI tag `0x48544632`），映射文件：`files/cam_diag/t_op.bin`(40)、`t_cfg.bin`(8)、`t_feed.bin`(32)、`t_status.bin`(3136)；
- 页面自己用 Camera2 打开前后摄，`ImageReader`（`YUV_420_888`，优先 1920×1080，否则 ≤1080p 最大尺寸）作为输出，`TEMPLATE_PREVIEW` + `setRepeatingRequest`，默认持续 8 秒后自动关闭；
- 按钮：后摄 8s / 前摄 8s / 重置并开启诊断 / 关闭诊断 / 读取状态并保存；
- 自动模式：`adb shell am start -S -n com.baidu.myapplicationtest/.CameraDiagActivity --ez auto true --es camera back|front|both --ei seconds 8`（`both` = 后摄跑完自动跑前摄，然后保存）；
- 每次启动相机前发 `CAM_CTRL RESET|DIAG_ON`，结束后读 `CAM_STATUS`，写 `getExternalFilesDir(null)/calib/cam_diag_yyyyMMdd_HHmmss.json`；logcat 标签 `CamDiag`；
- JSON 内容 = 头部字段（含 `slot_overflow/unk_dqbuf/sym_p1_ops`）+ `queues[]`（name/kind/node_id/qops_p1/qmem_p1/pipe_id/dqbuf/vaddr_ok/vaddr_fail/zero_seen/type/memory/num_planes/pxfmt/width/height/bpl/sizeimage/plane0_len/last_us）；
- 通道级 `-EINVAL` 冷验签按惯例短重试 10×5ms；页面不涉及 root。

**阶段 1 最小验证页** `com.baidu.myapplicationtest.CameraFeedTestActivity`（exported=true）：

- 同样用 Camera2 打开 1920×1080 预览；`CAM_CTRL RESET|DIAG_ON` 后轮询 `CAM_TARGET`（node 默认 10）；
- 拿到目标参数后按 `plane0_len` 映射帧文件（`files/cam_feed/frame.bin`），生成测试图案（`fill`/`halves`/`bars`/`sweep`）并 `CAM_FEED LIVE` 布防，以约 30 fps 调 `CAM_FRAME` 上传；
- 自动模式：`am start -S -n com.baidu.myapplicationtest/.CameraFeedTestActivity --ez auto true --es camera back --ei seconds 20 --ei node 10 --es pattern fill --ei fillval 64`；
- 日志 `CamFeed`：目标参数、布防结果、上传计数、预览 `ymean/ystd`；停止时打印 LIVE 写/失败计数。

## 6. 真机验证（阶段 0）

1. 云构建 clean Image（注入 `htg_cam` + vb2 补丁）并刷入；
2. 构建安装 MyApplication，首次打开诊断页时授予相机权限；
3. 后摄 8s、前摄 8s，各保存一份 JSON；
4. **全流诊断模式**：点「重置并开启诊断」→ 退出诊断页 → 用系统相机/目标 App 依次做**预览、录像、拍照** → 回到诊断页点「读取状态并保存」。用于记录所有出现的 P1/P2 队列，判断“仅预览”是否覆盖目标场景。
5. **写探针（2026-12-13 起）**：后摄预览运行中点「探针 yuvo-1(9)」（自动模式：`--ei probe_id 9 --ei probe_frames 200 --ei probe_value 64 --ei probe_delay_ms 3000`），观察页面 Y 预览是否变均匀、logcat `CamDiag` 的 `ystd` 是否明显下降；若不变再试「探针 yuvo-2(10)」。预览结束后 `readAndSave` 会打印 `probe writes=N fail=M`：`writes>0` 证明探针确实执行了填充与 clean；`writes=0` 表示没有任何 dqbuf 命中（节点号/类型不符或诊断未开）。

判据：

- `cam_dqbuf > 0`，且 `ident_p1 > 0`（至少识别到 1 个 P1 队列）；
- 队列 `name` 可读（如 `mtk-cam` 节点名）、`width/height` 与 HAL 请求的预览尺寸一致（1080p 时约 1920×1080，可能因 HAL 内部选型略有出入）、`pxfmt` 为预期格式（NV12/NV21/厂商格式）、`plane0_len` 与 `sizeimage` 同量级；
- `vaddr_ok > 0`、`vaddr_fail == 0`（或极少）；
- `zero_seen` 占 `vaddr_ok` 比例低——**必须在明亮场景下判断**（前 64 字节是左上角 Y 面，镜头遮挡/全黑场景会天然全零）；
- `last_us` 首次采样可能因 `dma_buf_vmap` 偏高，后续应远小于一帧间隔（1080p30 约 33ms）；
- 前后摄出现不同的 `pipe_id`/队列（前后摄各有一套 P1 队列）；
- `atomic_skip == 0`、`slot_overflow == 0`；
- App 的 ImageReader 尺寸（页面“预览中 WxH”）能在表中找到对应 `plane0_len` 的队列；若只在 `kind=0` 的未识别队列里出现，记录其 `name`（`q->ops` 符号）与 `qmem_p1/qops_p1`；
- 全流诊断能列出预览、录像、拍照分别使用的队列；若目标场景使用 preview 以外的流，阶段 1 前需决定是否扩大覆盖；
- 失败（`cam_dqbuf == 0`、识别失败、vaddr 全失败、`name` 乱码或 `pipe_id` 异常）则停下重新评估，不进入阶段 1。

## 7. 判读与失败处置

| 现象 | 可能原因 | 处置 |
|---|---|---|
| `sym_p1=0` 且 `cam_dqbuf=0` | 模块未加载 / 符号名不符 / `kallsyms_lookup_name` 查不到模块符号 | 先开相机再读；确认 `mtk-cam-isp.ko` 等已加载；核对符号名 |
| `sym_p1=1` 但 `cam_dqbuf=0` | 目标流没过 `vb2_core_dqbuf`，或 `mem_ops` 不匹配 | 看 `total_dqbuf` 是否增长；检查是否走别的驱动/路径 |
| `name` 乱码、`pipe_id` 异常 | `struct mtk_cam_video_device` 布局与镜像不一致 | 按真机源码重新勘定偏移（阶段 1 前必须解决） |
| `vaddr_ok=0`、`vaddr_fail>0` | 该上下文 `dma_buf_vmap` 不可用 / plane 无 `mem_priv` | 阶段 1 改用 `mem_ops->attach_dmabuf` 或按 dma-buf fd 取映射 |
| `zero_seen` 偏高 | 场景全黑/镜头遮挡；或读到未填充 plane | 换明亮场景重测；区分 plane 类型 |
| `last_us` 首次很大 | 首次 `dma_buf_vmap` 开销 | 看后续采样是否回落 |
| `ident_p2>0` 但无 P1 槽位 | 目标流只出现在 imgsys（P2） | 阶段 1 需覆盖 P2，或确认目标场景实际用 P1 预览 |
| `slot_overflow>0` | 活动队列超过 32 个 | 再扩 `HTFG_CAM_MAX_QUEUES`，或按 `kind/type` 过滤无关队列 |
| 只有 `kind=0` 队列的 buffer 大小匹配 App 流 | App 流走非 P1/P2 的 vb2 队列 | 按 `name` 的 `q->ops` 符号扩展识别与覆盖点 |

## 8. 阶段 1（PoC 通过后）：仅预览替换（2026-12-13 写探针后修订）

首期范围不变：**仅预览流、1080p 上限、前后摄共用一个数据源**。

写探针真机结论（§10）修订了覆盖点：App 的 1920×1080 ImageReader buffer 不在任何 vb2 队列中，但它的**像素来源是 P1 `yuvo-2`（`node_id=10`）**：

- 后摄：960×720、`V4L2_PIX_FMT_MTISP_NV12_12P`（fourcc `12CP`）、bytesperline=1440、plane0_len≈1.56 MB；HAL 从它放大到 1920×1080 交给 App；
- 前摄：960×722、同为 `12CP`、同一个 `node_id=10`；
- `yuvo-1`（node 9，1920×1440 `12AP`）虽然同样以帧率出队，但写入不影响 App 预览，不属于预览路径（推测用于录像/快照，首期不覆盖）。

阶段 1 实现要点（**尺寸/格式/节点以运行时为准，不写死；跨机型适配见 §12**）：

- ABI：`CAM_CTRL` 增加 ENABLE/LOOP/timeout、目标节点与源参数；`CAM_FEED` 上传 **12-bit packed NV12** 帧。尺寸/stride/fourcc 用目标队列的 `active_fmt`（本机后摄 960×720、前摄 960×722，stride 1440；其他机型可能不同）。打包细节与数值映射在实施时用探针校准：填充 0x40 在真机上得到后摄 Y≈57、前摄 Y≈73，说明 HAL/ISP 下游有一段映射，但灰板本身是均匀的；
- 内核：在目标队列的 dqbuf 点、cache sync 之后，按运行时 `bytesperline`/高度逐行写入替换帧，然后显式 `dma_sync_sgtable_for_device(mb->dev, mb->dma_sgt, DMA_TO_DEVICE)`（clean）flush；只处理打包 YUV（`12CP`，必要时 `12AP`），meta/UFBC/其他格式跳过并计数；
- `CAM_CTRL ENABLE` 返回（或经 `CAM_STATUS` 查询）目标队列的 `width/height/bytesperline/fourcc/node_id`，客户端据此缩放与打包；
- 下游（HAL/imgsys/GPU）把 yuvo-2 放大/转换成 App 的 8-bit YUV420，替换内容随转换链生效；
- 客户端（UI_Fetch_KM）：`HT_CamSubstitute`（prctl/mmap）、`VideoFrameFeeder`（MediaCodec 循环解码视频 → 裁剪/缩放到**内核查询到的目标尺寸** → 按 fourcc 打包 → `CAM_FEED`）、`CameraSubstituteActivity`（选视频/开关/状态）；前后摄共用同一数据源，由内核按帧填充任一活跃的目标队列；
- 验证：先做全链路视频替换（预览画面为视频内容、关闭恢复、前后摄共用、回归拉帧/触摸/麦克风），再做长稳测试。

## 9. 边界与风险

- **全局生效**：诊断/替换期间系统内所有走该 vb2 路径的相机流都受影响；内核无法区分 App。阶段 1 必须用 enable/disable + timeout 窗口，并考虑内核时间窗（2026-12-30）到期后控制面返回 `-EINVAL`、无法再关闭的问题。
- **仅预览首期**：录像/拍照可能走其他队列、更高分辨率或 P2（imgsys）链路，是否覆盖由全流诊断结果决定。
- **secure camera / TEE**（人脸解锁、部分金融验证）不经过普通 vb2 buffer，无法替换。
- **格式**：阶段 1 目标格式为 yuvo-2 的 `NV12_12P`（`12CP`，12-bit packed，960×720/960×722，stride 1440）；`12AP`（yuvo-1）、RAW/UFBC/meta 跳过。12-bit 打包顺序与数值映射需在阶段 1 用探针校准。
- **内容层**：替换帧与真实 AE/AF、3A 元数据不一致；相机指示灯不受本方案控制；固定视频循环属于内容分析，内核不处理。
- **检测面**：与既有方案同级——新增 `htg_cam_*` 符号会出现在 kallsyms（本 ROM 普通 App/shell 读不了）；没有 kprobe/ftrace/运行时 hook、没有新设备/文件/proc/sysfs/printk；自定义内核本身对 verified boot/Play Integrity 的影响是已知残余。
- **布局依赖**：P1 节点布局按 pinned 公开源码镜像，若真机 vendor 模块源码有差异，用诊断 JSON 的 `name/pipe_id/active_fmt` 交叉验证；不一致时按真机重新勘定。

## 10. 真机测试记录

- 2026-12-13：阶段 0 首版代码完成（`htfg.h` CAM ABI、`htg_cam.c/h`、`patch_vb2.py`、dispatch/Kconfig/Makefile/apply/verify、`CameraDiagActivity`）。用户云构建、刷机并实测。
- **v1（8 槽）真机结果**：
  - 后摄 8s（`CameraDiagActivity` 自动模式）：`symP1=1/symP2=1`、`identP1=8`、`identP2=0`、`cam_dqbuf=1579/total=2710`；8 个队列为 raw-0 p/m/r/d + mraw-0（meta 为主），其中 NV12 640×480；全部 `vaddr 11/0`、`zero_seen=0`；
  - 前摄 8s：`identP1=7`、`identP2=1`（imgsys `type=10` OUTPUT，dqbuf 702，`plane0_len=238544`）；NV12 640×482，另有 `12AP` 1920×1444、`12CP` 960×722 两路高位宽队列；全部 `vaddr 12/0`、`zero_seen=0`；
  - 全流（系统相机预览 + 拍照 + 录像）：8 槽全满；出现 `12AF` 1632×918（`plane0_len=2916352`，`zero_seen=31/37`）、`12CP` 816×460、`12AP` 1152×864、`MBBA` 4624×3468（20 MB Bayer）、GREY 576×336、NV12 640×360；
  - 页面确认 App 的 ImageReader 实际为 1920×1080，但表中没有约 3.1 MB 的 buffer；后摄 `total_dqbuf - cam_dqbuf = 1131` 次 dqbuf 未被识别 → 8 槽上限可能截断真实队列，或 App 流走未识别的 `ops/mem_ops` 路径。
- **v2 调整（2026-12-13）**：槽位 8→32；所有 vb2 队列都记录（未识别队列写 `q->ops` 符号名）；qstat 新增 `kind/node_id/qops_p1/qmem_p1`；头部新增 `slot_overflow/unk_dqbuf/sym_p1_ops`；`CAM_STATUS` 832→3136 字节。用户已重编刷机并复测。
- **v2 真机结果（2026-12-13）**：
  - 后摄 8s：`q_count=13`、`total=cam=2723`、`identP1=10`、`identP2=1`、`ovf=0`、`unk_dqbuf=156`；yuvo-1（id 9）1920×1440 `12AP`、yuvo-2（id 10）960×720 `12CP`、rzh1n2to（id 19）NV12 640×480、drzs4no（id 17）GREY 576×432；P2 `p2-imgsys` type=10、len=238544、dq=588；`mtk_aie_vb2_ops` 两路（type 10 YUV 640×480 + type 13 MMAP meta）；
  - 前摄 8s：`total=cam=1755`、`identP1=7`、`identP2=1`、`ovf=0`；yuvo-1 1920×1444 `12AP`、yuvo-2 960×722 `12CP`、NV12 640×482；P2/`mtk_aie` 同上；
  - 页面再次确认 App 的 ImageReader 为 1920×1080；两次运行都**没有 ~3.1MB 的 buffer**，且 `total == cam` → App buffer 不经过任何 vb2 dqbuf。
- **写探针（2026-12-13 实现，待真机）**：`CAM_FEED` ARM/OFF（32 字节 cfg）；命中 `kind=P1` 且 `node_id/pipe_id` 匹配的 dqbuf 后填充 `value` 并调用 `mem_ops->prepare()` flush；`CameraDiagActivity` 增加实时 Y 预览、`ymean/ystd` 日志、按钮「探针 yuvo-1(9)/yuvo-2(10)/停止探针」与自动参数（`probe_id/probe_frames/probe_value/probe_delay_ms/probe_len`）。待用户重编内核 + MyApplication 后执行 §6 第 5 步。
- **写探针第 1 次真机（2026-12-13）**：首次刷入的内核是旧构建（CAM_FEED 提交只在本地、未推送），布防返回 `-22`（`-EINVAL`，op 17 占位）。推送 `e597b98` 重新云构建后再测。
- **写探针第 2 次真机（2026-12-13，新内核）**：布防成功（`auto probe node=9 frames=200 remaining=200`），yuvo-1 全程 dq=493；但 App 预览 `ymean/ystd` 完全不变（9.6/3.8 → 7.3/3.5）。根因 = §11.2 第 5 条：`prepare()` 以 `DMA_FROM_DEVICE` invalidate，把探针写入丢弃。修复：改用显式 `dma_sync_sgtable_for_device(..., DMA_TO_DEVICE)`（clean），并新增 `CAM_FEED_F_STATUS` 只读查询（`count`=写次数、`out`=失败数）。待重编内核复测。
- **写探针第 3 次真机（2026-12-13，clean 修复后，A/B 对照）**：
  - 后摄 node 9（yuvo-1，600 帧，暗场）：`writes=600 fail=0`，预览 `ymean/ystd` 全程不变（≈10.8/7.5），**排除 yuvo-1**；
  - 后摄 node 10（yuvo-2，200 帧）：`writes=200 fail=0`，布防后 1.2 s 内预览从 `11.0/7.8` 跳到 **`57.4/5.7` 并稳定**；600 帧版本在探针耗尽后立即回落到 `5.8/2.1`；截屏确认 ImageView 变为均匀灰板；
  - 前摄 node 10（yuvo-2，960×722 `12CP`）：布防后 `148.8/30.1` → **`72.7/3.9`**，同样均匀；`writes=238 fail=0`；
  - **结论：App 预览的像素来源是 yuvo-2（node 10，`12CP`/NV12_12P，后摄 960×720 / 前摄 960×722），HAL 再放大到 App 请求的 1920×1080。** yuvo-1 不是预览上游。写探针在 dqbuf 点写 + clean 的路径工作正常，可作为阶段 1 的覆盖点。
- **阶段 1 代码实现（2026-12-13，待真机）**：`CAM_FEED LIVE` + `CAM_FRAME`（op 19）+ `CAM_TARGET`（op 20）；内核 vmalloc 保存最新帧，dqbuf 命中时 `memcpy` + `DMA_TO_DEVICE` clean；MyApplication 新增 `CameraFeedTestActivity`（查询目标 → 生成测试图案 → 30 fps 上传 → LIVE 布防）。待云构建 + 重编 App 后验证。

## 11. v2 路径分析（2026-12-13）

### 11.1 真机数据

| 项 | 后摄 8s | 前摄 8s |
|---|---|---|
| `q_count` | 13 | 10 |
| `total / cam / slot_overflow` | 2723 / 2723 / 0 | 1755 / 1755 / 0 |
| `ident_p1 / ident_p2` | 10 / 1 | 7 / 1 |
| `unk_dqbuf` | 156（2×`mtk_aie`） | 156（2×`mtk_aie`） |
| ≥1080p 的 YUV 队列 | yuvo-1 1920×1440 `12AP` | yuvo-1 1920×1444 `12AP` |
| 其余图像队列 | yuvo-2 960×720 `12CP`、rzh1n2to NV12 640×480、drzs4no GREY 576×432 | yuvo-2 960×722 `12CP`、NV12 640×482 |

### 11.2 结论与依据

1. **App 的 1920×1080 ImageReader buffer 不在 vb2 路径上。** `total == cam` 且 `slot_overflow=0` 表示诊断期间所有 vb2 dqbuf 都已记录；表中不存在约 3.1 MB（1920×1080×1.5）的 buffer。App buffer 由 HAL/其他内核路径直接填充。
2. **队列名被 16 字节截断，需按 `node_id` 区分。** `mtk-cam raw-0 y` 实为 `yuvo-1/yuvo-2`（id 9/10），`d`=`drzs4no-1`（id 17），`r`=`rzh1n2to-1`（id 19）；与 `mtk_cam-raw.c` 的 `capture_queues[]` 顺序一致。
3. **fourcc 定义（pinned 源码 `mtk_camera-videodev2.h`）**：`12AP`=`V4L2_PIX_FMT_MTISP_NV12_10P`（10-bit packed）、`12CP`=`V4L2_PIX_FMT_MTISP_NV12_12P`、`12AF`=`V4L2_PIX_FMT_MTISP_NV12_10_UFBC`（UFBC 压缩）。P1 的 yuvo-1 输出 stride=2400（=1920×10/8），与 10-bit packed 一致。
4. **imgsys 的 vb2 队列只是描述符包。** `platforms/isp71/mtk_imgsys_v4l2_vnode.h`：`Single Device` 节点 `buf_type=VIDEO_OUTPUT_MPLANE`、`vb2_ops=mtk_imgsys_vb2_video_ops`，buffer 为 `singlenode_desc` 描述符；真正的图像地址在 frameparam/descriptor 里，由硬件直接读写，不经过 vb2。这解释了 238544 字节的 P2 队列与缺失的 App buffer。
5. **cache 语义（2026-12-13 真机实证修正）**：`mtk_cam_vb2-dma-contig.c` 的 `mem_ops->prepare`=`dma_sync_sgtable_for_device(buf->dev, sgt, buf->dma_dir)`。capture 队列 `q->bidirectional=0` → `q->dma_dir = DMA_FROM_DEVICE`（vb2 core `vb2_queue_init`），arm64 `__dma_map_area(FROM)`=`__dma_inv_area`（invalidate）→ **`prepare()` 会丢弃 CPU 刚写入的脏行**。dqbuf 钩子写完 yuvo buffer 后必须显式 `dma_sync_sgtable_for_device(..., DMA_TO_DEVICE)`（clean）；需要的 `dev/dma_sgt` 在 `struct mtk_cam_vb2_buf`（私有布局按 pinned 源码镜像，dev@0x00、dma_sgt@0x38）。
6. **`mtk_aie_vb2_ops` 不是显示流**：两路队列分别是 640×480 YUV 输出与 MMAP meta，属于 AI 分析链路。

### 11.3 写探针结论（2026-12-13 证实，取代原推断）

- **App 预览的上游是 yuvo-2（`node_id=10`），不是 yuvo-1**：node 10 写灰后预览 1.2 s 内变均匀（后摄 57.4/5.7、前摄 72.7/3.9），探针耗尽立即恢复；node 9 写 600 帧预览无任何变化。
- yuvo-2 的尺寸/格式：后摄 960×720、前摄 960×722，`V4L2_PIX_FMT_MTISP_NV12_12P`（`12CP`，12-bit packed），stride 1440；App 的 1920×1080 由 HAL/下游放大得到。
- 写路径（dqbuf 处 memset + `DMA_TO_DEVICE` clean）在当前内核上工作正常：`probe writes=fail=0`，且写后立即可被下游消费——阶段 1 可沿用该点。
- 未知点（阶段 1 校准）：12-bit packed 的打包顺序与数值映射（填充 0x40 在后摄得到 Y≈57、前摄≈73，存在下游映射/白平衡影响）；UV 平面写入的兼容性；目标 App 是否同样选择 yuvo-2（待端到端验证）。

## 12. 跨机型 / 跨 ROM 适配说明（2026-12-13）

**预览流的尺寸、格式与节点号由相机 HAL 在流协商时决定，不由 SoC 决定。** 同 SoC（MT6895）换机型、换 ROM，甚至同机型 OTA 后，HAL 都可能改变选型；甚至同一台机器，App 请求的分辨率/模式变化时内部流也可能变。因此：

- 本机实测（后摄 960×720 / 前摄 960×722、`12CP`、node 10）只是**本机本 ROM** 的值，不能写死；
- 内核填充逻辑必须按目标队列的 `active_fmt`（width/height/bytesperline）与 `plane0` 长度逐行写，节点号由 `CAM_CTRL` 参数传入；
- 客户端（`VideoFrameFeeder`）必须按内核返回的目标尺寸/格式缩放与打包，每次会话重新查询，不跨会话缓存；
- 格式分支至少覆盖 `12CP`（12-bit packed）与 `12AP`（10-bit packed）；遇到未知 fourcc 应报错而不是乱写。

**新机型/OTA 适配流程（沿用 2026-12-13 的写探针方法，分钟级）：**

1. 刷入带 CAM 诊断的内核，打开 `CameraDiagActivity` 预览并 `CAM_STATUS` 列出 P1 队列（看 dq 率、尺寸、fourcc、stride）；
2. 从候选里挑预览尺寸附近的队列，用 `CAM_FEED` 探针逐一 A/B：写灰后 App 预览是否在 1–2 秒内变均匀；
3. 命中节点即为该机型的预览上游，记录 `node_id / width / height / bytesperline / fourcc`；
4. 客户端按记录值配置（或由内核查询自动获取）；若格式不同，启用对应 packer 分支；
5. 前摄、后摄各验证一次（前后摄的节点号/尺寸可能不同）。

**HAL 选型受哪些因素影响（适配时逐项确认）：** HAL 版本/厂商定制、App 请求的尺寸与格式、使用模式（预览/录像/拍照）、传感器与镜头、ROM 的流配置策略。任何一项变化都可能改变目标队列，所以必须按上面的流程重新确认，不能沿用其他机型的结论。
