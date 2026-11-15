// SPDX-License-Identifier: GPL-2.0
/*
 * HTFG clean 内核：区域抓帧模块（prctl op 7/8/9 的内核实现）。
 *
 * 目标：把 Stage 2A / Phase 2 已验证的 vendor CWB/WDMA 抓帧，做成签名门禁
 * prctl 通道的原语（无 debugfs、无 proc/sysfs、零 printk），并支持按坐标
 * 只抓屏幕上的指定矩形：
 *   - SCREEN_CAPTURE 触发一次矩形抓取到内核缓冲；
 *   - SCREEN_READ 按偏移分块读回；
 *   - SCREEN_FREE 使当前帧失效（内核缓冲不释放，防在途 WDMA/memcpy UAF）。
 *
 * 机制（证据与细节见 HTFG_Kernel_Original_Screenshot/docs/Stage2_设计.md）：
 *   - mediatek-drm.ko 是 vendor 模块，CWB 辅助函数未导出；用
 *     kallsyms_lookup_name() 解析 drm_dev / mtk_drm_cwb_enable /
 *     mtk_drm_gem_create / mtk_drm_framebuffer_create / mtk_drm_driver。
 *   - cwb_info 位于 crtc + 0x1388（由设备上的 mediatek-drm.ko 反汇编确认）。
 *   - 首次 enable 让 vendor 建 cwb_info 和两个 128 宽 stock 缓冲；随后替换为
 *     两个全屏 MTK GEM framebuffer（固定上限，只分配一次），旧 stock fb 保留
 *     不释放，再次 enable 并等 copy_done。
 *   - 区域抓取：每次把两个 buffer 的 dst_roi 设为请求矩形；vendor 的
 *     _mtk_crtc_cwb_addon_module_connect() 用它编程 WDMA 的 CLIP_COORD /
 *     CLIP_SIZE（源画面上的裁剪窗口），pitch = dst_roi.width * 3，
 *     give_buf()/copy_buf() 只把 copy_w*copy_h*3 字节拷到 user_buffer。
 *     所以 GEM 缓冲只需保持全屏大小（固定上限），区域无需重新分配。
 *   - PPM 采用固定上限槽位：第一槽首帧分配，第二槽首次超时才惰性分配；
 *     两槽都不释放（避免在途 vendor memcpy UAF），并用每槽 inflight 标记
 *     隔离迟到 copy_done，防止串帧。
 *   - 零 printk；不建任何设备节点 / proc / sysfs / debugfs 条目。
 */

#include <linux/kernel.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/vmalloc.h>
#include <linux/kallsyms.h>
#include <linux/dma-mapping.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/jiffies.h>
#include <linux/overflow.h>
#include <linux/limits.h>
#include <linux/build_bug.h>
#include <linux/stddef.h>
#include <asm/barrier.h>
#include <drm/drm_crtc.h>
#include <drm/drm_gem.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_modeset_lock.h>

#include "htg_screen.h"

/*
 * Compile-time layout guard: the vendor module kzallocs 0xB0 bytes for
 * cwb_info and stores funcs at 0xA8 / type at 0xA0 (seen in the
 * mtk_drm_cwb_enable disassembly).  If this ever stops matching, build fails
 * instead of corrupting memory at runtime.
 */
static_assert(sizeof(struct mtk_cwb_info) == 0xB0,
	      "struct mtk_cwb_info layout differs from the vendor module");
static_assert(offsetof(struct mtk_cwb_info, buffer) == 0x20,
	      "struct mtk_cwb_info buffer offset mismatch");
static_assert(offsetof(struct mtk_cwb_info, type) == 0xA0,
	      "struct mtk_cwb_info type offset mismatch");
static_assert(offsetof(struct mtk_cwb_info, funcs) == 0xA8,
	      "struct mtk_cwb_info funcs offset mismatch");

#define HTG_SCREEN_WAIT_MS	1200	/* SCREEN_CAPTURE 等待 copy_done 上限 */
#define HTG_DISABLE_GRACE_MS	100
#define HTG_WARMUP_MS		200	/* 预热等待上限（轮询不到就绪时按老逻辑继续） */
#define HTG_WARMUP_POLL_MS	5	/* 预热轮询间隔：copy_w/copy_h 就绪即提前继续 */

