// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include "cam_sensor_fsync.h"
#include "cam_sensor_dev.h"
#include "cam_sensor_io.h"
#include "cam_debug_util.h"
#include "cam_common_util.h"
#include "cam_sensor_util.h"

/*
 * cam_sensor_fsync_publish_vc_dt - Publish the VC/DT that the sensor wants
 * CID based fsync on to CRM, which fans it out to the ISP/CSID subdev. The
 * ISP looks up the CID CSID programmed for this VC/DT and returns it via
 * CAM_REQ_MGR_LINK_EVT_CID_INFO (see cam_sensor_process_evt()).
 */
static int cam_sensor_fsync_publish_vc_dt(struct cam_sensor_ctrl_t *s_ctrl,
	uint32_t vc, uint32_t dt)
{
	struct cam_req_mgr_notify_msg msg = {0};
	int rc;

	if (!s_ctrl->bridge_intf.crm_cb ||
		!s_ctrl->bridge_intf.crm_cb->notify_msg) {
		CAM_ERR(CAM_SENSOR, "Invalid crm_cb, cannot publish vc/dt");
		return -EINVAL;
	}

	msg.link_hdl = s_ctrl->bridge_intf.link_hdl;
	msg.dev_hdl = s_ctrl->bridge_intf.device_hdl;
	msg.req_id = s_ctrl->last_updated_req;
	msg.msg_type = CAM_REQ_MGR_MSG_CSID_VC_DT_INFO;
	msg.u.cid_sync_info.vc = vc;
	msg.u.cid_sync_info.dt = dt;
	msg.u.cid_sync_info.cid = 0;
	msg.u.cid_sync_info.cid_valid = 0;

	rc = s_ctrl->bridge_intf.crm_cb->notify_msg(&msg);
	if (rc)
		CAM_ERR(CAM_SENSOR,
			"[%s] failed to publish vc:%d dt:%d to CRM rc:%d",
			s_ctrl->sensor_name, vc, dt, rc);
	else
		CAM_DBG(CAM_SENSOR,
			"[%s] published vc:%d dt:%d to CRM for CID lookup",
			s_ctrl->sensor_name, vc, dt);

	return rc;
}

