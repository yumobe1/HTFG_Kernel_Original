# Sensor Phase 2 Step 3：素材库与 `.htfgclip` 格式 v1

日期：2026-12-29
状态：实现基准（`SensorDataCollect` 与 `UI_Fetch_KM` 共用约定）

## 1. 目录结构

```text
/sdcard/SensorDataCollect/                     录制根目录（固定）
  clip_<session>_<idx>/                        原始录制片段（RecordActivity）
    continuous.bin                             52B/record，见 sdc_rec_v1 manifest
    events.bin                                 108B/record
    manifest.json
  library/                                     处理输出（ProcessActivity 全量重建）
    index.json                                 素材索引、状态、兼容候选、过渡片段索引
    report.json                                最近一次全量重建报告
    clips/<clip_id>.htfgclip                   普通片段文件（v1，role=normal）
    transitions/<clip_id>.htfgclip             过渡片段文件（v1，role=transition）
```

- 处理时先写入同级的 `.library.tmp/`，成功后替换 `library/`；失败或零有效片段时保留原 `library/`。
- 复制到 `UI_Fetch_KM/app/src/main/assets/library/` 后由运行时读取。
- 过渡片段由录制页的“过渡片段（单段 5s，保存后自动停止）”模式录制，与普通片段同样落到 `clip_*` 源目录；录满 5s 自动保存并自动停止录制，需要重新点击开始录下一条；处理时按 `role="transition"` 输出到 `transitions/`。缺少过渡片段时素材库仍可生成，运行时对正常启停退回桥接器直连。

## 2. 场景与角色

`scene` 仅允许以下 4 个值：

| scene | 含义 |
|---|---|
| `sit_hand` | 坐姿，手持使用 |
| `sit_table` | 坐姿，手机放桌上使用 |
| `stand_still` | 站姿，静止/走走停停中的停 |
| `stand_walk` | 站姿，行走/走走停停 |

`role`：普通片段为 `normal`；过渡片段为 `transition`。旧版没有 `scene`（普通）或没有 `transition_type`（过渡）的录制片段不进入素材库，报告中列为 skipped。

过渡类型 `transition_type`（7 个）。6 个基础过渡与 4 个普通场景构成状态链：
`sit_table ↔ sit_hand ↔ stand_still ↔ stand_walk`；跨多个状态的切换由运行时按链组合。

| transition_type | from_scene（起始姿势） | to_scene（目标姿势） | 动作说明 |
|---|---|---|---|
| `pickup` | `sit_table` | `sit_hand` | 坐姿-手机放桌 → 坐姿-手持：从桌面拿起手机 |
| `putdown` | `sit_hand` | `sit_table` | 坐姿-手持 → 坐姿-手机放桌：把手机放到桌上 |
| `sit_to_stand` | `sit_hand` | `stand_still` | 坐姿-手持 → 站姿-手持静止：起身站起，手机仍在手中 |
| `stand_to_sit` | `stand_still` | `sit_hand` | 站姿-手持静止 → 坐姿-手持：坐下，手机仍在手中 |
| `start_walk` | `stand_still` | `stand_walk` | 站姿-手持静止 → 站姿-手持行走：原地开始迈步行走 |
| `stop_walk` | `stand_walk` | `stand_still` | 站姿-手持行走 → 站姿-手持静止：停止脚步，原地站立 |
| `other` | （空） | （空） | 其他过渡（不限定起止姿势） |

## 3. `.htfgclip` v1 二进制布局

所有整数为 little-endian。文件 8 字节对齐各段。

### 3.1 Header（64 bytes）

| offset | size | 类型 | 字段 |
|---|---|---|---|
| 0 | 8 | char[8] | magic = `HTFGCLP1` |
| 8 | 4 | u32 | version = 1 |
| 12 | 4 | u32 | header_size = 64 |
| 16 | 4 | u32 | meta_json_len |
| 20 | 4 | u32 | section_count |
| 24 | 8 | u64 | meta_offset = 64 |
| 32 | 8 | u64 | section_table_offset |
| 40 | 8 | u64 | data_offset |
| 48 | 8 | u64 | file_size |
| 56 | 4 | u32 | meta_crc32（UTF-8 JSON 字节的 CRC32） |
| 60 | 4 | u32 | reserved = 0 |

### 3.2 Metadata JSON（UTF-8）

`meta_offset` 起，长度 `meta_json_len`，内容为对象：

