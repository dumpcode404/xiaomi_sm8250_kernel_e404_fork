/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MILLET_H_
#define _MILLET_H_

#include <linux/types.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/cgroup.h>
#include <linux/string.h>
#include <linux/printk.h>

#ifndef CONFIG_MILLET_NETLINK_PROTO
#define CONFIG_MILLET_NETLINK_PROTO 31
#endif

#define NETLINK_MILLET		CONFIG_MILLET_NETLINK_PROTO
#define MILLET_KERNEL_ID	0x12341234ULL
#define MILLET_USER_ID		0xabcddcbaULL

#define MILLET_PRI_USER_LEN	6
#define MILLET_PRI_KERN_LEN	7

enum millet_type {
	O_TYPE = 0,
	SIG_TYPE = 1,
	BINDER_TYPE = 2,
	BINDER_ST_TYPE = 3,
	MEM_TYPE = 4,
	PKG_TYPE = 5,
	HANDSHK_TYPE = 6,
	MILLET_TYPES_NUM = 7,
};

enum millet_msg_type {
	O_MSG = 0,
	LOOPBACK_MSG = 1,
	MSG_TO_USER = 2,
	MSG_TO_KERN = 3,
	MSG_TYPE_MAX = 4,
};

enum millet_binder_stat {
	BINDER_IN_IDLE = 0,
	BINDER_IN_BUSY = 1,
	BINDER_THREAD_IN_BUSY = 2,
	BINDER_PROC_IN_BUSY = 3,
	BINDER_IN_TRANSACTION = 4,
};

enum millet_pkg_cmd {
	PKG_CMD_ADD_UID = 1,
	PKG_CMD_DEL_UID = 2,
	PKG_CMD_CLEAR_ALL_UID = 3,
};

/*
 * Userspace -> Kernel Netlink payload (80 bytes; with 16B nlmsghdr = 96B / 0x60).
 * Verified against HyperOS 4 libmillet_comm.so (millet_sendmsg) and
 * libmiui_service.so (GreezeManagerServiceNative).
 */
struct millet_userconf {
	u32 owner;
	u32 msg_type;
	u64 src_port;
	u64 dest_port;
	u64 pri[MILLET_PRI_USER_LEN];
	union {
		struct {
			u32 cmd;
			u32 uid;
		} pkg;
		struct {
			u32 uid;
			u32 reserved;
		} binder_st;
		u64 raw;
	} mod;
};

/*
 * Kernel -> Userspace Netlink payload (144 bytes; with 16B nlmsghdr = 160B / 0xa0).
 * Verified against HyperOS 4 libmillet_comm.so (millet_recv_once) and
 * millet_monitor callbacks (SIG / BINDER / BINDER_STAT / PKG / HANDSHK).
 */
struct millet_msg {
	u32 type;
	u32 owner;
	u32 msg_type;
	u32 pad0;
	u64 src_port;
	u64 dest_port;
	u32 uid;
	u32 pad1;
	s64 tv_sec;
	s64 tv_nsec;
	u64 pri[MILLET_PRI_KERN_LEN];
	union {
		struct {
			u64 pad;
			s32 killed_pid;
			u32 reserved;
		} k_sig;
		struct {
			u64 pad;
			u32 caller_uid;
			s32 caller_pid;
			s32 caller_tid;
			s32 dst_pid;
			u8 is_oneway;
			u8 pad2[3];
			u32 code;
		} k_binder;
		struct {
			s32 pid;
			s32 tid;
			u32 reason;
			u32 reserved;
		} k_binder_stat;
		u8 raw[32];
	} mod;
};

typedef void (*millet_recv_fn_t)(const struct millet_userconf *uc, u32 src_pid);

static inline bool millet_is_task_frozen(struct task_struct *task)
{
	if (!task)
		return false;
	return cgroup_task_frozen(task);
}

static inline void millet_fill_common(struct millet_msg *msg,
				      enum millet_type type,
				      enum millet_type owner,
				      enum millet_msg_type msg_type,
				      u32 uid)
{
	struct timespec64 ts;

	memset(msg, 0, sizeof(*msg));
	ktime_get_ts64(&ts);
	msg->type = type;
	msg->owner = owner;
	msg->msg_type = msg_type;
	msg->src_port = MILLET_KERNEL_ID;
	msg->dest_port = MILLET_USER_ID;
	msg->uid = uid;
	msg->tv_sec = ts.tv_sec;
	msg->tv_nsec = ts.tv_nsec;
}

int millet_register_recv_hook(enum millet_type type, millet_recv_fn_t fn);
void millet_unregister_recv_hook(enum millet_type type);
int millet_sendmsg(const struct millet_msg *msg);
u32 millet_get_portid(enum millet_type owner);
enum millet_type millet_get_any_active_owner(void);

int millet_binder_init(void);
void millet_binder_exit(void);
int millet_sig_init(void);
void millet_sig_exit(void);
int millet_pkg_init(void);
void millet_pkg_exit(void);
int millet_hs_init(void);
void millet_hs_exit(void);
void millet_hs_notify_online(void);

unsigned int millet_pkg_concerned_count(void);

#ifdef CONFIG_MILLET_DEBUG
#define millet_dbg(fmt, ...) pr_info("millet: " fmt, ##__VA_ARGS__)
#else
#define millet_dbg(fmt, ...) no_printk("millet: " fmt, ##__VA_ARGS__)
#endif

#endif /* _MILLET_H_ */
