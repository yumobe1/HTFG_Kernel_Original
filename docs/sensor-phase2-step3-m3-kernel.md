# Sensor Phase 2 Step 3：M3 内核 Phase 2 详细设计（ABI / 播放 / 改写 / 事件 / 保底）

日期：2026-12-30
状态：M3.1/M3.2 已实现并真机验证通过（2026-12-30）；M3.3 已实现待真机验证；M3.4 待实施

## 1. 范围与不变量

M3 = 内核侧线性播放 M2 生成的连续时间线 chunk，使目标 App 通过标准 Sensor API
读到连续 12 类 + 事件型 13 类虚拟数据，并在停止/耗尽/异常时回到真实数据。

必须保持的红线（与 Phase 1 一致）：

- 只改 `HTFG_Kernel_Original/htfg/htg_sensor.c` + `htfg.h`（新 op 24/25/26），
  数据面仍只有 `fs/read_write.c:vfs_read()` 返回后的 `htg_sensor_on_read()` 一个钩子；
- **零 printk、零新增 timer/workqueue/kthread、零新 proc/sysfs/设备**；
- 授权沿用 `htfg_kernel_entry()` 既有门禁，未授权统一 `-EINVAL`；
- 内核不做浮点：chunk 里进内核的数值一律是 **int32 vendor word**（M2 用户态完成
  float→word 编码）；内核只用整数/CRC/比较；
- 正常 play 之外任何时候都透传真实事件：状态非法、块 CRC 错、数据耗尽、控制端
  失联，最终表现都是"继续输出真实数据"，绝不阻塞或产生非法数据。

## 2. 新 ABI（`htfg.h`）

```c
#define HTFG_OP_SENSOR_P2_CTRL   24  /* 启停/重置 */
#define HTFG_OP_SENSOR_P2_FEED   25  /* 上传一个 chunk（整块字节） */
#define HTFG_OP_SENSOR_P2_STATUS 26  /* 读状态快照 */
```

容量与编号：

```c
#define HTFG_SENSOR_P2_CTRL_SIZE    32
#define HTFG_SENSOR_P2_STATUS_SIZE  160
#define HTFG_SENSOR_P2_MAX_CHUNK    (1024u * 1024u) /* 1 MiB */
#define HTFG_SENSOR_P2_SLOTS        4               /* 预缓冲槽位数 */
#define HTFG_SENSOR_P2_MAX_BLOCKS   64
#define HTFG_SENSOR_P2_INJ_RING     128             /* 已注入事件豁免环 */

#define HTFG_SENSOR_P2_CMD_START    1
#define HTFG_SENSOR_P2_CMD_STOP     2
#define HTFG_SENSOR_P2_CMD_RESET    3

#define HTFG_SENSOR_P2_F_EVENTS     (1u << 0)  /* START 时启用事件注入/抑制 */

#define HTFG_SENSOR_P2_ST_IDLE      0  /* 未播放：钩子直接透传 */
#define HTFG_SENSOR_P2_ST_PLAYING   1  /* 播放中：改写连续类 + 事件注入/抑制 */
#define HTFG_SENSOR_P2_ST_FALLBACK  2  /* 异常/耗尽：已停止改写，透传真实 */
#define HTFG_SENSOR_P2_ST_BRIDGING  3  /* M3.3 轻量保底桥接中（500ms 收敛到真实） */
```

### 2.1 `SENSOR_P2_CTRL`（op 24，`struct htfg_sensor_p2_ctrl`，32B）

| off | size | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 4 | `size` | 入：`HTFG_SENSOR_P2_CTRL_SIZE`（ABI 自检） |
| 4 | 4 | `cmd` | 入：`CMD_START/STOP/RESET` |
| 8 | 4 | `flags` | 入：`F_EVENTS`（仅 START 有效） |
| 12 | 4 | `state` | 出：执行后状态 `ST_*` |
| 16 | 4 | `last_err` | 出：最近操作错误码（0 或负 errno） |
| 20 | 4 | `ring_count` | 出：当前缓冲块数 0..4 |
| 24 | 8 | `reserved[2]` | 填 0 |

