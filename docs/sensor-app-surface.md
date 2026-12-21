# 传感器数据修改：App 层可见面与权限/低 targetSdk 重新论证（Phase 0A 重做）

日期：2026-12-22
设备：OnePlus PGZ110（OP5911），Android 15 / API 35，user build。
本文件是 Phase 0A 的**重新论证**。原先 `MyApplication/SensorProbeActivity.java`
及其 Manifest/layout/MainActivity 入口已全部删除；原先 `calib_out/sensor_probe/phase0a_analysis.md`
的结论作废（其中把 `SIGNIFICANT_MOTION` 误判为需要 `ACTIVITY_RECOGNITION`，并漏掉了
低 targetSdk 对 `STEP_DETECTOR/STEP_COUNTER` 的 AOSP 兼容性绕过）。`calib_out/sensor_probe/`
下的旧 JSON 仅保留作原始采样记录，不再作为权限/可访问性结论的依据。

系统 API 依据：Android API 参考（Sensor / SensorManager / Manifest.permission，经 Context7 查询）、
Android 官方指南（Sensors overview / Motion sensors）、AOSP `SensorService.cpp` /
`SensorEventConnection.cpp` 源码结论、以及本机 `adb shell dumpsys sensorservice` 的 SensorService 视图。
本机 App 层可见性仍需用重写后的测试 APK 真机复核（见 §7）。

---

## 0. 结论摘要

1. **App 可获取的运动/姿态类传感器不止 12 类。** 本机 App 层（`SensorManager.getSensorList(TYPE_ALL)`）
   在旧探针中看到 28 个条目、27 种 type；其中与“静止/运动”判定有关的，除了原先的 12 类核心
   惯性/姿态传感器，还至少包括：
   - `SIGNIFICANT_MOTION(17)`：**不需要任何权限**（旧探针误判为需要 `ACTIVITY_RECOGNITION`）；
   - `DEVICE_ORIENTATION(27)`、`WAKE_GESTURE(23)`（Java 公开常量里是 `@hide`，但作为传感器通过
     `getSensorList` 返回，App 可直接按 `Sensor` 对象注册）；
   - OPlus/MTK 私有零权限传感器：`pickup(65611)`、`oplus_act_recog(65618)`、
     `stationary(65619)`、`elevator_detect(65617)`、`flight_detect(33171083)`、`pocket(33171075)`。
   这些全部是 App 可见、零运行时权限、且语义直接或间接反映手机是否静止/被拿起/活动状态。
2. **`STEP_DETECTOR(18)` / `STEP_COUNTER(19)` 存在低 targetSdk 绕过：** AOSP
   `SensorService::canAccessSensor()` 与 `SensorEventConnection::noteOpIfRequired()` 对
   `targetSdkVersion > 0 && targetSdkVersion <= 28 (__ANDROID_API_P__)` 的 App，对
   `SENSOR_TYPE_STEP_COUNTER` 与 `SENSOR_TYPE_STEP_DETECTOR` **无条件放行**
   （不检查 `ACTIVITY_RECOGNITION`，也不检查 AppOp）。Android 15 只禁止安装 targetSdk < 24 的
   新 APK，因此 **targetSdk 24–28 的 App 在本机可正常安装，并可无弹窗读取计步/步测传感器**。
   旧结论“计步三件套一律需要运行时权限、可排除”不成立。
3. **`pedo_minute(33171034)` 需要 `ACTIVITY_RECOGNITION`**（本机 SensorService dump 明确
   `perm: android.permission.ACTIVITY_RECOGNITION`，旧探针按 type 猜成 `none` 是错的）。
   它不受 step 传感器 pre-Q 绕过（绕过只按 type 18/19 判断）；但若低 targetSdk App 通过
   `com.google.android.gms.permission.ACTIVITY_RECOGNITION` 旧权限路径获得
   `ACTIVITY_RECOGNITION`（官方文档的兼容说明，Android 13+ 的新装行为需真机验证），则可访问。
4. **`BODY_SENSORS` / 心率**：Android 15 禁止新装 targetSdk < 24 的 App，所以“targetSdk <= 22
   安装时授予 `BODY_SENSORS`”在本机正常安装路径上不可达；且本机没有心率传感器。
5. **`HIGH_SAMPLING_RATE_SENSORS` 是 normal 权限**，Manifest 声明即安装时授予，不弹窗，
   与 targetSdk 无关；不属于“需要用户同意”的权限。
6. **系统内部还有 9 个 App 不可见条目**（29 个 h/w 条目中的 `fp_display(65612)` 不在旧
   `getSensorList` 结果里，加上 8 个 AOSP 虚拟/调试传感器因 HAL 已有原生融合传感器而被
   标为 debug，`debug.sensors=0` 时不返回 App）。它们不属于普通 App 可读面，但不能在“全量清点”
   里漏掉；新探针需要把 SensorService dump 与 `getSensorList/getDefaultSensor/getDynamicSensorList`
   的差异如实记录。
7. 因此，“只改 12 类核心传感器”仍不足以覆盖本机 App 可见的全部运动判定面；至少还要把
   **17 以及 8 个零权限私有/隐藏标准 type** 纳入 Phase 0B 事件流核对与覆盖/残余判定。
   18/19（可能还有 33171034）是否必须覆盖，取决于目标 App 的 `targetSdkVersion`。

---

## 1. App 层获取传感器数据的完整路径与可见性规则

### 1.1 列表 API

| API | 返回内容 | 权限/可见性说明 |
|---|---|---|
| `SensorManager.getSensorList(int type)` | 指定 type，或 `Sensor.TYPE_ALL(-1)` 返回所有 user 可见传感器 | AOSP `SensorService::getSensorList()` 从 `SensorList::getUserSensors()`（`debug.sensors=0` 时）返回；`getUserSensors()` 过滤 `isForDebug=true` 的条目和 dynamic 条目。**不按 requiredPermission 过滤**：需要权限的传感器仍会出现在列表里（只是注册/收事件被 `canAccessSensor` 拦截）。Java 层再按 type 过滤，不额外过滤权限。 |
| `SensorManager.getDefaultSensor(int type[, boolean wakeUp])` | 该 type 的一个默认传感器，没有则 null | 官方文档写明：若应用没有所需权限，返回 null。实现上从完整列表中按 type 选；需要权限的传感器在无权限时应按 null 处理（新探针要对每个 type 分开记录 `getSensorList` 与 `getDefaultSensor` 的差异）。 |
| `SensorManager.getDynamicSensorList(int type)` | 动态接入传感器（蓝牙/外接等），可为 `TYPE_ALL` | 只返回 `isDynamicSensor()` 且 `canAccessSensor()` 通过的条目；本机旧清单未见动态传感器，新探针要复核。 |
| NDK `ASensorManager_getSensorList()` | 同一个 SensorService 的 user 列表 | 不是绕过通道；隐藏/调试传感器同样不可见。 |

