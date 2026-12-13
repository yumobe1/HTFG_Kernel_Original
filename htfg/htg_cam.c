// SPDX-License-Identifier: GPL-2.0
/*
 * HTFG camera-substitution diagnostics (phase 0).
 *
 * Data-plane hook: a direct call inserted into vb2_core_dqbuf()
 * (drivers/media/common/videobuf2/videobuf2-core.c) right after
 * __vb2_dqbuf(vb).  On this device the camera HAL uses the standard
 * mtk-cam (P1) / imgsys (P2) V4L2 + videobuf2 path, so every
 * VIDIOC_DQBUF passes here after the ISP DMA has completed, after the
 * buf_finish/cache sync and before userspace can read the buffer.
 *
 * Phase 0 diagnostics are read-only: they identify the camera queues,
 * count dqbuf calls and sample the node active_fmt plus the buffer vaddr.
 * The optional CAM_FEED probe (op 17) is the only writer: when armed it
 * fills a bounded range of the selected P1 frame and cleans the cache for
 * the device; it disarms itself after the configured frame count.
 *
 * Zero printk / zero new files, devices, proc or sysfs entries.  The
 * hook runs in process context (dqbuf); when diagnostics are off it is a
 * single branch.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/interrupt.h>
#include <linux/preempt.h>
#include <linux/string.h>
#include <linux/compiler.h>
#include <linux/build_bug.h>
#include <linux/kallsyms.h>
#include <linux/device.h>
#include <linux/scatterlist.h>
#include <linux/dma-mapping.h>
#include <linux/vmalloc.h>
#include <linux/videodev2.h>
#include <media/videobuf2-core.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ctrls.h>
#include <media/media-entity.h>
#include <linux/htfg.h>

#include "htg_cam.h"

/*
 * Mirrors of the mtk-cam node layout (pinned public source
 * drivers/media/platform/mtk-isp/camsys/isp7_1/cam/mtk_cam-video.h and
 * mtk_cam-ipi.h).  Only the members up to active_fmt are needed; the
 * trailing members do not affect the offsets of the mirrored ones.
 */
struct htg_cam_ipi_uid {
	u8 pipe_id;
	u8 id;
} __packed;

struct htg_cam_format_desc;
struct htg_cam_pad_ops;

struct htg_cam_node_desc {
	u8 id;
	const char *name;
	u32 cap;
	u32 buf_type;
	u32 dma_port;
	u32 link_flags;
	u8 smem_alloc:1;
	u8 need_cache_sync_on_prepare:1;
	u8 need_cache_sync_on_finish:1;
	u8 image:1;
	u8 num_fmts;
	u8 default_fmt_idx;
	u8 max_buf_count;
	const struct v4l2_ioctl_ops *ioctl_ops;
	const struct htg_cam_format_desc *fmts;
	const struct v4l2_frmsizeenum *frmsizes;
	struct htg_cam_pad_ops *pad_ops;
	u8 hsf_en;
};

struct htg_cam_video_device {
	struct htg_cam_ipi_uid uid;
	struct htg_cam_node_desc desc;
	unsigned int enabled;
	struct vb2_queue vb2_q;
	struct video_device vdev;
	struct media_pad pad;
	struct v4l2_format active_fmt;
};

static_assert(sizeof(struct htfg_cam_cfg) == HTFG_CAM_CFG_SIZE,
	      "htfg_cam_cfg size mismatch");
static_assert(sizeof(struct htfg_cam_feed) == HTFG_CAM_FEED_SIZE,
	      "htfg_cam_feed size mismatch");
static_assert(sizeof(struct htfg_cam_target) == HTFG_CAM_TARGET_SIZE,
	      "htfg_cam_target size mismatch");
static_assert(sizeof(struct htfg_cam_status) == HTFG_CAM_STATUS_SIZE,
	      "htfg_cam_status size mismatch");
static_assert(sizeof(struct htfg_cam_qstat) == HTFG_CAM_QSTAT_SIZE,
	      "htfg_cam_qstat size mismatch");

