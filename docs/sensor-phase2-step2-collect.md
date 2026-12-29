# Phase 2 Step 2：真实传感器数据采集（SensorDataCollect）

日期：2026-12-27
前置决策：`docs/sensor-phase2-event-feasibility.md` §8——采用方案 1（read 后钩子，
不新增 timer/workqueue/wakeup）；覆盖亮屏/前台及任何存在 `hf_manager read()` 的
场景，熄屏静置事件型传感器登记为边界。

## 1. 目的

采集真实手持正常使用与桌面静止基线的传感器原始数据，用于：

1. 确认事件型传感器（13 类）在真实场景中的值语义、触发条件、API 路径与时间戳；
2. 为连续 12 类传感器轨迹素材（后续 `.htfgclip`）提供真实参考；
3. 产出事件型传感器验证矩阵，指导 Step 3 event schedule 与 Step 4 实现。

## 2. 采集 App：`SensorDataCollect/`

包名 `com.example.sensordatacollect`，targetSdk/compileSdk 沿用工程模板（37），
minSdk 24。Manifest 声明：

- `android.permission.ACTIVITY_RECOGNITION`（运行时，需在 App 内按①授权）
- `android.permission.HIGH_SAMPLING_RATE_SENSORS`（normal，安装即授予）

### 2.1 界面与流程

| 按钮 | 作用 |
|---|---|
| ① 申请权限 + 保存传感器清单 | 申请 ACTIVITY_RECOGNITION，生成 `inventory_<ts>.json` |
| ② 桌面静止基线（60s） | 手机屏幕朝上平放桌面，不触碰 |
| ③ 手持正常使用-静止（60s） | 单手持机正常操作（轻触/滑动），不走动 |
| ④ 手持正常行走（60s） | 单手持机正常行走 |
| ⑤ 拿起-放下循环（60s） | 约每 8 秒拿起看屏 2-3 秒后放回桌面 |
| ⑥ 放入口袋-取出循环（60s） | 约每 8 秒放入裤袋/遮挡停留 2-3 秒后取出 |
| ⑦ 自由采集（120s） | 任意动作（翻转、抬起、走动、放下等） |
| ■ 停止当前采集 | 取消倒计时或提前结束采集并保存 |

每个场景 5 秒倒计时后自动开始，到时自动停止；采集期间
`FLAG_KEEP_SCREEN_ON` 保持亮屏，Activity 锁定竖屏；离开页面（onStop）自动停止
并保存。

### 2.2 订阅策略

- 连续传感器 12 类（type 1/35/4/16/2/14/9/10/11/15/20/3）：
  `getDefaultSensor` + `registerListener(SENSOR_DELAY_GAME=20ms)`。
  - 事件型条目过滤条件：Android type ∈ {17,18,19,23,27,65611,65617,65618,65619,
    33171034,33171075,33171083}，遍历 `getSensorList(TYPE_ALL)`（包含 18 的
    wakeup/non-wakeup 两条）。
  - 全部先尝试 `registerListener(SENSOR_DELAY_NORMAL=200ms)`；trigger 候选
    （reportingMode ONE_SHOT/SPECIAL_TRIGGER 或 type 17/18/23/65611/65617/65619）
    额外 `requestTriggerSensor`，回调后 500ms 自动重新请求（持续触发）。
  - CSV 的 `api` 列区分 `listener` / `trigger`，分析时按需去重。
- 回调运行在独立 `HandlerThread`，写入带缓冲的 `BufferedWriter` 并定期 flush。

### 2.3 输出目录与格式

根目录：`/sdcard/Android/data/com.example.sensordatacollect/files/sensor_collect/`

```
sensor_collect/
  inventory_<yyyyMMdd_HHmmss_SSS>.json
  sessions/<scenarioId>_<timestamp>/
    manifest.json
    continuous.csv
    events.csv
```

- `inventory_*.json`：设备信息、权限/targetSdk、`getSensorList(TYPE_ALL)`、
  `getDynamicSensorList(TYPE_ALL)`、连续/事件 type 的 `getDefaultSensor` 结果、
  每个传感器的 reportingMode/wakeup/fifo/directChannel 支持等。
