// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * DCP firmware debug memory: trace events and debug log ring.
 *
 * The firmware writes into two host allocated regions at IOVAs that are fixed
 * relative to the base of the firmware visible IOVA window ("iommu-ranges" of
 * the DCP VirtIO transport), without any HFI handshake. The host owns the
 * allocation and the IOMMU mapping, and reads the contents through debugfs.
 */

#include <linux/device.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "dcp_hfi.h"

/* Offsets from the base of the firmware visible IOVA window. */
#define DCP_FW_TRACE_IOVA_OFFSET	0x410000
#define DCP_FW_LOG_IOVA_OFFSET		0x7BA000

#define DCP_FW_TRACE_EVENT_MAX_DATA	12
/* qcom,trace-events-size in the DCP DTB is 480000 bytes, 7500 events of 64 bytes. */
#define DCP_FW_TRACE_EVENTS		7500
#define DCP_FW_LOG_BYTES		(256 * 1024)

#define DCP_FW_DBG_PROT	(IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE)

/* Firmware debug commands, not part of the upstream HFI headers yet. */
#define DCP_HFI_CMD_DEBUG_TRACE_CFG	0xFF00000E
#define DCP_HFI_CMD_DEBUG_SET_LOG_LEVEL	0xFF000011
#define DCP_HFI_DEBUG_TIMEOUT_MS	2000

/**
 * struct dcp_fw_trace_event - one firmware trace event, written by firmware
 * @time: firmware timestamp, zero for an unused slot
 * @data_cnt: number of valid entries in @data
 * @data: event payload
 */
struct dcp_fw_trace_event {
	u64 time;
	u32 data_cnt;
	u32 data[DCP_FW_TRACE_EVENT_MAX_DATA];
};

/**
 * struct dcp_fw_log_ring - firmware debug string ring buffer
 * @write_idx: free running byte counter, advanced by firmware
 * @read_idx: free running byte counter, advanced by the host
 * @size: size of @data in bytes, set by the host
 * @reserved: padding, keeps @data at offset 64
 * @data: circular byte buffer
 *
 * Firmware is the only producer of @write_idx and @data, the host is the only
 * producer of @read_idx and @size. The indexes are never wrapped, @data is
 * addressed with idx % size.
 */
struct dcp_fw_log_ring {
	u32 write_idx;
	u32 read_idx;
	u32 size;
	u32 reserved[13];
	u8 data[];
};

struct dcp_fw_log_reader {
	struct dcp_hfi *hfi;
	/* Serializes concurrent reads on one file descriptor. */
	struct mutex lock;
	u32 read_idx;
};

static void dcp_hfi_free_dbg_mem(struct dcp_hfi *hfi, struct dcp_hfi_dbg_mem *mem)
{
	if (!mem->va)
		return;

	iommu_unmap(hfi->dbg_domain, mem->iova, mem->alloc_size);
	free_pages_exact(mem->va, mem->alloc_size);
	memset(mem, 0, sizeof(*mem));
}

static int dcp_hfi_alloc_dbg_mem(struct dcp_hfi *hfi, struct dcp_hfi_dbg_mem *mem,
				 size_t size, unsigned long iova, const char *name)
{
	size_t alloc_size = PAGE_ALIGN(size);
	phys_addr_t pa;
	void *va;
	int ret;

	va = alloc_pages_exact(alloc_size, GFP_KERNEL | __GFP_ZERO);
	if (!va)
		return -ENOMEM;

	pa = virt_to_phys(va);
	ret = iommu_map(hfi->dbg_domain, iova, pa, alloc_size, DCP_FW_DBG_PROT,
			GFP_KERNEL);
	if (ret) {
		dev_err(hfi->dev, "failed to map fw %s at iova 0x%lx: %d\n",
			name, iova, ret);
		free_pages_exact(va, alloc_size);
		return ret;
	}

	mem->va = va;
	mem->size = size;
	mem->alloc_size = alloc_size;
	mem->iova = iova;

	dev_dbg(hfi->dev, "fw %s: va=%p pa=%pa iova=0x%lx size=0x%zx\n",
		name, va, &pa, iova, alloc_size);

	return 0;
}

static int dcp_fw_log_open(struct inode *inode, struct file *file)
{
	struct dcp_fw_log_reader *rd;

	rd = kzalloc_obj(*rd);
	if (!rd)
		return -ENOMEM;

	rd->hfi = inode->i_private;
	mutex_init(&rd->lock);
	file->private_data = rd;

	return nonseekable_open(inode, file);
}

static int dcp_fw_log_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);

	return 0;
}

