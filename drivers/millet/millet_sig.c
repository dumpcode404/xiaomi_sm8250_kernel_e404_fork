// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <linux/uidgid.h>
#include <trace/hooks/signal.h>

#include "millet.h"

static bool millet_is_wakeup_signal(int sig)
{
	switch (sig) {
	case SIGKILL:
	case SIGTERM:
	case SIGABRT:
	case SIGQUIT:
	case SIGSEGV:
	case SIGBUS:
	case SIGFPE:
	case SIGILL:
	case SIGSYS:
	case SIGCONT:
		return true;
	default:
		return false;
	}
}

static void millet_vh_do_send_sig_info(void *data,
				       int sig,
				       struct task_struct *killer,
				       struct task_struct *dst)
{
	struct millet_msg msg;
	u32 uid;

	if (!dst || !millet_is_wakeup_signal(sig))
		return;

	if (!millet_is_task_frozen(dst))
		return;

	rcu_read_lock();
	uid = from_kuid_munged(&init_user_ns, __task_cred(dst)->uid);
	rcu_read_unlock();

	if (uid < 10000)
		return;

	millet_fill_common(&msg, SIG_TYPE, SIG_TYPE, MSG_TO_USER, uid);
	msg.pri[0] = (u64)sig;
	msg.mod.k_sig.killed_pid = task_tgid_nr(dst);
	millet_sendmsg(&msg);
}

int millet_sig_init(void)
{
	return register_trace_android_vh_do_send_sig_info(
		millet_vh_do_send_sig_info, NULL);
}

void millet_sig_exit(void)
{
	unregister_trace_android_vh_do_send_sig_info(
		millet_vh_do_send_sig_info, NULL);
}
