// SPDX-License-Identifier: GPL-2.0-only
#include <linux/capability.h>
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
	unsigned long first_offset;
	unsigned long length;
	struct hlist_node node;
	struct rcu_head cleanup;
};

static DEFINE_HASHTABLE(ept_views, 8);
static DEFINE_SPINLOCK(ept_views_lock);

static void ept_register_view(struct vm_area_struct *memory_area, struct ept_view *view)
{
	refcount_set(&view->mapping_count, 1);
	xa_init(&view->table_pages);
	memory_area->vm_private_data = view;
	view->address_space = memory_area->vm_mm;
	view->start = memory_area->vm_start;
	view->first_offset = memory_area->vm_pgoff << PAGE_SHIFT;
	view->length = memory_area->vm_end - memory_area->vm_start;
	spin_lock(&ept_views_lock);
	hash_add_rcu(ept_views, &view->node, (unsigned long)view->address_space);
	spin_unlock(&ept_views_lock);
}

static void ept_open_mapping(struct vm_area_struct *memory_area)
{
	struct ept_view *view = memory_area->vm_private_data;

	refcount_inc(&view->mapping_count);
}

static void ept_release_slots(struct ept_view *view, struct vm_area_struct *memory_area)
{
	unsigned long first = memory_area->vm_pgoff;
	unsigned long last = first + vma_pages(memory_area) - 1;
	unsigned long offset = (first << PAGE_SHIFT) - view->first_offset;
	struct page *table_page;
	unsigned long index;

	if (memory_area->vm_start != view->start + offset)
		return;

	xa_for_each_range(&view->table_pages, index, table_page, first, last) {
		table_page = xa_erase(&view->table_pages, index);
		if (table_page)
			put_page(table_page);
	}
}