可见性规则的关键点：

- **隐藏（debug）传感器**：AOSP `SensorList` 以 `isForDebug` 区分 `getUserSensors()` 与
  `getUserDebugSensors()`；`SensorService::getSensorList()` 读取系统属性 `debug.sensors`
  （默认 `"0"`），非 0 时才返回 debug 列表。普通 App 不能修改系统属性，本机为 user build、
  `debug.sensors` 为空（0）。
- **AOSP 虚拟/融合调试传感器**：AOSP 会在 HAL 未提供某些融合传感器时用软件补齐
  （Gravity/LinearAcceleration/GameRotationVector/GeoMagRotationVector 等）。若 HAL 已经提供
  同名融合传感器，AOSP 版本以 `isDebug=true`（或 virtual debug）注册，不进入 user 列表。
  本机的 MTK HAL 已经提供全部 6 类融合传感器，所以 `dumpsys sensorservice` 中那 8 个 `AOSP`
  条目不会被 `getSensorList` 返回（旧探针 28 条目结果与此吻合）。
- **OEM 额外隐藏**：`fp_display(65612)` 出现在 SensorService dump 的 h/w 列表，但不在旧
  `getSensorList(TYPE_ALL)` 的 28 条里。AOSP 上游没有 `SENSOR_FLAG_HIDDEN` 位，最可能是
  OPlus 在 HAL/framework 侧把它放进隐藏/调试列表或做了 OEM 过滤。它是指纹/显示相关传感器，
  不是运动判定源；新探针仍需记录“SensorService 有、App 列表没有”的差集，避免遗漏。
- **权限门在注册/使能时生效**：AOSP `SensorService::canAccessSensor()` 在 `enable()`、
  `configureDataInjection()`、`flush()` 等操作上检查 `requiredPermission` 与 `requiredAppOp`；
  `getSensorList()` 本身不隐藏需要权限的传感器（这是 AOSP 有意行为：列表可见，数据不可得）。
- **不能假设“列表里没有 = 不存在”**：第三方 App 只能通过上述公开/隐藏 API 访问，但
  `SensorService` 的完整列表还可能包含 debug 传感器、OEM 内部传感器（如 `fp_display`）。
  因此新探针要同时采集 `getSensorList(TYPE_ALL)`、逐 type `getDefaultSensor`、
  `getDynamicSensorList(TYPE_ALL)`，并用 `adb shell dumpsys sensorservice` 做交叉核对。

### 1.2 注册与事件通路

| 通路 | API | 适用 | 备注 |
|---|---|---|---|
| 常规监听 | `registerListener(SensorEventListener, Sensor, samplingPeriodUs[, maxReportLatencyUs][, Handler])` | continuous / on-change / special-trigger 传感器 | 返回 `false` 可能表示权限不足、不可用、或注册方式不匹配（如 one-shot trigger 传感器）。**必须同时区分返回值和权限状态**。 |
| 触发器监听 | `requestTriggerSensor(TriggerEventListener, Sensor)` | one-shot trigger 传感器（如 `TYPE_SIGNIFICANT_MOTION`；本机的 `wake`、`stationary` 也是 one-shot） | 官方文档明确：one-shot trigger 传感器不要用 `registerListener`，用 `requestTriggerSensor`。旧探针把 `wake` / `stationary` 的 `registerListener=false` 误当成不可用/权限问题，属于方法用错。 |
| 批量/刷新 | `registerListener(..., maxReportLatencyUs)` / `flush(SensorEventListener)` | 支持 FIFO/batching 的传感器 | 改写内核事件时保持时间戳/条数/采样率/批处理行为不变；`onFlushCompleted` 用 `SensorEventListener2`。 |
| DirectChannel | `isDirectChannelTypeSupported()` / `createDirectChannel()` | 支持 `HARDWARE_BUFFER`/`MEMORY_FILE` 的传感器 | 旧探针 28 条全部为 false；若任一运动传感器支持直连，会绕过 `/dev/hf_manager` 读取路径。新探针必须重新对当前 28+ 条目全部检查。 |
| 数学派生 | `SensorManager.getRotationMatrix()` / `getOrientation()` / `getQuaternionFromVector()` 等 | 由 accel/mag/rotation vector 计算 | 不是独立传感器，但其输出同样会暴露原始数据是否自洽（例如 accel+mag 推出来的姿态与 rotation vector 不一致）。 |

### 1.3 本机 `SensorDirectChannel`

旧探针的 28 个 App 可见条目 `directChannelHardwareBuffer=false`、`directChannelMemoryFile=false`。
该结论对新探针仍是必测项；若仍全为 false，则不存在 App 可通过直连通道绕过 `/dev/hf_manager`
`read()` 的公开路径。

---

## 2. 本机传感器全量清单（SensorService 视图，2026-12-22 dumpsys）

`adb shell dumpsys sensorservice` 显示：

- `Total 29 h/w sensors, 29 running`；
- `Sensor List` 共 **37** 个条目 = 29 个 h/w/平台注册条目 + 8 个 AOSP 虚拟/调试条目；
- 旧 `SensorManager.getSensorList(TYPE_ALL)` 返回 **28** 个条目（27 种 type，因为
  `STEP_DETECTOR` 有 non-wakeup 和 wakeup 两条）。差集 = `fp_display(65612)` + 8 个 AOSP 虚拟条目。

### 2.1 29 个 h/w 传感器（SensorService dump 原文权限）

`perm: n/a` 表示 HAL 未声明 `requiredPermission`，SensorService 的 `canAccessSensor()` 第一步
（`requiredPermission` 为空）直接返回 true；`perm: android.permission.ACTIVITY_RECOGNITION`
表示必须持有该权限（除非命中 §3 的 pre-Q 特殊分支）。报告模式来自 dump 的
`continuous/on-change/special-trigger/one-shot` 及 wakeUp 标记。

