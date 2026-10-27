// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include "cam_cci_dev.h"
#include "cam_req_mgr_dev.h"
#include "cam_sensor_util.h"
#include "cam_cci_soc.h"
#include "cam_cci_core.h"
#include "camera_main.h"
#include "uapi/linux/sched/types.h"
#include "linux/sched/types.h"
#include "linux/sched.h"

#define CCI_MAX_DELAY 1000000
#define QUEUE_SIZE 100

struct cci_irq_data {
	int32_t  is_valid;
	uint32_t irq_status0;
	uint32_t irq_status1;
	enum cci_i2c_master_t master;
	enum cci_i2c_queue_t queue;
};

static struct v4l2_subdev *g_cci_subdev[MAX_CCI] = { 0 };
static struct dentry *debugfs_root;
static struct cci_irq_data cci_irq_queue[QUEUE_SIZE] = { 0 };
static int32_t head;
static int32_t tail;

static inline int32_t increment_index(int32_t index)
{
	return (index + 1) % QUEUE_SIZE;
}

struct v4l2_subdev *cam_cci_get_subdev(int cci_dev_index)
{
	struct v4l2_subdev *sub_device = NULL;

	if ((cci_dev_index < MAX_CCI) && (g_cci_subdev[cci_dev_index] != NULL))
		sub_device = g_cci_subdev[cci_dev_index];
	else
		CAM_WARN(CAM_CCI, "CCI subdev not available at Index: %u, MAX_CCI : %u",
			cci_dev_index, MAX_CCI);

	return sub_device;
}


/* Helper: GPIO command type -> human-readable string */
/*
 * 300ms total timeout. The GPIO queue's WAIT_SYNC steps block on the CCI
 * line counter reaching a real per-frame line target, not a fixed delay -
 * worst case that's up to ~2 full frame periods (one for WAIT_SYNC(SOF) to
 * land depending on request phase, one more to reach a late target line)
 * before the queue can drain. At the sensor's slowest supported mode
 * (15fps, ~66.7ms/frame) two frame periods alone is ~133ms; 300ms leaves
 * margin without unreasonably delaying error reporting on a genuine stall.
 */
#define CCI_POLL_TIMEOUT_US  300000
#define CCI_POLL_INTERVAL_US 5

static int __cci_find_free_gpio_queue(struct cci_device *cci_dev, int *queue)
{
	int i;

	for (i = 0; i < GPIO_Q_MAX; i++) {
		if (!cci_dev->gpio_queue[i].is_acquired) {
			cci_dev->gpio_queue[i].is_acquired = true;
			*queue = i;
			CAM_DBG(CAM_CCI, "GPIO queue %d acquired", i);
			return 0;
		}
	}

	CAM_ERR(CAM_CCI, "No free GPIO queue available");
	return -EBUSY;
}

static int __cci_configure_cpas(struct cci_device *cci_dev,
	struct cam_cci_ctrl *c_ctrl)
{
	int rc = 0;
	uint32_t cpas_handle = cci_dev->cpas_handle;
	uint32_t top_mux = 0;
	uint32_t val;
	uint32_t cpas_mux_val = 0;
	int cci_index = cci_dev->soc_info.index;
	uint32_t cpas_hw_version = 0;

	if (!c_ctrl) {
		CAM_ERR(CAM_CCI, "Invalid c_ctrl");
		return -EINVAL;
	}

