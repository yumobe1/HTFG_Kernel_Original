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
#include <linux/slab.h>
#include <linux/math64.h>
#include <linux/crc32.h>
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
static_assert(sizeof(struct htfg_sensor_p2_ctrl) == HTFG_SENSOR_P2_CTRL_SIZE,
	      "htfg_sensor_p2_ctrl size mismatch");
static_assert(sizeof(struct htfg_sensor_p2_status) == HTFG_SENSOR_P2_STATUS_SIZE,
	      "htfg_sensor_p2_status size mismatch");

/*
 * Phase 2C chunk wire format (little-endian, layout identical to M2
 * SensorChunk.java; numeric payloads are vendor fixed-point int32 words,
 * the kernel does no floating point).
 */
struct htg_p2_chunk_hdr {
	char magic[4];
	s32 version;
	s32 header_size;
	s32 block_count;
	s64 chunk_id;
	s64 start_virtual_ns;
	s64 duration_ns;
	s32 event_count;
	s32 flags;
	s32 payload_length;
	u32 payload_crc32;
	s32 reserved[2];
} __packed;

struct htg_p2_block_hdr {
	s32 type;
	s32 record_count;
	s32 record_size;
	s32 reserved;
} __packed;

struct htg_p2_cont_rec {
	s64 rel_ns;
	s32 accuracy;
	s32 value_count;
	s32 word[6];
} __packed;

struct htg_p2_event_rec {
	s64 rel_ns;
	s32 android_type;
	s32 hf_type;
	s32 reporting_mode;
	s32 wakeup;
	s32 accuracy;
	s32 api;
	s32 value_count;
	s32 word[16];
} __packed;

static_assert(sizeof(struct htg_p2_chunk_hdr) == 64,
	      "p2 chunk header size mismatch");
static_assert(sizeof(struct htg_p2_block_hdr) == 16,
	      "p2 block header size mismatch");
static_assert(sizeof(struct htg_p2_cont_rec) == 40,
	      "p2 continuous record size mismatch");
static_assert(sizeof(struct htg_p2_event_rec) == 100,
	      "p2 event record size mismatch");

#define HTG_SENSOR_P2_CONT_NUM	12
#define HTG_P2_EVENT_BLOCK_TYPE	((s32)0xFFFFFFFF)

/*
 * Finished-slot retention grace.  HAL may return events of different sensor
 * types out of timestamp order within one read (each type FIFO is monotonic,
 * the cross-type merge is not), so a lagging type's event can still belong
 * to the previous chunk after another type moved past the boundary.  Events
 * are mapped to the slot that contains their own virtual timestamp; the
 * oldest slot is only popped once v is GRACE past its end.
 */
#define HTG_P2_SLOT_POP_GRACE_NS	(500LL * 1000000LL)

static const u8 htg_sensor_p2_cont_types[HTG_SENSOR_P2_CONT_NUM] = {
	1, 2, 3, 4, 9, 10, 11, 14, 15, 16, 20, 35
};

struct htg_p2_block {
	s32 type;
	u32 rec_size;
	u32 count;
	u32 data_off;	/* offset from slot->buf start */
	u32 cur;	/* continuous sample cursor */
	u32 ev_cur;	/* event cursor */
};

struct htg_p2_slot {
	u8 *buf;
	u32 len;
	s64 start_vns;
	s64 duration_ns;
	u64 chunk_id;
	u32 flags;
	u32 block_count;
	struct htg_p2_block blocks[HTFG_SENSOR_P2_MAX_BLOCKS];
};

struct htg_p2_inj_mark {
	u64 ts;
	u8 type;
	u8 valid;
};

/*
 * M3.3 light fallback bridge duration.  When playback stops (STOP) or runs
 * out of chunks, each continuous type is linearly converged from its last
 * virtual output word to the live real word over this interval using
 * fixed-point integer math, after which real data passes through.  A gap
 * longer than this skips the bridge and passes real data directly.
 */
#define HTG_P2_BRIDGE_NS	(500LL * 1000000LL)

/* Phase 2C playback state; all protected by htg_sensor_lock. */
static u32 htg_sensor_p2_state = HTFG_SENSOR_P2_ST_IDLE;
static u32 htg_sensor_p2_flags;
static u64 htg_sensor_p2_anchor_ns;
static s64 htg_sensor_p2_base_vns;
static struct htg_p2_slot htg_sensor_p2_slots[HTFG_SENSOR_P2_SLOTS];
static u32 htg_sensor_p2_ring;
static bool htg_sensor_p2_feed_cont;
static s64 htg_sensor_p2_next_vns;
static u64 htg_sensor_p2_next_chunk_id;
static u64 htg_sensor_p2_last_inj_ts[HTFG_SENSOR_HF_TYPE_MAX + 1];
static struct htg_p2_inj_mark htg_sensor_p2_inj_ring[HTFG_SENSOR_P2_INJ_RING];
static u32 htg_sensor_p2_inj_idx;
static void *htg_sensor_p2_manager;
static s32 htg_sensor_p2_last_out[HTFG_SENSOR_HF_TYPE_MAX + 1][6];
static u8 htg_sensor_p2_last_out_vc[HTFG_SENSOR_HF_TYPE_MAX + 1];
static u8 htg_sensor_p2_last_out_valid[HTFG_SENSOR_HF_TYPE_MAX + 1];
static u64 htg_sensor_p2_bridge_start_ns;
static u32 htg_sensor_p2_bridge_from;
static u64 htg_sensor_p2_filter_ns;
static struct htfg_sensor_p2_status htg_sensor_p2_st;