static ssize_t dcp_fw_log_read(struct file *file, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct dcp_fw_log_reader *rd = file->private_data;
	struct dcp_fw_log_ring *ring = rd->hfi->fw_log_mem.va;
	u32 ring_size = DCP_FW_LOG_BYTES;
	u32 write_idx, read_idx, avail, start, first, to_copy;
	ssize_t ret = 0;

	if (!ring)
		return -ENODEV;

	if (READ_ONCE(ring->size) != ring_size)
		dev_warn_once(rd->hfi->dev, "fw changed log ring size to %u\n",
			      READ_ONCE(ring->size));

	mutex_lock(&rd->lock);

	write_idx = READ_ONCE(ring->write_idx);
	/* Pairs with firmware publishing the data before write_idx. */
	smp_rmb();
	read_idx = rd->read_idx;

	/* Firmware restarted and began a new ring: follow it. */
	if ((s32)(write_idx - read_idx) < 0)
		read_idx = write_idx > ring_size ? write_idx - ring_size : 0;

	avail = write_idx - read_idx;
	if (avail > ring_size) {
		/* Firmware lapped the reader, drop what was overwritten. */
		read_idx = write_idx - ring_size;
		avail = ring_size;
	}

	to_copy = min_t(size_t, avail, count);
	if (!to_copy) {
		rd->read_idx = read_idx;
		goto out;
	}

	start = read_idx % ring_size;
	first = min(to_copy, ring_size - start);

	if (copy_to_user(ubuf, &ring->data[start], first) ||
	    (first < to_copy && copy_to_user(ubuf + first, &ring->data[0],
					     to_copy - first))) {
		ret = -EFAULT;
		goto out;
	}

	rd->read_idx = read_idx + to_copy;
	ret = to_copy;

	/* Let firmware see how far the fastest reader got, never go back. */
	if ((s32)(rd->read_idx - READ_ONCE(ring->read_idx)) > 0)
		WRITE_ONCE(ring->read_idx, rd->read_idx);
out:
	mutex_unlock(&rd->lock);

	return ret;
}

static const struct file_operations dcp_fw_log_fops = {
	.owner = THIS_MODULE,
	.open = dcp_fw_log_open,
	.read = dcp_fw_log_read,
	.release = dcp_fw_log_release,
};

static int dcp_fw_events_show(struct seq_file *m, void *unused)
{
	struct dcp_hfi *hfi = m->private;
	struct dcp_fw_trace_event *snap;
	u64 max_time = 0;
	u32 start = 0, i, j;

	if (!hfi->fw_trace_mem.va)
		return -ENODEV;

	snap = vmalloc_array(DCP_FW_TRACE_EVENTS, sizeof(*snap));
	if (!snap)
		return -ENOMEM;

	/* Firmware keeps writing: work on a snapshot. */
	memcpy(snap, hfi->fw_trace_mem.va, DCP_FW_TRACE_EVENTS * sizeof(*snap));

	/* The ring is written in time order, the oldest slot follows the newest. */
	for (i = 0; i < DCP_FW_TRACE_EVENTS; i++) {
		if (snap[i].time && snap[i].time >= max_time) {
			max_time = snap[i].time;
			start = i + 1;
		}
	}

	for (i = 0; i < DCP_FW_TRACE_EVENTS; i++) {
		struct dcp_fw_trace_event *ev =
			&snap[(start + i) % DCP_FW_TRACE_EVENTS];
		u32 cnt = min_t(u32, ev->data_cnt, DCP_FW_TRACE_EVENT_MAX_DATA);

		if (!ev->time)
			continue;

		seq_printf(m, "[%u][t:%llu] data[%u]:", i, ev->time, ev->data_cnt);
		for (j = 0; j < cnt; j++)
			seq_printf(m, " 0x%08x", ev->data[j]);
		seq_putc(m, '\n');
	}

	vfree(snap);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dcp_fw_events);

static ssize_t dcp_fw_trace_cfg_write(struct file *file, const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct dcp_hfi *hfi = file->private_data;
	bool enable;
	u32 val;
	int ret;

	ret = kstrtobool_from_user(ubuf, count, &enable);
	if (ret)
		return ret;

	val = enable;
	ret = dcp_hfi_send_sync(hfi, DCP_HFI_CMD_DEBUG_TRACE_CFG,
				HFI_CMD_BUFF_DEBUG, 0, HFI_PAYLOAD_U32, &val,
				sizeof(val),
				HFI_TX_FLAGS_INTR_REQUIRED |
				HFI_TX_FLAGS_RESPONSE_REQUIRED |
				HFI_TX_FLAGS_NON_DISCARDABLE,
				NULL, 0, DCP_HFI_DEBUG_TIMEOUT_MS);
	if (ret)
		dev_err(hfi->dev, "fw trace cfg %u failed: %d\n", val, ret);

	return ret ? ret : count;
}

static const struct file_operations dcp_fw_trace_cfg_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = dcp_fw_trace_cfg_write,
};

/* Write "<feature> <level bitmask>", feature 1 is trace events, 2 is log. */
static ssize_t dcp_fw_log_level_write(struct file *file, const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct dcp_hfi *hfi = file->private_data;
	u32 info[2];
	char buf[32];
	int ret;

	if (count >= sizeof(buf))
		return -EINVAL;

	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%u %i", &info[0], &info[1]) != 2)
		return -EINVAL;

	ret = dcp_hfi_send_sync(hfi, DCP_HFI_CMD_DEBUG_SET_LOG_LEVEL,
				HFI_CMD_BUFF_DEBUG, 0, HFI_PAYLOAD_U32_ARRAY,
				info, sizeof(info),
				HFI_TX_FLAGS_RESPONSE_REQUIRED,
				NULL, 0, DCP_HFI_DEBUG_TIMEOUT_MS);
	if (ret)
		dev_err(hfi->dev, "fw log level %u/0x%x failed: %d\n",
			info[0], info[1], ret);

	return ret ? ret : count;
}