语义：

- `START`：要求 `state != PLAYING` 且 `ring_count >= 1`（先 FEED 预缓冲，至少 1 块；
  建议 2–3 块），否则 `out=-EAGAIN`。成功：清计数器、`anchor_real_ns =
  ktime_get_boottime_ns()`、`state=PLAYING`，当前块=队列首块。
- `STOP`：PLAYING → 释放全部缓冲并进入 `BRIDGING`（出口桥接，500ms 收敛到真实）
  → `IDLE`；BRIDGING 中再 STOP 无操作；FALLBACK/IDLE → 直接 `stop_locked` →
  `IDLE`（M3.1 的立即回真实路径保留给"尚无虚拟输出"和 RESET）。`out=0`。
- `RESET`：同 STOP 并清全部统计与注入环。`out=0`。
- 非法 `size/cmd/flags` → `out=-EINVAL`；`copy_from_user` 失败 → `-EFAULT`。

### 2.2 `SENSOR_P2_FEED`（op 25）

- 入：`kop->buf` = 指向完整 chunk 字节（`HTGC` 头 + payload）的用户指针，
  `kop->len` = 字节总长（`< 64` 或 `> 1 MiB` → `-EINVAL`）。
- 出：`count` = 入队后的 `ring_count`；`out`：0 成功 / `-EAGAIN` 环满 /
  `-EINVAL` 格式/连续性问题 / `-ENOMEM` / `-EFAULT`。
- 仅允许在 `state == IDLE`（预缓冲）或 `PLAYING`（续喂）时 FEED；
  `FALLBACK` 时返回 `-EINVAL`（需 STOP/RESET 后重新开始）。
- 拷贝到内核 `vmalloc` 临时缓冲（锁外）→ 校验 → 加锁入环；校验失败 `feed_fail++`。

### 2.3 `SENSOR_P2_STATUS`（op 26，`struct htfg_sensor_p2_status`，160B）

| off | 字段 | 说明 |
|---:|---|---|
| 0 | `size` | = 160 |
| 4 | `version` | = 1 |
| 8 | `state` | `ST_*` |
| 12 | `ring_count` | 已缓冲块数（含正在播的当前块） |
| 16 | `flags` | 生效中的 flags |
| 20 | `last_err` | int32 最近错误 |
| 24 | `sym_bits` | bit0 `hfcore`；bit1 `io_report`；bit2 `find_client`；bit3 `find_manager` |
| 28 | `reserved0` | 0 |
| 32 | `chunk_id` | 当前块 chunk_id（无=0xFFFFFFFFFFFFFFFF） |
| 40 | `anchor_real_ns` | START 时的真实 boottime 锚点 |
| 48 | `virtual_now_ns` | 最近一次计算的虚拟时间（相对 chunk0 起点） |
| 56 | `last_real_ts_ns` | 最近处理的真实事件时间戳 |
| 64 | `fed_chunks` | 成功入队块数 |
| 72 | `started_chunks` | 开始播放的块数 |
| 80 | `completed_chunks` | 播完的块数 |
| 88 | `rewritten_events` | 连续类 DATA 事件改写数 |
| 96 | `injected_events` | 经 vendor report 路径成功注入数 |
| 104 | `suppressed_events` | 被抑制的真实事件型 DATA 事件数 |
| 112 | `inject_fail` | 注入失败/符号缺失/EAGAIN 数 |
| 120 | `feed_fail` | FEED 校验失败次数 |
| 128 | `underrun` | 数据耗尽进入 FALLBACK 次数 |
| 136 | `skipped_stale` | 早于锚点而透传的真实连续事件数 |
| 144 | `last_feed_ts_ns` | 最近成功 FEED 的 boottime |
| 152 | `reserved1` | 0 |

## 3. Chunk 线格式修订（M2 侧同步改）

M2 `SensorChunk.java` 现有 64B header + 16B block 头 + 40B 连续记录 + 100B 事件记录
的布局不变，**仅把记录里的 `f32 values[]` 语义改为 `s32 word[]`（字节数/偏移完全
不变：连续记录 16..39 为 `s32 word[6]`，事件记录 36..99 为 `s32 word[16]`）**。

