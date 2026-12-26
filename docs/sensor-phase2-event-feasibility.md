# Phase 2 前置：事件型/触发型传感器合成可行性确认

日期：2026-12-26
状态：Step 1 源码调研结论（未改内核/Android 代码）

## 1. 调研来源

Pinned 源码：

`OnePlusOSS/android_kernel_5.10_oneplus_mt6895 @ 05dd76e8b6e4969b7bcda3edc53a98ea441d90f5`

本地查阅副本（位于 `calib_out/ref_hf_manager/`，不提交）：

- `drivers/misc/mediatek/sensor/2.0/core/hf_manager.c`
- `drivers/misc/mediatek/sensor/2.0/core/hf_manager.h`
- `drivers/misc/mediatek/sensor/2.0/core/hf_sensor_io.h`
- `drivers/misc/mediatek/sensor/2.0/core/hf_sensor_type.h`
- `drivers/misc/mediatek/sensor/2.0/sensorhub/transceiver.c`

当前内核侧读后钩子：`htfg/htg_sensor.c`，匹配 `hf_manager_fops`，解析 76 字节
`hf_manager_event`。

## 2. 源码事实

### 2.1 事件结构与客户端队列

`hf_sensor_io.h`：

```c
struct hf_manager_event {
    int64_t timestamp;
    uint8_t sensor_type;
    uint8_t accurancy;
    uint8_t action;
    uint8_t padding[1];
    union { int32_t word[16]; int8_t byte[0]; };
} __packed __aligned(4); /* 76 bytes */
```

`hf_manager.h`：

- `HF_CLIENT_FIFO_SIZE = 128`；
- `struct hf_client_fifo`：`spinlock_t buffer_lock`、`head/tail/bufsize/buffull`、
  `wait_queue_head_t wait`、`buffer`；
- `struct hf_client` 内有 `hf_fifo`、`request[SENSOR_TYPE_SENSOR_MAX]`、
  `request_lock`、`core`、进程 pid 等；
- `struct hf_core`：`client_lock`、`client_list`、`manager_list`、`device_list` 等；
  `hf_manager.c` 中有一个文件级 `static struct hf_core hfcore;`。

### 2.2 真实事件上报路径

`hf_manager.c`：

1. `hf_manager_find_client(struct hf_core *core, struct hf_manager_event *event)`
   （static，约 513 行）遍历 `core->client_list`，持 `core->client_lock`；
2. 对每个客户端调用 `hf_manager_distinguish_event()`（约 455 行）：
   - `DATA_ACTION` 仅在 `request->enable` 为真、未 down-sample 丢弃、
     且 `event->timestamp > request->start_time` 时调用
     `hf_manager_report_event()`；
   - 其他 action 由对应 request 状态位决定是否转发；
3. `hf_manager_report_event()`（static，约 106 行）：
   - 持 `hf_fifo->buffer_lock`；
   - 对 DATA_ACTION 调用 `filter_event_by_timestamp()`，同类型同时间戳会丢弃；
   - 将事件写入 `hf_fifo->buffer[head++]`；
   - 设置 `buffull`/`hang_begin`；
   - 释放锁后 `wake_up_interruptible(&hf_fifo->wait)`；
   - FIFO 满时返回 `-EAGAIN` 并触发模块自身的 `pr_err_ratelimited`。

HAL 侧：

- `hf_manager_read()`（1315 行）从当前 `file->private_data` 对应 `hf_client` 的
  FIFO 逐条 `fetch_next()` 并 `copy_to_user()`；
- `hf_manager_poll()`（1360 行）`poll_wait(&hf_fifo->wait)`，FIFO 非空返回
  `POLLIN | POLLRDNORM`；
- `hf_manager_write()` / `hf_manager_ioctl()` 驱动 enable/disable/flush 等命令，
  `hf_manager_save_update_enable()`（550 行）在 enable 时记录
  `request->start_time = ktime_get_boottime_ns()`。

`transceiver.c`：

- `transceiver_report()`（249 行）最终调用 `manager->report(manager, event)`；
- `manager->report` 即 `hf_manager_io_report()`，内部调用
  `hf_manager_find_client(manager->core, event)`；
- transceiver 设备配置为 `device_poll = HF_DEVICE_IO_INTERRUPT`、
  `device_bus = HF_DEVICE_IO_ASYNC`（约 944 行），不是 hf_manager 的 polling
  hrtimer 模式；
