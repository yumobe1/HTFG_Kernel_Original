// SPDX-License-Identifier: GPL-2.0
/*
 * HTFG sensor HAL read-stream diagnostics (Phase 0B) and Phase 1 fixed
 * test-value rewrite.
 *
 * Data-plane hook: a direct call inserted into fs/read_write.c vfs_read()
 * after the file operation returns and before vfs_read() returns to the
 * caller.  Only when diagnostics or test rewrite are enabled and the file
 * is the vendor hf_manager character device does it parse the just-read
 * user buffer as a sequence of 76-byte hf_manager_event records.
 *
 * Phase 0B diagnostics are read-only.  Phase 1 test rewrite (TEST_ON)
 * replaces only the defined word[] entries of DATA_ACTION events for a
 * fixed set of target sensor types and writes the record back with
 * copy_to_user.  Timestamps, sensor_type, accuracy, action, event count,
 * unused words and all non-DATA events are left untouched.  Phase 1.5
 * adds an independent SWEEP_ON calibration mode (fixed 10-slot timestamp
 * schedule for continuous sensors, event-index sweep for pocket) which is
 * test-only and must be turned off after calibration.
 *
 * The event layout mirrors drivers/misc/mediatek/sensor/2.0/core/
 * hf_sensor_io.h (packed, 4-byte aligned, 76 bytes):
 *
 *     s64 timestamp; u8 sensor_type; u8 accuracy; u8 action; u8 padding;
 *     s32 word[16];
 *
 * Per sensor_type we count action 0..6, record first/last timestamps and
 * sample word[0..7].  Zero printk / zero new files, devices, proc or
 * sysfs entries.  When both diagnostics and test rewrite are off the
 * hook is one branch.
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
#include <linux/list.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/kallsyms.h>
#include <linux/vmalloc.h>
#include <linux/math64.h>
#include <linux/compiler.h>
#include <linux/build_bug.h>
#include <linux/stddef.h>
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
static_assert(sizeof(struct htfg_sensor_evtest) == HTFG_SENSOR_EVTEST_SIZE,
	      "htfg_sensor_evtest size mismatch");
static_assert(offsetof(struct htfg_sensor_evtest, word) == 20,
	      "htfg_sensor_evtest word offset mismatch");
static_assert(offsetof(struct htfg_sensor_evtest, status_bits) == 84,
	      "htfg_sensor_evtest status_bits offset mismatch");
static_assert(offsetof(struct htfg_sensor_evtest, last_attempt_ns) == 112,
	      "htfg_sensor_evtest last_attempt_ns offset mismatch");

static DEFINE_MUTEX(htg_sensor_lock);
static bool htg_sensor_diag_on;
static bool htg_sensor_test_on;
static bool htg_sensor_sweep_on;
static bool htg_sensor_evtest_on;
static u32 htg_sensor_pocket_sweep_seq;

/* Resolved vendor-module symbols; 0 = not found yet. */
static unsigned long htg_sensor_hf_read;
static unsigned long htg_sensor_hf_fops;
static unsigned long htg_sensor_hfcore;
static unsigned long htg_sensor_hf_find_client;
static unsigned long htg_sensor_hf_find_manager;
static unsigned long htg_sensor_hf_io_report;

static struct htfg_sensor_status htg_sensor_status;
static struct htfg_sensor_evtest htg_sensor_evtest_cfg;
static u64 htg_sensor_evtest_next_ns;
static void *htg_sensor_evtest_manager;

/*
 * Call vendor static functions through __nocfi wrappers.  The argument
 * types are not bit-identical to struct hf_manager_event / struct hf_core
 * declarations in the vendor header (cf. htg_screen.c vendor callbacks).
 */
typedef int (*htg_hf_find_client_fn)(void *core,
				     struct htg_sensor_event *event);
typedef void *(*htg_hf_find_manager_fn)(void *core, u8 sensor_type);
typedef int (*htg_hf_io_report_fn)(void *manager,
				   struct htg_sensor_event *event);

static noinline __nocfi int
htg_sensor_call_find_client(htg_hf_find_client_fn fn, void *core,
			    struct htg_sensor_event *event)
{
	return fn(core, event);
}

