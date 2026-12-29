/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTFG —— 内核侧通道 ABI 定义（协议 v2：ping + 读内存三原语 + 触摸 +
 *           区域截屏 + 充电控制 + 麦克风替换 + 摄像头诊断）
 *
 * 放置位置：内核树的 include/linux/htfg.h
 *
 * 本头文件是**内核与用户态共用的单一来源**：
 *   - 内核侧：drivers/htfg/htfg.c、kernel/sys.c（经 patch_sysc.py 加钩子）
 *   - 用户态：tools/htfgctl/htfgctl.c 直接 #include 本文件（不再手工抄写）
 *
 * 唯一无法 include 本文件的是 MyApplication 的 Java 侧（MainActivity.java）：
 * 其中的常量与结构体偏移为手工抄写，抄写处有同步注释；运行时由 op.tag
 * （HTFG_ABI_TAG）校验兜底——Java 侧若漏改，自测 J1 会当场报 -EINVAL。
 *
 * 协议 v1（第 1 步）的标量 ping 一字未动，继续可用：
 *     prctl(HTFG_PRCTL_MAGIC, HTFG_CMD_PING, 0, 0, 0) == HTFG_PING_REPLY
 * 协议 v2（第 2 步）：
 *     struct htfg_op op = { .op = ..., .tag = HTFG_ABI_TAG, ... };
 *     prctl(HTFG_PRCTL_MAGIC, (unsigned long)&op, 0, 0, 0);
 *     → 返回 0 表示协议级成功，结果在 op.out（0 或负 errno，按 int32 读）。
 */
#ifndef _LINUX_HTFG_H
#define _LINUX_HTFG_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <linux/kconfig.h>	/* IS_ENABLED / IS_BUILTIN for patched ALSA files */
#else
#include <stdint.h>
#endif

/* prctl() 的第一个参数（option）使用这个魔数：'HTFG' = 0x48544647 = 1213482567
 * 选它是因为它是正数，能安全地同时用 int / long 返回给用户态。 */
#define HTFG_PRCTL_MAGIC	0x48544647

/* v1 标量命令，放在 prctl() 的第二个参数 */
#define HTFG_CMD_PING		1

/* HTFG_CMD_PING 的返回值：直接用系统调用返回值返回，不需要用户态指针 */
#define HTFG_PING_REPLY		HTFG_PRCTL_MAGIC

/* v2 结构体协议的 tag：'HTF2' = 0x48544632
 * 双重作用：ABI 版本握手 + 快速排除"垃圾指针被误当作 op 结构体"。 */
#define HTFG_ABI_TAG		0x48544632

/* ------------------------------------------------------------------ op 表 */
#define HTFG_OP_PING		1	/* 结构体版 ping：count = HTFG_PRCTL_MAGIC */
#define HTFG_OP_READ_MEM	2	/* 读目标进程一段内存（只读原语） */
#define HTFG_OP_FIND_PID	3	/* 按包名（argv[0] 精确匹配）找主进程 pid */
#define HTFG_OP_GET_VMAS	4	/* 枚举目标进程的内存映射 */
#define HTFG_OP_TOUCH_DEV	5	/* 查询触摸屏 input 设备信息（只读） */
#define HTFG_OP_TOUCH_SEND	6	/* 注入触摸事件帧（副作用原语；另见 CHARGE_CTRL） */
#define HTFG_OP_SCREEN_CAPTURE	7	/* 按区域抓取一帧（CWB/WDMA，RGB888） */
#define HTFG_OP_SCREEN_READ	8	/* 按偏移分块读回最近一帧 */
#define HTFG_OP_SCREEN_FREE	9	/* 使当前帧失效（不释放缓冲） */
#define HTFG_OP_CHARGE_CTRL	10	/* 查询/停止/恢复充电（无状态执行器） */

/*
 * 第7步（2026-11-30）新增读内存 op（入/出参与 READ_MEM 完全一致）：
 *
 * READ_MEM_PAGED（op 11）——present 页行为与 READ_MEM 逐字节相同；非驻留页
 *   不再一律截断：匿名 swap 页经「同步私页读取」从 swap（本机为 vendor zram）
 *   读回——不 fault-in、不装 PTE、不入 swap cache、不改变目标 RSS/缺页计数；
 *   匿名 pte_none 页填零（目标读该地址本就会得到零页）。文件映射冷页与
 *   迁移/hwpoison/大页等特殊条目仍按截断处理。用途：present-only 语义下
 *   目标页被换出时整帧 EFAULT 的稳定性兜底（reader 固定走本 op，无老内核
 *   回退；缺失时调用方显式收到 -EINVAL）。
 *
 * 注：op 12（READ_MEM_FAULT，fault-in 对照）只存在于测试期构建，真机验证
 *   完成后已移除；fault-in 会装 PTE、增目标 RSS/缺页计数，不随正式镜像发布。
 */
#define HTFG_OP_READ_MEM_PAGED	11

/* ------------------------------------------------------------------ 上限 */
#define HTFG_READ_MAX_LEN	(1024 * 1024)	/* READ_MEM 单次上限 1 MiB */
#define HTFG_FIND_LEN_MAX	255		/* FIND_PID 包名长度上限（含结尾 NUL） */
#define HTFG_VMA_NAME_LEN	48		/* 映射名字段长度（含结尾 NUL） */

#define HTFG_OP_SIZE		40	/* sizeof(struct htfg_op)，双端 static_assert */
#define HTFG_VMA_SIZE		88	/* sizeof(struct htfg_vma)，双端 static_assert */

/* TOUCH（op 5/6）规模与位图（第 5 步，2026-10-12） */
#define HTFG_TOUCH_NAME_LEN	48	/* 触摸屏名字段长度（含结尾 NUL） */
#define HTFG_TOUCH_SYSFS_LEN	16	/* sysfs 设备名（形如 "input5"，含 NUL） */
#define HTFG_TOUCH_EV_MAX	64	/* TOUCH_SEND 单次事件条数上限 */
#define HTFG_TOUCH_EV_SIZE	12	/* sizeof(struct htfg_touch_ev) */
#define HTFG_TOUCH_INFO_SIZE	144	/* sizeof(struct htfg_touch_info) */

/* struct htfg_touch_info.caps 位：本设备实际支持的事件码 */
#define HTFG_TOUCH_CAP_MT_SLOT		(1u << 0)
#define HTFG_TOUCH_CAP_MT_TRACKING_ID	(1u << 1)
#define HTFG_TOUCH_CAP_MT_POSITION_X	(1u << 2)
#define HTFG_TOUCH_CAP_MT_POSITION_Y	(1u << 3)
#define HTFG_TOUCH_CAP_MT_TOUCH_MAJOR	(1u << 4)
#define HTFG_TOUCH_CAP_MT_TOUCH_MINOR	(1u << 5)
#define HTFG_TOUCH_CAP_MT_PRESSURE	(1u << 6)
#define HTFG_TOUCH_CAP_BTN_TOUCH	(1u << 7)
#define HTFG_TOUCH_CAP_BTN_TOOL_FINGER	(1u << 8)

/* struct htfg_touch_info.mt_flags 位（内核 INPUT_MT_* 原值镜像） */
#define HTFG_TOUCH_MTF_POINTER		0x1
#define HTFG_TOUCH_MTF_DIRECT		0x2
#define HTFG_TOUCH_MTF_DROP_UNUSED	0x4	/* 置位：真实手指上报帧会让注入触点被抬起 */
#define HTFG_TOUCH_MTF_TRACK		0x8
#define HTFG_TOUCH_MTF_SEMI_MT		0x10