/*
 * 固定分配上限 = 本机面板最大模式（1080x2412）。与 vendor 0x1388 /
 * 结构体布局一样，是 ROM 常量：换机型/面板必须同步更新并重新校准。
 * 首帧按此上限一次性分配，之后不再随模式/区域重分配；当前模式超过
 * 该上限时 fail-closed（-ENODEV），不按错误尺寸抓帧。
 */
#define HTG_SCREEN_MAX_W	1080
#define HTG_SCREEN_MAX_H	2412

typedef bool (*htg_cwb_enable_fn)(int en,
				  const struct mtk_cwb_funcs *funcs,
				  enum CWB_BUFFER_TYPE type);
typedef struct mtk_drm_gem_obj *(*htg_gem_create_fn)(struct drm_device *dev,
						     size_t size,
						     bool alloc_kmap);
typedef struct drm_framebuffer *(*htg_fb_create_fn)(struct drm_device *dev,
						    const struct drm_mode_fb_cmd2 *mode,
						    struct drm_gem_object *obj);

/*
 * PPM 拷贝槽：每槽独立 inflight 标记。只有前一次 vendor 回调已到达
 * （inflight 已清除）的槽才会被重新武装；迟到的 copy_done 因此不可能
 * 完成下一帧。第二槽在首次超时后惰性分配。
 */
struct htg_ppm_slot {
	void *buf;
	bool inflight;
};

struct htg_screen {
	struct mutex lock;
	bool symbols_ok;
	htg_cwb_enable_fn cwb_enable;
	htg_gem_create_fn gem_create;
	htg_fb_create_fn fb_create;
	struct drm_driver *mtk_driver;
	struct drm_device *dev;
	struct drm_crtc *crtc;
	struct mtk_cwb_info *cwb_info;
	/* Stock 128-wide framebuffers; kept alive on purpose (never freed here). */
	struct drm_framebuffer *old_fb[2];
	/* Our fixed-cap (full screen) framebuffers. */
	struct drm_framebuffer *full_fb[2];
	void *full_kvaddr[2];
	dma_addr_t full_dma[2];
	/* PPM copies of the last frame; never freed while alive. */
	struct htg_ppm_slot ppm[2];
	size_t ppm_len;		/* 每槽容量（固定全屏上限） */
	unsigned int ppm_cur;	/* 最近一次成功帧的槽 */
	unsigned int ppm_arm;	/* 本次武装的槽 */
	/* Allocated framebuffer size (fixed max cap). */
	unsigned int width;
	unsigned int height;
	/* Current frame geometry (the requested rect). */
	unsigned int rect_x;
	unsigned int rect_y;
	unsigned int rect_w;
	unsigned int rect_h;
	size_t frame_len;
	bool frame_valid;
	bool waiting;
};

static struct htg_screen htg;
static struct completion htg_copy_done;

/*
 * DRM_FORMAT_RGB888 stores 24-bit little-endian R:G:B, so the vendor CWB
 * writes B,G,R in memory while PPM expects R,G,B.  Swap in place once, in
 * the completion callback, before userspace can read the frame; readers
 * then get byte-exact data with any read size.  A later capture overwrites
 * the buffer with fresh vendor bytes before the next swap.
 */
static void htg_swap_rb(u8 *buf, size_t len)
{
	size_t i;
	u8 t;

	for (i = 0; i + 2 < len; i += 3) {
		t = buf[i];
		buf[i] = buf[i + 2];
		buf[i + 2] = t;
	}
}

/*
 * Called by the vendor monitor thread after mtk_drm_cwb_copy_buf() finished.
 * Do NOT annotate with __nocfi: this function is the callee of a CFI-checked
 * indirect call from mediatek-drm.ko and must carry the canonical type
 * "void (void *, enum CWB_BUFFER_TYPE)".
 */
static void htg_screen_copy_done(void *buffer, enum CWB_BUFFER_TYPE type)
{
	size_t len;
	unsigned int idx;
	void *cur;
	int i;

	/*
	 * 先按 buffer 找到槽并清 inflight：迟到的回调也要释放它，
	 * 否则该槽会永久隔离。
	 */
	for (i = 0; i < 2; i++) {
		if (buffer == READ_ONCE(htg.ppm[i].buf)) {
			WRITE_ONCE(htg.ppm[i].inflight, false);
			break;
		}
	}

	if (!READ_ONCE(htg.waiting))
		return;
	idx = READ_ONCE(htg.ppm_arm);
	if (idx >= 2)
		return;
	cur = READ_ONCE(htg.ppm[idx].buf);
	if (buffer != cur)
		return;

	len = min_t(size_t, READ_ONCE(htg.frame_len), READ_ONCE(htg.ppm_len));
	if (cur && len)
		htg_swap_rb(cur, len);
	WRITE_ONCE(htg.waiting, false);
	complete(&htg_copy_done);
}

