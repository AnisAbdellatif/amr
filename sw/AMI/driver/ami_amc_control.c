// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_amc_control.c - This file contains AMC control implementation.
 *
 * Copyright (c) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/sched/signal.h>
#include <linux/types.h>

#include "ami_gcq.h"
#include "ami_top.h"
#include "ami_amc_control.h"
#include "amc_proxy.h"
#include "ami_program.h"


/*****************************************************************************/
/* Local Varaiables                                                          */
/*****************************************************************************/

static DEFINE_XARRAY_ALLOC(cid_xarray);


/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#define MAX_COMMAND_IDS                 (0xFFFF)

#define DEVICE_READY_SLEEP_INTERVAL     (100)
#define DEVICE_READY_RETRY_COUNT        (5)
#define REQUEST_COPY_TIMEOUT            (msecs_to_jiffies(3600000)) /* 60 minutes - based on example max parition size of 64MB */
#define REQUEST_HEARTBEAT_TIMEOUT       (msecs_to_jiffies(500))     /* 0.5 seconds */
#define REQUEST_IDENTIFY_TIMEOUT        (msecs_to_jiffies(3000))    /* 3 seconds */
#define HEARTBEAT_REQUEST_INTERVAL      (500)
#define LOGGING_SLEEP_INTERVAL          (500)
#define SHARED_PAGE_TIMEOUT             (msecs_to_jiffies(5000))    /* 5 seconds */
#define SHARED_PAGE_POLL                (msecs_to_jiffies(100))     /* 0.1 seconds */
#define GCQ_IRQ_CTRL_OFFSET             (0x0C)                      /* Interrupt control register of the SQ */
/*
 * The sGCQ version request is the very first real command sent to the AMC
 * after a (re)probe. Immediately after a PCIe hot-unplug/replug (e.g. as
 * triggered by device_boot), the link/AMC firmware can occasionally need a
 * little longer to be ready to service commands than the fixed delays in
 * userspace allow for - particularly when multiple cards are hot-plugged
 * concurrently and contend for a shared upstream PCIe bridge during
 * rescan. Retry a bounded number of times rather than failing setup_amc()
 * (and leaving the device stuck in PF_DEV_STATE_NO_AMC) on a single
 * transient failure. The request has its own short timeout, so that a card
 * that never answers can't block the probe for more than about 40 seconds.
 */
#define GCQ_VERSION_MAX_ATTEMPTS        (10)
#define GCQ_VERSION_RETRY_DELAY_MS      (1000)


/* AMC Identify Command Version Major and Minor Numbers */
#define AMC_GCQ_IDENTIFY_CMD_MAJOR      (1)
#define AMC_GCQ_IDENTIFY_CMD_MINOR      (0)
#define VERSION_BUF_SIZE                (8)

/* Number of permitted failures before raising a fatal event */
#define HEARTBEAT_FAIL_THRESHOLD        (3)
/* After the fatal event only every 20th interval is used, i.e. every 10 seconds */
#define HEARTBEAT_RETRY_INTERVALS       (20)
/* Give up on an unanswered heartbeat after a minute, the AMC may have lost it in a reset */
#define HEARTBEAT_GIVE_UP_INTERVALS     (120)


/*****************************************************************************/
/* Private functions                                                         */
/*****************************************************************************/
/*
 * Handles and prints incoming AMC logs
 */
void dump_amc_log(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int i = 0;
	uintptr_t msg_idx_addr = 0;
	uint32_t current_log_idx = 0;

	if (!amc_ctrl_ctxt) {
		return;
	}
	msg_idx_addr = (uintptr_t)amc_ctrl_ctxt->gcq_payload_base_virt_addr +
			amc_ctrl_ctxt->base->log_index_offset;

	current_log_idx = ioread32((void *)msg_idx_addr);

	/*
	 * When PCI memory is corrupted (e.g. by doing an 'rst -sys' or attempting
	 * a HW manager flash while AMI is loaded), the data read back is 0xFF,
	 * which causes the logging thread to loop forever.
	 */
	if (current_log_idx >= AMC_LOG_MAX_RECS) {
		AMI_ERR_ONCE(
			amc_ctrl_ctxt,
			"Logging thread error - invalid PCI data read!"
		);
		return;
	}

	i = amc_ctrl_ctxt->last_printed_msg_index;

	while (i != current_log_idx) {
		struct amc_msg_payload msg = { 0 };

		/* Calculate the address of the log message for the current index */
		uintptr_t log_msg_addr = (uintptr_t)amc_ctrl_ctxt->gcq_payload_base_virt_addr +
			amc_ctrl_ctxt->amc_shared_mem.log_msg.log_msg_buf_off + (i * sizeof(struct amc_msg_payload));

		memcpy_fromio(&msg, (void*)log_msg_addr, sizeof(struct amc_msg_payload));

		if (strnchr(msg.buff, sizeof(struct amc_msg_payload), '\0') && strlen(msg.buff))
			AMI_AMC_LOG(amc_ctrl_ctxt, "%s", msg.buff);

		i = (i + 1) % AMC_LOG_MAX_RECS;
	}

	amc_ctrl_ctxt->last_printed_msg_index = current_log_idx;
}


/**
 * get_sensor_id() - Get the sensor ID.
 * @cmd_req: The command to be submitted.
 * @flags: The command specific flags.
 *
 * This function is different from `get_sid` in that `get_sid`
 * returns the repo type, whereas this returns the individual
 * sensor ID, thus it only applies to the GET_SINGLE_SENSOR
 * API.
 *
 * Return: the sensor ID.
 */
static int get_sensor_id(int cmd_req, int flags)
{
	int id = 0;

	switch (cmd_req) {
	case GCQ_SUBMIT_CMD_GET_INLET_TEMP_SENSOR:
		id = INLET_TEMP_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_OUTLET_TEMP_SENSOR:
		id = OUTLET_TEMP_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_BOARD_TEMP_SENSOR:
		id = BOARD_TEMP_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_FPGA_TEMP_SENSOR:
		id = FPGA_TEMP_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_VCCINT_VOLTAGE:
		id = VCCINT_VOLT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_VCC1V2_VOLTAGE:
		id = VCC1V2_VOLT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_12V_PEX_VOLTAGE:
		id = VCC12V_PEX_VOLT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_12V_AUX0_VOLTAGE:
		id = VCC12V_AUX0_VOLT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_VCCINT_CURRENT:
		id = VCCINT_CURRENT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_VCC1V2_CURRENT:
		id = VCC1V2_CURRENT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_12V_PEX_CURRENT:
		id = VCCPEX_CURRENT_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_TOTAL_POWER:
		id = TOTAL_POWER_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_SDR:
	case GCQ_SUBMIT_CMD_GET_SDR_SIZE:
		id = ALL_SENSOR_ID;
		break;

	case GCQ_SUBMIT_CMD_GET_ALL_INST_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_VOL_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_CUR_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_PWR_SENSOR:
		id = ALL_SENSOR_ID;
		break;

	default:
		id = UNKNOWN_SENSOR_ID;
		break;
	}

	return id;
}

/**
 * get_aid() - Get the API ID.
 * @cmd_req: The command to be submitted.
 * @flags: The command specific flags.
 *
 * Return: the AID.
 */
static int get_aid(int cmd_req, int flags)
{
	enum amc_proxy_cmd_sensor_request id = AMC_PROXY_CMD_SENSOR_REQUEST_UNKNOWN;

	switch (cmd_req) {
	case GCQ_SUBMIT_CMD_GET_SDR:
		id = AMC_PROXY_CMD_SENSOR_REQUEST_GET_SDR;
		break;

	case GCQ_SUBMIT_CMD_GET_SDR_SIZE:
		id = AMC_PROXY_CMD_SENSOR_REQUEST_GET_SIZE;
		break;

	case GCQ_SUBMIT_CMD_GET_INLET_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_OUTLET_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_BOARD_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_FPGA_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_VCCINT_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_VCC1V2_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_12V_PEX_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_12V_AUX0_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_VCCINT_CURRENT:
	case GCQ_SUBMIT_CMD_GET_VCC1V2_CURRENT:
	case GCQ_SUBMIT_CMD_GET_12V_PEX_CURRENT:
	case GCQ_SUBMIT_CMD_GET_TOTAL_POWER:
		id = AMC_PROXY_CMD_SENSOR_REQUEST_GET_SINGLE_SDR;
		break;

	case GCQ_SUBMIT_CMD_GET_ALL_INST_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_VOL_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_CUR_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_PWR_SENSOR:
		id = AMC_PROXY_CMD_SENSOR_REQUEST_ALL_SDR;
		break;

	default:
		break;
	}

	return id;
}

/**
 * shared_mem_range_is_valid() - check a range read from the shared memory table.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @offset: offset from the payload base address.
 * @len: length of the range.
 *
 * Return: true if the whole range is mapped.
 */
static bool shared_mem_range_is_valid(struct amc_control_ctxt *amc_ctrl_ctxt, uint32_t offset, uint32_t len)
{
	return ((uint64_t)offset + len) <= amc_ctrl_ctxt->gcq_payload_len;
}

/**
 * shared_mem_table_is_valid() - check the shared memory table before it is used.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: true if all areas described by the table can be accessed.
 */
static bool shared_mem_table_is_valid(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	struct amc_shared_mem *mem = &amc_ctrl_ctxt->amc_shared_mem;
	uint32_t log_len = max_t(uint32_t, mem->log_msg.log_msg_buf_len,
				 AMC_LOG_MAX_RECS * sizeof(struct amc_msg_payload));

	return IS_ALIGNED(mem->ring_buf.ring_buf_off | mem->status.amc_status_off, sizeof(uint32_t)) &&
	       shared_mem_range_is_valid(amc_ctrl_ctxt, mem->ring_buf.ring_buf_off, mem->ring_buf.ring_buf_len) &&
	       shared_mem_range_is_valid(amc_ctrl_ctxt, mem->status.amc_status_off, sizeof(uint32_t)) &&
	       shared_mem_range_is_valid(amc_ctrl_ctxt, mem->log_msg.log_msg_buf_off, log_len) &&
	       shared_mem_range_is_valid(amc_ctrl_ctxt, mem->data.amc_data_end, 0) &&
	       (mem->data.amc_data_end > (uint64_t)mem->data.amc_data_start + AMC_DATA_ADDR_OFF);
}

/**
 * gcq_device_is_ready() - check that the sGCQ is ready.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Wait for gcq service is fully ready after a reset.
 *
 * Return: true if it is ready.
 */
