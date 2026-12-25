// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/xarray.h>

#include "internal.h"

#define EPT_SIZE_BYTES ((1ULL << (48 - PAGE_SHIFT)) * sizeof(pte_t))

struct ept_view {
	refcount_t mapping_count;
	struct xarray table_pages;
	struct mm_struct *address_space;
	unsigned long start;
	unsigned long length;
	struct hlist_node node;
	struct rcu_head cleanup;
};

static DEFINE_HASHTABLE(ept_views, 8);
static DEFINE_SPINLOCK(ept_views_lock);

static void ept_open_mapping(struct vm_area_struct *memory_area)
{
	struct ept_view *view = memory_area->vm_private_data;

	refcount_inc(&view->mapping_count);
}

static void ept_close_mapping(struct vm_area_struct *memory_area)
{
	struct ept_view *view = memory_area->vm_private_data;
	unsigned long frame_number;
	struct page *table_page;

	if (!refcount_dec_and_test(&view->mapping_count))
		return;

	spin_lock(&ept_views_lock);
	hash_del_rcu(&view->node);
	spin_unlock(&ept_views_lock);

	xa_for_each(&view->table_pages, frame_number, table_page)
		put_page(table_page);
	xa_destroy(&view->table_pages);
	kfree_rcu(view, cleanup);
}

/* Use one snapshot per level, including during an RCU invalidation walk. */
static pmd_t *ept_find_middle_entry(struct mm_struct *address_space,
				    unsigned long target_address)
{
	pgd_t *global_entry, global_value;
	p4d_t *fourth_level_entry, fourth_level_value;
	pud_t *upper_entry, upper_value;

	if (target_address >= address_space->task_size)
		return NULL;

	global_entry = pgd_offset(address_space, target_address);
	global_value = pgdp_get(global_entry);
	if (pgd_none(global_value) || pgd_bad(global_value))
		return NULL;
	fourth_level_entry = p4d_offset_lockless(global_entry, global_value, target_address);
	fourth_level_value = p4dp_get(fourth_level_entry);
	if (p4d_none(fourth_level_value) || p4d_bad(fourth_level_value))
		return NULL;
	upper_entry = pud_offset_lockless(fourth_level_entry, fourth_level_value, target_address);
	upper_value = pudp_get(upper_entry);
	if (!pud_present(upper_value) || pud_leaf(upper_value) || pud_bad(upper_value))
		return NULL;

	return pmd_offset_lockless(upper_entry, upper_value, target_address);
}

static struct page *ept_get_table_page(struct mm_struct *address_space,
				       unsigned long target_address)
{
	struct page *table_page = NULL;
	spinlock_t *directory_lock;
	pmd_t *middle_entry, middle_value;

	middle_entry = ept_find_middle_entry(address_space, target_address);
	if (!middle_entry)
		return NULL;
	directory_lock = pmd_lock(address_space, middle_entry);
	middle_value = pmdp_get(middle_entry);
	if (pmd_present(middle_value) && !pmd_leaf(middle_value) &&
	    !pmd_bad(middle_value)) {
		table_page = pmd_page(middle_value);
		get_page(table_page);
	}
	spin_unlock(directory_lock);
	return table_page;
}

static vm_fault_t ept_fault(struct vm_fault *fault)
{
	struct vm_area_struct *memory_area = fault->vma;
	struct ept_view *view = memory_area->vm_private_data;
	unsigned long target_address = fault->pgoff << PMD_SHIFT;
	unsigned long frame_number = zero_pfn(fault->address);
	struct page *table_page;
	vm_fault_t result;
	int error;

	table_page = ept_get_table_page(memory_area->vm_mm, target_address);
	if (table_page) {
		frame_number = page_to_pfn(table_page);
		error = xa_insert(&view->table_pages, frame_number, table_page,
				  GFP_KERNEL);
		if (error) {
			put_page(table_page);
			if (error != -EBUSY)
				return VM_FAULT_OOM;
		}
		return vmf_insert_pfn(memory_area, fault->address, frame_number);
	}

	/*
	 * Insertion can itself allocate a table. If installation raced the
	 * original walk, its invalidation may have preceded our zero entry.
	 */
	result = vmf_insert_pfn(memory_area, fault->address, frame_number);
	if (result & VM_FAULT_ERROR)
		return result;
	table_page = ept_get_table_page(memory_area->vm_mm, target_address);
	if (table_page) {
		put_page(table_page);
		ept_invalidate_zero_page(memory_area->vm_mm, target_address);
	}
	return result;
}