- `transceiver_wakeup_check()`（138 行）列出的唤醒类型包含
  `SIGNIFICANT_MOTION`、`STEP_DETECTOR`、`WAKE_GESTURE`、`PICKUP_DETECT`、
  `STATIONARY_DETECT`、`IN_POCKET`、`FLIGHT_DETECT`、`POCKET` 等。

### 2.3 关键符号可见性

现有 Phase 0B 已通过 `kallsyms_lookup_name()` 成功解析同一模块中的 static 符号：

- `hf_manager_read`（static）；
- `hf_manager_fops`（static）。

同一源码中 `hf_manager_find_client`、`hf_manager_report_event`、`hf_manager_io_report`
和 `hfcore` 也均为文件内 static 符号；在 `CONFIG_KALLSYMS_ALL=y` 的当前配置下，
它们是否均能被 `kallsyms_lookup_name()` 解析，仍需运行时诊断确认（见 §4）。

## 3. 推荐注入路径

### 方案 A（首选）：Image 侧调用 `hf_manager_find_client`

在 Image 内建代码（`htg_sensor.c`）中：

```c
event = {
    .timestamp = boottime_ns,
    .sensor_type = hf_sensor_type,  /* 不是 Android 私有 type! */
    .accurancy = ...,
    .action = DATA_ACTION,
    .word = ...
};
find_client(&hfcore, &event);
```

其中 `find_client`、`hfcore` 通过 `kallsyms_lookup_name()` 惰性解析。

优点：

- 不需要修改 `hf_manager.ko` 或 `sensorhub.ko`，仍为 Image-only；
- 复用厂商已有的客户端筛选、enable/start_time 检查、down-sample、timestamp 去重、
  FIFO 入队、`wake_up_interruptible` 唤醒路径；
- 合成事件只送达真正使能了该 `sensor_type` 的 HAL 客户端；
  权限由 Android SensorService/HAL 原有门禁决定，不绕过权限；
- 合成事件由 HAL 通过正常 `read()` 取走，App 最终收到的是标准传感器事件；
- 现有读后钩子仍可继续处理真实事件改写，二者可以并存。

风险/约束：

- 依赖 `hfcore` 和 `hf_manager_find_client` 静态符号可被 kallsyms 解析；
- 需要保证模块未卸载：读钩子中可通过 `file->f_op->owner` 做模块引用计数保护；
  其他上下文需评估；
- `hf_manager_find_client` 内部有 spinlock，调用上下文不能睡眠；
  读钩子是进程上下文，可安全调用；若以后放进 timer/softirq 需复核；
- `request->start_time` 为 boottime ns，合成事件 timestamp 必须大于它，且同类型不能重复；
- `hf_manager_report_event` 在 FIFO 满或时间戳重复时会触发 vendor 自身
  `pr_err_ratelimited`，调度器必须避免重复时间戳和洪泛注入。

### 方案 B（备选，不推荐作为首选）：包装 read/poll 追加事件

- 现有 `htg_sensor_on_read()` 在 `vfs_read()` 返回后才拿到缓冲，既不能增加
  `read()` 返回值，也不能唤醒正在 `poll()` 等待的 HAL；
- 即使改 `vfs_read()` 返回值并追加 76 字节事件，也解决不了“无真实事件时
  read 永远不返回”的问题；
- 只能作为没有 kallsyms/调用条件时的下位替代，复杂度更高。

### 结论

**技术路径上方案 A 可行，且是唯一保持内核薄、复用 vendor 队列/唤醒语义的路线。**
前提是运行时确认 `hfcore` 与 `hf_manager_find_client` 符号可解析，以及事件调度
能覆盖无真实事件的场景。

## 4. 尚未闭环的关键问题

### 4.1 无真实事件时如何驱动事件时间表（最大未知）

`hf_manager` 的 `transceiver` 配置为 INTERRUPT + ASYNC，没有现成的周期 poll 定时器
会持续调用我们的代码。现有 `htg_sensor_on_read()` 只有 HAL `read()` 返回真实事件时
才会执行。

因此：

- 若目标 App 同时订阅了连续传感器（accel/gyro 等），HAL 会持续读真实事件，
  可以在读钩子里按 boottime 检查事件 schedule 并注入到期事件；
- 若目标 App **只订阅** step/significant motion 等事件型传感器，手机静止时可能
  没有任何真实事件，HAL 的 `read()` 不返回，读钩子没有机会执行；
- 需要确认 HAL 在无事件时是否以有限 timeout 轮询 `poll()`；若是，可评估 hook
  poll 路径；若否，则必须评估：
  - 允许新增一个内核定时调度（timer/workqueue）作为例外；或
  - 只支持“有连续传感器事件流时的事件合成”，单独事件传感器场景登记残余。