原因：内核不能做浮点；vendor HAL 吃的是 `hf_manager_event.word[16]` 定点数，
M2 必须在上传前按 Phase 1.5 名义比例把 App 浮点值编码成 vendor word。

### 3.1 编码表（`SensorWordCodec`，M2 `com.huantian.kernelcontrol.sensor`）

连续 12 类（`word = round(value * scale)`，int32 饱和）：

| android/hf type | 传感器 | scale（word/value） | value_count |
|---:|---|---:|---:|
| 1 / 35 | ACCEL / ACCEL_UNCAL | 1000 / 1000 | 3 / 6（含 bias 3..5） |
| 4 / 16 | GYRO / GYRO_UNCAL | 1000000 / 1000000 | 3 / 6 |
| 2 / 14 | MAG / MAG_UNCAL | 1000 / 1000 | 3 / 6 |
| 9 | GRAVITY | 1000000 | 3 |
| 10 | LINEAR_ACCELERATION | 1000000 | 3 |
| 11 / 15 / 20 | ROT / GAME_ROT / GEOMAG_ROT | 1000000 | 4–5（k<vc 一律编码） |
| 3 | ORIENTATION | 1000000 | 3 |

来源：Phase 1.5 校准（`sensor-substitute.md` §6.1）——单轴对角比例，无交叉轴；
换算回 App 量化误差 ≪ 运动判定阈值。

事件型（13 类，按 clip 记录的 android_type/hf_type）：

- 除 124 POCKET 外一律直通：`word[k] = round(value[k])`（17/18/19/23/27/75/79/81/82/83/125
  在 Phase 1 真机验证为原样或触发值直通；82 只暴露前 5 值，其余填 0）；
- 124 POCKET 的 `word[0]` 二值反相：App 读 5 ⇔ `word[0]=0`；App 读 0 ⇔ `word[0]=1`
  （`v >= 4.5` 判定为 5）；`word[1..]` 直通。

### 3.2 校验（内核 FEED，全部整数运算）

1. 长度 64..1MiB；magic=`H`,`T`,`G`,`C`；version=1；header_size=64；
   `payload_length == len - 64`；flags 只允许 bit0/bit1。
2. **CRC**：`crc32_le(~0u, payload, payload_length) ^ ~0u == payload_crc32`
   （与 Java `java.util.zip.CRC32` 一致；对应 `HtfgClipReader.crc32`）。
   测试向量：payload="123456789" → `0xCBF43926`（实现后 M2 自测与真机 FEED 双向验证）。
3. 逐 block 遍历 payload：block 头 16B；`block_count` 与实际块数一致且 ≤ 64；
   - 连续块：type ∈ {1,2,3,4,9,10,11,14,15,16,20,35}、不重复、record_size=40、
     `record_count>=0`、边界不越界、`0 <= rel_ns < duration_ns` 且非递减；
   - 事件块：type=`0xFFFFFFFF`、至多 1 个、record_size=100、`0 <= rel_ns < duration_ns`
     且非递减、`hf_type ∈ [1,125]`、`value_count ∈ [0,16]`；记录总数 == `event_count`。
4. 连续性（防错配/乱序）：若当前环非空（或本次会话尚未清空），要求
   `chunk.start_virtual_ns == 上一块.start_virtual_ns + 上一块.duration_ns` 且
   `chunk_id == 上一块.chunk_id + 1`；否则 `-EINVAL`。
5. 环满（4 块）→ `-EAGAIN`（M2 控制器重试）。

## 4. 内核数据面（`htg_sensor.c`）

### 4.1 数据结构（全部由既有 `htg_sensor_lock` 保护）

每个槽位：`buf`（vmalloc 整块）、`len`、`chunk_id`、`start_virtual_ns`、
`duration_ns`、`flags`、blocks[≤64]（type / payload 内偏移 / count / record_size）、
每连续块的采样游标 `cur`、事件块游标 `ev_cur`、`blk_count`。