| # | type | 名称 / stringType | 报告模式 | wakeUp | SensorService 权限 | 旧探针是否在 28 条中 | 运动/静止判定相关性 |
|---:|---:|---|---|---|---|---|---|
| 1 | 1 | `bmi220 acc` / `android.sensor.accelerometer` | continuous | 否 | n/a | 是 | **核心**：三轴加速度，含重力 |
| 2 | 2 | `akm09918 mag` / `android.sensor.magnetic_field` | continuous | 否 | n/a | 是 | **核心**：地磁/指南针 |
| 3 | 3 | `orientation` / `android.sensor.orientation` | continuous | 否 | n/a | 是 | **核心**：姿态角（度；deprecated 但仍可读） |
| 4 | 4 | `bmi220 gyro` / `android.sensor.gyroscope` | continuous | 否 | n/a | 是 | **核心**：角速度 |
| 5 | 5 | `mn78911 als` / `android.sensor.light` | on-change | 否 | n/a | 是 | 环境光；非惯性运动，但可被手/遮挡变化影响 |
| 8 | 8 | `mn78911 ps` / `android.sensor.proximity` | on-change | 是 | n/a | 是 | 接近/遮挡；可作辅助（口袋/贴耳/手靠近），不是设备平移/旋转的直接量 |
| 9 | 9 | `gravity` / `android.sensor.gravity` | continuous | 否 | n/a | 是 | **核心**：重力分量/静态姿态 |
| 10 | 10 | `linear_acc` / `android.sensor.linear_acceleration` | continuous | 否 | n/a | 是 | **核心**：去重力线加速度 |
| 11 | 11 | `rot_vec` / `android.sensor.rotation_vector` | continuous | 否 | n/a | 是 | **核心**：姿态（四元数/旋转矢量） |
| 14 | 14 | `uncali_mag` / `android.sensor.magnetic_field_uncalibrated` | continuous | 否 | n/a | 是 | **核心**：磁力计未校准（xyz+bias） |
| 15 | 15 | `game_rotvec` / `android.sensor.game_rotation_vector` | continuous | 否 | n/a | 是 | **核心**：去磁姿态 |
| 16 | 16 | `uncali_gyro` / `android.sensor.gyroscope_uncalibrated` | continuous | 否 | n/a | 是 | **核心**：陀螺未校准（xyz+bias） |
| 17 | 17 | `significant` / `android.sensor.significant_motion` | one-shot | 是 | **n/a（零权限）** | 是 | **运动判定**：显著运动触发器；旧探针误判为需 ACTIVITY_RECOGNITION |
| 18 | 18 | `step_detect` / `android.sensor.step_detector` | special-trigger | 否 | `ACTIVITY_RECOGNITION` | 是 | **运动判定**：每步事件；targetSdk<=28 有 pre-Q 绕过（§3） |
| 19 | 19 | `step_count` / `android.sensor.step_counter` | on-change | 否 | `ACTIVITY_RECOGNITION` | 是 | **运动判定**：累计步数；同上绕过 |
| 20 | 20 | `geo_rotvec` / `android.sensor.geomagnetic_rotation_vector` | continuous | 否 | n/a | 是 | **核心**：地磁旋转矢量 |
| 23 | 23 | `wake` / `android.sensor.wake_gesture` | one-shot | 是 | n/a | 是 | **运动判定**：唤醒手势触发器（隐藏标准 type，非公开 Java 常量）；旧探针 registerListener=false 应用 requestTriggerSensor 复测 |
| 27 | 27 | `dev_orient` / `android.sensor.device_orientation` | on-change | 否 | n/a | 是 | **姿态/运动**：设备方向 0–3（隐藏标准 type `@UnsupportedAppUsage`；App 可经列表拿到） |
| 35 | 35 | `uncali_acc` / `android.sensor.accelerometer_uncalibrated` | continuous | 否 | n/a | 是 | **核心**：加速度未校准（xyz+bias） |
| 65611 | 65611 | `pickup` / `android.sensor.pickup_detect` | special-trigger | 是 | n/a | 是 | **运动/姿态**：拿起检测，旧探针晃动段有事件 |
| 65612 | 65612 | `fp_display` / `android.sensor.fp_display` | on-change | 是 | n/a | **否** | 指纹/显示相关；非运动判定。旧 getSensorList 未返回，属隐藏/OEM 过滤条目 |
| 65614 | 65614 | `lux_aod` / `android.sensor.lux_aod` | on-change | 是 | n/a | 是 | 息屏显示环境光；非惯性运动 |
| 33171034 | 33171034 | `pedo_minute` / `qti.sensor.pedometer_minute` | on-change | 是 | **`ACTIVITY_RECOGNITION`** | 是（但旧代码按 type 误标 none） | **运动判定**：分钟级计步；需 ACTIVITY_RECOGNITION（pre-Q bypass 不覆盖此 type） |
| 65617 | 65617 | `elevator_detect` / `android.sensor.elevator_detect` | special-trigger | 是 | n/a | 是 | **运动判定**：电梯运动检测（旧采样 0 事件；可能需 trigger/特定动作） |
| 65618 | 65618 | `oplus_act_recog` / `android.sensor.oplus_activity_recognition` | on-change | 是 | n/a | 是 | **运动/活动判定**：OPlus 活动识别状态（旧采样静止/晃动各 1 条） |
| 65619 | 65619 | `stationary` / `android.sensor.oplus_station_detect` | one-shot | 否 | n/a | 是 | **静止判定**：OPlus 静止检测；旧 probe registerListener=false 应用 requestTriggerSensor 复测 |
| 33171075 | 33171075 | `pocket` / `android.sensor.pocket` | on-change | 是 | n/a | 是 | 口袋状态；姿态/环境辅助（旧采样各 1 条） |
| 33171083 | 33171083 | `flight_detect` / `qti.sensor.flight_detect` | on-change | 是 | n/a | 是 | **运动判定**：飞行/运输状态（旧晃动段有 1 条事件） |
| 18 | 18 | `step_detect_wakeup` / `android.sensor.step_detector` | special-trigger | 是 | `ACTIVITY_RECOGNITION` | 是 | **运动判定**：唤醒版步测；与 type 18 同受 pre-Q 绕过 |

> 说明：`SensorService` dump 里 type 是十进制/十六进制 handle 列表；`#` 只是行号，不是 handle。
> 上表“旧探针是否在 28 条中”来自旧 `sensor_list.json`，仅用于说明差集；新探针会重新生成权威清单。

### 2.2 8 个 AOSP 虚拟/调试条目（`dumpsys sensorservice` 可见，旧 `getSensorList` 不可见）

| handle | 名称 | type | 说明 |
|---|---|---|---|
| 0x5f636779 | Corrected Gyroscope Sensor | 4 (gyroscope) | AOSP 虚拟；本机已有 bmi220 gyro，按 debug 隐藏 |
| 0x5f676172 | Game Rotation Vector Sensor | 15 | AOSP 虚拟；本机已有 game_rotvec，按 debug 隐藏 |
| 0x5f676273 | Gyroscope Bias (debug) | 1 (accelerometer) | AOSP 内部 debug 传感器（type 标成 accelerator 是 AOSP 历史实现）；不面向 App |
| 0x5f67656f | GeoMag Rotation Vector Sensor | 20 | AOSP 虚拟；本机已有 geo_rotvec |
| 0x5f677276 | Gravity Sensor | 9 | AOSP 虚拟；本机已有 gravity |
| 0x5f6c696e | Linear Acceleration Sensor | 10 | AOSP 虚拟；本机已有 linear_acc |
| 0x5f726f76 | Rotation Vector Sensor | 11 | AOSP 虚拟；本机已有 rot_vec |
| 0x5f797072 | Orientation Sensor | 3 | AOSP 虚拟；本机已有 orientation |

