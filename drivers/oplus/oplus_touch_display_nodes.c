// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oplus touchpanel/display proc nodes for ColorOS ports.
 *
 * The ColorOS touch/display services probe these proc paths at
 * startup (and complain loudly in logcat when they are missing).
 * The nodes are backed by per-node buffers: writes are stored and
 * reads return the last value written (default "0\n"), until a
 * real driver backing (FocalTech game-touch sysfs, techpack
 * display exposure) is wired up behind them.
 */

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

struct oplus_td_node {
	char *name;
	char buf[64];
};

static ssize_t td_read(struct file *file, char __user *buf, size_t count,
		   loff_t *ppos)
{
	struct oplus_td_node *node = PDE_DATA(file_inode(file));

	return simple_read_from_buffer(buf, count, ppos, node->buf,
				       strlen(node->buf));
}

static ssize_t td_write(struct file *file, const char __user *buf,
			size_t count, loff_t *ppos)
{
	struct oplus_td_node *node = PDE_DATA(file_inode(file));
	size_t len = min(count, sizeof(node->buf) - 1);

	if (copy_from_user(node->buf, buf, len))
		return -EFAULT;
	node->buf[len] = '\0';
	return count;
}

static const struct file_operations td_fops = {
	.owner = THIS_MODULE,
	.read = td_read,
	.write = td_write,
	.llseek = default_llseek,
};

static struct oplus_td_node touch_nodes[] = {
	{ .name = "game_touch_opt", .buf = "0\n" },
	{ .name = "edge_touch_opt", .buf = "0\n" },
	{ .name = "palm_rejection", .buf = "0\n" },
	{ .name = "touch_sensitivity", .buf = "0\n" },
	{ .name = "charging_touch_opt", .buf = "0\n" },
};

static struct oplus_td_node display_nodes[] = {
	{ .name = "adfr", .buf = "0\n" },
	{ .name = "dimlayer", .buf = "0\n" },
	{ .name = "seed", .buf = "0\n" },
	{ .name = "hbm", .buf = "0\n" },
	{ .name = "dc_dimming", .buf = "0\n" },
};

static void td_create_nodes(struct proc_dir_entry *parent,
			    struct oplus_td_node *nodes, int count)
{
	struct proc_dir_entry *p;
	int i;

	for (i = 0; i < count; i++) {
		p = proc_create_data(nodes[i].name, 0666, parent,
				     &td_fops, &nodes[i]);
		if (!p)
			pr_warn("oplus_td: proc_create %s failed\n",
				nodes[i].name);
	}
}

static int __init oplus_td_nodes_init(void)
{
	struct proc_dir_entry *touchpanel, *display;

	touchpanel = proc_mkdir("touchpanel", NULL);
	if (touchpanel)
		td_create_nodes(touchpanel, touch_nodes,
				ARRAY_SIZE(touch_nodes));

	display = proc_mkdir("oplus_display", NULL);
	if (display)
		td_create_nodes(display, display_nodes,
				ARRAY_SIZE(display_nodes));

	return 0;
}
module_init(oplus_td_nodes_init);

MODULE_DESCRIPTION("Oplus touchpanel/display proc nodes for ColorOS ports");
MODULE_LICENSE("GPL v2");