/* struct htfg_vma.prot 位（口径与 /proc/maps 前 4 列一致） */
#define HTFG_VMA_READ		1
#define HTFG_VMA_WRITE		2
#define HTFG_VMA_EXEC		4
#define HTFG_VMA_SHARED		8	/* 第 4 列 s/p：内核判据 VM_MAYSHARE（非 VM_SHARED） */

/* struct htfg_vma.kind */
#define HTFG_VMA_KIND_ANON	0	/* 匿名、无名 */
#define HTFG_VMA_KIND_FILE	1	/* 文件映射（name = basename） */
#define HTFG_VMA_KIND_ANON_NAMED 2	/* 匿名有名，即 [anon:...]（name = 原始名） */

/*
 * v2 主结构体（40 字节，布局固定，32/64 位调用方通用）。
 *
 * 入参/出参约定（按 op 区分，详见各原语文档）：
 *   READ_MEM : 入 pid/addr/buf/len；出 count=实际读到字节数（buf 为用户缓冲）。
 *              present-only：只读已驻留页，遇到非驻留页立即截断（count < len），
 *              绝不触发缺页/换入，也不填零
 *   FIND_PID : 入 buf=包名字符串、len=含 NUL 长度；出 pid=命中 pid、count=0
 *   GET_VMAS : 入 pid、buf=条目数组、len=字节容量；出 count=写入条目数
 *   TOUCH_DEV: 入 pid=命中序号、buf=struct htfg_touch_info、len=容量；
 *              出 count=命中总数、pid=实际命中序号
 *   TOUCH_SEND: 入 pid=设备命中序号、buf=struct htfg_touch_ev 数组、
 *               len=字节数；出 count=实际交给 input_event() 的条数
 *
 * 协议级结果一律走 out：0 = 成功；负值 = -errno（按 int32 读）。
 * 处理完成（无论 op 本身成败）系统调用返回 0；只有"结构体指针坏 / 身份门不通过"
 * 这类协议级失败才返回负 errno（此时不触碰结构体）。
 *
 * 身份门失败统一返回 -EINVAL（与 stock 内核的未知 prctl option 不可区分）。
 * 验签缓存未命中时本次同样返回 -EINVAL，但内核已把验签投进 system_wq：
 * 客户端应在"通道级 EINVAL"上做短重试（约 10×5 ms），不重试 op 级 out=-EINVAL。
 * 验签正结果缓存 5 分钟且命中续期（持续调用不周期性重验）；负结果固定 5 秒。
 *
 * 身份门里的"验签"准确含义 = APK 签名证书指纹固定（certificate pinning）：
 * 取调用者已安装 base.apk v2 签名块中第一张证书的 SHA-256 与内置指纹比对；
 * 不做公钥验签、不校验 APK 内容摘要。信任前提 = PackageManager 安装时已
 * 验签 + /data/app 下 APK 不可变（普通 App 无法替换已安装 APK）。
 */
struct htfg_op {
	uint32_t op;	/* 入：HTFG_OP_* */
	uint32_t pid;	/* 入：目标 pid / CHARGE_CTRL 命令；出：FIND_PID 命中的 pid */
	uint64_t addr;	/* 入：READ_MEM 目标地址（目标进程地址空间） */
	uint64_t buf;	/* 入：调用者缓冲区地址（本进程地址空间） */
	uint32_t len;	/* 入：长度 / 容量（语义按 op，见上） */
	uint32_t count;	/* 出：结果数量（语义按 op，见上） */
	uint32_t tag;	/* 入：固定 HTFG_ABI_TAG，不匹配 → out=-EINVAL */
	uint32_t out;	/* 出：0 或负 errno（按 int32 解释） */
};

/*
 * v2 GET_VMAS 条目（88 字节）。
 *
 * 名字语义：
 *   - kind=1（文件映射）：name = basename（如 libart.so、boot.art），
 *     读不到（路径过长等）则留空；
 *   - kind=2（匿名有名，即 /proc/maps 里的 [anon:xxx]）：name = 原始名
 *     （去掉 [anon: 前缀与结尾 ]）；
 *   - 其余：name 全 0。
 *
 * 预留位说明：kind/pgoff/flags 供 M0.5 校准后按需使用；如 M1 开工前发现缺字段，
 * 协议有 tag 版本号兜底，可小改一版。
 */
struct htfg_vma {
	uint64_t start;		/* 起始地址（含） */
	uint64_t end;		/* 结束地址（不含） */
	uint64_t flags;		/* 原样 vm_flags（u64：arm64 有 >32 位的位） */
	uint64_t pgoff;		/* 文件偏移（字节）= vm_pgoff << PAGE_SHIFT */
	uint32_t prot;		/* HTFG_VMA_READ|WRITE|EXEC|SHARED 位或（口径同 /proc/maps） */
	uint32_t kind;		/* HTFG_VMA_KIND_* */
	char     name[HTFG_VMA_NAME_LEN];	/* NUL 结尾 */
};

/*
 * v2 TOUCH 协议（第 5 步，op 5/6）。
 *
 * 注入管线与"App 直写 /dev/input/eventN"（evdev_write → input_inject_event）
 * 在输入核心处同一路径：事件源设备、时间戳（投递时刻 CLOCK_MONOTONIC）、
 * 框架解析完全一致；不新建设备、不注册 input_handler、不建 proc/sysfs 条目。
 *
 * TOUCH_DEV（op 5）——查询触摸屏：
 *   入：pid = 想取的命中序号（0 基）；buf = struct htfg_touch_info 指针、
 *       len = 容量（≥ HTFG_TOUCH_INFO_SIZE）；
 *       调用方须先把 info.size 填为 HTFG_TOUCH_INFO_SIZE（ABI 自检）。
 *   出：count = 命中总数；pid = 实际命中序号；info 其余字段填完。
 *   错误：-ENODEV（无命中/序号越界）/ -ENOSPC（容量不足）/ -EINVAL（size
 *         不符）/ -EFAULT。
 *   设备判据 = EV_ABS ∧ ABS_MT_SLOT ∧ ABS_MT_POSITION_X ∧ ABS_MT_POSITION_Y
 *   ∧ dev->mt 非空（沿用触控项目模块的"三特征"启发式）。
 *
 * TOUCH_SEND（op 6）——注入事件帧（先全量校验、后注入）：
 *   入：pid = 设备命中序号；buf = struct htfg_touch_ev 数组、
 *       len = 字节数（>0、12 的倍数、≤ HTFG_TOUCH_EV_MAX*12）。
 *   出：count = 实际交给 input_event() 的条数。
 *   错误：-EINVAL（结构性/值域错误，整批零注入）/ -ENODEV / -EFAULT /
 *         -EBUSY（设备被他人 grab，注入会被输入核心整条丢弃）。
 *   白名单码（10 个）：SYN_REPORT、BTN_TOUCH、BTN_TOOL_FINGER、
 *   ABS_MT_SLOT、ABS_MT_TRACKING_ID、ABS_MT_POSITION_X/Y、ABS_MT_PRESSURE、
 *   ABS_MT_TOUCH_MAJOR/MINOR；"核心四码"（SLOT/TRACKING_ID/X/Y）设备必须
 *   支持（否则 -EINVAL），其余白名单码设备不支持时静默跳过——与输入核心
 *   对被支持码的静默丢弃行为一致（input_get_disposition），count 如实少计。
 */
struct htfg_touch_ev {		/* 12 字节 */
	uint32_t type;		/* 入：EV_SYN(0) / EV_KEY(1) / EV_ABS(3) */
	uint32_t code;		/* 入：白名单码（见上） */
	int32_t  value;		/* 入：值（按设备 absinfo 校验） */
};