```json
{
  "format": "htfgclip_v1",
  "clip_id": "clip_20261229_101500_123_000",
  "scene": "sit_hand",
  "scene_label": "坐姿-手持",
  "role": "normal",
  "duration_ns": 10000000000,
  "window_start_boot_ns": 123456789,
  "window_end_boot_ns": 42345678900,
  "source": {
    "session_id": "20261229_101500_123",
    "segment_index": 0,
    "segment_duration_ms": 10000,
    "continuous_crc32": "ea3ba57d",
    "events_crc32": "498c271e"
  },
  "entry_state": { "...": "见 §5" },
  "exit_state": { "...": "见 §5" },
  "activity": {
    "scene": "sit_hand",
    "posture": "sit",
    "in_hand": true,
    "walking": false
  },
  "step": {
    "counter_start": 100.0,
    "counter_end": 140.0,
    "counter_delta": 40.0,
    "detector_count": 40,
    "first_step_offset_ns": 1200000000,
    "last_step_offset_ns": 28500000000,
    "cadence_hz": 1.45
  },
  "event_summary": [
    { "android_type": 19, "hf_type": 19, "count": 40, "first_offset_ns": 0, "last_offset_ns": 28500000000 }
  ]
}
```

### 3.3 Section table

`section_table_offset` 起，`section_count` 条，每条 40 bytes：

| offset | size | 类型 | 字段 |
|---|---|---|---|
| 0 | 4 | u32 | kind（1=continuous，2=events） |
| 4 | 4 | u32 | android_type（events 段填 0） |
| 8 | 8 | u64 | offset（相对文件头） |
| 16 | 8 | u64 | length（字节） |
| 24 | 8 | u64 | record_count |
| 32 | 4 | u32 | record_size |
| 36 | 4 | u32 | crc32（该 section 数据字节） |

### 3.4 Continuous section（kind=1）

每个连续传感器一个 section，`android_type` 为该传感器 Android type；记录按相对时间升序。

`record_size = 40`：

| offset | size | 类型 | 字段 |
|---|---|---|---|
| 0 | 8 | i64 | rel_ts_ns（相对 `window_start_boot_ns`） |
| 8 | 4 | i32 | accuracy |
| 12 | 4 | i32 | value_count (0..6) |
| 16 | 24 | f32[6] | values |

注：原始录制 `continuous.bin` 的 `received_boot_ns` 不进入 `.htfgclip`；`accuracy` 和 `value_count` 保留。

### 3.5 Events section（kind=2）

只生成一个 events section（无事件时仍可写 0 条记录）。记录按相对时间升序（构建端按 `rel_ts_ns` 稳定排序，即使原始 `events.bin` 中 listener/trigger 写入顺序与时间戳顺序不一致）。

`record_size = 100`：

| offset | size | 类型 | 字段 |
|---|---|---|---|
| 0 | 8 | i64 | rel_ts_ns |
| 8 | 4 | i32 | android_type |
| 12 | 4 | i32 | hf_type |
| 16 | 4 | i32 | reporting_mode |
| 20 | 4 | i32 | wakeup |
| 24 | 4 | i32 | accuracy |
| 28 | 4 | i32 | api（0=listener，1=trigger） |
| 32 | 4 | i32 | value_count (0..16) |
| 36 | 64 | f32[16] | values |

## 4. `index.json`

```json
{
  "format": "htfg_library_v1",
  "generated_at_iso": "2026-12-29T10:20:00.000+0800",
  "generator": "SensorDataCollect",
  "sample_duration_ms": 10000,
  "scenes": ["sit_hand", "sit_table", "stand_still", "stand_walk"],
  "transition_types": ["pickup", "putdown", "sit_to_stand", "stand_to_sit",
                       "start_walk", "stop_walk", "other"],
  "clip_count": 1,
  "transition_count": 1,
  "clips": [
    {
      "clip_id": "...",
      "file": "clips/clip_....htfgclip",
      "scene": "sit_hand",
      "role": "normal",
      "duration_ns": 10000000000,
      "bytes": 4567890,
      "entry_state": {},
      "exit_state": {},
      "activity": {},
      "step": {},
      "event_summary": []
    }
  ],
  "compat": {
    "clip_A": [
      { "clip_id": "clip_B", "score": 0.87 }
    ]
  },
  "transitions": [
    {
      "clip_id": "clip_trans_000",
      "file": "transitions/clip_trans_000.htfgclip",
      "role": "transition",
      "transition_type": "sit_to_stand",
      "transition_label": "坐姿-手持 → 站姿-手持静止（起身站起，手机仍在手中）",
      "from_scene": "sit_hand",
      "to_scene": "stand_still",
      "duration_ns": 5000000000,
      "bytes": 123456,
      "entry_state": {},
      "exit_state": {},
      "activity": { "scene": "transition", "posture": "transition",
                    "in_hand": false, "walking": false,
                    "transition_type": "sit_to_stand" },
      "step": {},
      "event_summary": []
    }
  ]
}
```

- `clips[].entry_state/exit_state/activity/step/event_summary` 与 `.htfgclip` 元数据一致。
- `compat` 为离线计算的兼容候选（每片段最多 12 个，按 score 降序，score 为 0..1；不含自身）。运行时若候选不足按场景降级规则兜底。
- 场景权重、最短停留、冷却不放在 index/配置中，固定写在 `UI_Fetch_KM` 代码。

## 5. 状态特征字段