**此项需要在下一阶段先用诊断/真机实验确认，若需要新 timer/worker 必须先取得用户
明确同意，不能擅自突破现有红线。**

### 4.2 符号与 ABI 运行时确认

- 目前仅确认 `hf_manager_read` / `hf_manager_fops` 可解析；
- 需要对 `hfcore`、`hf_manager_find_client` 做 `kallsyms_lookup_name` 诊断：
  在 kernel diag status 增加 `sym_hfcore_ok` / `sym_find_client_ok` 一类只读字段
  （属于新 ABI 设计，需按 `htfg.h` 版本化）；
- `hf_core`/`hf_client` 布局来自 pinned 源码，若换 ROM/OTA 需重新核对；
  直接调用 `hf_manager_find_client` 不依赖 `struct hf_core` 字段布局（只传指针），
  比手工遍历 client_list 更稳。

### 4.3 事件语义和内核事件类型

内核 `hf_manager_event.sensor_type` 使用 `hf_sensor_type.h` 的枚举，不是 Android
私有 type 编号。对应关系须在格式/ABI 中写死校对：

| Android type | Android 名称 | hf sensor_type | hf 名称 |
|---:|---|---:|---|
| 17 | SIGNIFICANT_MOTION | 17 | SIGNIFICANT_MOTION |
| 18 | STEP_DETECTOR | 18 | STEP_DETECTOR |
| 19 | STEP_COUNTER | 19 | STEP_COUNTER |
| 23 | WAKE_GESTURE | 23 | WAKE_GESTURE |
| 27 | DEVICE_ORIENTATION | 27 | DEVICE_ORIENTATION |
| 65611 | PICKUP_DETECT | 75 | PICKUP_DETECT |
| 33171034 | PEDO_MINUTE | 79 | PEDO_MINUTE |
| 65617 | ELEVATOR_DETECT | 81 | ELEVATOR_DETECT |
| 65618 | OPLUS_ACTIVITY_RECOGNITION | 82 | OPLUS_ACTIVITY_RECOGNITION |
| 65619 | STATIONARY | 83 | OPLUS_STATION_DETECT |
| 33171075 | POCKET | 124 | POCKET |
| 33171083 | FLIGHT_DETECT | 125 | FLIGHT_DETECT |

已有/待确认语义：

- 有 DATA 事件可改写：27、75、79、82、83、124；
- Phase 0B 观测到过 DATA、但需按场景确认触发条件：17、18、19、27、75、79、83、124；
- 81/125 在 Phase 1.5 中无可用 DATA（125 仅 FLUSH），属于未触发/残余；
- 23/stationary 等 one-shot/trigger 传感器要结合 `requestTriggerSensor` 行为；
- 计步类（18/19）还涉及 targetSdk<=28 pre-Q 无权限绕过路径，需后测；
- 合成事件必须遵循物理状态机：模拟行走时才产生 step，模拟拿起时才产生 pickup，
  one-shot 触发后按 App 重新 request 的语义再触发；
- 所有合成事件 timestamp 必须来自 boottime 且 > 对应 client `start_time`，同类型
  timestamp 不能重复，步数计数器单调递增。

### 4.4 权限/启停/hal 语义

- `hf_manager` 只按 HAL client 的 `request[].enable` 过滤，不负责 Android 权限；
  权限由 SensorService 在 enable 前检查。因此只在 HAL enable 后注入，天然不绕过
  权限门；
- 一 shot 触发后 HAL/SensorService 可能 disable 该 sensor，`request.enable` 变 false，
  `hf_manager_find_client` 会自动丢弃；App 再次请求后重新 enable；
- 需要在 `MyApplication` 上验证：
  - 目标 App 通过 `registerListener` 或 `requestTriggerSensor` 注册；
  - 合成事件是否被 HAL 正确转换为 App 传感器事件；
  - 权限未授予 / 未注册时不会收到；
  - 多个客户端同时注册时是否各自收到；
  - batching/flush 与新合成事件共存是否正常。

## 5. 建议的下一步（按顺序）

1. **先做运行时符号与注入最小验证**：
   - 在下一版 kernel diag 中增加 `hfcore`/`hf_manager_find_client` 符号解析状态；
   - 设计一个测试模式（仅开发/授权 App，不启用生产路径）在真实事件路径里
     调用 `hf_manager_find_client` 注入固定测试事件；
   - 用 `MyApplication` 订阅事件型传感器（17/18/19/23/27/75/79/82/83/124/125）
     验证 App 能否收到、值/时间戳/权限/启停是否符合预期；
   - 同时确认只订阅事件型传感器（无连续传感器事件）时 HAL 是否仍发生 `read()`/
     `poll()` 唤醒，从而决定是否需要 timer/poll hook 例外。