	rc = cam_cpas_get_cpas_hw_version(&cpas_hw_version);
	if (rc) {
		CAM_ERR(CAM_CCI, "Failed to get CPAS HW version: %d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		CCI_GPIO_CPAS_MUX_EN, true, &val);
	if (rc) {
		CAM_ERR(CAM_CCI, "CPAS reg read failed rc=%d", rc);
		return rc;
	}

	CAM_DBG(CAM_CCI, "BEFORE WRITE CPAS VALUE: 0x%x", val);

	/*
	 * TODO (fsync redesign item 3): compute timer mask dynamically
	 * by walking all registered cci_clients on cci_dev and OR-ing
	 * their timer_mask values. For now enables all timers
	 */

	switch (cpas_hw_version) {
	case CAM_CPAS_TITAN_980_V100:
	case CAM_CPAS_TITAN_970_V110: {
		switch (cci_index) {
		case 0:
			CAM_DBG(CAM_CCI,
				"cci: %d is about to enable all cci timers",
				cci_index);
			top_mux = 0x155;
			break;
		case 1:
			CAM_DBG(CAM_CCI,
				"cci: %d is about to enable all cci timers",
				cci_index);
			top_mux = 0x00;
			break;
		case 2:
			CAM_DBG(CAM_CCI,
				"cci: %d is about to enable all cci timers",
				cci_index);
			top_mux = 0x3ff;
			break;
		default:
			CAM_ERR(CAM_CCI, "cci_index is not valid: %d",
				cci_index);
			return -EINVAL;
		}
		cpas_mux_val = top_mux;
	}
	break;
	default:
		CAM_ERR(CAM_CCI, "cpas_hw_version is not valid or not supported: %d",
			cpas_hw_version);
		return -EINVAL;
	}

	CAM_DBG(CAM_CCI, "CPAS_MUX_VAL: 0x%x", cpas_mux_val);
	rc = cam_cpas_reg_write(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		CCI_GPIO_CPAS_MUX_EN, true, cpas_mux_val);
	if (rc) {
		CAM_ERR(CAM_CCI, "CPAS reg write failed rc=%d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		CCI_GPIO_CPAS_MUX_EN, true, &val);
	if (rc) {
		CAM_ERR(CAM_CCI, "CPAS reg read failed rc=%d", rc);
		return rc;
	}

	CAM_DBG(CAM_CCI, "POST WRITE CPAS VALUE: 0x%x", val);
	return rc;
}

int cam_cci_poll_gpio_queue_empty(void __iomem *base, int queue)
{
	uint32_t wordcount;
	int32_t timeout = CCI_POLL_TIMEOUT_US;
	bool logged_half = false, logged_quarter = false;

	while (timeout > 0) {
		wordcount = cam_io_r_mb(base +
			(CCI_GPIO_WORD_COUNT_ADDR + (0x100 * queue)));
		CAM_INFO(CAM_CCI, "GPIO queue word count: %u", wordcount);

		if (wordcount == 0) {
			CAM_INFO(CAM_CCI, "GPIO Q[%d]! Time passed: %d us",
				queue, (CCI_POLL_TIMEOUT_US - timeout));
			return 0;
		}

		/*
		 * Unconditional (not CAM_DBG-gated) mid-poll progress snapshots -
		 * only two, so no flood risk - to distinguish a queue that is
		 * slowly draining from one that is frozen for the entire wait.
		 */
		if (!logged_quarter && timeout <= (3 * CCI_POLL_TIMEOUT_US) / 4) {
			CAM_ERR(CAM_CCI,
				"GPIO Q[%d] progress@25%%-elapsed: wordcount=%u CUR_CMD=0x%x",
				queue, wordcount,
				cam_io_r_mb(base + (CCI_GPIO_CUR_CMD_ADDR + (0x100 * queue))));
			logged_quarter = true;
		} else if (!logged_half && timeout <= CCI_POLL_TIMEOUT_US / 2) {
			CAM_ERR(CAM_CCI,
				"GPIO Q[%d] progress@50%%-elapsed: wordcount=%u CUR_CMD=0x%x",
				queue, wordcount,
				cam_io_r_mb(base + (CCI_GPIO_CUR_CMD_ADDR + (0x100 * queue))));
			logged_half = true;
		}

		usleep_range(CCI_POLL_INTERVAL_US, CCI_POLL_INTERVAL_US + 10);
		timeout -= CCI_POLL_INTERVAL_US;
	}

	CAM_ERR(CAM_CCI, "Timeout polling GPIO Q[%d]! Remaining words: %d",
		queue, wordcount);
	CAM_ERR(CAM_CCI, "GPIO Q[%d] CUR_CMD (stalled opcode word): 0x%x",
		queue, cam_io_r_mb(base + (CCI_GPIO_CUR_CMD_ADDR + (0x100 * queue))));

	return -ETIMEDOUT;
}

/* Select which CSID's line counter feeds a sync timer's WAIT_SYNC comparator.
 * Distinct from __cci_configure_cpas() above (that only enables GPIO output
 * routing) and from the CCI_SET_CID_SYNC_TIMER_ADDR write below (that binds
 * the CID value, not the line-counter source). Without this, WAIT_SYNC has
 * no line counter wired in and blocks forever.
 *
 * HW-EMPIRICAL: the imx766 bring-up unit reports CSID:2 at stream-on, so
 * CSID_2 (0x4) is the correct selector there. Selecting field value 2
 * (= IFE_LITE_0) instead froze the queue: the sync timer pointed at an
 * IFE-lite block that is not the sensor's counter, so WAIT_SYNC never
 * resolved and the queue stalled. Do not substitute IFE_LITE here.
 */
static int __cci_select_sync_timer_csid(struct cci_device *cci_dev,
	uint32_t sync_timer_index, uint32_t csid_sel)
{
	uint32_t cpas_handle = cci_dev->cpas_handle;
	uint32_t mux_reg_addr;
	uint32_t mux_config = 0;
	int rc;

	mux_reg_addr = (cci_dev->soc_info.index == 0) ?
		CPAS_TOP_CCI_0_MUX_EN_ADDR : CPAS_TOP_CCI_1_MUX_EN_ADDR;

	rc = cam_cpas_reg_read(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		mux_reg_addr, true, &mux_config);
	if (rc) {
		CAM_ERR(CAM_CCI, "Failed to read sync timer mux, rc=%d", rc);
		return rc;
	}

	CAM_DBG(CAM_CCI, "SYNC_TIMER_MUX VALUE BEFORE WRITE: 0x%x", mux_config);

	mux_config |= CPAS_SYNC_TIMER_MUX_SEL(sync_timer_index, csid_sel);

	rc = cam_cpas_reg_write(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		mux_reg_addr, true, mux_config);
	if (rc) {
		CAM_ERR(CAM_CCI, "Failed to write sync timer mux, rc=%d", rc);
		return rc;
	}

	cam_cpas_reg_read(cpas_handle, CAM_CPAS_REGBASE_CPASTOP,
		mux_reg_addr, true, &mux_config);
	CAM_DBG(CAM_CCI,
		"SYNC_TIMER_MUX_SEL: sync_timer=%u csid_sel=%u READBACK: 0x%x",
		sync_timer_index, csid_sel, mux_config);

	return 0;
}

static int cam_cci_load_gpio_queue(struct v4l2_subdev *sd,
	struct cam_cci_ctrl *c_ctrl,
	const struct cam_cci_gpio_cmd_buf *cmd_buf)
{
	int rc = 0;
	uint32_t reg_addr;
	struct cam_hw_soc_info *soc_info = NULL;
	void __iomem *base = NULL;
	uint32_t wordcount = 0;
	int queue = 0;
	int queue_size = 0;
	int i;
	struct cci_device *cci_dev;

	cci_dev = v4l2_get_subdevdata(sd);
	if (!cci_dev || !c_ctrl || !cmd_buf) {
		CAM_ERR(CAM_CCI,
			"Invalid params cci_dev:%pK c_ctrl:%pK cmd_buf:%pK",
			cci_dev, c_ctrl, cmd_buf);
		return -EINVAL;
	}

	if (!cmd_buf->cmd_buf_ready || cmd_buf->cmd_count == 0) {
		CAM_ERR(CAM_CCI, "cmd_buf not ready or empty: ready=%d count=%d",
			cmd_buf->cmd_buf_ready, cmd_buf->cmd_count);
		return -EINVAL;
	}

	mutex_lock(&cci_dev->init_mutex);
	rc = __cci_find_free_gpio_queue(cci_dev, &queue);
	if (rc) {
		CAM_ERR(CAM_CCI, "No free GPIO queue");
		mutex_unlock(&cci_dev->init_mutex);
		return rc;
	}
	c_ctrl->cci_info->acquired_gpio_queue = queue;

	queue_size = (queue == GPIO_Q0 ?
		CCI_GPIO_Q0_MAX_WORD_COUNT : CCI_GPIO_Q1_MAX_WORD_COUNT);

	rc = __cci_configure_cpas(cci_dev, c_ctrl);
	if (rc) {
		CAM_ERR(CAM_CCI, "CPAS Mux configuration failed");
		goto release_queue;
	}

	if (queue_size < cmd_buf->cmd_count) {
		CAM_ERR(CAM_CCI,
			"cmd_buf (%u cmds) exceeds queue %d capacity (%d words)",
			cmd_buf->cmd_count, queue, queue_size);
		rc = -EINVAL;
		goto release_queue;
	}

	soc_info = &cci_dev->soc_info;
	base = soc_info->reg_map[0].mem_base;
	reg_addr = CCI_GPIO_QUEUE_LOAD_ADDR(queue);

	/* Bind the sync timer to the CID whose line counter WAIT_SYNC gates on.
	 * Mirrors the I2C sync path (cam_cci_core.c:1298). Written exactly once
	 * per load; must NOT be re-written on finite-mode re-arm (that resets the
	 * HW frame/line counter). csid_index 0 refers to sync timer 0 (FIRE) /
	 * the CID-sync-timer register slot, not which CSID feeds it - that is
	 * selected separately by __cci_select_sync_timer_csid() below.
	 * CID 0 is a legitimate resolved value - gate on cid_valid, not "cid != 0".
	 */
	CAM_INFO(CAM_CCI,
		"CID_SYNC_GATE_CHECK: operational_mode=%u (want %u) cid_valid=%d cid=%u",
		c_ctrl->cci_info->operational_mode,
		CCI_TIMER_MODE_SYNC_WITH_ASYNC_CID_INPUT,
		c_ctrl->cci_info->cid_valid,
		c_ctrl->cci_info->cid);

	if (c_ctrl->cci_info->operational_mode ==
			CCI_TIMER_MODE_SYNC_WITH_ASYNC_CID_INPUT &&
	    c_ctrl->cci_info->cid_valid) {
		uint32_t csid_index = 0;

		/*
		 * Wire the sensor's CSID line counter into this sync timer's
		 * WAIT_SYNC comparator. See __cci_select_sync_timer_csid() for
		 * why CSID_2 and not IFE_LITE_0.
		 */
		rc = __cci_select_sync_timer_csid(cci_dev, csid_index, CSID_2);
		if (rc) {
			CAM_ERR(CAM_CCI, "Sync timer CSID mux select failed");
			goto release_queue;
		}

		cam_io_w_mb(c_ctrl->cci_info->cid,
			base + CCI_SET_CID_SYNC_TIMER_ADDR +
			(csid_index * CCI_SET_CID_SYNC_TIMER_OFFSET));
		CAM_INFO(CAM_CCI,
			"SET_CID_SYNC_TIMER: cid=%u csid_index=%u",
			c_ctrl->cci_info->cid, csid_index);
	}

	CAM_INFO(CAM_CCI, "Loading %u cmds into GPIO queue %d (reg=0x%x)",
		cmd_buf->cmd_count, queue, reg_addr);

	for (i = 0; i < cmd_buf->cmd_count; i++)
		cam_io_w_mb(cmd_buf->buf[i], base + reg_addr);

	wordcount = cam_io_r_mb(base +
		(CCI_GPIO_WORD_COUNT_ADDR + (0x100 * queue)));
	cam_io_w_mb(wordcount, base +
		(CCI_GPIO_EXECUTE_WC_ADDR + (0x100 * queue)));
	/* HW arm instant: tells the CCI GPIO sequencer how many queued words
	 * to execute. Proves the queue was accepted, not that the GPIO edge
	 * fired (that needs a logic analyzer).
	 */
	CAM_INFO(CAM_CCI, "GPIO queue armed: queue=%d wordcount=%u",
		queue, wordcount);

	mutex_unlock(&cci_dev->init_mutex);
	return 0;

release_queue:
	cci_dev->gpio_queue[queue].is_acquired = false;
	c_ctrl->cci_info->acquired_gpio_queue = -1;
	mutex_unlock(&cci_dev->init_mutex);
	return rc;
}

static int __cci_gpio_queue_start(struct v4l2_subdev *sd,
	struct cam_cci_ctrl *c_ctrl)
{
	int rc = 0;
	struct cam_hw_soc_info *soc_info = NULL;
	void __iomem *base = NULL;
	struct cci_device *cci_dev = NULL;
	uint32_t val, wordcount;

	cci_dev = v4l2_get_subdevdata(sd);
	if (!cci_dev || !c_ctrl) {
		CAM_ERR(CAM_CCI,
			"Failed: invalid params cci_dev:%pK, c_ctrl:%pK",
			cci_dev, c_ctrl);
		return -EINVAL;
	}

	soc_info = &cci_dev->soc_info;
	base = soc_info->reg_map[0].mem_base;

	wordcount = cam_io_r_mb(base + (CCI_GPIO_WORD_COUNT_ADDR +
		(0x100 * (c_ctrl->cci_info->acquired_gpio_queue))));
	if (wordcount == 0) {
		CAM_DBG(CAM_CCI, "Queue is empty, nothing to be done!");
		return 0;
	}

	CAM_INFO(CAM_CCI, "STARTING THE QUEUE : %d", c_ctrl->cci_info->acquired_gpio_queue);
	val = 0x10 << (c_ctrl->cci_info->acquired_gpio_queue);
	cam_io_w_mb(val, base + CCI_QUEUE_START_ADDR);

	/* what is the usage of this ?*/
//	rc = cam_cci_poll_gpio_queue_empty(base,
//		c_ctrl->cci_info->acquired_gpio_queue);
//	if (rc)
//		CAM_ERR(CAM_CCI, "GPIO queue drain timeout: %d", rc);

	return rc;
}

static void __cci_free_gpio_queue(struct cci_device *cci_dev,
	struct cam_cci_ctrl *c_ctrl)
{
	int queue = -1;

	if (c_ctrl->cci_info->acquired_gpio_queue == -1) {
		CAM_INFO(CAM_CCI, "queue is not acquired for this cci");
		return;
	}

	if (c_ctrl->cci_info->acquired_gpio_queue >= 0) {
		queue = c_ctrl->cci_info->acquired_gpio_queue;
		mutex_lock(&cci_dev->init_mutex);
		cci_dev->gpio_queue[queue].is_acquired = false;
		c_ctrl->cci_info->acquired_gpio_queue = -1;
		mutex_unlock(&cci_dev->init_mutex);
		CAM_INFO(CAM_CCI, "GPIO queue %d released", queue);
	}
}

static int __cci_halt_gpio_queue(struct v4l2_subdev *sd,
	struct cam_cci_ctrl *c_ctrl)
{
	int rc = 0;
	struct cam_hw_soc_info *soc_info = NULL;
	void __iomem *base = NULL;
	uint32_t val = 0x00;
	struct cci_device *cci_dev = NULL;
//	int queue = -1;

	cci_dev = v4l2_get_subdevdata(sd);
	if (!cci_dev || !c_ctrl) {
		CAM_ERR(CAM_CCI,
			"Failed: invalid params cci_dev:%pK, c_ctrl:%pK",
			cci_dev, c_ctrl);
		return -EINVAL;
	}

	soc_info = &cci_dev->soc_info;
	base = soc_info->reg_map[0].mem_base;

	val |= 1 << (CCI_GPIO_HALT_REQ_SHIFT +
		c_ctrl->cci_info->acquired_gpio_queue);
	cam_io_w_mb(val, base + CCI_HALT_REQ_ADDR);

	__cci_free_gpio_queue(cci_dev, c_ctrl);
	/*if (c_ctrl->cci_info->acquired_gpio_queue >= 0) {
		queue = c_ctrl->cci_info->acquired_gpio_queue;
		mutex_lock(&cci_dev->init_mutex);
		cci_dev->gpio_queue[queue].is_acquired = false;
		c_ctrl->cci_info->acquired_gpio_queue = -1;
		mutex_unlock(&cci_dev->init_mutex);
		CAM_INFO(CAM_CCI, "GPIO queue %d released", queue);
	}*/

	return rc;
}

int cam_cci_fsync_core_cfg(struct v4l2_subdev *sd,
	struct cam_cci_ctrl *cci_ctrl)
{
	int rc = 0;
	void __iomem *base = NULL;
	struct cam_hw_soc_info *soc_info = NULL;
	struct cci_device *cci_dev = NULL;

	cci_dev = v4l2_get_subdevdata(sd);
	if (!cci_dev || !cci_ctrl) {
		CAM_ERR(CAM_CCI,
			"Failed: invalid params cci_dev:%pK, c_ctrl:%pK",
			cci_dev, cci_ctrl);
		return -EINVAL;
	}

	soc_info = &cci_dev->soc_info;
	base = soc_info->reg_map[0].mem_base;

	switch (cci_ctrl->cmd) {
	case MSM_CCI_TIMER_FSYNC_INDEPENDENT:
		/*
		 * Load the GPIO queue from the cmd_buf passed via cci_client,
		 * start it, then release the queue immediately (transient
		 * ownership — the queue is held only for this trigger cycle).
		 */
//		rc = cam_cci_poll_gpio_queue_empty(base,
//			cci_ctrl->cci_info->acquired_gpio_queue);
//		if (rc)
//			CAM_ERR(CAM_CCI, "GPIO queue drain timeout: %d", rc);
		__cci_free_gpio_queue(cci_dev, cci_ctrl);
		CAM_INFO(CAM_CCI, "configuring gpio queue");
		rc = cam_cci_load_gpio_queue(sd, cci_ctrl,
			&cci_ctrl->cci_info->cmd_buf);
		if (rc) {
			CAM_ERR(CAM_CCI, "GPIO queue load failed: %d", rc);
			break;
		}
		rc = __cci_gpio_queue_start(sd, cci_ctrl);
		if (rc)
			CAM_ERR(CAM_CCI, "GPIO queue start failed: %d", rc);
		//__cci_halt_gpio_queue(sd, cci_ctrl);
		

		//__cci_halt_gpio_queue(sd, cci_ctrl);
		break;
	case MSM_CCI_GPIO_QUEUE_HALT:
		CAM_DBG(CAM_CCI, "MSM_CCI_GPIO_QUEUE_HALT");
		rc = __cci_halt_gpio_queue(sd, cci_ctrl);
		break;
	case MSM_CCI_GPIO_QUEUE_START:
		CAM_DBG(CAM_CCI, "MSM_CCI_GPIO_QUEUE_START");
		rc = __cci_gpio_queue_start(sd, cci_ctrl);
		break;
	default:
		rc = -ENOIOCTLCMD;
		break;
	}

	return rc;
}

static int __cci_init_gpio_queue(struct cci_device *cci_dev)
{
	int rc = 0;
	int i = 0;

	for (i = 0; i < GPIO_Q_MAX; i++) {
		mutex_init(&(cci_dev->gpio_queue[i].gpio_q_mutex));
		cci_dev->gpio_queue[i].fps = 0;
		cci_dev->gpio_queue[i].is_acquired = false;
	}

	return rc;
}

static long cam_cci_subdev_ioctl(struct v4l2_subdev *sd,
	unsigned int cmd, void *arg)
{
	int32_t rc = 0;

	if (arg == NULL) {
		CAM_ERR(CAM_CCI, "Args is Null");
		return -EINVAL;
	}

	switch (cmd) {
	case VIDIOC_MSM_CCI_CFG:
		rc = -EOPNOTSUPP;
		break;
	case VIDIOC_CAM_CONTROL:
		break;
	default:
		CAM_ERR(CAM_CCI, "Invalid ioctl cmd: %d", cmd);
		rc = -ENOIOCTLCMD;
	}

	return rc;
}

#ifdef CONFIG_COMPAT
static long cam_cci_subdev_compat_ioctl(struct v4l2_subdev *sd,
	unsigned int cmd, unsigned long arg)
{
	return cam_cci_subdev_ioctl(sd, cmd, NULL);
}
#endif

irqreturn_t cam_cci_irq(int irq_num, void *data)
{
	uint32_t irq_status0, irq_status1, reg_bmsk;
	uint32_t irq_update_rd_done = 0;
	struct cci_device *cci_dev = data;
	struct cam_hw_soc_info *soc_info =
		&cci_dev->soc_info;
	void __iomem *base = soc_info->reg_map[0].mem_base;
	unsigned long flags;
	bool rd_done_th_assert = false;
	struct cam_cci_master_info *cci_master_info;
	irqreturn_t rc = IRQ_HANDLED;
	int32_t  next_head;

	irq_status0 = cam_io_r_mb(base + CCI_IRQ_STATUS_0_ADDR);
	irq_status1 = cam_io_r_mb(base + CCI_IRQ_STATUS_1_ADDR);
	CAM_DBG(CAM_CCI,
		"BASE: %p, irq0:%x irq1:%x",
		base, irq_status0, irq_status1);

	cam_io_w_mb(irq_status0, base + CCI_IRQ_CLEAR_0_ADDR);
	cam_io_w_mb(irq_status1, base + CCI_IRQ_CLEAR_1_ADDR);

	reg_bmsk = CCI_IRQ_MASK_1_RMSK;
	if ((irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD) &&
	!(irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_DONE_BMSK)) {
		reg_bmsk &= ~CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD;
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		cci_dev->irqs_disabled |=
			CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD;
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}

	if ((irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD) &&
	!(irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_DONE_BMSK)) {
		reg_bmsk &= ~CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD;
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		cci_dev->irqs_disabled |=
			CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD;
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}

	if (reg_bmsk != CCI_IRQ_MASK_1_RMSK) {
		cam_io_w_mb(reg_bmsk, base + CCI_IRQ_MASK_1_ADDR);
		CAM_DBG(CAM_CCI, "Updating the reg mask for irq1: 0x%x",
			reg_bmsk);
	} else if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_DONE_BMSK ||
		irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_DONE_BMSK) {
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_DONE_BMSK) {
			spin_lock_irqsave(&cci_dev->lock_status, flags);
			if (cci_dev->irqs_disabled &
				CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD) {
				irq_update_rd_done |=
					CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD;
				cci_dev->irqs_disabled &=
					~CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD;
			}
			spin_unlock_irqrestore(&cci_dev->lock_status, flags);
		}
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_DONE_BMSK) {
			spin_lock_irqsave(&cci_dev->lock_status, flags);
			if (cci_dev->irqs_disabled &
				CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD) {
				irq_update_rd_done |=
					CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD;
				cci_dev->irqs_disabled &=
					~CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD;
			}
			spin_unlock_irqrestore(&cci_dev->lock_status, flags);
		}
	}

	if (irq_update_rd_done != 0) {
		irq_update_rd_done |= cam_io_r_mb(base + CCI_IRQ_MASK_1_ADDR);
		cam_io_w_mb(irq_update_rd_done, base + CCI_IRQ_MASK_1_ADDR);
	}

	cam_io_w_mb(0x1, base + CCI_IRQ_GLOBAL_CLEAR_CMD_ADDR);

	if (irq_status0 & CCI_IRQ_STATUS_0_RST_DONE_ACK_BMSK) {
		struct cam_cci_master_info *cci_master_info;
		if (cci_dev->cci_master_info[MASTER_0].reset_pending == true) {
			cci_master_info = &cci_dev->cci_master_info[MASTER_0];
			cci_dev->cci_master_info[MASTER_0].reset_pending =
				false;
			if (!cci_master_info->status)
				complete(&cci_master_info->reset_complete);

			complete_all(&cci_master_info->rd_done);
			complete_all(&cci_master_info->th_complete);
		}
		if (cci_dev->cci_master_info[MASTER_1].reset_pending == true) {
			cci_master_info = &cci_dev->cci_master_info[MASTER_1];
			cci_dev->cci_master_info[MASTER_1].reset_pending =
				false;
			if (!cci_master_info->status)
				complete(&cci_master_info->reset_complete);

			complete_all(&cci_master_info->rd_done);
			complete_all(&cci_master_info->th_complete);
		}
	}

	if ((irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_DONE_BMSK) &&
		(irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD)) {
		cci_dev->cci_master_info[MASTER_0].status = 0;
		rd_done_th_assert = true;
		complete(&cci_dev->cci_master_info[MASTER_0].th_complete);
		complete(&cci_dev->cci_master_info[MASTER_0].rd_done);
	}
	if ((irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_DONE_BMSK) &&
		(!rd_done_th_assert)) {
		cci_dev->cci_master_info[MASTER_0].status = 0;
		rd_done_th_assert = true;
		if (cci_dev->is_burst_read[MASTER_0])
			complete(
			&cci_dev->cci_master_info[MASTER_0].th_complete);
		complete(&cci_dev->cci_master_info[MASTER_0].rd_done);
	}
	if ((irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_RD_THRESHOLD) &&
		(!rd_done_th_assert)) {
		cci_dev->cci_master_info[MASTER_0].status = 0;
		complete(&cci_dev->cci_master_info[MASTER_0].th_complete);
	}
	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_Q0_THRESHOLD)
	{
		cci_master_info = &cci_dev->cci_master_info[MASTER_1];
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		trace_cam_cci_burst(cci_dev->soc_info.index, 1, 0,
			"th_irq honoured irq1",	irq_status1);
		CAM_DBG(CAM_CCI, "CCI%d_M1_Q0: th_irq honoured irq1: 0x%x th_irq_ref_cnt: %d",
			cci_dev->soc_info.index, irq_status1,
			cci_master_info->th_irq_ref_cnt[QUEUE_0]);
		if (cci_master_info->th_irq_ref_cnt[QUEUE_0] == 1) {
			complete(&cci_master_info->th_burst_complete[QUEUE_0]);
		} else {
			// Decrement Threshold irq ref count
			cci_master_info->th_irq_ref_cnt[QUEUE_0]--;
			next_head = increment_index(head);
			if (next_head == tail) {
				CAM_ERR(CAM_CCI,
					"CCI%d_M1_Q0 CPU Scheduing Issue: "
					"Unable to process BURST",
					cci_dev->soc_info.index);
				rc = IRQ_NONE;
			} else {
				cci_irq_queue[head].irq_status0 = irq_status0;
				cci_irq_queue[head].irq_status1 = irq_status1;
				cci_irq_queue[head].master = MASTER_1;
				cci_irq_queue[head].queue = QUEUE_0;
				cci_irq_queue[head].is_valid = 1;
				head = next_head;
				// wake up Threaded irq Handler
				rc = IRQ_WAKE_THREAD;
			}
		}
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}
	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_Q1_THRESHOLD)
	{
		cci_master_info = &cci_dev->cci_master_info[MASTER_1];
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		trace_cam_cci_burst(cci_dev->soc_info.index, 1, 1,
			"th_irq honoured irq1",	irq_status1);
		CAM_DBG(CAM_CCI,
			"CCI%d_M1_Q1: th_irq honoured irq1: 0x%x th_irq_ref_cnt: %d",
			cci_dev->soc_info.index, irq_status1,
			cci_master_info->th_irq_ref_cnt[QUEUE_1]);
		if (cci_master_info->th_irq_ref_cnt[QUEUE_1] == 1) {
			complete(&cci_master_info->th_burst_complete[QUEUE_1]);
		} else {
			// Decrement Threshold irq ref count
			cci_master_info->th_irq_ref_cnt[QUEUE_1]--;
			next_head = increment_index(head);
			if (next_head == tail) {
				CAM_ERR(CAM_CCI,
					"CCI%d_M1_Q0 CPU Scheduing Issue: "
					"Unable to process BURST",
					cci_dev->soc_info.index);
				rc = IRQ_NONE;
			} else {
				cci_irq_queue[head].irq_status0 = irq_status0;
				cci_irq_queue[head].irq_status1 = irq_status1;
				cci_irq_queue[head].master = MASTER_1;
				cci_irq_queue[head].queue = QUEUE_1;
				cci_irq_queue[head].is_valid = 1;
				head = next_head;
				// wake up Threaded irq Handler
				rc = IRQ_WAKE_THREAD;
			}
		}
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}
	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_Q0_THRESHOLD)
	{
		cci_master_info = &cci_dev->cci_master_info[MASTER_0];
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		trace_cam_cci_burst(cci_dev->soc_info.index, 0, 0,
			"th_irq honoured irq1",	irq_status1);
		CAM_DBG(CAM_CCI,
			"CCI%d_M0_Q0: th_irq honoured irq1: 0x%x th_irq_ref_cnt: %d",
			cci_dev->soc_info.index, irq_status1,
			cci_master_info->th_irq_ref_cnt[QUEUE_0]);
		if (cci_master_info->th_irq_ref_cnt[QUEUE_0] == 1) {
			complete(&cci_master_info->th_burst_complete[QUEUE_0]);
		} else {
			// Decrement Threshold irq ref count
			cci_master_info->th_irq_ref_cnt[QUEUE_0]--;
			next_head = increment_index(head);
			if (next_head == tail) {
				CAM_ERR(CAM_CCI,
					"CCI%d_M1_Q0 CPU Scheduing Issue: "
					"Unable to process BURST",
					cci_dev->soc_info.index);
				rc = IRQ_NONE;
			} else {
				cci_irq_queue[head].irq_status0 = irq_status0;
				cci_irq_queue[head].irq_status1 = irq_status1;
				cci_irq_queue[head].master = MASTER_0;
				cci_irq_queue[head].queue = QUEUE_0;
				cci_irq_queue[head].is_valid = 1;
				head = next_head;
				// wake up Threaded irq Handler
				rc = IRQ_WAKE_THREAD;
			}
		}
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}
	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_Q1_THRESHOLD)
	{
		cci_master_info = &cci_dev->cci_master_info[MASTER_0];
		spin_lock_irqsave(&cci_dev->lock_status, flags);
		trace_cam_cci_burst(cci_dev->soc_info.index, 0, 1,
			"th_irq honoured irq1",	irq_status1);
		CAM_DBG(CAM_CCI,
			"CCI%d_M0_Q1: th_irq honoured irq1: 0x%x th_irq_ref_cnt: %d",
			cci_dev->soc_info.index, irq_status1,
			cci_master_info->th_irq_ref_cnt[QUEUE_1]);
		if (cci_master_info->th_irq_ref_cnt[QUEUE_1] == 1) {
			complete(&cci_master_info->th_burst_complete[QUEUE_1]);
		} else {
			// Decrement Threshold irq ref count
			cci_master_info->th_irq_ref_cnt[QUEUE_1]--;
			next_head = increment_index(head);
			if (next_head == tail) {
				CAM_ERR(CAM_CCI,
					"CCI%d_M1_Q0 CPU Scheduing Issue: "
					"Unable to process BURST",
					cci_dev->soc_info.index);
				rc = IRQ_NONE;
			} else {
				cci_irq_queue[head].irq_status0 = irq_status0;
				cci_irq_queue[head].irq_status1 = irq_status1;
				cci_irq_queue[head].master = MASTER_0;
				cci_irq_queue[head].queue = QUEUE_1;
				cci_irq_queue[head].is_valid = 1;
				head = next_head;
				// wake up Threaded irq Handler
				rc = IRQ_WAKE_THREAD;
			}
		}
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q0_REPORT_BMSK) {
		struct cam_cci_master_info *cci_master_info;

		cci_master_info = &cci_dev->cci_master_info[MASTER_0];
		spin_lock_irqsave(
			&cci_dev->cci_master_info[MASTER_0].lock_q[QUEUE_0],
			flags);
		atomic_set(&cci_master_info->q_free[QUEUE_0], 0);
		cci_master_info->status = 0;
		if (atomic_read(&cci_master_info->done_pending[QUEUE_0]) == 1) {
			complete(&cci_master_info->report_q[QUEUE_0]);
			atomic_set(&cci_master_info->done_pending[QUEUE_0], 0);
		}
		spin_unlock_irqrestore(
			&cci_dev->cci_master_info[MASTER_0].lock_q[QUEUE_0],
			flags);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q1_REPORT_BMSK) {
		struct cam_cci_master_info *cci_master_info;

		cci_master_info = &cci_dev->cci_master_info[MASTER_0];
		spin_lock_irqsave(
			&cci_dev->cci_master_info[MASTER_0].lock_q[QUEUE_1],
			flags);
		atomic_set(&cci_master_info->q_free[QUEUE_1], 0);
		cci_master_info->status = 0;
		if (atomic_read(&cci_master_info->done_pending[QUEUE_1]) == 1) {
			complete(&cci_master_info->report_q[QUEUE_1]);
			atomic_set(&cci_master_info->done_pending[QUEUE_1], 0);
		}
		spin_unlock_irqrestore(
			&cci_dev->cci_master_info[MASTER_0].lock_q[QUEUE_1],
			flags);
	}
	rd_done_th_assert = false;
	if ((irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_DONE_BMSK) &&
		(irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD)) {
		cci_dev->cci_master_info[MASTER_1].status = 0;
		rd_done_th_assert = true;
		complete(&cci_dev->cci_master_info[MASTER_1].th_complete);
		complete(&cci_dev->cci_master_info[MASTER_1].rd_done);
	}
	if ((irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_DONE_BMSK) &&
		(!rd_done_th_assert)) {
		cci_dev->cci_master_info[MASTER_1].status = 0;
		rd_done_th_assert = true;
		if (cci_dev->is_burst_read[MASTER_1])
			complete(
			&cci_dev->cci_master_info[MASTER_1].th_complete);
		complete(&cci_dev->cci_master_info[MASTER_1].rd_done);
	}
	if ((irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_RD_THRESHOLD) &&
		(!rd_done_th_assert)) {
		cci_dev->cci_master_info[MASTER_1].status = 0;
		complete(&cci_dev->cci_master_info[MASTER_1].th_complete);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q0_REPORT_BMSK) {
		struct cam_cci_master_info *cci_master_info;

		cci_master_info = &cci_dev->cci_master_info[MASTER_1];
		spin_lock_irqsave(
			&cci_dev->cci_master_info[MASTER_1].lock_q[QUEUE_0],
			flags);
		atomic_set(&cci_master_info->q_free[QUEUE_0], 0);
		cci_master_info->status = 0;
		if (atomic_read(&cci_master_info->done_pending[QUEUE_0]) == 1) {
			complete(&cci_master_info->report_q[QUEUE_0]);
			atomic_set(&cci_master_info->done_pending[QUEUE_0], 0);
		}
		spin_unlock_irqrestore(
			&cci_dev->cci_master_info[MASTER_1].lock_q[QUEUE_0],
			flags);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q1_REPORT_BMSK) {
		struct cam_cci_master_info *cci_master_info;

		cci_master_info = &cci_dev->cci_master_info[MASTER_1];
		spin_lock_irqsave(
			&cci_dev->cci_master_info[MASTER_1].lock_q[QUEUE_1],
			flags);
		atomic_set(&cci_master_info->q_free[QUEUE_1], 0);
		cci_master_info->status = 0;
		if (atomic_read(&cci_master_info->done_pending[QUEUE_1]) == 1) {
			complete(&cci_master_info->report_q[QUEUE_1]);
			atomic_set(&cci_master_info->done_pending[QUEUE_1], 0);
		}
		spin_unlock_irqrestore(
			&cci_dev->cci_master_info[MASTER_1].lock_q[QUEUE_1],
			flags);
	}
	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M0_RD_PAUSE)
		CAM_DBG(CAM_CCI, "RD_PAUSE ON MASTER_0");

	if (irq_status1 & CCI_IRQ_STATUS_1_I2C_M1_RD_PAUSE)
		CAM_DBG(CAM_CCI, "RD_PAUSE ON MASTER_1");

	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q0Q1_HALT_ACK_BMSK) {
		cci_dev->cci_master_info[MASTER_0].reset_pending = true;
		cam_io_w_mb(CCI_M0_RESET_RMSK,
			base + CCI_RESET_CMD_ADDR);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q0Q1_HALT_ACK_BMSK) {
		cci_dev->cci_master_info[MASTER_1].reset_pending = true;
		cam_io_w_mb(CCI_M1_RESET_RMSK,
			base + CCI_RESET_CMD_ADDR);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_ERROR_BMSK) {
		cci_dev->cci_master_info[MASTER_0].status = -EINVAL;
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q0_NACK_ERROR_BMSK) {
			if (cci_dev->is_probing) {
				CAM_INFO(CAM_CCI,
					"Base:%pK,cci: %d, M0_Q0 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
			} else {
				CAM_ERR(CAM_CCI,
					"Base:%pK,cci: %d, M0_Q0 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
				trace_cam_cci_burst(cci_dev->soc_info.index, 0, 0,
					"NACK_ERROR irq0", irq_status0);
			}
			cam_cci_dump_registers(cci_dev, MASTER_0,
					QUEUE_0);
			if ((cci_dev->cci_master_info[MASTER_0].th_irq_ref_cnt[QUEUE_0]) > 0) {
				complete_all(&cci_dev->cci_master_info[MASTER_0].
					th_burst_complete[QUEUE_0]);
			}
			complete_all(&cci_dev->cci_master_info[MASTER_0]
				.report_q[QUEUE_0]);
		}
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q1_NACK_ERROR_BMSK) {
			if (cci_dev->is_probing) {
				CAM_INFO(CAM_CCI,
					"Base:%pK,cci: %d, M0_Q1 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
			} else {
				CAM_ERR(CAM_CCI,
					"Base:%pK,cci: %d, M0_Q1 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
				trace_cam_cci_burst(cci_dev->soc_info.index, 0, 1,
					"NACK_ERROR irq0", irq_status0);
			}
			cam_cci_dump_registers(cci_dev, MASTER_0,
					QUEUE_1);
			if ((cci_dev->cci_master_info[MASTER_0].th_irq_ref_cnt[QUEUE_1]) > 0) {
				complete_all(&cci_dev->cci_master_info[MASTER_0].
					th_burst_complete[QUEUE_1]);
			}
			complete_all(&cci_dev->cci_master_info[MASTER_0]
			.report_q[QUEUE_1]);
		}
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_Q0Q1_ERROR_BMSK)
			CAM_ERR(CAM_CCI,
			"Base:%pK, cci: %d, M0 QUEUE_OVER/UNDER_FLOW OR CMD ERR: 0x%x",
				base, cci_dev->soc_info.index, irq_status0);
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M0_RD_ERROR_BMSK)
			CAM_ERR(CAM_CCI,
				"Base: %pK, M0 RD_OVER/UNDER_FLOW ERROR: 0x%x",
				base, irq_status0);

		cci_dev->cci_master_info[MASTER_0].reset_pending = true;
		cam_io_w_mb(CCI_M0_RESET_RMSK, base + CCI_RESET_CMD_ADDR);
	}
	if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_ERROR_BMSK) {
		cci_dev->cci_master_info[MASTER_1].status = -EINVAL;
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q0_NACK_ERROR_BMSK) {
			if (cci_dev->is_probing) {
				CAM_INFO(CAM_CCI,
					"Base:%pK, cci: %d, M1_Q0 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
			} else {
				CAM_ERR(CAM_CCI,
					"Base:%pK, cci: %d, M1_Q0 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
				trace_cam_cci_burst(cci_dev->soc_info.index, 1, 0,
					"NACK_ERROR irq0", irq_status0);
			}
			cam_cci_dump_registers(cci_dev, MASTER_1,
					QUEUE_0);
			if ((cci_dev->cci_master_info[MASTER_1].th_irq_ref_cnt[QUEUE_0]) > 0) {
				complete_all(&cci_dev->cci_master_info[MASTER_1].
					th_burst_complete[QUEUE_0]);
			}
			complete_all(&cci_dev->cci_master_info[MASTER_1]
			.report_q[QUEUE_0]);
		}
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q1_NACK_ERROR_BMSK) {
			if (cci_dev->is_probing) {
				CAM_INFO(CAM_CCI,
					"Base:%pK, cci: %d, M1_Q1 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
			} else {
				CAM_ERR(CAM_CCI,
					"Base:%pK, cci: %d, M1_Q1 NACK ERROR: 0x%x",
					base, cci_dev->soc_info.index, irq_status0);
				trace_cam_cci_burst(cci_dev->soc_info.index, 1, 1,
					"NACK_ERROR irq0", irq_status0);
			}
			cam_cci_dump_registers(cci_dev, MASTER_1,
				QUEUE_1);
			if ((cci_dev->cci_master_info[MASTER_1].th_irq_ref_cnt[QUEUE_1]) > 0) {
				complete_all(&cci_dev->cci_master_info[MASTER_1].
					th_burst_complete[QUEUE_1]);
			}
			complete_all(&cci_dev->cci_master_info[MASTER_1]
			.report_q[QUEUE_1]);
		}
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_Q0Q1_ERROR_BMSK)
			CAM_ERR(CAM_CCI,
			"Base:%pK, cci: %d, M1 QUEUE_OVER_UNDER_FLOW OR CMD ERROR:0x%x",
				base, cci_dev->soc_info.index, irq_status0);
		if (irq_status0 & CCI_IRQ_STATUS_0_I2C_M1_RD_ERROR_BMSK)
			CAM_ERR(CAM_CCI,
				"Base:%pK, cci: %d, M1 RD_OVER/UNDER_FLOW ERROR: 0x%x",
				base, cci_dev->soc_info.index, irq_status0);

		cci_dev->cci_master_info[MASTER_1].reset_pending = true;
		cam_io_w_mb(CCI_M1_RESET_RMSK, base + CCI_RESET_CMD_ADDR);
	}

	return rc;
}

