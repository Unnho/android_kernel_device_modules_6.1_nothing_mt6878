// SPDX-License-Identifier: GPL-2.0
/*
 * cpufreq-dbg-lite.c - eem debug driver
 *
 * Copyright (c) 2020 MediaTek Inc.
 * Tungchen Shih <tungchen.shih@mediatek.com>
 */

/* system includes */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include "../mcupm/include/mcupm_driver.h"
#include "../mcupm/include/mcupm_ipi_id.h"
#include "cpufreq-dbg-lite.h"
#if IS_ENABLED(CONFIG_MTK_CPUFREQ_SUGOV_EXT)
#include "sugov/cpufreq.h"
#endif

#ifdef pr_fmt
#undef pr_fmt
#endif
#define pr_fmt(fmt) "[cpudvfs]: " fmt

/*
 * CPU DVFS tables shared with drivers/cpufreq/mediatek-cpufreq-hw_main.c.
 * The boot chain (LK/firmware) fills these tables before Linux starts; the
 * kernel normally only reads them. Layout taken from that driver and from
 * drivers/misc/mediatek/sched/mtk_energy_model/v2/energy_model.h.
 */
#define CSRAM_LUT_OFF			0x10
#define CSRAM_CLUSTER_SIZE		0x120
#define CSRAM_FREQ_SCALING_OFF		0x4cc
#define LUT_MAX_ENTRIES			32
#define LUT_FREQ_MASK			0xFFF
#define CLUSTER_VOLT_SIZE		0x84
#define MTK_MAX_CLUSTERS		2

static void __iomem *csram_base;
static void __iomem *curve_adj_base;

/*
 * Off by default: writing a LUT entry without the matching voltage/PLL update
 * is an unsupported experiment and can hang or damage the SoC. See README.md
 * in /root/tetris/droidspaces-cpu-oc before enabling.
 */
static bool allow_lut_write;
module_param(allow_lut_write, bool, 0644);
MODULE_PARM_DESC(allow_lut_write,
	"Allow /proc/cpudvfs/lut writes (unsupported, can hang the SoC; default 0)");

u32 *g_cpufreq_debug;

unsigned int cpufreq_debug_cpu;
unsigned int user_ctrl_mode;
bool dsu_ctrl_deubg_enable;

static int cpufreq_debug_proc_show(struct seq_file *m, void *v)
{
	struct cpufreq_policy *policy;

	if (cpufreq_debug_cpu >= 8) {
		seq_printf(m, "cpu%u is invalid!\n", cpufreq_debug_cpu);
		return 0;
	}

	policy = cpufreq_cpu_get(cpufreq_debug_cpu);
	if (policy == NULL) {
		seq_printf(m, "policy of cpu%u is null!\n", cpufreq_debug_cpu);
		return 0;
	}

	seq_printf(m, "cpu%u freq[%u]: policy min[%u] max[%u], cpuinfo min[%u] max[%u]\n",
		cpufreq_debug_cpu,
		policy->cur,
		policy->min,
		policy->max,
		policy->cpuinfo.min_freq,
		policy->cpuinfo.max_freq);
	cpufreq_cpu_put(policy);

	return 0;
}

