// SPDX-License-Identifier: GPL-2.0
/*
 * HTFG microphone-capture substitution.
 *
 * The data-plane hook is a direct call inserted at the end of
 * snd_soc_pcm_component_copy_user() (sound/soc/soc-component.c):
 *
 *     if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
 *             htg_mic_post_copy(substream, buf, bytes);
 *
 * It runs in process context after the vendor copy_user has written the real
 * capture data into the caller's buffer, so it can either overwrite the data
 * (pure replacement) or read it back, mix in the file PCM and write it back
 * (optional ambient mode).  Playback and every non-capture stream are
 * untouched; when the feature is disabled the hook only bumps a diagnostic
 * counter and returns.
 *
 * The source PCM is uploaded by the app as mono S16_LE.  The kernel duplicates
 * it to the runtime channel count and performs a Q32.32 linear resample to the
 * runtime rate.  Capacity is 16 MiB (about 175 s at 48 kHz mono).
 *
 * Zero printk / zero new files, devices, proc or sysfs entries.  The only
 * allocations are two lazily-created vmalloc buffers (16 MiB source, 1 MiB
 * output), visible to root only.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/interrupt.h>
#include <linux/preempt.h>
#include <linux/string.h>
#include <linux/compiler.h>
#include <linux/htfg.h>
#include <sound/pcm.h>

#include "htg_mic.h"

#define HTFG_MIC_OUT_SIZE	(1024 * 1024)

static DEFINE_MUTEX(htg_mic_lock);

static void *htg_mic_src;		/* vmalloc, HTFG_MIC_CAPACITY */
static void *htg_mic_out;		/* vmalloc, HTFG_MIC_OUT_SIZE */
static u32 htg_mic_staged;		/* uploaded source bytes */
static u32 htg_mic_src_rate;		/* source sample rate */
static u32 htg_mic_src_frames;		/* staged / 2 */
static u32 htg_mic_flags;		/* HTFG_MIC_F_* */
static u32 htg_mic_timeout_ms;
static u32 htg_mic_ambient_gain;	/* milli-units, 0..1000 */
static u32 htg_mic_file_gain;		/* milli-units, 0..1000 */
static u64 htg_mic_src_acc;		/* Q32.32 source position */
static unsigned long htg_mic_deadline;	/* jiffies, 0 = none */
static u32 htg_mic_gen;
static bool htg_mic_enabled;

/* Diagnostics; also readable while disabled. */
static u32 htg_mic_last_rate;
static u32 htg_mic_last_channels;
static u32 htg_mic_last_format;
static u32 htg_mic_last_access;
static u32 htg_mic_last_bytes;

static atomic64_t htg_mic_copy_calls = ATOMIC64_INIT(0);
static atomic64_t htg_mic_substituted_calls = ATOMIC64_INIT(0);
static atomic64_t htg_mic_substituted_bytes = ATOMIC64_INIT(0);
static atomic64_t htg_mic_mismatch_calls = ATOMIC64_INIT(0);
static atomic64_t htg_mic_fault_calls = ATOMIC64_INIT(0);
static atomic64_t htg_mic_silence_frames = ATOMIC64_INIT(0);
static atomic64_t htg_mic_mmap_seen = ATOMIC64_INIT(0);
static atomic64_t htg_mic_hw_calls = ATOMIC64_INIT(0);

static void htg_mic_disable_locked(void)
{
	htg_mic_enabled = false;
	htg_mic_flags = 0;
	htg_mic_deadline = 0;
}

static bool htg_mic_expired_locked(void)
{
	if (!htg_mic_enabled || !htg_mic_deadline)
		return false;
	return time_after_eq(jiffies, htg_mic_deadline);
}

static void htg_mic_reset_session_locked(void)
{
	htg_mic_src_acc = 0;
	atomic64_set(&htg_mic_copy_calls, 0);
	atomic64_set(&htg_mic_substituted_calls, 0);
	atomic64_set(&htg_mic_substituted_bytes, 0);
	atomic64_set(&htg_mic_mismatch_calls, 0);
	atomic64_set(&htg_mic_fault_calls, 0);
	atomic64_set(&htg_mic_silence_frames, 0);
	atomic64_set(&htg_mic_mmap_seen, 0);
	atomic64_set(&htg_mic_hw_calls, 0);
}