static noinline __nocfi void *
htg_sensor_call_find_manager(htg_hf_find_manager_fn fn, void *core,
			     u8 sensor_type)
{
	return fn(core, sensor_type);
}

static noinline __nocfi int
htg_sensor_call_io_report(htg_hf_io_report_fn fn, void *manager,
			  struct htg_sensor_event *event)
{
	return fn(manager, event);
}

/*
 * hf_manager.h: struct hf_core starts with mutex manager_lock then
 * list_head manager_list; struct hf_manager starts with list_head list.
 * Thus the first manager pointer is manager_list.next (list offset 0),
 * and the manager_list offset is obtained from this prefix mirror without
 * duplicating the multi-KB sensor_state array.  Used only as a fallback
 * when hf_manager_find_client is inlined out of the vendor module, so
 * hf_manager_io_report can still reach the same client FIFO path.
 */
struct htg_hf_core_prefix {
	struct mutex manager_lock;
	struct list_head manager_list;
};

static void *htg_sensor_hf_first_manager(void)
{
	struct htg_hf_core_prefix *core;
	struct list_head *head;

	core = (struct htg_hf_core_prefix *)READ_ONCE(htg_sensor_hfcore);
	if (!core)
		return NULL;
	head = &core->manager_list;
	if (!head->next || head->next == head)
		return NULL;
	return (void *)head->next;
}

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
	if (!READ_ONCE(htg_sensor_hfcore)) {
		addr = kallsyms_lookup_name("hfcore");
		if (addr)
			WRITE_ONCE(htg_sensor_hfcore, addr);
	}
	if (!READ_ONCE(htg_sensor_hf_find_client)) {
		addr = kallsyms_lookup_name("hf_manager_find_client");
		if (addr)
			WRITE_ONCE(htg_sensor_hf_find_client, addr);
	}
	if (!READ_ONCE(htg_sensor_hf_find_manager)) {
		addr = kallsyms_lookup_name("hf_manager_find_manager");
		if (addr)
			WRITE_ONCE(htg_sensor_hf_find_manager, addr);
	}
	if (!READ_ONCE(htg_sensor_hf_io_report)) {
		addr = kallsyms_lookup_name("hf_manager_io_report");
		if (addr)
			WRITE_ONCE(htg_sensor_hf_io_report, addr);
	}
}

static void htg_sensor_reset_locked(void)
{
	memset(&htg_sensor_status, 0, sizeof(htg_sensor_status));
	htg_sensor_status.size = HTFG_SENSOR_STATUS_SIZE;
	htg_sensor_status.version = 1;
}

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

/*
 * Phase 1: fixed test-value rewrite for DATA_ACTION events only.
 *
 * The constants are chosen so every target type has an easily recognised
 * App-visible value (see the Phase 1 verification table in docs/).  Only
 * the words defined for each sensor_type are touched; the remaining
 * words (which may contain uninitialised vendor data) are preserved.
 */