irqreturn_t cam_cci_threaded_irq(int irq_num, void *data)
{
	struct cci_device *cci_dev = data;
	struct cam_hw_soc_info *soc_info =
		&cci_dev->soc_info;
	struct cci_irq_data cci_data;
	unsigned long flags;
	uint32_t triggerHalfQueue = 1;
	struct task_struct *task = current;

	CAM_INFO(CAM_CCI, "CCI%d: nice: %d rt-Priority: %d cci_dev: %p",
		soc_info->index, task_nice(current), task->rt_priority, cci_dev);
	spin_lock_irqsave(&cci_dev->lock_status, flags);
	if (tail != head) {
		cci_data = cci_irq_queue[tail];
		tail = increment_index(tail);
		/*
		 * "head" and "tail" variables are shared across
		 * Top half and Bottom Half routines, Hence place a
		 * lock while accessing these variables.
		 */
		spin_unlock_irqrestore(&cci_dev->lock_status, flags);
		cam_cci_data_queue_burst_apply(cci_dev,
			cci_data.master, cci_data.queue, triggerHalfQueue);
		spin_lock_irqsave(&cci_dev->lock_status, flags);
	}
	spin_unlock_irqrestore(&cci_dev->lock_status, flags);
	return IRQ_HANDLED;
}