全局：`state`、`flags_active`、`anchor_real_ns`、`base_virtual_ns`（START 时首块
`start_virtual_ns`）、环形队列下标、`last_fed_chunk_id` / `feed_cont_active` /
`next_expected_start_ns`、注入豁免环（`(hf_type, ts)` ×128）、`last_inject_ts[126]`
（同类型时间戳严格递增）、统计字段（= status 结构）。

### 4.2 读后钩子流程（`htg_sensor_on_read`）

快路径：`state==IDLE && !diag && !test && !sweep && !evtest` → 直接返回（一次分支）。

`state==PLAYING` 时，按 76B 逐条处理用户缓冲（已有循环内）：

1. `copy_from_user` 取事件（不变）。
2. 保留既有 diag/test/sweep 逻辑；**P2 生效时不再执行 Phase 1 test/sweep 改写**
   （两者互斥，文档约定勿同时开启）。
3. 计算虚拟时间：`ts = ev.timestamp`；`ts >= anchor_real_ns` 时
   `v = base_virtual_ns + (ts - anchor_real_ns)`；否则为陈旧真实事件（连续类透传
   `skipped_stale++`，事件型照常抑制）。`last_real_ts_ns`（注入调度时钟）**只由
   `action == 0`（DATA）事件推进**：FLUSH/BIAS/CALI 可带合成或陈旧时间戳，若参与
   取 max 会把 v 拉飞、提前触发事件或提前 underrun（2026-12-30 审查修正）。
4. **块推进与槽位选择**（2026-12-30 真机冒烟修正）：HAL 一次 read 内不同传感器
   类型的事件时间戳不保证全局有序（各类型 FIFO 内单调，跨类型可相差约一个采样
   周期）。因此不能仅按"当前事件时间"弹出队首块：
   - 先按 `v >= slot.start + slot.duration + 500ms` 循环弹出并 `vfree` 旧槽位
     （`completed_chunks++`、取下一块 `started_chunks++`）；
   - 再按事件自身 `v` 在环内找包含它的槽位（`slot.start <= v < slot.start+slot.duration`；
     v 早于最旧槽位起点时归最旧槽位、rel 钳 0）——滞后的其他类型事件仍映射到
     上一块，超前事件映射到下一块，各槽位/块游标相互独立；
   - 环内没有任何槽位包含 v（v 超过最后一块末尾）→ `underrun++`、
     `state=FALLBACK`、`feed_cont=false`，本缓冲剩余事件按真实透传（`p2_on=false`）。
5. **连续 12 类 DATA（action==0）**：
   - 在所选槽位找 `type == ev.sensor_type` 的连续块；无则透传；
   - 游标推进到最后一条 `rel_ns <= v - slot.start` 的记录（v 早于首条时取第 0 条；
     若本条 `rel_ns` 小于当前游标记录，允许游标回退重搜，容忍同类型偶发乱序）；
   - 仅写 `word[0 .. value_count-1]`（≤6）；其余 word 保持真实值（未用 word 不动）；
     `accuracy`、时间戳、类型、action 保持真实；
   - `copy_to_user` 回写，`rewritten_events++`。
6. **事件型 DATA（13 类，`F_EVENTS` 生效时）**：
   - 若 `(sensor_type, timestamp)` 命中注入豁免环（我们自己注入、被 HAL 读出来的
     那条）→ 原样放行；
   - 否则视为真实事件：`ev.action = 0xFF`（未知 action，期望 HAL 忽略；
     **真机验证项 V5**，若 HAL 不忽略再改为未知 sensor_type 等方案）、
     `copy_to_user`，`suppressed_events++`；
   - 非 DATA action（FLUSH/BIAS/CALI…）永远原样透传。
7. 非目标类型（5 LIGHT、8 PROXIMITY、78 等）永远不碰。

缓冲处理完后（仍持锁）**事件注入调度**：

- `vnow = base_virtual_ns + (last_real_ts_ns - anchor_real_ns)`（本轮真实事件
  时间戳，与连续类改写同一真实时钟域；无新鲜真实事件时不推进/不注入）；
