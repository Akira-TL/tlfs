// SPDX-License-Identifier: GPL-2.0
#include <linux/kobject.h>
#include <linux/sysfs.h>

#include "tlfs.h"

static struct kobject *tlfs_kobj;

static ssize_t feature_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "supported\n");
}

static struct kobj_attribute encryption_attr = __ATTR(encryption, 0444, feature_show, NULL);
static struct kobj_attribute verity_attr = __ATTR(verity, 0444, feature_show, NULL);

static struct attribute *feature_attrs[] = {
	&encryption_attr.attr,
	&verity_attr.attr,
	NULL,
};

static umode_t feature_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	if (!TLFS_NEW_IO)
		return 0;
	if (attr == &encryption_attr.attr)
		return IS_ENABLED(CONFIG_FS_ENCRYPTION) ? attr->mode : 0;
	return IS_ENABLED(CONFIG_FS_VERITY) ? attr->mode : 0;
}

static const struct attribute_group features_group = {
	.name = "features",
	.attrs = feature_attrs,
	.is_visible = feature_visible,
};

static ssize_t zeroout_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct tlfs_fs *fs = container_of(kobj, struct tlfs_fs, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(fs->zeroout_blocks) * (TLFS_BLOCK_SIZE >> 10));
}

static ssize_t zeroout_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t len)
{
	struct tlfs_fs *fs = container_of(kobj, struct tlfs_fs, kobj);
	unsigned int kb;
	int err = kstrtouint(buf, 0, &kb);

	if (err)
		return err;
	WRITE_ONCE(fs->zeroout_blocks, kb / (TLFS_BLOCK_SIZE >> 10));
	return len;
}

static struct kobj_attribute zeroout_attr = __ATTR(extent_max_zeroout_kb, 0644, zeroout_show, zeroout_store);

static ssize_t auto_policy_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(container_of(kobj, struct tlfs_fs, kobj)->auto_policy));
}

static ssize_t auto_policy_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t len)
{
	bool on;
	int err = kstrtobool(buf, &on);

	if (err)
		return err;
	WRITE_ONCE(container_of(kobj, struct tlfs_fs, kobj)->auto_policy, on);
	return len;
}

static struct kobj_attribute auto_policy_attr = __ATTR(auto_policy, 0644, auto_policy_show, auto_policy_store);

static struct attribute *volume_attrs[] = {
	&zeroout_attr.attr,
	&auto_policy_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(volume);

static void volume_release(struct kobject *kobj)
{
	complete(&container_of(kobj, struct tlfs_fs, kobj)->kobj_done);
}

static const struct kobj_type volume_ktype = {
	.default_groups = volume_groups,
	.sysfs_ops = &kobj_sysfs_ops,
	.release = volume_release,
};

int tlfs_sysfs_add(struct tlfs_fs *fs)
{
	int err;

	init_completion(&fs->kobj_done);
	err = kobject_init_and_add(&fs->kobj, &volume_ktype, tlfs_kobj, "%s", fs->sb->s_id);
	if (err) {
		kobject_put(&fs->kobj);
		wait_for_completion(&fs->kobj_done);
		memset(&fs->kobj, 0, sizeof(fs->kobj));
	}
	return err;
}

void tlfs_sysfs_del(struct tlfs_fs *fs)
{
	if (!fs->kobj.state_initialized)
		return;
	kobject_put(&fs->kobj);
	wait_for_completion(&fs->kobj_done);
}

int tlfs_sysfs_init(void)
{
	int err;

	tlfs_kobj = kobject_create_and_add("tlfs", fs_kobj);
	if (!tlfs_kobj)
		return -ENOMEM;
	err = sysfs_create_group(tlfs_kobj, &features_group);
	if (err)
		kobject_put(tlfs_kobj);
	return err;
}

void tlfs_sysfs_exit(void)
{
	sysfs_remove_group(tlfs_kobj, &features_group);
	kobject_put(tlfs_kobj);
}