static DEFINE_MUTEX(htg_cam_lock);

static bool htg_cam_diag_on;
static u32 htg_cam_gen;
static u32 htg_cam_q_count;
static u32 htg_cam_total_dqbuf;
static u32 htg_cam_cam_dqbuf;
static u32 htg_cam_ident_p1;
static u32 htg_cam_ident_p2;
static u32 htg_cam_slot_overflow;
static u32 htg_cam_unk_dqbuf;
static u32 htg_cam_last_us;
static atomic_t htg_cam_atomic_skip = ATOMIC_INIT(0);

/* Resolved module symbols; 0 = not found yet. */
static unsigned long htg_cam_p1_memops;
static unsigned long htg_cam_p1_ops;
static unsigned long htg_cam_p2_ops;
static unsigned long htg_cam_resolve_next;

struct htg_cam_slot {
	struct vb2_queue *q;
	struct htfg_cam_qstat st;
};

static struct htg_cam_slot htg_cam_slots[HTFG_CAM_MAX_QUEUES];

/*
 * Temporary write probe (phase 0.5).  Fills a byte range in the selected
 * P1 node's latest dqbuf buffer and flushes it for the device, so the
 * downstream converter can be observed.  Off by default; bounded by
 * frames.  Not a production path.
 */
struct htg_cam_probe {
	bool on;
	u32 node_id;
	u32 pipe_id;
	u32 frames;
	u32 offset;
	u32 length;
	u8 value;
};

static struct htg_cam_probe htg_cam_probe;
static u32 htg_cam_probe_writes;
static u32 htg_cam_probe_bytes;
static u32 htg_cam_probe_fail;

/*
 * Prefix of struct mtk_cam_vb2_buf (pinned source
 * drivers/media/platform/mtk-isp/camsys/isp7_1/cam/mtk_cam_vb2-dma-contig.c).
 * The probe needs dev + dma_sgt to clean the CPU cache for the device
 * explicitly: q->mem_ops->prepare() syncs with the buffer's own dma_dir,
 * which is DMA_FROM_DEVICE on a capture queue (invalidate), and that would
 * discard the bytes the probe just wrote.
 */
struct htg_cam_vb2_buf {
	struct device *dev;
	void *vaddr;
	unsigned long size;
	void *cookie;
	dma_addr_t dma_addr;
	unsigned long attrs;
	enum dma_data_direction dma_dir;
	struct sg_table *dma_sgt;
};

/*
 * Stage 1 live substitution.  The app uploads raw plane0 images through
 * CAM_FRAME (op 19); on every matching dqbuf the newest uploaded frame is
 * copied into the buffer and cleaned for the device (DMA_TO_DEVICE), then
 * the downstream converter picks it up.  Both the upload and the dqbuf
 * hook run under htg_cam_lock; the frame buffer is allocated on demand to
 * the largest uploaded frame and freed on CAM_CTRL RESET.
 */
static u8 *htg_cam_frame_buf;		/* uploaded raw plane0 image */
static u32 htg_cam_frame_len;		/* bytes in htg_cam_frame_buf */
static u32 htg_cam_frame_cap;		/* allocated capacity */
static u32 htg_cam_frame_seq;		/* upload counter (0 = no frame yet) */

static bool htg_cam_live_on;
static bool htg_cam_live_used;		/* STATUS reports live counters */
static u32 htg_cam_live_node_id;
static u32 htg_cam_live_pipe_id;
static u32 htg_cam_live_frames;
static u32 htg_cam_live_writes;
static u32 htg_cam_live_fail;
static u32 htg_cam_live_miss;		/* matched but no frame uploaded */