struct htfg_touch_info {	/* 144 字节 */
	uint32_t size;		/* 入：HTFG_TOUCH_INFO_SIZE（ABI 自检） */
	char     name[HTFG_TOUCH_NAME_LEN];	/* dev->name，NUL 结尾 */
	int32_t  x_min, x_max;			/* ABS_MT_POSITION_X 的 absinfo */
	int32_t  y_min, y_max;			/* ABS_MT_POSITION_Y */
	int32_t  major_min, major_max;		/* ABS_MT_TOUCH_MAJOR（不支持则全 0） */
	int32_t  minor_min, minor_max;		/* ABS_MT_TOUCH_MINOR（不支持则全 0） */
	int32_t  pressure_min, pressure_max;	/* ABS_MT_PRESSURE（不支持则全 0） */
	uint32_t num_slots;		/* dev->mt->num_slots */
	uint32_t mt_flags;		/* dev->mt->flags 原值（HTFG_TOUCH_MTF_*） */
	uint32_t caps;			/* HTFG_TOUCH_CAP_* 位或 */
	uint32_t dev_index;		/* 出：本次命中的序号（0 基） */
	uint32_t dev_matches;		/* 出：命中总数（>1 时需按序号选取） */
	char     sysfs_name[HTFG_TOUCH_SYSFS_LEN];	/* 形如 "input5"，NUL 结尾 */
	uint32_t reserved[4];		/* 预留（当前填 0） */
};

/*
 * ------------------------------------------------------------------ SCREEN
 * 区域截屏（op 7/8/9）：vendor CWB/WDMA 只回写指定矩形，不抓全屏再裁。
 *
 * 内存：首次抓帧按本机固定上限 1080×2412 一次性分配 2 × GEM + 1 × PPM；
 *       第二 PPM 槽在首次超时后惰性分配（常规约 23.4MB，最坏约 31.2MB）。
 *       两槽常驻不释放；之后区域位置/大小变化不触发任何分配（固定上限）。
 *       当前 CRTC 模式超过 1080×2412 时 fail-closed -ENODEV。
 *
 * SCREEN_CAPTURE（op 7）：
 *   入：buf = struct htfg_screen_info 指针、len ≥ sizeof(*info)；
 *       x/y = 区域左上角（像素）；width/height = 区域宽高（像素），
 *       传 0 表示"到屏幕右/下边缘"——x=y=width=height=0 即全屏。
 *   出：count = 帧字节数；width/height/stride/format/size 按实际矩形填写，
 *       status 预留为 0。
 *   校验：x < W、y < H、x+w ≤ W、y+h ≤ H（W/H = 当前 CRTC 显示模式），
 *       越界直接 -EINVAL，不静默裁剪。
 *   错误：-ENODEV（符号/CRTC/屏幕不可用或模式超过固定上限）、-EINVAL（区域
 *       越界或 vendor 布局校验失败）、-ENOMEM（GEM/PPM 分配失败）、-ETIMEDOUT
 *       （等待 copy_done 超时）、-EIO（实际拷贝尺寸与矩形不符）、-EAGAIN
 *       （模式在分配后变化，或两个 PPM 槽都有在途拷贝；调用方重试）、-EFAULT。
 *
 * 注意：vendor 的 copy_done/copy_w/copy_h 只暴露尺寸、不暴露 x/y。改变矩形后
 *       必须保证至少一次显示 commit，否则同尺寸换位可能回写旧位置（内核无法
 *       判定）；不同尺寸换位无 commit 会被尺寸校验拒绝并最终 -ETIMEDOUT。
 *
 * SCREEN_READ（op 8）：按偏移读回最近一帧。
 *   入：addr = 帧内偏移、buf = 用户缓冲、len = 本次长度（≤ HTFG_SCREEN_CHUNK_MAX）；
 *   出：count = 实际拷贝字节数；帧内偏移越界 -EINVAL；无有效帧 -EAGAIN。
 *
 * SCREEN_FREE（op 9）：使当前帧失效（内核缓冲不释放，防在途 WDMA/memcpy UAF）。
 *
 * 像素格式：RGB888，每像素 3 字节，内存序 R,G,B（驱动在 copy_done 内把
 * vendor 的 B,G,R 交换成 R,G,B）；行字节数 = width * 3，帧大小 = width*height*3。
 */
#define HTFG_SCREEN_INFO_SIZE	32	/* sizeof(struct htfg_screen_info) */
#define HTFG_SCREEN_CHUNK_MAX	(1024 * 1024)	/* SCREEN_READ 单次上限 1 MiB */
#define HTFG_SCREEN_FORMAT_RGB888	1

struct htfg_screen_info {
	uint32_t x;		/* 入：区域左上角 x（像素） */
	uint32_t y;		/* 入：区域左上角 y（像素） */
	uint32_t width;		/* 入：区域宽；0 = 到屏幕右边缘。出：实际宽 */
	uint32_t height;	/* 入：区域高；0 = 到屏幕下边缘。出：实际高 */
	uint32_t stride;	/* 出：行字节数 = width * 3 */
	uint32_t format;	/* 出：HTFG_SCREEN_FORMAT_RGB888 */
	uint32_t size;		/* 出：帧总字节数 = width * height * 3 */
	uint32_t status;	/* 出：预留，当前 0 */
};

/*
 * ------------------------------------------------------------------ CHARGE
 * 充电控制（op 10）：vendor 充电栈的 MMI 用户开关（不是电量阈值）。
 *
 * 入：pid = 命令（HTFG_CHARGE_QUERY / DISABLE / ENABLE）。
 * 出：count = 状态位（见 HTFG_CHARGE_ST_*）；out = 0 或负 errno。
 *
 * 内核是无状态执行器：不读电量、不做阈值/定时器/持久化；App 用
 * BatteryManager 决定策略后调用。v2/v1 由 DT 节点 /soc/oplus_chg_core 的
 * oplus,chg_framework_v2 属性选择（与 vendor 自己的逻辑一致）：
 *   v2: CHG_DISABLE votable 上的 MMI_CHG_VOTER 客户端（vote/get_client_vote）；
 *   v1: mmi_charging_enable()/oplus_chg_get_mmi_value()（g_charger_chip）。
 *
 * 停止是“彻底停充”两步：先停 MMI（电池不再充电），再切断充电器输入
 *   v2: WIRED_CHARGE_SUSPEND votable（vendor 回调禁 power path，并联动
 *       把后续 ICL 压 0）；
 *   兜底: MTK charger_class 的 charger_dev_enable_powerpath(primary_chg,
 *       false)（框架无关，votable 不存在时使用）。
 * 切断输入后手机改由电池供电、电量下降；恢复时按原路撤销并重新允许充电。
 *
 * 停止成功后，内核同时把充电器类 power_supply 的 ONLINE 在用户态读取时
 * 上报为 0 并 power_supply_changed()，health HAL 读到“无充电器”，系统
 * 按真正拔线刷新（ColorOS 图标/动画、BatteryManager plugged/isCharging）。
 * 只影响用户态读取，内核线程（vendor 充电栈/workqueue/uevent）读真实值。
 *
 * 错误：-EINVAL（命令非法/时间窗过期）、-ENODEV（选中路径不可用/未就绪，
 * 可重试）、vendor 返回的负 errno（-ENOMEM/-EIO 等）。
 *
 * 注意：bit0 是 MMI 用户控制状态，不是最终有效充电状态；温控/满电/
 * 其他 voter 仍可覆盖实际充电。v2 首次查询会创建 MMI_CHG_VOTER 客户端
 * （value 0/enabled=false，不投票、不改变充电；与厂商 sysfs show 同行为）。
 * set 成功后内核对 battery/usb 补发标准 power_supply_changed，触发正常的
 * ACTION_BATTERY_CHANGED/uevent 供 BatteryService/SystemUI 刷新；不写文件。
 */