static const struct mtk_cwb_funcs htg_cwb_funcs = {
	.get_buffer = NULL,
	.copy_done = htg_screen_copy_done,
};

/*
 * __nocfi: the callee lives in the vendor module, outside the built-in CFI
 * type space.  These wrappers are the only places that call vendor function
 * pointers.
 */
static noinline __nocfi bool
htg_cwb_enable_call(htg_cwb_enable_fn fn, int en,
		    const struct mtk_cwb_funcs *funcs)
{
	return fn(en, funcs, IMAGE_ONLY);
}

static noinline __nocfi struct mtk_drm_gem_obj *
htg_gem_create_call(htg_gem_create_fn fn, struct drm_device *dev, size_t size)
{
	return fn(dev, size, true);
}

static noinline __nocfi struct drm_framebuffer *
htg_fb_create_call(htg_fb_create_fn fn, struct drm_device *dev,
		   const struct drm_mode_fb_cmd2 *mode,
		   struct drm_gem_object *obj)
{
	return fn(dev, mode, obj);
}

static int htg_resolve_symbols(struct htg_screen *s)
{
	struct drm_device *dev;
	unsigned long drm_dev_sym;
	unsigned long mtk_driver_sym;
	union {
		unsigned long addr;
		htg_cwb_enable_fn fn;
	} enable;
	union {
		unsigned long addr;
		htg_gem_create_fn fn;
	} gem;
	union {
		unsigned long addr;
		htg_fb_create_fn fn;
	} fb;

	if (s->symbols_ok)
		return 0;

	drm_dev_sym = kallsyms_lookup_name("drm_dev");
	if (!drm_dev_sym)
		return -ENODEV;
	dev = READ_ONCE(*(struct drm_device **)drm_dev_sym);
	if (IS_ERR_OR_NULL(dev))
		return -ENODEV;

	enable.addr = kallsyms_lookup_name("mtk_drm_cwb_enable");
	gem.addr = kallsyms_lookup_name("mtk_drm_gem_create");
	fb.addr = kallsyms_lookup_name("mtk_drm_framebuffer_create");
	mtk_driver_sym = kallsyms_lookup_name("mtk_drm_driver");
	if (!enable.addr || !gem.addr || !fb.addr || !mtk_driver_sym)
		return -ENODEV;

	/*
	 * Guard against a same-named drm_dev in another module: the device's
	 * drm_driver pointer must be mediatek-drm's own mtk_drm_driver.
	 */
	if (dev->driver != (struct drm_driver *)mtk_driver_sym)
		return -ENODEV;

	s->cwb_enable = enable.fn;
	s->gem_create = gem.fn;
	s->fb_create = fb.fn;
	s->mtk_driver = dev->driver;
	s->dev = dev;
	s->symbols_ok = true;
	return 0;
}

static int htg_pick_crtc(struct htg_screen *s)
{
	struct drm_device *dev = s->dev;

	if (list_empty(&dev->mode_config.crtc_list))
		return -ENODEV;
	s->crtc = list_first_entry(&dev->mode_config.crtc_list,
				   struct drm_crtc, head);
	/* vendor _mtk_crtc_cwb_addon_module_connect() 只对 CRTC0 生效 */
	if (IS_ERR_OR_NULL(s->crtc) || drm_crtc_index(s->crtc) != 0)
		return -ENODEV;
	return 0;
}

static int htg_crtc_mode(struct htg_screen *s, unsigned int *w, unsigned int *h)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *state;
	int ret;

	/*
	 * crtc->state 由 modeset 锁保护；并发 atomic commit 可能替换/释放
	 * 旧 state，无锁解引用有 UAF 读风险。这里持锁取快照，出锁后只用
	 * 局部 w/h，不再保留 state 指针。
	 */
	drm_modeset_acquire_init(&ctx, 0);
	ret = drm_modeset_lock(&s->crtc->mutex, &ctx);
	if (ret) {
		drm_modeset_acquire_fini(&ctx);
		return ret;
	}

	state = s->crtc->state;
	if (!state || !state->active ||
	    !state->adjusted_mode.hdisplay || !state->adjusted_mode.vdisplay) {
		ret = -ENODEV;
		goto out;
	}
	*w = state->adjusted_mode.hdisplay;
	*h = state->adjusted_mode.vdisplay;
	ret = 0;

