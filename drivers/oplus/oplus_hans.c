// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus HANS (ofreezer) generic netlink endpoint for ColorOS/OxygenOS ports.
 *
 * Based on the vendor implementation in
 * OnePlusOSS android_kernel_modules_and_devicetree_oneplus_sm8550
 * (vendor/oplus/kernel/hans/hans.c, Kun Zhou / Qingxin Guo): the
 * "oplus_hans" generic netlink family used for the LOOP_BACK
 * handshake with the native freezer daemon.  The binder/signal
 * vendor hooks and the netfilter packet hooks of the 5.15 module
 * are not ported (no android_vh hook infrastructure on 4.19);
 * PKG / FROZEN_TRANS messages are accepted and logged only, which
 * is sufficient for the daemon handshake and cpuctl version check.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/skbuff.h>
#include <net/sock.h>
#include <net/genetlink.h>

#define NETLINK_PORT_HANS	(0x15356)
#define PRINT_LIMIT		(1000)
#define CPUCTL_VERSION		(2)
#define HANS_USE_CGRPV2		(-99)
#define CHECK_KERN_SUPPORT_CGRPV2 (-8000)
#define INTERFACETOKEN_BUFF_SIZE (140)

#define HANS_FAMILY		"oplus_hans"
#define HANS_FAMILY_VERSION	1
#define HANS_ATTR_MSG_MAX	1
#define HANS_CMD_GENL		1
#define HANS_ATTR_MSG_GENL	1

#define NLA_DATA(na) ((char *)((char *)(na) + NLA_HDRLEN))
#define NLA_PAYLOAD(len) ((len) - NLA_HDRLEN)

enum message_type {
	ASYNC_BINDER,
	SYNC_BINDER,
	FROZEN_TRANS,
	SIGNAL,
	PKG,
	SYNC_BINDER_CPUCTL,
	SIGNAL_CPUCTL,
	CPUCTL_TRANS,
	LOOP_BACK,
	TYPE_MAX
};

struct hans_message {
	int type;
	int port;
	int caller_uid;
	int caller_pid;
	int target_pid;
	int target_uid;
	int pkg_cmd;
	int code;
	char rpc_name[INTERFACETOKEN_BUFF_SIZE];
	int persistent;
};

static atomic_t hans_deamon_port;
static unsigned long log_jiffies;

static int hans_handler(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops hans_genl_ops[] = {
	{
		.cmd = HANS_CMD_GENL,
		.flags = 0,
		.doit = hans_handler,
		.dumpit = NULL,
	},
};

static struct genl_family hans_genl_family = {
	.hdrsize = 0,
	.name = HANS_FAMILY,
	.version = HANS_FAMILY_VERSION,
	.maxattr = HANS_ATTR_MSG_MAX,
	.ops = hans_genl_ops,
	.n_ops = ARRAY_SIZE(hans_genl_ops),
};

static int hans_report(enum message_type type, int caller_pid,
		       int caller_uid, int target_pid, int target_uid,
		       const char *rpc_name, int code)
{
	struct hans_message data;
	struct sk_buff *skb = NULL;
	void *head;
	int ret;

	if (atomic_read(&hans_deamon_port) == -1)
		return -1;
	if (type >= TYPE_MAX)
		return -1;

	skb = genlmsg_new(nla_total_size(sizeof(data)), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, (pid_t)atomic_read(&hans_deamon_port), 0,
			   &hans_genl_family, 0, HANS_CMD_GENL);
	if (!head) {
		kfree_skb(skb);
		return -ENOMEM;
	}

	memset(&data, 0, sizeof(data));
	data.type = type;
	data.port = NETLINK_PORT_HANS;
	data.caller_pid = caller_pid;
	data.caller_uid = caller_uid;
	data.target_pid = target_pid;
	data.target_uid = target_uid;
	data.pkg_cmd = -1;
	data.code = code;
	strlcpy(data.rpc_name, rpc_name, sizeof(data.rpc_name));

	ret = nla_put(skb, HANS_ATTR_MSG_GENL, sizeof(data), &data);
	if (ret) {
		kfree_skb(skb);
		return ret;
	}

	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb,
			      (u32)atomic_read(&hans_deamon_port));
	if (ret < 0)
		pr_err("oplus_hans: genlmsg_unicast failed! err = %d\n", ret);

	return ret;
}

static void hans_kern_support_cgrpv2(void)
{
	/* Notify the framework that the kernel supports cgroupv2. */
	hans_report(PKG, -1, -1, -1, -1, "PKG", HANS_USE_CGRPV2);
}

static int hans_handler(struct sk_buff *skb, struct genl_info *info)
{
	struct hans_message *data;
	struct nlattr *nla;
	unsigned int len = 0;

	if (!skb)
		return -1;

	nla = genlmsg_data(info->genlhdr);
	if (!nla_ok(nla, genlmsg_len(info->genlhdr)))
		return -1;
	if (nla->nla_type != HANS_ATTR_MSG_GENL)
		return -1;

	len = NLA_PAYLOAD(nla->nla_len);
	data = (struct hans_message *)NLA_DATA(nla);

	/* ofreezer 1.0 messages lack the trailing 'persistent' int. */
	if (len < (sizeof(struct hans_message) - sizeof(int))) {
		pr_err("%s: hans_message len check failed! len = %d\n",
		       __func__, len);
		return -1;
	}
	if (data->port < 0) {
		pr_err("%s: portid = %d invalid!\n", __func__, data->port);
		return -1;
	}
	if (data->type >= TYPE_MAX) {
		pr_err("%s: type = %d invalid!\n", __func__, data->type);
		return -1;
	}
	if (atomic_read(&hans_deamon_port) == -1 && data->type != LOOP_BACK) {
		pr_err("%s: handshake not setup, type = %d!\n",
		       __func__, data->type);
		return -1;
	}

	switch (data->type) {
	case LOOP_BACK:
		atomic_set(&hans_deamon_port, data->port);
		hans_report(LOOP_BACK, -1, -1, -1, -1, "loop back",
			    CPUCTL_VERSION);
		pr_info("%s: --> LOOP_BACK, port = %d\n", __func__, data->port);
		hans_kern_support_cgrpv2();
		break;

	case PKG:
		/* No netfilter packet hooks on 4.19: accept and log. */
		if (printk_timed_ratelimit(&log_jiffies, PRINT_LIMIT))
			pr_info("%s: --> PKG, uid = %d, pkg_cmd = %d\n",
				__func__, data->target_uid, data->pkg_cmd);
		break;

	case FROZEN_TRANS:
	case CPUCTL_TRANS:
		if (CHECK_KERN_SUPPORT_CGRPV2 == data->target_uid) {
			hans_kern_support_cgrpv2();
		} else if (printk_timed_ratelimit(&log_jiffies, PRINT_LIMIT)) {
			/* No binder/signal hooks on 4.19: accept and log. */
			pr_info("%s: --> FROZEN_TRANS, uid = %d\n",
				__func__, data->target_uid);
		}
		break;

	default:
		pr_err("%s: hans_message type invalid %d\n",
		       __func__, data->type);
		break;
	}

	return 0;
}

static int __init oplus_hans_init(void)
{
	atomic_set(&hans_deamon_port, -1);

	if (genl_register_family(&hans_genl_family) != 0) {
		pr_err("oplus_hans: genl_register_family failed\n");
		return -1;
	}

	pr_info("oplus_hans: initialized\n");
	return 0;
}
device_initcall(oplus_hans_init);
