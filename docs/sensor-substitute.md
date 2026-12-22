# 传感器数据改写（HTFG SENSOR op 21/22）

## 1. 数据路径与 ABI

- 目标：在 `fs/read_write.c:vfs_read()` 返回前调用 `htg_sensor_on_read(file, buf, ret)`，
  对 `/dev/hf_manager` 的读缓冲按 76 字节 `hf_manager_event` 解析：
  `s64 timestamp; u8 sensor_type; u8 accuracy; u8 action; u8 padding; s32 word[16];`
- 匹配：`fops == hf_manager_fops`（运行时 `kallsyms_lookup_name` 惰性解析）。
- `HTFG_OP_SENSOR_CTRL`（op 21，`struct htfg_sensor_cfg{size,flags}`）：
  - `RESET=1`：清空状态计数；
  - `DIAG_ON=2` / `DIAG_OFF=4`：Phase 0B 只读诊断开关；
  - `TEST_ON=8` / `TEST_OFF=16`：Phase 1 固定测试值改写开关；
  - `SWEEP_ON=32` / `SWEEP_OFF=64`：Phase 1.5 校准扫描开关（见 §5）。
- `HTFG_OP_SENSOR_STATUS`（op 22，43136 字节）：
  - 头 128 字节（`rewrite_events@116`、`rewrite_faults@120` 为 Phase 1 新增计数器）；
  - 256 × 168 字节类型统计表（action 计数、时间戳间隔、首末 word 样本）。
- 零 printk、零新设备/proc/sysfs/线程/定时器；未授权调用统一 `-EINVAL`。

## 2. Phase 0B 真机结论（2026-12-22）

- `matchMode=3`、`symReadOk=1`、`symFopsOk=1`；stride 76 字节精确（18502 事件 / 1,406,152 字节）；
  `incompleteBytes=0`、`copyFaults=0`；平均 hook 耗时约 9 µs/次匹配 read。
- 核心 12 类（ACCELEROMETER/UNCALIBRATED、GYROSCOPE/UNCALIBRATED、MAGNETIC_FIELD/UNCALIBRATED、
  GRAVITY、LINEAR_ACCELERATION、ROTATION_VECTOR、GAME_ROTATION_VECTOR、
  GEOMAGNETIC_ROTATION_VECTOR、ORIENTATION）均在 `hf_manager` 事件流中独立出现（约 50 Hz）。
  派生传感器由厂商侧以独立 `sensor_type` 事件下发，不能只改原始 accel/gyro/mag。
- 其他已观测类型：17 SIGNIFICANT_MOTION、18 STEP_DETECTOR、19 STEP_COUNTER、27 DEVICE_ORIENTATION、
  75 PICKUP_DETECT、78 LUX_AOD、79 PEDO_MINUTE、83 OPLUS_STATION_DETECT、124 POCKET；
  5 LIGHT、8 PROXIMITY 为环境类。125 FLIGHT_DETECT 仅观测到 FLUSH；23 WAKE_GESTURE、
  81 ELEVATOR_DETECT、82 OPLUS_ACTIVITY_RECOGNITION 在采样窗口未观测到 DATA 事件。
- 事件未使用的 word 可能含厂商未初始化数据（如 `2147483647`），改写时只动该类型已定义的 word。
- 非 DATA 事件（FLUSH/BIAS/CALI）必须原样透传；其中 FLUSH 时间戳可能异常。
- 2026-12-23 复查：Phase 1 motion 中 hf 82 的两条新 DATA 事件（boot 158.05s/161.05s）
  落在 App 采样窗口（143.34s..155.61s）结束之后，因此“App 只收到缓存旧事件”尚不能证明
  HAL 丢弃新事件；Phase 1.5 改为 20 秒采样（前 10 秒晃动、后 10 秒静置）重测。
- 2026-12-23 复查：Phase 0B 中 124 POCKET 原始 word0=0 时 App=5；Phase 1 TEST_ON
  写入 `[7,8,9]` 时 App=`[0,8,9]`。word1/word2 原样透传，word0 存在 HAL 非线性映射，
  需 SWEEP 扫描 0..9 标定。另：派生传感器（9/10/11/15/20/3）与 79/83/78/75 等
  在已配对样本中基本为 word×1e-6 或原样透传；accel/gyro/mag 存在小量 HAL 校准/量化偏差，
  由 Phase 1.5 扫描标定。

## 3. Phase 1 固定测试值（仅 TEST_ON 生效，仅 DATA_ACTION）