out:
	drm_modeset_unlock(&s->crtc->mutex);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

static struct mtk_cwb_info *htg_get_cwb_info(struct htg_screen *s)
{
	return READ_ONCE(*(struct mtk_cwb_info **)
			 ((char *)s->crtc + HTFG_CWB_INFO_OFFSET));
}

static void htg_free_full_buffers(struct htg_screen *s)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (s->full_fb[i]) {
			drm_framebuffer_put(s->full_fb[i]);
			s->full_fb[i] = NULL;
		}
		s->full_kvaddr[i] = NULL;
		s->full_dma[i] = 0;
	}
}

/*
 * Fixed cap = 本机面板最大模式（HTG_SCREEN_MAX_W x HTG_SCREEN_MAX_H）。
 * 首帧一次性分配 2xGEM + 1xPPM；之后区域/模式变化只改 dst_roi，
 * GEM/PPM 不再重分配。当前模式超过上限由 htg_prepare() 直接 -ENODEV。
 */
static int htg_alloc_full_buffers(struct htg_screen *s)
{
	const unsigned int w = HTG_SCREEN_MAX_W;
	const unsigned int h = HTG_SCREEN_MAX_H;
	struct drm_mode_fb_cmd2 mode = {0};
	struct mtk_drm_gem_obj *gem;
	struct drm_framebuffer *fb;
	size_t size;
	int i, ret = -ENOMEM;

	if (check_mul_overflow((size_t)w, (size_t)h, &size) ||
	    check_mul_overflow(size, (size_t)3, &size))
		return -EINVAL;

	mode.width = w;
	mode.height = h;
	mode.pixel_format = DRM_FORMAT_RGB888;
	mode.pitches[0] = w * 3;

	for (i = 0; i < 2; i++) {
		gem = htg_gem_create_call(s->gem_create, s->dev, size);
		if (IS_ERR_OR_NULL(gem)) {
			ret = gem ? PTR_ERR(gem) : -ENOMEM;
			goto fail;
		}
		/* Layout sanity: alloc_kmap=true must give kvaddr, DMA must exist. */
		if (!gem->kvaddr || !gem->dma_addr) {
			drm_gem_object_put(&gem->base);
			ret = -EINVAL;
			goto fail;
		}
		/*
		 * mtk_drm_framebuffer_create() takes over the GEM reference:
		 * its destroy callback drops it.  Do not put it here again.
		 */
		fb = htg_fb_create_call(s->fb_create, s->dev, &mode, &gem->base);
		if (IS_ERR_OR_NULL(fb)) {
			drm_gem_object_put(&gem->base);
			ret = fb ? PTR_ERR(fb) : -ENOMEM;
			goto fail;
		}
		s->full_fb[i] = fb;
		s->full_kvaddr[i] = gem->kvaddr;
		s->full_dma[i] = gem->dma_addr;
	}

	s->ppm_len = size;
	s->ppm[0].buf = vmalloc(size);
	if (!s->ppm[0].buf) {
		ret = -ENOMEM;
		goto fail;
	}
	s->ppm[0].inflight = false;
	s->width = w;
	s->height = h;
	return 0;

fail:
	htg_free_full_buffers(s);
	s->ppm_len = 0;
	return ret;
}

/* 第二 PPM 槽：只在首次超时后分配；容量与第一槽相同。 */
static int htg_alloc_second_ppm(struct htg_screen *s)
{
	if (s->ppm[1].buf)
		return 0;
	if (!s->ppm_len)
		return -ENOMEM;
	s->ppm[1].buf = vmalloc(s->ppm_len);
	if (!s->ppm[1].buf)
		return -ENOMEM;
	s->ppm[1].inflight = false;
	return 0;
}

/*
 * Point cwb_info at our full-screen buffers and set the requested capture
 * rect.  The stock buffers are saved the first time and deliberately not
 * freed; an in-flight WDMA write may still be targeting them.
 */