static void ept_close_mapping(struct vm_area_struct *memory_area)
{
	struct ept_view *view = memory_area->vm_private_data;

	ept_release_slots(view, memory_area);
	if (!refcount_dec_and_test(&view->mapping_count))
		return;

	spin_lock(&ept_views_lock);
	hash_del_rcu(&view->node);
	spin_unlock(&ept_views_lock);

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

/*
 * The caller holds RCU while walking. Do not nest the target directory
 * lock inside the exposed entry lock, as they can be the same.
 */
static struct page *ept_current_table(struct mm_struct *address_space,
				      unsigned long target_address)
{
	pmd_t *middle_entry, value;

	middle_entry = ept_find_middle_entry(address_space, target_address);
	if (!middle_entry)
		return NULL;
	value = pmdp_get_lockless(middle_entry);
	if (!pmd_present(value) || pmd_leaf(value) || pmd_bad(value))
		return NULL;
	return pmd_page(value);
}

static vm_fault_t ept_fault(struct vm_fault *fault)
{
	struct vm_area_struct *memory_area = fault->vma;
	struct ept_view *view = memory_area->vm_private_data;
	unsigned long target_address = fault->pgoff << PMD_SHIFT;
	unsigned long frame_number = zero_pfn(fault->address);
	pgprot_t protection = memory_area->vm_page_prot;
	struct page *table_page, *previous_page;
	vm_fault_t result = VM_FAULT_NOPAGE;
	spinlock_t *entry_lock;
	pte_t *entry;

	/* munmap can detach tables after downgrading the mmap lock. */
	rcu_read_lock();
	table_page = ept_current_table(view->address_space, target_address);
	if (table_page && !get_page_unless_zero(table_page)) {
		rcu_read_unlock();
		return VM_FAULT_NOPAGE;
	}
	rcu_read_unlock();
	if (table_page)
		frame_number = page_to_pfn(table_page);
	if (!pfn_modify_allowed(frame_number, protection)) {
		result = VM_FAULT_SIGBUS;
		goto release;
	}
	pfnmap_setup_cachemode_pfn(frame_number, &protection);

	/*
	 * Like vmf_insert_pfn(), but validate the target after allocating and
	 * locking the destination. If it changed, retry on the next access.
	 */
	entry = get_locked_pte(view->address_space, fault->address, &entry_lock);
	if (!entry) {
		result = VM_FAULT_OOM;
		goto release;
	}
	smp_mb();
	if (!pte_none(ptep_get(entry)) ||
	    ept_current_table(view->address_space, target_address) != table_page)
		goto unlock;

	/* Each slot owns its reference until the translation is flushed. */
	previous_page = xa_store(&view->table_pages, fault->pgoff, table_page, GFP_ATOMIC);
	if (xa_is_err(previous_page)) {
		result = VM_FAULT_OOM;
		goto unlock;
	}
	set_pte_at(view->address_space, fault->address, entry,
		   pte_mkspecial(pfn_pte(frame_number, protection)));
	update_mmu_cache(memory_area, fault->address, entry);
	table_page = previous_page;
unlock:
	pte_unmap_unlock(entry, entry_lock);
release:
	if (table_page)
		put_page(table_page);
	return result;
}

static int ept_move_mapping(struct vm_area_struct *memory_area)
{
	struct ept_view *view = kzalloc_obj(*view);

	if (!view)
		return -ENOMEM;

	/*
	 * mremap copied the original view and its mappings. The moved
	 * fragment needs its own base address, even for a partial move.
	 * Fault its entries back in with independent page references.
	 */
	zap_special_vma_range(memory_area, memory_area->vm_start,
			      memory_area->vm_end - memory_area->vm_start);
	ept_close_mapping(memory_area);
	ept_register_view(memory_area, view);
	return 0;
}

static const struct vm_operations_struct ept_vm_ops = {
	.open = ept_open_mapping,
	.close = ept_close_mapping,
	.mremap = ept_move_mapping,
	.fault = ept_fault,
};

/* Walk existing tables only. Allocating here would recurse into pmd_install. */
static void ept_clear_entry(struct ept_view *view, unsigned long offset)
{
	struct mm_struct *address_space = view->address_space;
	unsigned long address = view->start + (offset - view->first_offset);
	struct vm_area_struct *memory_area;
	struct page *table_page = NULL;
	spinlock_t *entry_lock;
	pmd_t *middle_entry;
	pte_t *entry, value;

	/* Avoid walking a hole where munmap is freeing the table hierarchy. */
	memory_area = vma_lookup(address_space, address);
	if (!memory_area || READ_ONCE(memory_area->vm_private_data) != view)
		return;
	middle_entry = ept_find_middle_entry(address_space, address);
	if (!middle_entry)
		return;
	entry = pte_offset_map_lock(address_space, middle_entry, address, &entry_lock);
	if (!entry)
		return;
	value = ptep_get(entry);
	if (!pte_present(value) || !pte_special(value))
		goto unlock;

	/* A split or partial unmap may have changed ownership of this slot. */
	memory_area = vma_lookup(address_space, address);
	if (memory_area && READ_ONCE(memory_area->vm_ops) == &ept_vm_ops &&
	    READ_ONCE(memory_area->vm_private_data) == view) {
		ptep_clear_flush(memory_area, address, entry);
		table_page = xa_erase(&view->table_pages, offset >> PAGE_SHIFT);
	}
unlock:
	pte_unmap_unlock(entry, entry_lock);
	if (table_page)
		put_page(table_page);
}

void ept_invalidate_range(struct mm_struct *mm, unsigned long address, unsigned long size)
{
	unsigned long start = (address >> PMD_SHIFT) << PAGE_SHIFT;
	unsigned long end = start + ((size >> PMD_SHIFT) << PAGE_SHIFT);
	unsigned long offset;
	struct ept_view *view;

	/* Pairs with the barrier in ept_fault(). */
	smp_mb();
	rcu_read_lock();
	hash_for_each_possible_rcu(ept_views, view, node, (unsigned long)mm) {
		if (view->address_space != mm)
			continue;
		offset = max(start, view->first_offset);
		for (; offset < end && offset - view->first_offset < view->length;
		     offset += PAGE_SIZE)
			ept_clear_entry(view, offset);
	}
	rcu_read_unlock();
}

static int ept_mmap(struct file *file, struct vm_area_struct *memory_area)
{
	struct ept_view *view;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (memory_area->vm_flags & (VM_WRITE | VM_EXEC))
		return -EACCES;
	if (memory_area->vm_flags & VM_MAYSHARE || memory_area->vm_pgoff ||
	    memory_area->vm_end - memory_area->vm_start > EPT_SIZE_BYTES)
		return -EINVAL;

	view = kzalloc_obj(*view);
	if (!view)
		return -ENOMEM;
	vm_flags_clear(memory_area, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(memory_area, VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP |
		     VM_DONTCOPY);
	memory_area->vm_ops = &ept_vm_ops;
	ept_register_view(memory_area, view);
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
	int error;

	error = misc_register(&ept_dev);
	if (error)
		return error;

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