- `continuous.csv`：
  `boot_ns,received_boot_ns,sensor_type,sensor_name,accuracy,values`
  （`values` 用 `|` 分隔，`boot_ns` 为 Android `SensorEvent.timestamp`，
  `received_boot_ns` 为 `elapsedRealtimeNanos`）。
- `events.csv`：
  `boot_ns,received_boot_ns,android_type,hf_type,sensor_name,reporting_mode,wakeup,api,accuracy,values`
- `manifest.json`：场景、时长、起止 boot ns、屏幕状态、订阅结果（注册成功/失败、
  trigger 请求结果）、按 type+api 的事件计数、trigger 重挂次数、写错误等。

## 3. 真机采集步骤

1. 用户构建安装 `SensorDataCollect`；
2. 启动 App，按 ①，允许 ACTIVITY_RECOGNITION；确认日志显示清单已保存；
3. 依次执行 ② 桌面静止、③ 手持静止、④ 行走、⑤ 拿起放下、⑥ 口袋循环、
   ⑦ 自由采集（按需）；
4. 每次采集结束确认日志“采集完成”及 manifest 路径；
5. `adb pull` 拉取 `files/sensor_collect/` 到
   `calib_out/sensor_collect/<configTag>/` 进行离线分析。

## 4. 事件型验证矩阵（采集后填写）

| Android type | hf type | 名称 | 权限/绕过 | API 路径 | 静止基线 | 手持静止 | 行走 | 拿起/放下 | 口袋 | 值语义 | 模拟语义 |
|---:|---:|---|---|---|---|---|---|---|---|---|---|
| 17 | 17 | SIGNIFICANT_MOTION | 无 | trigger(one-shot) | | | | | | | |
| 18 | 18 | STEP_DETECTOR | targetSdk≤28 绕过/AR | listener | | | | | | | |
| 19 | 19 | STEP_COUNTER | targetSdk≤28 绕过/AR | listener | | | | | | | |
| 23 | 23 | WAKE_GESTURE | 无 | trigger(one-shot) | | | | | | | |
| 27 | 27 | DEVICE_ORIENTATION | 无 | listener(on-change) | | | | | | | |
| 65611 | 75 | PICKUP_DETECT | 无 | listener/trigger | | | | | | | |
| 33171034 | 79 | PEDO_MINUTE | AR | listener | | | | | | | |
| 65617 | 81 | ELEVATOR_DETECT | 无 | listener/trigger | | | | | | | |
| 65618 | 82 | OPLUS_ACTIVITY_RECOGNITION | 无 | listener | | | | | | | |
| 65619 | 83 | STATIONARY | 无 | trigger(one-shot) | | | | | | | |
| 33171075 | 124 | POCKET | 无 | listener | | | | | | | |
| 33171083 | 125 | FLIGHT_DETECT | 无 | listener/trigger | | | | | | | |

注：表中权限/API 为 Phase 0A/P2.1 历史结论，最终以本机 SensorService 与本次采集
manifest 的注册结果为准；18 若出现 wakeup/non-wakeup 两条需分别记录。

## 5. 真机采集结果（2026-12-27，targetSdk 37，AR 已授权）

数据目录：`calib_out/sensor_collect/android35_targetSdk37_ar1/`
（设备 OnePlus PGZ110，Android 15/API 35，uid 10376；用户已完成 ① 及 5 个场景采集）。

- 5 个会话均正常：`stopReason=timer`，实际时长 60.2–60.4s，屏幕全程亮，
  `writeError=none`，无注册失败（连续 12 类全部注册成功；事件型按报告模式分别成功）。
- 连续 12 类每会话 3003–3054 条/类型（约 50Hz），总行数约 36.5k/会话。
  物理差异清晰：桌面静止 accel 合模量 sd≈0.009、gyro≈0.002；手持静止
  sd≈0.692/0.310；行走 1.223/1.067；拿起放下 1.912/0.782；口袋 1.948/2.180。