static bool htg_sensor_test_rewrite(struct htg_sensor_event *ev)
{
	if (ev->action != 0)	/* DATA_ACTION only */
		return false;

	switch (ev->sensor_type) {
	case 1:		/* ACCELEROMETER */
	case 35:	/* ACCELEROMETER_UNCALIBRATED */
		ev->word[0] = 1000;
		ev->word[1] = 2000;
		ev->word[2] = 3000;
		if (ev->sensor_type == 35) {
			ev->word[3] = 0;
			ev->word[4] = 0;
			ev->word[5] = 0;
		}
		return true;
	case 4:		/* GYROSCOPE */
	case 16:	/* GYROSCOPE_UNCALIBRATED */
		ev->word[0] = 100000;
		ev->word[1] = 200000;
		ev->word[2] = 300000;
		if (ev->sensor_type == 16) {
			ev->word[3] = 0;
			ev->word[4] = 0;
			ev->word[5] = 0;
		}
		return true;
	case 2:		/* MAGNETIC_FIELD */
		ev->word[0] = 10000;
		ev->word[1] = 20000;
		ev->word[2] = 30000;
		return true;
	case 14:	/* MAGNETIC_FIELD_UNCALIBRATED */
		ev->word[0] = 220480;	/* 10 uT + bias 210.48 */
		ev->word[1] = 35000;	/* 20 uT + bias 15.00 */
		ev->word[2] = -224040;	/* 30 uT + bias -254.04 */
		ev->word[3] = 210480;
		ev->word[4] = 15000;
		ev->word[5] = -254040;
		return true;
	case 9:		/* GRAVITY */
		ev->word[0] = 0;
		ev->word[1] = 0;
		ev->word[2] = 9800000;
		return true;
	case 10:	/* LINEAR_ACCELERATION */
		ev->word[0] = 100000;
		ev->word[1] = 200000;
		ev->word[2] = 300000;
		return true;
	case 11:	/* ROTATION_VECTOR */
	case 15:	/* GAME_ROTATION_VECTOR */
	case 20:	/* GEOMAGNETIC_ROTATION_VECTOR */
		ev->word[0] = 500000;
		ev->word[1] = 500000;
		ev->word[2] = 500000;
		ev->word[3] = 500000;
		return true;
	case 3:		/* ORIENTATION */
		ev->word[0] = 90000000;
		ev->word[1] = -10000000;
		ev->word[2] = 20000000;
		ev->word[3] = 0;
		return true;
	case 17:	/* SIGNIFICANT_MOTION */
		ev->word[0] = 2;
		return true;
	case 18:	/* STEP_DETECTOR */
		ev->word[0] = 7;
		return true;
	case 19:	/* STEP_COUNTER */
		ev->word[0] = 7777;
		return true;
	case 23:	/* WAKE_GESTURE */
		ev->word[0] = 2;
		return true;
	case 27:	/* DEVICE_ORIENTATION */
		ev->word[0] = 2;
		return true;
	case 75:	/* PICKUP_DETECT */
		ev->word[0] = 1;
		ev->word[1] = 999;
		return true;
	case 79:	/* PEDO_MINUTE */
		ev->word[0] = 11;
		ev->word[1] = 22;
		ev->word[2] = 33;
		ev->word[3] = 44;
		ev->word[4] = 55;
		ev->word[5] = 66;
		return true;
	case 81:	/* ELEVATOR_DETECT */
		ev->word[0] = 1;
		return true;
	case 82:	/* OPLUS_ACTIVITY_RECOGNITION */
		ev->word[0] = 1;
		ev->word[1] = 2;
		ev->word[2] = 3;
		ev->word[3] = 4;
		ev->word[4] = 5;
		ev->word[5] = 6;
		return true;
	case 83:	/* OPLUS_STATION_DETECT */
		ev->word[0] = 1;
		ev->word[1] = -99;
		ev->word[2] = 3;
		return true;
	case 124:	/* POCKET */
		ev->word[0] = 7;
		ev->word[1] = 8;
		ev->word[2] = 9;
		return true;
	case 125:	/* FLIGHT_DETECT */
		ev->word[0] = 7;
		return true;
	default:
		return false;
	}
}

/*
 * Phase 1.5 calibration sweep (test-only).
 *
 * Continuous sensors 1/35/4/16/2/14 cycle through 10 vectors, one per
 * second, selected by the event timestamp second slot.  The App can
 * therefore recover the exact test vector from each SensorEvent.timestamp
 * without any kernel-side history.  POCKET (124) is event-driven and rare:
 * each DATA event advances a per-mode sequence and writes
 * word0 = idx (0..9), word1 = 100 + idx, word2 = 200 + idx.
 */
static const s32 htg_sensor_sweep_vec[10][3] = {
	{ 0, 0, 0 },
	{ 1000, 0, 0 },
	{ -1000, 0, 0 },
	{ 0, 1000, 0 },
	{ 0, -1000, 0 },
	{ 0, 0, 1000 },
	{ 0, 0, -1000 },
	{ 2000, 3000, 4000 },
	{ -2000, -3000, -4000 },
	{ 10000, 20000, 30000 },
};