static void htg_cam_reset_locked(void)
{
	memset(htg_cam_slots, 0, sizeof(htg_cam_slots));
	htg_cam_q_count = 0;
	htg_cam_total_dqbuf = 0;
	htg_cam_cam_dqbuf = 0;
	htg_cam_ident_p1 = 0;
	htg_cam_ident_p2 = 0;
	htg_cam_slot_overflow = 0;
	htg_cam_unk_dqbuf = 0;
	htg_cam_last_us = 0;
	atomic_set(&htg_cam_atomic_skip, 0);
	memset(&htg_cam_probe, 0, sizeof(htg_cam_probe));
	htg_cam_probe_writes = 0;
	htg_cam_probe_bytes = 0;
	htg_cam_probe_fail = 0;
	htg_cam_live_on = false;
	htg_cam_live_used = false;
	htg_cam_live_node_id = 0;
	htg_cam_live_pipe_id = 0;
	htg_cam_live_frames = 0;
	htg_cam_live_writes = 0;
	htg_cam_live_fail = 0;
	htg_cam_live_miss = 0;
	htg_cam_frame_seq = 0;
	htg_cam_frame_len = 0;
	vfree(htg_cam_frame_buf);
	htg_cam_frame_buf = NULL;
	htg_cam_frame_cap = 0;
	htg_cam_gen++;
	/* Keep the resolved symbols: camera modules did not reload. */
}

static void htg_cam_resolve_locked(bool force)
{
	if (htg_cam_p1_memops && htg_cam_p1_ops && htg_cam_p2_ops)
		return;
	if (!force && time_before(jiffies, htg_cam_resolve_next))
		return;
	htg_cam_resolve_next = jiffies + HZ;
	if (!htg_cam_p1_memops)
		htg_cam_p1_memops =
			kallsyms_lookup_name("mtk_cam_dma_contig_memops");
	if (!htg_cam_p1_ops)
		htg_cam_p1_ops =
			kallsyms_lookup_name("mtk_cam_vb2_ops");
	if (!htg_cam_p2_ops)
		htg_cam_p2_ops =
			kallsyms_lookup_name("mtk_imgsys_vb2_video_ops");
}

static struct htg_cam_slot *htg_cam_find_locked(struct vb2_queue *q)
{
	u32 i;

	for (i = 0; i < htg_cam_q_count; i++) {
		if (htg_cam_slots[i].q == q)
			return &htg_cam_slots[i];
	}
	return NULL;
}

static struct htg_cam_slot *htg_cam_alloc_locked(struct vb2_queue *q)
{
	struct htg_cam_slot *slot;

	if (htg_cam_q_count >= HTFG_CAM_MAX_QUEUES)
		return NULL;
	slot = &htg_cam_slots[htg_cam_q_count++];
	memset(slot, 0, sizeof(*slot));
	slot->q = q;
	slot->st.used = 1;
	return slot;
}

/* Copy desc.name with a fault-tolerant kernel read (module memory). */
static void htg_cam_read_name_locked(const struct htg_cam_video_device *node,
				     char *dst)
{
	const char *name = NULL;

	memset(dst, 0, HTFG_CAM_NAME_LEN);
	if (copy_from_kernel_nofault(&name, &node->desc.name, sizeof(name)))
		return;
	if (!name)
		return;
	if (copy_from_kernel_nofault(dst, name, HTFG_CAM_NAME_LEN - 1))
		memset(dst, 0, HTFG_CAM_NAME_LEN);
	dst[HTFG_CAM_NAME_LEN - 1] = '\0';
}

/*
 * Name an unidentified queue by its vb2_ops (or mem_ops) symbol.  Only
 * called once per slot, so the module symbol lookup is not hot.
 */
static void htg_cam_ops_name_locked(struct vb2_queue *q, char *dst)
{
	/* sprint_symbol() requires a KSYM_NAME_LEN buffer. */
	char tmp[KSYM_NAME_LEN];
	unsigned long addr;
	u32 i;

	memset(dst, 0, HTFG_CAM_NAME_LEN);
	addr = (unsigned long)q->ops;
	if (!addr)
		addr = (unsigned long)q->mem_ops;
	if (!addr)
		return;
	memset(tmp, 0, sizeof(tmp));
	sprint_symbol(tmp, addr);
	for (i = 0; i < HTFG_CAM_NAME_LEN - 1 && tmp[i] && tmp[i] != ' '; i++)
		dst[i] = tmp[i];
}