static void htg_sensor_p2_fire_events_locked(s64 v, u64 now);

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
static u64 htg_sensor_resolve_next_ns;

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
	u64 now;

	if (READ_ONCE(htg_sensor_hf_read) &&
	    READ_ONCE(htg_sensor_hf_fops) &&
	    READ_ONCE(htg_sensor_hfcore) &&
	    READ_ONCE(htg_sensor_hf_find_client) &&
	    READ_ONCE(htg_sensor_hf_find_manager) &&
	    READ_ONCE(htg_sensor_hf_io_report))
		return;
	/*
	 * A missing symbol makes kallsyms_lookup_name() scan the whole table
	 * (tens of ms).  Retry missing lookups at most once per second so
	 * CTRL/FEED/STATUS stay fast while still recovering if a vendor module
	 * is loaded later.
	 */
	now = ktime_get_boottime_ns();
	if (now < READ_ONCE(htg_sensor_resolve_next_ns))
		return;
	WRITE_ONCE(htg_sensor_resolve_next_ns, now + 1000000000ULL);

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
 * Phase 2C: chunk playback helpers.  All *_locked helpers must be called
 * with htg_sensor_lock held.
 */
static bool htg_sensor_p2_is_cont_type(u32 type)
{
	int i;

	for (i = 0; i < HTG_SENSOR_P2_CONT_NUM; i++)
		if (htg_sensor_p2_cont_types[i] == type)
			return true;
	return false;
}

static bool htg_sensor_p2_is_event_type(u8 type)
{
	switch (type) {
	case 17: case 18: case 19: case 23: case 27:
	case 75: case 79: case 81: case 82: case 83:
	case 124: case 125:
		return true;
	default:
		return false;
	}
}

static void htg_sensor_p2_free_slots_locked(void)
{
	u32 i;

	for (i = 0; i < htg_sensor_p2_ring; i++) {
		vfree(htg_sensor_p2_slots[i].buf);
		memset(&htg_sensor_p2_slots[i], 0, sizeof(htg_sensor_p2_slots[i]));
	}
	htg_sensor_p2_ring = 0;
}

static void htg_sensor_p2_stop_locked(void)
{
	htg_sensor_p2_free_slots_locked();
	htg_sensor_p2_state = HTFG_SENSOR_P2_ST_IDLE;
	htg_sensor_p2_feed_cont = false;
	htg_sensor_p2_flags = 0;
	htg_sensor_p2_anchor_ns = 0;
	htg_sensor_p2_base_vns = 0;
	htg_sensor_p2_next_vns = 0;
	htg_sensor_p2_next_chunk_id = 0;
	htg_sensor_p2_manager = NULL;
}

static void htg_sensor_p2_clear_bridge_locked(void)
{
	memset(htg_sensor_p2_last_out, 0, sizeof(htg_sensor_p2_last_out));
	memset(htg_sensor_p2_last_out_vc, 0,
	       sizeof(htg_sensor_p2_last_out_vc));
	memset(htg_sensor_p2_last_out_valid, 0,
	       sizeof(htg_sensor_p2_last_out_valid));
	htg_sensor_p2_bridge_start_ns = 0;
	htg_sensor_p2_bridge_from = 0;
	WRITE_ONCE(htg_sensor_p2_filter_ns, 0);
}

static void htg_sensor_p2_clear_counters_locked(void)
{
	htg_sensor_p2_st.chunk_id = ~0ULL;
	htg_sensor_p2_st.anchor_real_ns = 0;
	htg_sensor_p2_st.virtual_now_ns = 0;
	htg_sensor_p2_st.last_real_ts_ns = 0;
	htg_sensor_p2_st.started_chunks = 0;
	htg_sensor_p2_st.completed_chunks = 0;
	htg_sensor_p2_st.rewritten_events = 0;
	htg_sensor_p2_st.injected_events = 0;
	htg_sensor_p2_st.suppressed_events = 0;
	htg_sensor_p2_st.inject_fail = 0;
	htg_sensor_p2_st.underrun = 0;
	htg_sensor_p2_st.skipped_stale = 0;
	htg_sensor_p2_st.last_err = 0;
}