- 当前块事件游标扫描 `cur.start + rec.rel_ns <= vnow` 的每条事件：
  - 组 `htg_sensor_event`：`timestamp` 取 `max(now_boottime, last_inject_ts[type]+1)`
    （同类型严格递增，避开 vendor 时间戳去重）；`sensor_type = rec.hf_type`；
    `accuracy = rec.accuracy`；`action = 0`；`word[0..15] = rec.word[0..15]`；
  - 注入调用复用 evtest 已验证的路径：优先 `hf_manager_find_client(&hfcore, &ev)`，
    否则 `hfcore.manager_list` 首 manager + `hf_manager_io_report(manager, &ev)`
    （`noinline __nocfi` 包装，锁外不睡眠；在本锁内调用与 evtest 相同）；
  - `ret == 0`：`injected_events++`，记录 `(hf_type, ts)` 进豁免环，游标前进；
  - `ret == -EAGAIN`（FIFO 满）：`inject_fail++`，不前进，下次 read 重试；
  - 符号缺失或其他错误：`inject_fail++`，丢弃该事件（游标前进）。
- 注：注入事件的真实 timestamp 是注入时刻 boottime，> client `request.start_time`；
  HAL 未 enable 该 sensor 时 vendor 路径自动丢弃；权限门仍由 Android 框架负责。

### 4.3 状态切换与统计

- `IDLE`：什么都不做（除 diag/test/sweep/evtest 及出口陈旧事件过滤）。
- `PLAYING`：如上。
- `BRIDGING`（M3.3）：不再改写为 chunk 采样、不再注入事件；连续 12 类按
  `word[k] = V[k] + (real[k] - V[k]) * elapsed / 500ms`（固定点 s64 整数、四舍五入）
  从各类型最后一帧虚拟输出 V 线性收敛到当前真实值；`elapsed` 从桥接起点
  （STOP 时取 `last_real_ts_ns`——最后一条已处理 DATA 事件时间戳，与事件时间戳
  同域，避免 HAL 时间戳与 boottime 存在偏移时起点错位；耗尽时为虚拟终点真实时间
  `anchor + (next_vns - base_vns)`）起算，`elapsed >= 500ms` 的事件原样透传并结束
  桥接。毫秒级长间隔直接跳过桥接（等于透传）。F_EVENTS 生效时事件型真实 DATA
  事件在桥接期间继续抑制（`action=0xFF`）；无任何虚拟输出的类型直接透传真实。
  注：`htg_sensor_resolve()` 对缺失符号的 `kallsyms_lookup_name()` 重查节流为
  最多 1 次/秒（原先每次 CTRL/FEED/STATUS 都全表扫描，单次操作约 30ms），
  控制调用恢复亚毫秒级。
- `FALLBACK`：同 IDLE（透传），`state` 保留给 STATUS 查询；仅 STOP/RESET 可清除。
- 出口陈旧缓存过滤：桥接结束（`end = bridge_start + 500ms`）后若 F_EVENTS 生效，
  记 `filter_ns = end`；IDLE/FALLBACK 下 `action==0` 且 `ts < filter_ns` 的事件型
  DATA 事件继续抑制丢弃（HAL 在播放期缓存的旧事件），直到出现一条
  `ts >= filter_ns` 的事件型 DATA 事件（放行并清 filter）；2s 无此类事件由 tick
  自动过期。`RESET`/新 `START` 清 filter。
- 并发：FEED 拷贝/校验在锁外 vmalloc 临时缓冲，入环持锁；读钩子全程持锁；
  释放槽位缓冲用 `vfree`（进程上下文，允许）。桥接开始即 `vfree` 全部槽位
  （桥接只需每类型最后一帧输出快照），`completed_chunks += ring`。

### 4.4 实现顺序（风险递进）