#define HTFG_CHARGE_QUERY	0	/* pid = 0：查询当前用户控制状态 */
#define HTFG_CHARGE_DISABLE	1	/* pid = 1：停止充电（MMI 禁止 + 切断充电器输入） */
#define HTFG_CHARGE_ENABLE	2	/* pid = 2：恢复充电（恢复输入 + MMI 允许） */

#define HTFG_CHARGE_ST_ALLOWED		0x1	/* count bit0：1 允许充电 / 0 已禁止 */
#define HTFG_CHARGE_ST_MASKED		0x2	/* count bit1：内核已把 ONLINE 上报为 0 */
#define HTFG_CHARGE_ST_INPUT_CUT	0x4	/* count bit2：已切断充电器输入（手机由电池供电） */

/*
 * ------------------------------------------------------------------ MIC
 * 麦克风采集替换（op 13/14/15）。
 *
 * 数据面钩子：sound/soc/soc-component.c 的
 * snd_soc_pcm_component_copy_user() 末尾（vendor copy 返回后、数据已写入
 * 用户缓冲）调用 htg_mic_post_copy()，在进程上下文覆盖采集数据。
 * 只影响 capture；playback/未启用时零行为变化。
 *
 * 源 PCM：App 解码后按单声道 S16_LE 上传；内核负责声道复制与重采样到
 * runtime 采样率，并输出 runtime 样本格式（S16_LE/S24_LE/S32_LE
 * interleaved）。容量 16 MiB（48k mono 约 175 秒）。
 *
 * 全局生效：启用期间所有经该 ASoC PCM 的 capture 都会拿到该音频；App 负责
 * 在目标录音前后 enable/disable，并可用 timeout_ms 自动关闭。
 *
 * 环境声：AMBIENT=1 且 ambient_gain>0 时，先读回 vendor 刚写入的真实帧，
 * 按 file_gain/ambient_gain 相加并饱和限幅；默认关闭（0）。
 *
 * 源耗尽：带 LOOP 时回绕；不带 LOOP 且 AMBIENT 关闭时，文件声部为静音，
 * 尾部输出随机抖动：每帧共享符号、每声道独立幅度（S16 1..4、
 * S24 256..511、S32 65536..131071）。共享符号避免 stereo→mono 下混时
 * 抵消，每声道幅度/随机低位打破 L==R 与“256 倍数”特征；幅度仍远低于
 * 可听噪声。AMBIENT 开启时尾部继续按 ambient_gain 混入真实环境声
 * （不再叠加抖动）。
 * 纯替换（AMBIENT 关闭）的文件播放段也叠加每声道独立的 runtime 域 LSB
 * 抖动（S16 ±1、S24 约 ±128、S32 约 ±32768），使 24/32-bit 输出的低位
 * 与声道差异更接近真实麦克风；该抖动经 24→16 转换后基本消失，不影响
 * 16-bit 目标 App。
 * 每次新录音前由调用方发 REWIND 把位置归零（内核不自动判断录音边界）。
 */
#define HTFG_OP_MIC_CTRL	13	/* 查询/启用/热更新/关闭 */
#define HTFG_OP_MIC_FEED	14	/* 顺序追加源 PCM 块 */
#define HTFG_OP_MIC_STATUS	15	/* 读状态/诊断计数 */

#define HTFG_MIC_F_ENABLE	(1u << 0)	/* 启用；启用时位置归零 */
#define HTFG_MIC_F_LOOP		(1u << 1)	/* 源耗尽后循环 */
#define HTFG_MIC_F_FLUSH	(1u << 2)	/* 清空已上传 PCM/位置/计数 */
#define HTFG_MIC_F_AMBIENT	(1u << 3)	/* 1=混入真实环境声；0=纯替换 */
#define HTFG_MIC_F_UPDATE	(1u << 4)	/* 热更新 flags/gain，不改启用状态/位置 */
#define HTFG_MIC_F_REWIND	(1u << 5)	/* 只把源位置归零；不改启用状态/配置 */
#define HTFG_MIC_F_ALL		(HTFG_MIC_F_ENABLE | HTFG_MIC_F_LOOP | \
				 HTFG_MIC_F_FLUSH | HTFG_MIC_F_AMBIENT | \
				 HTFG_MIC_F_UPDATE | HTFG_MIC_F_REWIND)

#define HTFG_MIC_CFG_SIZE	32	/* sizeof(struct htfg_mic_cfg) */
#define HTFG_MIC_STATUS_SIZE	160	/* sizeof(struct htfg_mic_status) */
#define HTFG_MIC_CAPACITY	(16u * 1024u * 1024u)	/* 源 PCM 容量上限 */
#define HTFG_MIC_CHUNK_MAX	(1024u * 1024u)	/* FEED 单块上限 */
#define HTFG_MIC_RATE_MIN	4000u
#define HTFG_MIC_RATE_MAX	192000u
#define HTFG_MIC_TIMEOUT_MAX_MS	(24u * 60u * 60u * 1000u)	/* 24 h */
#define HTFG_MIC_SRC_FORMAT_S16_LE 2u	/* SNDRV_PCM_FORMAT_S16_LE */

struct htfg_mic_cfg {
	uint32_t size;		/* 入：HTFG_MIC_CFG_SIZE（ABI 自检） */
	uint32_t flags;		/* 入：HTFG_MIC_F_* */
	uint32_t rate;		/* 入：源 PCM 采样率 4000..192000 */
	uint32_t channels;	/* 入：v1 只支持 1（单声道） */
	uint32_t format;	/* 入：v1 只支持 2 = SNDRV_PCM_FORMAT_S16_LE */
	uint32_t timeout_ms;	/* 入：0=不自动关闭；>0 到时自动关闭 */
	uint32_t ambient_gain;	/* 入：毫单位 0..1000；0=纯替换 */
	uint32_t file_gain;	/* 入：毫单位 0..1000；默认 1000 */
};

struct htfg_mic_status {
	uint64_t src_pos_frames;	/* 0  源已消费帧（索引） */
	uint64_t copy_calls;		/* 8  桥后处理 capture copy 次数 */
	uint64_t substituted_calls;	/* 16 实际替换次数 */
	uint64_t substituted_bytes;	/* 24 */
	uint64_t mismatch_calls;	/* 32 格式不支持（strict 静音） */
	uint64_t fault_calls;		/* 40 copy_to/from_user 失败 */
	uint64_t silence_frames;	/* 48 源耗尽补零 */
	uint64_t mmap_seen;		/* 56 capture 数据区 mmap 次数（诊断） */
	uint64_t hw_calls;		/* 64 capture hw_ptr 更新次数（诊断） */
	uint32_t size;			/* 72 = HTFG_MIC_STATUS_SIZE */
	uint32_t state;			/* 76 0=关闭 / 1=启用 */
	uint32_t flags;			/* 80 当前 HTFG_MIC_F_* */
	uint32_t src_rate;		/* 84 */
	uint32_t src_channels;		/* 88 */
	uint32_t src_format;		/* 92 */
	uint32_t staged_bytes;		/* 96 已上传源 PCM 字节数 */
	uint32_t capacity;		/* 100 HTFG_MIC_CAPACITY */
	uint32_t timeout_ms;		/* 104 */
	uint32_t timeout_left_ms;	/* 108 */
	uint32_t last_rate;		/* 112 最近一次 capture runtime 参数 */
	uint32_t last_channels;		/* 116 */
	uint32_t last_format;		/* 120 */
	uint32_t last_access;		/* 124 */
	uint32_t last_bytes;		/* 128 */
	uint32_t gen;			/* 132 配置代次 */
	uint32_t reserved0;		/* 136 */
	uint32_t reserved[5];		/* 140..159；总 160，无隐式 padding */
};

