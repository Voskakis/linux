// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>

static const struct file_operations ept_fops = {
	.owner = THIS_MODULE,
};

static struct miscdevice ept_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ept",
	.fops = &ept_fops,
	.mode = 0400,
};

static int __init ept_init(void)
{
	int ret;

	ret = misc_register(&ept_dev);
	if (ret)
		return ret;

	pr_info("ept: registered /dev/ept\n");
	return 0;
}

static void __exit ept_exit(void)
{
	misc_deregister(&ept_dev);
}

module_init(ept_init);
module_exit(ept_exit);

MODULE_DESCRIPTION("Exposed page table device");
MODULE_LICENSE("GPL");