static bool htg_sensor_sweep_rewrite(struct htg_sensor_event *ev)
{
	u64 ts;
	u32 idx;
	s32 scale;
	u32 i;

	if (ev->action != 0)	/* DATA_ACTION only */
		return false;

	if (ev->sensor_type == 124) {	/* POCKET */
		idx = htg_sensor_pocket_sweep_seq % 10;
		htg_sensor_pocket_sweep_seq++;
		ev->word[0] = (s32)idx;
		ev->word[1] = 100 + (s32)idx;
		ev->word[2] = 200 + (s32)idx;
		return true;
	}

	switch (ev->sensor_type) {
	case 1:		/* ACCELEROMETER */
	case 35:	/* ACCELEROMETER_UNCALIBRATED */
		scale = 1;
		break;
	case 4:		/* GYROSCOPE */
	case 16:	/* GYROSCOPE_UNCALIBRATED */
		scale = 100;
		break;
	case 2:		/* MAGNETIC_FIELD */
	case 14:	/* MAGNETIC_FIELD_UNCALIBRATED */
		scale = 10;
		break;
	default:
		return false;
	}

	ts = ev->timestamp > 0 ? (u64)ev->timestamp : 0;
	idx = (u32)(div_u64(ts, 1000000000ULL) % 10ULL);
	for (i = 0; i < 3; i++)
		ev->word[i] = htg_sensor_sweep_vec[idx][i] * scale;
	if (ev->sensor_type == 35 || ev->sensor_type == 16 ||
	    ev->sensor_type == 14) {
		ev->word[3] = 0;
		ev->word[4] = 0;
		ev->word[5] = 0;
	}
	return true;
}