static int cam_cci_irq_routine(struct v4l2_subdev *sd, u32 status,
	bool *handled)
{
	struct cci_device *cci_dev = NULL;
	irqreturn_t ret;
	struct cam_hw_soc_info *soc_info = NULL;

	if (!sd) {
		CAM_ERR(CAM_CCI, "Error No data in subdev");
		return -EINVAL;
	}

	cci_dev = v4l2_get_subdevdata(sd);
	if (!cci_dev) {
		CAM_ERR(CAM_CCI, "cci_dev NULL");
		return -EINVAL;
	}

	soc_info = &cci_dev->soc_info;

	ret = cam_cci_irq(soc_info->irq_num[0], cci_dev);
	if (ret == IRQ_NONE)
		CAM_ERR(CAM_CCI, "Interrupt was not handled properly, ret %d", ret);

	*handled = true;
	return 0;
}

static struct v4l2_subdev_core_ops cci_subdev_core_ops = {
	.ioctl = cam_cci_subdev_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = cam_cci_subdev_compat_ioctl,
#endif
	.interrupt_service_routine = cam_cci_irq_routine,
};

static const struct v4l2_subdev_ops cci_subdev_ops = {
	.core = &cci_subdev_core_ops,
};

static const struct v4l2_subdev_internal_ops cci_subdev_intern_ops;

