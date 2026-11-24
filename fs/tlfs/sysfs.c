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
