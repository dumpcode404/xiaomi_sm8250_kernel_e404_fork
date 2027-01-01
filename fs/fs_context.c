/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Filesystem context support, adapted to this tree's mount API.
 *
 * The donor BPF filesystem (bpffs) registers through
 * ->init_fs_context/->parse_param/->get_tree instead of the legacy
 * ->mount operation.  This provides the fs_context plumbing those
 * operations need on top of the existing sget()/mount_nodev()
 * machinery, without replacing the VFS mount path: mount_fs() falls
 * back to fs_context_for_mount() + generic_parse_monolithic() +
 * vfs_get_tree() for filesystems that only provide
 * ->init_fs_context.
 */
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/user_namespace.h>
#include <net/net_namespace.h>

struct fs_context *fs_context_for_mount(struct file_system_type *fs_type,
					unsigned int sb_flags)
{
	struct fs_context *fc;
	int ret;

	fc = kzalloc(sizeof(*fc), GFP_KERNEL);
	if (!fc)
		return ERR_PTR(-ENOMEM);

	fc->fs_type = fs_type;
	fc->sb_flags = sb_flags;
	fc->purpose = FS_CONTEXT_FOR_MOUNT;
	fc->cred = get_current_cred();
	fc->user_ns = get_user_ns(fc->cred->user_ns);
	fc->net_ns = get_net(current->nsproxy->net_ns);

	if (fs_type->init_fs_context) {
		ret = fs_type->init_fs_context(fc);
		if (ret) {
			put_fs_context(fc);
			return ERR_PTR(ret);
		}
		fc->need_free = true;
	}
	return fc;
}
EXPORT_SYMBOL(fs_context_for_mount);

struct fs_context *fs_context_for_reconfigure(struct dentry *dentry,
					      unsigned int sb_flags,
					      unsigned int sb_flags_mask)
{
	struct fs_context *fc;

	fc = fs_context_for_mount(dentry->d_sb->s_type, sb_flags);
	if (IS_ERR(fc))
		return fc;
	fc->purpose = FS_CONTEXT_FOR_RECONFIGURE;
	fc->sb_flags_mask = sb_flags_mask;
	fc->root = dget(dentry);
	return fc;
}
EXPORT_SYMBOL(fs_context_for_reconfigure);

struct fs_context *fs_context_for_submount(struct file_system_type *fs_type,
					   struct dentry *reference)
{
	struct fs_context *fc;

	fc = fs_context_for_mount(fs_type, 0);
	if (IS_ERR(fc))
		return fc;
	fc->purpose = FS_CONTEXT_FOR_SUBMOUNT;
	return fc;
}
EXPORT_SYMBOL(fs_context_for_submount);

void put_fs_context(struct fs_context *fc)
{
	if (!fc)
		return;
	if (fc->need_free && fc->ops && fc->ops->free)
		fc->ops->free(fc);
	dput(fc->root);
	put_net(fc->net_ns);
	put_user_ns(fc->user_ns);
	put_cred(fc->cred);
	kfree(fc->source);
	kfree(fc);
}
EXPORT_SYMBOL(put_fs_context);

int vfs_parse_fs_param(struct fs_context *fc, struct fs_parameter *param)
{
	if (!fc->ops || !fc->ops->parse_param)
		return -ENOPARAM;
	return fc->ops->parse_param(fc, param);
}
EXPORT_SYMBOL(vfs_parse_fs_param);

int vfs_parse_fs_string(struct fs_context *fc, const char *key,
			const char *value, size_t v_size)
{
	struct fs_parameter param = {
		.key = key,
		.type = value ? fs_value_is_string : fs_value_is_flag,
		.string = (char *)value,
		.size = v_size,
	};

	return vfs_parse_fs_param(fc, &param);
}
EXPORT_SYMBOL(vfs_parse_fs_string);

/*
 * Parse a legacy comma-separated mount option string into
 * ->parse_param calls, mirroring generic_parse_monolithic().
 */
int generic_parse_monolithic(struct fs_context *fc, void *data)
{
	char *options = data, *p;

	if (!options)
		return 0;

	while ((p = strsep(&options, ",")) != NULL) {
		struct fs_parameter param;
		char *value;
		int ret;

		if (!*p)
			continue;
		value = strchr(p, '=');
		if (value)
			*value++ = '\0';
		param.key = p;
		param.type = value ? fs_value_is_string : fs_value_is_flag;
		param.string = value;
		param.size = value ? strlen(value) : 0;
		param.dirfd = -EBADF;
		ret = vfs_parse_fs_param(fc, &param);
		if (ret)
			return ret;
	}
	return 0;
}
EXPORT_SYMBOL(generic_parse_monolithic);

int vfs_get_tree(struct fs_context *fc)
{
	if (!fc->ops || !fc->ops->get_tree)
		return -EINVAL;
	return fc->ops->get_tree(fc);
}
EXPORT_SYMBOL(vfs_get_tree);

int get_tree_nodev(struct fs_context *fc,
		   int (*fill_super)(struct super_block *sb,
				     struct fs_context *fc))
{
	struct super_block *s;
	int error;

	s = sget(fc->fs_type, NULL, set_anon_super, fc->sb_flags, NULL);
	if (IS_ERR(s))
		return PTR_ERR(s);

	error = fill_super(s, fc);
	if (error) {
		deactivate_locked_super(s);
		return error;
	}
	s->s_flags |= SB_ACTIVE;
	fc->root = dget(s->s_root);
	return 0;
}
EXPORT_SYMBOL(get_tree_nodev);

int get_tree_single(struct fs_context *fc,
		    int (*fill_super)(struct super_block *sb,
				      struct fs_context *fc))
{
	/* Only bpffs uses this path today; nodev semantics suffice. */
	return get_tree_nodev(fc, fill_super);
}
EXPORT_SYMBOL(get_tree_single);
