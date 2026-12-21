// SPDX-License-Identifier: GPL-2.0
/*
 * HTFG sensor HAL read-stream diagnostics (Phase 0B).
 *
 * Data-plane hook: a direct call inserted into fs/read_write.c vfs_read()
 * after the file operation returns and before vfs_read() returns to the
 * caller.  Only when diagnostics are enabled and the file is the vendor
 * hf_manager character device does it parse the just-read user buffer as
 * a sequence of 76-byte hf_manager_event records.  It is strictly
 * read-only: it never modifies the buffer, the file position, the return
 * value, or any vendor state.
 *
 * The event layout mirrors drivers/misc/mediatek/sensor/2.0/core/
 * hf_sensor_io.h (packed, 4-byte aligned, 76 bytes):
 *
 *     s64 timestamp; u8 sensor_type; u8 accuracy; u8 action; u8 padding;
 *     s32 word[16];
 *
 * Per sensor_type we count action 0..6, record first/last timestamps and
 * sample word[0..7].  Zero printk / zero new files, devices, proc or
 * sysfs entries.  When diagnostics are off the hook is one branch.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/dcache.h>
#include <linux/path.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/kallsyms.h>
#include <linux/vmalloc.h>
#include <linux/compiler.h>
#include <linux/build_bug.h>
#include <linux/htfg.h>

#include "htg_sensor.h"

#define HTG_SENSOR_EVENT_SIZE	76

struct htg_sensor_event {
	s64 timestamp;
	u8 sensor_type;
	u8 accuracy;
	u8 action;
	u8 padding;
	s32 word[16];
} __packed __aligned(4);

static_assert(sizeof(struct htg_sensor_event) == HTG_SENSOR_EVENT_SIZE,
	      "hf_manager_event size mismatch");
static_assert(sizeof(struct htfg_sensor_cfg) == HTFG_SENSOR_CFG_SIZE,
	      "htfg_sensor_cfg size mismatch");
static_assert(sizeof(struct htfg_sensor_type_stat) == HTFG_SENSOR_TSTAT_SIZE,
	      "htfg_sensor_type_stat size mismatch");
static_assert(sizeof(struct htfg_sensor_status) == HTFG_SENSOR_STATUS_SIZE,
	      "htfg_sensor_status size mismatch");

static DEFINE_MUTEX(htg_sensor_lock);
static bool htg_sensor_diag_on;

/* Resolved vendor-module symbols; 0 = not found yet. */
static unsigned long htg_sensor_hf_read;
static unsigned long htg_sensor_hf_fops;

static struct htfg_sensor_status htg_sensor_status;

static void htg_sensor_resolve(void)
{
	unsigned long addr;

	if (!READ_ONCE(htg_sensor_hf_read)) {
		addr = kallsyms_lookup_name("hf_manager_read");
		if (addr)
			WRITE_ONCE(htg_sensor_hf_read, addr);
	}
	if (!READ_ONCE(htg_sensor_hf_fops)) {
		addr = kallsyms_lookup_name("hf_manager_fops");
		if (addr)
			WRITE_ONCE(htg_sensor_hf_fops, addr);
	}
}

static void htg_sensor_reset_locked(void)
{
	memset(&htg_sensor_status, 0, sizeof(htg_sensor_status));
	htg_sensor_status.size = HTFG_SENSOR_STATUS_SIZE;
	htg_sensor_status.version = 1;
}

/*
/*
 * Return match mode:
 *   0 = not hf_manager
 *   1 = file_operations owner module name == "hf_manager"
 *   2 = file->f_op->read == resolved hf_manager_read
 *   3 = file->f_op == resolved hf_manager_fops
 *   4 = file->f_path.dentry name == "hf_manager"
 */
static u32 htg_sensor_match(struct file *file)
{
	const struct file_operations *fop;
	unsigned long addr;

	if (!file)
		return 0;
	fop = file->f_op;
	if (!fop)
		return 0;

	addr = READ_ONCE(htg_sensor_hf_fops);
	if (addr && (unsigned long)fop == addr)
		return 3;
	addr = READ_ONCE(htg_sensor_hf_read);
	if (addr && (unsigned long)fop->read == addr)
		return 2;
	if (fop->owner && fop->owner->name &&
	    strcmp(fop->owner->name, "hf_manager") == 0)
		return 1;
	if (file->f_path.dentry && file->f_path.dentry->d_name.name &&
	    strcmp(file->f_path.dentry->d_name.name, "hf_manager") == 0)
		return 4;
	return 0;
}