| hf type | 传感器 | 写入 word | 预期 App 值 |
|---:|---|---|---|
| 1 | ACCELEROMETER | `[1000,2000,3000]` | ≈ `[1,2,3]` m/s² |
| 35 | ACCELEROMETER_UNCALIBRATED | `[1000,2000,3000,0,0,0]` | ≈ `[1,2,3,0,0,0]` |
| 4 | GYROSCOPE | `[100000,200000,300000]` | ≈ `[0.1,0.2,0.3]` rad/s |
| 16 | GYROSCOPE_UNCALIBRATED | `[100000,200000,300000,0,0,0]` | ≈ `[0.1,0.2,0.3,0,0,0]` |
| 2 | MAGNETIC_FIELD | `[10000,20000,30000]` | ≈ `[10,20,30]` µT |
| 14 | MAGNETIC_FIELD_UNCALIBRATED | `[220480,35000,-224040,210480,15000,-254040]` | ≈ raw `[220.48,35,-224.04]`，bias `[210.48,15,-254.04]` |
| 9 | GRAVITY | `[0,0,9800000]` | ≈ `[0,0,9.8]` |
| 10 | LINEAR_ACCELERATION | `[100000,200000,300000]` | ≈ `[0.1,0.2,0.3]` |
| 11/15/20 | ROTATION_VECTOR / GAME / GEOMAG | `[500000,500000,500000,500000]` | `[0.5,0.5,0.5,0.5]` |
| 3 | ORIENTATION | `[90000000,-10000000,20000000,0]` | ≈ `[90,-10,20]` 度 |
| 17 | SIGNIFICANT_MOTION | `word[0]=2` | trigger 值 2 |
| 18 | STEP_DETECTOR | `word[0]=7` | 7 |
| 19 | STEP_COUNTER | `word[0]=7777` | 7777 |
| 23 | WAKE_GESTURE | `word[0]=2` | 2（需触发） |
| 27 | DEVICE_ORIENTATION | `word[0]=2` | 2 |
| 75 | PICKUP_DETECT | `word[0]=1,word[1]=999` | `[1,999]` |
| 79 | PEDO_MINUTE | `[11,22,33,44,55,66]` | 原样透传 |
| 81 | ELEVATOR_DETECT | `word[0]=1` | 1（需触发） |
| 82 | OPLUS_ACTIVITY_RECOGNITION | `[1,2,3,4,5,6]` | 原样透传（需触发） |
| 83 | OPLUS_STATION_DETECT | `[1,-99,3]` | `[1,-99,3]` |
| 124 | POCKET | `[7,8,9]` | HAL 转换后确认 |
| 125 | FLIGHT_DETECT | `word[0]=7` | 7（需 DATA） |

未列出的类型（5 LIGHT、8 PROXIMITY、78 LUX_AOD 等）不修改，作为对照。

## 4. MyApplication 测试流程（SensorProbeActivity）

1. 刷入包含 Phase 1 代码的 Image，重新安装 MyApplication（`targetSdk 29` + AR 已授权）。
2. 打开 ⑩ 传感器探针 v2：
   - 按 ⑦（开启/重置诊断）→ 按 T1（开启固定测试值改写）；
   - 按 ② 静止采样 → 按 ⑧ 读取保存 JSON；
   - 按 ⑦ 重置诊断（TEST_ON 保持开启）→ 按 ③ 晃动采样 → 按 ⑧ 读取保存 JSON；
   - 按 T2 关闭测试改写 → 按 ⑨ 关闭诊断。
3. 采集完成后拉取 `run_static_*`/`run_motion_*` 的 events CSV 与 `kernel_sensor_diag_*.json` 核对上表。

## 5. Phase 1.5 校准扫描（SWEEP_ON）

- 连续类 `1/35`（accel）、`4/16`（gyro）、`2/14`（mag）按事件时间戳秒槽每秒切换
  以下 10 组向量（循环 10 秒）；App 用 `SensorEvent.timestamp` 的秒槽反查向量：
  `[0,0,0]`, `[+1,0,0]`, `[-1,0,0]`, `[0,+1,0]`, `[0,-1,0]`, `[0,0,+1]`,
  `[0,0,-1]`, `[2,3,4]`, `[-2,-3,-4]`, `[10,20,30]`；
  实际 word 按类型缩放：accel ×1、gyro ×100、mag ×10；未校准类型 bias word3..5=0。
- `124 POCKET`（事件稀疏）：每次 DATA 事件递增序号 idx，写
  `word0=idx(0..9)`、`word1=100+idx`、`word2=200+idx`；C3 按钮自动 SWEEP_ON 后
  register/unregister 10 次，每次等待 1.2 秒，把 App 收到的值写入
  `run_pocket_sweep_*/summary.json`。
- 诊断时间戳间隔统计已修复为只统计 DATA_ACTION（`last_data_ts` 使用类型槽原 reserved 区，
  总大小 168 字节不变），FLUSH/BIAS/CALI 不再污染 `maxDtNs/meanFrequencyHz`。
- 采样时长改为 20 秒（③晃动：前 10 秒晃动、后 10 秒放下静置），用于捕获 82 活动识别事件。