AOSP `SensorService` 在 `debug.sensors` 非 0 时才返回 `getUserDebugSensors()`；本机为 user build，
`debug.sensors` 为空（默认 0），第三方 App 不能修改该属性。普通 App 不可见、也不应把它们当作
可读传感器；但新探针/Phase 0B 需要记录 `dumpsys` 与 App 列表差集，避免误把 debug 传感器当成
“App 可读”。

---

## 3. 标准 Android 传感器 type 全量清点（不遗漏）

下表覆盖 Android API 35 公开 `android.hardware.Sensor` 常量 + 原生/HAL 中存在但 Java 标记
`@hide`/`@SystemApi`/内部使用的历史 type。标“本机”表示 2026-12-22 SensorService dump 是否出现；
标“旧 App 列表”表示旧 `sensor_list.json` 是否出现。

### 3.1 公开常量

| type | 常量 | 本机存在？ | 旧 App 列表 | 类别/运动判定 | 权限（API 35，本机实测/HAL） |
|---:|---|---|---|---|---|
| -1 | `TYPE_ALL` | 元常量 | — | 枚举全部 | — |
| 1 | `TYPE_ACCELEROMETER` | 是 (`bmi220 acc`) | 是 | **核心运动** | 无 |
| 2 | `TYPE_MAGNETIC_FIELD` | 是 (`akm09918 mag`) | 是 | **核心姿态/指南针** | 无 |
| 3 | `TYPE_ORIENTATION`（已 deprecated） | 是 (`orientation`) | 是 | **核心姿态** | 无 |
| 4 | `TYPE_GYROSCOPE` | 是 (`bmi220 gyro`) | 是 | **核心旋转** | 无 |
| 5 | `TYPE_LIGHT` | 是 (`mn78911 als`) | 是 | 环境（辅助，非惯性运动） | 无 |
| 6 | `TYPE_PRESSURE` | 否 | — | 环境/高度（可辅助电梯/楼层，非直接运动） | 若存在通常无 |
| 7 | `TYPE_TEMPERATURE`（已 deprecated） | 否 | — | 环境 | 若存在通常无 |
| 8 | `TYPE_PROXIMITY` | 是 (`mn78911 ps`) | 是 | 接近/遮挡（辅助，非设备运动） | 无 |
| 9 | `TYPE_GRAVITY` | 是 (`gravity`) | 是 | **核心静态姿态/重力** | 无 |
| 10 | `TYPE_LINEAR_ACCELERATION` | 是 (`linear_acc`) | 是 | **核心线加速度** | 无 |
| 11 | `TYPE_ROTATION_VECTOR` | 是 (`rot_vec`) | 是 | **核心姿态** | 无 |
| 12 | `TYPE_RELATIVE_HUMIDITY` | 否 | — | 环境 | 若存在通常无 |
| 13 | `TYPE_AMBIENT_TEMPERATURE` | 否 | — | 环境 | 若存在通常无 |
| 14 | `TYPE_MAGNETIC_FIELD_UNCALIBRATED` | 是 (`uncali_mag`) | 是 | **核心磁力计未校准** | 无 |
| 15 | `TYPE_GAME_ROTATION_VECTOR` | 是 (`game_rotvec`) | 是 | **核心去磁姿态** | 无 |
| 16 | `TYPE_GYROSCOPE_UNCALIBRATED` | 是 (`uncali_gyro`) | 是 | **核心陀螺未校准** | 无 |
| 17 | `TYPE_SIGNIFICANT_MOTION` | 是 (`significant`) | 是 | **运动触发（one-shot）** | **无**（AOSP 文档/源码无 ACTIVITY_RECOGNITION） |
| 18 | `TYPE_STEP_DETECTOR` | 是，两条 (`step_detect`, `step_detect_wakeup`) | 是 | **步态运动** | 声明 `ACTIVITY_RECOGNITION`；**targetSdk<=28 绕过**（§4.2） |
| 19 | `TYPE_STEP_COUNTER` | 是 (`step_count`) | 是 | **步数运动** | 声明 `ACTIVITY_RECOGNITION`；**targetSdk<=28 绕过**（§4.2） |
| 20 | `TYPE_GEOMAGNETIC_ROTATION_VECTOR` | 是 (`geo_rotvec`) | 是 | **核心地磁姿态** | 无 |
| 21 | `TYPE_HEART_RATE` | 否 | — | 体征（不是运动/静止直接量） | `BODY_SENSORS`（API<36）/ `health.READ_HEART_RATE`（API>=36）；本机无 |
| 28 | `TYPE_POSE_6DOF` | 否 | — | 6DOF 位姿（运动/平移） | 若存在由 HAL 定；本机无 |
| 29 | `TYPE_STATIONARY_DETECT` | 否 | — | **静止检测**（one-shot） | AOSP 原生 Sensor.cpp 未给它设置 requiredPermission；文档按上下文可能写 ACTIVITY_RECOGNITION；本机无 |
| 30 | `TYPE_MOTION_DETECT` | 否 | — | **运动检测**（one-shot） | 同上，需按实际 HAL；本机无 |
| 31 | `TYPE_HEART_BEAT` | 否 | — | 体征 | 若存在通常 BODY_SENSORS；本机无 |
| 34 | `TYPE_LOW_LATENCY_OFFBODY_DETECT` | 否 | — | 佩戴状态（非手机运动） | 若存在通常 BODY_SENSORS；本机无 |
| 35 | `TYPE_ACCELEROMETER_UNCALIBRATED` | 是 (`uncali_acc`) | 是 | **核心加速度未校准** | 无 |
| 36 | `TYPE_HINGE_ANGLE` | 否 | — | 折叠角度（仅折叠屏；姿态） | 若存在通常无；本机无 |
| 37 | `TYPE_HEAD_TRACKER` | 否 | — | 头显姿态；系统限制（通常仅 system/audio UID） | 本机无 |
| 38 | `TYPE_ACCELEROMETER_LIMITED_AXES` | 否 | — | 受限轴加速度（设备支持轴子集；运动） | 若存在通常无；本机无 |
| 39 | `TYPE_GYROSCOPE_LIMITED_AXES` | 否 | — | 受限轴陀螺（运动） | 若存在通常无；本机无 |
| 40 | `TYPE_ACCELEROMETER_LIMITED_AXES_UNCALIBRATED` | 否 | — | 受限轴加速度未校准 | 若存在通常无；本机无 |
| 41 | `TYPE_GYROSCOPE_LIMITED_AXES_UNCALIBRATED` | 否 | — | 受限轴陀螺未校准 | 若存在通常无；本机无 |
| 42 | `TYPE_HEADING` | 否 | — | 航向（姿态/指南针类） | 若存在通常无；本机无 |
| 65536 | `TYPE_DEVICE_PRIVATE_BASE` | 元常量 | — | 厂商 type 起始值（所有 >= 65536 为厂商私有） | — |