static u32 htg_sensor_cur_flags(void)
{
	u32 f = 0;

	if (READ_ONCE(htg_sensor_diag_on))
		f |= HTFG_SENSOR_F_DIAG_ON;
	if (READ_ONCE(htg_sensor_test_on))
		f |= HTFG_SENSOR_F_TEST_ON;
	if (READ_ONCE(htg_sensor_sweep_on))
		f |= HTFG_SENSOR_F_SWEEP_ON;
	return f;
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

	/*
	 * Only DATA_ACTION intervals are meaningful for sampling-rate stats.
	 * FLUSH/BIAS/CALI events can carry synthetic or stale timestamps and
	 * used to pollute max_dt_ns/meanFrequencyHz.  Keep last_data_ts in
	 * the type slot's formerly reserved area (same 168-byte ABI).
	 */
	if (action == 0) {
		if (ts->last_data_ts && ts_ns > ts->last_data_ts) {
			dt = ts_ns - ts->last_data_ts;
			if (ts->interval_count == 0 || dt < ts->min_dt_ns)
				ts->min_dt_ns = dt;
			if (dt > ts->max_dt_ns)
				ts->max_dt_ns = dt;
			ts->sum_dt_ns += dt;
			ts->interval_count++;
		}
		ts->last_data_ts = ts_ns;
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

static u32 htg_sensor_evtest_sym_bits_locked(void)
{
	u32 bits = 0;

	if (READ_ONCE(htg_sensor_hfcore))
		bits |= HTFG_SENSOR_EVTEST_ST_SYM_HFCORE;
	if (READ_ONCE(htg_sensor_hf_find_client))
		bits |= HTFG_SENSOR_EVTEST_ST_SYM_FIND_CLIENT;
	if (READ_ONCE(htg_sensor_hf_find_manager))
		bits |= HTFG_SENSOR_EVTEST_ST_SYM_FIND_MANAGER;
	if (READ_ONCE(htg_sensor_hf_io_report))
		bits |= HTFG_SENSOR_EVTEST_ST_SYM_IO_REPORT;
	return bits;
}

/*
 * Phase 2 event-injection feasibility probe (test-only).
 *
 * Called from the hf_manager read post-hook only, i.e. only while HAL is
 * already draining real events.  When a synthetic event is due, hand it to
 * the vendor report path (hf_manager_find_client if present, otherwise
 * hf_manager_find_manager + hf_manager_io_report).  That path applies the
 * client's request[].enable, request[].start_time, down-sample and
 * timestamp-dedup checks, writes the client FIFO and wakes poll().
 *
 * This deliberately does not create a timer, kthread or work item: if HAL
 * never calls read(), no injection is attempted and attempts stays 0 at
 * the caller.  That is one of the facts this probe is meant to establish.
 */
static void htg_sensor_evtest_tick_locked(u64 now_ns)
{
	struct htfg_sensor_evtest *st = &htg_sensor_evtest_cfg;
	struct htg_sensor_event ev;
	htg_hf_find_client_fn find_client;
	htg_hf_find_manager_fn find_manager;
	htg_hf_io_report_fn io_report;
	void *core;
	void *manager;
	int ret = 0;
	bool called = false;

	if (!READ_ONCE(htg_sensor_evtest_on))
		return;
	if (!htg_sensor_evtest_next_ns || now_ns < htg_sensor_evtest_next_ns)
		return;

	st->attempts++;
	st->last_attempt_ns = now_ns;
	st->status_bits &= ~(HTFG_SENSOR_EVTEST_ST_LAST_OK |
			     HTFG_SENSOR_EVTEST_ST_LAST_EAGAIN |
			     HTFG_SENSOR_EVTEST_ST_LAST_NOSYM);

	memset(&ev, 0, sizeof(ev));
	ev.timestamp = (s64)now_ns;
	ev.sensor_type = st->sensor_type;
	ev.accuracy = st->accuracy;
	ev.action = 0;
	memcpy(ev.word, st->word, sizeof(ev.word));

	core = (void *)READ_ONCE(htg_sensor_hfcore);
	find_client = (htg_hf_find_client_fn)READ_ONCE(htg_sensor_hf_find_client);
	find_manager = (htg_hf_find_manager_fn)READ_ONCE(htg_sensor_hf_find_manager);
	io_report = (htg_hf_io_report_fn)READ_ONCE(htg_sensor_hf_io_report);

	if (core && find_client) {
		ret = htg_sensor_call_find_client(find_client, core, &ev);
		called = true;
	} else if (core && io_report) {
		manager = READ_ONCE(htg_sensor_evtest_manager);
		if (!manager) {
			if (find_manager) {
				manager = htg_sensor_call_find_manager(find_manager,
								       core,
								       st->sensor_type);
			}
			if (!manager)
				manager = htg_sensor_hf_first_manager();
			if (manager)
				WRITE_ONCE(htg_sensor_evtest_manager, manager);
		}
		if (manager) {
			ret = htg_sensor_call_io_report(io_report, manager, &ev);
			called = true;
		}
	}

	if (!called) {
		st->no_sym++;
		st->status_bits |= HTFG_SENSOR_EVTEST_ST_LAST_NOSYM;
		st->last_event_ts = now_ns;
		WRITE_ONCE(htg_sensor_evtest_on, false);
		htg_sensor_evtest_next_ns = 0;
		return;
	}
	if (ret == 0) {
		st->call_ok++;
		st->status_bits |= HTFG_SENSOR_EVTEST_ST_LAST_OK;
	} else if (ret == -EAGAIN) {
		st->eagain++;
		st->status_bits |= HTFG_SENSOR_EVTEST_ST_LAST_EAGAIN;
	} else {
		st->other_err++;
	}

	st->last_event_ts = now_ns;
	if (st->max_count && st->attempts >= st->max_count) {
		WRITE_ONCE(htg_sensor_evtest_on, false);
		htg_sensor_evtest_next_ns = 0;
	} else {
		htg_sensor_evtest_next_ns =
			now_ns + (u64)st->period_ms * 1000000ULL;
	}
}

/*
 * Called from vfs_read() after a successful file operation.  Runs in
 * process context; copy_from_user is allowed.  In Phase 0B diagnostics
 * mode it never modifies the buffer.  In Phase 1 TEST_ON mode it rewrites
 * only the defined words of DATA_ACTION target events with copy_to_user.
 */
void htg_sensor_on_read(struct file *file, char __user *buf, ssize_t ret)
{
	struct htg_sensor_event ev;
	struct htfg_sensor_status *st = &htg_sensor_status;
	bool diag_on;
	bool test_on;
	bool sweep_on;
	bool evtest_on;
	size_t len;
	size_t off;
	u64 start_ns;
	u64 end_ns;
	u64 dur_us;
	u32 mode;

	if ((!READ_ONCE(htg_sensor_diag_on) &&
	     !READ_ONCE(htg_sensor_test_on) &&
	     !READ_ONCE(htg_sensor_sweep_on) &&
	     !READ_ONCE(htg_sensor_evtest_on)) || ret <= 0 || !buf)
		return;

	mode = htg_sensor_match(file);
	if (!mode)
		return;

	len = (size_t)ret;
	mutex_lock(&htg_sensor_lock);
	diag_on = READ_ONCE(htg_sensor_diag_on);
	test_on = READ_ONCE(htg_sensor_test_on);
	sweep_on = READ_ONCE(htg_sensor_sweep_on);
	evtest_on = READ_ONCE(htg_sensor_evtest_on);
	if (!diag_on && !test_on && !sweep_on && !evtest_on) {
		mutex_unlock(&htg_sensor_lock);
		return;
	}

	start_ns = ktime_get_ns();
	if (diag_on) {
		st->hook_calls++;
		st->last_read_ret = (u32)ret;
		st->bytes_seen += (u64)ret;
		if (!st->match_mode)
			st->match_mode = mode;
	}

	off = 0;
	while (off + sizeof(ev) <= len) {
		if (copy_from_user(&ev, buf + off, sizeof(ev))) {
			if (diag_on)
				st->copy_faults++;
			else
				st->rewrite_faults++;
			break;
		}
		if (diag_on)
			htg_sensor_note_event_locked(&ev);
		{
			bool rewritten = false;

			if (sweep_on)
				rewritten = htg_sensor_sweep_rewrite(&ev);
			if (!rewritten && test_on)
				rewritten = htg_sensor_test_rewrite(&ev);
			if (rewritten) {
				if (copy_to_user(buf + off, &ev, sizeof(ev)))
					st->rewrite_faults++;
				else
					st->rewrite_events++;
			}
		}
		off += sizeof(ev);
	}
	if (diag_on && len % sizeof(ev))
		st->incomplete_bytes += (u32)(len % sizeof(ev));

	if (diag_on) {
		end_ns = ktime_get_ns();
		dur_us = (end_ns - start_ns) / 1000;
		st->last_hook_us = dur_us;
		st->total_hook_us += dur_us;
	}
	if (evtest_on)
		htg_sensor_evtest_tick_locked(ktime_get_boottime_ns());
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
	if (flags & (HTFG_SENSOR_F_DIAG_ON | HTFG_SENSOR_F_TEST_ON |
		     HTFG_SENSOR_F_SWEEP_ON))
		htg_sensor_resolve();

	mutex_lock(&htg_sensor_lock);
	if (flags & HTFG_SENSOR_F_RESET) {
		htg_sensor_reset_locked();
		htg_sensor_pocket_sweep_seq = 0;
	}
	if (flags & HTFG_SENSOR_F_DIAG_ON)
		WRITE_ONCE(htg_sensor_diag_on, true);
	if (flags & HTFG_SENSOR_F_DIAG_OFF)
		WRITE_ONCE(htg_sensor_diag_on, false);
	if (flags & HTFG_SENSOR_F_TEST_ON)
		WRITE_ONCE(htg_sensor_test_on, true);
	if (flags & HTFG_SENSOR_F_TEST_OFF)
		WRITE_ONCE(htg_sensor_test_on, false);
	if (flags & HTFG_SENSOR_F_SWEEP_ON) {
		WRITE_ONCE(htg_sensor_sweep_on, true);
		htg_sensor_pocket_sweep_seq = 0;
	}
	if (flags & HTFG_SENSOR_F_SWEEP_OFF)
		WRITE_ONCE(htg_sensor_sweep_on, false);

	on = READ_ONCE(htg_sensor_diag_on);
	htg_sensor_status.size = HTFG_SENSOR_STATUS_SIZE;
	htg_sensor_status.version = 1;
	htg_sensor_status.flags = htg_sensor_cur_flags();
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
	htg_sensor_status.flags = htg_sensor_cur_flags();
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

void htg_sensor_op_evtest(struct htfg_op *kop)
{
	struct htfg_sensor_evtest cfg;
	struct htfg_sensor_evtest *st = &htg_sensor_evtest_cfg;
	u32 flags;
	u32 bits;
	bool req_on;
	bool req_off;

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
	if (cfg.size != HTFG_SENSOR_EVTEST_SIZE ||
	    (cfg.flags & ~HTFG_SENSOR_EVTEST_F_ALL)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	flags = cfg.flags;
	req_on = (flags & HTFG_SENSOR_EVTEST_F_ON) != 0;
	req_off = (flags & HTFG_SENSOR_EVTEST_F_OFF) != 0;
	if (req_on && req_off) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (req_on) {
		if (cfg.sensor_type == 0 ||
		    cfg.sensor_type > HTFG_SENSOR_HF_TYPE_MAX ||
		    cfg.accuracy > 3 ||
		    cfg.action != 0 ||
		    cfg.period_ms < 100 || cfg.period_ms > 600000 ||
		    cfg.max_count > 10000) {
			kop->out = (u32)-EINVAL;
			return;
		}
	}

	htg_sensor_resolve();

	mutex_lock(&htg_sensor_lock);
	if (flags & HTFG_SENSOR_EVTEST_F_RESET) {
		memset(st, 0, sizeof(*st));
		st->size = HTFG_SENSOR_EVTEST_SIZE;
		htg_sensor_evtest_next_ns = 0;
		WRITE_ONCE(htg_sensor_evtest_on, false);
	}
	if (req_on) {
		st->size = HTFG_SENSOR_EVTEST_SIZE;
		st->period_ms = cfg.period_ms;
		st->max_count = cfg.max_count;
		st->sensor_type = cfg.sensor_type;
		st->accuracy = cfg.accuracy;
		st->action = 0;
		st->reserved0 = 0;
		memcpy(st->word, cfg.word, sizeof(st->word));
		st->attempts = 0;
		st->call_ok = 0;
		st->eagain = 0;
		st->no_sym = 0;
		st->other_err = 0;
		st->last_event_ts = 0;
		st->last_attempt_ns = 0;
		st->status_bits = 0;
		WRITE_ONCE(htg_sensor_evtest_manager, NULL);
		htg_sensor_evtest_next_ns = ktime_get_boottime_ns();
		WRITE_ONCE(htg_sensor_evtest_on, true);
	}
	if (req_off) {
		htg_sensor_evtest_next_ns = 0;
		WRITE_ONCE(htg_sensor_evtest_on, false);
	}

	bits = htg_sensor_evtest_sym_bits_locked();
	if (READ_ONCE(htg_sensor_evtest_on))
		bits |= HTFG_SENSOR_EVTEST_ST_ACTIVE;
	bits |= st->status_bits & (HTFG_SENSOR_EVTEST_ST_LAST_OK |
				   HTFG_SENSOR_EVTEST_ST_LAST_EAGAIN |
				   HTFG_SENSOR_EVTEST_ST_LAST_NOSYM);
	st->status_bits = bits;

	cfg.size = HTFG_SENSOR_EVTEST_SIZE;
	cfg.flags = flags;
	cfg.period_ms = st->period_ms;
	cfg.max_count = st->max_count;
	cfg.sensor_type = st->sensor_type;
	cfg.accuracy = st->accuracy;
	cfg.action = st->action;
	cfg.reserved0 = 0;
	memcpy(cfg.word, st->word, sizeof(cfg.word));
	cfg.status_bits = bits;
	cfg.attempts = st->attempts;
	cfg.call_ok = st->call_ok;
	cfg.eagain = st->eagain;
	cfg.no_sym = st->no_sym;
	cfg.last_event_ts = st->last_event_ts;
	cfg.last_attempt_ns = st->last_attempt_ns;
	cfg.other_err = st->other_err;
	cfg.reserved1 = 0;
	kop->count = READ_ONCE(htg_sensor_evtest_on) ? 1 : 0;
	mutex_unlock(&htg_sensor_lock);

	if (copy_to_user((void __user *)kop->buf, &cfg, sizeof(cfg))) {
		kop->out = (u32)-EFAULT;
		return;
	}
}