int cam_sensor_fsync_handle_blob(uint8_t *blob_data, uint32_t blob_size,
	struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cci_sync_info      *sync_info  = NULL;
	struct cci_timer_sync_info *timer      = NULL;
	uint32_t                   min_size   = 0;
	uint32_t                   num_timers = 0;
	uint32_t                   expected_size = 0;
	uint32_t                   i;
	int                        rc;

	/* Step 1: Minimum size check */
	min_size = sizeof(__u32) + sizeof(struct cci_timer_sync_info);

	if (blob_size < min_size) {
		CAM_ERR(CAM_SENSOR,
			"SYNC_INFO: blob too small: got=%u need>=%u",
			blob_size, min_size);
		return -EINVAL;
	}

	sync_info = (struct cci_sync_info *)blob_data;

	/* Step 2: Validate operational_mode */
	if (sync_info->operational_mode == CCI_TIMER_MODE_NO_OP ||
	    sync_info->operational_mode >= CCI_TIMER_MODE_SYNC_MAX) {
		CAM_ERR(CAM_SENSOR,
			"SYNC_INFO: invalid operational_mode=%u (valid range: %d..%d)",
			sync_info->operational_mode,
			CCI_TIMER_MODE_NO_OP + 1,
			CCI_TIMER_MODE_SYNC_MAX - 1);
		return -EINVAL;
	}

	/* Step 3: Derive number of timer entries from blob_size */
	num_timers = (blob_size - sizeof(sync_info->operational_mode)) /
		      sizeof(struct cci_timer_sync_info);

	if (num_timers == 0) {
		CAM_ERR(CAM_SENSOR,
			"SYNC_INFO: blob_size=%u yields 0 timer entries",
			blob_size);
		return -EINVAL;
	}

	expected_size = sizeof(sync_info->operational_mode) +
			num_timers * sizeof(struct cci_timer_sync_info);

	if (blob_size < expected_size) {
		CAM_ERR(CAM_SENSOR,
			"SYNC_INFO: blob_size=%u < expected=%u for %u timer(s)",
			blob_size, expected_size, num_timers);
		return -EINVAL;
	}

	CAM_DBG(CAM_SENSOR,
		 "SYNC_INFO: operational_mode=%d num_timers=%u blob_size=%u",
		 sync_info->operational_mode, num_timers, blob_size);

	/* Step 4: Decode each cci_timer_sync_info entry */
	for (i = 0; i < num_timers; i++) {
		uint64_t frame_time_us;

		timer = &sync_info->cci_timer_info_flex[i];

		if (timer->trigger_cntrl_info.tpoint_info.tp.tpoint_perframe_info >= CCI_TIMER_PERFRAME_MAX) {
			CAM_ERR(CAM_SENSOR,
				"SYNC_INFO: timer[%u] invalid tpoint_perframe_info=%u (max=%d)",
				i, timer->trigger_cntrl_info.tpoint_info.tp.tpoint_perframe_info,
				CCI_TIMER_PERFRAME_MAX - 1);
			return -EINVAL;
		}

		if (timer->trigger_cntrl_info.repeat_freq_info.freq_mode >= CCI_TIMER_FREQ_MODE_MAX) {
			CAM_ERR(CAM_SENSOR,
				"SYNC_INFO: timer[%u] invalid freq_mode=%u (max=%d)",
				i, timer->trigger_cntrl_info.repeat_freq_info.freq_mode,
				CCI_TIMER_FREQ_MODE_MAX - 1);
			return -EINVAL;
		}

		/* If no FPS is available, use 30 as default */
		if (s_ctrl->sensor_res[s_ctrl->last_updated_req % MAX_PER_FRAME_ARRAY].fps > 0)
			frame_time_us = 1000000 /
				s_ctrl->sensor_res[s_ctrl->last_updated_req % MAX_PER_FRAME_ARRAY].fps;
		else
			frame_time_us = 33333;

		if (timer->timer_info.event_count == 0 ||
		    timer->timer_info.event_count > CAM_CCI_TIMER_MAX_EVENTS) {
			CAM_ERR(CAM_SENSOR,
				"SYNC_INFO: timer[%u] invalid event_count=%u (valid: 1..%d)",
				i, timer->timer_info.event_count,
				CAM_CCI_TIMER_MAX_EVENTS);
			return -EINVAL;
		}

		CAM_DBG(CAM_SENSOR,
			 "SYNC_INFO: timer[%u] event_count=%u start_ctrl=%d",
			 i, timer->timer_info.event_count,
			 timer->trigger_cntrl_info.tpoint_info.tp.tpoint_perframe_info);

		rc = cam_sensor_util_validate_pulse_durations(&timer->timer_info,
			frame_time_us);
		if (rc < 0)
			return rc;

		CAM_DBG(CAM_SENSOR,
			 "SYNC_INFO: timer[%u] freq_mode=%d [%s] number_of_frames=%u",
			 i,
			 timer->trigger_cntrl_info.repeat_freq_info.freq_mode,
			 (timer->trigger_cntrl_info.repeat_freq_info.freq_mode ==
				CCI_TIMER_INFINITE_FRAME) ? "INFINITE" : "FINITE",
			 timer->trigger_cntrl_info.repeat_freq_info.number_of_frames);
	}

	/* Step 5: Mode-specific cross-field validation and cmd_buf conversion */
	switch (sync_info->operational_mode) {
	case CCI_TIMER_MODE_SYNC_WITH_SINGLE_QUEUE:
		if (num_timers > 3) {
			CAM_ERR(CAM_SENSOR,
				"SYNC_INFO: CCI_TIMER_MODE_SYNC_WITH_SINGLE_QUEUE "
				"max 3 timers, got %u", num_timers);
			return -EINVAL;
		}

		if (s_ctrl->io_master_info.master_type == CCI_MASTER) {
			uint32_t idx = s_ctrl->last_updated_req % MAX_PER_FRAME_ARRAY;
			struct cam_sensor_fsync_slot *slot;

			if (!s_ctrl->per_frame_fsync) {
				CAM_ERR(CAM_SENSOR,
					"SYNC_INFO: per_frame_fsync not allocated");
				return -ENOMEM;
			}

			slot = &s_ctrl->per_frame_fsync[idx];

			/*
			 * D1 (deferred): only timer[0] is converted here.
			 * Multi-timer support (timers 1 and 2) will be added
			 * as part of the fsync object redesign.
			 */
			rc = cam_cci_timing_schema_to_cmd_buf(
				&sync_info->cci_timer_info_flex[0].timer_info,
				&slot->cmd_buf[0],
				sync_info->operational_mode,
				s_ctrl->csid_cid, s_ctrl->csid_cid_valid);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"Failed to convert timing schema: %d", rc);
				return rc;
			}

			slot->num_queues = 1;
			slot->request_id = s_ctrl->last_updated_req;
			slot->operational_mode = sync_info->operational_mode;
			slot->sync_info = *sync_info;
			slot->is_valid = true;

			CAM_DBG(CAM_SENSOR,
				"SYNC_INFO: converted to cmd_buf[0] (%u cmds), "
				"stored in per_frame_fsync[%u] req_id=%lld",
				slot->cmd_buf[0].cmd_count, idx,
				s_ctrl->last_updated_req);
		} else {
			CAM_INFO(CAM_SENSOR,
				"SYNC_INFO: SENSOR [%s] is not on CCI master, "
				"do not trigger SYNC CFG!", s_ctrl->sensor_name);
		}
		break;

	case CCI_TIMER_MODE_SYNC_INDEPENDENT:
	case CCI_TIMER_MODE_SYNC_WITH_MULTI_QUEUE:
	case CCI_TIMER_MODE_SYNC_WITH_ASYNC_GPIO_INPUT:
	case CCI_TIMER_MODE_SYNC_WITH_ASYNC_I2C_QUEUE_INPUT:
		CAM_ERR(CAM_SENSOR, "SYNC_INFO: unsupported operationalMode %d",
			sync_info->operational_mode);
		return -EOPNOTSUPP;
	case CCI_TIMER_MODE_SYNC_WITH_ASYNC_CID_INPUT: {
		/*
		 * CSID driven sync: publish the VC/DT the sensor wants CID based
		 * fsync on to CRM. The ISP/CSID looks up the CID it programmed for
		 * this VC/DT and returns it (CAM_REQ_MGR_LINK_EVT_CID_INFO).
		 */
		uint32_t t, e;
		bool published = false;

		/*
		 * Reject any line_to_trigger above the active mode's
		 * output height. The CCI sync-timer's line counter cannot resolve
		 * a WAIT_SYNC target past the sensor's real per-frame line count
		 * (on-device: measured a hard freeze at line 2163 in a mode whose
		 * negotiated height is 2160) - a WAIT_SYNC(line) that never
		 * resolves parks the CCI GPIO sequencer forever, with no timeout
		 * able to recover it. Validating here catches an out-of-range
		 * request before it reaches the queue builder, instead of letting
		 * it hang indefinitely on real hardware.
		 */
		for (t = 0; t < num_timers; t++) {
			struct cci_gpio_timing_schema *val_schema =
				&sync_info->cci_timer_info_flex[t].timer_info;
			uint32_t sensor_res_idx =
				s_ctrl->last_applied_req % MAX_PER_FRAME_ARRAY;
			uint32_t active_height =
				s_ctrl->sensor_res[sensor_res_idx].height;

			for (e = 0; e < val_schema->event_count; e++) {
				uint16_t line = val_schema->events[e].
					external_event.cid_info.line_to_trigger;

				if (active_height == 0)
					continue;

				if (line > active_height) {
					CAM_ERR(CAM_SENSOR,
						"SYNC_INFO: timer[%u] event[%u] line_to_trigger=%u exceeds active mode height=%u - would hang the CCI GPIO sequencer",
						t, e, line, active_height);
					return -EINVAL;
				}
			}
		}

		for (t = 0; t < num_timers && !published; t++) {
			struct cci_gpio_timing_schema *schema =
				&sync_info->cci_timer_info_flex[t].timer_info;

			for (e = 0; e < schema->event_count; e++) {
				struct cci_csid_sync_info *cid_info =
					&schema->events[e].external_event.cid_info;

				CAM_DBG(CAM_SENSOR,
					"SYNC_INFO: ASYNC_CID timer[%u] event[%u] vc:%d dt:%d line:%d",
					t, e, cid_info->vc, cid_info->dt,
					cid_info->line_to_trigger);

				rc = cam_sensor_fsync_publish_vc_dt(s_ctrl,
					cid_info->vc, cid_info->dt);
				if (rc < 0)
					return rc;

				/* One VC/DT lookup per sync blob is sufficient */
				published = true;
				break;
			}
		}

		if (s_ctrl->io_master_info.master_type == CCI_MASTER) {
			uint32_t idx = s_ctrl->last_updated_req % MAX_PER_FRAME_ARRAY;
			struct cam_sensor_fsync_slot *slot;

			if (!s_ctrl->per_frame_fsync) {
				CAM_ERR(CAM_SENSOR,
					"SYNC_INFO: per_frame_fsync not allocated");
				return -ENOMEM;
			}

			slot = &s_ctrl->per_frame_fsync[idx];

			/*
			 * Defer the cmd_buf build to apply time: the CRM-resolved
			 * CID (CAM_REQ_MGR_LINK_EVT_CID_INFO) is usually not back
			 * yet when the blob first decodes, and building without it
			 * would emit a software WAIT instead of the line anchor.
			 * Retain the decoded blob so apply can build from it.
			 */
			slot->cmd_buf[0].cmd_buf_ready = false;
			slot->cmd_buf[0].cmd_count = 0;

			slot->num_queues = 1;
			slot->request_id = s_ctrl->last_updated_req;
			slot->operational_mode = sync_info->operational_mode;
			slot->sync_info = *sync_info;
			slot->is_valid = true;

			CAM_DBG(CAM_SENSOR,
				"ASYNC_CID: defer cmd_buf build until apply for per_frame[%u]",
				idx);
		}
	}
		break;
	default:
		CAM_ERR(CAM_SENSOR, "SYNC_INFO: invalid operationalMode=%d",
			sync_info->operational_mode);
		return -EINVAL;
	}

	s_ctrl->fsync_blob_ready = true;

	/*
	 * Cache the decoded blob as the fallback source for requests that carry
	 * no fresh SYNC_INFO of their own, so the sequencer keeps re-arming every
	 * frame instead of going idle the moment userspace stops republishing the
	 * tag. A newer blob overwrites this the same way it overwrites the ring
	 * slot, so it never serves stale data once a real update arrives.
	 */
	s_ctrl->sync_cfg = *sync_info;
	s_ctrl->has_sync_cfg = true;

	CAM_INFO(CAM_SENSOR,
		 "SYNC_INFO: decode OK - mode=%d num_timers=%u req_id=%lld "
		 "cached into per_frame_fsync[%u]",
		 sync_info->operational_mode,
		 num_timers,
		 s_ctrl->last_updated_req,
		 (uint32_t)(s_ctrl->last_updated_req % MAX_PER_FRAME_ARRAY));

	return 0;
}