> 注意：`TYPE_STATIONARY_DETECT` / `TYPE_MOTION_DETECT` 的官方 API 参考在部分抓取片段中把
> `ACTIVITY_RECOGNITION` 句子排到了相邻成员之后；AOSP `Sensor.cpp` 的 switch 只给
> `STEP_COUNTER/STEP_DETECTOR` 设置 `SENSOR_PERMISSION_ACTIVITY_RECOGNITION`。若未来设备
> 出现这两类传感器，必须读该设备 `dumpsys sensorservice` 的 `perm:` 字段并用新探针实测，不能
> 靠文档上下文猜。

### 3.2 原生/HAL 存在但 Java 公开 API 不完整的 type

| type | 常量（HAL/sensors-base.h） | 本机存在？ | 旧 App 列表 | 运动判定 | 权限/说明 |
|---:|---|---|---|---|---|
| 22 | `SENSOR_TYPE_TILT_DETECTOR`（已废弃） | 否 | — | 倾斜**运动/姿态** | Java 公开常量不再提供；本机无 |
| 23 | `SENSOR_TYPE_WAKE_GESTURE` | 是 (`wake`) | 是 | **唤醒手势（运动触发）** | n/a（零权限）；`@hide`/旧 API；one-shot 应走 `requestTriggerSensor` |
| 24 | `SENSOR_TYPE_GLANCE_GESTURE` | 否 | — | 瞥视手势（姿态/动作） | 系统/隐藏；本机无 |
| 25 | `SENSOR_TYPE_PICK_UP_GESTURE` | 否 | — | 拿起手势（运动） | 系统/隐藏；本机无；本机 OPlus 另有 `pickup(65611)` |
| 26 | `SENSOR_TYPE_WRIST_TILT_GESTURE` | 否 | — | 手腕倾斜（穿戴） | 系统/隐藏；本机无 |
| 27 | `SENSOR_TYPE_DEVICE_ORIENTATION` | 是 (`dev_orient`) | 是 | **握持方向/姿态** | n/a（零权限）；`@hide` + `@UnsupportedAppUsage`，但 `getSensorList` 会返回，App 可读 |
| 32 | `SENSOR_TYPE_DYNAMIC_SENSOR_META` | 否（非数据源） | — | 动态传感器管理元事件 | meta，不是运动数据 |
| 33 | `SENSOR_TYPE_ADDITIONAL_INFO` | 否（非数据源） | — | 附加信息多帧 | 不绑定 App 传感器，不对外暴露 |

### 3.3 本机厂商私有 type（>= 65536）

| type | stringType | 类别 | SensorService 权限 | 运动/静止相关性 | 说明 |
|---:|---|---|---|---|---|
| 65611 | `android.sensor.pickup_detect` | 拿起检测 | n/a | **高**：拿起即运动/姿态变化 | 旧探针静止 0 条、晃动 18 条；需新探针确认 trigger 语义 |
| 65612 | `android.sensor.fp_display` | 指纹/显示 | n/a | 低（非运动） | 隐藏/未进旧 App 列表；仅 dump 可见 |
| 65614 | `android.sensor.lux_aod` | AOD 环境光 | n/a | 环境（非惯性运动） | — |
| 65617 | `android.sensor.elevator_detect` | 电梯检测 | n/a | **高**：电梯运动 | special-trigger + wakeUp；旧采样 0 事件，需 trigger 方式复测 |
| 65618 | `android.sensor.oplus_activity_recognition` | 活动识别 | n/a | **很高**：直接活动状态 | 旧采样静止/晃动各 1 条；需确认值语义 |
| 65619 | `android.sensor.oplus_station_detect` | 静止检测 | n/a | **很高**：直接静止状态 | one-shot non-wakeup；旧 `registerListener=false`，需 `requestTriggerSensor` 复测 |
| 33171034 | `qti.sensor.pedometer_minute` | 分钟计步 | **`ACTIVITY_RECOGNITION`** | **高**：步态/运动 | 旧代码误标 none；需权限（或低 targetSdk 下额外确认权限授予路径） |
| 33171075 | `android.sensor.pocket` | 口袋状态 | n/a | 中：姿态/遮挡 | 旧采样各 1 条 |
| 33171083 | `qti.sensor.flight_detect` | 飞行检测 | n/a | **高**：运输/运动状态 | 旧晃动段 1 条 |

其他本机非运动传感器：`mn78911 als(5)`、`mn78911 ps(8)`、`lux_aod(65614)`；`fp_display(65612)`
不作为运动判定源。

---

## 4. 权限与 targetSdkVersion 兼容性（重点）

### 4.1 权限类型与 `targetSdkVersion` 基本规则（API 参考/指南）

- `ACTIVITY_RECOGNITION`：API 29（Android 10）新增，protection level = **dangerous**。
  官方文档与 Android 10 隐私变更说明：
  - targetSdk >= 29 的 App：必须在 Manifest 声明并在运行时请求；用户未授予时读取
    `STEP_DETECTOR` / `STEP_COUNTER`（以及任何 `requiredPermission=ACTIVITY_RECOGNITION`
    的厂商传感器如 `pedo_minute`）会被拒绝。
  - targetSdk <= 28 的旧 App：官方文档（Android 10 security enhancements / privacy changes）
    说明在 `Manifest` 包含旧 GMS 权限 `com.google.android.gms.permission.ACTIVITY_RECOGNITION`
    且**不包含**平台权限 `android.permission.ACTIVITY_RECOGNITION` 时，系统会在安装/升级时
    自动授予 `android.permission.ACTIVITY_RECOGNITION`（可被用户撤销）。
    AOSP 后续（Android 13 时代）移除了“从 pre-Q 升级时自动授予”的特殊兼容分支，但
    split-permission 配置与官方兼容文档仍在；**新装 targetSdk<=28 APK 在 Android 15 上的
    实际授予状态必须真机验证**（见 §7）。
- `BODY_SENSORS`：API 20 引入，protection level = **dangerous**。API 23 起为运行时权限；
  只有 targetSdk <= 22 的 App 才会按旧安装模型在安装时授予（实际上 Android 15 禁止新装
  targetSdk < 24 的 APK，故正常安装不可达）。Android 16/API 36 起心率改用
  `android.permission.health.READ_HEART_RATE`（本机 Android 15 不涉及）。本机没有
  `HEART_RATE`/`HEART_BEAT` 传感器。
- `HIGH_SAMPLING_RATE_SENSORS`：API 31 新增，protection level = **normal**；Manifest 声明即
  安装时授予，**不弹运行时窗口**；只影响大于 200Hz 的 `registerListener`（或直接通道
  `RATE_NORMAL` 以上），不声明时高频请求会 `SecurityException`/被限速。非“需要用户同意”的
  权限，且本机 GAME 档约 50Hz 不依赖它。
