// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>

#define EPT_SIZE ((1ULL << (48 - PAGE_SHIFT)) * sizeof(pte_t))

static vm_fault_t ept_fault(struct vm_fault *vmf)
{
	return vmf_insert_pfn(vmf->vma, vmf->address, zero_pfn(vmf->address));
}

static const struct vm_operations_struct ept_vm_ops = {
	.fault = ept_fault,
};

static int ept_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EPERM;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EACCES;
	if (vma->vm_flags & VM_MAYSHARE || vma->vm_pgoff ||
	    vma->vm_end - vma->vm_start > EPT_SIZE)
		return -EINVAL;

	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(vma, VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	vma->vm_ops = &ept_vm_ops;
	return 0;
}

static const struct file_operations ept_fops = {
	.owner = THIS_MODULE,
	.mmap = ept_mmap,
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
