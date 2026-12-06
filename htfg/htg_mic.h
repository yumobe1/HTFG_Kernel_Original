/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTFG microphone-capture substitution: internal op entry points.
 *
 * The public ABI (op numbers, cfg/status structs and the
 * htg_mic_post_copy()/htg_mic_note_*() prototypes used by the patched
 * ASoC/ALSA core) lives in <linux/htfg.h>.  This header is only for the
 * prctl dispatch in htfg.c.
 */
#ifndef _HTG_MIC_H
#define _HTG_MIC_H

struct htfg_op;

void htg_mic_op_ctrl(struct htfg_op *kop);
void htg_mic_op_feed(struct htfg_op *kop);
void htg_mic_op_status(struct htfg_op *kop);

#endif /* _HTG_MIC_H */