- `SIGNIFICANT_MOTION`：官方 `Sensor` 参考与 AOSP `Sensor.cpp` 均未设置权限/AppOp；本机
  SensorService dump 为 `perm: n/a`。不是 ACTIVITY_RECOGNITION 管辖。
- `TYPE_HEART_RATE` 同理受 `BODY_SENSORS`（<36）管辖；本机无。
- `TYPE_HEAD_TRACKER` 在 AOSP 中被限制给 system/audio server UID（`mHtRestricted`），普通
  App 即使设备有也不可用；本机无。

### 4.2 AOSP SensorService 的 pre-Q 绕过（关键）

AOSP `frameworks/native/services/sensorservice/SensorService.cpp` 当前（含 Android 15）
`canAccessSensor()` 的逻辑：

```cpp
if (sensor.getRequiredPermission().length() <= 0) return true;

const int32_t opCode = sensor.getRequiredAppOp();
int targetSdkVersion = getTargetSdkVersion(opPackageName);
bool canAccess = false;
if (targetSdkVersion > 0 && targetSdkVersion <= __ANDROID_API_P__ /* 28 */ &&
        (sensor.getType() == SENSOR_TYPE_STEP_COUNTER ||
         sensor.getType() == SENSOR_TYPE_STEP_DETECTOR)) {
    // Allow access to step sensors if the application targets pre-Q ...
    canAccess = true;
} else if (hasPermissionForSensor(sensor)) {
    if (opCode >= 0) {
        const int32_t appOpMode = sAppOpsManager.checkOp(opCode, getCallingUid(), opPackageName);
        canAccess = (appOpMode == AppOpsManager::MODE_ALLOWED);
    } else {
        canAccess = true;
    }
}
return canAccess;
```

并且 `SensorEventConnection::noteOpIfRequired()` 也有同一目标 SDK 绕过（`mTargetSdk <= 28`
时 step counter/detector 的 `noteOp` 直接 `success = true`）。

结论：

- **targetSdk 24–28 的 App（Android 15 允许安装的最小是 24）在本机可无任何权限读取
  `STEP_DETECTOR`（两条，type 18）与 `STEP_COUNTER`（19）**，无需 Manifest 声明
  `ACTIVITY_RECOGNITION`，也不会弹窗。这是 AOSP 代码级行为，不是第三方博客推测。
- 该绕过**只按 type 18/19 判断**，不覆盖 `pedo_minute(33171034)`；`pedo_minute` 仍需要
  `ACTIVITY_RECOGNITION` 已被授予（若低 targetSdk App 通过 §4.1 的 GMS 旧权限路径自动获得
  该权限，则也可能可读；需真机验证）。
- 该绕过同样适用于 `getSensorList()`/注册/事件投递链；不会把 step 传感器隐藏。旧探针
  targetSdk 为 35 且未授权，所以 step_detect/step_count 显示 `permission_not_granted`；
  这不能代表 targetSdk<=28 的 App。
- Android 14 将最低安装 targetSdk 提高到 23，Android 15 提高到 24；因此本机（Android 15）
  可正常安装的“旧 targetSdk”范围是 **24–28**。targetSdk <= 22（`BODY_SENSORS` 安装时自动
  授予所需）无法正常安装；Android 15 升级前已装应用 targetSdk<24 会保留安装，但正常新装
  /目标 App 场景可忽略（可用 `adb install --bypass-low-target-sdk-block` 测试例外，但那是
  调试开关，不是普通安装路径）。

### 4.3 对“排除需运行时权限传感器”结论的修订

| 传感器 | 旧结论 | 修订后（本机 Android 15） |
|---|---|---|
| `STEP_DETECTOR(18)`、`STEP_COUNTER(19)` | 需要 ACTIVITY_RECOGNITION，排除 | **不能绝对排除**：targetSdk>=29 需运行时权限；**targetSdk 24–28 无权限可读**（AOSP pre-Q 绕过）。是否覆盖取决于目标 App 的 targetSdkVersion。 |
| `SIGNIFICANT_MOTION(17)` | 被旧探针误标为需要 ACTIVITY_RECOGNITION，跳过 | **零权限可读**（one-shot，需用 `requestTriggerSensor`）；必须纳入运动判定目标/覆盖评估。 |
| `pedo_minute(33171034)` | 旧探针标为 none，registerListener=false | **需要 ACTIVITY_RECOGNITION**（HAL requiredPermission）；targetSdk>=29 排除；低 targetSdk 下需核实是否存在旧权限自动授予路径。 |
| `HEART_RATE(21)` / `HEART_BEAT(31)` | 需 BODY_SENSORS，排除 | 本机无心率传感器；且 Android 15 阻止新装 targetSdk<=22，正常无法靠 targetSdk 获得安装时授予。 |
| `WAKE_GESTURE(23)`、`stationary(65619)` | 旧探针 registerListener=false 当成不可用 | 两者是 one-shot trigger 传感器，应用 `requestTriggerSensor` 测试；SensorService 权限均为 n/a，**可能零权限可读**。 |
| 其他 `perm: n/a` 私有传感器（pickup/act_recog/dev_orient/elevator/flight/pocket） | 已列为观察项 | 零运行时权限；直接/间接反映运动或姿态，应纳入目标/残余清单。 |

### 4.4 非传感器但可交叉判断运动的 App 通道（范围外登记）

- Google Play Services Activity Recognition API（`ActivityRecognitionClient`）：依赖
  `ACTIVITY_RECOGNITION`（旧版用 `com.google.android.gms.permission.ACTIVITY_RECOGNITION`），
  返回 STILL/WALKING 等活动状态；不是 `SensorManager` 传感器，但可作为交叉验证。
- `LocationManager`（GPS/网络位置与速度）、Wi‑Fi/蓝牙扫描等：需要各自运行时权限，且属于
  位置/网络观测，不由传感器内核读钩子控制；将真实静止伪装成运动时，这些通道会出现
  “传感器说在动、定位不动”的矛盾。本轮传感器修改计划应把它们登记为**残余暴露面**，不作为
  本钩子覆盖目标。
- 系统内部消费者（`WindowOrientationListener`、`FaceDownDetector`、OPlus 场景服务等）会
  读取改后数据；旧 `dumpsys sensorservice` 可见系统连接使用 accel、dev_orient、
  oplus_act_recog 等。这是全局生效的预期副作用，不是第三方 App 旁路。

---

## 5. 运动/静止判定目标传感器集合（修订版）

### 5.1 A 组：零权限且必读的核心连续/融合量（12 类）