static int htg_sensor_p2_parse(const u8 *buf, u32 len, struct htg_p2_slot *meta)
{
	const struct htg_p2_chunk_hdr *hdr =
		(const struct htg_p2_chunk_hdr *)buf;
	u32 pos, nblocks = 0, nevents = 0;
	bool seen_events = false;
	u64 crc;

	if (len < sizeof(*hdr) || len > HTFG_SENSOR_P2_MAX_CHUNK)
		return -EINVAL;
	if (memcmp(hdr->magic, "HTGC", 4) != 0)
		return -EINVAL;
	if (hdr->version != 1 || hdr->header_size != (s32)sizeof(*hdr))
		return -EINVAL;
	if (hdr->payload_length < 0 ||
	    (u32)hdr->payload_length != len - (u32)sizeof(*hdr))
		return -EINVAL;
	if (hdr->block_count <= 0 ||
	    hdr->block_count > HTFG_SENSOR_P2_MAX_BLOCKS)
		return -EINVAL;
	if (hdr->event_count < 0)
		return -EINVAL;
	if (hdr->flags & ~((1 << 0) | (1 << 1)))
		return -EINVAL;
	if (hdr->duration_ns <= 0 ||
	    hdr->duration_ns > (s64)24 * 60 * 60 * 1000000000LL)
		return -EINVAL;

	crc = crc32_le(~0u, buf + sizeof(*hdr),
		       (size_t)hdr->payload_length) ^ ~0u;
	if (crc != hdr->payload_crc32)
		return -EINVAL;

	meta->buf = NULL;
	meta->len = len;
	meta->chunk_id = (u64)hdr->chunk_id;
	meta->start_vns = hdr->start_virtual_ns;
	meta->duration_ns = hdr->duration_ns;
	meta->flags = (u32)hdr->flags;
	meta->block_count = 0;

	pos = sizeof(*hdr);
	while (pos < len) {
		const struct htg_p2_block_hdr *bh;
		u64 bytes;
		u32 j;
		s64 prev = -1;

		if (len - pos < sizeof(*bh))
			return -EINVAL;
		bh = (const struct htg_p2_block_hdr *)(buf + pos);
		pos += sizeof(*bh);
		if (bh->record_count < 0 || bh->record_size <= 0)
			return -EINVAL;
		bytes = (u64)(u32)bh->record_count * (u64)(u32)bh->record_size;
		if (bytes > (u64)(len - pos))
			return -EINVAL;
		if (nblocks >= HTFG_SENSOR_P2_MAX_BLOCKS)
			return -EINVAL;

		if (bh->type == HTG_P2_EVENT_BLOCK_TYPE) {
			if (seen_events || bh->record_size != 100)
				return -EINVAL;
			seen_events = true;
			for (j = 0; j < (u32)bh->record_count; j++) {
				const struct htg_p2_event_rec *r =
					(const struct htg_p2_event_rec *)
					(buf + pos + (size_t)j * 100);
				if (r->rel_ns < 0 ||
				    r->rel_ns >= hdr->duration_ns)
					return -EINVAL;
				if (prev >= 0 && r->rel_ns < prev)
					return -EINVAL;
				prev = r->rel_ns;
				if (r->hf_type < 1 ||
				    r->hf_type > HTFG_SENSOR_HF_TYPE_MAX)
					return -EINVAL;
				if (r->value_count < 0 || r->value_count > 16)
					return -EINVAL;
			}
			nevents += (u32)bh->record_count;
		} else {
			u32 k;

			if (!htg_sensor_p2_is_cont_type((u32)bh->type))
				return -EINVAL;
			if (bh->record_size != 40)
				return -EINVAL;
			for (k = 0; k < nblocks; k++)
				if (meta->blocks[k].type == bh->type)
					return -EINVAL;
			for (j = 0; j < (u32)bh->record_count; j++) {
				const struct htg_p2_cont_rec *r =
					(const struct htg_p2_cont_rec *)
					(buf + pos + (size_t)j * 40);
				if (r->rel_ns < 0 ||
				    r->rel_ns >= hdr->duration_ns)
					return -EINVAL;
				if (prev >= 0 && r->rel_ns < prev)
					return -EINVAL;
				prev = r->rel_ns;
				if (r->value_count < 0 || r->value_count > 6)
					return -EINVAL;
			}
		}

		meta->blocks[nblocks].type = bh->type;
		meta->blocks[nblocks].rec_size = (u32)bh->record_size;
		meta->blocks[nblocks].count = (u32)bh->record_count;
		meta->blocks[nblocks].data_off = pos;
		meta->blocks[nblocks].cur = 0;
		meta->blocks[nblocks].ev_cur = 0;
		nblocks++;
		pos += (u32)bytes;
	}
	if (pos != len || nblocks != (u32)hdr->block_count)
		return -EINVAL;
	if (nevents != (u32)hdr->event_count)
		return -EINVAL;
	meta->block_count = nblocks;
	return 0;
}

static int htg_sensor_p2_select_slot_locked(s64 v,
					    struct htg_p2_slot **out)
{
	u32 i;

	while (htg_sensor_p2_ring > 0) {
		struct htg_p2_slot *s = &htg_sensor_p2_slots[0];

		if (v < s->start_vns + s->duration_ns +
			    HTG_P2_SLOT_POP_GRACE_NS)
			break;
		htg_sensor_p2_st.completed_chunks++;
		vfree(s->buf);
		htg_sensor_p2_ring--;
		if (htg_sensor_p2_ring > 0) {
			memmove(&htg_sensor_p2_slots[0],
				&htg_sensor_p2_slots[1],
				htg_sensor_p2_ring *
					sizeof(htg_sensor_p2_slots[0]));
			htg_sensor_p2_st.started_chunks++;
			htg_sensor_p2_st.chunk_id =
				htg_sensor_p2_slots[0].chunk_id;
		}
		memset(&htg_sensor_p2_slots[htg_sensor_p2_ring], 0,
		       sizeof(htg_sensor_p2_slots[0]));
	}
	for (i = 0; i < htg_sensor_p2_ring; i++) {
		struct htg_p2_slot *s = &htg_sensor_p2_slots[i];

		if (v < s->start_vns + s->duration_ns) {
			*out = s;
			htg_sensor_p2_st.chunk_id = s->chunk_id;
			return 0;
		}
	}
	htg_sensor_p2_st.chunk_id = ~0ULL;
	return -ENODATA;
}

static struct htg_p2_block *htg_sensor_p2_find_block(struct htg_p2_slot *s,
						     s32 type)
{
	u32 i;

	for (i = 0; i < s->block_count; i++)
		if (s->blocks[i].type == type)
			return &s->blocks[i];
	return NULL;
}

static bool htg_sensor_p2_inj_mark_find_locked(u8 type, u64 ts)
{
	u32 i;

	for (i = 0; i < HTFG_SENSOR_P2_INJ_RING; i++) {
		if (htg_sensor_p2_inj_ring[i].valid &&
		    htg_sensor_p2_inj_ring[i].type == type &&
		    htg_sensor_p2_inj_ring[i].ts == ts)
			return true;
	}
	return false;
}

static bool htg_sensor_p2_has_last_out_locked(void)
{
	int i;

	for (i = 0; i < HTG_SENSOR_P2_CONT_NUM; i++)
		if (htg_sensor_p2_last_out_valid[htg_sensor_p2_cont_types[i]])
			return true;
	return false;
}

/*
 * Complete an exit/exhaustion bridge.  The exit time is bridge_start + 500ms;
 * when F_EVENTS was active, real event-type DATA events with a timestamp
 * older than that (cached in the HAL during playback) stay suppressed in the
 * post-exit filter until the real stream catches up.
 */