static s16 htg_mic_clamp_s16(s32 v)
{
	if (v > 32767)
		return 32767;
	if (v < -32768)
		return -32768;
	return (s16)v;
}

/*
 * Generate @frames output frames into @out.  @out is interleaved S16_LE with
 * @runtime->channels channels and may already contain the real capture data
 * (ambient mode).  The source position is global and advances across calls so
 * consecutive ALSA periods continue seamlessly.
 */
static void htg_mic_generate(u8 *out, u32 frames,
			     struct snd_pcm_runtime *runtime, bool ambient,
			     u32 file_gain, u32 ambient_gain, bool loop)
{
	s16 *dst = (s16 *)out;
	const s16 *src = htg_mic_src;
	u32 src_frames = htg_mic_src_frames;
	u32 src_rate = htg_mic_src_rate;
	u32 dst_rate = runtime->rate;
	u32 channels = runtime->channels;
	u64 acc = htg_mic_src_acc;
	u64 step;
	u64 silence = 0;
	u32 i, ch;
	bool exhausted = false;

	if (!src || !src_frames || !dst_rate || !channels) {
		memset(out, 0, (size_t)frames * channels * sizeof(s16));
		return;
	}

	step = ((u64)src_rate << 32) / dst_rate;

	for (i = 0; i < frames; i++) {
		u32 idx, frac;
		u64 advance;
		s16 s0, s1;
		s32 sample, file_val;

		if (exhausted) {
			for (ch = 0; ch < channels; ch++)
				dst[(size_t)i * channels + ch] = 0;
			silence++;
			continue;
		}

		idx = (u32)(acc >> 32);
		frac = (u32)acc;

		if (idx >= src_frames) {
			if (!loop) {
				exhausted = true;
				for (ch = 0; ch < channels; ch++)
					dst[(size_t)i * channels + ch] = 0;
				silence++;
				continue;
			}
			idx %= src_frames;
			acc = ((u64)idx << 32) | frac;
		}

		s0 = src[idx];
		if (loop)
			s1 = src[(idx + 1 == src_frames) ? 0 : idx + 1];
		else
			s1 = (idx + 1 < src_frames) ? src[idx + 1] : s0;

		sample = (s32)s0 +
			 (s32)(((s64)(s32)(s1 - s0) * (s64)frac) >> 32);
		file_val = (s32)(((s64)sample * (s32)file_gain) / 1000);

		for (ch = 0; ch < channels; ch++) {
			size_t pos = (size_t)i * channels + ch;

			if (ambient && ambient_gain) {
				s32 real = dst[pos];
				s32 mix = file_val +
					  (s32)(((s64)real *
						 (s32)ambient_gain) / 1000);

				dst[pos] = htg_mic_clamp_s16(mix);
			} else {
				dst[pos] = htg_mic_clamp_s16(file_val);
			}
		}

		advance = acc + step;
		acc = advance;
	}

	htg_mic_src_acc = acc;
	if (silence)
		atomic64_add((s64)silence, &htg_mic_silence_frames);
}

/*
 * Called from snd_soc_pcm_component_copy_user() after the vendor copy.
 * Non-capture, disabled, timed-out and non-S16/interleaved streams are left
 * alone (format mismatch in strict mode clears the buffer to silence, so a
 * failed match never leaks the real microphone).
 */