`ACCELEROMETER(1)`、`ACCELEROMETER_UNCALIBRATED(35)`、`GYROSCOPE(4)`、
`GYROSCOPE_UNCALIBRATED(16)`、`MAGNETIC_FIELD(2)`、`MAGNETIC_FIELD_UNCALIBRATED(14)`、
`GRAVITY(9)`、`LINEAR_ACCELERATION(10)`、`ROTATION_VECTOR(11)`、`GAME_ROTATION_VECTOR(15)`、
`GEOMAGNETIC_ROTATION_VECTOR(20)`、`ORIENTATION(3)`。

- 全部 `perm: n/a`，零运行时权限、App 普通 `registerListener` 即可读取。
- 同一物理姿态/运动状态可以生成一致的一组输出；3 个原始源（accel/gyro/mag）+ 3 个未校准
  副本 + 6 个派生量。
- 不改其中任何一类，都会与其余类产生矛盾（例如静止重力/线性加速度为 0、姿态不变、未校准
  副本仍是真实静止值），因此 12 类全部需要覆盖。

### 5.2 B 组：零权限的运动/活动/姿态离散传感器（必须 Phase 0B 核对，可能需覆盖）

| type | 名称 | 访问方式（待新探针确认） | 为什么与运动判定有关 |
|---:|---|---|---|
| 17 | `SIGNIFICANT_MOTION` | `requestTriggerSensor(TriggerEventListener, sensor)` | 检测“显著运动”（步行/骑行/乘车）；是否触发可直接泄露静止/运动 |
| 23 | `WAKE_GESTURE` | one-shot，优先 `requestTriggerSensor`；`registerListener` 可能返回 false | 唤醒手势（抬起/移动设备） |
| 27 | `DEVICE_ORIENTATION` | 普通 `registerListener`（on-change） | 设备方向 0–3（旋转/握持姿态） |
| 65611 | `pickup` | special-trigger；旧探针 `registerListener` 在晃动时收到事件 | 拿起检测，动作属性强 |
| 65618 | `oplus_act_recog` | on-change `registerListener` | OPlus 活动识别状态，直接反映静止/运动 |
| 65619 | `stationary` | one-shot，优先 `requestTriggerSensor`；旧 `registerListener=false` | 直接静止检测 |
| 65617 | `elevator_detect` | special-trigger + wakeUp；`registerListener` 或 trigger 待测 | 电梯运动检测 |
| 33171083 | `flight_detect` | on-change `registerListener` | 飞行/运输状态 |
| 33171075 | `pocket` | on-change `registerListener` | 口袋状态（姿态/遮挡） |

Phase 0B 需回答：
1. 这些 type 是否以 `hf_manager_event` 的 `sensor_type` 出现在 `/dev/hf_manager` 的 `read()` 流中，
   还是由 HAL/OPlus 服务单独产生（若是后者，当前内核读钩子覆盖不到）；
2. 若在流中，其事件是 SCP 直接下发还是 HAL 由原始 accel/mag 等融合；若由原始流派生，修改原始
   12 类后是否自动一致；若由 SCP 独立下发，需要在 Phase 2 一并改写或登记残余；
3. 对 one-shot / special-trigger 类型，`registerListener` 与 `requestTriggerSensor` 的真实可用性；
4. 私有 type 的 `values` 语义（例如 `oplus_act_recog` 的 `1,1,0,3` 中哪一位是活动类别；旧数据
   不足以定论），需要和静止/晃动/步行等受控姿态对照。

### 5.3 C 组：受 targetSdk 影响的权限传感器

- `STEP_DETECTOR(18)`（2 条）、`STEP_COUNTER(19)`：targetSdk>=29 且无 `ACTIVITY_RECOGNITION`
  时排除；targetSdk 24–28 时按 §4.2 无权限可读，**应纳入待覆盖/残余评估**。
- `PEDO_MINUTE(33171034)`：需要 `ACTIVITY_RECOGNITION`；若目标 App 已运行时授权，或被低
  targetSdk 旧权限路径自动授予（需真机验证），则可读；否则排除。也应登记为低 targetSdk 残余。

### 5.4 D 组：环境类（非惯性运动判定，按需登记）

`LIGHT(5)`、`PROXIMITY(8)`、`LUX_AOD(65614)`：不直接反映设备平移/旋转/静止，但可被手/遮挡
影响；不作为本轮必改目标；若 App 用 proximity 辅助“贴耳/口袋里”判断，需作为弱辅助残余。
本机没有 `PRESSURE(6)`、`RELATIVE_HUMIDITY(12)`、`AMBIENT_TEMPERATURE(13)`、
`TEMPERATURE(7)`。

### 5.5 E 组：隐藏/调试/不可达

- 8 个 AOSP 虚拟/调试传感器：`debug.sensors=0` 时不进 `getSensorList`；普通 App 不可读。
- `fp_display(65612)`：SensorService 有、旧 App 列表无；不是运动判定源。
- 本机没有的 `HEART_RATE(21)`、`POSE_6DOF(28)`、`STATIONARY_DETECT(29)`、`MOTION_DETECT(30)`、
  `HEART_BEAT(31)`、`LOW_LATENCY_OFFBODY_DETECT(34)`、`HINGE_ANGLE(36)`、`HEAD_TRACKER(37)`、
  `LIMITED_AXES*(38–41)`、`HEADING(42)`、`TILT_DETECTOR(22)`、`GLANCE/PICK_UP/WRIST_TILT(24–26)`：
  不在本机 App 可见面；若换设备/ROM 需重新清点（本文件 §3 已列出，避免换机时遗漏）。

---

## 6. 本机不得遗漏的结论：旧 12 类之外的覆盖缺口

若只按旧计划改 12 类核心传感器，本机仍存在以下可能暴露真实静止状态的 App 可读源：

1. `SIGNIFICANT_MOTION(17)`：无权限、触发器；真实静止时长期不触发，App 可将“无显著运动
   事件”作为静止旁证（虽然不能单靠缺失事件证明静止，但可作为对抗特征）。
2. `pickup(65611)`、`oplus_act_recog(65618)`、`stationary(65619)`、`elevator_detect(65617)`、
   `flight_detect(33171083)`、`pocket(33171075)`、`dev_orient(27)`、`wake(23)`：全部零权限，
   其中 `oplus_act_recog`/`stationary` 与“静止/运动”语义直接相关。
3. **低 targetSdk App** 可通过 `STEP_DETECTOR/STEP_COUNTER` 无权限读取步数事件（§4.2），
   如果只改 12 类核心而没有覆盖 step 事件，低 targetSdk App 能直接看到真实静止（步数不增长）。

因此 Phase 0B/Phase 2 的目标集合必须至少包含“12 类核心 + 17 + 8 个零权限私有/隐藏标准 type
的实测确认”，并把 18/19/pedo_minute 按目标 App targetSdk 纳入或登记残余。若目标 App 无法
确定 targetSdk，应按“targetSdk 可能 <=28”做最坏情况准备。

---

