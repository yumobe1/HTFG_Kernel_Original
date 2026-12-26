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
| 82 | OPLUS_ACTIVITY_RECOGNITION | `[1,2,3,4,5,6]` | 前 5 值原样透传 `[1,2,3,4,5]`；word5 不被 HAL 暴露（需触发） |
| 83 | OPLUS_STATION_DETECT | `[1,-99,3]` | `[1,-99,3]` |
| 124 | POCKET | `[7,8,9]` | `[0,8,9]`（word0 非 0 → App 0；写 0 → App 5，见 §6） |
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

## 6. Phase 1.5 真机结果（2026-12-23）

数据目录：`calib_out/sensor_probe_v2/phase1_5_v5/`。

### 6.1 连续类校准扫描

- 静止 20 秒采样覆盖全部 10 个时间槽；`SWEEP_ON` 期间 `sweepRewriteOn=true`、
  `rewriteFaults=0`。校准版与未校准版前 3 轴结果一致；未校准 bias 在扫描中为 0。
- HAL 转换是单轴对角比例，无交叉轴（单轴向量只产生对应轴非零）；名义比例：
  - `1/35` accel：`App ≈ word / 1000`（m/s²），最大实测误差约 `5.1e-5 m/s²`
  - `4/16` gyro：`App ≈ word / 1,000,000`（rad/s），最大实测误差约 `6.25e-5 rad/s`
  - `2/14` mag：`App ≈ word / 1000`（µT），最大实测误差约 `0.00626 µT`
- 误差来自 HAL 固定量化步进（accel `5e-5`、gyro `1.25e-5`、mag `6.25e-3`），
  量级远小于运动判定阈值；Phase 2 按名义比例编码即可，不需要逐点查表逆映射。

### 6.2 82 OPLUS_ACTIVITY_RECOGNITION

- 第一次 ③ 窗口 `205.266s..225.537s` 内，内核 diag 有 hf82 DATA 新事件
  `223.041s`；App 收到同时间戳事件 `[1,2,3,4,5,0,...]`，证明新事件可送达且已改写。
- 第二次 ③（窗口 `253.634s..273.913s`）收到的是 `228.045s` 旧事件缓存，
  该事件在前一次采样结束后产生；不是新采样窗口内的事件。
- 改写写了 6 个 word，但 App 第 6 值保持 0；原厂事件第 6 值也为 0，HAL 只暴露前 5 值。

### 6.3 124 POCKET 映射

- C3 10 次注册全部成功；实测 `word0` 映射为二值：
  - `word0 = 0` → App `v0 = 5`
  - `word0 = 1..9` → App `v0 = 0`
- `word1`/`word2` 原样透传（实测 `100..109` / `200..209`）。
- Phase 2 控制规则：目标 App 读 5 写 `word0=0`；读 0 写任意非 0（例如 1）。

### 6.4 TEST_ON 下 batching/flush

- `flushReturned=true`；`flushCompleted` 收到 10 个注册传感器回调；`rewriteFaults=0`。
- FIFO 支持的 batching 传感器事件全部为固定测试值（1/4/11/14/15/16/35/124）；
  非目标 `8 PROXIMITY` 保持原值 5。
- `2/3/9/10/20` 的 `fifoMaxEventCount=0`，硬件不支持 batching，不会被 ④ 注册。
- 诊断 `maxDtNs/meanFrequencyHz` 已改为只统计 DATA_ACTION，不再出现 FLUSH 合成时间戳。

### 6.5 检测面检查（无 root / shell）与钩子耗时

- 2026-12-23 以 `uid=2000(shell)` 检查：
  - `uname -a` / `/proc/version` 与原厂 banner 一致
    （`5.10.236-android12-9-o-g38e2c85bc7af #1 SMP PREEMPT Mon Jan 12 09:35:58 UTC 2026`、
    `build-user@build-host`）；
  - `/proc/config.gz` 解压 SHA-256 =
    `7d939635d77acbaa49a3e4ab2bdbb154c0a2c5e393b8057fa11a49071b56f149`（与 stock 一致）；
    `CONFIG_(HTFG|KSU|SUSFS|KPM|BBG)` 命中 0、`CONFIG_MTK_OPLUS_THERMAL`=0、
    `CONFIG_MTK_REALME_THERMAL`=1；
  - `/proc/modules`、`/proc/net/unix` 无 `htfg`/`htg_sensor` 条目；
    `/sys/module` 无 `htfg*`/`htg*`；`/proc` 下无 `htg*`；
  - `/proc/cmdline`、`/proc/kallsyms`、`/sys/kernel/kheaders.tar.xz`、`/proc/devices`、
    `dmesg` 对 shell 均拒绝访问（与 `docs/verify.md` §4 无 root 设备口径一致）。