static void htg_point_buffers(struct htg_screen *s)
{
	struct mtk_cwb_info *info = s->cwb_info;
	int i;

	for (i = 0; i < 2; i++) {
		if (!s->old_fb[i] && info->buffer[i].fb != s->full_fb[i])
			s->old_fb[i] = info->buffer[i].fb;
		info->buffer[i].fb = s->full_fb[i];
		info->buffer[i].addr_mva = s->full_dma[i];
		info->buffer[i].addr_va = (u64)s->full_kvaddr[i];
		info->buffer[i].dst_roi.x = s->rect_x;
		info->buffer[i].dst_roi.y = s->rect_y;
		info->buffer[i].dst_roi.width = s->rect_w;
		info->buffer[i].dst_roi.height = s->rect_h;
		info->buffer[i].timestamp = 0;
	}
	info->copy_w = 0;
	info->copy_h = 0;
}

static int htg_prepare(struct htg_screen *s)
{
	struct mtk_cwb_info *info;
	unsigned int w, h, w2, h2;
	uint64_t x, y, rw, rh;
	size_t frame_len;
	int ret;

	ret = htg_resolve_symbols(s);
	if (ret)
		return ret;

	if (!s->crtc) {
		ret = htg_pick_crtc(s);
		if (ret)
			return ret;
	}

	ret = htg_crtc_mode(s, &w, &h);
	if (ret)
		return ret;

	/* 固定分配上限：超过本机面板最大模式时 fail-closed。 */
	if (w > HTG_SCREEN_MAX_W || h > HTG_SCREEN_MAX_H)
		return -ENODEV;

	/* Normalize and validate the requested rect against the live mode. */
	x = s->rect_x;
	y = s->rect_y;
	rw = s->rect_w ? s->rect_w : (uint64_t)w - x;
	rh = s->rect_h ? s->rect_h : (uint64_t)h - y;
	if (x >= w || y >= h || !rw || !rh ||
	    x + rw > w || y + rh > h)
		return -EINVAL;
	if (check_mul_overflow((size_t)rw, (size_t)rh, &frame_len) ||
	    check_mul_overflow(frame_len, (size_t)3, &frame_len))
		return -EINVAL;

	info = htg_get_cwb_info(s);
	if (!info || !info->buffer[0].fb) {
		/*
		 * First enable: let the vendor allocate cwb_info and the two
		 * 128-wide stock buffers.  mtk_drm_cwb_info_init() needs a valid
		 * crtc->state (checked above).
		 */
		if (!htg_cwb_enable_call(s->cwb_enable, 1, NULL))
			return -ENODEV;

		info = htg_get_cwb_info(s);
		if (!info) {
			htg_cwb_enable_call(s->cwb_enable, 0, NULL);
			return -ENODEV;
		}
		if (!info->enable || !info->comp ||
		    !info->buffer[0].dst_roi.width ||
		    info->buffer[0].dst_roi.width > 128 ||
		    !info->buffer[0].dst_roi.height ||
		    !info->buffer[0].fb || !info->buffer[0].addr_va ||
		    !info->buffer[0].addr_mva) {
			/* Wrong cwb_info offset / not CRTC0 / stock init failed. */
			htg_cwb_enable_call(s->cwb_enable, 0, NULL);
			return -EINVAL;
		}
		htg_cwb_enable_call(s->cwb_enable, 0, NULL);
		/* Let any WDMA write to the stock buffers finish. */
		msleep(HTG_DISABLE_GRACE_MS);
	}
	s->cwb_info = info;

	/*
	 * Never touch buffer pointers while CWB is still enabled (possible if
	 * a stock client left it on).  mtk_drm_cwb_enable(1) would return early
	 * later and would not install our funcs/user_buffer either.
	 */
	if (READ_ONCE(info->enable)) {
		htg_cwb_enable_call(s->cwb_enable, 0, NULL);
		msleep(HTG_DISABLE_GRACE_MS);
	}

	/* comp is needed by mtk_drm_cwb_give_buf() to program the next WDMA addr. */
	if (!info->comp || !info->buffer[0].fb || !info->buffer[1].fb)
		return -EINVAL;

	/*
	 * Before we replace anything, the buffers must still be the vendor's
	 * stock ones.  This doubles as a layout/offset sanity check when a
	 * stock client created cwb_info before us.
	 */
	if (!s->full_fb[0] &&
	    (!info->buffer[0].dst_roi.width ||
	     info->buffer[0].dst_roi.width > 128 ||
	     !info->buffer[0].dst_roi.height ||
	     !info->buffer[0].addr_va || !info->buffer[0].addr_mva))
		return -EINVAL;

	if (!s->full_fb[0] || !s->full_fb[1]) {
		ret = htg_alloc_full_buffers(s);
		if (ret)
			return ret;
	}

	/* frame_len 只在容量确认后生效；READ 另有一道 ppm_len 上界。 */
	if (frame_len > s->ppm_len)
		return -EIO;

	/*
	 * 分配后再次确认模式未变；变了就 -EAGAIN 让调用方按新模式重试，
	 * 避免按旧模式编程 WDMA / 校验矩形。
	 */
	ret = htg_crtc_mode(s, &w2, &h2);
	if (ret)
		return ret;
	if (w2 != w || h2 != h)
		return -EAGAIN;

	s->rect_x = (unsigned int)x;
	s->rect_y = (unsigned int)y;
	s->rect_w = (unsigned int)rw;
	s->rect_h = (unsigned int)rh;
	s->frame_len = frame_len;
	htg_point_buffers(s);
	return 0;
}