static void htg_sensor_p2_finish_bridge_locked(void)
{
	u32 from = htg_sensor_p2_bridge_from;
	u64 end = htg_sensor_p2_bridge_start_ns + (u64)HTG_P2_BRIDGE_NS;

	if (htg_sensor_p2_flags & HTFG_SENSOR_P2_F_EVENTS)
		WRITE_ONCE(htg_sensor_p2_filter_ns, end);
	htg_sensor_p2_bridge_start_ns = 0;
	htg_sensor_p2_bridge_from = 0;
	if (from == HTFG_SENSOR_P2_ST_IDLE) {
		htg_sensor_p2_stop_locked();
	} else {
		htg_sensor_p2_state = HTFG_SENSOR_P2_ST_FALLBACK;
		htg_sensor_p2_feed_cont = false;
		htg_sensor_p2_st.chunk_id = ~0ULL;
	}
}

/*
 * Enter the light fallback bridge towards the real stream.  'from' is the
 * state to enter once the bridge completes (IDLE after STOP, FALLBACK after
 * chunk exhaustion); 'start_ns' is the real boottime at which the bridge
 * begins (STOP time, or the virtual exhaustion time for underrun).
 * Chunk buffers are released immediately: the bridge only needs the last
 * virtual output per continuous type.
 */
static void htg_sensor_p2_begin_bridge_locked(u32 from, u64 start_ns)
{
	if (!htg_sensor_p2_has_last_out_locked()) {
		/* Nothing virtual was output: go straight to the target state. */
		if (htg_sensor_p2_flags & HTFG_SENSOR_P2_F_EVENTS)
			WRITE_ONCE(htg_sensor_p2_filter_ns, start_ns);
		if (from == HTFG_SENSOR_P2_ST_IDLE) {
			htg_sensor_p2_stop_locked();
		} else {
			htg_sensor_p2_free_slots_locked();
			htg_sensor_p2_feed_cont = false;
			htg_sensor_p2_st.underrun++;
			htg_sensor_p2_st.chunk_id = ~0ULL;
			htg_sensor_p2_state = HTFG_SENSOR_P2_ST_FALLBACK;
		}
		return;
	}
	htg_sensor_p2_st.completed_chunks += htg_sensor_p2_ring;
	htg_sensor_p2_free_slots_locked();
	htg_sensor_p2_feed_cont = false;
	htg_sensor_p2_bridge_from = from;
	htg_sensor_p2_bridge_start_ns = start_ns;
	htg_sensor_p2_st.chunk_id = ~0ULL;
	if (from == HTFG_SENSOR_P2_ST_FALLBACK)
		htg_sensor_p2_st.underrun++;
	htg_sensor_p2_state = HTFG_SENSOR_P2_ST_BRIDGING;
}

static bool htg_sensor_p2_suppress_event_locked(struct htg_sensor_event *ev,
						u64 ts)
{
	if (!(htg_sensor_p2_flags & HTFG_SENSOR_P2_F_EVENTS))
		return false;
	if (htg_sensor_p2_inj_mark_find_locked(ev->sensor_type, ts))
		return false;
	ev->action = HTFG_SENSOR_P2_SUPPRESS_ACTION;
	htg_sensor_p2_st.suppressed_events++;
	return true;
}

/*
 * Bridge one continuous DATA event: word[k] = last_out + (real - last_out) *
 * elapsed / BRIDGE_NS, integer arithmetic only (clamped to [0, BRIDGE_NS]).
 * Events at/after the bridge end finish the bridge and pass real unchanged.
 * A type with no recorded virtual output passes real directly.
 */
static bool htg_sensor_p2_bridge_cont_locked(struct htg_sensor_event *ev,
					     u64 elapsed)
{
	u8 type = ev->sensor_type;
	u32 vc, k;
	s64 num = (s64)elapsed;

	if (!htg_sensor_p2_last_out_valid[type])
		return false;
	vc = htg_sensor_p2_last_out_vc[type];
	if (vc == 0)
		return false;
	if (vc > 6)
		vc = 6;
	for (k = 0; k < vc; k++) {
		s64 src = htg_sensor_p2_last_out[type][k];
		s64 diff = (s64)ev->word[k] - src;
		s64 delta = diff * num;

		if (delta >= 0)
			delta = (delta + HTG_P2_BRIDGE_NS / 2) /
				HTG_P2_BRIDGE_NS;
		else
			delta = (delta - HTG_P2_BRIDGE_NS / 2) /
				HTG_P2_BRIDGE_NS;
		ev->word[k] = (s32)(src + delta);
	}
	return true;
}

static bool htg_sensor_p2_filter_event_locked(struct htg_sensor_event *ev,
					      u64 ts)
{
	u64 f = READ_ONCE(htg_sensor_p2_filter_ns);

	if (!f || ev->action != 0)
		return false;
	/*
	 * Only a fresh event-type DATA event ends the filter; continuous
	 * events never clear it, so a lagging stale event-type record later
	 * in the same read (cross-type disorder) is still dropped.
	 */
	if (!htg_sensor_p2_is_event_type(ev->sensor_type))
		return false;
	if (ts >= f) {
		/* Real event stream caught up: stop filtering. */
		WRITE_ONCE(htg_sensor_p2_filter_ns, 0);
		return false;
	}
	if (htg_sensor_p2_inj_mark_find_locked(ev->sensor_type, ts))
		return false;
	ev->action = HTFG_SENSOR_P2_SUPPRESS_ACTION;
	htg_sensor_p2_st.suppressed_events++;
	return true;
}

/*
 * Process one 76-byte event while PLAYING.  Returns true when the event was
 * modified and must be written back with copy_to_user.  On chunk exhaustion
 * the state moves to BRIDGING and this event is bridged instead of passed
 * through raw.
 */