static bool gcq_device_is_ready(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int i = 0;
	int retry = DEVICE_READY_RETRY_COUNT;
	int interval = DEVICE_READY_SLEEP_INTERVAL;
	uint8_t table[sizeof(struct amc_shared_mem)] = { 0 };

	if (!amc_ctrl_ctxt)
		return false;

	for (i = 0; i < retry; i++) {
		msleep(interval);
		memcpy_fromio(table,
			      amc_ctrl_ctxt->gcq_payload_base_virt_addr,
			      amc_ctrl_ctxt->base->shared_mem_len);
		if (ami_base_parse_shared_mem(amc_ctrl_ctxt->base, table, sizeof(table),
					      &amc_ctrl_ctxt->amc_shared_mem))
			return false;

		AMI_VDBG(amc_ctrl_ctxt,
			 "**** AMC Shared Memory virt_addr ****: %p",
			 amc_ctrl_ctxt->gcq_payload_base_virt_addr);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Magic number                                   : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.amc_magic_no);

		AMI_VDBG(amc_ctrl_ctxt,
			 "sGCQ server initiated gcq ring buffer offset   : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.ring_buf.ring_buf_off);

		AMI_VDBG(amc_ctrl_ctxt,
			 "sGCQ server initiated gcq ring buffer length   : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.ring_buf.ring_buf_len);

		AMI_VDBG(amc_ctrl_ctxt,
			 "AMC device status offset                       : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.status.amc_status_off);

		AMI_VDBG(amc_ctrl_ctxt,
			 "AMC device status length                       : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.status.amc_status_len);

		AMI_VDBG(amc_ctrl_ctxt,
			 "AMC device uuid offset                         : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.uuid.amc_uuid_off);

		AMI_VDBG(amc_ctrl_ctxt,
			 "AMC device uuid length                         : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.uuid.amc_uuid_len);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Debug log message current index                : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.log_msg.log_msg_index);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Debug log offset                               : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.log_msg.log_msg_buf_off);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Debug log length                               : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.log_msg.log_msg_buf_len);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Data buffer start offset                       : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.data.amc_data_start);

		AMI_VDBG(amc_ctrl_ctxt,
			 "Data buffer end offset                         : 0x%x",
			 amc_ctrl_ctxt->amc_shared_mem.data.amc_data_end);

		if (amc_ctrl_ctxt->amc_shared_mem.amc_magic_no == AMC_GCQ_MAGIC_NO) {
			uint32_t amc_status = 0;

			AMI_VDBG(amc_ctrl_ctxt, "AMC Magic Number found");

			if (!shared_mem_table_is_valid(amc_ctrl_ctxt)) {
				AMI_ERR(amc_ctrl_ctxt, "AMC shared memory table is not valid");
				continue;
			}

			/* Read the device status (amc_status_off from payload) */
			amc_status = ioread32(amc_ctrl_ctxt->gcq_payload_base_virt_addr +
					      amc_ctrl_ctxt->amc_shared_mem.status.amc_status_off);

			AMI_VDBG(amc_ctrl_ctxt, "Device status value : %x", amc_status);
			if (amc_status) {
				AMI_VDBG(amc_ctrl_ctxt,
					 "AMC sGCQ service ready after %d ms",
					 interval * i);
				return true;
			}
		}
	}

	AMI_ERR(amc_ctrl_ctxt,
		"AMC sGCQ service not ready after %d ms",
		interval * retry);

	return false;
}

/**
 * start_gcq_services() - start the service running.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Start service to allow incoming requests to be handled
 *
 * Return: None.
 */
static int start_gcq_services(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int ret = 0;
	bool dev_rdy = false;

	if (!amc_ctrl_ctxt)
		return -EINVAL;

	AMI_VDBG(amc_ctrl_ctxt, "Starting AMC services");

	/* Check if device is ready */
	dev_rdy = gcq_device_is_ready(amc_ctrl_ctxt);
	if (!dev_rdy) {
		AMI_ERR(amc_ctrl_ctxt, "Device not ready, reboot required!");
		ret = -ENODEV;
		goto fail;
	}

	amc_ctrl_ctxt->gcq_ring_buf_base_virt_addr =
		amc_ctrl_ctxt->gcq_payload_base_virt_addr +
		amc_ctrl_ctxt->amc_shared_mem.ring_buf.ring_buf_off;

	AMI_VDBG(amc_ctrl_ctxt,
		 "\t- sGCQ ring buffer virtual addr : 0x%p",
		 amc_ctrl_ctxt->gcq_ring_buf_base_virt_addr);

	/* Start receiving incoming commands */
	mutex_lock(&amc_ctrl_ctxt->lock);
	amc_ctrl_ctxt->gcq_halted = false;
	mutex_unlock(&amc_ctrl_ctxt->lock);

	AMI_VDBG(amc_ctrl_ctxt, "Successfully started AMC service");
	return SUCCESS;

fail:
	AMI_ERR(amc_ctrl_ctxt, "Failed to start AMC service");
	return ret;
}

/**
 * get_gcq_cid() - get the next CID (unique id).
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @id: Variable to store allocated ID.
 *
 * Return: 0 on success or negative error code
 */
static int get_gcq_cid(struct amc_control_ctxt *amc_ctrl_ctxt, uint16_t *id)
{
	int ret = 0;
	uint32_t cid_id = 0;
	static uint32_t next_cid_id = 0;

	/*
	 * An ID stays in use until the AMC has answered. Use all 16 bits, so that
	 * commands without an answer can't use them up.
	 */
	struct xa_limit limit = XA_LIMIT(1, MAX_COMMAND_IDS);  /* 0 means "no CID" */

	if (!amc_ctrl_ctxt || !id)
		return -EINVAL;

	/*
	 * Allocate the next free id, will use the first available
	 * after `next_cid_id`, wrapping around if necessary.
	 * If no values left -EBUSY will be returned.
	 */
	ret = xa_alloc_cyclic(&cid_xarray,
			      &cid_id,
			      amc_ctrl_ctxt,
			      limit,
			      &next_cid_id,
			      GFP_KERNEL);
	if (ret < 0)
		return ret;

	*id = cid_id;
	return 0;
}

/**
 * remove_gcq_cid() - free the CID (unique id).
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @id: the CID to remove
 *
 * Return: 0 on success or negative error code
 */
static int remove_gcq_cid(struct amc_control_ctxt *amc_ctrl_ctxt, uint16_t id)
{
	struct amc_control_ctxt *amc_ctrl_ctxt_returned = NULL;

	if (!amc_ctrl_ctxt)
		return -EINVAL;

	amc_ctrl_ctxt_returned = xa_erase(&cid_xarray, id);
	if (amc_ctrl_ctxt_returned != amc_ctrl_ctxt) {
		AMI_ERR(amc_ctrl_ctxt, "cid released context not as expected");
		return -EIO;
	}

	return 0;
}

/**
 * release_gcq_cmd() - release a command with its CID and shared memory page.
 * @amc_proxy_cmd: the command, not used by anybody else any more.
 *
 * Return: None.
 */
static void release_gcq_cmd(struct amc_proxy_cmd_struct *amc_proxy_cmd)
{
	if (amc_proxy_cmd->cmd_cid)
		remove_gcq_cid(amc_proxy_cmd->cmd_arg, amc_proxy_cmd->cmd_cid);

	if (amc_proxy_cmd->cmd_page) {
		WRITE_ONCE(amc_proxy_cmd->cmd_page->orphaned, false);
		up(&amc_proxy_cmd->cmd_page->sema);
	}

	/* Not for a heartbeat that could not be sent, the one before is still unanswered */
	if (amc_proxy_cmd->orphaned && (amc_proxy_cmd->cmd_opcode == AMC_CMD_ID_HEARTBEAT))
		WRITE_ONCE(((struct amc_control_ctxt *)amc_proxy_cmd->cmd_arg)->heartbeat_orphaned, false);

	kfree(amc_proxy_cmd);
}

/**
 * abandon_gcq_cmd() - stop waiting for a command.
 * @amc_proxy_cmd: the command.
 *
 * Return: true if the AMC may still work on the command, so it is an orphan now
 *   and must not be touched any more.
 */
static bool abandon_gcq_cmd(struct amc_proxy_cmd_struct *amc_proxy_cmd)
{
	bool orphaned = false;

	/* The page is still ours here; the release of the command clears this */
	if (amc_proxy_cmd->cmd_page)
		WRITE_ONCE(amc_proxy_cmd->cmd_page->orphaned, true);

	/* The same for the heartbeat, as there is only one at a time */
	if (amc_proxy_cmd->cmd_opcode == AMC_CMD_ID_HEARTBEAT)
		WRITE_ONCE(((struct amc_control_ctxt *)amc_proxy_cmd->cmd_arg)->heartbeat_orphaned, true);

	orphaned = amc_proxy_request_abort(amc_proxy_cmd);

	/* It was answered just now */
	if (!orphaned && (amc_proxy_cmd->cmd_opcode == AMC_CMD_ID_HEARTBEAT))
		WRITE_ONCE(((struct amc_control_ctxt *)amc_proxy_cmd->cmd_arg)->heartbeat_orphaned, false);

	return orphaned;
}

/**
 * amc_proxy_callback() - the event callback.
 * @proxy_id: the associated proxy id.
 * @event_id: the event that cause the callback to be invoked.
 * @arg: void ptr containing the proxy command used to raise request.
 *
 * Return: errno or success code.
 */
static int amc_proxy_callback(uint8_t proxy_id, uint8_t event_id, void*arg)
{
	struct amc_proxy_cmd_struct *amc_proxy_cmd = NULL;
	struct completion *req_complete = NULL;
	int ret = 0;

	if (!arg)
		return -EINVAL;

	amc_proxy_cmd = (struct amc_proxy_cmd_struct*)arg;

	if (amc_proxy_cmd->cmd_opcode == AMC_CMD_ID_HEARTBEAT)
		req_complete = &amc_proxy_cmd->cmd_complete_heartbeat;
	else
		req_complete = &amc_proxy_cmd->cmd_complete;

	switch (event_id) {
	case AMC_PROXY_EVENT_RESPONSE_COMPLETE:
		/* The AMC is done with the command - if nobody waits for it, release it here */
		if (amc_proxy_cmd->orphaned) {
			release_gcq_cmd(amc_proxy_cmd);
			break;
		}

		/* Signal condvar to unblock & fetch the response */
		complete(req_complete);
		break;

	case AMC_PROXY_EVENT_RESPONSE_TIMEOUT:
		/* Signal condvar to unblock & fetch the failed response */
		amc_proxy_cmd->timed_out = true;
		complete(req_complete);
		break;

	default:
		/* Unknown response */
		ret = -EIO;
		break;
	}

	return ret;
}

/**
 * get_gcq_log_page_addr() - get the log page address.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: errno or success code.
 */
static uint32_t get_gcq_log_page_addr(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (!amc_ctrl_ctxt)
		return 0;

	return amc_ctrl_ctxt->amc_shared_mem.data.amc_data_start + AMC_LOG_ADDR_OFF;
}

/**
 * acquire_shared_page() - wait until a page of the shared memory is free.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @page: the page.
 *
 * As long as somebody waits for the command which uses the page, it ends by
 * itself, if only by its own timeout. An orphan may never end, so don't wait for
 * long then.
 *
 * Return: 0 or negative error code.
 */
static int acquire_shared_page(struct amc_control_ctxt *amc_ctrl_ctxt, struct gcq_shared_page *page)
{
	unsigned long end = jiffies + SHARED_PAGE_TIMEOUT;

	/* In steps, because down_timeout() can't be interrupted */
	while (down_timeout(&page->sema, SHARED_PAGE_POLL)) {
		if (signal_pending(current))
			return -EINTR;

		if (!READ_ONCE(page->orphaned)) {
			end = jiffies + SHARED_PAGE_TIMEOUT;
		} else if (time_after(jiffies, end)) {
			AMI_ERR(amc_ctrl_ctxt,
				"Shared memory is still used by an earlier command the AMC has not answered");
			return -EBUSY;
		}
	}

	return SUCCESS;
}

/**
 * acquire_gcq_log_page_sema() - acquire the log page semaphore.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @addr: the log page address.
 * @len: the log page length.
 *
 * Return: errno or success code.
 */
static int acquire_gcq_log_page_sema(struct amc_control_ctxt *amc_ctrl_ctxt, uint32_t *addr, uint32_t *len)
{
	int ret = SUCCESS;

	if (!amc_ctrl_ctxt || !addr || !len)
		return -EINVAL;

	ret = acquire_shared_page(amc_ctrl_ctxt, &amc_ctrl_ctxt->gcq_log_page);
	if (ret)
		return ret;

	*addr = get_gcq_log_page_addr(amc_ctrl_ctxt);
	*len = AMC_LOG_PAGE_SIZE;

	return SUCCESS;
}

/**
 * amc_shared_mem_size() - Get the size of AMC shared memory.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * The AMC sets the end offset to the first byte behind the data.
 *
 * Return: Shared memory size or 0.
 */
static inline size_t amc_shared_mem_size(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (amc_ctrl_ctxt)
		return amc_ctrl_ctxt->amc_shared_mem.data.amc_data_end -
		       amc_ctrl_ctxt->amc_shared_mem.data.amc_data_start;

	return 0;
}

/**
 * shm_size_log_page() - Get the total AMC log page size.
 *
 * Return: Total size (page size * pages).
 */
static inline size_t shm_size_log_page(void)
{
	return AMC_LOG_PAGE_SIZE * AMC_LOG_PAGE_NUM;
}

/**
 * shm_size_data() - Get the size of AMC shared data memory.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: Data size or 0.
 */
static inline size_t shm_size_data(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (amc_ctrl_ctxt)
		return amc_shared_mem_size(amc_ctrl_ctxt) - shm_size_log_page();

	return 0;
}

/**
 * shm_addr_data() - Get the offset of AMC shared data.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: Offset or 0.
 */
static inline u32 shm_addr_data(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (amc_ctrl_ctxt)
		return amc_ctrl_ctxt->amc_shared_mem.data.amc_data_start + AMC_DATA_ADDR_OFF;

	return 0;
}

/**
 * acquire_gcq_data() - Request access to AMC shared data memory.
 * @amc_ctrl_ctxt: AMC struct instance.
 * @addr: Pointer to variable which will hold address of memory.
 * @len: Pointer to variable which will hold length of memory region.
 *
 * Return: 0 or negative error code.
 */
static int acquire_gcq_data(struct amc_control_ctxt *amc_ctrl_ctxt, u32 *addr, u32 *len)
{
	int ret = SUCCESS;

	if (!amc_ctrl_ctxt || !addr || !len)
		return -EINVAL;

	ret = acquire_shared_page(amc_ctrl_ctxt, &amc_ctrl_ctxt->gcq_data_page);
	if (ret)
		return ret;

	*addr = shm_addr_data(amc_ctrl_ctxt);
	*len = shm_size_data(amc_ctrl_ctxt);

	return SUCCESS;
}

/**
 * gcq_payload_in_range() - check that a payload is inside the shared data memory.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @offset: the offset, relative to the start of the shared memory.
 * @len: the length.
 *
 * Return: true if the whole payload is inside.
 */
static bool gcq_payload_in_range(struct amc_control_ctxt *amc_ctrl_ctxt, uint32_t offset, size_t len)
{
	struct amc_data *data = &amc_ctrl_ctxt->amc_shared_mem.data;

	return (offset >= data->amc_data_start) &&
	       (offset <= data->amc_data_end) &&
	       (len <= data->amc_data_end - offset);
}

/**
 * memcpy_gcq_payload_from_device() - copy data from shared memory.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @offset: the offset.
 * @dst: the destination address.
 * @len: the length.
 *
 * Return: 0 or negative error code.
 */
static int memcpy_gcq_payload_from_device(struct amc_control_ctxt	*amc_ctrl_ctxt,
					  uint32_t			offset,
					  void				*dst,
					  size_t			len)
{
	if (!amc_ctrl_ctxt || !dst)
		return -EINVAL;

	if (!gcq_payload_in_range(amc_ctrl_ctxt, offset, len)) {
		AMI_ERR(amc_ctrl_ctxt, "Shared memory read access outside of range");
		return -EMSGSIZE;
	}

	memcpy_fromio(dst,
		      (void __iomem *)(amc_ctrl_ctxt->gcq_payload_base_virt_addr + offset),
		      len);

	return SUCCESS;
}

/**
 * memcpy_gcq_payload_to_device() - copy data to shared memory.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @offset: the offset.
 * @data: the data pointer.
 * @len: the length.
 *
 * Return: 0 or negative error code.
 */
static int memcpy_gcq_payload_to_device(struct amc_control_ctxt	*amc_ctrl_ctxt,
					uint32_t			offset,
					const void			*data,
					size_t				len)
{
	if (!amc_ctrl_ctxt || !data)
		return -EINVAL;

	if (!gcq_payload_in_range(amc_ctrl_ctxt, offset, len)) {
		AMI_ERR(amc_ctrl_ctxt, "Shared memory write access outside of range");
		return -EMSGSIZE;
	}

	memcpy_toio(
		(void __iomem *)(amc_ctrl_ctxt->gcq_payload_base_virt_addr + offset),
		data,
		len
	);

	return SUCCESS;
}

/**
 * get_gcq_version() - get the sGCQ version.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @data_buf: the offset.
 *
 * Return: the errno code.
 */
static int get_gcq_version(struct amc_control_ctxt *amc_ctrl_ctxt, char *data_buf)
{
	int ret = SUCCESS;

	if (!amc_ctrl_ctxt || !data_buf)
		return -EINVAL;

	ret = submit_gcq_command(amc_ctrl_ctxt,
				 GCQ_SUBMIT_CMD_GET_GCQ_VERSION,
				 GCQ_CMD_FLAG_NONE,
				 data_buf,
				 0);

	if (ret) {
		AMI_ERR(amc_ctrl_ctxt, "Failed to get the sGCQ version");
	}
	return ret;
}

/**
 * check_gcq_supported_version() - check if the sGCQ version is valid.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @major: the sGCQ major version number
 * @minor: the sGCQ minor version number
 *
 * Return: the errno code.
 */
static int check_gcq_supported_version(struct amc_control_ctxt	*amc_ctrl_ctxt,
				       const uint16_t		major,
				       const uint16_t		minor)
{
	const struct ami_base *base = NULL;

	if (!amc_ctrl_ctxt)
		return -EINVAL;

	base = amc_ctrl_ctxt->base;
	if ((base->gcq_major == major) && (base->gcq_minor == minor)) {
		AMI_INFO(amc_ctrl_ctxt, "sGCQ Supported Version: %d.%d", major, minor);
		return SUCCESS;
	}

	AMI_ERR(amc_ctrl_ctxt,
		"Unsupported sGCQ Version (expected %d.%d for the %s base design but got %d.%d)",
		base->gcq_major,
		base->gcq_minor,
		base->name,
		major,
		minor);
	return -ENOTSUPP;
}

/**
 * check_amc_supported_version() - check if the AMC version is valid.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @major: the AMC major version number
 * @minor: the AMC minor version number
 *
 * This check is only used to inform the user of a potential incompatibility.
 * The driver will carry on even if this check fails.
 *
 * Return: the errno code.
 */
static int check_amc_supported_version(struct amc_control_ctxt	*amc_ctrl_ctxt,
				       const uint16_t		major,
				       const uint16_t		minor)
{
	if (!amc_ctrl_ctxt)
		return -EINVAL;

	if (ami_base_amc_is_supported(amc_ctrl_ctxt->base, major, minor)) {
		AMI_INFO(amc_ctrl_ctxt, "AMC Supported Version : %d.%d", major, minor);
		return SUCCESS;
	}

	AMI_WARN(
		amc_ctrl_ctxt,
		"Potentially incompatible AMC version detected (expected %d.%d but got %d.%d)",
		amc_ctrl_ctxt->base->amc_major,
		amc_ctrl_ctxt->base->amc_minor,
		major,
		minor
	);
	return -ENOTSUPP;
}

/**
 * get_cmd_command_id() - map the request command.
 * @cmd_req: the request.
 *
 * Return: the mapped id.
 */
static enum amc_cmd_id get_cmd_command_id(enum gcq_submit_cmd_req cmd_req)
{
	enum amc_cmd_id id = AMC_CMD_ID_UNKNOWN;

	switch (cmd_req) {
		case GCQ_SUBMIT_CMD_DOWNLOAD_PDI:
			id = AMC_CMD_ID_DOWNLOAD_PDI;
			break;

		case GCQ_SUBMIT_CMD_GET_GCQ_VERSION:
			id = AMC_CMD_ID_IDENTIFY;
			break;

		case GCQ_SUBMIT_CMD_GET_SDR:
		case GCQ_SUBMIT_CMD_GET_SDR_SIZE:
			id = AMC_CMD_ID_SENSOR;
			break;

		case GCQ_SUBMIT_CMD_DEVICE_BOOT:
			id = AMC_CMD_ID_DEVICE_BOOT;
			break;

		case GCQ_SUBMIT_CMD_COPY_PARTITION:
			id = AMC_CMD_ID_COPY_PARTITION;
			break;

		case GCQ_SUBMIT_CMD_SET_FPT_PARTITION:
			id = AMC_CMD_ID_SET_FPT_PARTITION;
			break;

		case GCQ_SUBMIT_CMD_GET_INLET_TEMP_SENSOR:
		case GCQ_SUBMIT_CMD_GET_OUTLET_TEMP_SENSOR:
		case GCQ_SUBMIT_CMD_GET_BOARD_TEMP_SENSOR:
		case GCQ_SUBMIT_CMD_GET_FPGA_TEMP_SENSOR:
		case GCQ_SUBMIT_CMD_GET_ALL_INST_TEMP_SENSOR:
		case GCQ_SUBMIT_CMD_GET_VCCINT_VOLTAGE:
		case GCQ_SUBMIT_CMD_GET_VCC1V2_VOLTAGE:
		case GCQ_SUBMIT_CMD_GET_12V_PEX_VOLTAGE:
		case GCQ_SUBMIT_CMD_GET_12V_AUX0_VOLTAGE:
		case GCQ_SUBMIT_CMD_GET_VCCINT_CURRENT:
		case GCQ_SUBMIT_CMD_GET_VCC1V2_CURRENT:
		case GCQ_SUBMIT_CMD_GET_12V_PEX_CURRENT:
		case GCQ_SUBMIT_CMD_GET_TOTAL_POWER:
		case GCQ_SUBMIT_CMD_GET_ALL_INST_VOL_SENSOR:
		case GCQ_SUBMIT_CMD_GET_ALL_INST_CUR_SENSOR:
		case GCQ_SUBMIT_CMD_GET_ALL_INST_PWR_SENSOR:
			id = AMC_CMD_ID_SENSOR;
			break;

		case GCQ_SUBMIT_CMD_GET_HEARTBEAT:
			id = AMC_CMD_ID_HEARTBEAT;
			break;

		case GCQ_SUBMIT_CMD_EEPROM_READ_WRITE:
			id = AMC_CMD_ID_EEPROM_READ_WRITE;
			break;

		case GCQ_SUBMIT_CMD_MODULE_READ_WRITE:
			id = AMC_CMD_ID_MODULE_READ_WRITE;
			break;

		case GCQ_SUBMIT_CMD_DEBUG_VERBOSITY:
			id = AMC_CMD_ID_DEBUG_VERBOSITY;
			break;

		default:
			id = AMC_CMD_ID_UNKNOWN;
			break;
	}

	return id;
}

/**
 * request_amc_bar() - request a BAR, unless this context already has it.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @pf_dev: the physical function.
 * @bar_num: the BAR.
 *
 * Return: the errno.
 */
static int request_amc_bar(struct amc_control_ctxt	*amc_ctrl_ctxt,
			   struct pf_dev_struct		*pf_dev,
			   uint8_t			bar_num)
{
	if (test_bit(bar_num, &amc_ctrl_ctxt->bars_requested))
		return SUCCESS;

	if (pf_dev->pcie_config->header->bar[bar_num].requested)
		return -EINVAL;

	if (pci_request_region(amc_ctrl_ctxt->pcie_dev, bar_num, PCIE_BAR_NAME[bar_num])) {
		AMI_ERR(amc_ctrl_ctxt, "Could not request %s region (BASE)",
			PCIE_BAR_NAME[bar_num]);
		return -EIO;
	}

	pf_dev->pcie_config->header->bar[bar_num].requested = true;
	__set_bit(bar_num, &amc_ctrl_ctxt->bars_requested);
	return SUCCESS;
}

/**
 * map_amc_endpoints() - map the IP based on the endpoint.
 * @dev: the device.
 * @amc_ctrl_ctxt: AMC data struct instance.
 * @ep_gcq: The mgmt endpoint info.
 * @ep_gcq_payload: The payload endpoint info, if the card has a separate one.
 *
 * Return: the errno.
 */
static int map_amc_endpoints(struct pci_dev		*dev,
				struct amc_control_ctxt	*amc_ctrl_ctxt,
				endpoint_info_struct	ep_gcq,
				endpoint_info_struct	ep_gcq_payload)
{
	int ret = 0;
	uint64_t mapped_len = 0;
	struct pf_dev_struct *pf_dev = NULL;

	if (!amc_ctrl_ctxt || !dev)
		return -EINVAL;

	AMI_VDBG(amc_ctrl_ctxt, "Mapping sGCQ endpoints");

	pf_dev = dev_get_drvdata(&dev->dev);

	if (!pf_dev) {
		ret = -EINVAL;
		goto fail;
	}

	ret = request_amc_bar(amc_ctrl_ctxt, pf_dev, ep_gcq.bar_num);
	if (ret)
		goto fail;

	/* Map the sGCQ Region */
	amc_ctrl_ctxt->gcq_base_virt_addr = pci_iomap_range(amc_ctrl_ctxt->pcie_dev,
									ep_gcq.bar_num,
									ep_gcq.start_addr,
									ep_gcq.bar_len);

	if (!(amc_ctrl_ctxt->gcq_base_virt_addr)) {
		AMI_ERR(amc_ctrl_ctxt, "Could not map sGCQ into virtual memory");
		ret = -EIO;
		goto fail;
	}

	AMI_VDBG(amc_ctrl_ctxt, "Successfully mapped sGCQ");
	AMI_VDBG(amc_ctrl_ctxt,
		 "\t- gcq_start_phy          : 0x%llx",
		 ep_gcq.start_addr);
	AMI_VDBG(amc_ctrl_ctxt,
		 "\t- gcq_len                : 0x%llx",
		 ep_gcq.bar_len);
	AMI_VDBG(amc_ctrl_ctxt,
		 "\t- gcq_bar_num            : 0x%x",
		 ep_gcq.bar_num);
	AMI_VDBG(amc_ctrl_ctxt,
		 "\t- sGCQ virtual addr      : 0x%p",
		 amc_ctrl_ctxt->gcq_base_virt_addr);

	if (ep_gcq_payload.found) {
		ret = request_amc_bar(amc_ctrl_ctxt, pf_dev, ep_gcq_payload.bar_num);
		if (ret)
			goto fail;

		amc_ctrl_ctxt->gcq_payload_base_virt_addr =
			pci_iomap_range(amc_ctrl_ctxt->pcie_dev,
					ep_gcq_payload.bar_num,
					ep_gcq_payload.start_addr,
					ep_gcq_payload.bar_len);
		if (!amc_ctrl_ctxt->gcq_payload_base_virt_addr) {
			AMI_ERR(amc_ctrl_ctxt, "Could not map sGCQ payload into virtual memory");
			ret = -EIO;
			goto fail;
		}

		/* read_vsec() has checked that it is inside the BAR */
		amc_ctrl_ctxt->gcq_payload_len = ep_gcq_payload.bar_len;
		AMI_VDBG(amc_ctrl_ctxt, "Successfully mapped sGCQ endpoints");
		return SUCCESS;
	}

	/* Map the Ring Buffer base address */
	amc_ctrl_ctxt->gcq_payload_base_virt_addr =
		amc_ctrl_ctxt->gcq_base_virt_addr + XILINX_SGCQ_SIZE_BYTES;

	/* pci_iomap_range() maps less if the BAR is smaller */
	mapped_len = min_t(uint64_t, ep_gcq.bar_len,
			   pci_resource_len(dev, ep_gcq.bar_num) - ep_gcq.start_addr);
	if (mapped_len > XILINX_SGCQ_SIZE_BYTES)
		amc_ctrl_ctxt->gcq_payload_len = mapped_len - XILINX_SGCQ_SIZE_BYTES;

	AMI_VDBG(amc_ctrl_ctxt, "Successfully mapped sGCQ endpoints");
	return SUCCESS;

fail:
	AMI_ERR(amc_ctrl_ctxt, "Failed to map sGCQ endpoints");
	return ret;
}

/**
 * unmap_pci_io() - unmap the PCI IO.
 * @dev: the device.
 * @virt_addr: the virtual address.
 *
 * Return: None.
 */
static void unmap_pci_io(struct pci_dev *dev, void __iomem **virt_addr)
{
	if (dev && virt_addr && *virt_addr) {
		pci_iounmap(dev, *virt_addr);
		*virt_addr = NULL;
	}
}

/**
 * release_amc() - free resources.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: None.
 */
static void release_amc(struct amc_control_ctxt **amc_ctrl_ctxt)
{
	if (amc_ctrl_ctxt && *amc_ctrl_ctxt) {
		kfree(*amc_ctrl_ctxt);
		*amc_ctrl_ctxt = NULL;
	}
}

/**
 * thread_sleep() - sleep in a kernel thread.
 * @msecs: how long.
 *
 * kthread_stop() ends the sleep, msleep_interruptible() would go on.
 */
static void thread_sleep(unsigned int msecs)
{
	set_current_state(TASK_INTERRUPTIBLE);
	if (!kthread_should_stop())
		schedule_timeout(msecs_to_jiffies(msecs));
	__set_current_state(TASK_RUNNING);
}

/**
 * heartbeat_health_thread() - the heartbeat health thread
 *
 * @data: the data pointer to the amc control context
 *
 * Periodically send out the heartbeat message
 *
 * Return: the errno return code if thread exits
 */
static int heartbeat_health_thread(void *data)
{
	struct amc_control_ctxt *amc_ctxt = NULL;
	uint8_t request_id = 0;
	uint8_t response_id = 0;
	int ret = 0;
	int fail_count = 0;
	int skipped = 0;
	bool fatal_event_raised = false;

	if (!data) {
		PR_ERR("Heartbeat health thread null data arg");
		/*
		 * Set the failure count to the threshold but do not set
		 * `fatal_event_raised` yet so we can trigger the callback.
		 */
		fail_count = HEARTBEAT_FAIL_THRESHOLD;
	} else {
		amc_ctxt = (struct amc_control_ctxt *)data;
	}

	while (1) {
		if (fatal_event_raised) {
			/*
			 * The AMC may only have been busy, so check now and then if it is back.
			 * It answers all old heartbeats first, so don't pile them up.
			 */
			if (amc_ctxt && (++skipped >= HEARTBEAT_RETRY_INTERVALS) &&
				(!READ_ONCE(amc_ctxt->heartbeat_orphaned) ||
				(skipped >= HEARTBEAT_GIVE_UP_INTERVALS))) {
				skipped = 0;
				ret = submit_gcq_command(amc_ctxt,
							 GCQ_SUBMIT_CMD_GET_HEARTBEAT,
							 request_id,
							 &response_id,
							 sizeof(response_id));
				if (!ret && (response_id == request_id)) {
					if (amc_ctxt->event_cb) {
						amc_ctxt->event_cb(
							AMC_EVENT_ID_HEARTBEAT_RECOVERED,
							amc_ctxt->event_cb_data
						);
					}
					/* The AMC lost all older ones or has answered them */
					WRITE_ONCE(amc_ctxt->heartbeat_orphaned, false);
					fail_count = 0;
					fatal_event_raised = false;
				}
				request_id += 1;
			}
		} else if (fail_count < HEARTBEAT_FAIL_THRESHOLD) {
			ret = submit_gcq_command(amc_ctxt,
						 GCQ_SUBMIT_CMD_GET_HEARTBEAT,
						 request_id,
						 &response_id,
						 sizeof(response_id));
			if (ret) {
				PR_ERR("Failed to get the heartbeat msg!");
				if (amc_ctxt->event_cb) {
					amc_ctxt->event_cb(
						AMC_EVENT_ID_HEARTBEAT_EXPIRED,
						amc_ctxt->event_cb_data
					);
				}
				fail_count++;
			} else if (response_id != request_id) {
				PR_ERR("Heartbeat validation failed!");
				if (amc_ctxt->event_cb) {
					amc_ctxt->event_cb(
						AMC_EVENT_ID_HEARTBEAT_VALIDATION,
						amc_ctxt->event_cb_data
					);
				}
				fail_count++;
			} else {
				/* Reset fail count */
				fail_count = 0;
			}

			/* Increment or rollover counter */
			request_id += 1;
		} else {
			PR_ERR("Heartbeat fail count above threshold! Raising fatal event...");
			if (amc_ctxt && amc_ctxt->event_cb) {
				amc_ctxt->event_cb(
					AMC_EVENT_ID_HEARTBEAT_FATAL,
					amc_ctxt->event_cb_data
				);
			}
			skipped = 0;
			fatal_event_raised = true;
		}

		thread_sleep(HEARTBEAT_REQUEST_INTERVAL);

		/* only exit from the thread is within the unset_amc context */
		if (kthread_should_stop())
			break;
	}
	return 0;
}

/**
 * logging_thread() - the AMC logging thread
 * @data: the data pointer to the amc control context
 *
 * Periodically checks for incoming AMC logs and prints them to dmesg
 *
 * Return: 0 if the thread exits
 */
static int logging_thread(void *data)
{
	struct amc_control_ctxt *amc_ctxt = NULL;
	bool logging_failed = false;
	uintptr_t log_buffer_addr = 0;
	uintptr_t msg_idx_addr = 0;
	uint32_t log_idx = 0;

	if (!data) {
		PR_ERR("AMC Logging thread null data arg");
		logging_failed = true;
	} else {
		amc_ctxt = (struct amc_control_ctxt *)data;

		/* Flush stale logs */
		log_buffer_addr = (uintptr_t)amc_ctxt->gcq_payload_base_virt_addr +
				  amc_ctxt->amc_shared_mem.log_msg.log_msg_buf_off;

		memset_io((void __iomem *)log_buffer_addr, 0x0, amc_ctxt->amc_shared_mem.log_msg.log_msg_buf_len);

		msg_idx_addr = (uintptr_t)amc_ctxt->gcq_payload_base_virt_addr +
			       amc_ctxt->base->log_index_offset;

		/* The index belongs to the AMC, so only read it and start from there */
		log_idx = ioread32((void __iomem *)msg_idx_addr);
		amc_ctxt->last_printed_msg_index = (log_idx < AMC_LOG_MAX_RECS) ? log_idx : 0;
	}

	while (1) {
		if (logging_failed == false) {
			dump_amc_log(amc_ctxt);
		}
		thread_sleep(LOGGING_SLEEP_INTERVAL);

		/* only exit from the thread is within the unset_amc context */
		if (kthread_should_stop())
			break;
	}
	return 0;
}


/*****************************************************************************/
/* Public functions                                                          */
/*****************************************************************************/

/*
 * Get the SID (repo type).
 */
int get_sid(int cmd_req, int flags)
{
	enum amc_proxy_cmd_sensor_repo id = AMC_PROXY_CMD_SENSOR_REPO_UNKNOWN;

	switch (cmd_req) {
	case GCQ_SUBMIT_CMD_GET_SDR:
	case GCQ_SUBMIT_CMD_GET_SDR_SIZE:
		if (flags & GCQ_CMD_FLAG_REPO_TYPE_TEMP)
			id = AMC_PROXY_CMD_SENSOR_REPO_TEMP;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_CURRENT)
			id = AMC_PROXY_CMD_SENSOR_REPO_CURRENT;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_POWER)
			id = AMC_PROXY_CMD_SENSOR_REPO_POWER;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_TOTAL_POWER)
			id = AMC_PROXY_CMD_SENSOR_REPO_TOTAL_POWER;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_VOLTAGE)
			id = AMC_PROXY_CMD_SENSOR_REPO_VOLTAGE;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_BD_INFO)
			id = AMC_PROXY_CMD_SENSOR_REPO_BDINFO;
		else if (flags & GCQ_CMD_FLAG_REPO_TYPE_FPT)
			id = AMC_PROXY_CMD_SENSOR_REPO_FPT;
		else
			id = AMC_PROXY_CMD_SENSOR_REPO_UNKNOWN;
		break;

	case GCQ_SUBMIT_CMD_GET_INLET_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_OUTLET_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_BOARD_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_FPGA_TEMP_SENSOR:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_TEMP_SENSOR:
		id = AMC_PROXY_CMD_SENSOR_REPO_TEMP;
		break;

	case GCQ_SUBMIT_CMD_GET_VCCINT_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_VCC1V2_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_12V_PEX_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_12V_AUX0_VOLTAGE:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_VOL_SENSOR:
		id = AMC_PROXY_CMD_SENSOR_REPO_VOLTAGE;
		break;

	case GCQ_SUBMIT_CMD_GET_VCCINT_CURRENT:
	case GCQ_SUBMIT_CMD_GET_VCC1V2_CURRENT:
	case GCQ_SUBMIT_CMD_GET_12V_PEX_CURRENT:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_CUR_SENSOR:
		id = AMC_PROXY_CMD_SENSOR_REPO_CURRENT;
		break;

	case GCQ_SUBMIT_CMD_GET_TOTAL_POWER:
	case GCQ_SUBMIT_CMD_GET_ALL_INST_PWR_SENSOR:
		id = (SDR_TYPE_TOTAL_POWER == SDR_POWER_TYPE) ?
		     (AMC_PROXY_CMD_SENSOR_REPO_TOTAL_POWER) : (AMC_PROXY_CMD_SENSOR_REPO_POWER);
		break;

	default:
		break;
	}

	return id;
}