noinline void htg_mic_post_copy(struct snd_pcm_substream *substream,
				void __user *buf, unsigned long bytes)
{
	struct snd_pcm_runtime *runtime;
	unsigned long done = 0;
	unsigned long chunk, chunk_max;
	u32 frame_bytes, frames;
	bool ambient;

	if (!substream || !buf || !bytes)
		return;
	if (substream->stream != SNDRV_PCM_STREAM_CAPTURE)
		return;

	atomic64_inc(&htg_mic_copy_calls);

	if (in_interrupt() || in_atomic())
		return;

	runtime = substream->runtime;
	if (!runtime)
		return;

	WRITE_ONCE(htg_mic_last_rate, runtime->rate);
	WRITE_ONCE(htg_mic_last_channels, runtime->channels);
	WRITE_ONCE(htg_mic_last_format, (u32)runtime->format);
	WRITE_ONCE(htg_mic_last_access, (u32)runtime->access);
	WRITE_ONCE(htg_mic_last_bytes, (u32)bytes);

	if (!READ_ONCE(htg_mic_enabled))
		return;

	mutex_lock(&htg_mic_lock);

	if (!htg_mic_enabled) {
		mutex_unlock(&htg_mic_lock);
		return;
	}
	if (htg_mic_expired_locked()) {
		htg_mic_disable_locked();
		mutex_unlock(&htg_mic_lock);
		return;
	}

	if (runtime->format != SNDRV_PCM_FORMAT_S16_LE ||
	    runtime->access != SNDRV_PCM_ACCESS_RW_INTERLEAVED ||
	    runtime->channels == 0) {
		atomic64_inc(&htg_mic_mismatch_calls);
		if (clear_user((void __user *)buf, bytes))
			atomic64_inc(&htg_mic_fault_calls);
		mutex_unlock(&htg_mic_lock);
		return;
	}

	frame_bytes = runtime->channels * 2;
	if (!frame_bytes || (bytes % frame_bytes)) {
		atomic64_inc(&htg_mic_mismatch_calls);
		if (clear_user((void __user *)buf, bytes))
			atomic64_inc(&htg_mic_fault_calls);
		mutex_unlock(&htg_mic_lock);
		return;
	}

	if (!htg_mic_out || !htg_mic_src || !htg_mic_src_frames) {
		/*
		 * Defensive strict mode: enabled but the source is not ready.
		 * Never leak the real microphone in this state.
		 */
		atomic64_inc(&htg_mic_mismatch_calls);
		if (clear_user((void __user *)buf, bytes))
			atomic64_inc(&htg_mic_fault_calls);
		mutex_unlock(&htg_mic_lock);
		return;
	}

	chunk_max = (HTFG_MIC_OUT_SIZE / frame_bytes) * frame_bytes;
	if (!chunk_max) {
		atomic64_inc(&htg_mic_mismatch_calls);
		if (clear_user((void __user *)buf, bytes))
			atomic64_inc(&htg_mic_fault_calls);
		mutex_unlock(&htg_mic_lock);
		return;
	}

	ambient = (htg_mic_flags & HTFG_MIC_F_AMBIENT) &&
		  htg_mic_ambient_gain;

	while (done < bytes) {
		chunk = min_t(unsigned long, bytes - done, chunk_max);
		frames = (u32)(chunk / frame_bytes);

		if (ambient &&
		    copy_from_user(htg_mic_out,
				   (u8 __user *)buf + done, chunk)) {
			atomic64_inc(&htg_mic_fault_calls);
			memset(htg_mic_out, 0, chunk);
		}

		htg_mic_generate(htg_mic_out, frames, runtime, ambient,
				 htg_mic_file_gain, htg_mic_ambient_gain,
				 !!(htg_mic_flags & HTFG_MIC_F_LOOP));

		if (copy_to_user((u8 __user *)buf + done,
				 htg_mic_out, chunk)) {
			atomic64_inc(&htg_mic_fault_calls);
			break;
		}
		done += chunk;
	}

	if (done) {
		atomic64_inc(&htg_mic_substituted_calls);
		atomic64_add((s64)done, &htg_mic_substituted_bytes);
	}

	mutex_unlock(&htg_mic_lock);
}

/* Atomic-context diagnostics only; never sleeps. */
noinline void htg_mic_note_mmap(struct snd_pcm_substream *substream)
{
	if (!substream || substream->stream != SNDRV_PCM_STREAM_CAPTURE)
		return;
	atomic64_inc(&htg_mic_mmap_seen);
}

noinline void htg_mic_note_hw(struct snd_pcm_substream *substream)
{
	if (!substream || substream->stream != SNDRV_PCM_STREAM_CAPTURE)
		return;
	atomic64_inc(&htg_mic_hw_calls);
}