static bool htg_sensor_p2_process_playing_locked(struct htg_sensor_event *ev,
						 u64 ts)
{
	s64 v, rel;
	struct htg_p2_slot *s;
	struct htg_p2_block *b;
	const struct htg_p2_cont_rec *r;
	u32 k, vc;

	if (ev->action == 0 && htg_sensor_p2_is_event_type(ev->sensor_type))
		return htg_sensor_p2_suppress_event_locked(ev, ts);

	if (ev->action != 0 || !htg_sensor_p2_is_cont_type(ev->sensor_type))
		return false;
	if (ts < htg_sensor_p2_anchor_ns) {
		htg_sensor_p2_st.skipped_stale++;
		return false;
	}
	v = htg_sensor_p2_base_vns + (s64)(ts - htg_sensor_p2_anchor_ns);
	if (htg_sensor_p2_flags & HTFG_SENSOR_P2_F_EVENTS) {
		/*
		 * Fire due events before select_slot: this event may push v
		 * past the final chunk end (underrun), and events scheduled
		 * just before that boundary must not be dropped.
		 */
		s64 vmax = htg_sensor_p2_base_vns +
			(s64)(htg_sensor_p2_st.last_real_ts_ns -
			      htg_sensor_p2_anchor_ns);
		htg_sensor_p2_fire_events_locked(vmax, ktime_get_boottime_ns());
	}
	if (htg_sensor_p2_select_slot_locked(v, &s) < 0) {
		u64 t_end = htg_sensor_p2_anchor_ns +
			(u64)(htg_sensor_p2_next_vns -
			      htg_sensor_p2_base_vns);

		htg_sensor_p2_begin_bridge_locked(
			HTFG_SENSOR_P2_ST_FALLBACK, t_end);
		if (htg_sensor_p2_state == HTFG_SENSOR_P2_ST_BRIDGING) {
			u64 elapsed = ts > t_end ? ts - t_end : 0;

			if (elapsed >= (u64)HTG_P2_BRIDGE_NS) {
				htg_sensor_p2_finish_bridge_locked();
				return htg_sensor_p2_filter_event_locked(
					ev, ts);
			}
			return htg_sensor_p2_bridge_cont_locked(
				ev, elapsed);
		}
		return false;
	}
	htg_sensor_p2_st.virtual_now_ns = (u64)(v - htg_sensor_p2_base_vns);
	b = htg_sensor_p2_find_block(s, ev->sensor_type);
	if (!b || b->count == 0)
		return false;
	rel = v - s->start_vns;
	if (rel < 0)
		rel = 0;
	while (b->cur > 0) {
		const struct htg_p2_cont_rec *cur =
			(const struct htg_p2_cont_rec *)(s->buf + b->data_off +
				(size_t)b->cur * b->rec_size);

		if (cur->rel_ns <= rel)
			break;
		b->cur--;
	}
	while (b->cur + 1 < b->count) {
		const struct htg_p2_cont_rec *next =
			(const struct htg_p2_cont_rec *)(s->buf + b->data_off +
				(size_t)(b->cur + 1) * b->rec_size);

		if (next->rel_ns > rel)
			break;
		b->cur++;
	}
	r = (const struct htg_p2_cont_rec *)(s->buf + b->data_off +
					     (size_t)b->cur * b->rec_size);
	for (k = 0; k < (u32)r->value_count && k < 6; k++)
		ev->word[k] = r->word[k];
	vc = (u32)r->value_count;
	if (vc > 6)
		vc = 6;
	for (k = 0; k < vc; k++)
		htg_sensor_p2_last_out[ev->sensor_type][k] = r->word[k];
	htg_sensor_p2_last_out_vc[ev->sensor_type] = (u8)vc;
	htg_sensor_p2_last_out_valid[ev->sensor_type] = 1;
	htg_sensor_p2_st.rewritten_events++;
	return true;
}

static bool htg_sensor_p2_process_bridging_locked(struct htg_sensor_event *ev,
						  u64 ts)
{
	u64 elapsed = ts > htg_sensor_p2_bridge_start_ns
			? ts - htg_sensor_p2_bridge_start_ns : 0;

	if (elapsed >= (u64)HTG_P2_BRIDGE_NS) {
		htg_sensor_p2_finish_bridge_locked();
		return htg_sensor_p2_filter_event_locked(ev, ts);
	}
	if (ev->action == 0 && htg_sensor_p2_is_event_type(ev->sensor_type))
		return htg_sensor_p2_suppress_event_locked(ev, ts);
	if (ev->action != 0 || !htg_sensor_p2_is_cont_type(ev->sensor_type))
		return false;
	return htg_sensor_p2_bridge_cont_locked(ev, elapsed);
}

static bool htg_sensor_p2_process_event_locked(struct htg_sensor_event *ev)
{
	u64 ts = ev->timestamp > 0 ? (u64)ev->timestamp : 0;
	u32 state = htg_sensor_p2_state;

	/*
	 * Only DATA_ACTION events advance the virtual clock.  FLUSH/BIAS/CALI
	 * events can carry synthetic or stale timestamps; letting them move
	 * last_real_ts_ns would jump v and fire events early or underrun.
	 */
	if (ev->action == 0 && ts > htg_sensor_p2_st.last_real_ts_ns)
		htg_sensor_p2_st.last_real_ts_ns = ts;
	if (state == HTFG_SENSOR_P2_ST_PLAYING)
		return htg_sensor_p2_process_playing_locked(ev, ts);
	if (state == HTFG_SENSOR_P2_ST_BRIDGING)
		return htg_sensor_p2_process_bridging_locked(ev, ts);
	if (READ_ONCE(htg_sensor_p2_filter_ns))
		return htg_sensor_p2_filter_event_locked(ev, ts);
	return false;
}