- **M3.1**：op 24/25/26 + FEED 校验/环 + START/STOP/RESET + 连续 12 类改写 +
  耗尽/停止透传（`F_EVENTS` 暂不注入/抑制，事件型保持真实）。
  （2026-12-30：内核 `htfg.h`/`htg_sensor.c`/`htfg.c` + M2 `SensorWordCodec`/
  `SensorChunk` word 化已实现；首次真机冒烟 492 样本中 2 条跨 chunk 边界值不匹配
  ——根因=跨类型事件时间戳乱序导致块被过早弹出，已用 §4.2.4 槽位选择+500ms 弹出
  宽限+游标回退修复；复测 `SensorKernelSmoke`：`checked=492 mismatched=0`、
  `FALLBACK+underrun=1`、`RESULT: PASS`）
- **M3.2**：事件注入（vendor report 路径）+ 事件型真实抑制 + 豁免环 +
  注入时间戳单调。（2026-12-30：内核 tick 改为跨全部保留槽位扫描到期事件，并在
  连续事件处理/可能 underrun 前补发到期事件，避免块尾事件漏发；`SensorKernelEventSmokeTest`
  真机 4 case 通过——walk(18/19/79/124，20 事件)、pickup(23/27/75/124，4)、
  putdown(23/27/79/124，4)、stand_to_sit(82×2+124，3)：`injected==expected`、
  `missing=0 extra=0`、`injectFail=0`、`suppressedTotal=52`、`RESULT: PASS`。
  要点：one-shot 传感器（17/23/65619）标准 API 为 `TriggerEventListener` +
  `requestTriggerSensor`（`registerListener` 返回 false，HAL 侧未 enable 会丢弃注入）；
  真实事件抑制（`action=0xFF`）经 HAL 实测被忽略、播放窗口内无泄漏；17/81/83/125
  当前素材无真实录制事件，待后续素材覆盖再验证）
- **M3.3**：停止/耗尽时的轻量保底桥接（固定点整数：向量线性收敛到最新真实值，
  限每 read 计算量；无法安全桥接直接透传；状态 3 BRIDGING）；STOP 先出口桥接；
  出口丢弃陈旧缓存事件。
  （2026-12-30：内核 `htfg.h` 增 `ST_BRIDGING=3`，`htg_sensor.c` 实现
  `last_out[type][6]` 每类型最后一帧虚拟输出快照 + 500ms s64 定点线性收敛 +
  STOP/耗尽统一桥接入口 + 出口陈旧事件过滤（filter_ns，事件型事件触发清除或
  2s tick 过期）+ 桥接开始即释放槽位缓冲；`SensorKernelChannel` 增
  `ST_BRIDGING`；新增 `SensorKernelBridgeSmokeTest`（A 耗尽桥接 / B 播放中 STOP
  出口桥接 / C 重复 START/RESET/STOP 循环）待真机验证。
  2027-01-02 真机首轮：P2 回归 PASS，Case A/C 与 Case B 状态机 PASS；Case B 数值
  校验失败（每次 3–5 类）——根因=① `htg_sensor_resolve()` 对缺失符号
  （find_client/find_manager）每次 op 都全表扫描导致 STOP 调用约 33ms，期间内核
  仍按虚拟时间线播放、桥接 V 比测试按调用前墙钟取的 V 新 1–2 个采样；② STOP 桥接
  起点用 ktime boottime 与事件时间戳混域。已修：STOP 起点改 `last_real_ts_ns`、
  符号重查 1s 节流、测试 Case B 的 V/起点改从样本流反推（最后与虚拟时间线匹配的
  样本）；待复测。）
- **M3.4**：M2 侧补齐（上传 JNI + 控制器预缓冲/续喂/重试 + 正式 assets 目录切换
  `SensorLibrary.DEFAULT_ASSET_DIR = "htfg_data/sensor_data"`）+ 真机验证矩阵全跑。

## 5. M2 侧配合改动（随 M3.1/M3.4 落地）

1. `SensorWordCodec.java`（新，`com.huantian.kernelcontrol.sensor`）：§3.1 编码表 +
   饱和/舍入；CRC 测试向量常量。
2. `SensorChunk`：`ContRecord/EventRecord` 字段改 `int[] words`（或保留 float 仅内存、
   序列化写 word——推荐直接改 int[]，chunk 即内核线格式）；`validateBytes` 不变。