- 事件型传感器 13 个条目（12 type + 18 的 wakeup/non-wakeup 两条）：
  - 注册 API 结论：
    - `REPORTING_MODE_ONE_SHOT (2)`：17/23/65619 → `registerListener=false`，
      `requestTriggerSensor=true`，触发回调后 500ms 重新请求成功（rearm 全部成功）；
    - `REPORTING_MODE_SPECIAL_TRIGGER (3)`：18/65611/65617（及 18 wakeup）→
      `registerListener=true`，`requestTriggerSensor=false`，走普通 listener；
    - `REPORTING_MODE_ON_CHANGE (1)`：19/27/33171034/65618/33171075/33171083 →
      `registerListener=true`，不需要 trigger。
  - `getDefaultSensor(type)` 对 65617/65618/33171075/33171083 返回 null，但
    `getSensorList(TYPE_ALL)` 可见且可正常注册（target App 需按列表获取）。

### 5.1 各场景事件计数（listener/trigger）

| type | 名称 | 桌面静止 | 手持静止 | 行走 | 拿起放下 | 口袋循环 |
|---:|---|---:|---:|---:|---:|---:|
| 17 | significant(SIGNIFICANT_MOTION) | 0 | 0 | 2 | 0 | 0 |
| 18 | step_detect（每变体） | 0 | 2 | 48 | 21 | 9 |
| 19 | step_count | 1(缓存) | 1(缓存) | 27 | 1(缓存) | 1(缓存) |
| 23 | wake(WAKE_GESTURE) | 0 | 2 | 7 | 16 | 11 |
| 27 | dev_orient(DEVICE_ORIENTATION) | 1(缓存) | 5 | 3 | 23 | 34 |
| 65611 | pickup(PICKUP_DETECT) | 0 | 0 | 0 | 28 | 21 |
| 33171034 | pedo_minute(PEDO_MINUTE) | 2 | 2 | 2 | 2 | 2 |
| 65617 | elevator(ELEVATOR_DETECT) | 0 | 0 | 0 | 0 | 0 |
| 65618 | oplus_act_recog | 1(缓存) | 1(缓存) | 4 | 3 | 1(缓存) |
| 65619 | stationary | 5 | 0 | 0 | 0 | 0 |
| 33171075 | pocket(POCKET) | 1 | 1 | 1 | 1 | 9 |
| 33171083 | flight(FLIGHT_DETECT) | 0 | 0 | 0 | 0 | 0 |

### 5.2 值语义观测

- 17：trigger 值 `word0=1`；行走中触发 2 次，静止/拿起放下均不触发。
- 18：每次事件 `word0=1`；非 wakeup 与 wakeup 两变体收到同时间戳成对事件；
  行走 48 步（约 48 次/60s），手持静止也会被手部晃动触发 2 次，拿起/口袋会误触。
- 19：值为累计步数（单值）。注册瞬间会先收到一条旧缓存事件（时间戳可早于会话开始
  数十分钟至数小时，如 742941498360ns）；行走中按步递增（本次 9→42 的批量回调），
  同一时间戳/微秒级间隔成组到达；拿起/口袋场景仅收到缓存的 52。
- 23：trigger 值 `word0=1`；手持静止 2、行走 7、拿起 16、口袋 11，桌面静止 0；
  有运动/姿态变化即触发，one-shot 需每次重新 request。
- 27：on-change，值 0..4；结合 gravity 对照：4=水平朝上（桌面放置），
  0/1/2/3=不同朝向/倾斜（手持竖屏、横屏、口袋内翻转）；注册时回放一条旧缓存。
- 65611：App 收到 16 个 float，有效字段 `word0`（0/1 交替）+ `word1`（序号递增）；
  拿起-放下循环中每次循环产生一条 `0|seq` 与一条 `1|seq`（推测 0=拿起、1=放下，
  需结合更细时间对齐确认）；静态/行走不触发；口袋循环也交替产生。
- 65618：注册瞬间缓存事件 `[1,0,0,0,...]`；行走事件 `[1,1,0,1]`，拿起事件
  `[1,1,0,3]`；其余场景仅缓存事件；有效字段 word0..word3（word3 疑似活动类型码）。