static int cam_cci_get_debug(void *data, u64 *val)
{
	struct cci_device *cci_dev = (struct cci_device *)data;

	*val = cci_dev->dump_en;

	return 0;
}

static int cam_cci_set_debug(void *data, u64 val)
{
	struct cci_device *cci_dev = (struct cci_device *)data;

	cci_dev->dump_en = val;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(cam_cci_debug,
	cam_cci_get_debug,
	cam_cci_set_debug, "%16llu\n");

static int cam_cci_create_debugfs_entry(struct cci_device *cci_dev)
{
	int rc = 0, idx;
	struct dentry *dbgfileptr = NULL;
	static char * const filename[] = { "en_dump_cci0", "en_dump_cci1", "en_dump_cci2"};

	if (!cam_debugfs_available())
		return 0;

	if (!debugfs_root) {
		rc = cam_debugfs_create_subdir("cci", &dbgfileptr);
		if (rc) {
			CAM_ERR(CAM_CCI, "debugfs directory creation fail");
			return rc;
		}
		debugfs_root = dbgfileptr;
	}

	idx = cci_dev->soc_info.index;
	if (idx >= ARRAY_SIZE(filename)) {
		CAM_ERR(CAM_CCI, "cci-dev %d invalid", idx);
		return -ENODEV;
	}

	debugfs_create_file(filename[idx], 0644, debugfs_root, cci_dev, &cam_cci_debug);

	return 0;
}


static int cam_cci_component_bind(struct device *dev,
	struct device *master_dev, void *data)
{
	struct cam_cpas_register_params cpas_parms;
	struct cci_device *new_cci_dev;
	struct cam_hw_soc_info *soc_info = NULL;
	int rc = 0;
	struct platform_device *pdev = to_platform_device(dev);
	struct timespec64 ts_start, ts_end;
	long microsec = 0;

	CAM_GET_TIMESTAMP(ts_start);
	new_cci_dev = devm_kzalloc(&pdev->dev, sizeof(struct cci_device),
		GFP_KERNEL);
	if (!new_cci_dev) {
		CAM_ERR(CAM_CCI, "Memory allocation failed for cci_dev");
		return -ENOMEM;
	}
	soc_info = &new_cci_dev->soc_info;

	new_cci_dev->v4l2_dev_str.pdev = pdev;

	soc_info->pdev = pdev;
	soc_info->dev = &pdev->dev;
	soc_info->dev_name = pdev->name;

	rc = cam_cci_parse_dt_info(pdev, new_cci_dev);
	if (rc < 0) {
		CAM_ERR(CAM_CCI, "Resource get Failed rc:%d", rc);
		goto cci_no_resource;
	}

	new_cci_dev->v4l2_dev_str.internal_ops =
		&cci_subdev_intern_ops;
	new_cci_dev->v4l2_dev_str.ops =
		&cci_subdev_ops;
	strscpy(new_cci_dev->device_name, CAMX_CCI_DEV_NAME,
		sizeof(new_cci_dev->device_name));
	new_cci_dev->v4l2_dev_str.name =
		new_cci_dev->device_name;
	new_cci_dev->v4l2_dev_str.sd_flags = V4L2_SUBDEV_FL_HAS_EVENTS;
	new_cci_dev->v4l2_dev_str.ent_function =
		CAM_CCI_DEVICE_TYPE;
	new_cci_dev->v4l2_dev_str.token =
		new_cci_dev;

	rc = cam_register_subdev(&(new_cci_dev->v4l2_dev_str));
	if (rc < 0) {
		CAM_ERR(CAM_CCI, "Fail with cam_register_subdev rc: %d", rc);
		goto cci_no_resource;
	}

	platform_set_drvdata(pdev, &(new_cci_dev->v4l2_dev_str.sd));
	v4l2_set_subdevdata(&new_cci_dev->v4l2_dev_str.sd, new_cci_dev);
	if (soc_info->index >= MAX_CCI) {
		CAM_ERR(CAM_CCI, "Invalid index: %d max supported:%d",
			soc_info->index, MAX_CCI-1);
		goto cci_no_resource;
	}

	g_cci_subdev[soc_info->index] = &new_cci_dev->v4l2_dev_str.sd;
	mutex_init(&(new_cci_dev->init_mutex));
	CAM_DBG(CAM_CCI, "Device Type :%d", soc_info->index);

	__cci_init_gpio_queue(new_cci_dev);
	cpas_parms.cam_cpas_client_cb = NULL;
	cpas_parms.cell_index = soc_info->index;
	cpas_parms.dev = &pdev->dev;
	cpas_parms.userdata = new_cci_dev;
	strscpy(cpas_parms.identifier, "cci", CAM_HW_IDENTIFIER_LENGTH);
	rc = cam_cpas_register_client(&cpas_parms);
	if (rc) {
		CAM_ERR(CAM_CCI, "CPAS registration failed rc:%d", rc);
		goto cci_unregister_subdev;
	}

	CAM_DBG(CAM_CCI, "CPAS registration successful handle=%d",
		cpas_parms.client_handle);
	new_cci_dev->cpas_handle = cpas_parms.client_handle;

	rc = cam_cci_create_debugfs_entry(new_cci_dev);
	if (rc) {
		CAM_WARN(CAM_CCI, "debugfs creation failed");
		rc = 0;
	}
	head = 0;
	tail = 0;
	CAM_DBG(CAM_CCI, "Component bound successfully");
	CAM_GET_TIMESTAMP(ts_end);
	CAM_GET_TIMESTAMP_DIFF_IN_MICRO(ts_start, ts_end, microsec);
	cam_record_bind_latency(pdev->name, microsec);
	return rc;

cci_unregister_subdev:
	cam_unregister_subdev(&(new_cci_dev->v4l2_dev_str));
cci_no_resource:
	devm_kfree(&pdev->dev, new_cci_dev);
	return rc;
}

static void cam_cci_component_unbind(struct device *dev,
	struct device *master_dev, void *data)
{
	int rc = 0;
	struct platform_device *pdev = to_platform_device(dev);

	struct v4l2_subdev *subdev = platform_get_drvdata(pdev);
	struct cci_device *cci_dev = NULL;

	if (!subdev) {
		CAM_ERR(CAM_CCI, "Error No data in subdev");
		return;
	}

	cci_dev = v4l2_get_subdevdata(subdev);
	if (!cci_dev) {
		CAM_ERR(CAM_CCI, "Error No data in cci_dev");
		return;
	}

	if (!cci_dev) {
		CAM_ERR(CAM_CCI, "cci_dev NULL");
		return;
	}

	cam_cpas_unregister_client(cci_dev->cpas_handle);
	debugfs_root = NULL;
	cam_cci_soc_remove(pdev, cci_dev);
	rc = cam_unregister_subdev(&(cci_dev->v4l2_dev_str));
	if (rc < 0)
		CAM_ERR(CAM_CCI, "Fail with cam_unregister_subdev. rc:%d", rc);

	devm_kfree(&pdev->dev, cci_dev);
}

const static struct component_ops cam_cci_component_ops = {
	.bind = cam_cci_component_bind,
	.unbind = cam_cci_component_unbind,
};

static int cam_cci_platform_probe(struct platform_device *pdev)
{
	int rc = 0;

	CAM_DBG(CAM_CCI, "Adding CCI component");
	rc = component_add(&pdev->dev, &cam_cci_component_ops);
	if (rc)
		CAM_ERR(CAM_CCI, "failed to add component rc: %d", rc);

	return rc;
}

static int cam_cci_device_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &cam_cci_component_ops);
	return 0;
}

