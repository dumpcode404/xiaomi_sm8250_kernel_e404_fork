// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/uidgid.h>
#include <uapi/linux/android/binder.h>
#include <trace/hooks/binder.h>

#include "binder_internal.h"
#include "millet.h"

static struct hlist_head *g_binder_procs;
static struct mutex *g_binder_procs_lock;

static void millet_vh_binder_preset(void *data,
				    struct hlist_head *hhead,
				    struct mutex *lock,
				    struct binder_proc *proc)
{
	if (!READ_ONCE(g_binder_procs) && hhead && lock) {
		WRITE_ONCE(g_binder_procs_lock, lock);
		smp_wmb();
		WRITE_ONCE(g_binder_procs, hhead);
	}
}

static bool millet_binder_proc_is_frozen(struct binder_proc *proc)
{
	if (!proc || proc->is_dead)
		return false;
	if (READ_ONCE(proc->is_frozen))
		return true;
	return millet_is_task_frozen(proc->tsk);
}

static int millet_binder_async_buf_warn(struct binder_proc *target_proc,
					const struct binder_transaction_data *tr)
{
	size_t buf_sz;
	size_t free_async;

	if (!target_proc || !(tr->flags & TF_ONE_WAY))
		return 0;

	buf_sz = READ_ONCE(target_proc->alloc.buffer_size);
	free_async = READ_ONCE(target_proc->alloc.free_async_space);
	if (buf_sz > 0 && free_async < (buf_sz >> 1))
		return 1;

	return 0;
}

static void millet_report_binder_common(struct binder_proc *target_proc,
					struct binder_proc *caller_proc,
					struct binder_thread *caller_thread,
					struct binder_transaction_data *tr,
					bool force_sync)
{
	const struct cred *target_cred;
	const struct cred *caller_cred;
	struct millet_msg msg;
	u32 dst_uid, caller_uid;
	bool is_oneway;
	int buf_warn;

	if (!target_proc || !caller_proc || !tr)
		return;

	if (!millet_binder_proc_is_frozen(target_proc))
		return;

	target_cred = binder_get_cred(target_proc);
	caller_cred = binder_get_cred(caller_proc);
	if (!target_cred || !caller_cred)
		return;

	dst_uid = from_kuid_munged(&init_user_ns, target_cred->uid);
	if (dst_uid < 10000)
		return;

	caller_uid = from_kuid_munged(&init_user_ns, caller_cred->uid);
	is_oneway = force_sync ? false : !!(tr->flags & TF_ONE_WAY);
	buf_warn = force_sync ? 0 : millet_binder_async_buf_warn(target_proc, tr);

	millet_fill_common(&msg, BINDER_TYPE, BINDER_TYPE, MSG_TO_USER, dst_uid);
	msg.pri[0] = (u64)buf_warn;
	msg.mod.k_binder.caller_uid = caller_uid;
	msg.mod.k_binder.caller_pid = caller_proc->pid;
	msg.mod.k_binder.caller_tid = caller_thread ? caller_thread->pid : caller_proc->pid;
	msg.mod.k_binder.dst_pid = target_proc->pid;
	msg.mod.k_binder.is_oneway = is_oneway ? 1 : 0;
	msg.mod.k_binder.code = tr->code;

	millet_sendmsg(&msg);
}

static void millet_vh_binder_trans(void *data,
				   struct binder_proc *target_proc,
				   struct binder_proc *proc,
				   struct binder_thread *thread,
				   struct binder_transaction_data *tr)
{
	millet_report_binder_common(target_proc, proc, thread, tr, false);
}

static void millet_vh_binder_reply(void *data,
				   struct binder_proc *target_proc,
				   struct binder_proc *proc,
				   struct binder_thread *thread,
				   struct binder_transaction_data *tr)
{
	millet_report_binder_common(target_proc, proc, thread, tr, true);
}

/*
 * A stat query walks every binder proc and its threads under
 * binder_procs_lock, which binder_open()/binder_release() also take.
 * Rate-limit queries and collect the results first so the lock is
 * never held across millet_sendmsg(): a spamming sender must not be
 * able to stall binder proc creation system-wide.
 */
#define MILLET_BINDER_STAT_MIN_INTERVAL_MS 50
#define MILLET_BINDER_STAT_MAX 16

struct millet_binder_stat_result {
	s32 pid;
	s32 tid;
	u32 reason;
};

static unsigned long millet_binder_stat_last_query;