/*
 * ------------------------------------------------------------------ CAM
 * 摄像头数据替换（op 16/17/18）——阶段 0 诊断 PoC。
 *
 * 数据面钩子：Image 内 videobuf2-core.c 的 vb2_core_dqbuf() 在
 * __vb2_dqbuf() 之后调用 htg_cam_on_dqbuf()。这台机器的相机走标准
 * mtk-cam（P1）/ imgsys（P2）V4L2 + videobuf2 路径，HAL 每次
 * VIDIOC_DQBUF 都会经过该点：此时 ISP DMA 已完成、buf_finish/cache
 * 同步已完成、用户态尚未读取 buffer，可以拿到 vb2 buffer 的 vaddr 与
 * 节点 active_fmt。
 *
 * 阶段 0 只做诊断：识别 mtk-cam 队列（ops == mtk_cam_vb2_ops 或
 * mem_ops == mtk_cam_dma_contig_memops）与 imgsys 队列（ops ==
 * mtk_imgsys_vb2_video_ops），并记录**所有**经过 vb2 dqbuf 的队列
 * （未识别队列记录 q->ops 符号名），记录 dqbuf 次数、buffer 类型/大小、
 * active_fmt 的像素格式/宽高/stride、vaddr 是否可读、采样前 64 字节
 * 是否全零；不写任何相机帧。
 *
 * 全局生效（与麦克风一致）：诊断开启或后续启用替换期间，所有经过该
 * vb2 交付路径的相机流都会受影响；内核无法区分是哪个 App 打开相机。
 *
 * CAM_CTRL（op 16）：buf = struct htfg_cam_cfg、len >= 8；
 *   flags 支持 RESET / DIAG_ON / DIAG_OFF，出 count=当前是否诊断开启。
 * CAM_FEED（op 17）：ARM/OFF/STATUS = 临时写探针（填充固定值）；
 *   LIVE = 阶段 1 帧替换布防（dqbuf 处用 CAM_FRAME 上传的最新帧覆盖）。
 * CAM_STATUS（op 18）：buf = struct htfg_cam_status、
 *   len >= HTFG_CAM_STATUS_SIZE；出 count=HTFG_CAM_STATUS_SIZE。
 * CAM_FRAME（op 19）：buf = 原始 plane0 帧数据、len = 字节数；
 *   上传一帧到内核槽位，供 LIVE 替换使用。
 * CAM_TARGET（op 20）：buf = struct htfg_cam_target；查询目标 P1 队列的
 *   active_fmt/plane0_len（客户端据此缩放与打包）。
 */
#define HTFG_OP_CAM_CTRL	16	/* 查询/重置/开关诊断采样 */
#define HTFG_OP_CAM_FEED	17	/* 写探针 / 帧替换布防 */
#define HTFG_OP_CAM_STATUS	18	/* 读诊断状态 */
#define HTFG_OP_CAM_FRAME	19	/* 上传一帧原始 plane0 数据 */
#define HTFG_OP_CAM_TARGET	20	/* 查询目标队列参数 */

#define HTFG_CAM_F_RESET	(1u << 0)	/* 清零计数与队列表 */
#define HTFG_CAM_F_DIAG_ON	(1u << 1)	/* 打开诊断采样（含 vaddr 探测） */
#define HTFG_CAM_F_DIAG_OFF	(1u << 2)	/* 关闭诊断采样 */
#define HTFG_CAM_F_ALL		(HTFG_CAM_F_RESET | HTFG_CAM_F_DIAG_ON | \
				 HTFG_CAM_F_DIAG_OFF)

#define HTFG_CAM_CFG_SIZE	8	/* sizeof(struct htfg_cam_cfg) */
#define HTFG_CAM_MAX_QUEUES	32
#define HTFG_CAM_QSTAT_SIZE	96	/* sizeof(struct htfg_cam_qstat) */
#define HTFG_CAM_NAME_LEN	16
#define HTFG_CAM_STATUS_SIZE	(64 + HTFG_CAM_MAX_QUEUES * HTFG_CAM_QSTAT_SIZE)

/* qstat.kind */
#define HTFG_CAM_KIND_UNKNOWN	0	/* 未识别：记录 q->ops/mem_ops 符号名 */
#define HTFG_CAM_KIND_P1	1	/* mtk-cam（raw/mraw/yuv 节点） */
#define HTFG_CAM_KIND_P2	2	/* imgsys */

struct htfg_cam_cfg {
	uint32_t size;		/* 入：HTFG_CAM_CFG_SIZE（ABI 自检） */
	uint32_t flags;		/* 入：HTFG_CAM_F_* */
};

/* CAM_FEED（op 17）：写探针 / 帧替换布防 */
#define HTFG_CAM_FEED_SIZE	32	/* sizeof(struct htfg_cam_feed) */
#define HTFG_CAM_FEED_F_ARM	(1u << 0)	/* 布防写探针（填充 value） */
#define HTFG_CAM_FEED_F_OFF	(1u << 1)	/* 撤防 */
#define HTFG_CAM_FEED_F_STATUS	(1u << 2)	/* 查询：count=写次数 out=失败数 */
#define HTFG_CAM_FEED_F_LIVE	(1u << 3)	/* 布防帧替换（用 CAM_FRAME 的帧） */
#define HTFG_CAM_FEED_F_ALL	(HTFG_CAM_FEED_F_ARM | HTFG_CAM_FEED_F_OFF | \
				 HTFG_CAM_FEED_F_STATUS | HTFG_CAM_FEED_F_LIVE)
#define HTFG_CAM_FEED_ANY_PIPE	0xffffffffu
#define HTFG_CAM_FEED_MAX_LEN	(16u << 20)	/* offset/length 上限 */

struct htfg_cam_feed {
	uint32_t size;		/* 0  必须 = 32 */
	uint32_t flags;		/* 4  HTFG_CAM_FEED_F_* */
	uint32_t node_id;	/* 8  目标 P1 uid.id（本机预览 = yuvo-2 = 10） */
	uint32_t frames;	/* 12 覆盖/填充的 dqbuf 帧数；0 = 关闭 */
	uint32_t offset;	/* 16 写探针 plane0 内偏移（LIVE 忽略） */
	uint32_t length;	/* 20 写探针填充字节数（LIVE 忽略） */
	uint32_t value;		/* 24 写探针填充值（低 8 位；LIVE 忽略） */
	uint32_t pipe_id;	/* 28 0xffffffff = 任意 */
};

/* CAM_FRAME（op 19）：上传一帧原始 plane0 数据（紧凑/按目标布局） */
#define HTFG_CAM_FRAME_MAX	(16u << 20)	/* 单帧字节数上限 */

/* CAM_TARGET（op 20）：目标队列参数 */
#define HTFG_CAM_TARGET_SIZE	32	/* sizeof(struct htfg_cam_target) */