- diag 的 `totalHookUs/hookCalls` 平均每次匹配 read 约 10.6–27.5 µs，`lastHookUs` 22–32 µs；
  非目标 read 仅一次 `f_op` 指针比较。

### 6.6 仍待闭环

- `81 ELEVATOR_DETECT`、`125 FLIGHT_DETECT` 尚未触发真实 DATA（125 仅见 FLUSH）。
  两者共用同一读钩子与改写表项；125 的 FLUSH 已透传，81/125 暂登记为低频未触发残余。
- 熄屏/后台/传感器启停、非目标对照已通过 §7 的 MyApplication 收口测试补测（2026-12-23）。

## 7. Phase 1.5 收口补测（后台/启停/熄屏/非目标）

内核无需改动（仍为 Phase 1.5 提交）；MyApplication 增加两个测试按钮与
`SensorProbeFgService`（仅测试期间前台保活 + 短时 PARTIAL_WAKE_LOCK）：

- **P1.5 后台+启停+非目标对照**：
  - 自动 `RESET|DIAG_ON|TEST_ON`，注册当前 App 可见的全部传感器（含非目标
    `LIGHT(5)` / `PROXIMITY(8)` / `lux_aod(65614)`）；
  - 前台 4s → 注销全部 0.5s → 重新注册 4s → `moveTaskToBack(true)` 后台 5s；
  - 结束保存 `run_lifecycle_*/summary.json + events/*_lifecycle.csv + kernel_diag.json`，
    并自动 `TEST_OFF|DIAG_OFF`。
  - 核对点：`background` 阶段核心传感器仍有事件（固定测试值）；`restartOff` 无新事件；
    `restartOn` 恢复事件与固定值；非目标通道值不被改写、保持物理变化。
- **P1.5 熄屏测试**：
  - 自动 `TEST_ON|DIAG_ON`，3 秒倒计时后进入等待熄屏；按电源键触发 `ACTION_SCREEN_OFF`
    后自动采样 8 秒（避开 ColorOS 熄屏后约 10 秒的进程冻结）并落盘
    `run_screenoff_*/summary.json + events/*.csv + kernel_diag.json`；
  - `ACTION_SCREEN_OFF/ON` 的 boot 纳秒记录在 `screenOffBootNs` / `screenOnBootNs`，
    `screenOffDuringWindow` 用于确认熄屏确实发生在采样窗口内；
  - 核对点：熄屏区间内核心传感器仍持续有事件且为固定测试值；非目标未改写。
- 非目标“逐字节”说明：内核 `htg_sensor_on_read()` 对非目标类型
  `htg_sensor_test_rewrite()` 返回 false，不会执行该事件的 `copy_to_user`；
  运行期以非目标通道值不被固定值替换、且 diag 统计仅目标类型进入改写路径交叉验证。

### 7.1 真机结果（2026-12-23 最终轮）

- 后台/启停/非目标：`run_lifecycle_20261223_063840_516`
  - 阶段耗时：前台 4011ms、关闭 675ms、重开 4309ms、后台 5042ms；`errors=[]`。
  - accel 事件数：前台 203 / 关闭 0 / 重开 213 / 后台 256；核心 12 类在所有阶段值完全一致且为固定测试值。
  - 关闭阶段仅少量注销前已在队列中的回调（accel/gyro 0；其余最多约 0.9s 后送达），无新采样异常。
  - 非目标：`LIGHT` 115→127、`PROXIMITY` 5、`lux_aod` `[1,13]`→`[1,14]`；未被改写。
  - diag：`flags=10`、`rewriteFaults=0`、`incompleteBytes=0`。
- 熄屏：`run_screenoff_20261223_063929_229`
  - `screenOffDuringWindow=true`；熄屏发生在开始后 1.82s，熄屏至结束 8.01s；
    `interactiveAtEnd=false`（结束时仍保持熄屏）；`errors=[]`。
  - 熄屏区间内 accel 407 条；核心 12 类全部事件值固定且一致；`LIGHT` 122→128、
    `PROXIMITY` 5、`lux_aod` `[1,15]`。
  - diag：`flags=10`、`rewriteFaults=0`、核心类型 `maxDtNs≈19.7ms`（无断流）。
- 说明：ColorOS 会在 App 切后台约 6 秒 / 熄屏约 10 秒后冻结进程；测试已把重开窗口放在
  切后台之前、熄屏窗口设为 8 秒以避开系统冻结。冻结属于系统行为，不是改写链路异常。