int cam_sensor_fsync_apply(struct cam_sensor_ctrl_t *s_ctrl, int64_t req_id)
{
	uint32_t idx = req_id % MAX_PER_FRAME_ARRAY;
	struct cam_sensor_fsync_slot *slot;
	struct cam_sensor_cci_client *cci_client;
	struct cci_sync_info *sync_info;
	struct cam_cci_gpio_cmd_buf *cmd_buf;
	bool from_ring_slot = false;
	bool rebuild_cmd_buf = false;
	int rc = 0;

	if (!s_ctrl->per_frame_fsync) {
		CAM_ERR(CAM_SENSOR, "Sensor[%s] per_frame_fsync not allocated",
			s_ctrl->sensor_name);
		return -EINVAL;
	}

	slot = &s_ctrl->per_frame_fsync[idx];

	if (slot->is_valid && slot->request_id == req_id) {
		from_ring_slot = true;
	} else if (!s_ctrl->has_sync_cfg) {
		/* No fresh blob for this req_id and no cached fallback either. */
		CAM_DBG(CAM_SENSOR,
			"Sensor[%s] no fsync source for req_id=%lld",
			s_ctrl->sensor_name, req_id);
		return 0;
	}

	/*
	 * Cache reuse: when this req_id's slot holds no fresh blob, fall back to
	 * the last decoded one. Both are the same struct type, so just point at
	 * whichever is live this frame - no copy needed.
	 */
	sync_info = from_ring_slot ? &slot->sync_info : &s_ctrl->sync_cfg;
	cmd_buf = &slot->cmd_buf[0];

	if (s_ctrl->io_master_info.master_type != CCI_MASTER ||
	    !s_ctrl->io_master_info.cci_client) {
		CAM_ERR(CAM_SENSOR,
			"Sensor[%s] GPIO queue only supported on CCI master",
			s_ctrl->sensor_name);
		rc = -EINVAL;
		goto clear;
	}

	cci_client = s_ctrl->io_master_info.cci_client;

	if (sync_info->operational_mode ==
			CCI_TIMER_MODE_SYNC_WITH_ASYNC_CID_INPUT) {
		if (!s_ctrl->csid_cid_valid) {
			CAM_ERR(CAM_SENSOR,
				"ASYNC_CID: CID not resolved at apply req_id=%lld",
				req_id);
			rc = -EAGAIN;
			goto clear;
		}

		/* Build with the now-known CID so WAIT_SYNC gets a line anchor */
		rebuild_cmd_buf = true;
	} else if (!cmd_buf->cmd_buf_ready) {
		/* Cache-reuse frame: this slot's cmd_buf was never built */
		rebuild_cmd_buf = true;
	}

	if (rebuild_cmd_buf) {
		rc = cam_cci_timing_schema_to_cmd_buf(
			&sync_info->cci_timer_info_flex[0].timer_info,
			cmd_buf, sync_info->operational_mode,
			s_ctrl->csid_cid, s_ctrl->csid_cid_valid);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to build GPIO cmd_buf at apply: %d", rc);
			goto clear;
		}

		CAM_INFO(CAM_SENSOR,
			"SYNC_INFO: apply built cmd_buf req_id=%lld mode=%d cid=%u valid=%d from_ring=%d",
			req_id, sync_info->operational_mode,
			s_ctrl->csid_cid, s_ctrl->csid_cid_valid, from_ring_slot);
	}

	if (!cmd_buf->cmd_buf_ready || cmd_buf->cmd_count == 0) {
		CAM_ERR(CAM_SENSOR,
			"SYNC_INFO: empty cmd_buf at apply req_id=%lld ready=%d count=%d",
			req_id, cmd_buf->cmd_buf_ready, cmd_buf->cmd_count);
		rc = -EINVAL;
		goto clear;
	}

	CAM_DBG(CAM_SENSOR, "Sensor[%s] fsync apply req_id=%lld from_ring=%d",
		s_ctrl->sensor_name, req_id, from_ring_slot);

	/*
	 * Pass cmd_buf[0] directly to the CCI layer via the cci_client
	 * staging field. This will be removed once cam_cci_load_gpio_queue()
	 * is updated to accept a cmd_buf pointer directly (item 6 of the
	 * fsync redesign).
	 */
	cci_client->cmd_buf = *cmd_buf;
	cci_client->operational_mode = sync_info->operational_mode;

	/* Hand the CRM-resolved CID to the CCI layer so WAIT_SYNC /
	 * SET_CID_SYNC_TIMER can bind the line counter (mode 4 only).
	 * CID 0 is a legitimate value - cid_valid, not "cid != 0", is the
	 * only correct validity signal. */
	cci_client->cid_valid = s_ctrl->csid_cid_valid;
	if (s_ctrl->csid_cid_valid)
		cci_client->cid = s_ctrl->csid_cid;

	/*
	 * MSM_CCI_TIMER_FSYNC_INDEPENDENT now handles load + start +
	 * transient queue release in a single call.
	 */
	rc = cam_sensor_cci_i2c_util(&s_ctrl->io_master_info,
		MSM_CCI_TIMER_FSYNC_INDEPENDENT);
	if (rc < 0)
		CAM_ERR(CAM_SENSOR,
			"Sensor[%s] GPIO fsync failed rc=%d req_id=%lld",
			s_ctrl->sensor_name, rc, req_id);

clear:
	/*
	 * Clear only the per-req_id slot. sync_cfg/has_sync_cfg is deliberately
	 * left set so the next frame's apply can fall back to it again; it is
	 * only replaced by the decode path or torn down on release.
	 */
	if (from_ring_slot) {
		slot->is_valid = false;
		slot->request_id = 0;
		slot->num_queues = 0;
	}
	slot->cmd_buf[0].cmd_buf_ready = false;
	slot->cmd_buf[0].cmd_count = 0;

	return rc;
}