static const struct file_operations dcp_fw_log_level_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = dcp_fw_log_level_write,
};

static int dcp_hfi_get_iova_base(struct dcp_hfi *hfi, u64 *base, u64 *size)
{
	u32 range[4];
	int ret;

	ret = of_property_read_u32_array(hfi->dma_dev->of_node, "iommu-ranges",
					 range, ARRAY_SIZE(range));
	if (ret)
		return ret;

	*base = ((u64)range[0] << 32) | range[1];
	*size = ((u64)range[2] << 32) | range[3];

	return 0;
}

/**
 * dcp_hfi_init_fw_trace_mem() - allocate and map the firmware debug memory
 * @hfi: HFI context
 *
 * Allocates the trace event array and the debug log ring, maps them at the
 * fixed IOVAs the firmware writes to and exposes them in debugfs. The memory
 * must be mapped before the firmware first writes to it, otherwise the write
 * faults in the SMMU.
 *
 * Return: 0 on success, negative errno on failure.
 */
int dcp_hfi_init_fw_trace_mem(struct dcp_hfi *hfi)
{
	size_t trace_size = DCP_FW_TRACE_EVENTS * sizeof(struct dcp_fw_trace_event);
	size_t log_size = sizeof(struct dcp_fw_log_ring) + DCP_FW_LOG_BYTES;
	struct dcp_fw_log_ring *ring;
	u64 base, win;
	int ret;

	hfi->dbg_domain = iommu_get_domain_for_dev(hfi->dma_dev);
	if (!hfi->dbg_domain)
		return -ENODEV;

	ret = dcp_hfi_get_iova_base(hfi, &base, &win);
	if (ret) {
		dev_err(hfi->dev, "no iommu-ranges for fw debug memory: %d\n", ret);
		return ret;
	}

	if (DCP_FW_TRACE_IOVA_OFFSET + PAGE_ALIGN(trace_size) > win ||
	    DCP_FW_LOG_IOVA_OFFSET + PAGE_ALIGN(log_size) > win) {
		dev_err(hfi->dev, "fw debug memory outside IOVA window 0x%llx+0x%llx\n",
			base, win);
		return -ERANGE;
	}

	ret = dcp_hfi_alloc_dbg_mem(hfi, &hfi->fw_trace_mem, trace_size,
				    base + DCP_FW_TRACE_IOVA_OFFSET, "trace events");
	if (ret)
		return ret;

	ret = dcp_hfi_alloc_dbg_mem(hfi, &hfi->fw_log_mem, log_size,
				    base + DCP_FW_LOG_IOVA_OFFSET, "debug log");
	if (ret)
		goto err_trace;

	ring = hfi->fw_log_mem.va;
	ring->size = DCP_FW_LOG_BYTES;

	hfi->dbg_root = debugfs_create_dir("dcp_hfi", NULL);
	debugfs_create_file("fw_log", 0400, hfi->dbg_root, hfi, &dcp_fw_log_fops);
	debugfs_create_file("fw_events", 0400, hfi->dbg_root, hfi, &dcp_fw_events_fops);
	debugfs_create_file("fw_trace_cfg", 0200, hfi->dbg_root, hfi,
			    &dcp_fw_trace_cfg_fops);
	debugfs_create_file("fw_log_level", 0200, hfi->dbg_root, hfi,
			    &dcp_fw_log_level_fops);

	/* Raw views, the log one includes the ring header with the indexes. */
	hfi->fw_trace_blob.data = hfi->fw_trace_mem.va;
	hfi->fw_trace_blob.size = hfi->fw_trace_mem.alloc_size;
	hfi->fw_log_blob.data = hfi->fw_log_mem.va;
	hfi->fw_log_blob.size = hfi->fw_log_mem.alloc_size;
	debugfs_create_blob("fw_trace_raw", 0400, hfi->dbg_root, &hfi->fw_trace_blob);
	debugfs_create_blob("fw_log_raw", 0400, hfi->dbg_root, &hfi->fw_log_blob);

	dev_info(hfi->dev, "fw debug memory: trace iova 0x%lx, log iova 0x%lx\n",
		 hfi->fw_trace_mem.iova, hfi->fw_log_mem.iova);

	return 0;

err_trace:
	dcp_hfi_free_dbg_mem(hfi, &hfi->fw_trace_mem);

	return ret;
}

void dcp_hfi_deinit_fw_trace_mem(struct dcp_hfi *hfi)
{
	debugfs_remove_recursive(hfi->dbg_root);
	hfi->dbg_root = NULL;

	dcp_hfi_free_dbg_mem(hfi, &hfi->fw_log_mem);
	dcp_hfi_free_dbg_mem(hfi, &hfi->fw_trace_mem);
}
