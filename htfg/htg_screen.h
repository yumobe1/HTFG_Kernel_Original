/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTFG clean 内核：区域抓帧模块的私有定义（vendor 结构体副本）。
 *
 * 放置位置：内核树的 drivers/htfg/htg_screen.h（随 htfg/ 注入）。
 *
 * 本文件的结构体是设备上 vendor mediatek-drm.ko 定义的逐字节副本，来源为
 * OnePlusOSS android_kernel_5.10_oneplus_mt6895（oneplus/mt6895_v_15.0.0_ace_race，
 * drivers/gpu/drm/mediatek/mediatek_v2/mtk_drm_crtc.h / mtk_drm_gem.h），
 * 并已用设备上的 mediatek-drm.ko 反汇编核对（2026-11-11）：
 *   - struct mtk_cwb_info 大小 0xB0，buffer@0x20、type@0xA0、funcs@0xA8；
 *   - cwb_info = *(void **)((char *)crtc + 0x1388)
 *     （mtk_drm_cwb_enable 里 crtc_list.next 减 0x10 后 +0x1378）。
 * 换 ROM/OTA 后必须重新提取并反汇编核对，否则不要启用本模块。
 *
 * CFI：vendor 模块内 copy_done 的规范类型是
 *   void (void *, enum CWB_BUFFER_TYPE)
 * 枚举标签、顺序与函数签名必须严格一致，否则 vendor 的间接调用会触发
 * CFI trap。反向（本驱动调 vendor 函数指针）在 htg_screen.c 里用 __nocfi
 * 包装。
 */
#ifndef HTFG_SCREEN_H
#define HTFG_SCREEN_H

#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/dma-mapping.h>
#include <linux/htfg.h>
#include <drm/drm_gem.h>
#include <drm/drm_framebuffer.h>

#define HTFG_CWB_INFO_OFFSET	0x1388

struct mtk_rect {
	int x;
	int y;
	int width;
	int height;
};

enum CWB_BUFFER_TYPE {
	IMAGE_ONLY,
	CARRY_METADATA,
	BUFFER_TYPE_NR,
};

/* Layout only: the actual vendor enumerator values are irrelevant here. */
enum addon_scenario {
	ADDON_SCN_NONE = 0,
};

struct mtk_cwb_buffer_info {
	struct mtk_rect dst_roi;
	dma_addr_t addr_mva;
	u64 addr_va;
	struct drm_framebuffer *fb;
	unsigned long long timestamp;
};

struct mtk_cwb_funcs {
	void (*get_buffer)(void **buffer);
	void (*copy_done)(void *buffer, enum CWB_BUFFER_TYPE type);
};

struct mtk_ddp_comp;

struct mtk_cwb_info {
	unsigned int enable;
	struct mtk_rect src_roi;
	unsigned int count;
	bool is_sec;
	unsigned int buf_idx;
	struct mtk_cwb_buffer_info buffer[2];
	unsigned int copy_w;
	unsigned int copy_h;
	enum addon_scenario scn;
	struct mtk_ddp_comp *comp;
	void *user_buffer;
	enum CWB_BUFFER_TYPE type;
	const struct mtk_cwb_funcs *funcs;
};

struct mtk_drm_gem_obj {
	struct drm_gem_object base;
	void *cookie;
	void *kvaddr;
	dma_addr_t dma_addr;
	size_t size;
	unsigned long dma_attrs;
	struct sg_table *sg;
	bool sec;
	bool is_dumb;
};

/* 抓帧模块入口（htfg.c 调用；协议定义见 <linux/htfg.h> 的 SCREEN 段） */
int htg_screen_init(void);
int htg_screen_capture(struct htfg_screen_info *info);
int htg_screen_read(uint64_t offset, void __user *ubuf, uint32_t len,
		    uint32_t *copied);
void htg_screen_free(void);

#endif /* HTFG_SCREEN_H */