static int htg_capture(struct htg_screen *s)
{
	struct mtk_cwb_info *info = s->cwb_info;
	unsigned long waited;
	unsigned long warmup_end;
	int arm = -1;
	int i;

	if (!info)
		return -ENODEV;

	/*
	 * If CWB is somehow already enabled (leftover from a stock client),
	 * turn it off first: mtk_drm_cwb_enable(1) returns early when
	 * enable == 1 and would not install our funcs/user_buffer.
	 */
	if (READ_ONCE(info->enable)) {
		htg_cwb_enable_call(s->cwb_enable, 0, NULL);
		msleep(HTG_DISABLE_GRACE_MS);
	}

	s->frame_valid = false;
	info->copy_w = 0;
	info->copy_h = 0;
	info->user_buffer = NULL;
	info->type = IMAGE_ONLY;

	/*
	 * 选一个“没有在途 vendor 拷贝”的 PPM 槽。
	 * 两槽都在途（上一次超时的回调还没来）时返回 -EAGAIN：
	 * 宁可让调用方重试/超时，也不把新帧写进可能被迟到的
	 * copy_done 误判的槽。
	 */
	for (i = 0; i < 2; i++) {
		if (s->ppm[i].buf && !READ_ONCE(s->ppm[i].inflight)) {
			arm = i;
			break;
		}
	}
	if (arm < 0)
		return -EAGAIN;
	s->ppm_arm = (unsigned int)arm;

	/*
	 * Warm-up: connect the CWB path while user_buffer is NULL.
	 *
	 * give_buf() returns before touching the next-buffer address when
	 * user_buffer is NULL, so the WDMA keeps writing the same buffer and
	 * copy_w/copy_h settle at the requested rect.  We then arm the copy
	 * for one frame.
	 *
	 * This also sidesteps the vendor's dual-pipe next-address handling
	 * (give_buf() uses the same base address for both pipes instead of
	 * adding the right-half offset); we only need the frame that the path
	 * connect configured, not the alternated next buffer.
	 *
	 * The wait is a bounded poll instead of a fixed sleep: copy_w/copy_h
	 * are refreshed on every SOF from the WDMA CLIP_SIZE register (vendor
	 * MUTEX IRQ -> mtk_drm_cwb_backup_copy_size), independent of
	 * user_buffer, so them reaching the requested rect proves the CWB
	 * path has been programmed for this rect.  Proceed as soon as that
	 * happens; if it never settles, continue after HTG_WARMUP_MS exactly
	 * like the old fixed sleep.
	 *
	 * Bound the loop by wall clock, not by iteration count: at HZ=250
	 * msleep(5) actually sleeps ~3 jiffies (~12 ms), so counting
	 * iterations would overshoot HTG_WARMUP_MS badly on the no-commit
	 * (timeout) path.
	 * READ_ONCE: the vendor updates these fields from IRQ context.
	 */
	if (!htg_cwb_enable_call(s->cwb_enable, 1, &htg_cwb_funcs))
		return -ENODEV;
	warmup_end = jiffies + msecs_to_jiffies(HTG_WARMUP_MS);
	while (time_before(jiffies, warmup_end)) {
		if (READ_ONCE(info->copy_w) == s->rect_w &&
		    READ_ONCE(info->copy_h) == s->rect_h)
			break;
		msleep(HTG_WARMUP_POLL_MS);
	}

	reinit_completion(&htg_copy_done);
	WRITE_ONCE(s->waiting, true);
	WRITE_ONCE(s->ppm[arm].inflight, true);
	/* Make sure waiting/inflight stores are visible before arming. */
	smp_wmb();
	info->user_buffer = s->ppm[arm].buf;

	waited = wait_for_completion_timeout(&htg_copy_done,
					     msecs_to_jiffies(HTG_SCREEN_WAIT_MS));
	/* Disable on every path; the CWB path disconnect follows the next commit. */
	htg_cwb_enable_call(s->cwb_enable, 0, &htg_cwb_funcs);

	if (!waited) {
		WRITE_ONCE(s->waiting, false);
		/* Let an in-flight vendor memcpy finish before the next capture. */
		msleep(HTG_DISABLE_GRACE_MS);
		info->user_buffer = NULL;
		/*
		 * 该槽保持 inflight（回调可能仍在路上）。分配第二槽，
		 * 让下一次抓帧可以换槽继续；若回调已在 grace 内到达
		 * （inflight 已清）则不必多占 7.8MB。
		 */
		if (READ_ONCE(s->ppm[arm].inflight))
			htg_alloc_second_ppm(s);
		return -ETIMEDOUT;
	}

	if (info->copy_w != s->rect_w || info->copy_h != s->rect_h) {
		info->user_buffer = NULL;
		return -EIO;
	}

	s->ppm_cur = (unsigned int)arm;
	s->frame_valid = true;
	return 0;
}


