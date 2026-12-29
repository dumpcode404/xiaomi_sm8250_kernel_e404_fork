// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/uidgid.h>
#include <net/inet_hashtables.h>
#include <net/inet6_hashtables.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <net/tcp.h>

#include "millet.h"

#define MILLET_MAX_CONCERNED_UIDS	256
#define MILLET_PKG_RATELIMIT_MS		1000

struct millet_uid_entry {
	u32 uid;
	unsigned long last_report_jiffies;
};

static struct millet_uid_entry concerned_uids[MILLET_MAX_CONCERNED_UIDS];
static unsigned int concerned_count;
static atomic_t concerned_count_fast = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(concerned_lock);

unsigned int millet_pkg_concerned_count(void)
{
	return (unsigned int)atomic_read(&concerned_count_fast);
}

static void millet_pkg_add_uid(u32 uid)
{
	unsigned long flags;
	unsigned int i;

	if (uid < 10000)
		return;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			concerned_uids[i].last_report_jiffies = 0;
			spin_unlock_irqrestore(&concerned_lock, flags);
			return;
		}
	}
	if (concerned_count < MILLET_MAX_CONCERNED_UIDS) {
		concerned_uids[concerned_count].uid = uid;
		concerned_uids[concerned_count].last_report_jiffies = 0;
		concerned_count++;
		atomic_set(&concerned_count_fast, (int)concerned_count);
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
	millet_dbg("pkg add uid=%u (total=%u)\n", uid, millet_pkg_concerned_count());
}

static void millet_pkg_del_uid(u32 uid)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			concerned_count--;
			if (i < concerned_count)
				concerned_uids[i] = concerned_uids[concerned_count];
			atomic_set(&concerned_count_fast, (int)concerned_count);
			break;
		}
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
	millet_dbg("pkg del uid=%u (total=%u)\n", uid, millet_pkg_concerned_count());
}

static void millet_pkg_clear_uids(void)
{
	unsigned long flags;

	spin_lock_irqsave(&concerned_lock, flags);
	concerned_count = 0;
	atomic_set(&concerned_count_fast, 0);
	spin_unlock_irqrestore(&concerned_lock, flags);
	millet_dbg("pkg clear all uids\n");
}

static void millet_pkg_recv(const struct millet_userconf *uc, u32 src_pid)
{
	(void)src_pid;
	switch (uc->mod.pkg.cmd) {
	case PKG_CMD_ADD_UID:
		millet_pkg_add_uid(uc->mod.pkg.uid);
		break;
	case PKG_CMD_DEL_UID:
		millet_pkg_del_uid(uc->mod.pkg.uid);
		break;
	case PKG_CMD_CLEAR_ALL_UID:
		millet_pkg_clear_uids();
		break;
	default:
		/* nAddCoreID / nDeleteCoreID or future subcommands */
		millet_dbg("pkg ignored cmd=%u arg=%u\n",
			   uc->mod.pkg.cmd, uc->mod.pkg.uid);
		break;
	}
}

#ifdef CONFIG_MILLET_PKG_NETFILTER
static bool millet_pkg_check_and_stamp(u32 uid)
{
	unsigned long flags;
	unsigned long now = jiffies;
	unsigned int i;
	bool should_report = false;

	spin_lock_irqsave(&concerned_lock, flags);
	for (i = 0; i < concerned_count; i++) {
		if (concerned_uids[i].uid == uid) {
			if (!concerned_uids[i].last_report_jiffies ||
			    time_after_eq(now, concerned_uids[i].last_report_jiffies +
					  msecs_to_jiffies(MILLET_PKG_RATELIMIT_MS))) {
				concerned_uids[i].last_report_jiffies = now;
				should_report = true;
			}
			break;
		}
	}
	spin_unlock_irqrestore(&concerned_lock, flags);
	return should_report;
}

static struct sock *millet_lookup_sk(struct sk_buff *skb, u8 pf, bool *refcounted)
{
	struct sock *sk;

	*refcounted = false;
	sk = skb_to_full_sk(skb);
	if (sk)
		return sk;

	if (pf == NFPROTO_IPV4) {
		const struct iphdr *iph = ip_hdr(skb);
		int thoff;

		if (!iph || iph->protocol != IPPROTO_TCP)
			return NULL;
		thoff = iph->ihl * 4;
		if (pskb_may_pull(skb, thoff + sizeof(struct tcphdr))) {
			const struct tcphdr *th = (const struct tcphdr *)(skb->data + thoff);
			sk = __inet_lookup_skb(&tcp_hashinfo, skb, thoff,
					       th->source, th->dest, 0, refcounted);
		}
	} else if (pf == NFPROTO_IPV6) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);
		int thoff = sizeof(struct ipv6hdr);

		if (!ip6h || ip6h->nexthdr != IPPROTO_TCP)
			return NULL;
		if (pskb_may_pull(skb, thoff + sizeof(struct tcphdr))) {
			const struct tcphdr *th = (const struct tcphdr *)(skb->data + thoff);
			int iif = skb->dev ? skb->dev->ifindex : 0;
			sk = __inet6_lookup_skb(&tcp_hashinfo, skb, thoff,
						th->source, th->dest, iif, 0,
						refcounted);
		}
	}

	return sk;
}

static unsigned int millet_nf_local_in(void *priv,
				       struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	struct sock *sk;
	bool refcounted = false;
	u32 uid;

	if (likely(atomic_read(&concerned_count_fast) == 0))
		return NF_ACCEPT;

	sk = millet_lookup_sk(skb, state->pf, &refcounted);
	if (!sk)
		return NF_ACCEPT;

	if (sk_fullsock(sk)) {
		uid = from_kuid_munged(&init_user_ns, sk->sk_uid);
		if (uid >= 10000 && millet_pkg_check_and_stamp(uid)) {
			struct millet_msg msg;

			millet_fill_common(&msg, PKG_TYPE, PKG_TYPE,
					   MSG_TO_USER, uid);
			millet_sendmsg(&msg);
		}
	}

	if (refcounted)
		sock_gen_put(sk);

	return NF_ACCEPT;
}

static const struct nf_hook_ops millet_nf_ops[] = {
	{
		.hook = millet_nf_local_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_LAST,
	},
	{
		.hook = millet_nf_local_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_LAST,
	},
};
#endif

int millet_pkg_init(void)
{
	int ret;

	ret = millet_register_recv_hook(PKG_TYPE, millet_pkg_recv);
	if (ret)
		return ret;

#ifdef CONFIG_MILLET_PKG_NETFILTER
	ret = nf_register_net_hooks(&init_net, millet_nf_ops,
				    ARRAY_SIZE(millet_nf_ops));
	if (ret) {
		millet_unregister_recv_hook(PKG_TYPE);
		return ret;
	}
#endif
	return 0;
}

void millet_pkg_exit(void)
{
#ifdef CONFIG_MILLET_PKG_NETFILTER
	nf_unregister_net_hooks(&init_net, millet_nf_ops,
				ARRAY_SIZE(millet_nf_ops));
#endif
	millet_unregister_recv_hook(PKG_TYPE);
}
