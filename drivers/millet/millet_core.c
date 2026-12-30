// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/build_bug.h>
#include <linux/capability.h>
#include <linux/e404_attributes.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/stddef.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include "millet.h"

/* Compile-time ABI checks against HyperOS 4 libmillet_comm.so / millet_monitor */
static_assert(sizeof(struct millet_userconf) == 80, "millet_userconf must be 80 bytes");
static_assert(offsetof(struct millet_userconf, src_port) == 0x08, "userconf.src_port offset");
static_assert(offsetof(struct millet_userconf, dest_port) == 0x10, "userconf.dest_port offset");
static_assert(offsetof(struct millet_userconf, mod) == 0x48, "userconf.mod offset");

static_assert(sizeof(struct millet_msg) == 144, "millet_msg must be 144 bytes");
static_assert(offsetof(struct millet_msg, owner) == 0x04, "msg.owner offset");
static_assert(offsetof(struct millet_msg, msg_type) == 0x08, "msg.msg_type offset");
static_assert(offsetof(struct millet_msg, src_port) == 0x10, "msg.src_port offset");
static_assert(offsetof(struct millet_msg, dest_port) == 0x18, "msg.dest_port offset");
static_assert(offsetof(struct millet_msg, uid) == 0x20, "msg.uid offset");
static_assert(offsetof(struct millet_msg, tv_sec) == 0x28, "msg.tv_sec offset");
static_assert(offsetof(struct millet_msg, tv_nsec) == 0x30, "msg.tv_nsec offset");
static_assert(offsetof(struct millet_msg, pri) == 0x38, "msg.pri offset");
static_assert(offsetof(struct millet_msg, mod) == 0x70, "msg.mod offset");
static_assert(offsetof(struct millet_msg, mod.k_sig.killed_pid) == 0x78, "k_sig.killed_pid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.caller_uid) == 0x78, "k_binder.caller_uid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.caller_pid) == 0x7c, "k_binder.caller_pid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.caller_tid) == 0x80, "k_binder.caller_tid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.dst_pid) == 0x84, "k_binder.dst_pid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.is_oneway) == 0x88, "k_binder.is_oneway offset");
static_assert(offsetof(struct millet_msg, mod.k_binder.code) == 0x8c, "k_binder.code offset");
static_assert(offsetof(struct millet_msg, mod.k_binder_stat.pid) == 0x70, "k_binder_stat.pid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder_stat.tid) == 0x74, "k_binder_stat.tid offset");
static_assert(offsetof(struct millet_msg, mod.k_binder_stat.reason) == 0x78, "k_binder_stat.reason offset");

#define MILLET_TX_RING_SIZE	256
#define MILLET_TX_RING_MASK	(MILLET_TX_RING_SIZE - 1)

static struct sock *millet_nl_sk;
static atomic_t millet_portids[MILLET_TYPES_NUM];
static millet_recv_fn_t millet_recv_hooks[MILLET_TYPES_NUM];
static DEFINE_SPINLOCK(millet_hook_lock);

static struct millet_msg millet_tx_ring[MILLET_TX_RING_SIZE];
static unsigned int millet_tx_head;
static unsigned int millet_tx_tail;
static DEFINE_RAW_SPINLOCK(millet_tx_lock);

static atomic64_t stat_tx_sent[MILLET_TYPES_NUM];
static atomic64_t stat_tx_drop;
static atomic64_t stat_rx_loopback;
static atomic64_t stat_rx_cmd;
static atomic64_t stat_nl_err;

static void millet_tx_work_fn(struct work_struct *work);
static DECLARE_WORK(millet_tx_work, millet_tx_work_fn);

static bool millet_is_active(void)
{
	return e404_data.dtbo_type == 2;
}

static bool millet_valid_type(enum millet_type type)
{
	return type > O_TYPE && type < MILLET_TYPES_NUM;
}

int millet_register_recv_hook(enum millet_type type, millet_recv_fn_t fn)
{
	unsigned long flags;

	if (!millet_valid_type(type))
		return -EINVAL;

	spin_lock_irqsave(&millet_hook_lock, flags);
	millet_recv_hooks[type] = fn;
	spin_unlock_irqrestore(&millet_hook_lock, flags);
	return 0;
}

void millet_unregister_recv_hook(enum millet_type type)
{
	unsigned long flags;

	if (!millet_valid_type(type))
		return;

	spin_lock_irqsave(&millet_hook_lock, flags);
	millet_recv_hooks[type] = NULL;
	spin_unlock_irqrestore(&millet_hook_lock, flags);
}

u32 millet_get_portid(enum millet_type owner)
{
	if (!millet_valid_type(owner))
		return 0;
	return (u32)atomic_read(&millet_portids[owner]);
}

enum millet_type millet_get_any_active_owner(void)
{
	static const enum millet_type pref[] = { PKG_TYPE, BINDER_TYPE, SIG_TYPE };
	int i;

	for (i = 0; i < ARRAY_SIZE(pref); i++) {
		if (millet_get_portid(pref[i]) != 0)
			return pref[i];
	}
	return O_TYPE;
}

static int millet_nl_unicast_now(const struct millet_msg *msg, u32 portid)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	struct sock *sk = READ_ONCE(millet_nl_sk);
	int ret;

	if (!sk || !portid)
		return -ENOTCONN;

	skb = nlmsg_new(sizeof(*msg), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, NLMSG_DONE, sizeof(*msg), 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	memcpy(nlmsg_data(nlh), msg, sizeof(*msg));
	ret = netlink_unicast(sk, skb, portid, MSG_DONTWAIT);
	if (ret < 0) {
		atomic64_inc(&stat_nl_err);
		if (ret == -ECONNREFUSED) {
			/* Receiver exited; clear stale portid */
			if (millet_valid_type(msg->owner))
				atomic_cmpxchg(&millet_portids[msg->owner], portid, 0);
		}
		return ret;
	}

	if (millet_valid_type(msg->type))
		atomic64_inc(&stat_tx_sent[msg->type]);
	return 0;
}

static void millet_tx_work_fn(struct work_struct *work)
{
	struct millet_msg msg;
	unsigned long flags;
	bool has_msg;
	u32 portid;

	for (;;) {
		raw_spin_lock_irqsave(&millet_tx_lock, flags);
		if (millet_tx_head != millet_tx_tail) {
			msg = millet_tx_ring[millet_tx_tail & MILLET_TX_RING_MASK];
			millet_tx_tail++;
			has_msg = true;
		} else {
			has_msg = false;
		}
		raw_spin_unlock_irqrestore(&millet_tx_lock, flags);

		if (!has_msg)
			break;

		portid = millet_get_portid(msg.owner);
		if (!portid)
			continue;

		millet_nl_unicast_now(&msg, portid);
	}
}

int millet_sendmsg(const struct millet_msg *msg)
{
	unsigned long flags;

	if (!msg || !millet_valid_type(msg->type) || !millet_valid_type(msg->owner))
		return -EINVAL;

	if (!millet_get_portid(msg->owner))
		return -ENOTCONN;

	raw_spin_lock_irqsave(&millet_tx_lock, flags);
	if ((millet_tx_head - millet_tx_tail) >= MILLET_TX_RING_SIZE) {
		raw_spin_unlock_irqrestore(&millet_tx_lock, flags);
		atomic64_inc(&stat_tx_drop);
		return -ENOBUFS;
	}
	millet_tx_ring[millet_tx_head & MILLET_TX_RING_MASK] = *msg;
	millet_tx_head++;
	raw_spin_unlock_irqrestore(&millet_tx_lock, flags);

	queue_work(system_highpri_wq, &millet_tx_work);
	return 0;
}

static void millet_handle_loopback(enum millet_type owner, u32 src_pid)
{
	struct millet_msg reply;

	atomic_set(&millet_portids[owner], (int)src_pid);
	atomic64_inc(&stat_rx_loopback);
	millet_dbg("loopback registered owner=%d pid=%u\n", owner, src_pid);

	millet_fill_common(&reply, owner, owner, LOOPBACK_MSG, 0);
	/*
	 * Queue the reply through the TX workqueue instead of allocating and
	 * unicasting directly from the Netlink input callback.
	 */
	millet_sendmsg(&reply);

	/* Once the core monitor sockets are registered, trigger initial handshake */
	if (millet_get_portid(SIG_TYPE) &&
	    millet_get_portid(BINDER_TYPE) &&
	    millet_get_portid(PKG_TYPE))
		millet_hs_notify_online();
}

static bool millet_nl_caller_allowed(const struct sk_buff *skb)
{
	const struct scm_creds *creds = NETLINK_CREDS(skb);

	if (uid_eq(creds->uid, GLOBAL_ROOT_UID) ||
	    uid_eq(creds->uid, KUIDT_INIT(1000)))
		return true;

	return capable(CAP_NET_ADMIN);
}

static void millet_nl_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;
	struct millet_userconf uc;
	millet_recv_fn_t fn = NULL;
	unsigned long flags;

	if (!skb || skb->len < nlmsg_total_size(sizeof(uc)))
		return;

	if (!millet_nl_caller_allowed(skb)) {
		millet_dbg("rejected netlink sender uid=%u\n",
			   from_kuid_munged(&init_user_ns,
					    NETLINK_CREDS(skb)->uid));
		return;
	}

	nlh = nlmsg_hdr(skb);
	if (nlmsg_len(nlh) < sizeof(uc))
		return;

	memcpy(&uc, nlmsg_data(nlh), sizeof(uc));

	if (uc.src_port != MILLET_USER_ID || uc.dest_port != MILLET_KERNEL_ID) {
		millet_dbg("bad port magic src=0x%llx dst=0x%llx\n",
			   uc.src_port, uc.dest_port);
		return;
	}

	if (!millet_valid_type(uc.owner))
		return;

	if (uc.msg_type == LOOPBACK_MSG) {
		/*
		 * Register the portid the kernel assigned to the sender's
		 * socket, not nlh->nlmsg_pid: the header is copied verbatim
		 * from userspace, so trusting it lets any allowed sender
		 * redirect this owner's events to an arbitrary socket (or
		 * steal the registration from the real monitor).
		 */
		millet_handle_loopback(uc.owner, NETLINK_CB(skb).portid);
		return;
	}

	if (uc.msg_type == MSG_TO_KERN) {
		atomic64_inc(&stat_rx_cmd);
		spin_lock_irqsave(&millet_hook_lock, flags);
		fn = millet_recv_hooks[uc.owner];
		spin_unlock_irqrestore(&millet_hook_lock, flags);

		if (fn)
			fn(&uc, NETLINK_CB(skb).portid);
		return;
	}
}