/*
 * Get the repo ID.
 */
int get_rid(int repo_type)
{
	enum amc_proxy_cmd_sensor_repo id = AMC_PROXY_CMD_SENSOR_REPO_UNKNOWN;

	switch (repo_type) {
	case AMC_CL_SENSOR_GET_SIZE:
		id = AMC_PROXY_CMD_SENSOR_REPO_GET_SIZE;
		break;

	case AMC_CL_SENSOR_BOARD_INFO:
		id = AMC_PROXY_CMD_SENSOR_REPO_BDINFO;
		break;

	case AMC_CL_SENSOR_TEMPERATURE:
		id = AMC_PROXY_CMD_SENSOR_REPO_TEMP;
		break;

	case AMC_CL_SENSOR_VOLTAGE:
		id = AMC_PROXY_CMD_SENSOR_REPO_VOLTAGE;
		break;

	case AMC_CL_SENSOR_CURRENT:
		id = AMC_PROXY_CMD_SENSOR_REPO_CURRENT;
		break;

	case AMC_CL_SENSOR_POWER:
		id = AMC_PROXY_CMD_SENSOR_REPO_POWER;
		break;

	case AMC_CL_SENSOR_TOTAL_POWER:
		id = AMC_PROXY_CMD_SENSOR_REPO_TOTAL_POWER;
		break;

	default:
		break;
	}

	return id;
}