void htg_mic_op_ctrl(struct htfg_op *kop)
{
	struct htfg_mic_cfg cfg;
	u32 flags;
	bool enable, update, flush;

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
	if (cfg.size != HTFG_MIC_CFG_SIZE) {
		kop->out = (u32)-EINVAL;
		return;
	}

	flags = cfg.flags;
	if (flags & ~HTFG_MIC_F_ALL) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (cfg.ambient_gain > 1000 || cfg.file_gain > 1000) {
		kop->out = (u32)-EINVAL;
		return;
	}

	enable = !!(flags & HTFG_MIC_F_ENABLE);
	update = !!(flags & HTFG_MIC_F_UPDATE);
	flush = !!(flags & HTFG_MIC_F_FLUSH);

	if ((enable && update) || (flush && (enable || update))) {
		kop->out = (u32)-EINVAL;
		return;
	}

	if (update) {
		mutex_lock(&htg_mic_lock);
		if (htg_mic_expired_locked())
			htg_mic_disable_locked();
		htg_mic_flags = (htg_mic_flags & HTFG_MIC_F_ENABLE) |
				(flags & (HTFG_MIC_F_LOOP |
					  HTFG_MIC_F_AMBIENT));
		htg_mic_ambient_gain = cfg.ambient_gain;
		htg_mic_file_gain = cfg.file_gain;
		htg_mic_gen++;
		kop->count = htg_mic_enabled ? 1 : 0;
		mutex_unlock(&htg_mic_lock);
		return;
	}

	if (flush) {
		mutex_lock(&htg_mic_lock);
		if (htg_mic_enabled) {
			mutex_unlock(&htg_mic_lock);
			kop->out = (u32)-EBUSY;
			return;
		}
		htg_mic_staged = 0;
		htg_mic_src_frames = 0;
		htg_mic_reset_session_locked();
		htg_mic_gen++;
		mutex_unlock(&htg_mic_lock);
		return;
	}

	if (!enable) {
		mutex_lock(&htg_mic_lock);
		htg_mic_disable_locked();
		mutex_unlock(&htg_mic_lock);
		return;
	}

	if (cfg.rate < HTFG_MIC_RATE_MIN ||
	    cfg.rate > HTFG_MIC_RATE_MAX ||
	    cfg.channels != 1 ||
	    cfg.format != HTFG_MIC_SRC_FORMAT_S16_LE ||
	    cfg.timeout_ms > HTFG_MIC_TIMEOUT_MAX_MS) {
		kop->out = (u32)-EINVAL;
		return;
	}

	mutex_lock(&htg_mic_lock);
	if (!htg_mic_src || htg_mic_staged < 2 ||
	    (htg_mic_staged & 1)) {
		mutex_unlock(&htg_mic_lock);
		kop->out = (u32)-EINVAL;
		return;
	}
	if (!htg_mic_out) {
		htg_mic_out = vmalloc(HTFG_MIC_OUT_SIZE);
		if (!htg_mic_out) {
			mutex_unlock(&htg_mic_lock);
			kop->out = (u32)-ENOMEM;
			return;
		}
	}

	htg_mic_src_rate = cfg.rate;
	htg_mic_src_frames = htg_mic_staged / 2;
	htg_mic_flags = flags & (HTFG_MIC_F_ENABLE | HTFG_MIC_F_LOOP |
				 HTFG_MIC_F_AMBIENT);
	htg_mic_ambient_gain = cfg.ambient_gain;
	htg_mic_file_gain = cfg.file_gain;
	htg_mic_timeout_ms = cfg.timeout_ms;
	htg_mic_deadline = cfg.timeout_ms ?
		jiffies + msecs_to_jiffies(cfg.timeout_ms) : 0;
	htg_mic_enabled = true;
	htg_mic_reset_session_locked();
	htg_mic_gen++;
	kop->count = 1;
	mutex_unlock(&htg_mic_lock);
}