static void millet_binder_query_stat(const struct millet_userconf *uc, u32 src_pid)
{
	struct millet_binder_stat_result results[MILLET_BINDER_STAT_MAX];
	struct hlist_head *procs = READ_ONCE(g_binder_procs);
	struct mutex *procs_lock;
	struct binder_proc *proc;
	u32 target_uid = uc->mod.binder_st.uid;
	unsigned long now = jiffies;
	int nr = 0;
	int i;

	if (millet_binder_stat_last_query &&
	    time_before(now, millet_binder_stat_last_query +
			msecs_to_jiffies(MILLET_BINDER_STAT_MIN_INTERVAL_MS)))
		return;
	millet_binder_stat_last_query = now;

	if (!procs)
		return;

	smp_rmb();
	procs_lock = READ_ONCE(g_binder_procs_lock);
	if (!procs_lock)
		return;

	mutex_lock(procs_lock);
	hlist_for_each_entry(proc, procs, proc_node) {
		enum millet_binder_stat st = BINDER_IN_IDLE;
		const struct cred *cred;
		s32 busy_tid = 0;
		struct rb_node *n;
		u32 puid;

		if (proc->is_dead)
			continue;

		cred = binder_get_cred(proc);
		if (!cred)
			continue;

		puid = from_kuid_munged(&init_user_ns, cred->uid);
		if (puid != target_uid)
			continue;

		spin_lock(&proc->inner_lock);
		if (proc->outstanding_txns > 0 || !list_empty(&proc->todo))
			st = BINDER_PROC_IN_BUSY;

		for (n = rb_first(&proc->threads); n; n = rb_next(n)) {
			struct binder_thread *th =
				rb_entry(n, struct binder_thread, rb_node);

			if (th->transaction_stack) {
				st = BINDER_IN_TRANSACTION;
				busy_tid = th->pid;
				break;
			}
			if (!list_empty(&th->todo)) {
				st = BINDER_THREAD_IN_BUSY;
				busy_tid = th->pid;
			}
		}
		spin_unlock(&proc->inner_lock);

		if (st != BINDER_IN_IDLE &&
		    nr < MILLET_BINDER_STAT_MAX) {
			results[nr].pid = proc->pid;
			results[nr].tid = busy_tid ? busy_tid : proc->pid;
			results[nr].reason = (u32)st;
			nr++;
		}
	}
	mutex_unlock(procs_lock);

	for (i = 0; i < nr; i++) {
		struct millet_msg msg;

		/*
		 * Deliver via owner=BINDER_TYPE because millet_monitor
		 * epoll-listens on SIG/BINDER/PKG sockets and dispatches
		 * by msg.type (BINDER_ST_TYPE -> reportBinderState).
		 */
		millet_fill_common(&msg, BINDER_ST_TYPE, BINDER_TYPE,
				   MSG_TO_USER, target_uid);
		msg.mod.k_binder_stat.pid = results[i].pid;
		msg.mod.k_binder_stat.tid = results[i].tid;
		msg.mod.k_binder_stat.reason = results[i].reason;
		millet_sendmsg(&msg);
	}
}

int millet_binder_init(void)
{
	int ret;

	ret = register_trace_android_vh_binder_preset(millet_vh_binder_preset, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_binder_trans(millet_vh_binder_trans, NULL);
	if (ret)
		goto err_trans;

	ret = register_trace_android_vh_binder_reply(millet_vh_binder_reply, NULL);
	if (ret)
		goto err_reply;

	ret = millet_register_recv_hook(BINDER_ST_TYPE, millet_binder_query_stat);
	if (ret)
		goto err_recv;

	return 0;

err_recv:
	unregister_trace_android_vh_binder_reply(millet_vh_binder_reply, NULL);
err_reply:
	unregister_trace_android_vh_binder_trans(millet_vh_binder_trans, NULL);
err_trans:
	unregister_trace_android_vh_binder_preset(millet_vh_binder_preset, NULL);
	return ret;
}

void millet_binder_exit(void)
{
	millet_unregister_recv_hook(BINDER_ST_TYPE);
	unregister_trace_android_vh_binder_reply(millet_vh_binder_reply, NULL);
	unregister_trace_android_vh_binder_trans(millet_vh_binder_trans, NULL);
	unregister_trace_android_vh_binder_preset(millet_vh_binder_preset, NULL);
	WRITE_ONCE(g_binder_procs, NULL);
	WRITE_ONCE(g_binder_procs_lock, NULL);
}