/*
 * Top level function to submit a request and wait on response
 */
int submit_gcq_command(struct amc_control_ctxt	*amc_ctrl_ctxt,
		       enum gcq_submit_cmd_req	cmd_req,
		       uint32_t			flags,
		       uint8_t			*data_buf,
		       uint32_t			data_size)
{
	int ret = SUCCESS;
	enum amc_cmd_id cmd_id = AMC_CMD_ID_UNKNOWN;
	bool orphaned = false;
	uint32_t length = 0;
	enum amc_proxy_cmd_sensor_repo sid = AMC_PROXY_CMD_SENSOR_REPO_UNKNOWN;
	enum amc_proxy_cmd_sensor_request aid = AMC_PROXY_CMD_SENSOR_REQUEST_UNKNOWN;
	int sensor_id = 0;
	struct amc_proxy_cmd_struct *amc_proxy_cmd = NULL;
	uint32_t payload_size = 0;
	uint64_t payload_address = 0;
	uint16_t cid = 0;
	struct completion *req_complete = NULL;

	/* data_buf is required only for some commands */
	if (!amc_ctrl_ctxt)
		return -EINVAL;


	/* The heartbeat is still allowed, to find out if the AMC is back */
	if (amc_ctrl_ctxt->gcq_halted && (cmd_req != GCQ_SUBMIT_CMD_GET_HEARTBEAT)) {
		AMI_ERR(amc_ctrl_ctxt, "Service is halted");
		ret = -EIO;
		goto done;
	}

	cmd_id = get_cmd_command_id(cmd_req);
	if (cmd_id == AMC_CMD_ID_UNKNOWN) {
		AMI_ERR(amc_ctrl_ctxt, "Unable to allocate command id");
		ret = -EIO;
		goto done;
	}

	if (cmd_id != AMC_CMD_ID_HEARTBEAT)
		AMI_DBG(amc_ctrl_ctxt, "Submitting command [%d] with resp len %d", cmd_id, data_size);

	switch (cmd_id) {
		/* data_buf required */
		case AMC_CMD_ID_DOWNLOAD_PDI:
		case AMC_CMD_ID_IDENTIFY:
		case AMC_CMD_ID_SENSOR:
		case AMC_CMD_ID_HEARTBEAT:
		case AMC_CMD_ID_EEPROM_READ_WRITE:
		case AMC_CMD_ID_MODULE_READ_WRITE:
			if (!data_buf) {
				ret = -EINVAL;
				goto done;
			}
			break;

		/* data_buf not required, data_size required */
		case AMC_CMD_ID_COPY_PARTITION:
			if (!data_size) {
				ret = -EINVAL;
				goto done;
			}
			break;

		case AMC_CMD_ID_SET_FPT_PARTITION:
			if (!data_buf) {
				AMI_ERR(amc_ctrl_ctxt, "Invalid FPT partition data");
				ret = -EINVAL;
				goto done;
			}
			break;

		/* data_buf not required */
		case AMC_CMD_ID_DEVICE_BOOT:
		case AMC_CMD_ID_DEBUG_VERBOSITY:
			break;

		default:
			AMI_ERR(amc_ctrl_ctxt, ",command id %d not supported", cmd_id);
			ret = -EIO;
			goto done;
	}

	amc_proxy_cmd = kzalloc(sizeof(struct amc_proxy_cmd_struct), GFP_KERNEL);
	if (!amc_proxy_cmd) {
		AMI_ERR(amc_ctrl_ctxt, "Failed to allocate kernel memory for amc_proxy_cmd");
		ret = -ENOMEM;
		goto done;
	}
	amc_proxy_cmd->cmd_arg = amc_ctrl_ctxt;
	amc_proxy_cmd->cmd_quiet = amc_ctrl_ctxt->gcq_halted;

	/* Payload formation */
	switch (cmd_id) {
		case AMC_CMD_ID_IDENTIFY:
			break; /* No Payload */

		case AMC_CMD_ID_DEVICE_BOOT:
			break; /* No Payload */

		case AMC_CMD_ID_HEARTBEAT:
			break; /* No Payload */

		case AMC_CMD_ID_DEBUG_VERBOSITY:
			break; /* No Payload */

		case AMC_CMD_ID_COPY_PARTITION:
			/*
			* For COPY_PARTITION we allocate max memory - it will be populated
			* by AMC and used by AMC only. This gets released again by AMI
			* when the command is complete/aborted. The AMC does not copy
			* through this memory but through its PDI buffer, at the same
			* offset. It compares the size of the source partition with the
			* size we pass in, so pass in what is left of that buffer and
			* not `data_size`. An AMC without such a buffer does copy
			* through this memory and gets the size of the partition.
			*/
			ret = acquire_gcq_data(amc_ctrl_ctxt, (uint32_t *)&(payload_address), &length);
			if (ret)
				goto done;

			amc_proxy_cmd->cmd_page = &amc_ctrl_ctxt->gcq_data_page;
			if (amc_ctrl_ctxt->base->pdi_buffer_bytes) {
				payload_size = amc_ctrl_ctxt->base->pdi_buffer_bytes -
					(uint32_t)payload_address;
			} else if (data_size <= length) {
				payload_size = data_size;
			} else {
				AMI_ERR(amc_ctrl_ctxt,
					"Partition size is %d but allocated length is %d",
					data_size,
					length);
				ret = -EMSGSIZE;
				goto done;
			}

			AMI_VDBG(amc_ctrl_ctxt,
				"Copy partition max data size = %d, actual size = %d",
				payload_size,
				data_size);
			break;

		case AMC_CMD_ID_DOWNLOAD_PDI:
			ret = acquire_gcq_data(amc_ctrl_ctxt,
				(uint32_t *)&(payload_address),
				&length);
			if (ret)
				goto done;

			amc_proxy_cmd->cmd_page = &amc_ctrl_ctxt->gcq_data_page;
			payload_size = data_size;

			AMI_VDBG(amc_ctrl_ctxt,
				"Payload size = %d, page length = %d",
				payload_size,
				length);
			if (length < payload_size) {
				AMI_ERR(amc_ctrl_ctxt,
					"Data request length is %d but allocated length is %d",
					payload_size,
					length);
				ret = -EMSGSIZE;
				goto done;
			}

			/* Copy payload data to address */
			ret = memcpy_gcq_payload_to_device(amc_ctrl_ctxt,
							payload_address,
							data_buf,
							payload_size);
			if (ret)
				goto done;
			break;

		case AMC_CMD_ID_SENSOR:
			ret = acquire_gcq_log_page_sema(amc_ctrl_ctxt,
							(uint32_t *)&(payload_address),
							&length);
			if (ret)
				goto done;
			amc_proxy_cmd->cmd_page = &amc_ctrl_ctxt->gcq_log_page;

			payload_size = data_size;
			if (length < payload_size) {
				AMI_ERR(amc_ctrl_ctxt,
					"Sensor request length is %d but allocated length is %d",
					payload_size,
					length);
				ret = -EMSGSIZE;
				goto done;
			}

			/* Sensor request ID */
			sid = get_sid(cmd_req, flags);
			if (sid == AMC_PROXY_CMD_SENSOR_REPO_UNKNOWN) {
				AMI_ERR(amc_ctrl_ctxt, "Sensor request ID not defined for command 0x%X", cmd_req);
				ret = -EIO;
				goto done;
			}

			/* Sensor API ID */
			aid = get_aid(cmd_req, flags);
			if (aid == AMC_PROXY_CMD_SENSOR_REQUEST_UNKNOWN) {
				AMI_ERR(amc_ctrl_ctxt, "Sensor API ID not defined for command 0x%X", cmd_req);
				ret = -EIO;
				goto done;
			}

			/* Sensor ID */
			sensor_id = get_sensor_id(cmd_req, flags);
			if (sensor_id == UNKNOWN_SENSOR_ID) {
				AMI_ERR(amc_ctrl_ctxt, "Sensor ID not defined for command 0x%X", cmd_req);
				ret = -EIO;
				goto done;
			}
			break;

		case AMC_CMD_ID_SET_FPT_PARTITION:
		{
			ret = acquire_gcq_data(amc_ctrl_ctxt, (uint32_t *)&(payload_address), &length);
			if (ret)
				goto done;

			amc_proxy_cmd->cmd_page = &amc_ctrl_ctxt->gcq_data_page;
			payload_size = data_size;

			AMI_VDBG(amc_ctrl_ctxt,
				"Payload size = %d, page length = %d",
				payload_size,
				length);
			if (length < payload_size) {
				AMI_ERR(amc_ctrl_ctxt,
					"Data request length is %d but allocated length is %d",
					payload_size,
					length);
				ret = -EMSGSIZE;
				goto done;
			}
			ret = memcpy_gcq_payload_to_device(amc_ctrl_ctxt, payload_address, data_buf, payload_size);
			if (ret)
				goto done;
		}
		break;

		case AMC_CMD_ID_EEPROM_READ_WRITE:
		case AMC_CMD_ID_MODULE_READ_WRITE:
		{
			int req_type = MAX_AMC_PROXY_CMD_RW_REQUEST;

			ret = acquire_gcq_data(amc_ctrl_ctxt, (uint32_t *)&(payload_address), &length);
			if (ret)
				goto done;

			amc_proxy_cmd->cmd_page = &amc_ctrl_ctxt->gcq_data_page;
			payload_size = data_size;

			AMI_VDBG(amc_ctrl_ctxt,
				"Payload size = %d, page length = %d",
				payload_size,
				length);
			if (length < payload_size) {
				AMI_ERR(amc_ctrl_ctxt,
					"Data request length is %d but allocated length is %d",
					payload_size,
					length);
				ret = -EMSGSIZE;
				goto done;
			}

			/* Check if we need to copy the payload data */
			switch (cmd_id) {
			case AMC_CMD_ID_EEPROM_READ_WRITE:
				req_type = EEPROM_GET_TYPE(flags);
				break;

			case AMC_CMD_ID_MODULE_READ_WRITE:
				req_type = MODULE_RW_TYPE(flags);
				break;

			default:
				break;
			}

			if (req_type == AMC_PROXY_CMD_RW_REQUEST_WRITE) {
				/* Copy payload data to address */
				ret = memcpy_gcq_payload_to_device(amc_ctrl_ctxt, payload_address, data_buf, payload_size);
				if (ret)
					goto done;
			}
		}
		break;

		default:
			break;
	}

	/* Allocate unique id to the command */
	if ((ret = get_gcq_cid(amc_ctrl_ctxt, &cid))) {
		AMI_ERR(amc_ctrl_ctxt,
			"Error: Allocation of unique cid failed");
		goto done;
	}
	amc_proxy_cmd->cmd_cid = cid;

	/* Init condition variable */
	if (cmd_id == AMC_CMD_ID_HEARTBEAT)
		req_complete = &amc_proxy_cmd->cmd_complete_heartbeat;
	else
		req_complete = &amc_proxy_cmd->cmd_complete;
	init_completion(req_complete);

	/* Set timeout in ms */
	amc_proxy_cmd->cmd_timeout_jiffies = jiffies +
		msecs_to_jiffies(amc_ctrl_ctxt->base->request_timeout_ms);
	amc_proxy_cmd->cmd_gcq_cfg = &amc_ctrl_ctxt->gcq_consumer;
	amc_proxy_cmd->cmd_rcode = 0;
	amc_proxy_cmd->cmd_suppress_dbg = false;
	amc_proxy_cmd->cmd_opcode = cmd_id;

	/* Multiple thread now generating gcq command requests, protect concurrent access */
	mutex_lock(&amc_ctrl_ctxt->gcq_cmd_lock);

	switch (cmd_id) {
	case AMC_CMD_ID_IDENTIFY:
		/* Only sent during setup, which must not wait for long */
		amc_proxy_cmd->cmd_timeout_jiffies = jiffies + REQUEST_IDENTIFY_TIMEOUT;
		ret = amc_proxy_request_identity(amc_proxy_cmd);
		break;

	case AMC_CMD_ID_SENSOR:
	{
		struct amc_proxy_sensor_request sensor_req = { 0 };
		sensor_req.sensor_id = sensor_id;
		sensor_req.repo = sid;
		sensor_req.req = aid;
		sensor_req.length = payload_size;
		sensor_req.address = payload_address;
		ret = amc_proxy_request_sensor(amc_proxy_cmd, &sensor_req);
	}
	break;

	case AMC_CMD_ID_DOWNLOAD_PDI:
	{
		struct amc_proxy_pdi_download_request pdi_download_request = { 0 };

		pdi_download_request.length = payload_size;
		pdi_download_request.address = payload_address;
		pdi_download_request.boot_device = PDI_BOOT_DEVICE(flags);

		/* Using the `flags` argument to select the partition. */
		if (PDI_PARTITION(flags) == FPT_UPDATE_FLAG)
			pdi_download_request.partition = FPT_UPDATE_MAGIC;
		else if (PDI_PARTITION(flags) == PDI_PROGRAM_FLAG)
			pdi_download_request.partition = PDI_PROGRAM_MAGIC;
		else if (PDI_PARTITION(flags) == PDI_APU_PROGRAM_FLAG)
			pdi_download_request.partition = PDI_APU_PROGRAM_MAGIC;
		else if (PDI_PARTITION(flags) == PDI_RPU_PROGRAM_FLAG)
			pdi_download_request.partition = PDI_RPU_PROGRAM_MAGIC;
		else
			pdi_download_request.partition = PDI_PARTITION(flags);

		pdi_download_request.last_chunk = PDI_CHUNK_IS_LAST(flags);
		pdi_download_request.chunk = PDI_CHUNK(flags);
		pdi_download_request.chunk_size = amc_ctrl_ctxt->base->pdi_chunk_bytes / 1024;

		/* Copy PDI metadata from context */
		memcpy(&pdi_download_request.pdi_md5, &amc_ctrl_ctxt->pdi_md5,
			sizeof(pdi_download_request.pdi_md5));
		pdi_download_request.pdi_size = amc_ctrl_ctxt->pdi_size;

		/* The timeout is for a single chunk */
		amc_proxy_cmd->cmd_timeout_jiffies = jiffies +
			msecs_to_jiffies(amc_ctrl_ctxt->base->download_timeout_ms);
		ret = amc_proxy_request_pdi_download(amc_proxy_cmd, &pdi_download_request);
	}
	break;

	case AMC_CMD_ID_DEVICE_BOOT:
	{
		/* Using same request format as DOWNLOAD_PDI */
		struct amc_proxy_pdi_download_request device_boot_request = { 0 };
		/* Using the `flags` argument to select the partition. */
		device_boot_request.partition = flags;
		ret = amc_proxy_request_device_boot(amc_proxy_cmd, &device_boot_request);
	}
	break;

	case AMC_CMD_ID_COPY_PARTITION:
	{
		struct amc_proxy_partition_copy_request partition_copy_request = { 0 };
		/* Using the `flags` argument to select the partition. */
		partition_copy_request.src_device = DEVICE_SRC(flags);
		partition_copy_request.src_part = PARTITION_SRC(flags);
		partition_copy_request.dest_device = DEVICE_DEST(flags);
		partition_copy_request.dest_part = PARTITION_DEST(flags);
		partition_copy_request.length = payload_size;
		partition_copy_request.address = payload_address;
		/* Set longer timeout for partition copy request. */
		amc_proxy_cmd->cmd_timeout_jiffies = jiffies + REQUEST_COPY_TIMEOUT;
		ret = amc_proxy_request_partition_copy(amc_proxy_cmd, &partition_copy_request);
	}
	break;

	case AMC_CMD_ID_HEARTBEAT:
	{
		struct amc_proxy_hearbeat_request heartbeat_req = { 0 };
		amc_proxy_cmd->cmd_suppress_dbg = true;
		/* Using the `flags` argument to set the request id. */
		heartbeat_req.request_id = flags;
		amc_proxy_cmd->cmd_timeout_jiffies = jiffies + REQUEST_HEARTBEAT_TIMEOUT;
		ret = amc_proxy_request_heartbeat(amc_proxy_cmd, &heartbeat_req);
		break;
	}

	case AMC_CMD_ID_EEPROM_READ_WRITE:
	{
		struct amc_proxy_eeprom_rw_request eeprom_req = { 0 };
		eeprom_req.address = payload_address;
		eeprom_req.length = payload_size;
		eeprom_req.type = EEPROM_GET_TYPE(flags);
		eeprom_req.offset = EEPROM_GET_OFFSET(flags);
		ret = amc_proxy_request_eeprom_read_write(amc_proxy_cmd, &eeprom_req);
		break;
	}

	case AMC_CMD_ID_MODULE_READ_WRITE:
	{
		struct amc_proxy_module_rw_request module_req = { 0 };
		module_req.address = payload_address;
		module_req.device_id = MODULE_RW_DEVICE(flags);
		module_req.page = MODULE_RW_PAGE(flags);
		module_req.offset = MODULE_RW_OFFSET(flags);
		module_req.length = payload_size;
		module_req.type = MODULE_RW_TYPE(flags);
		ret = amc_proxy_request_module_read_write(amc_proxy_cmd, &module_req);
		break;
	}

	case AMC_CMD_ID_DEBUG_VERBOSITY:
		/* flags are the verbosity */
		ret = amc_proxy_request_debug_verbosity(amc_proxy_cmd, (uint8_t)flags);
		break;

	case AMC_CMD_ID_SET_FPT_PARTITION:
	{
		struct amc_proxy_fpt_partition_request fpt_partition = {0};
		struct ami_ioc_fpt_partition_value *fpt_partition_data =
			(struct ami_ioc_fpt_partition_value*)data_buf;

		fpt_partition.req_type = 1;
		fpt_partition.boot_device = fpt_partition_data->boot_device;
		fpt_partition.partition = fpt_partition_data->partition;
		fpt_partition.type = fpt_partition_data->type;
		fpt_partition.base_addr = fpt_partition_data->base_addr;
		fpt_partition.size = fpt_partition_data->size;
		memcpy(&fpt_partition.pdi_md5, &fpt_partition_data->pdi_md5,
			sizeof(fpt_partition.pdi_md5));
		fpt_partition.pdi_size = fpt_partition_data->pdi_size;
		fpt_partition.flags = fpt_partition_data->flags;

		AMI_DBG(amc_ctrl_ctxt, "AMI AMC Control: Set FPT partition 0x%X boot_device 0x%X type 0x%08X, base_addr 0x%08X, size 0x%08X flags 0x%08X",
			fpt_partition.partition, fpt_partition.boot_device, fpt_partition.type,
			fpt_partition.base_addr, fpt_partition.size, fpt_partition.flags);
		ret = amc_proxy_request_set_fpt_partition(amc_proxy_cmd, &fpt_partition);
		if (ret)
			AMI_ERR(amc_ctrl_ctxt, "Failed to set FPT partition %d flags 0x%08X", fpt_partition.partition, fpt_partition.flags);
		break;
	}

	default:
		ret = -EINVAL;
		AMI_ERR(amc_ctrl_ctxt, "Unsupported request %d", cmd_id);
		break;
	}

	mutex_unlock(&amc_ctrl_ctxt->gcq_cmd_lock);

	if (ret) {
		if (!amc_proxy_cmd->cmd_quiet)
			AMI_ERR(amc_ctrl_ctxt, "Failed to submit command [%d]: %d", cmd_id, ret);
		goto done;
	}

	/* Wait for command completion */
	if (wait_for_completion_killable(req_complete)) {
		ret = -ERESTARTSYS;
		AMI_ERR(amc_ctrl_ctxt, "Submitted command killed, abort.");
		orphaned = abandon_gcq_cmd(amc_proxy_cmd);
		goto done;
	}

	if (amc_proxy_cmd->timed_out) {
		if (!amc_proxy_cmd->cmd_quiet)
			AMI_ERR(amc_ctrl_ctxt, "Submitted command timed out");
		orphaned = abandon_gcq_cmd(amc_proxy_cmd);
		ret = -ETIMEDOUT;
		goto done;
	}

	/* Check return code before reading response - this is set when all commands got aborted */
	if (amc_proxy_cmd->cmd_rcode != 0) {
		ret = amc_proxy_cmd->cmd_rcode;
		AMI_ERR(amc_ctrl_ctxt, "Request failed %d", ret);
		goto done;
	}

	if (cmd_id != AMC_CMD_ID_HEARTBEAT) {
		if (cmd_id == AMC_CMD_ID_SENSOR) {
			AMI_DBG(amc_ctrl_ctxt,
				"Command processed successfully, rcode: %d cmd_id: %d sensor_id: %d api: %d sid: %d",
				amc_proxy_cmd->cmd_rcode,
				cmd_id,
				sensor_id,
				aid,
				sid);
		} else {
			AMI_DBG(amc_ctrl_ctxt,
				"Command processed successfully, rcode: %d cmd_id: %d",
				amc_proxy_cmd->cmd_rcode,
				cmd_id);
		}
	}

	switch (cmd_id) {
		case AMC_CMD_ID_IDENTIFY:
		{
			struct amc_proxy_identify_response identity = { 0 };
			ret = amc_proxy_get_response_identity(amc_proxy_cmd, &identity);
			if (!ret) {
				memcpy(&data_buf[0], &(identity.ver_major), sizeof(uint8_t));
				memcpy(&data_buf[1], &(identity.ver_minor), sizeof(uint8_t));
				memcpy(&data_buf[2], &(identity.ver_patch), sizeof(uint8_t));
				memcpy(&data_buf[3], &(identity.local_changes), sizeof(uint8_t));
				memcpy(&data_buf[4], &(identity.dev_commits), sizeof(uint16_t));
				memcpy(&data_buf[6], &(identity.link_ver_major), sizeof(uint8_t));
				memcpy(&data_buf[7], &(identity.link_ver_minor), sizeof(uint8_t));
			}
		}
		break;

		case AMC_CMD_ID_SENSOR:
			ret = amc_proxy_get_response_sensor(amc_proxy_cmd);
			if (!ret)
				ret = memcpy_gcq_payload_from_device(amc_ctrl_ctxt, payload_address, data_buf, payload_size);
			break;

		case AMC_CMD_ID_DOWNLOAD_PDI:
			ret = amc_proxy_get_response_pdi_download(amc_proxy_cmd);
			break;

		case AMC_CMD_ID_DEVICE_BOOT:
			ret = amc_proxy_get_response_device_boot(amc_proxy_cmd);
			break;

		case AMC_CMD_ID_COPY_PARTITION:
			ret = amc_proxy_get_response_partition_copy(amc_proxy_cmd);
			break;

		case AMC_CMD_ID_HEARTBEAT:
		{
			struct amc_proxy_heartbeat_response heartbeat = { 0 };
			ret = amc_proxy_get_response_heartbeat(amc_proxy_cmd, &heartbeat);
			memcpy(&data_buf[0], &(heartbeat.request_id), sizeof(uint8_t));
			break;
		}

		case AMC_CMD_ID_EEPROM_READ_WRITE:
			ret = amc_proxy_get_response_eeprom_read_write(amc_proxy_cmd);
			if (!ret)
				if (EEPROM_GET_TYPE(flags) == AMC_PROXY_CMD_RW_REQUEST_READ)
					ret = memcpy_gcq_payload_from_device(amc_ctrl_ctxt, payload_address, data_buf, payload_size);
			break;

		case AMC_CMD_ID_MODULE_READ_WRITE:
			ret = amc_proxy_get_response_module_read_write(amc_proxy_cmd);
			if (!ret)
				if (MODULE_RW_TYPE(flags) == AMC_PROXY_CMD_RW_REQUEST_READ)
					ret = memcpy_gcq_payload_from_device(amc_ctrl_ctxt, payload_address, data_buf, payload_size);
			break;

		case AMC_CMD_ID_DEBUG_VERBOSITY:
			ret = amc_proxy_get_response_debug_verbosity(amc_proxy_cmd);
			break;

		case AMC_CMD_ID_SET_FPT_PARTITION:
			ret = amc_proxy_get_response_set_fpt_partition(amc_proxy_cmd);
			break;

		default:
			AMI_ERR(amc_ctrl_ctxt, "Unsupported response %d", cmd_id);
			break;
	}

done:
	/* An orphan is released by amc_proxy_callback() */
	if (amc_proxy_cmd && !orphaned)
		release_gcq_cmd(amc_proxy_cmd);

	return ret;
}

