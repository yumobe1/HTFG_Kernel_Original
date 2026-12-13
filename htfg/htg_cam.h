/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTFG camera-substitution internal op entry points.
 *
 * The public ABI (op numbers, cfg/status structs and the
 * htg_cam_on_dqbuf() prototype used by the patched videobuf2 core)
 * lives in <linux/htfg.h>.  This header is only for the prctl dispatch
 * in htfg.c.
 */
#ifndef _HTG_CAM_H
#define _HTG_CAM_H

struct htfg_op;

void htg_cam_op_ctrl(struct htfg_op *kop);
void htg_cam_op_feed(struct htfg_op *kop);
void htg_cam_op_status(struct htfg_op *kop);
void htg_cam_op_frame(struct htfg_op *kop);
void htg_cam_op_target(struct htfg_op *kop);

#endif /* _HTG_CAM_H */