static void htg_cam_read_fmt_locked(struct htfg_cam_qstat *st,
				    const struct htg_cam_video_device *node)
{
	const struct v4l2_format *f = &node->active_fmt;

	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		st->pxfmt = f->fmt.pix_mp.pixelformat;
		st->width = f->fmt.pix_mp.width;
		st->height = f->fmt.pix_mp.height;
		st->bpl = f->fmt.pix_mp.plane_fmt[0].bytesperline;
		st->sizeimage = f->fmt.pix_mp.plane_fmt[0].sizeimage;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE:
	case V4L2_BUF_TYPE_VIDEO_OUTPUT:
		st->pxfmt = f->fmt.pix.pixelformat;
		st->width = f->fmt.pix.width;
		st->height = f->fmt.pix.height;
		st->bpl = f->fmt.pix.bytesperline;
		st->sizeimage = f->fmt.pix.sizeimage;
		break;
	case V4L2_BUF_TYPE_META_CAPTURE:
	case V4L2_BUF_TYPE_META_OUTPUT:
		st->pxfmt = f->fmt.meta.dataformat;
		st->sizeimage = f->fmt.meta.buffersize;
		break;
	default:
		break;
	}
}

/*
 * Probe the buffer vaddr.  The first call may dma_buf_vmap() the camera
 * buffer, which can sleep; the hook runs in dqbuf process context and
 * holds only our mutex.  Only the first 64 bytes are read, and only for
 * a few frames, to keep the diagnostic overhead negligible.
 */
static void htg_cam_sample_locked(struct vb2_buffer *vb,
				  struct htfg_cam_qstat *st)
{
	u8 tmp[64];
	u32 plane;

	for (plane = 0; plane < vb->num_planes && plane < 2; plane++) {
		void *va;

		if (!vb->planes[plane].mem_priv)
			continue;
		va = vb2_plane_vaddr(vb, plane);
		if (!va || IS_ERR(va)) {
			st->vaddr_fail++;
			continue;
		}
		if (copy_from_kernel_nofault(tmp, va, sizeof(tmp))) {
			st->vaddr_fail++;
			continue;
		}
		st->vaddr_ok++;
		if (!memchr_inv(tmp, 0, sizeof(tmp)))
			st->zero_seen++;
	}
}

/*
 * Called from vb2_core_dqbuf() after __vb2_dqbuf(vb).
 *
 * mtk-cam P1 queues are identified by q->ops == mtk_cam_vb2_ops or
 * q->mem_ops == mtk_cam_dma_contig_memops.  imgsys P2 queues are
 * identified by q->ops == mtk_imgsys_vb2_video_ops and are counted only
 * (phase 0 is preview-only).  Every other vb2 queue also gets a slot
 * (up to HTFG_CAM_MAX_QUEUES) and is named by its q->ops symbol so the
 * queue that feeds the app-facing buffer can be located.
 */