static ssize_t cpufreq_debug_proc_write(struct file *file,
	const char __user *buffer, size_t count, loff_t *pos)
{
	int cpu = 0, min = 0, max = 0;
	unsigned long MHz;
	unsigned long mHz;
	char *buf = (char *) __get_free_page(GFP_USER);
	struct device *cpu_dev = get_cpu_device(cpu);
	struct cpufreq_policy *policy;

	if (!buf)
		return -ENOMEM;

	if (count > 255) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (sscanf(buf, "%d %d %d", &cpu, &min, &max) != 3) {
		cpufreq_debug_cpu = cpu;
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	free_page((unsigned long)buf);
	if (min <= 0 || max <= 0)
		return -EINVAL;
	MHz = max;
	mHz = min;
	MHz = MHz * 1000;
	mHz = mHz * 1000;
	dev_pm_opp_find_freq_floor(cpu_dev, &MHz);
	dev_pm_opp_find_freq_floor(cpu_dev, &mHz);

	max = (unsigned int)(MHz / 1000);
	min = (unsigned int)(mHz / 1000);

	policy = cpufreq_cpu_get(cpu);
	if (policy == NULL)
		return count;
	down_write(&policy->rwsem);
	policy->cpuinfo.max_freq = max;
	policy->cpuinfo.min_freq = min;
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
	/* cpufreq_update_limits(cpu); */
	return count;
}

PROC_FOPS_RW(cpufreq_debug);

/*
 * Read-only view of the live CPU DVFS frequency LUT kept in CSRAM.
 * Each entry is 32-bit: bits[11:0] = frequency in MHz, table is descending and
 * terminated by a duplicate frequency (same rule as the cpufreq-hw driver).
 * "freq_scaling" is CSRAM+0x4cc: 0 means the hardware uses LUT indices, non-zero
 * means the cpufreq-hw driver writes frequency values directly.
 */
static int lut_proc_show(struct seq_file *m, void *v)
{
	void __iomem *base;
	unsigned int cluster, i, data, freq, prev;

	if (!csram_base) {
		seq_puts(m, "csram not mapped\n");
		return 0;
	}

	seq_printf(m, "freq_scaling=%u\n",
		   readl((void __iomem *)((char __iomem *)csram_base +
					  CSRAM_FREQ_SCALING_OFF)));

	for (cluster = 0; cluster < MTK_MAX_CLUSTERS; cluster++) {
		base = (void __iomem *)((char __iomem *)csram_base +
					CSRAM_LUT_OFF +
					cluster * CSRAM_CLUSTER_SIZE);
		seq_printf(m, "cluster%u:", cluster);
		prev = 0;
		for (i = 0; i < LUT_MAX_ENTRIES; i++) {
			data = readl((void __iomem *)((char __iomem *)base + i * 4));
			freq = (data & LUT_FREQ_MASK) * 1000;
			if (freq == prev)
				break;
			seq_printf(m, " %u", freq);
			prev = freq;
		}
		seq_putc(m, '\n');
	}

	return 0;
}

/*
 * Read-only view of the per-OPP voltage table at the "curve-adj" block
 * (0x0c56f010 on MT6878, see mt6878.dts). One 32-bit entry per OPP, per
 * cluster, stride CLUSTER_VOLT_SIZE. Raw values are printed because the unit
 * is not documented in the kernel source; do not use them blindly.
 */
static int volt_proc_show(struct seq_file *m, void *v)
{
	unsigned int cluster, i, val;

	if (!curve_adj_base) {
		seq_puts(m, "curve-adj not mapped\n");
		return 0;
	}

	for (cluster = 0; cluster < MTK_MAX_CLUSTERS; cluster++) {
		seq_printf(m, "cluster%u:", cluster);
		for (i = 0; i < LUT_MAX_ENTRIES; i++) {
			val = readl((void __iomem *)((char __iomem *)curve_adj_base +
						    cluster * CLUSTER_VOLT_SIZE +
						    i * 4));
			seq_printf(m, " 0x%08x", val);
		}
		seq_putc(m, '\n');
	}

	return 0;
}

/*
 * Optional experimental LUT override: "cluster index freq_mhz".
 * It replaces the frequency field of an existing entry (index 0 is the highest
 * OPP). It deliberately does NOT touch the voltage table, PLL registers or the
 * cpufreq-hw policy table. After a write, rebind mediatek-cpufreq-hw (or the
 * driver must re-read the LUT) for Linux to see the new frequency; the hardware
 * may or may not accept it - reboot restores the bootloader-provided table.
 */
static ssize_t lut_proc_write(struct file *file,
			      const char __user *buffer, size_t count, loff_t *pos)
{
	char buf[64];
	unsigned int cluster, index, mhz;
	unsigned int prev_freq = 0, next_freq = 0;
	void __iomem *addr, *base;
	u32 old, new;

	if (!allow_lut_write)
		return -EPERM;
	if (!csram_base)
		return -ENODEV;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buffer, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%u %u %u", &cluster, &index, &mhz) != 3)
		return -EINVAL;
	if (cluster >= MTK_MAX_CLUSTERS || index >= LUT_MAX_ENTRIES)
		return -EINVAL;
	if (mhz == 0 || mhz > LUT_FREQ_MASK)
		return -EINVAL;

	base = (void __iomem *)((char __iomem *)csram_base +
				CSRAM_LUT_OFF + cluster * CSRAM_CLUSTER_SIZE);
	addr = (void __iomem *)((char __iomem *)base + index * 4);
	old = readl(addr);

	/* Only rewrite an entry that already exists (0 means end of table). */
	if ((old & LUT_FREQ_MASK) == 0)
		return -EINVAL;

	/* Keep the table sorted (higher index = lower frequency). */
	if (index > 0)
		prev_freq = readl((void __iomem *)((char __iomem *)base +
						   (index - 1) * 4)) &
			    LUT_FREQ_MASK;
	if (index + 1 < LUT_MAX_ENTRIES)
		next_freq = readl((void __iomem *)((char __iomem *)base +
						   (index + 1) * 4)) &
			    LUT_FREQ_MASK;
	if (index > 0 && mhz > prev_freq)
		return -EINVAL;
	if (next_freq && mhz <= next_freq)
		return -EINVAL;

	new = (old & ~LUT_FREQ_MASK) | mhz;
	writel(new, addr);

	pr_info("LUT write: cluster%u[%u] %u -> %u MHz (voltage table NOT updated)\n",
		cluster, index, old & LUT_FREQ_MASK, mhz);

	return count;
}

PROC_FOPS_RW(lut);
PROC_FOPS_RO(volt);

static int create_cpufreq_debug_fs(void)
{
	struct proc_dir_entry *dir = NULL;
	int i;

	struct pentry {
		const char *name;
		const struct proc_ops *fops;
		void *data;
	};

	const struct pentry entries[] = {
		PROC_ENTRY_DATA(cpufreq_debug),
		PROC_ENTRY(lut),
		PROC_ENTRY(volt),
	};

	/* create /proc/cpudvfs */
	dir = proc_mkdir("cpudvfs", NULL);
	if (!dir) {
		pr_info("fail to create /proc/cpudvfs @ %s()\n",
								__func__);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(entries); i++) {
		pr_info("%s created!\n", entries[i].name);
		if (!proc_create_data
			(entries[i].name, 0664,
			dir, entries[i].fops, NULL))
			pr_info("%s(), create /proc/cpudvfs/%s failed\n",
						__func__, entries[i].name);
	}
	return 0;
}

void set_cci_mode(unsigned int mode)
{
	/* mode = 0(Normal as 50%) mode = 1(Perf as 70%) */
	csram_write(OFFS_CCI_TBL_MODE, mode);
}

unsigned int cpufreq_get_cci_mode(void)
{
	unsigned int mode;

	/* Normal mode: 0, Perf mode: 1*/
	mode = csram_read(OFFS_CCI_TBL_MODE);

	if (mode > 1)
		return -1;

	return mode;
}

#if IS_ENABLED(CONFIG_MTK_PERFORMANCE_MODULE)
int cpufreq_set_cci_mode(unsigned int mode)
{
	if (mode > 1) {
		pr_info("%s: invalid input value: %d.\n", __func__, mode);
		return -EINVAL;
	}

	user_ctrl_mode = mode;
	set_cci_mode(user_ctrl_mode);
	if (dsu_ctrl_deubg_enable) {
		pr_info("%s: debug mode.\n", __func__);
		return 0;
	}

#if IS_ENABLED(CONFIG_MTK_CPUFREQ_SUGOV_EXT)
	if (user_ctrl_mode)
		set_eas_dsu_ctrl(0);
	else
		set_eas_dsu_ctrl(1);
#endif

	return 0;
}
EXPORT_SYMBOL_GPL(cpufreq_set_cci_mode);
#endif

#if IS_ENABLED(CONFIG_MTK_CPUFREQ_SUGOV_EXT)
int set_dsu_ctrl_debug(unsigned int eas_ctrl_mode, bool debug_enable)
{
	dsu_ctrl_deubg_enable = debug_enable;

	if (dsu_ctrl_deubg_enable)
		set_eas_dsu_ctrl(eas_ctrl_mode);
	else {
		if (user_ctrl_mode)
			set_eas_dsu_ctrl(0);
		else
			set_eas_dsu_ctrl(1);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(set_dsu_ctrl_debug);
#endif

static int mtk_cpudvfs_init(void)
{
	struct device_node *dvfs_node;
	struct device_node *curve_adj_node;
	struct platform_device *pdev;
	struct resource *csram_res;

	dvfs_node = of_find_node_by_name(NULL, "cpuhvfs");
	if (dvfs_node == NULL) {
		pr_info("failed to find node @ %s\n", __func__);
		return -ENODEV;
	}

	pdev = of_find_device_by_node(dvfs_node);
	if (pdev == NULL) {
		pr_info("failed to find pdev @ %s\n", __func__);
		return -EINVAL;
	}

	create_cpufreq_debug_fs();

	csram_res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!csram_res) {
		pr_notice("failed to get csram resource @ %s\n", __func__);
		return -ENODEV;
	}
	csram_base = ioremap(csram_res->start, resource_size(csram_res));
	if (csram_base == NULL) {
		pr_notice("failed to map csram_base @ %s\n", __func__);
		return -EINVAL;
	}

	curve_adj_node = of_parse_phandle(dvfs_node, "curve-adj-base", 0);
	if (curve_adj_node) {
		curve_adj_base = of_iomap(curve_adj_node, 0);
		of_node_put(curve_adj_node);
		if (!curve_adj_base)
			pr_notice("failed to map curve_adj_base @ %s\n", __func__);
	}

	dsu_ctrl_deubg_enable = false;
	user_ctrl_mode = 0;

	return 0;
}
module_init(mtk_cpudvfs_init);

static void mtk_cpudvfs_exit(void)
{
}
module_exit(mtk_cpudvfs_exit);

MODULE_DESCRIPTION("MTK CPU DVFS Platform Driver Helper v0.1.1");
MODULE_AUTHOR("Tungchen Shih <tungchen.shih@mediatek.com>");
MODULE_LICENSE("GPL v2");