`entry_state` 取片段开头 0.5s，`exit_state` 取结尾 0.5s：

```json
{
  "window_ms": 500,
  "quat": [x, y, z, w],
  "gravity": [x, y, z],
  "gyro_rms": 0.12,
  "lin_acc_rms": 0.35,
  "accel_rms": 9.83
}
```

- `quat`：优先 `ROTATION_VECTOR(11)`，缺失时用 `GAME_ROTATION_VECTOR(15)` / `GEOMAGNETIC_ROTATION_VECTOR(20)` 窗口内平均并归一化；都缺失为 `null`。构建端对 `entry_state.quat` 与 `exit_state.quat` 做半球统一（点积 `< 0` 时取反 `exit_state.quat`），避免真实 Rotation Vector 符号翻转造成假姿态差。
- `gravity`：`GRAVITY(9)` 窗口均值；缺失时 `[0,0,0]`。
- `gyro_rms`：`GYROSCOPE(4)` 角速度模长 RMS（rad/s）。
- `lin_acc_rms`：`LINEAR_ACCELERATION(10)` 模长 RMS（m/s²）。
- `accel_rms`：`ACCELEROMETER(1)` 模长 RMS（m/s²）。
- 兼容评分（离线）综合：重力方向夹角（倾斜差越小越好；整体旋转只能绕重力轴 yaw，不改变重力方向）、运动强度差、场景迁移合理性、步频差异（两者均行走时）。

## 6. `report.json`

```json
{
  "ok": true,
  "started_at_iso": "...",
  "finished_at_iso": "...",
  "source_clip_dirs": 12,
  "built_clips": 10,
  "skipped": [
    { "dir": "clip_old", "reason": "missing scene" }
  ],
  "warnings": [],
  "library_dir": "/storage/emulated/0/SensorDataCollect/library"
}
```

## 7. 源 `manifest.json` 新增字段（RecordActivity）

普通片段（录制页“普通片段 10s”模式）在原有 `sdc_rec_v1` 字段基础上增加：

- `"scene"`: 4 个场景 id 之一；
- `"scene_label"`: 中文标签；
- `"role"`: `"normal"`。

过渡片段（录制页“过渡片段 3s”模式）增加：

- `"role"`: `"transition"`；
- `"transition_type"`: 7 个过渡类型之一；
- `"transition_label"`: 完整中文动作描述（明确起始姿势与目标姿势）；
- `"from_scene"`: 起始场景（由过渡类型自动写入，如 `sit_hand`；`other` 为空）；
- `"to_scene"`: 目标场景（由过渡类型自动写入，如 `stand_still`；`other` 为空）；
- `segment_duration_ms` / `planned_duration_ns` 为 3000 / 3000000000；
- 不写 `scene` / `scene_label`（不冒充 4 个普通场景）。

## 7.1 `.htfgclip` 元数据中的过渡字段

- 普通片段：`role="normal"` + `scene` / `scene_label`；
- 过渡片段：`role="transition"` + `transition_type` / `transition_label` / `from_scene` / `to_scene`；
- 其余 `entry_state` / `exit_state` / `step` / `event_summary` 与普通片段一致。

## 7.2 源 manifest 附加字段（2026-12-29 修订）

- `pre_window_events`：注册瞬间收到的窗口外缓存事件数组（`android_type`/`hf_type`/`timestamp_ns`/`values` 等），不写入 `events.bin`，用于构建素材库时恢复 `step_count` 初始累计值基线等状态。
- 素材库构建时 `step.detector_count` 按事件 `rel_ts_ns` 去重统计（`step_detect` 与 `step_detect_wakeup` 同时间戳成对到达只计 1 步）；原始 events section 仍保留两条并以 `wakeup` 区分。
- 若存在 `pre_window_events` 中的 `step_count(19)` 基线，`step.counter_start` 取基线值，窗口内最后一个 `step_count` 作为 `counter_end`；无窗口内事件时 `counter_start = counter_end = 基线`、`counter_delta = 0`。
- events section 按 `rel_ts_ns` 升序写出（即便原始 `events.bin` 写入顺序与时间戳不一致）。

## 8. 兼容与版本

- 注意：`.htfgclip` 内数值是 App 可见浮点值（SI 单位）；上传内核的
  `SensorChunk`（`HTGC`）记录里的数值是 **s32 vendor fixed-point word**
  （由 `SensorWordCodec` 编码，内核不做浮点），布局见
  `sensor-phase2-step3-m3-kernel.md` §3。
- magic/version 不符或 section CRC/长度非法：跳过该片段/在运行时拒绝该文件。
- 过渡片段录制：单段 3s，录满自动保存并自动停止录制；未满片段停止/销毁时丢弃；录制中禁止切换模式或过渡类型。
- 普通片段仍为 10s 连续滚动录制（满 10s 自动保存并继续），本次不修改。
- 大文件处理：`SensorDataCollect` 按单片段读取、按传感器分 section 写入；不一次性加载整个素材库。