static int htg_sensor_p2_call_inject_locked(struct htg_sensor_event *ev)
{
	htg_hf_find_client_fn find_client;
	htg_hf_find_manager_fn find_manager;
	htg_hf_io_report_fn io_report;
	void *core;
	void *manager;

	core = (void *)READ_ONCE(htg_sensor_hfcore);
	find_client =
		(htg_hf_find_client_fn)READ_ONCE(htg_sensor_hf_find_client);
	find_manager =
		(htg_hf_find_manager_fn)READ_ONCE(htg_sensor_hf_find_manager);
	io_report = (htg_hf_io_report_fn)READ_ONCE(htg_sensor_hf_io_report);

	if (core && find_client)
		return htg_sensor_call_find_client(find_client, core, ev);
	if (core && io_report) {
		manager = READ_ONCE(htg_sensor_p2_manager);
		if (!manager) {
			if (find_manager)
				manager = htg_sensor_call_find_manager(
					find_manager, core, ev->sensor_type);
			if (!manager)
				manager = htg_sensor_hf_first_manager();
			if (manager)
				WRITE_ONCE(htg_sensor_p2_manager, manager);
		}
		if (!manager)
			return -ENODEV;
		return htg_sensor_call_io_report(io_report, manager, ev);
	}
	return -ENODEV;
}

static void htg_sensor_p2_fire_events_locked(s64 v, u64 now)
{
	struct htg_p2_slot *s;
	struct htg_p2_block *eb;
	u32 i, si;

	/*
	 * Fire due events across all retained slots: an event scheduled near a
	 * chunk end must still fire even if v jumped past the boundary into
	 * the next slot (or to underrun) between two reads.
	 */
	for (si = 0; si < htg_sensor_p2_ring; si++) {
		s = &htg_sensor_p2_slots[si];
		if (s->start_vns > v)
			continue;
		eb = NULL;
		for (i = 0; i < s->block_count; i++) {
			if (s->blocks[i].type == HTG_P2_EVENT_BLOCK_TYPE) {
				eb = &s->blocks[i];
				break;
			}
		}
		if (!eb)
			continue;
		while (eb->ev_cur < eb->count) {
			const struct htg_p2_event_rec *r =
				(const struct htg_p2_event_rec *)
				(s->buf + eb->data_off +
				 (size_t)eb->ev_cur * eb->rec_size);
			struct htg_sensor_event ev;
			u64 ts;
			int ret;

			if (s->start_vns + r->rel_ns > v)
				break;
			ts = now;
			if (ts <= htg_sensor_p2_last_inj_ts[r->hf_type])
				ts = htg_sensor_p2_last_inj_ts[r->hf_type] + 1;
			memset(&ev, 0, sizeof(ev));
			ev.timestamp = (s64)ts;
			ev.sensor_type = (u8)r->hf_type;
			ev.accuracy = (u8)r->accuracy;
			ev.action = 0;
			memcpy(ev.word, r->word, sizeof(ev.word));
			ret = htg_sensor_p2_call_inject_locked(&ev);
			if (ret == 0) {
				htg_sensor_p2_last_inj_ts[r->hf_type] = ts;
				htg_sensor_p2_inj_ring[htg_sensor_p2_inj_idx].ts =
					ts;
				htg_sensor_p2_inj_ring[htg_sensor_p2_inj_idx].type =
					(u8)r->hf_type;
				htg_sensor_p2_inj_ring[htg_sensor_p2_inj_idx].valid =
					1;
				htg_sensor_p2_inj_idx =
					(htg_sensor_p2_inj_idx + 1) %
					HTFG_SENSOR_P2_INJ_RING;
				htg_sensor_p2_st.injected_events++;
				eb->ev_cur++;
			} else if (ret == -EAGAIN) {
				htg_sensor_p2_st.inject_fail++;
				break;
			} else {
				htg_sensor_p2_st.inject_fail++;
				eb->ev_cur++;
			}
		}
	}
}

static void htg_sensor_p2_tick_locked(void)
{
	u64 now;
	u64 last;
	s64 v;
	struct htg_p2_slot *s;
	u32 state = READ_ONCE(htg_sensor_p2_state);
	u64 f = READ_ONCE(htg_sensor_p2_filter_ns);

	/* Stale-event filter expires after 2s even if no fresh event arrives. */
	if (f && ktime_get_boottime_ns() > f + 2000000000ULL)
		WRITE_ONCE(htg_sensor_p2_filter_ns, 0);
	if (state == HTFG_SENSOR_P2_ST_BRIDGING) {
		last = htg_sensor_p2_st.last_real_ts_ns;
		if (last >= htg_sensor_p2_bridge_start_ns +
			    (u64)HTG_P2_BRIDGE_NS)
			htg_sensor_p2_finish_bridge_locked();
		return;
	}
	if (state != HTFG_SENSOR_P2_ST_PLAYING)
		return;
	last = htg_sensor_p2_st.last_real_ts_ns;
	if (last < htg_sensor_p2_anchor_ns)
		return;
	now = ktime_get_boottime_ns();
	v = htg_sensor_p2_base_vns + (s64)(last - htg_sensor_p2_anchor_ns);
	htg_sensor_p2_st.virtual_now_ns = (u64)(v - htg_sensor_p2_base_vns);
	if (htg_sensor_p2_flags & HTFG_SENSOR_P2_F_EVENTS)
		htg_sensor_p2_fire_events_locked(v, now);
	if (htg_sensor_p2_select_slot_locked(v, &s) < 0) {
		u64 t_end = htg_sensor_p2_anchor_ns +
			(u64)(htg_sensor_p2_next_vns -
			      htg_sensor_p2_base_vns);

		htg_sensor_p2_begin_bridge_locked(
			HTFG_SENSOR_P2_ST_FALLBACK, t_end);
		if (htg_sensor_p2_state == HTFG_SENSOR_P2_ST_BRIDGING &&
		    last >= htg_sensor_p2_bridge_start_ns +
			    (u64)HTG_P2_BRIDGE_NS)
			htg_sensor_p2_finish_bridge_locked();
	}
}

/*
 * Called from vfs_read() after a successful file operation.  Runs in
 * process context; copy_from_user is allowed.  In Phase 0B diagnostics
 * mode it never modifies the buffer.  In Phase 1 TEST_ON mode it rewrites
 * only the defined words of DATA_ACTION target events with copy_to_user.
 * In Phase 2C PLAYING mode it rewrites the continuous 12 types from the
 * current chunk, optionally injects/suppresses event-type events.  On
 * STOP or chunk exhaustion it bridges continuous values to the live real
 * stream (M3.3) and then passes real events through.
 */