/*
 * Stop the sGCQ service.
 */
void stop_gcq_services(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (!amc_ctrl_ctxt)
		return;

	/* Check if already stopped */
	if (amc_ctrl_ctxt->gcq_halted == false) {
		AMI_VDBG(amc_ctrl_ctxt, "Attempting stopping gcq services...");

		/* stop receiving incoming commands */
		mutex_lock(&(amc_ctrl_ctxt->lock));
		amc_ctrl_ctxt->gcq_halted = true;
		mutex_unlock(&(amc_ctrl_ctxt->lock));

		AMI_VDBG(amc_ctrl_ctxt, "AMC services are stopped...");
	}
}


/*
 * Accept commands again
 */
void resume_gcq_services(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (!amc_ctrl_ctxt)
		return;

	mutex_lock(&(amc_ctrl_ctxt->lock));
	amc_ctrl_ctxt->gcq_halted = false;
	mutex_unlock(&(amc_ctrl_ctxt->lock));
}

/**
 * stop_amc_heartbeat() - Stop the heartbeat thread if it's been created.
 * @amc_ctrl_ctxt: AMC data struct instance.
 *
 * Return: None.
 */
static void stop_amc_heartbeat(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int ret = 0;

	if (!amc_ctrl_ctxt->heartbeat_thread_created)
		return;

	ret = kthread_stop(amc_ctrl_ctxt->heartbeat_thread);
	if (ret)
		AMI_ERR(amc_ctrl_ctxt, "kthread_stop() failed for heartbeat thread: %d", ret);
	amc_ctrl_ctxt->heartbeat_thread_created = false;
}