noinline void htg_cam_on_dqbuf(struct vb2_buffer *vb)
{
	struct vb2_queue *q;
	struct htg_cam_slot *slot;
	const struct vb2_ops *p1_ops;
	const struct vb2_mem_ops *p1_memops;
	const struct vb2_ops *p2_ops;
	u64 t0, t1;
	bool p1, p2;

	if (!vb || !vb->vb2_queue)
		return;
	if (!READ_ONCE(htg_cam_diag_on))
		return;
	if (in_interrupt() || in_atomic()) {
		atomic_inc(&htg_cam_atomic_skip);
		return;
	}

	q = vb->vb2_queue;
	t0 = ktime_get_ns();

	mutex_lock(&htg_cam_lock);
	htg_cam_resolve_locked(false);
	p1_ops = (const struct vb2_ops *)htg_cam_p1_ops;
	p1_memops = (const struct vb2_mem_ops *)htg_cam_p1_memops;
	p2_ops = (const struct vb2_ops *)htg_cam_p2_ops;

	htg_cam_total_dqbuf++;
	slot = htg_cam_find_locked(q);
	p1 = (p1_ops && q->ops == p1_ops) ||
	     (p1_memops && q->mem_ops == p1_memops);
	p2 = !p1 && p2_ops && q->ops == p2_ops;

	if (!slot) {
		slot = htg_cam_alloc_locked(q);
		if (!slot)
			htg_cam_slot_overflow++;
		else if (p1)
			htg_cam_ident_p1++;
		else if (p2)
			htg_cam_ident_p2++;
	}

	if (slot) {
		u32 kind = p1 ? HTFG_CAM_KIND_P1 :
			   p2 ? HTFG_CAM_KIND_P2 :
				HTFG_CAM_KIND_UNKNOWN;

		if (slot->st.kind != kind ||
		    (kind == HTFG_CAM_KIND_UNKNOWN && !slot->st.name[0])) {
			slot->st.kind = kind;
			if (kind == HTFG_CAM_KIND_P1) {
				const struct htg_cam_video_device *node =
					container_of(q,
						     struct htg_cam_video_device,
						     vb2_q);

				htg_cam_read_name_locked(node, slot->st.name);
				slot->st.pipe_id = node->uid.pipe_id;
				slot->st.node_id = node->uid.id;
			} else if (kind == HTFG_CAM_KIND_P2) {
				strscpy(slot->st.name, "p2-imgsys",
					HTFG_CAM_NAME_LEN);
			} else {
				htg_cam_ops_name_locked(q, slot->st.name);
			}
		}
		slot->st.qops_p1 = (p1_ops && q->ops == p1_ops) ? 1 : 0;
		slot->st.qmem_p1 =
			(p1_memops && q->mem_ops == p1_memops) ? 1 : 0;

		if (kind == HTFG_CAM_KIND_UNKNOWN)
			htg_cam_unk_dqbuf++;
		htg_cam_cam_dqbuf++;
		slot->st.dqbuf_calls++;
		slot->st.type = vb->type;
		slot->st.memory = vb->memory;
		slot->st.num_planes = vb->num_planes;
		slot->st.plane0_len =
			vb->num_planes ? vb->planes[0].length : 0;
		if (p1) {
			const struct htg_cam_video_device *node =
				container_of(q, struct htg_cam_video_device,
					     vb2_q);

			htg_cam_read_fmt_locked(&slot->st, node);
		}
		if (slot->st.dqbuf_calls <= 5 ||
		    (slot->st.dqbuf_calls % 30) == 0)
			htg_cam_sample_locked(vb, &slot->st);
		slot->st.last_us = (u32)((ktime_get_ns() - t0) / 1000);

		/* Temporary write probe: fill the selected P1 frame. */
		if (htg_cam_probe.on && kind == HTFG_CAM_KIND_P1 &&
		    slot->st.node_id == htg_cam_probe.node_id &&
		    (htg_cam_probe.pipe_id == HTFG_CAM_FEED_ANY_PIPE ||
		     htg_cam_probe.pipe_id == slot->st.pipe_id) &&
		    slot->st.plane0_len && vb->planes[0].mem_priv) {
			void *va = vb2_plane_vaddr(vb, 0);
			u32 off = htg_cam_probe.offset;
			u32 len = htg_cam_probe.length;

			if (va && !IS_ERR(va) && off < slot->st.plane0_len) {
				struct htg_cam_vb2_buf *mb =
					vb->planes[0].mem_priv;

				if (!len || len > slot->st.plane0_len - off)
					len = slot->st.plane0_len - off;
				memset((u8 *)va + off, htg_cam_probe.value, len);
				/*
				 * Flush our CPU writes for the downstream
				 * device.  DMA_TO_DEVICE is a clean; the
				 * memops' prepare() would use the buffer's
				 * own dma_dir (DMA_FROM_DEVICE on a capture
				 * queue), i.e. invalidate and drop the data.
				 */
				if (mb && mb->dev && mb->dma_sgt) {
					dma_sync_sgtable_for_device(mb->dev,
						mb->dma_sgt, DMA_TO_DEVICE);
					htg_cam_probe_writes++;
					htg_cam_probe_bytes += len;
				} else {
					htg_cam_probe_fail++;
				}
			} else {
				htg_cam_probe_fail++;
			}
			if (htg_cam_probe.frames)
				htg_cam_probe.frames--;
			if (!htg_cam_probe.frames)
				htg_cam_probe.on = false;
		} else if (htg_cam_live_on && kind == HTFG_CAM_KIND_P1 &&
			   slot->st.node_id == htg_cam_live_node_id &&
			   (htg_cam_live_pipe_id == HTFG_CAM_FEED_ANY_PIPE ||
			    htg_cam_live_pipe_id == slot->st.pipe_id) &&
			   slot->st.plane0_len && vb->planes[0].mem_priv) {
			/* Stage 1: overwrite the frame with the newest upload. */
			void *va = vb2_plane_vaddr(vb, 0);
			struct htg_cam_vb2_buf *mb = vb->planes[0].mem_priv;
			u32 len = min(htg_cam_frame_len,
				      slot->st.plane0_len);

			if (htg_cam_frame_seq && htg_cam_frame_buf &&
			    va && !IS_ERR(va) && mb && mb->dev && mb->dma_sgt) {
				memcpy(va, htg_cam_frame_buf, len);
				dma_sync_sgtable_for_device(mb->dev,
					mb->dma_sgt, DMA_TO_DEVICE);
				htg_cam_live_writes++;
			} else {
				htg_cam_live_fail++;
				if (!htg_cam_frame_seq)
					htg_cam_live_miss++;
			}
			if (htg_cam_live_frames)
				htg_cam_live_frames--;
			if (!htg_cam_live_frames)
				htg_cam_live_on = false;
		}
	}

	mutex_unlock(&htg_cam_lock);

	t1 = ktime_get_ns();
	WRITE_ONCE(htg_cam_last_us, (u32)((t1 - t0) / 1000));
}