static const struct vm_operations_struct ept_mapping_operations = {
	.open = ept_open_mapping,
	.close = ept_close_mapping,
	.fault = ept_fault,
};

/* Walk existing tables only. Allocating here would recurse into pmd_install. */
static void ept_clear_zero_entry(struct ept_view *view, unsigned long offset)
{
	struct mm_struct *address_space = view->address_space;
	unsigned long address = view->start + offset;
	struct vm_area_struct *memory_area;
	spinlock_t *entry_lock;
	pmd_t *middle_entry;
	pte_t *entry, value;

	middle_entry = ept_find_middle_entry(address_space, address);
	if (!middle_entry)
		return;
	entry = pte_offset_map_lock(address_space, middle_entry, address, &entry_lock);
	if (!entry)
		return;
	value = ptep_get(entry);
	if (!pte_present(value) || !pte_special(value) || !is_zero_pfn(pte_pfn(value)))
		goto unlock;

	/* A split or partial unmap may have changed ownership of this slot. */
	memory_area = vma_lookup(address_space, address);
	if (memory_area && READ_ONCE(memory_area->vm_ops) == &ept_mapping_operations &&
	    READ_ONCE(memory_area->vm_private_data) == view)
		ptep_clear_flush(memory_area, address, entry);
unlock:
	pte_unmap_unlock(entry, entry_lock);
}

void ept_invalidate_zero_page(struct mm_struct *mm, unsigned long address)
{
	unsigned long offset = (address >> PMD_SHIFT) << PAGE_SHIFT;
	struct ept_view *view;

	rcu_read_lock();
	hash_for_each_possible_rcu(ept_views, view, node, (unsigned long)mm) {
		if (view->address_space == mm && offset < view->length)
			ept_clear_zero_entry(view, offset);
	}
	rcu_read_unlock();
}

static int ept_mmap(struct file *file, struct vm_area_struct *memory_area)
{
	struct ept_view *view;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EPERM;

	if (memory_area->vm_flags & (VM_WRITE | VM_EXEC))
		return -EACCES;
	if (memory_area->vm_flags & VM_MAYSHARE || memory_area->vm_pgoff ||
	    memory_area->vm_end - memory_area->vm_start > EPT_SIZE_BYTES)
		return -EINVAL;

	view = kzalloc_obj(*view);
	if (!view)
		return -ENOMEM;
	refcount_set(&view->mapping_count, 1);
	xa_init(&view->table_pages);
	memory_area->vm_private_data = view;
	vm_flags_clear(memory_area, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(memory_area, VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP |
		     VM_DONTCOPY);
	memory_area->vm_ops = &ept_mapping_operations;
	view->address_space = memory_area->vm_mm;
	view->start = memory_area->vm_start;
	view->length = memory_area->vm_end - memory_area->vm_start;
	spin_lock(&ept_views_lock);
	hash_add_rcu(ept_views, &view->node, (unsigned long)view->address_space);
	spin_unlock(&ept_views_lock);
	return 0;
}

static const struct file_operations ept_file_operations = {
	.owner = THIS_MODULE,
	.mmap = ept_mmap,
};

static struct miscdevice ept_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ept",
	.fops = &ept_file_operations,
	.mode = 0400,
};

static int __init ept_init(void)
{
	int error;

	error = misc_register(&ept_device);
	if (error)
		return error;

	pr_info("ept: registered /dev/ept\n");
	return 0;
}

static void __exit ept_exit(void)
{
	misc_deregister(&ept_device);
}

module_init(ept_init);
module_exit(ept_exit);

MODULE_DESCRIPTION("Exposed page table device");
MODULE_LICENSE("GPL");