/*
 * Stop the sGCQ service and abort all commands
 */
void abort_gcq_commands(struct amc_control_ctxt *amc_ctrl_ctxt)
{
	if (!amc_ctrl_ctxt)
		return;

	/* It would see the abort as a lost AMC, or start the service again */
	stop_amc_heartbeat(amc_ctrl_ctxt);
	stop_gcq_services(amc_ctrl_ctxt);
	amc_proxy_abort_all(&amc_ctrl_ctxt->gcq_consumer);
}

/*
 * Init setup & configuration for the AMC
 */
int setup_amc(struct pci_dev		*dev,
	      const struct ami_base	*base,
	      struct amc_control_ctxt	**amc_ctrl_ctxt,
	      endpoint_info_struct	ep_gcq,
	      endpoint_info_struct	ep_gcq_payload,
	      amc_event_callback	event_cb,
	      void			*event_cb_data)
{
	int ret = 0;
	char *version_buf = NULL;
	const char *amc_log_thread_name = "amc logging";
	struct amc_control_ctxt *amc_ctxt = NULL;

	if (!dev || !base || !amc_ctrl_ctxt)
		return -EINVAL;

	DEV_VDBG(dev, "Setting up AMC sGCQ");

	*amc_ctrl_ctxt = kzalloc(sizeof(struct amc_control_ctxt), GFP_KERNEL);
	if (!(*amc_ctrl_ctxt)) {
		DEV_ERR(dev, "Failed to allocate kernel memory for amc_ctrl_ctxt");
		ret = -ENOMEM;
		goto fail;
	}

	amc_ctxt = *amc_ctrl_ctxt;
	amc_ctxt->pcie_dev = dev;
	amc_ctxt->base = base;
	amc_ctxt->gcq_halted = true;
	amc_ctxt->gcq_base_virt_addr = NULL;
	amc_ctxt->gcq_payload_base_virt_addr = NULL;
	amc_ctxt->heartbeat_thread_created = false;
	amc_ctxt->logging_thread_created = false;
	amc_ctxt->event_cb = event_cb;
	amc_ctxt->event_cb_data = event_cb_data;

	mutex_init(&amc_ctxt->lock);
	mutex_init(&amc_ctxt->gcq_cmd_lock);
	sema_init(&amc_ctxt->gcq_log_page.sema, 1);
	sema_init(&amc_ctxt->gcq_data_page.sema, 1);

	/* Map Endpoints */
	ret = map_amc_endpoints(dev, amc_ctxt, ep_gcq, ep_gcq_payload);
	if (ret)
		goto fail;

	/* Start Service */
	ret = start_gcq_services(amc_ctxt);
	if (ret)
		goto fail;

	/* Create sGCQ instance */
	amc_ctxt->gcq_consumer.ullBaseAddr  = (uint64_t)amc_ctxt->gcq_base_virt_addr;
	amc_ctxt->gcq_consumer.ullRingAddr  = (uint64_t)amc_ctxt->gcq_ring_buf_base_virt_addr;
	amc_ctxt->gcq_consumer.ulRingLength =
		(uint64_t)amc_ctxt->amc_shared_mem.ring_buf.ring_buf_len;
	amc_ctxt->gcq_consumer.ulSQSlotSize = AMC_PROXY_REQUEST_SIZE;
	amc_ctxt->gcq_consumer.ulCQSlotSize = AMC_PROXY_RESPONSE_SIZE;

	/* The driver polls the sGCQ, nothing handles its interrupt */
	if (base->has_gcq_irq)
		iowrite32(0, amc_ctxt->gcq_base_virt_addr + GCQ_IRQ_CTRL_OFFSET);

	/* Init proxy and bind in callback */
	ret = amc_proxy_init(0, &amc_ctxt->gcq_consumer, base);
	if (ret) {
		DEV_ERR(dev, "amc_proxy_init() failed %d", ret);
		goto fail;
	}

	ret = amc_proxy_bind_callback(&amc_ctxt->gcq_consumer, amc_proxy_callback);
	if (ret) {
		DEV_ERR(dev, "amc_proxy_bind_callback() failed %d", ret);
		goto fail;
	}

	/* Spawn logging thread. */
	amc_ctxt->logging_thread = kthread_create(
		logging_thread,
		amc_ctxt,
		amc_log_thread_name
	);

	if (IS_ERR(amc_ctxt->logging_thread)) {
		DEV_ERR(dev, "Unable to create the %s thread", amc_log_thread_name);
		ret = PTR_ERR(amc_ctxt->logging_thread);
		goto fail;
	} else {
		DEV_VDBG(dev, "Successfully created %s thread", amc_log_thread_name);
		amc_ctxt->logging_thread_created = true;
		wake_up_process(amc_ctxt->logging_thread);
	}

	/* Getting sGCQ Version, Check the sGCQ Version so that we don't
	 * send unsupported commands to AMC firmware */
	version_buf = kvzalloc(VERSION_BUF_SIZE, GFP_KERNEL);
	if (!version_buf) {
		DEV_ERR(dev, "Failed to allocate memory for sGCQ version buffer");
		ret = -ENOMEM;
		goto fail;
	}

	{
		int attempts = 0;

		do {
			ret = get_gcq_version(amc_ctxt, version_buf);
			attempts++;
			if (!ret || (attempts >= GCQ_VERSION_MAX_ATTEMPTS))
				break;
			msleep(GCQ_VERSION_RETRY_DELAY_MS);
		} while (1);
	}
	if (ret) {
		ret = -EIO;
		goto fail;
	}

	amc_ctxt->version.ver_major = (uint8_t)version_buf[0];
	amc_ctxt->version.ver_minor = (uint8_t)version_buf[1];
	amc_ctxt->version.ver_patch = (uint8_t)version_buf[2];
	amc_ctxt->version.local_changes = (uint8_t)version_buf[3];
	amc_ctxt->version.dev_commits = (uint16_t)(version_buf[4] & 0x00FF) |
						(uint16_t)((version_buf[5] << 8) & 0xFF00);

	DEV_VDBG(dev,
		"amc version = %d.%d.%d-%d gcq version = %d.%d",
		amc_ctxt->version.ver_major,
		amc_ctxt->version.ver_minor,
		amc_ctxt->version.ver_patch,
		amc_ctxt->version.dev_commits,
		(uint8_t)version_buf[6],
		(uint8_t)version_buf[7]
	);

	ret = check_gcq_supported_version(amc_ctxt, version_buf[6], version_buf[7]);
	if (ret)
		goto fail;

	/* Check AMC version */
	if (check_amc_supported_version(amc_ctxt,
					amc_ctxt->version.ver_major,
					amc_ctxt->version.ver_minor)) {
		amc_ctxt->compat_mode = true;
		DEV_WARN(
			dev,
			"Running in compatibility mode - most features will be unavailable!"
			" Update your AMC to version %d.%d.",
			base->amc_major,
			base->amc_minor
		);

		/* Stop the logging thread if it's been created */
		if (amc_ctxt->logging_thread_created == true) {
			ret = kthread_stop(amc_ctxt->logging_thread);
			if (ret)
				DEV_ERR(dev, "kthread_stop() failed for logging thread: %d", ret);
			/* The thread is gone in any case, don't stop it again via unset_amc */
			amc_ctxt->logging_thread_created = false;
		}
	}

	if (ret)
		goto fail;

	kvfree(version_buf);
	return SUCCESS;

fail:
	if (version_buf)
		kvfree(version_buf);

	unset_amc(dev, *amc_ctrl_ctxt);
	release_amc_mem(amc_ctrl_ctxt);
	DEV_ERR(dev, "Failed to setup AMC sGCQ");

	return ret;
}