## 7. 新探针/真机验证矩阵（在重新写 MyApplication 测试代码时执行）

原 `SensorProbeActivity` 已删除；后续新探针至少要修正以下问题并采集：

### 7.1 清单采集（不能用 type 猜权限）

- 同时记录：
  - `SensorManager.getSensorList(Sensor.TYPE_ALL)` 的全部字段：type、stringType（可用 `getStringType()`）、
    name、vendor、version、maxRange、resolution、power、minDelay、maxDelay、reportingMode、
    `isWakeUpSensor()`、`isDynamicSensor()`、fifoReserved/MaxEventCount、direct channel 支持、
    `getHighestDirectReportRateLevel()`、`getAdditionalInfo()`；
  - 对每个已知 type（含隐藏 type 23/27/24–26/22、厂商 type）分别调用 `getDefaultSensor(type)` 与
    `getDefaultSensor(type, true)`，记录 null 与否；
  - `getDynamicSensorList(TYPE_ALL)`；
  - `adb shell dumpsys sensorservice` 的 `Sensor List`/`perm:` 字段（PC 侧采集对照，不由 App 读取）；
  - `debug.sensors` 属性值（PC 侧 `getprop`；App 侧不能读则记录无法读取）。
- 采集阶段不要根据 type 硬编码 `permissionClass`；保留 SensorService dump 的 `perm:` 作为权威，
  并记录 `checkSelfPermission(ACTIVITY_RECOGNITION/BODY_SENSORS)` 实际状态。

### 7.2 注册方式（触发传感器必须用 trigger API）

对每个可见传感器分别尝试并记录：
1. `registerListener(SensorEventListener, sensor, SENSOR_DELAY_GAME)` 返回值、回调数、
   `SecurityException`/异常；
2. 对 reporting mode 为 ONE_SHOT（`flags` 0x4）或 `isWakeUpSensor` 的 one-shot 传感器，调用
   `requestTriggerSensor(TriggerEventListener, sensor)`，记录返回值、`onTrigger`、`cancelTriggerSensor`；
3. 对 special-trigger（如 pickup/elevator/step_detector）同时尝试 trigger 与普通 listener，
   记录哪个能收到事件；
4. `registerListener(..., maxReportLatencyUs)` + `flush()`/`onFlushCompleted`（仅对支持 batching 的）；
5. `isDirectChannelTypeSupported` 对每个条目；若任一为 true，记录并评估直连绕过风险。

### 7.3 低 targetSdk 真机验证（必须做，不能只靠推断）

用同一探针源码构建不同 `targetSdkVersion` 变体（仅测试用途）：

| 变体 | targetSdk | Manifest 权限声明 | 预期/要验证的点 |
|---|---:|---|---|
| V1 | 35 | 不声明 ACTIVITY_RECOGNITION | 当前基线：step_detect/step_count/pedo_minute 应不可用；significant/私有零权限应可用（用 trigger 测 wake/stationary） |
| V2 | 28 | 不声明任何 ACTIVITY_RECOGNITION | **核心验证**：AOSP pre-Q 绕过是否让 `STEP_DETECTOR/STEP_COUNTER` 在无权限下收到事件；`pedo_minute` 应仍不可用；significant 应可用 |
| V3 | 28 | 只声明 `com.google.android.gms.permission.ACTIVITY_RECOGNITION`，不声明平台权限 | 验证 Android 15 新装时是否自动获得 `android.permission.ACTIVITY_RECOGNITION`（`adb shell dumpsys package` 看 grantedPermissions）；若获得，`pedo_minute` 是否可读 |
| V4 | 28 | 只声明 `android.permission.ACTIVITY_RECOGNITION`（不请求） | 验证平台权限是否安装时自动授予还是仍需 runtime（按官方条件不应自动授予；step 仍应命中 pre-Q 绕过） |
| V5 | 29 | 运行时授予 ACTIVITY_RECOGNITION | 正向对照：全部功能/权限正常 |

每个变体都采：`getSensorList`、`getDefaultSensor`、注册结果、事件计数（静止/晃动）、
`dumpsys package` 的 `targetSdk` 与 `grantedPermissions`。V2 的 step 传感器事件是判断
“是否必须把 step 纳入覆盖”的最终真机依据；V3 决定 `pedo_minute`/旧权限路径残余。

### 7.4 采样与日志（与原需求一致）

- 静态放桌“全程静止”与手持“全程晃动”两个独立模式，先 3 秒准备倒计时，再 `motion_core`
  10s + 间隔 + `extra` 10s，最后 batching/flush；
- 每个传感器的 `eventCount`、首末时间戳、回调延迟、`accuracy`、values 样本；
- 不再写 `orientationSensorMinus*` 这类把度当弧度比较的错误字段；ORIENTATION 单独按度记录，
  并在分析侧换算；
- 记录 `posture` 在文件里（当前旧文件只有行为，容易混淆）。

---

## 8. 参考来源

- Android API 参考（经 Context7 查询）：
  - Sensor：`https://developer.android.com/reference/android/hardware/Sensor`
  - SensorManager：`https://developer.android.com/reference/android/hardware/SensorManager`
  - Manifest.permission：`https://developer.android.com/reference/android/Manifest.permission`
- Android 指南：
  - Sensors overview：`https://developer.android.com/develop/sensors-and-location/sensors/sensors_overview`
  - Motion sensors：`https://developer.android.com/develop/sensors-and-location/sensors/sensors_motion`
- 权限/targetSdk：
  - Android 10 privacy changes：`https://developer.android.com/about/versions/10/privacy/changes`
    （以及 AOSP `https://source.android.com/docs/security/enhancements` 的 physical activity 说明）
  - Android 15 behavior changes：`https://developer.android.com/about/versions/15/behavior-changes-all`
  - `<uses-sdk>`/targetSdk：`https://developer.android.com/guide/topics/manifest/uses-sdk-element`
- AOSP 行为（经检索源码页）：
  - `frameworks/native/services/sensorservice/SensorService.cpp`（`canAccessSensor`、`getSensorList`、
    `getTargetSdkVersion`）
  - `frameworks/native/services/sensorservice/SensorEventConnection.cpp`（`noteOpIfRequired`）
  - `frameworks/native/services/sensorservice/SensorList.cpp`（`isForDebug`/`getUserSensors`）
  - `frameworks/native/libs/sensor/Sensor.cpp`（`SENSOR_PERMISSION_ACTIVITY_RECOGNITION` 只给
    STEP_COUNTER/STEP_DETECTOR）
  - `frameworks/base/core/java/android/hardware/Sensor.java`（隐藏 type 常量）
- 本机证据：2026-12-22 `adb shell dumpsys sensorservice`（29 h/w + 8 AOSP virtual；perm 字段如上）；
  旧 `sensor_list.json` 仅用于对比差集，不再作为权限结论来源。