static const struct of_device_id cam_cci_dt_match[] = {
	{.compatible = "qcom,cci"},
	{}
};

MODULE_DEVICE_TABLE(of, cam_cci_dt_match);

struct platform_driver cci_driver = {
	.probe = cam_cci_platform_probe,
	.remove = cam_cci_device_remove,
	.driver = {
		.name = CAMX_CCI_DEV_NAME,
		.owner = THIS_MODULE,
		.of_match_table = cam_cci_dt_match,
		.suppress_bind_attrs = true,
	},
};

int cam_cci_init_module(void)
{
	return platform_driver_register(&cci_driver);
}

void cam_cci_exit_module(void)
{
	platform_driver_unregister(&cci_driver);
}

MODULE_DESCRIPTION("MSM CCI driver");
MODULE_LICENSE("GPL v2");

static const char *cam_cci_gpio_cmd_type_str(enum cam_cci_gpio_cmd_type cmd)
{
	switch (cmd) {
	case CCI_GPIO_SET_PARAM_CMD:                return "SET_PARAM";
	case CCI_GPIO_WAIT_CMD:                     return "WAIT";
	case CCI_GPIO_WAIT_SYNC_CMD:                return "WAIT_SYNC";
	case CCI_GPIO_WAIT_GPIO_IN_EVENT_CMD:       return "WAIT_GPIO_IN_EVENT";
	case CCI_GPIO_WAIT_I2C_Q_TRIG_EVENT_CMD:    return "WAIT_I2C_Q_TRIG_EVENT";
	case CCI_GPIO_OUT_CMD:                      return "OUT";
	case CCI_GPIO_TRIG_EVENT_CMD:               return "TRIG_EVENT";
	case CCI_GPIO_REPORT_CMD:                   return "REPORT";
	case CCI_GPIO_REPEAT_CMD:                   return "REPEAT";
	case CCI_GPIO_CONTINUE_CMD:                 return "CONTINUE";
	case CCI_GPIO_INVALID_CMD:                  return "INVALID";
	default:                                    return "UNKNOWN";
	}
}