/*
 * Start the heartbeat thread
 */
int start_amc_heartbeat(struct pci_dev *dev, struct amc_control_ctxt *amc_ctrl_ctxt)
{
	const char *amc_hb_thread_name = "amc heartbeat";

	if (!dev || !amc_ctrl_ctxt)
		return -EINVAL;

	/*
	 * COMPAT MODE: heartbeat disabled, logging disabled.
	 * When the AMC version does not match the current AMI version, we run
	 * in compatibility mode - this disables most driver features,
	 * including the heartbeat and logging threads.
	 */
	if (amc_ctrl_ctxt->compat_mode)
		return SUCCESS;

	amc_ctrl_ctxt->heartbeat_thread = kthread_create(
		heartbeat_health_thread,
		amc_ctrl_ctxt,
		amc_hb_thread_name
	);

	if (IS_ERR(amc_ctrl_ctxt->heartbeat_thread)) {
		DEV_ERR(dev, "Unable to create the %s thread", amc_hb_thread_name);
		return PTR_ERR(amc_ctrl_ctxt->heartbeat_thread);
	}

	DEV_VDBG(dev, "Successfully created %s thread", amc_hb_thread_name);
	amc_ctrl_ctxt->heartbeat_thread_created = true;
	wake_up_process(amc_ctrl_ctxt->heartbeat_thread);

	return SUCCESS;
}