void htg_cam_op_ctrl(struct htfg_op *kop)
{
	struct htfg_cam_cfg cfg;
	u32 flags;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < sizeof(cfg)) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (copy_from_user(&cfg, (void __user *)kop->buf, sizeof(cfg))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	if (cfg.size != HTFG_CAM_CFG_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}
	flags = cfg.flags;
	if (flags & ~HTFG_CAM_F_ALL) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if ((flags & HTFG_CAM_F_DIAG_ON) && (flags & HTFG_CAM_F_DIAG_OFF)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	mutex_lock(&htg_cam_lock);
	if (flags & HTFG_CAM_F_RESET)
		htg_cam_reset_locked();
	if (flags & HTFG_CAM_F_DIAG_ON) {
		htg_cam_diag_on = true;
		htg_cam_resolve_locked(true);
	}
	if (flags & HTFG_CAM_F_DIAG_OFF)
		htg_cam_diag_on = false;
	kop->count = htg_cam_diag_on ? 1 : 0;
	mutex_unlock(&htg_cam_lock);
}

/*
 * CAM_FEED (op 17).  ARM fills up to `frames` dqbuf buffers of the
 * selected P1 node with `value` (calibration probe); LIVE replaces them
 * with the newest CAM_FRAME upload; OFF/ARM-with-0-frames disarms.
 * ARM and LIVE are mutually exclusive; STATUS is a read-only query.
 */
void htg_cam_op_feed(struct htfg_op *kop)
{
	struct htfg_cam_feed cfg;
	u32 f;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < sizeof(cfg)) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (copy_from_user(&cfg, (void __user *)kop->buf, sizeof(cfg))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	if (cfg.size != HTFG_CAM_FEED_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}
	f = cfg.flags;
	if (f & ~HTFG_CAM_FEED_F_ALL) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if ((f & HTFG_CAM_FEED_F_ARM) &&
	    (f & (HTFG_CAM_FEED_F_OFF | HTFG_CAM_FEED_F_LIVE))) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if ((f & HTFG_CAM_FEED_F_OFF) && (f & HTFG_CAM_FEED_F_LIVE)) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (f & HTFG_CAM_FEED_F_STATUS) {
		if (f & (HTFG_CAM_FEED_F_ARM | HTFG_CAM_FEED_F_OFF |
			 HTFG_CAM_FEED_F_LIVE)) {
			kop->out = (u32)-EINVAL;
			return;
		}
		mutex_lock(&htg_cam_lock);
		if (htg_cam_live_used) {
			kop->count = htg_cam_live_writes;
			kop->out = htg_cam_live_fail + htg_cam_live_miss;
		} else {
			kop->count = htg_cam_probe_writes;
			kop->out = htg_cam_probe_fail;
		}
		mutex_unlock(&htg_cam_lock);
		return;
	}
	if ((f & (HTFG_CAM_FEED_F_ARM | HTFG_CAM_FEED_F_LIVE)) && cfg.frames) {
		if (!cfg.node_id) {
			kop->out = (u32)-EINVAL;
			return;
		}
		if ((f & HTFG_CAM_FEED_F_ARM) &&
		    (cfg.offset > HTFG_CAM_FEED_MAX_LEN ||
		     cfg.length > HTFG_CAM_FEED_MAX_LEN)) {
			kop->out = (u32)-EINVAL;
			return;
		}
	}
	if ((f & HTFG_CAM_FEED_F_LIVE) && !cfg.frames) {
		/* LIVE always needs a bounded frame budget. */
		kop->out = (u32)-EINVAL;
		return;
	}

	mutex_lock(&htg_cam_lock);
	if ((f & HTFG_CAM_FEED_F_LIVE) && cfg.frames) {
		/* Live replacement: needs the diagnostic hook running. */
		memset(&htg_cam_probe, 0, sizeof(htg_cam_probe));
		htg_cam_diag_on = true;
		htg_cam_resolve_locked(false);
		htg_cam_live_on = true;
		htg_cam_live_used = true;
		htg_cam_live_node_id = cfg.node_id;
		htg_cam_live_pipe_id = cfg.pipe_id;
		htg_cam_live_frames = cfg.frames;
		htg_cam_live_writes = 0;
		htg_cam_live_fail = 0;
		htg_cam_live_miss = 0;
		kop->count = htg_cam_live_frames;
	} else if ((f & HTFG_CAM_FEED_F_ARM) && cfg.frames) {
		htg_cam_live_on = false;
		htg_cam_probe.on = true;
		htg_cam_probe.node_id = cfg.node_id;
		htg_cam_probe.pipe_id = cfg.pipe_id;
		htg_cam_probe.frames = cfg.frames;
		htg_cam_probe.offset = cfg.offset;
		htg_cam_probe.length = cfg.length;
		htg_cam_probe.value = (u8)cfg.value;
		htg_cam_probe_writes = 0;
		htg_cam_probe_bytes = 0;
		htg_cam_probe_fail = 0;
		kop->count = htg_cam_probe.frames;
	} else {
		/* OFF, or ARM with frames == 0, disarms. */
		memset(&htg_cam_probe, 0, sizeof(htg_cam_probe));
		htg_cam_live_on = false;
		kop->count = 0;
	}
	mutex_unlock(&htg_cam_lock);
}

/*
 * CAM_FRAME (op 19): upload one raw plane0 image.  The app builds it from
 * CAM_TARGET (width/height/bytesperline/pixfmt/plane0_len) and calls this
 * for every decoded video frame; LIVE copies the newest one at dqbuf.
 */
void htg_cam_op_frame(struct htfg_op *kop)
{
	u32 len = kop->len;
	u8 *buf;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || !len || len > HTFG_CAM_FRAME_MAX) {
		kop->out = (u32)-EINVAL;
		return;
	}

	mutex_lock(&htg_cam_lock);
	if (!htg_cam_frame_buf || htg_cam_frame_cap < len) {
		buf = vmalloc(len);
		if (!buf) {
			mutex_unlock(&htg_cam_lock);
			kop->out = (u32)-ENOMEM;
			return;
		}
		vfree(htg_cam_frame_buf);
		htg_cam_frame_buf = buf;
		htg_cam_frame_cap = len;
	}
	if (copy_from_user(htg_cam_frame_buf, (void __user *)kop->buf, len)) {
		mutex_unlock(&htg_cam_lock);
		kop->out = (u32)-EFAULT;
		return;
	}
	htg_cam_frame_len = len;
	htg_cam_frame_seq++;
	kop->count = len;
	mutex_unlock(&htg_cam_lock);
}