static int millet_stat_show(struct seq_file *m, void *v)
{
	static const char *const names[MILLET_TYPES_NUM] = {
		"NONE", "SIG", "BINDER", "BINDER_STAT", "MEM", "PKG", "HANDSHK"
	};
	int i;

	seq_printf(m, "millet_netlink_proto: %d\n", NETLINK_MILLET);
	seq_printf(m, "rx_loopback: %lld\n", (long long)atomic64_read(&stat_rx_loopback));
	seq_printf(m, "rx_cmd: %lld\n", (long long)atomic64_read(&stat_rx_cmd));
	seq_printf(m, "tx_drop: %lld\n", (long long)atomic64_read(&stat_tx_drop));
	seq_printf(m, "nl_err: %lld\n", (long long)atomic64_read(&stat_nl_err));
	seq_printf(m, "concerned_uids: %u\n", millet_pkg_concerned_count());
	for (i = 1; i < MILLET_TYPES_NUM; i++) {
		seq_printf(m, "type[%d:%-11s] portid=%-8u tx_sent=%lld\n",
			   i, names[i], millet_get_portid(i),
			   (long long)atomic64_read(&stat_tx_sent[i]));
	}
	return 0;
}

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = millet_nl_recv,
	};
	struct proc_dir_entry *proc;
	int ret;
	int i;

	if (!millet_is_active()) {
		pr_info("millet: inactive (dtbo_type=%d)\n",
			e404_data.dtbo_type);
		return 0;
	}

	millet_nl_sk = netlink_kernel_create(&init_net, NETLINK_MILLET, &cfg);
	if (!millet_nl_sk) {
		pr_err("millet: failed to create netlink socket proto=%d\n",
		       NETLINK_MILLET);
		return -ENOMEM;
	}

	ret = millet_hs_init();
	if (ret) {
		pr_err("millet: hs init failed: %d\n", ret);
		goto err_hs;
	}

	ret = millet_binder_init();
	if (ret) {
		pr_err("millet: binder init failed: %d\n", ret);
		goto err_binder;
	}

	ret = millet_sig_init();
	if (ret) {
		pr_err("millet: sig init failed: %d\n", ret);
		goto err_sig;
	}

	ret = millet_pkg_init();
	if (ret) {
		pr_err("millet: pkg init failed: %d\n", ret);
		goto err_pkg;
	}

	proc = proc_create_single("millet_stat", 0444, NULL, millet_stat_show);
	if (!proc) {
		pr_err("millet: failed to create /proc/millet_stat\n");
		ret = -ENOMEM;
		goto err_proc;
	}

	pr_info("millet: initialized (netlink proto=%d)\n", NETLINK_MILLET);
	return 0;

err_proc:
	millet_pkg_exit();
err_pkg:
	millet_sig_exit();
err_sig:
	millet_binder_exit();
err_binder:
	millet_hs_exit();
err_hs:
	cancel_work_sync(&millet_tx_work);
	for (i = 0; i < MILLET_TYPES_NUM; i++)
		atomic_set(&millet_portids[i], 0);
	netlink_kernel_release(millet_nl_sk);
	millet_nl_sk = NULL;
	return ret;
}
late_initcall(millet_init);
