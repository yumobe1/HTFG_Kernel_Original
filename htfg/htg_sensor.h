/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTFG sensor read-stream diagnostics: internal op entry points.
 *
 * The public ABI (op 21/22, cfg/status structs and the
 * htg_sensor_on_read() prototype used by the patched fs/read_write.c)
 * lives in <linux/htfg.h>.  This header is only for the prctl dispatch
 * in htfg.c.
 */
#ifndef _HTG_SENSOR_H
#define _HTG_SENSOR_H

struct htfg_op;

void htg_sensor_op_ctrl(struct htfg_op *kop);
void htg_sensor_op_status(struct htfg_op *kop);
void htg_sensor_op_evtest(struct htfg_op *kop);
void htg_sensor_p2_op_ctrl(struct htfg_op *kop);
void htg_sensor_p2_op_feed(struct htfg_op *kop);
void htg_sensor_p2_op_status(struct htfg_op *kop);

#endif /* _HTG_SENSOR_H */