static void htg_sensor_note_event_locked(const struct htg_sensor_event *ev)
{
	struct htfg_sensor_type_stat *ts;
	u64 ts_ns;
	u64 dt;
	u32 i;
	u32 type = ev->sensor_type;
	u32 action = ev->action;

	ts = &htg_sensor_status.types[type];
	ts_ns = ev->timestamp > 0 ? (u64)ev->timestamp : 0;

	if (!ts->used) {
		ts->used = 1;
		ts->first_ts = ts_ns;
		for (i = 0; i < HTFG_SENSOR_WORDS; i++)
			ts->first_word[i] = ev->word[i];
		htg_sensor_status.types_seen++;
	}

	if (ts->total > 0 && ts_ns > ts->last_ts) {
		dt = ts_ns - ts->last_ts;
		if (ts->interval_count == 0 || dt < ts->min_dt_ns)
			ts->min_dt_ns = dt;
		if (dt > ts->max_dt_ns)
			ts->max_dt_ns = dt;
		ts->sum_dt_ns += dt;
		ts->interval_count++;
	}

	ts->total++;
	if (action < HTFG_SENSOR_ACT_NUM)
		ts->action_count[action]++;
	ts->last_ts = ts_ns;
	ts->last_action = action;
	ts->last_accuracy = ev->accuracy;
	for (i = 0; i < HTFG_SENSOR_WORDS; i++)
		ts->last_word[i] = ev->word[i];

	htg_sensor_status.events_seen++;
	htg_sensor_status.last_event_type = type;
	htg_sensor_status.last_event_action = action;
	htg_sensor_status.last_event_accuracy = ev->accuracy;
	for (i = 0; i < HTFG_SENSOR_WORDS; i++)
		htg_sensor_status.last_event_words[i] = ev->word[i];
}

/*
 * Called from vfs_read() after a successful file operation.  Runs in
 * process context; copy_from_user is allowed.  Never modifies the buffer.
 */
void htg_sensor_on_read(struct file *file, char __user *buf, ssize_t ret)
{
	struct htg_sensor_event ev;
	struct htfg_sensor_status *st = &htg_sensor_status;
	size_t len;
	size_t off;
	u64 start_ns;
	u64 end_ns;
	u64 dur_us;
	u32 mode;

	if (!READ_ONCE(htg_sensor_diag_on) || ret <= 0 || !buf)
		return;

	mode = htg_sensor_match(file);
	if (!mode)
		return;

	len = (size_t)ret;
	mutex_lock(&htg_sensor_lock);
	start_ns = ktime_get_ns();

	st->hook_calls++;
	st->last_read_ret = (u32)ret;
	st->bytes_seen += (u64)ret;
	if (!st->match_mode)
		st->match_mode = mode;

	off = 0;
	while (off + sizeof(ev) <= len) {
		if (copy_from_user(&ev, buf + off, sizeof(ev))) {
			st->copy_faults++;
			break;
		}
		off += sizeof(ev);
		htg_sensor_note_event_locked(&ev);
	}
	if (len % sizeof(ev))
		st->incomplete_bytes += (u32)(len % sizeof(ev));

	end_ns = ktime_get_ns();
	dur_us = (end_ns - start_ns) / 1000;
	st->last_hook_us = dur_us;
	st->total_hook_us += dur_us;
	mutex_unlock(&htg_sensor_lock);
}

void htg_sensor_op_ctrl(struct htfg_op *kop)
{
	struct htfg_sensor_cfg cfg;
	u32 flags;
	bool on;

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
	if (cfg.size != HTFG_SENSOR_CFG_SIZE ||
	    (cfg.flags & ~HTFG_SENSOR_F_ALL)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	flags = cfg.flags;
	if (flags & HTFG_SENSOR_F_DIAG_ON)
		htg_sensor_resolve();

	mutex_lock(&htg_sensor_lock);
	if (flags & HTFG_SENSOR_F_RESET)
		htg_sensor_reset_locked();
	if (flags & HTFG_SENSOR_F_DIAG_ON)
		WRITE_ONCE(htg_sensor_diag_on, true);
	if (flags & HTFG_SENSOR_F_DIAG_OFF)
		WRITE_ONCE(htg_sensor_diag_on, false);

	on = READ_ONCE(htg_sensor_diag_on);
	htg_sensor_status.size = HTFG_SENSOR_STATUS_SIZE;
	htg_sensor_status.version = 1;
	htg_sensor_status.flags = on ? HTFG_SENSOR_F_DIAG_ON : 0;
	htg_sensor_status.sym_read_ok =
		READ_ONCE(htg_sensor_hf_read) ? 1 : 0;
	htg_sensor_status.sym_fops_ok =
		READ_ONCE(htg_sensor_hf_fops) ? 1 : 0;
	kop->count = on ? 1 : 0;
	mutex_unlock(&htg_sensor_lock);
}

void htg_sensor_op_status(struct htfg_op *kop)
{
	struct htfg_sensor_status *snap;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < HTFG_SENSOR_STATUS_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}

	snap = vmalloc(HTFG_SENSOR_STATUS_SIZE);
	if (!snap) {
		kop->out = (u32)-ENOMEM;
		return;
	}

	mutex_lock(&htg_sensor_lock);
	htg_sensor_status.size = HTFG_SENSOR_STATUS_SIZE;
	htg_sensor_status.version = 1;
	htg_sensor_status.flags = READ_ONCE(htg_sensor_diag_on) ?
		HTFG_SENSOR_F_DIAG_ON : 0;
	htg_sensor_status.sym_read_ok =
		READ_ONCE(htg_sensor_hf_read) ? 1 : 0;
	htg_sensor_status.sym_fops_ok =
		READ_ONCE(htg_sensor_hf_fops) ? 1 : 0;
	memcpy(snap, &htg_sensor_status, sizeof(*snap));
	mutex_unlock(&htg_sensor_lock);

	if (copy_to_user((void __user *)kop->buf, snap, sizeof(*snap))) {
		vfree(snap);
		kop->out = (u32)-EFAULT;
		return;
	}
	vfree(snap);
	kop->count = HTFG_SENSOR_STATUS_SIZE;
}