static int cam_cci_prepare_delay_chain(struct cam_cci_gpio_cmd_buf *gpio_cmds,
	uint32_t delay, uint32_t max, enum cam_cci_gpio_cmd_type op)
{
	int loop = delay / max;

	while (loop > 0) {
		if (gpio_cmds->cmd_count >= CCI_MAX_GPIO_QUEUE_SIZE) {
			CAM_ERR(CAM_CCI, "GPIO cmd buffer overflow in delay chain");
			return -EOVERFLOW;
		}
		gpio_cmds->buf[gpio_cmds->cmd_count] = max << 4 | op;
		gpio_cmds->cmd_count++;
		delay -= max;
		--loop;
	}

	if (delay > 0) {
		if (gpio_cmds->cmd_count >= CCI_MAX_GPIO_QUEUE_SIZE) {
			CAM_ERR(CAM_CCI, "GPIO cmd buffer overflow in delay chain");
			return -EOVERFLOW;
		}
		gpio_cmds->buf[gpio_cmds->cmd_count] = delay << 4 | op;
		gpio_cmds->cmd_count++;
	}

	return 0;
}

int cam_cci_fill_gpio_cmd_buffer(struct cam_cci_gpio_cmd_buf *gpio_cmds,
	int op, uint32_t val)
{
	uint32_t delay = 0;
	int rc = 0;

	if (gpio_cmds->cmd_count >= CCI_MAX_GPIO_QUEUE_SIZE)
		return -EOVERFLOW;

	CAM_DBG(CAM_CCI, "Adding new gpio cmd %s val %u",
		cam_cci_gpio_cmd_type_str(op), val);

	switch (op) {
	case CCI_GPIO_SET_PARAM_CMD:
		/* val is sensor number to which WAIT_SYNC cmd needs to be synchronized to */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_WAIT_CMD: {
		/* val is wait count [31:4] */
		delay = NSEC_TO_CCI_CLK_CYCLES(val);
		CAM_DBG(CAM_CCI, "val %u delay %u", val, delay);
		if (delay > CCI_GPIO_MAX_DELAY_28BIT_TIMER) {
			rc = cam_cci_prepare_delay_chain(gpio_cmds, delay,
				CCI_GPIO_MAX_DELAY_28BIT_TIMER, op);
			if (rc < 0)
				return rc;
		} else {
			gpio_cmds->buf[gpio_cmds->cmd_count] = delay << 4 | op;
			gpio_cmds->cmd_count++;
		}
		break;
	}
	case CCI_GPIO_WAIT_SYNC_CMD: {
		/* val is the raw line number to sync against, landing in [17:4].
		 * Matches the CCI I2C sync path (cam_cci_core.c:1357):
		 *   val = CCI_I2C_WAIT_SYNC_CMD | (line << 4);
		 * A line number is NOT a nanosecond delay - do not NSEC-convert it.
		 */
		if (val > CCI_GPIO_MAX_DELAY_14BIT_TIMER) {
			CAM_ERR(CAM_CCI,
				"WAIT_SYNC line %u exceeds 14-bit field (max %u)",
				val, CCI_GPIO_MAX_DELAY_14BIT_TIMER);
			return -EINVAL;
		}
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	}
	case CCI_GPIO_WAIT_GPIO_IN_EVENT_CMD:
		/* val is TRIG_TYPE[9:8] GPIO_IN# [5:4] */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_WAIT_I2C_Q_TRIG_EVENT_CMD:
		/* val is I2C Queue # [5:4] */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_OUT_CMD:
		/* val is GPIO_VALUE[16:12] GPIO_WR_EN[8:4] */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_TRIG_EVENT_CMD:
		/* this is always used with WAIT_GPIO_EVENT from I2C queue cmd set
		 * val is 0 */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_REPORT_CMD:
		/* val is Capture Report Data [9] IRQ_EN[8] REPORT_ID[7:4] */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_REPEAT_CMD:
		/* val is REPEAT COUNT [9:4] */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	case CCI_GPIO_CONTINUE_CMD:
		/* specifies the end of repeat loop. This should be the last cmd in a queue
		 * val is 0 */
		gpio_cmds->buf[gpio_cmds->cmd_count] = val << 4 | op;
		gpio_cmds->cmd_count++;
		break;
	default:
		CAM_ERR(CAM_CCI, "Unsupported GPIO Queue operation %s:%d",
			cam_cci_gpio_cmd_type_str(op), op);
		return -EINVAL;
	}

	return 0;
}