/*
 * CAM_TARGET (op 20): report the active_fmt / plane0 length of a P1 node
 * so the app can scale and pack its frames for this device and ROM.  The
 * node must have produced at least one dqbuf while diagnostics were on;
 * seen == 0 means "not observed yet, retry".
 */
void htg_cam_op_target(struct htfg_op *kop)
{
	struct htfg_cam_target t;
	u32 want, i;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < sizeof(t)) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (copy_from_user(&t, (void __user *)kop->buf, sizeof(t))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	if (t.size != HTFG_CAM_TARGET_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}

	want = t.node_id;
	mutex_lock(&htg_cam_lock);
	if (!want) {
		if (htg_cam_live_on)
			want = htg_cam_live_node_id;
		else if (htg_cam_probe.on)
			want = htg_cam_probe.node_id;
	}
	if (want) {
		for (i = 0; i < htg_cam_q_count && i < HTFG_CAM_MAX_QUEUES;
		     i++) {
			struct htfg_cam_slot *slot = &htg_cam_slots[i];

			if (!slot->st.used ||
			    slot->st.kind != HTFG_CAM_KIND_P1 ||
			    slot->st.node_id != want)
				continue;
			t.width = slot->st.width;
			t.height = slot->st.height;
			t.bytesperline = slot->st.bpl;
			t.pixfmt = slot->st.pxfmt;
			t.plane0_len = slot->st.plane0_len;
			t.seen = slot->st.dqbuf_calls;
			break;
		}
	}
	t.size = HTFG_CAM_TARGET_SIZE;
	t.node_id = want;
	mutex_unlock(&htg_cam_lock);

	if (copy_to_user((void __user *)kop->buf, &t, sizeof(t))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	kop->count = sizeof(t);
}

void htg_cam_op_status(struct htfg_op *kop)
{
	struct htfg_cam_status st;
	u32 i;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < sizeof(st)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	memset(&st, 0, sizeof(st));

	mutex_lock(&htg_cam_lock);
	st.size = HTFG_CAM_STATUS_SIZE;
	st.version = 2;
	st.flags = htg_cam_diag_on ? HTFG_CAM_F_DIAG_ON : 0;
	st.q_count = htg_cam_q_count;
	st.total_dqbuf = htg_cam_total_dqbuf;
	st.cam_dqbuf = htg_cam_cam_dqbuf;
	st.ident_p1 = htg_cam_ident_p1;
	st.ident_p2 = htg_cam_ident_p2;
	st.sym_p1 = htg_cam_p1_memops ? 1 : 0;
	st.sym_p2 = htg_cam_p2_ops ? 1 : 0;
	st.last_us = READ_ONCE(htg_cam_last_us);
	st.atomic_skip = (u32)atomic_read(&htg_cam_atomic_skip);
	st.gen = htg_cam_gen;
	st.slot_overflow = htg_cam_slot_overflow;
	st.unk_dqbuf = htg_cam_unk_dqbuf;
	st.sym_p1_ops = htg_cam_p1_ops ? 1 : 0;
	for (i = 0; i < htg_cam_q_count && i < HTFG_CAM_MAX_QUEUES; i++)
		st.q[i] = htg_cam_slots[i].st;
	mutex_unlock(&htg_cam_lock);

	if (copy_to_user((void __user *)kop->buf, &st, sizeof(st))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	kop->count = HTFG_CAM_STATUS_SIZE;
}