/*
 * Stop the service, close proxy and tidy up PCI
 */
int unset_amc(struct pci_dev *dev, struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int ret = SUCCESS;
	int bar_num = 0;
	struct pf_dev_struct *pf_dev = NULL;

	if (!dev || !amc_ctrl_ctxt)
		return FAILURE;

	pf_dev = dev_get_drvdata(&dev->dev);

	if (!pf_dev)
		return -EINVAL;

	if (amc_ctrl_ctxt) {
		stop_amc_heartbeat(amc_ctrl_ctxt);

		/* Stop the logging thread if it's been created */
		if (amc_ctrl_ctxt->logging_thread_created == true) {
			ret = kthread_stop(amc_ctrl_ctxt->logging_thread);
			if (ret)
				DEV_ERR(dev, "kthread_stop() failed for logging thread: %d", ret);
		}

		/* Stop the Services */
		stop_gcq_services(amc_ctrl_ctxt);

		/* Close the proxy */
		ret = amc_proxy_close(&amc_ctrl_ctxt->gcq_consumer);
		if (ret)
			DEV_ERR(dev, "Failed to close the amc proxy %d", ret);

		/* Otherwise the payload is part of the sGCQ mapping */
		if (pf_dev->endpoints->gcq_payload.found)
			unmap_pci_io(dev, &amc_ctrl_ctxt->gcq_payload_base_virt_addr);
		unmap_pci_io(dev, &amc_ctrl_ctxt->gcq_base_virt_addr);
	}

	/* Setup may have failed because somebody else owns the BAR */
	for_each_set_bit(bar_num, &amc_ctrl_ctxt->bars_requested, NUM_PCIE_BAR) {
		pci_release_region(dev, bar_num);
		pf_dev->pcie_config->header->bar[bar_num].requested = false;
	}
	amc_ctrl_ctxt->bars_requested = 0;

	return ret;
}

/*
 * Free resources
 */
void release_amc_mem(struct amc_control_ctxt **amc_ctrl_ctxt)
{
	if (amc_ctrl_ctxt)
		release_amc(amc_ctrl_ctxt);
}