- 33171034：每分钟边界一条；`word1` 为分钟序号（连续 642→650 UTC/开机分钟计数），
  `word0`/`word5` 在未走路时为 0，走路后变为 52 并保持（与 step_count=52 一致）；
  注册时会补发上一分钟缓存事件。
- 65619：trigger 值 `[1,-45,-2,0,2147483647,2147483647,0...]`（word4/5 为未初始化
  0x7fffffff）；桌面静止每约 10.8s 触发一次（5 次），手持静止/行走/拿起/口袋 0 次。
- 33171075：on-change；`word0=5`（口袋外/初始）与 `word0=0`（口袋内）交替，
  `word2` 为事件序号递增；其他场景仅注册时收到一条 `5|0|seq`。
- 65617/33171083：全部 5 个场景 0 事件（未模拟电梯/飞行），语义仍待专项采集或按
  “无事件状态”处理。

### 5.3 时间戳与缓存现象

- 会话中真实新事件的 `timestamp` 与 `received_boot_ns` 延迟约 4–25ms；但注册后
  首批事件可能是 HAL/框架缓存的旧事件，时间戳明显早于会话开始
  （如 19 的 742941498360ns、18/27/65618 的数十秒至数小时前事件）。
- `.htfgclip` 合成事件必须满足 timestamp > 对应 client 注册时刻、同类型单调不重复；
  初始缓存事件语义（是否保留/如何替换）需在 Step 3 ABI 与鉴权中明确。

### 5.4 用户范围决定（2026-12-27）

- “放入口袋-取出循环”仅用于验证口袋传感器与事件语义的测试采集；
  **正式使用不录入口袋循环片段**。Phase 2 正式素材以桌面静止、手持正常使用、
  行走、拿起-放下等日常场景为主；33171075 POCKET 可默认按“口袋外（App=5）”
  静态值处理，或仅在真实需要时另行评估。

## 6. 补测：targetSdk≤28 计步权限绕过（2026-12-27，已完成 ✅）

测试方法：临时把 `SensorDataCollect` 改成独立测试包
`applicationId=com.example.sensordatacollect.legacy28`、`targetSdk=28`、`minSdk=24`
（与原 targetSdk 37 / 原包名互不影响；已核对新包 `ACTIVITY_RECOGNITION granted=false`），
新增按钮 ⑧ 计步权限绕过自测：不申请 AR，注册 18（非 wakeup + wakeup）、19 与对照
33171034，采集 10s 真实行走。

数据：`calib_out/sensor_collect/android35_targetSdk37_ar1/permission_tests/step_bypass_20261227_045047_017.json`

结果（Android 15 / API 35，`targetSdkVersion=28`、`activityRecognition=false`）：

| type | sensor | registerListener | 10s 内新事件 | 值 | verdict |
|---:|---|---|---:|---|---|
| 18 | step_detect | true | 10 | 1.0 | accessible_without_ar |
| 18 | step_detect_wakeup | true | 10 | 1.0 | accessible_without_ar |
| 19 | step_count | true | 14（另有 1 条缓存 52） | 52→74 | accessible_without_ar |
| 33171034 | pedo_minute（对照） | false | 0 | - | blocked |

- 结论：本机 Android 15 上 AOSP pre-Q 兼容绕过成立——targetSdk≤28 的 App 即使
  `ACTIVITY_RECOGNITION` 未授权，也可正常注册并接收 `STEP_DETECTOR(18)` /
  `STEP_COUNTER(19)` 真实步事件；`PEDO_MINUTE(33171034)` 仍被 AR 权限拦截。
  logcat 同时显示 SensorService 对 18/19 激活硬件并分发事件，对 33171034 报
  `Tried enabling a sensor (pedo_minute) without holding android.permission.ACTIVITY_RECOGNITION`。
- 测试包配置已恢复为原值（`applicationId=com.example.sensordatacollect`、
  `targetSdk=37`），仅在 App 中保留 ⑧ 自测按钮供回归。