struct htfg_cam_target {
	uint32_t size;		/* 0  入：必须 = 32 */
	uint32_t node_id;	/* 4  入：目标 P1 uid.id；0=当前布防节点 */
	uint32_t width;		/* 8  出：active_fmt 宽 */
	uint32_t height;	/* 12 出：active_fmt 高 */
	uint32_t bytesperline;	/* 16 出：plane0 bytesperline */
	uint32_t pixfmt;	/* 20 出：fourcc */
	uint32_t plane0_len;	/* 24 出：vb->planes[0].length（上传帧建议字节数） */
	uint32_t seen;		/* 28 出：该队列 dqbuf 次数（0=尚未出现） */
};

struct htfg_cam_qstat {
	uint32_t used;		/* 0  槽位已使用 */
	uint32_t dqbuf_calls;	/* 4  该队列 dqbuf 次数 */
	uint32_t vaddr_ok;	/* 8  vaddr 可取且可读次数 */
	uint32_t vaddr_fail;	/* 12 vaddr 取/读失败次数 */
	uint32_t zero_seen;	/* 16 采样前 64 字节全零次数 */
	uint32_t type;		/* 20 vb->type */
	uint32_t memory;	/* 24 vb->memory */
	uint32_t num_planes;	/* 28 vb->num_planes */
	uint32_t pxfmt;		/* 32 active_fmt pixelformat/dataformat */
	uint32_t width;		/* 36 active_fmt 宽 */
	uint32_t height;	/* 40 active_fmt 高 */
	uint32_t bpl;		/* 44 plane_fmt[0].bytesperline */
	uint32_t sizeimage;	/* 48 plane_fmt[0].sizeimage / meta.buffersize */
	uint32_t plane0_len;	/* 52 vb->planes[0].length */
	uint32_t last_us;	/* 56 最近一次该队列 hook 耗时（微秒） */
	uint32_t pipe_id;	/* 60 mtk-cam uid.pipe_id；P2/未知为 0 */
	char     name[HTFG_CAM_NAME_LEN];	/* 64..79 P1 节点 desc.name；
						 * P2 固定 "p2-imgsys"；
						 * 未识别队列为 q->ops 符号名 */
	uint32_t kind;		/* 80 HTFG_CAM_KIND_* */
	uint32_t node_id;	/* 84 P1 uid.id；其他 0 */
	uint32_t qops_p1;	/* 88 q->ops == mtk_cam_vb2_ops */
	uint32_t qmem_p1;	/* 92 q->mem_ops == mtk_cam_dma_contig_memops */
};

struct htfg_cam_status {
	uint32_t size;		/* 0  = HTFG_CAM_STATUS_SIZE */
	uint32_t version;	/* 4  当前 2 */
	uint32_t flags;		/* 8  当前 HTFG_CAM_F_DIAG_ON 等 */
	uint32_t q_count;	/* 12 已使用队列槽位数 */
	uint32_t total_dqbuf;	/* 16 所有 vb2 dqbuf 次数（诊断期间） */
	uint32_t cam_dqbuf;	/* 20 已记录队列（P1/P2/未识别）的 dqbuf 次数 */
	uint32_t ident_p1;	/* 24 识别到的 P1 队列数（槽位新建次数） */
	uint32_t ident_p2;	/* 28 识别到的 P2 队列数 */
	uint32_t sym_p1;	/* 32 mtk_cam_dma_contig_memops 已解析 */
	uint32_t sym_p2;	/* 36 mtk_imgsys_vb2_video_ops 已解析 */
	uint32_t last_us;	/* 40 最近一次 hook 总耗时（微秒） */
	uint32_t atomic_skip;	/* 44 原子上下文跳过的 dqbuf 次数 */
	uint32_t gen;		/* 48 RESET 代次 */
	uint32_t slot_overflow;	/* 52 槽位满后未记录的 dqbuf 次数 */
	uint32_t unk_dqbuf;	/* 56 未识别队列的 dqbuf 次数 */
	uint32_t sym_p1_ops;	/* 60 mtk_cam_vb2_ops 已解析 */
	struct htfg_cam_qstat q[HTFG_CAM_MAX_QUEUES];	/* 64..3135 */
};

/*
 * ------------------------------------------------------------------ SENSOR
 * 传感器 /dev/hf_manager 读流只读诊断（Phase 0B，op 21/22）。
 *
 * 数据面钩子：Image 内 fs/read_write.c 的 vfs_read() 返回前调用
 * htg_sensor_on_read(file, buf, ret)。只在诊断开启且 file 为 hf_manager
 * 字符设备时，按 76 字节事件解析用户缓冲（只读，不修改任何字节）：
 *   struct hf_manager_event (packed, 76 bytes):
 *     s64 timestamp; u8 sensor_type; u8 accuracy; u8 action; u8 padding;
 *     s32 word[16];
 * 记录全局计数与每个 sensor_type 的 action 计数、时间戳间隔、
 * first/last word[0..7] 样本。零 printk、零新节点/线程/定时器。
 *
 * Phase 1 固定测试值改写：TEST_ON 开启后，仅对 action==0 (DATA_ACTION)
 * 的已知目标类型，按类型把已定义的 word 写成固定测试值并 copy_to_user
 * 回用户缓冲；时间戳/类型/accuracy/事件条数/未使用 word/非 DATA 事件
 * 保持原样。TEST_OFF 关闭。该模式仅用于真机链路与映射标定。
 *
 * Phase 1.5 校准扫描：SWEEP_ON 开启后，1/35/4/16/2/14 按事件时间戳
 * 秒槽循环 10 组测试向量；124 POCKET 按事件序号写 word0=0..9、
 * word1=100+idx、word2=200+idx。SWEEP_OFF 关闭。
 *
 * SENSOR_CTRL（op 21）：buf=struct htfg_sensor_cfg，len>=8；
 *   flags = RESET / DIAG_ON / DIAG_OFF / TEST_ON / TEST_OFF /
 *           SWEEP_ON / SWEEP_OFF；
 *   出 count=当前是否诊断开启。
 * SENSOR_STATUS（op 22）：buf=struct htfg_sensor_status，
 *   len>=HTFG_SENSOR_STATUS_SIZE；出 count=HTFG_SENSOR_STATUS_SIZE。
 *
 * Phase 2 前置事件注入探针（测试通道，op 23）：
 *   仅用于确认 hf_manager 客户端 FIFO 注入路径与符号解析；由读后钩子在
 *   有 hf_manager read 返回时按 period_ms 调用 hf_manager_io_report/
 *   hf_manager_find_client 注入单条 DATA_ACTION 测试事件。默认关闭，
 *   非生产 Playback。
 *   SENSOR_EVTEST（op 23）：buf=struct htfg_sensor_evtest，len>=128；
 *   flags=ON/OFF/RESET/QUERY；word[16] 原样写入合成事件；
 *   status_bits 返回 active 与符号解析/最近一次调用结果。
 */
#define HTFG_OP_SENSOR_CTRL	21	/* 查询/重置/开关读流诊断 */
#define HTFG_OP_SENSOR_STATUS	22	/* 读取传感器读流诊断状态 */
#define HTFG_OP_SENSOR_EVTEST	23	/* Phase 2 前置事件注入探针 */

#define HTFG_SENSOR_F_RESET	(1u << 0)	/* 清零计数与类型表 */
#define HTFG_SENSOR_F_DIAG_ON	(1u << 1)	/* 打开诊断采样 */
#define HTFG_SENSOR_F_DIAG_OFF	(1u << 2)	/* 关闭诊断采样 */
#define HTFG_SENSOR_F_TEST_ON	(1u << 3)	/* Phase 1 固定测试值改写开 */
#define HTFG_SENSOR_F_TEST_OFF	(1u << 4)	/* Phase 1 固定测试值改写关 */
/*
 * Phase 1.5 校准扫描（真机标定用，验证完成后关闭）：
 * 连续类 1/35/4/16/2/14 按事件时间戳每秒切换一组测试向量（10 秒循环，
 * 向量见 htg_sensor.c）；124 POCKET 按事件序号输出 word0=0..9、
 * word1=100+idx、word2=200+idx，供 App 端反推 HAL 映射。
 */
