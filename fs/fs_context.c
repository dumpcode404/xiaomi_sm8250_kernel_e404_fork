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
#include <linux/fs_parser.h>
#include <linux/security.h>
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

static const struct constant_table common_set_sb_flag[] = {
	{ "dirsync",	SB_DIRSYNC },
	{ "lazytime",	SB_LAZYTIME },
	{ "mand",	SB_MANDLOCK },
	{ "posixacl",	SB_POSIXACL },
	{ "ro",		SB_RDONLY },
	{ "sync",	SB_SYNCHRONOUS },
};

static const struct constant_table common_clear_sb_flag[] = {
	{ "async",	SB_SYNCHRONOUS },
	{ "nolazytime",	SB_LAZYTIME },
	{ "nomand",	SB_MANDLOCK },
	{ "rw",		SB_RDONLY },
	{ "silent",	SB_SILENT },
};

static const char *const forbidden_sb_flag[] = {
	"bind",
	"dev",
	"exec",
	"move",
	"noatime",
	"nodev",
	"nodiratime",
	"noexec",
	"norelatime",
	"nostrictatime",
	"nosuid",
	"private",
	"rec",
	"relatime",
	"remount",
	"shared",
	"slave",
	"strictatime",
	"suid",
	"unbindable",
};

/*
 * Check for a common mount option that manipulates s_flags,
 * mirroring vfs_parse_sb_flag() in the donor fs/fs_context.c.
 */
static int vfs_parse_sb_flag(struct fs_context *fc, const char *key)
{
	unsigned int token;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(forbidden_sb_flag); i++)
		if (strcmp(key, forbidden_sb_flag[i]) == 0)
			return -EINVAL;

	token = lookup_constant(common_set_sb_flag, key, 0);
	if (token) {
		fc->sb_flags |= token;
		fc->sb_flags_mask |= token;
		return 0;
	}

	token = lookup_constant(common_clear_sb_flag, key, 0);
	if (token) {
		fc->sb_flags &= ~token;
		fc->sb_flags_mask |= token;
		return 0;
	}

	return -ENOPARAM;
}

/*
 * Parse one parameter the donor way: common sb flags first, then
 * the LSM (security_fs_context_parse_param), then the
 * filesystem, then the default "source" handling.  LSM options
 * in a monolithic mount string (context= and friends) have
 * already been eaten by mount_fs() through
 * security_sb_eat_lsm_opts() before generic_parse_monolithic()
 * runs, which is this tree's equivalent of the donor's
 * sb_eat_lsm_opts hook; no LSM here implements
 * fs_context_parse_param yet, so that hook returns -ENOPARAM and
 * the parameter falls through to the filesystem, exactly as a
 * donor LSM that does not claim it.
 */
int vfs_parse_fs_param(struct fs_context *fc, struct fs_parameter *param)
{
	int ret;

	if (!param->key)
		return invalf(fc, "Unnamed parameter\n");

	ret = vfs_parse_sb_flag(fc, param->key);
	if (ret != -ENOPARAM)
		return ret;

	ret = security_fs_context_parse_param(fc, param);
	if (ret != -ENOPARAM)
		return ret;

	if (fc->ops && fc->ops->parse_param) {
		ret = fc->ops->parse_param(fc, param);
		if (ret != -ENOPARAM)
			return ret;
	}

	if (strcmp(param->key, "source") == 0) {
		if (param->type != fs_value_is_string)
			return invalf(fc, "VFS: Non-string source");
		/*
		 * mount_fs() presets fc->source from the mount name;
		 * an explicit source= parameter replaces it instead
		 * of failing with "Multiple sources" as the donor
		 * would for a second source parameter.
		 */
		kfree(fc->source);
		fc->source = param->string;
		param->string = NULL;
		return 0;
	}

	return invalf(fc, "%s: Unknown parameter '%s'",
		      fc->fs_type->name, param->key);
}
EXPORT_SYMBOL(vfs_parse_fs_param);

int vfs_parse_fs_string(struct fs_context *fc, const char *key,
			const char *value, size_t v_size)
{
	struct fs_parameter param = {
		.key	= key,
		.type	= value ? fs_value_is_string : fs_value_is_flag,
		.size	= v_size,
	};
	int ret;

	if (v_size > 0) {
		param.string = kmemdup_nul(value, v_size, GFP_KERNEL);
		if (!param.string)
			return -ENOMEM;
	}

	ret = vfs_parse_fs_param(fc, &param);
	kfree(param.string);
	return ret;
}
EXPORT_SYMBOL(vfs_parse_fs_string);

/*
 * Parse a legacy comma-separated mount option string into
 * ->parse_param calls, mirroring generic_parse_monolithic().
 * LSM options were already eaten by mount_fs() (see above), so
 * unlike the donor this does not call security_sb_eat_lsm_opts()
 * again on the same string.
 */
int generic_parse_monolithic(struct fs_context *fc, void *data)
{
	char *options = data, *key;
	int ret = 0;

	if (!options)
		return 0;

	while ((key = strsep(&options, ",")) != NULL) {
		if (*key) {
			size_t v_len = 0;
			char *value = strchr(key, '=');

			if (value) {
				if (value == key)
					continue;
				*value++ = 0;
				v_len = strlen(value);
			}
			ret = vfs_parse_fs_string(fc, key, value, v_len);
			if (ret < 0)
				break;
		}
	}

	return ret;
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