3. `SensorTimelineBuilder`：切片时经 `SensorWordCodec` 编码后填入 word；
   `SensorRuntimeSelfTest` 改为校验 word（范围/量化往返误差/单调）。
4. JNI：`UI_Fetch_KM/app/src/main/cpp/htfg_sensor.c`（新，风格同 `htfg_touch.c`，
   include clean 头 `<htfg.h>` via `HTFG_KERNEL_INC`；对外 3 个 native：
   `nativeCtrl`、`nativeFeed`、`nativeStatus`）+ CMake 新共享库 target。
5. `SensorKernelChannel.java`（JNI 包装，sensor 包内）；`SensorRuntimeController.java`
   （会话规划：预喂 2–3 块 → START → 随播放续喂 → 结束 STOP；处理 -EAGAIN 重试）。
   自测页新增真机联调入口（用户手动触发）。
6. `HTFG_Kernel_Original/docs/sensor-phase2-step3-format.md` 补 §Chunk 线格式
   word 编码与 CRC 约定；`sensor-phase2-step3-architecture.md` 更新 M3 状态与 ABI 节。
7. `UI_Fetch_KM/app/src/main/cpp/htfg.h` 无需改（该副本属 kernel/intree 主线，不含
   sensor op）；sensor JNI 用 `HTFG_KERNEL_INC` 指向的 clean 正式头。

## 6. 真机验证矩阵（M3 完成后）

| # | 项 | 判据 |
|---:|---|---|
| V1 | op 24/25/26 可用 | `status` 符号位 `hfcore/io_report`=1；非法 size/cmd → `-EINVAL`；未授权身份 → 通道级 `-EINVAL` |
| V2 | FEED 校验 + CRC | 合法块入环 count=1..4；改 1 字节 payload → `-EINVAL` 且 `feed_fail=1`；环满 → `-EAGAIN`；`start_virtual_ns` 不连续 → `-EINVAL` |
| V3 | 连续 12 类改写 | feed 10–20s 时间线，START；目标 App 采样值 == 虚拟时间线对应样本（word/scale 解码比对）；`rewritten_events>0`；5 LIGHT/8 PROXIMITY 与真实一致 |
| V4 | 预缓冲/耗尽/停止 | 只喂 2 块不续：播完 `state=FALLBACK`、`underrun=1`、App 立即回到真实值；STOP 后 `state=IDLE` 且下一帧真实 |
| V5 | 事件抑制语义（关键未知） | 播放中真实 step_detector/counter 事件不再送达 App（`suppressed_events>0`），非事件类传感器无异常；若 HAL 不忽略 `action=0xFF` 则切备选抑制方案并复测 |
| V6 | 事件注入 | 行走段注入的 `STEP_DETECTOR/STEP_COUNTER` App 收到、计数单调、与真机静止/运动无关；PEDO_MINUTE/27/75/82/124(pocket 5↔0) 值正确；18 双变体不重复 |
| V7 | 失联/异常兜底（M3.3） | 播放中不再 FEED：当前块播完 → 桥接 → 真实；中途 STOP → 平滑出口；重复 START/RESET 无残留/泄漏（vmalloc 释放） |
| V8 | 无痕检查 | `dmesg` 零 htg 输出；无新增 /proc /sysfs / 设备 / 线程 |

## 7. 已知风险与验证顺序

1. **真实事件抑制**（§4.2-6）：唯一依赖 HAL 用户态行为的点；先做 V5 小验证
   （只需 M3.2 的抑制路径 + 真实步态走动），再全量跑 V6。
2. ROTATION_VECTOR(11/20) 第 5 值：现有 20 条素材里恒为 0，按 ×1e6 编码无影响；
   若真机素材出现非 0 值再按 App 侧回读值校准。
3. hf 18 双变体（step_detect / wakeup）注入是否被 HAL 各投递一次：V6 核对。
4. 性能：每 read 线性扫描 events（典型每 read ≤ 几十条 × ≤13 block）与每类型游标
   单调推进，O(1) 摊还；`status` 可读 `last_hook_us`（diag 开启时）。