#define HTFG_SENSOR_F_SWEEP_ON	(1u << 5)	/* 校准扫描开 */
#define HTFG_SENSOR_F_SWEEP_OFF	(1u << 6)	/* 校准扫描关 */
#define HTFG_SENSOR_F_ALL	(HTFG_SENSOR_F_RESET | \
				 HTFG_SENSOR_F_DIAG_ON | \
				 HTFG_SENSOR_F_DIAG_OFF | \
				 HTFG_SENSOR_F_TEST_ON | \
				 HTFG_SENSOR_F_TEST_OFF | \
				 HTFG_SENSOR_F_SWEEP_ON | \
				 HTFG_SENSOR_F_SWEEP_OFF)

#define HTFG_SENSOR_CFG_SIZE	8	/* sizeof(struct htfg_sensor_cfg) */
#define HTFG_SENSOR_MAX_TYPES	256	/* hf_manager_event.sensor_type 为 u8 */
#define HTFG_SENSOR_ACT_NUM	7	/* action 0..6 */
#define HTFG_SENSOR_WORDS	8	/* 采样保存 word[0..7] */
#define HTFG_SENSOR_TSTAT_SIZE	168	/* sizeof(struct htfg_sensor_type_stat) */
#define HTFG_SENSOR_STATUS_SIZE	43136	/* sizeof(struct htfg_sensor_status) */

struct htfg_sensor_cfg {
	uint32_t size;		/* 入：HTFG_SENSOR_CFG_SIZE（ABI 自检） */
	uint32_t flags;		/* 入：HTFG_SENSOR_F_* */
};

struct htfg_sensor_type_stat {
	uint64_t first_ts;		/* 0  该 type 首条事件时间戳(ns) */
	uint64_t last_ts;		/* 8  该 type 末条事件时间戳(ns) */
	uint64_t min_dt_ns;		/* 16 同 type 最小正间隔 */
	uint64_t max_dt_ns;		/* 24 同 type 最大正间隔 */
	uint64_t sum_dt_ns;		/* 32 同 type 正间隔总和 */
	int32_t  first_word[HTFG_SENSOR_WORDS];	/* 40..71 首条事件 word[0..7] */
	int32_t  last_word[HTFG_SENSOR_WORDS];	/* 72..103 末条事件 word[0..7] */
	uint32_t action_count[HTFG_SENSOR_ACT_NUM]; /* 104..131 */
	uint32_t used;			/* 132 该槽位已使用 */
	uint32_t total;			/* 136 该 type 全部 action 事件数 */
	uint32_t interval_count;	/* 140 参与间隔统计的事件对数 */
	uint32_t last_action;		/* 144 末条事件 action */
	uint32_t last_accuracy;		/* 148 末条事件 accuracy */
	uint64_t last_data_ts;		/* 152 上一条 DATA_ACTION 时间戳（内部用） */
	uint64_t reserved;		/* 160 预留填 0 */
};

#define HTFG_SENSOR_EVTEST_F_ON		(1u << 0)	/* 开启注入探针 */
#define HTFG_SENSOR_EVTEST_F_OFF	(1u << 1)	/* 关闭注入探针 */
#define HTFG_SENSOR_EVTEST_F_RESET	(1u << 2)	/* 清除配置/计数 */
#define HTFG_SENSOR_EVTEST_F_QUERY	(1u << 3)	/* 只读查询当前配置/状态 */
#define HTFG_SENSOR_EVTEST_F_ALL	(HTFG_SENSOR_EVTEST_F_ON | \
					 HTFG_SENSOR_EVTEST_F_OFF | \
					 HTFG_SENSOR_EVTEST_F_RESET | \
					 HTFG_SENSOR_EVTEST_F_QUERY)

#define HTFG_SENSOR_EVTEST_ST_ACTIVE		(1u << 0)
#define HTFG_SENSOR_EVTEST_ST_SYM_HFCORE	(1u << 1)
#define HTFG_SENSOR_EVTEST_ST_SYM_FIND_CLIENT	(1u << 2)
#define HTFG_SENSOR_EVTEST_ST_SYM_FIND_MANAGER	(1u << 3)
#define HTFG_SENSOR_EVTEST_ST_SYM_IO_REPORT	(1u << 4)
#define HTFG_SENSOR_EVTEST_ST_LAST_OK		(1u << 5)
#define HTFG_SENSOR_EVTEST_ST_LAST_EAGAIN	(1u << 6)
#define HTFG_SENSOR_EVTEST_ST_LAST_NOSYM	(1u << 7)

#define HTFG_SENSOR_EVTEST_SIZE	128	/* sizeof(struct htfg_sensor_evtest) */
#define HTFG_SENSOR_HF_TYPE_MAX	125	/* hf_sensor_type 最大有效值（FLIGHT_DETECT） */

struct htfg_sensor_evtest {
	uint32_t size;			/* 0  入：HTFG_SENSOR_EVTEST_SIZE */
	uint32_t flags;			/* 4  入：ON/OFF/RESET/QUERY */
	uint32_t period_ms;		/* 8  注入最小间隔（100..600000） */
	uint32_t max_count;		/* 12 最多注入次数（0=直到 OFF） */
	uint8_t  sensor_type;		/* 16 hf_sensor_type（不是 Android 私有 type） */
	uint8_t  accuracy;		/* 17 0..3 */
	uint8_t  action;		/* 18 仅允许 DATA_ACTION(0) */
	uint8_t  reserved0;		/* 19 填 0 */
	int32_t  word[16];		/* 20..83 合成事件 word[16] */
	uint32_t status_bits;		/* 84 出：ACTIVE / SYM / LAST 位图 */
	uint32_t attempts;		/* 88 出：到期注入尝试次数 */
	uint32_t call_ok;		/* 92 出：调用返回 0 次数 */
	uint32_t eagain;		/* 96 出：调用返回 -EAGAIN 次数 */
	uint32_t no_sym;		/* 100 出：符号未解析次数 */
	uint64_t last_event_ts;		/* 104 出：最近合成事件 timestamp(ns) */
	uint64_t last_attempt_ns;	/* 112 出：最近尝试的 boottime(ns) */
	uint32_t other_err;		/* 120 出：其他负返回次数 */
	uint32_t reserved1;		/* 124 预留填 0 */
};

