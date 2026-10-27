/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _CAM_SENSOR_FSYNC_H_
#define _CAM_SENSOR_FSYNC_H_

#include <linux/types.h>
#include <media/cam_sensor.h>
#include "cam_cci_dev.h"

struct cam_sensor_ctrl_t;

/**
 * struct cam_sensor_fsync_slot - Per-request GPIO fsync storage
 * @cmd_buf:    Pre-converted GPIO command buffers, one per queue needed
 * @num_queues: Number of GPIO queues needed for this request
 * @request_id: Request ID this slot belongs to
 * @is_valid:   Slot contains a valid, unconsumed fsync configuration
 * @operational_mode: enum cci_timer_gpio_ops_mode this slot was built for;
 *                    staged down to CCI at apply time so the queue load can
 *                    bind the sync timer for ASYNC_CID_INPUT mode
 * @sync_info:  Decoded blob this slot was built from, retained so apply time
 *              can rebuild cmd_buf once the CRM-resolved CID is known
 *              (ASYNC_CID_INPUT defers the build out of the decode path).
 *              By-value storage covers operational_mode + timer[0], which is
 *              all the single-timer path consumes.
 */
struct cam_sensor_fsync_slot {
	struct cam_cci_gpio_cmd_buf cmd_buf[GPIO_Q_MAX];
	uint8_t                     num_queues;
	int64_t                     request_id;
	bool                        is_valid;
	uint32_t                    operational_mode;
	struct cci_sync_info        sync_info;
};

int cam_sensor_fsync_configure_blob(struct cam_sensor_ctrl_t *s_ctrl, uint32_t num_timers);
/**
 * cam_sensor_fsync_handle_blob - Handle CAM_SENSOR_GENERIC_BLOB_SYNC_INFO blob
 * @blob_data: Raw pointer to blob payload
 * @blob_size: Byte length of the blob payload
 * @s_ctrl:    Sensor control structure to populate
 *
 * Decodes and validates a cci_sync_info blob received from userspace,
 * converts the timing schema to GPIO command buffers, and stores the
 * result in per_frame_fsync[].
 *
 * Returns: 0 on success, negative error code on failure
 */
int cam_sensor_fsync_handle_blob(uint8_t *blob_data, uint32_t blob_size,
	struct cam_sensor_ctrl_t *s_ctrl);

/**
 * cam_sensor_fsync_apply - Load GPIO queue for a specific request at apply time
 * @s_ctrl:  Sensor control structure
 * @req_id:  Request ID to apply
 *
 * Loads the pre-converted GPIO command buffer into the CCI hardware GPIO
 * queue for the given request, then starts the queue.
 *
 * Returns: 0 on success, negative error code on failure
 */
int cam_sensor_fsync_apply(struct cam_sensor_ctrl_t *s_ctrl, int64_t req_id);

#endif /* _CAM_SENSOR_FSYNC_H_ */