void htg_mic_op_feed(struct htfg_op *kop)
{
	u64 off;
	u32 len;

	kop->out = 0;
	kop->count = 0;

	off = kop->addr;
	len = kop->len;
	if (!kop->buf || !len || (len & 1) ||
	    len > HTFG_MIC_CHUNK_MAX) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (off > HTFG_MIC_CAPACITY) {
		kop->out = (u32)-EINVAL;
		return;
	}
	if (len > HTFG_MIC_CAPACITY - (u32)off) {
		kop->out = (u32)-ENOSPC;
		return;
	}

	mutex_lock(&htg_mic_lock);
	if (htg_mic_enabled) {
		mutex_unlock(&htg_mic_lock);
		kop->out = (u32)-EBUSY;
		return;
	}
	if (off != htg_mic_staged) {
		mutex_unlock(&htg_mic_lock);
		kop->out = (u32)-EINVAL;
		return;
	}
	if (!htg_mic_src) {
		htg_mic_src = vmalloc(HTFG_MIC_CAPACITY);
		if (!htg_mic_src) {
			mutex_unlock(&htg_mic_lock);
			kop->out = (u32)-ENOMEM;
			return;
		}
	}
	if (copy_from_user((u8 *)htg_mic_src + (u32)off,
			   (void __user *)kop->buf, len)) {
		mutex_unlock(&htg_mic_lock);
		kop->out = (u32)-EFAULT;
		return;
	}

	htg_mic_staged = (u32)off + len;
	htg_mic_src_frames = htg_mic_staged / 2;
	htg_mic_gen++;
	kop->count = htg_mic_staged;
	mutex_unlock(&htg_mic_lock);
}

void htg_mic_op_status(struct htfg_op *kop)
{
	struct htfg_mic_status st;

	kop->out = 0;
	kop->count = 0;

	if (!kop->buf || kop->len < sizeof(st)) {
		kop->out = (u32)-EINVAL;
		return;
	}

	memset(&st, 0, sizeof(st));

	mutex_lock(&htg_mic_lock);
	if (htg_mic_expired_locked())
		htg_mic_disable_locked();

	st.size = HTFG_MIC_STATUS_SIZE;
	st.state = htg_mic_enabled ? 1 : 0;
	st.flags = htg_mic_flags;
	st.src_rate = htg_mic_src_rate;
	st.src_channels = 1;
	st.src_format = HTFG_MIC_SRC_FORMAT_S16_LE;
	st.staged_bytes = htg_mic_staged;
	st.capacity = HTFG_MIC_CAPACITY;
	st.timeout_ms = htg_mic_timeout_ms;
	st.src_pos_frames = htg_mic_src_acc >> 32;
	st.gen = htg_mic_gen;

	if (htg_mic_enabled && htg_mic_deadline) {
		long left = (long)(htg_mic_deadline - jiffies);

		if (left > 0)
			st.timeout_left_ms =
				jiffies_to_msecs((unsigned long)left);
	}
	mutex_unlock(&htg_mic_lock);

	st.last_rate = READ_ONCE(htg_mic_last_rate);
	st.last_channels = READ_ONCE(htg_mic_last_channels);
	st.last_format = READ_ONCE(htg_mic_last_format);
	st.last_access = READ_ONCE(htg_mic_last_access);
	st.last_bytes = READ_ONCE(htg_mic_last_bytes);

	st.copy_calls = (u64)atomic64_read(&htg_mic_copy_calls);
	st.substituted_calls =
		(u64)atomic64_read(&htg_mic_substituted_calls);
	st.substituted_bytes =
		(u64)atomic64_read(&htg_mic_substituted_bytes);
	st.mismatch_calls = (u64)atomic64_read(&htg_mic_mismatch_calls);
	st.fault_calls = (u64)atomic64_read(&htg_mic_fault_calls);
	st.silence_frames = (u64)atomic64_read(&htg_mic_silence_frames);
	st.mmap_seen = (u64)atomic64_read(&htg_mic_mmap_seen);
	st.hw_calls = (u64)atomic64_read(&htg_mic_hw_calls);

	if (copy_to_user((void __user *)kop->buf, &st, sizeof(st))) {
		kop->out = (u32)-EFAULT;
		return;
	}
	kop->count = HTFG_MIC_STATUS_SIZE;
}