/* ============================================================ op 入口 */

int htg_screen_init(void)
{
	memset(&htg, 0, sizeof(htg));
	mutex_init(&htg.lock);
	init_completion(&htg_copy_done);
	return 0;
}

/*
 * noinline: keep the symbol in System.map so the post-build verifier can
 * prove the new object file actually got linked into the Image.
 */
noinline int htg_screen_capture(struct htfg_screen_info *info)
{
	int ret;

	if (!info)
		return -EINVAL;

	mutex_lock(&htg.lock);
	htg.rect_x = info->x;
	htg.rect_y = info->y;
	htg.rect_w = info->width;
	htg.rect_h = info->height;
	ret = htg_prepare(&htg);
	if (!ret)
		ret = htg_capture(&htg);
	if (ret) {
		/*
		 * prepare/capture 任一失败都让旧帧失效：不能让 READ 用
		 * 旧的 frame_len/内容继续读出“半新半旧”的帧。
		 */
		htg.frame_valid = false;
		htg.frame_len = 0;
	} else {
		info->x = htg.rect_x;
		info->y = htg.rect_y;
		info->width = htg.rect_w;
		info->height = htg.rect_h;
		info->stride = htg.rect_w * 3;
		info->format = HTFG_SCREEN_FORMAT_RGB888;
		info->size = (uint32_t)htg.frame_len;
		info->status = 0;
	}
	mutex_unlock(&htg.lock);
	return ret;
}

int htg_screen_read(uint64_t offset, void __user *ubuf, uint32_t len,
		    uint32_t *copied)
{
	size_t n, limit;
	void *base;
	int ret = 0;

	if (!ubuf || !len || !copied)
		return -EINVAL;
	*copied = 0;

	mutex_lock(&htg.lock);
	if (!htg.frame_valid || htg.ppm_cur >= 2) {
		ret = -EAGAIN;
		goto out;
	}
	base = htg.ppm[htg.ppm_cur].buf;
	if (!base) {
		ret = -EAGAIN;
		goto out;
	}
	/* ppm_len 是硬容量上界；frame_len 即使异常也不能越界。 */
	limit = min_t(size_t, htg.frame_len, htg.ppm_len);
	if (offset >= (uint64_t)limit) {
		ret = -EINVAL;
		goto out;
	}
	n = min_t(size_t, len, limit - (size_t)offset);
	if (copy_to_user(ubuf, (const u8 *)base + (size_t)offset, n)) {
		ret = -EFAULT;
		goto out;
	}
	*copied = (uint32_t)n;

out:
	mutex_unlock(&htg.lock);
	return ret;
}

void htg_screen_free(void)
{
	mutex_lock(&htg.lock);
	htg.frame_valid = false;
	htg.frame_len = 0;
	mutex_unlock(&htg.lock);
}