struct htfg_sensor_status {
	uint64_t bytes_seen;		/* 0  匹配 read 返回的总字节数 */
	uint64_t total_hook_us;		/* 8  钩子处理总耗时(us) */
	uint64_t last_hook_us;		/* 16 最近一次钩子处理耗时(us) */
	uint32_t size;			/* 24 = HTFG_SENSOR_STATUS_SIZE */
	uint32_t version;		/* 28 当前 1 */
	uint32_t flags;			/* 32 当前状态（DIAG_ON | TEST_ON） */
	uint32_t match_mode;		/* 36 0=未匹配 1=owner 2=read符号 3=fops符号 4=dentry名 */
	uint32_t hook_calls;		/* 40 匹配到的 hf_manager read 次数 */
	uint32_t events_seen;		/* 44 解析到的完整 76 字节事件数 */
	uint32_t incomplete_bytes;	/* 48 各次 read 尾部不足 76 字节的累计字节 */
	uint32_t types_seen;		/* 52 出现过的 sensor_type 数 */
	uint32_t sym_read_ok;		/* 56 hf_manager_read 符号已解析 */
	uint32_t sym_fops_ok;		/* 60 hf_manager_fops 符号已解析 */
	uint32_t last_read_ret;		/* 64 最近一次匹配 read 的返回值 */
	uint32_t last_event_type;	/* 68 最近一条事件 sensor_type */
	uint32_t last_event_action;	/* 72 最近一条事件 action */
	uint32_t last_event_accuracy;	/* 76 最近一条事件 accuracy */
	int32_t  last_event_words[HTFG_SENSOR_WORDS]; /* 80..111 最近 word[0..7] */
	uint32_t copy_faults;		/* 112 copy_from_user 失败次数 */
	uint32_t rewrite_events;	/* 116 Phase 1/1.5 改写成功事件数 */
	uint32_t rewrite_faults;	/* 120 改写 copy_to_user 失败次数 */
	uint32_t reserved;		/* 124 预留填 0 */
	struct htfg_sensor_type_stat types[HTFG_SENSOR_MAX_TYPES]; /* 128.. */
};

/*
 * Phase 2C：M2 连续时间线 chunk 播放（M3，见 sensor-phase2-step3-m3-kernel.md）。
 *
 * SENSOR_P2_CTRL（op 24）：buf=struct htfg_sensor_p2_ctrl，len>=32；
 *   cmd = START / STOP / RESET；START 要求 state==IDLE 且已 FEED 至少 1 块。
 * SENSOR_P2_FEED（op 25）：buf=完整 chunk 字节（HTGC 头+payload），len=总长
 *   （64..1MiB）；校验 magic/version/长度/CRC/块表/时间戳/连续性后入 4 槽环。
 * SENSOR_P2_STATUS（op 26）：buf=struct htfg_sensor_p2_status，len>=160。
 *
 * chunk 线格式（little-endian，布局与 M2 SensorChunk.java 一致）：
 *   64B header 见 struct htfg_sensor_p2_chunk_hdr 字段（payload_crc32 =
 *   CRC32 IEEE：crc32_le(~0u, payload, payload_length) ^ ~0u）；
 *   payload = 若干 block：16B block 头 {s32 type, s32 record_count,
 *   s32 record_size, s32 reserved}；连续块 type=android/hf 类型
 *   （1/2/3/4/9/10/11/14/15/16/20/35，record_size=40，记录 =
 *   {s64 rel_ns, s32 accuracy, s32 value_count, s32 word[6]}）；
 *   事件块 type=-1（0xFFFFFFFF，record_size=100，记录 =
 *   {s64 rel_ns, s32 android_type, s32 hf_type, s32 reporting_mode,
 *   s32 wakeup, s32 accuracy, s32 api, s32 value_count, s32 word[16]}）。
 *   数值一律为 vendor fixed-point word（内核不做浮点）。
 *
 * 播放：START 以 ktime_get_boottime_ns() 为真实锚点，虚拟时间 =
 *   base_virtual_ns + (真实事件 timestamp - anchor_real_ns)；连续块按
 *   每类型单调游标取样本改写 word[0..value_count-1]；F_EVENTS 开启时
 *   在播放期按虚拟时间经 vendor report 路径注入事件，并把真实事件型
 *   DATA 事件改写为未知 action(0xFF) 抑制。无下一块/STOP/异常 → 固定点
 *   整数轻量桥接（BRIDGING：连续类线性收敛到最新真实值）→ 透传真实。
 */
#define HTFG_OP_SENSOR_P2_CTRL		24
#define HTFG_OP_SENSOR_P2_FEED		25
#define HTFG_OP_SENSOR_P2_STATUS	26

#define HTFG_SENSOR_P2_CTRL_SIZE	32
#define HTFG_SENSOR_P2_STATUS_SIZE	160
#define HTFG_SENSOR_P2_MAX_CHUNK	(1024u * 1024u)
#define HTFG_SENSOR_P2_SLOTS		4
#define HTFG_SENSOR_P2_MAX_BLOCKS	64
#define HTFG_SENSOR_P2_INJ_RING		128

#define HTFG_SENSOR_P2_CMD_START	1
#define HTFG_SENSOR_P2_CMD_STOP		2
#define HTFG_SENSOR_P2_CMD_RESET	3

#define HTFG_SENSOR_P2_F_EVENTS		(1u << 0)

#define HTFG_SENSOR_P2_ST_IDLE		0
#define HTFG_SENSOR_P2_ST_PLAYING	1
#define HTFG_SENSOR_P2_ST_FALLBACK	2
#define HTFG_SENSOR_P2_ST_BRIDGING	3	/* M3.3 停止/耗尽轻量保底桥接中 */

#define HTFG_SENSOR_P2_SUPPRESS_ACTION	0xFF

struct htfg_sensor_p2_ctrl {
	uint32_t size;		/* 0  入：HTFG_SENSOR_P2_CTRL_SIZE */
	uint32_t cmd;		/* 4  入：CMD_* */
	uint32_t flags;		/* 8  入：F_*（仅 START） */
	uint32_t state;		/* 12 出：执行后状态 */
	int32_t  last_err;	/* 16 出：0 或负 errno */
	uint32_t ring_count;	/* 20 出：当前缓冲块数 */
	uint32_t reserved[2];	/* 24..31 填 0 */
};

struct htfg_sensor_p2_status {
	uint32_t size;			/* 0  = 160 */
	uint32_t version;		/* 4  = 1 */
	uint32_t state;			/* 8  ST_* */
	uint32_t ring_count;		/* 12 已缓冲块数 */
	uint32_t flags;			/* 16 生效中的 flags */
	int32_t  last_err;		/* 20 */
	uint32_t sym_bits;		/* 24 bit0 hfcore/1 io_report/2 find_client/3 find_manager */
	uint32_t reserved0;		/* 28 */
	uint64_t chunk_id;		/* 32 当前块 chunk_id */
	uint64_t anchor_real_ns;	/* 40 */
	uint64_t virtual_now_ns;	/* 48 最近虚拟时间(相对 chunk0 起点) */
	uint64_t last_real_ts_ns;	/* 56 */
	uint64_t fed_chunks;		/* 64 */
	uint64_t started_chunks;	/* 72 */
	uint64_t completed_chunks;	/* 80 */
	uint64_t rewritten_events;	/* 88 */
	uint64_t injected_events;	/* 96 */
	uint64_t suppressed_events;	/* 104 */
	uint64_t inject_fail;		/* 112 */
	uint64_t feed_fail;		/* 120 */
	uint64_t underrun;		/* 128 */
	uint64_t skipped_stale;		/* 136 */
	uint64_t last_feed_ts_ns;	/* 144 */
	uint64_t reserved1;		/* 152 */
};

#ifdef __KERNEL__
struct snd_pcm_substream;
struct vb2_buffer;
struct file;

void htg_sensor_on_read(struct file *file, char __user *buf, ssize_t ret);
void htg_mic_post_copy(struct snd_pcm_substream *substream, void __user *buf,
		       unsigned long bytes);
void htg_mic_note_mmap(struct snd_pcm_substream *substream);
void htg_mic_note_hw(struct snd_pcm_substream *substream);
void htg_cam_on_dqbuf(struct vb2_buffer *vb);

long htfg_kernel_entry(unsigned long arg2, unsigned long arg3,
		unsigned long arg4, unsigned long arg5);
#endif

#endif /* _LINUX_HTFG_H */