void htg_sensor_on_read(struct file *file, char __user *buf, ssize_t ret)
{
	struct htg_sensor_event ev;
	struct htfg_sensor_status *st = &htg_sensor_status;
	bool diag_on;
	bool test_on;
	bool sweep_on;
	bool evtest_on;
	bool p2_buf;
	size_t len;
	size_t off;
	u64 start_ns;
	u64 end_ns;
	u64 dur_us;
	u32 mode;
	u32 p2_state;

	p2_state = READ_ONCE(htg_sensor_p2_state);
	if ((!READ_ONCE(htg_sensor_diag_on) &&
	     !READ_ONCE(htg_sensor_test_on) &&
	     !READ_ONCE(htg_sensor_sweep_on) &&
	     !READ_ONCE(htg_sensor_evtest_on) &&
	     p2_state != HTFG_SENSOR_P2_ST_PLAYING &&
	     p2_state != HTFG_SENSOR_P2_ST_BRIDGING &&
	     !READ_ONCE(htg_sensor_p2_filter_ns)) ||
	    ret <= 0 || !buf)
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
	p2_state = htg_sensor_p2_state;
	p2_buf = p2_state == HTFG_SENSOR_P2_ST_PLAYING ||
		 p2_state == HTFG_SENSOR_P2_ST_BRIDGING ||
		 READ_ONCE(htg_sensor_p2_filter_ns) != 0;
	if (!diag_on && !test_on && !sweep_on && !evtest_on && !p2_buf) {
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

			if (p2_buf) {
				rewritten =
					htg_sensor_p2_process_event_locked(&ev);
			} else {
				if (sweep_on)
					rewritten =
						htg_sensor_sweep_rewrite(&ev);
				if (!rewritten && test_on)
					rewritten =
						htg_sensor_test_rewrite(&ev);
			}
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
	if (p2_buf)
		htg_sensor_p2_tick_locked();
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

void htg_sensor_p2_op_ctrl(struct htfg_op *kop)
{
	struct htfg_sensor_p2_ctrl cfg;
	u32 cmd;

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
	cmd = cfg.cmd;
	if (cfg.size != HTFG_SENSOR_P2_CTRL_SIZE ||
	    (cmd != HTFG_SENSOR_P2_CMD_START &&
	     cmd != HTFG_SENSOR_P2_CMD_STOP &&
	     cmd != HTFG_SENSOR_P2_CMD_RESET) ||
	    (cfg.flags & ~HTFG_SENSOR_P2_F_EVENTS)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	htg_sensor_resolve();

	mutex_lock(&htg_sensor_lock);
	switch (cmd) {
	case HTFG_SENSOR_P2_CMD_START:
		if (htg_sensor_p2_state != HTFG_SENSOR_P2_ST_IDLE) {
			kop->out = (u32)-EINVAL;
			htg_sensor_p2_st.last_err = -EINVAL;
		} else if (htg_sensor_p2_ring == 0) {
			kop->out = (u32)-EAGAIN;
			htg_sensor_p2_st.last_err = -EAGAIN;
		} else {
			htg_sensor_p2_clear_counters_locked();
			htg_sensor_p2_clear_bridge_locked();
			htg_sensor_p2_flags = cfg.flags &
					      HTFG_SENSOR_P2_F_EVENTS;
			htg_sensor_p2_anchor_ns =
				ktime_get_boottime_ns();
			htg_sensor_p2_base_vns =
				htg_sensor_p2_slots[0].start_vns;
			memset(htg_sensor_p2_last_inj_ts, 0,
			       sizeof(htg_sensor_p2_last_inj_ts));
			memset(htg_sensor_p2_inj_ring, 0,
			       sizeof(htg_sensor_p2_inj_ring));
			htg_sensor_p2_inj_idx = 0;
			htg_sensor_p2_manager = NULL;
			htg_sensor_p2_state = HTFG_SENSOR_P2_ST_PLAYING;
			htg_sensor_p2_st.started_chunks = 1;
			htg_sensor_p2_st.chunk_id =
				htg_sensor_p2_slots[0].chunk_id;
			htg_sensor_p2_st.anchor_real_ns =
				htg_sensor_p2_anchor_ns;
		}
		break;
	case HTFG_SENSOR_P2_CMD_STOP:
		if (htg_sensor_p2_state == HTFG_SENSOR_P2_ST_PLAYING)
			/*
			 * Anchor the exit bridge in the event-timestamp domain:
			 * the last real DATA timestamp already processed is the
			 * final virtual output's timestamp, so the next event
			 * starts the 500ms ramp regardless of any offset between
			 * HAL timestamps and ktime_get_boottime_ns().
			 */
			htg_sensor_p2_begin_bridge_locked(
				HTFG_SENSOR_P2_ST_IDLE,
				htg_sensor_p2_st.last_real_ts_ns);
		else if (htg_sensor_p2_state != HTFG_SENSOR_P2_ST_BRIDGING)
			htg_sensor_p2_stop_locked();
		htg_sensor_p2_st.last_err = 0;
		break;
	case HTFG_SENSOR_P2_CMD_RESET:
		htg_sensor_p2_stop_locked();
		htg_sensor_p2_clear_bridge_locked();
		memset(&htg_sensor_p2_st, 0, sizeof(htg_sensor_p2_st));
		htg_sensor_p2_clear_counters_locked();
		break;
	}
	cfg.state = htg_sensor_p2_state;
	cfg.last_err = htg_sensor_p2_st.last_err;
	cfg.ring_count = htg_sensor_p2_ring;
	cfg.reserved[0] = 0;
	cfg.reserved[1] = 0;
	mutex_unlock(&htg_sensor_lock);

	if (copy_to_user((void __user *)kop->buf, &cfg, sizeof(cfg))) {
		kop->out = (u32)-EFAULT;
		return;
	}
}

void htg_sensor_p2_op_feed(struct htfg_op *kop)
{
	struct htg_p2_slot *meta;
	u8 *data;
	u32 len;
	int rc;

	kop->out = 0;
	kop->count = 0;

	len = kop->len;
	if (!kop->buf || len < 64 || len > HTFG_SENSOR_P2_MAX_CHUNK) {
		mutex_lock(&htg_sensor_lock);
		htg_sensor_p2_st.feed_fail++;
		htg_sensor_p2_st.last_err = -EINVAL;
		mutex_unlock(&htg_sensor_lock);
		kop->out = (u32)-EINVAL;
		return;
	}

	data = vmalloc(len);
	if (!data) {
		kop->out = (u32)-ENOMEM;
		return;
	}
	if (copy_from_user(data, (void __user *)kop->buf, len)) {
		vfree(data);
		kop->out = (u32)-EFAULT;
		return;
	}

	meta = kzalloc(sizeof(*meta), GFP_KERNEL);
	if (!meta) {
		vfree(data);
		kop->out = (u32)-ENOMEM;
		return;
	}
	rc = htg_sensor_p2_parse(data, len, meta);
	if (rc) {
		kfree(meta);
		vfree(data);
		mutex_lock(&htg_sensor_lock);
		htg_sensor_p2_st.feed_fail++;
		htg_sensor_p2_st.last_err = rc;
		mutex_unlock(&htg_sensor_lock);
		kop->out = (u32)rc;
		return;
	}

	htg_sensor_resolve();

	rc = 0;
	mutex_lock(&htg_sensor_lock);
	if (htg_sensor_p2_state != HTFG_SENSOR_P2_ST_IDLE &&
	    htg_sensor_p2_state != HTFG_SENSOR_P2_ST_PLAYING)
		rc = -EINVAL;
	else if (htg_sensor_p2_ring >= HTFG_SENSOR_P2_SLOTS)
		rc = -EAGAIN;
	else if (htg_sensor_p2_feed_cont &&
		 (meta->start_vns != htg_sensor_p2_next_vns ||
		  meta->chunk_id != htg_sensor_p2_next_chunk_id))
		rc = -EINVAL;
	if (rc) {
		htg_sensor_p2_st.feed_fail++;
		htg_sensor_p2_st.last_err = rc;
		mutex_unlock(&htg_sensor_lock);
		kfree(meta);
		vfree(data);
		kop->out = (u32)rc;
		return;
	}
	{
		struct htg_p2_slot *slot =
			&htg_sensor_p2_slots[htg_sensor_p2_ring];

		memcpy(slot, meta, sizeof(*meta));
		slot->buf = data;
		htg_sensor_p2_ring++;
		htg_sensor_p2_feed_cont = true;
		htg_sensor_p2_next_vns = meta->start_vns + meta->duration_ns;
		htg_sensor_p2_next_chunk_id = meta->chunk_id + 1;
		htg_sensor_p2_st.fed_chunks++;
		htg_sensor_p2_st.last_feed_ts_ns = ktime_get_boottime_ns();
		htg_sensor_p2_st.last_err = 0;
		kop->count = htg_sensor_p2_ring;
	}
	mutex_unlock(&htg_sensor_lock);
	kfree(meta);
}

void htg_sensor_p2_op_status(struct htfg_op *kop)
{
	struct htfg_sensor_p2_status snap;
	u32 bits;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < HTFG_SENSOR_P2_STATUS_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}

	htg_sensor_resolve();

	mutex_lock(&htg_sensor_lock);
	memset(&snap, 0, sizeof(snap));
	snap.size = HTFG_SENSOR_P2_STATUS_SIZE;
	snap.version = 1;
	snap.state = htg_sensor_p2_state;
	snap.ring_count = htg_sensor_p2_ring;
	snap.flags = htg_sensor_p2_flags;
	bits = 0;
	if (READ_ONCE(htg_sensor_hfcore))
		bits |= 1u << 0;
	if (READ_ONCE(htg_sensor_hf_io_report))
		bits |= 1u << 1;
	if (READ_ONCE(htg_sensor_hf_find_client))
		bits |= 1u << 2;
	if (READ_ONCE(htg_sensor_hf_find_manager))
		bits |= 1u << 3;
	snap.sym_bits = bits;
	snap.last_err = htg_sensor_p2_st.last_err;
	snap.chunk_id = htg_sensor_p2_state == HTFG_SENSOR_P2_ST_PLAYING
			? htg_sensor_p2_st.chunk_id : ~0ULL;
	snap.anchor_real_ns = htg_sensor_p2_st.anchor_real_ns;
	snap.virtual_now_ns = htg_sensor_p2_st.virtual_now_ns;
	snap.last_real_ts_ns = htg_sensor_p2_st.last_real_ts_ns;
	snap.fed_chunks = htg_sensor_p2_st.fed_chunks;
	snap.started_chunks = htg_sensor_p2_st.started_chunks;
	snap.completed_chunks = htg_sensor_p2_st.completed_chunks;
	snap.rewritten_events = htg_sensor_p2_st.rewritten_events;
	snap.injected_events = htg_sensor_p2_st.injected_events;
	snap.suppressed_events = htg_sensor_p2_st.suppressed_events;
	snap.inject_fail = htg_sensor_p2_st.inject_fail;
	snap.feed_fail = htg_sensor_p2_st.feed_fail;
	snap.underrun = htg_sensor_p2_st.underrun;
	snap.skipped_stale = htg_sensor_p2_st.skipped_stale;
	snap.last_feed_ts_ns = htg_sensor_p2_st.last_feed_ts_ns;
	mutex_unlock(&htg_sensor_lock);

	if (copy_to_user((void __user *)kop->buf, &snap, sizeof(snap))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	kop->count = HTFG_SENSOR_P2_STATUS_SIZE;
}