2. **确认无事件驱动方案**：
   - 若 HAL 存在周期性 poll/read：评估 `poll` 路径 hook（需单独设计）；
   - 若没有：向用户明确说明需要新增 timer/workqueue 例外，或登记该项为残余；
3. **再定稿 `.htfgclip` 事件 schedule 与内核 op ABI**：
   - 在连续 section 基础上增加 event schedule；
   - 事件类型对应 hf sensor_type；
   - 状态机/步数单调/one-shot 重触发/耗尽淡出语义；
4. **最后进入实现与真机对比验证**（Phase 2A/2B/2C）。

## 6. Step 1 源码调研阶段改动范围

- Step 1 阶段未修改内核源码与 Android 代码，只形成本调研文档；
- §7 的最小探针为后续 Step 1b 追加，`.htfgclip` 与正式事件注入实现仍未启动。

## 7. Step 1b：最小事件注入探针（已实现，待真机验证）

为验证 §2–§4 的结论，新增一个仅测试用的 op 23（`HTFG_OP_SENSOR_EVTEST`），
不改变 op21/op22 与 Phase 1/1.5 行为：

- 控制结构 `struct htfg_sensor_evtest`（128 字节，`htfg.h`）：
  - `flags`：`ON` / `OFF` / `RESET` / `QUERY`；
  - `sensor_type`：hf_sensor_type（1..125，不是 Android 私有 type）；
  - `period_ms`（100..600000）、`max_count`（0=持续到 OFF，最大 10000）；
  - `word[16]` 原样写入合成 DATA_ACTION 事件；
  - `status_bits`/`attempts`/`call_ok`/`eagain`/`no_sym`/`other_err`/
    `last_event_ts`/`last_attempt_ns` 返回符号解析与注入调用统计。
- 内核实现：
  - 惰性解析 `hfcore`、`hf_manager_find_client`、`hf_manager_find_manager`、
    `hf_manager_io_report`（`kallsyms_lookup_name`）；
  - 仅在 `htg_sensor_on_read()` 匹配到 `hf_manager` 且 read 返回值 > 0 时，
    在持有 `htg_sensor_lock` 下检查到期时间并按需调用：
    - 优先 `hf_manager_find_client(&hfcore, &ev)`；
    - 若该 static 符号缺失，回退 `hf_manager_io_report(manager, &ev)`：
      manager 优先取 `hfcore.manager_list.next`（`hf_manager` 的 list 在首字段，
      `hf_core` 前缀镜像计算 `manager_list` 偏移），再回退
      `hf_manager_find_manager(&hfcore, type)`；
  - 调用 vendor 函数使用 `noinline __nocfi` 包装（与 `htg_screen.c` 相同做法）；
  - 不新增 timer/kthread/work、不新增 printk；若符号都不可用则置 `no_sym`
    并自动停止。
  - `hf_manager_find_client` 会复用原有客户端 `request.enable`、
    `start_time`、down-sample 过滤与时间戳去重，事件写入 FIFO 后
    `wake_up_interruptible` 唤醒 HAL poll。
- MyApplication（`SensorProbeActivity` + `SensorKernelDiag`）新增 P2.0 按钮：
  - `ON`：开启 hf 17（Android SIGNIFICANT_MOTION）注入，word0=1，每 1s，
    max_count=0；随后按 ② 静止采样（会注册全部传感器并产生真实 read）；
  - `QUERY`：读取并保存 op23 状态（符号解析、active/attempts/callOk 等）；
  - `OFF`：关闭注入；
  - `仅事件传感器探针`：只注册 Android type 17，不注册任何连续传感器，
    开启注入后等待 5s，查询 status 并保存 summary/CSV，用于验证“无真实
    事件时 HAL 是否仍 read/poll”。

待真机构建验证后，用结果决定：
1. 若 `symHfcore`/`symFindClient` 或 `symFindManager`+`symIoReport` 为真且
   App 收到合成事件，则确认方案 A 链路成立；
2. 若“仅事件传感器探针”显示 `attempts=0`，则实现 Phase 2 事件合成前必须
   解决无真实事件时的驱动源：先评估 poll hook，若不行再向用户申请 timer/
   workqueue 红线例外；
3. 本探针仅用于可行性验证，正式 Phase 2 的 `.htfgclip` event schedule 与
   生产 ABI 另行设计，不复用此测试 op 的固定语义。
