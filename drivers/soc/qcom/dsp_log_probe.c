// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * Debug probe: where could a DSP (ADSP/CDSP) expose a log ring buffer to the
 * host kernel?
 *
 * debugfs/dsp_log_probe/report, generated on every read:
 *   1. each remoteproc node: status, memory-region carveouts (from DT only,
 *      the carveouts are never mapped or read, they are no-map and may be xPU
 *      protected once the DSP is authenticated), rproc state, resource table
 *   2. SMEM items per host partition that exist, with an ASCII preview, so
 *      log like items written by the DSP can be spotted
 */

#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/remoteproc.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>

#define DSP_PROBE_SMEM_ITEMS	512
#define DSP_PROBE_SMEM_HOSTS	8
#define DSP_PROBE_PREVIEW	48

static const char *const rproc_state_str[] = {
	"OFFLINE", "SUSPENDED", "RUNNING", "CRASHED", "DELETED", "ATTACHED", "DETACHED",
};

static void dsp_probe_rproc(struct seq_file *s, struct device_node *np)
{
	struct resource res;
	struct rproc *rproc;
	int i, n;

	seq_printf(s, "[%pOFn] %pOF available=%d\n", np, np, of_device_is_available(np));

	n = of_count_phandle_with_args(np, "memory-region", NULL);
	for (i = 0; i < n; i++) {
		struct device_node *mr = of_parse_phandle(np, "memory-region", i);

		if (mr && !of_address_to_resource(mr, 0, &res))
			seq_printf(s, "  memory-region[%d] %pOFn %pR\n", i, mr, &res);
		of_node_put(mr);
	}

	if (!np->phandle || !of_device_is_available(np))
		return;

	rproc = rproc_get_by_phandle(np->phandle);
	if (!rproc) {
		seq_puts(s, "  rproc: not registered yet\n");
		return;
	}

	seq_printf(s, "  rproc %s: state=%s table_ptr=%s has_iommu=%d\n", rproc->name,
		   rproc->state < ARRAY_SIZE(rproc_state_str) ?
		   rproc_state_str[rproc->state] : "?",
		   rproc->table_ptr ? "yes (trace resource possible)" : "none",
		   rproc->has_iommu);
	rproc_put(rproc);
}

static void dsp_probe_smem(struct seq_file *s)
{
	unsigned int host, item, i;
	size_t nz, j;
	int found = 0;

	seq_puts(s, "\nSMEM items (host -1 = global):\n");

	for (host = 0; host <= DSP_PROBE_SMEM_HOSTS; host++) {
		unsigned int h = host == DSP_PROBE_SMEM_HOSTS ? QCOM_SMEM_HOST_ANY : host;

		for (item = 0; item < DSP_PROBE_SMEM_ITEMS; item++) {
			size_t size = 0;
			const u8 *p = qcom_smem_get(h, item, &size);
			size_t n;

			if (IS_ERR_OR_NULL(p))
				continue;

			n = min_t(size_t, size, DSP_PROBE_PREVIEW);
			for (i = 0; i < n && isprint(p[i]); i++)
				;

			for (nz = 0, j = 0; j < size; j++)
				nz += !!p[j];

			seq_printf(s, "  host=%d item=%u size=%zu nonzero=%zu", (int)h, item, size, nz);
			if (i >= 8)
				seq_printf(s, " ascii=\"%.*s\"", (int)i, p);
			seq_printf(s, " hex=%*phN\n", (int)min_t(size_t, size, 32), p);
			found++;
		}
	}

	seq_printf(s, "%d items found\n", found);
}

static int dsp_probe_show(struct seq_file *s, void *unused)
{
	struct device_node *np;

	for_each_node_by_name(np, "remoteproc")
		dsp_probe_rproc(s, np);

	dsp_probe_smem(s);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dsp_probe);

/* SMEM items to dump in full (non-zero 16 byte rows only): host 2 = ADSP, 5 = CDSP */
static const struct { unsigned int host, item; } dump_items[] = {
	{ 2, 470 }, { 5, 470 },
};

static int dsp_dump_show(struct seq_file *s, void *unused)
{
	size_t size, off;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dump_items); i++) {
		const u8 *p = qcom_smem_get(dump_items[i].host, dump_items[i].item, &size);

		if (IS_ERR_OR_NULL(p)) {
			seq_printf(s, "host=%u item=%u: not found\n",
				   dump_items[i].host, dump_items[i].item);
			continue;
		}

		seq_printf(s, "host=%u item=%u size=%zu\n",
			   dump_items[i].host, dump_items[i].item, size);
		for (off = 0; off < size; off += 16) {
			size_t n = min_t(size_t, 16, size - off);

			if (!memchr_inv(p + off, 0, n))
				continue;
			seq_printf(s, "%05zx: ", off);
			seq_hex_dump(s, "", DUMP_PREFIX_NONE, 16, 1, p + off, n, true);
		}
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dsp_dump);

static int __init dsp_log_probe_init(void)
{
	struct dentry *dir = debugfs_create_dir("dsp_log_probe", NULL);

	debugfs_create_file("report", 0444, dir, NULL, &dsp_probe_fops);
	debugfs_create_file("dump", 0444, dir, NULL, &dsp_dump_fops);

	return 0;
}
late_initcall(dsp_log_probe_init);
