// SPDX-License-Identifier: GPL-2.0-only
#include <linux/workqueue.h>

#include "millet.h"

static void millet_hs_send(void)
{
	struct millet_msg msg;
	enum millet_type owner = millet_get_any_active_owner();

	if (owner == O_TYPE)
		return;

	/*
	 * Send HANDSHK_TYPE over an active monitor socket (owner=PKG/BINDER/SIG)
	 * so libmillet_comm validates msg.owner == active_type and millet_monitor
	 * dispatches msg.type == HANDSHK_TYPE (registerMonitor + reportLoopOnce).
	 */
	millet_fill_common(&msg, HANDSHK_TYPE, owner, MSG_TO_USER, 0);
	millet_sendmsg(&msg);
}

static void millet_hs_online_work_fn(struct work_struct *work)
{
	millet_hs_send();
}

static DECLARE_DELAYED_WORK(millet_hs_online_work, millet_hs_online_work_fn);

void millet_hs_notify_online(void)
{
	/* Give GreezeManagerService a moment to publish if still booting */
	mod_delayed_work(system_wq, &millet_hs_online_work, msecs_to_jiffies(2000));
}

static void millet_hs_recv(const struct millet_userconf *uc, u32 src_pid)
{
	millet_dbg("hs recv loop_once from pid=%u\n", src_pid);
	millet_hs_send();
}

int millet_hs_init(void)
{
	return millet_register_recv_hook(HANDSHK_TYPE, millet_hs_recv);
}

void millet_hs_exit(void)
{
	cancel_delayed_work_sync(&millet_hs_online_work);
	millet_unregister_recv_hook(HANDSHK_TYPE);
}