int cam_cci_timing_schema_to_cmd_buf(struct cci_gpio_timing_schema *schema,
	struct cam_cci_gpio_cmd_buf *cmd_buf,
	uint32_t operational_mode, uint16_t csid_cid, bool cid_valid)
{
	uint8_t gpio_w_en = 0;
	uint16_t gpio_val = 0;
	bool pending_gpio_out_cmd = false;
	int32_t gpio_idx = -1;
	size_t i;
	int rc;
	bool line_anchor_mode =
		(operational_mode == CCI_TIMER_MODE_SYNC_WITH_ASYNC_CID_INPUT);

	if (!schema || !cmd_buf) {
		CAM_ERR(CAM_CCI, "Invalid params schema=%pK cmd_buf=%pK",
			schema, cmd_buf);
		return -EINVAL;
	}


	if (schema->event_count == 0 ||
	    schema->event_count > CAM_CCI_TIMER_MAX_EVENTS) {
		CAM_ERR(CAM_CCI, "Invalid event_count=%u (valid: 1..%d)",
			schema->event_count, CAM_CCI_TIMER_MAX_EVENTS);
		return -EINVAL;
	}

	
	/* Initialize cmd_buf - prevents helper from resetting it */
	cmd_buf->cmd_count = 0;
	cmd_buf->cmd_buf_ready = false;
	memset(&cmd_buf->buf, 0, sizeof(cmd_buf->buf));

	/* Convert events using the comprehensive helper */
	for (i = 0; i < schema->event_count; i++) {
		bool use_line_anchor = line_anchor_mode && cid_valid &&
			(schema->events[i].external_event.cid_info.line_to_trigger > 0);

		/* Handle delay / line anchor */
		if (use_line_anchor || schema->events[i].delay_to_trigger_ns) {
			if (pending_gpio_out_cmd) {
				/* Flush pending OUT command using helper */
				rc = cam_cci_fill_gpio_cmd_buffer(
					cmd_buf,
					CCI_GPIO_OUT_CMD,
					(gpio_val << 8) | gpio_w_en);
				if (rc < 0) {
					CAM_ERR(CAM_CCI,
						"Failed to add OUT cmd: %d", rc);
					return rc;
				}
				pending_gpio_out_cmd = false;
			}
			gpio_w_en = 0;
			gpio_val = 0;

			if (use_line_anchor) {
				uint16_t line =
					schema->events[i].external_event.cid_info.line_to_trigger;

				/* HW line anchor: SET_PARAM selects the CSID CID
				 * the sync timer counts lines against, then
				 * WAIT_SYNC blocks until that line is reached.
				 * The line number is a raw line count, not a
				 * nanosecond delay. The timer itself is bound to
				 * the CID by SET_CID_SYNC_TIMER at load time (see
				 * cam_cci_load_gpio_queue).
				 */
				rc = cam_cci_fill_gpio_cmd_buffer(
					cmd_buf,
					CCI_GPIO_SET_PARAM_CMD,
					csid_cid);
				if (rc < 0) {
					CAM_ERR(CAM_CCI,
						"Failed to add SET_PARAM cmd: %d",
						rc);
					return rc;
				}
				rc = cam_cci_fill_gpio_cmd_buffer(
					cmd_buf,
					CCI_GPIO_WAIT_SYNC_CMD,
					line);
				if (rc < 0) {
					CAM_ERR(CAM_CCI,
						"Failed to add WAIT_SYNC cmd: %d",
						rc);
					return rc;
				}
				CAM_DBG(CAM_CCI,
					"Line anchor: cid=%u line=%u", csid_cid, line);
			} else {
				/* Add WAIT command using helper - handles delay chaining */
				rc = cam_cci_fill_gpio_cmd_buffer(
					cmd_buf,
					CCI_GPIO_WAIT_CMD,
					schema->events[i].delay_to_trigger_ns);
				if (rc < 0) {
					CAM_ERR(CAM_CCI,
						"Failed to add WAIT cmd: %d", rc);
					return rc;
				}
			}
		}

		/* Get GPIO index */
		gpio_idx = cam_sensor_util_remap_timer_to_gpioq_mask(schema->events[i].gpio_number);
		if (gpio_idx < 0) {
			CAM_ERR(CAM_CCI, "Invalid GPIO number %lld",
				schema->events[i].gpio_number);
			return -EINVAL;
		}

		/* Build GPIO command */
		gpio_w_en |= 1 << gpio_idx;
		if (schema->events[i].level)
			gpio_val |= BIT(gpio_idx);
		else
			gpio_val &= ~BIT(gpio_idx);
		pending_gpio_out_cmd = true;
	}

	/* Flush final OUT command using helper */
	if (pending_gpio_out_cmd) {
		rc = cam_cci_fill_gpio_cmd_buffer(
			cmd_buf,
			CCI_GPIO_OUT_CMD,
			(gpio_val << 8) | gpio_w_en);
		if (rc < 0) {
			CAM_ERR(CAM_CCI,
				"Failed to add final OUT cmd: %d", rc);
			return rc;
		}
	}

	cmd_buf->cmd_buf_ready = true;

	CAM_DBG(CAM_CCI, "Converted timing schema to cmd_buf: %d commands",
		cmd_buf->cmd_count);

	return 0;
}
