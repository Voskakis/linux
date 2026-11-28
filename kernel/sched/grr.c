// SPDX-License-Identifier: GPL-2.0-only

static cpumask_t grr_group_cpus[2];
static DEFINE_RAW_SPINLOCK(grr_group_lock);

static inline int grr_group_index(int group)
{
	return group - GRR_DEFAULT;
}

static inline bool grr_valid_group(int group)
{
	return group == GRR_DEFAULT || group == GRR_PERFORMANCE;
}

void __init init_grr_cpu_groups(void)
{
	int cpu, default_cpus, seen = 0;
	int total = num_possible_cpus();

	cpumask_clear(&grr_group_cpus[0]);
	cpumask_clear(&grr_group_cpus[1]);

	if (total == 1) {
		cpu = cpumask_first(cpu_possible_mask);
		cpumask_set_cpu(cpu, &grr_group_cpus[0]);
		cpumask_set_cpu(cpu, &grr_group_cpus[1]);
		return;
	}

	default_cpus = max(1, total / 2);
	for_each_possible_cpu(cpu) {
		if (seen++ < default_cpus)
			cpumask_set_cpu(cpu, &grr_group_cpus[0]);
		else
			cpumask_set_cpu(cpu, &grr_group_cpus[1]);
	}
}

int grr_assign_cpus(int ncores, int group)
{
	unsigned long flags;
	int cpu, default_cpus, seen = 0;
	int total = num_possible_cpus();

	if (!grr_valid_group(group))
		return -EINVAL;

	if (total == 1) {
		if (ncores != 1)
			return -EINVAL;
		return 0;
	}

	if (ncores <= 0 || ncores >= total)
		return -EINVAL;

	default_cpus = group == GRR_DEFAULT ? ncores : total - ncores;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	cpumask_clear(&grr_group_cpus[0]);
	cpumask_clear(&grr_group_cpus[1]);
	for_each_possible_cpu(cpu) {
		if (seen++ < default_cpus)
			cpumask_set_cpu(cpu, &grr_group_cpus[0]);
		else
			cpumask_set_cpu(cpu, &grr_group_cpus[1]);
	}
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return 0;
}

bool grr_cpu_in_group(int cpu, int group)
{
	unsigned long flags;
	bool in_group = false;

	if (!grr_valid_group(group))
		return false;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	in_group = cpumask_test_cpu(cpu,
				    &grr_group_cpus[grr_group_index(group)]);
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return in_group;
}

static int grr_group_for_cpu(int cpu)
{
	unsigned long flags;
	int group = 0;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	if (cpumask_test_cpu(cpu, &grr_group_cpus[0]))
		group = GRR_DEFAULT;
	else if (cpumask_test_cpu(cpu, &grr_group_cpus[1]))
		group = GRR_PERFORMANCE;
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return group;
}

int grr_find_idlest_cpu_in_group(struct task_struct *p, int group)
{
	unsigned long flags;
	unsigned int best_load = UINT_MAX;
	int best_cpu = -1, cpu;

	if (!grr_valid_group(group))
		return -1;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	for_each_cpu(cpu, &grr_group_cpus[grr_group_index(group)]) {
		unsigned int load;

		if (!cpu_active(cpu) || !cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;

		load = READ_ONCE(cpu_rq(cpu)->nr_running);
		if (load < best_load ||
		    (load == best_load && cpu == task_cpu(p))) {
			best_load = load;
			best_cpu = cpu;
		}
	}
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return best_cpu;
}

static int find_idlest_cpu_in_group(int group)
{
	unsigned long flags;
	unsigned int best_load = UINT_MAX;
	int best_cpu = -1, cpu;

	if (!grr_valid_group(group))
		return -1;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	for_each_cpu(cpu, &grr_group_cpus[grr_group_index(group)]) {
		unsigned int load;

		if (!cpu_active(cpu))
			continue;

		load = READ_ONCE(cpu_rq(cpu)->nr_running);
		if (load < best_load) {
			best_load = load;
			best_cpu = cpu;
		}
	}
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return best_cpu;
}

static int find_busiest_cpu_in_group(int group, int dst_cpu)
{
	unsigned long flags;
	unsigned int busiest_load = 0;
	int busiest_cpu = -1, cpu;

	if (!grr_valid_group(group))
		return -1;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	for_each_cpu(cpu, &grr_group_cpus[grr_group_index(group)]) {
		unsigned int load;

		if (cpu == dst_cpu || !cpu_active(cpu) ||
		    !READ_ONCE(cpu_rq(cpu)->grr.nr_running))
			continue;

		load = READ_ONCE(cpu_rq(cpu)->nr_running);
		if (load > busiest_load) {
			busiest_load = load;
			busiest_cpu = cpu;
		}
	}
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return busiest_cpu;
}

static bool grr_task_has_group_cpu(struct task_struct *p)
{
	unsigned long flags;
	int cpu, group = READ_ONCE(p->grr.group);
	bool found = false;

	if (!grr_valid_group(group))
		return false;

	raw_spin_lock_irqsave(&grr_group_lock, flags);
	for_each_cpu(cpu, &grr_group_cpus[grr_group_index(group)]) {
		if (cpu_active(cpu) && cpumask_test_cpu(cpu, p->cpus_ptr)) {
			found = true;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&grr_group_lock, flags);

	return found;
}

static inline struct task_struct *grr_task_of(struct sched_grr_entity *grr)
{
	return container_of(grr, struct task_struct, grr);
}

static void update_curr_grr(struct rq *rq)
{
	if (rq->donor->sched_class == &grr_sched_class)
		update_curr_common(rq);
}

static void enqueue_task_grr(struct rq *rq, struct task_struct *p, int flags)
{
	struct sched_grr_entity *grr = &p->grr;

	if (WARN_ON_ONCE(grr->on_rq))
		return;

	if (flags & ENQUEUE_HEAD)
		list_add(&grr->run_list, &rq->grr.queue);
	else
		list_add_tail(&grr->run_list, &rq->grr.queue);

	grr->on_rq = true;
	rq->grr.nr_running++;
	add_nr_running(rq, 1);
}

static bool dequeue_task_grr(struct rq *rq, struct task_struct *p, int flags)
{
	struct sched_grr_entity *grr = &p->grr;

	if (WARN_ON_ONCE(!grr->on_rq))
		return false;

	update_curr_grr(rq);
	list_del_init(&grr->run_list);
	grr->on_rq = false;
	rq->grr.nr_running--;
	sub_nr_running(rq, 1);
	return true;
}

static void requeue_task_grr(struct rq *rq, struct task_struct *p)
{
	list_move_tail(&p->grr.run_list, &rq->grr.queue);
}

static void yield_task_grr(struct rq *rq)
{
	if (rq->grr.nr_running > 1)
		requeue_task_grr(rq, rq->donor);
}

static void wakeup_preempt_grr(struct rq *rq, struct task_struct *p, int flags)
{
}

static bool can_migrate_task_grr(struct task_struct *p, struct rq *src,
				 int dst_cpu)
{
	if (p == src->curr || task_on_cpu(src, p) || is_migration_disabled(p))
		return false;
	if (!cpu_active(dst_cpu) || !cpumask_test_cpu(dst_cpu, p->cpus_ptr))
		return false;
	return grr_cpu_in_group(dst_cpu, READ_ONCE(p->grr.group));
}

static void fix_misplaced_tasks_grr(struct rq *rq)
{
	struct sched_grr_entity *grr;
	int budget = rq->grr.nr_running;

again:
	list_for_each_entry(grr, &rq->grr.queue, run_list) {
		struct task_struct *p = grr_task_of(grr);
		struct rq *dst;
		int dst_cpu, group = READ_ONCE(p->grr.group);

		if (grr_cpu_in_group(cpu_of(rq), group))
			continue;

		dst_cpu = grr_find_idlest_cpu_in_group(p, group);
		if (dst_cpu < 0 || dst_cpu == cpu_of(rq))
			continue;

		if (p == rq->curr || task_on_cpu(rq, p)) {
			resched_curr(rq);
			continue;
		}

		get_task_struct(p);
		dst = cpu_rq(dst_cpu);
		double_lock_balance(rq, dst);
		if (task_rq(p) == rq && p->grr.on_rq &&
		    can_migrate_task_grr(p, rq, dst_cpu)) {
			move_queued_task_locked(rq, dst, p);
			resched_curr(dst);
		}
		double_unlock_balance(rq, dst);
		put_task_struct(p);

		if (--budget > 0)
			goto again;
		break;
	}
}

static bool pull_task_grr(struct rq *dst, bool idle)
{
	struct sched_grr_entity *grr;
	struct task_struct *p = NULL;
	int src_cpu, group = grr_group_for_cpu(cpu_of(dst));
	struct rq *src;

	if (!group)
		return false;

	src_cpu = find_busiest_cpu_in_group(group, cpu_of(dst));
	if (src_cpu < 0)
		return false;

	src = cpu_rq(src_cpu);
	if (!idle && READ_ONCE(src->nr_running) <=
		     READ_ONCE(dst->nr_running) + 1)
		return false;

	double_lock_balance(dst, src);

	if ((!idle && src->nr_running <= dst->nr_running + 1) ||
	    grr_group_for_cpu(cpu_of(dst)) != group)
		goto out;

	list_for_each_entry(grr, &src->grr.queue, run_list) {
		struct task_struct *candidate = grr_task_of(grr);

		if (READ_ONCE(candidate->grr.group) != group)
			continue;
		if (!can_migrate_task_grr(candidate, src, cpu_of(dst)))
			continue;
		p = candidate;
		break;
	}

	if (p) {
		move_queued_task_locked(src, dst, p);
		resched_curr(dst);
	}
out:
	double_unlock_balance(dst, src);
	return p != NULL;
}

static int balance_grr(struct rq *rq, struct rq_flags *rf)
{
	if (!rq->grr.nr_running) {
		rq_unpin_lock(rq, rf);
		pull_task_grr(rq, true);
		rq_repin_lock(rq, rf);
	}

	return rq->grr.nr_running != 0;
}

static struct task_struct *pick_task_grr(struct rq *rq, struct rq_flags *rf)
{
	struct sched_grr_entity *grr;
	int cpu = cpu_of(rq);

	list_for_each_entry(grr, &rq->grr.queue, run_list) {
		struct task_struct *p = grr_task_of(grr);

		if (grr_cpu_in_group(cpu, READ_ONCE(p->grr.group)) ||
		    !grr_task_has_group_cpu(p))
			return p;
	}

	return NULL;
}

static void put_prev_task_grr(struct rq *rq, struct task_struct *p,
			       struct task_struct *next)
{
	update_curr_grr(rq);
}

static void set_next_task_grr(struct rq *rq, struct task_struct *p, bool first)
{
	p->se.exec_start = rq_clock_task(rq);
}

static int select_task_rq_grr(struct task_struct *p, int prev_cpu, int flags)
{
	unsigned int best_load = UINT_MAX;
	int cpu, best_cpu;

	best_cpu = grr_find_idlest_cpu_in_group(p, READ_ONCE(p->grr.group));
	if (best_cpu >= 0)
		return best_cpu;

	best_cpu = prev_cpu;
	for_each_cpu_and(cpu, p->cpus_ptr, cpu_active_mask) {
		unsigned int load = READ_ONCE(cpu_rq(cpu)->nr_running);

		if (load < best_load) {
			best_load = load;
			best_cpu = cpu;
		}
	}

	return best_cpu;
}

static void task_tick_grr(struct rq *rq, struct task_struct *p, int queued)
{
	update_curr_grr(rq);

	if (--p->grr.time_slice)
		return;

	p->grr.time_slice = GRR_TIMESLICE;
	if (rq->grr.nr_running > 1) {
		requeue_task_grr(rq, p);
		resched_curr(rq);
	}
}

static void prio_changed_grr(struct rq *rq, struct task_struct *p, u64 oldprio)
{
}

static void switched_to_grr(struct rq *rq, struct task_struct *p)
{
	if (!task_on_rq_queued(p))
		return;

	if (!grr_cpu_in_group(cpu_of(rq), READ_ONCE(p->grr.group)) ||
	    (!task_current_donor(rq, p) &&
	     sched_class_above(&grr_sched_class, rq->donor->sched_class)))
		resched_curr(rq);
}

static unsigned int get_rr_interval_grr(struct rq *rq, struct task_struct *p)
{
	return GRR_TIMESLICE;
}

void grr_balance_tick(struct rq *rq)
{
	struct rq_flags rf;
	int group, idlest;

	if (time_before(jiffies, READ_ONCE(rq->grr.next_balance)))
		return;

	rq_lock_irqsave(rq, &rf);
	if (time_before(jiffies, rq->grr.next_balance))
		goto out;

	rq->grr.next_balance = jiffies + GRR_BALANCE_INTERVAL;
	rq_unpin_lock(rq, &rf);
	fix_misplaced_tasks_grr(rq);
	group = grr_group_for_cpu(cpu_of(rq));
	idlest = find_idlest_cpu_in_group(group);
	if (idlest == cpu_of(rq))
		pull_task_grr(rq, rq->nr_running == 0);
	rq_repin_lock(rq, &rf);
out:
	rq_unlock_irqrestore(rq, &rf);
}

DEFINE_SCHED_CLASS(grr) = {
	.enqueue_task		= enqueue_task_grr,
	.dequeue_task		= dequeue_task_grr,
	.yield_task		= yield_task_grr,

	.wakeup_preempt		= wakeup_preempt_grr,

	.balance		= balance_grr,
	.pick_task		= pick_task_grr,
	.put_prev_task		= put_prev_task_grr,
	.set_next_task		= set_next_task_grr,

	.select_task_rq		= select_task_rq_grr,
	.set_cpus_allowed	= set_cpus_allowed_common,

	.task_tick		= task_tick_grr,
	.switched_to		= switched_to_grr,
	.prio_changed		= prio_changed_grr,
	.get_rr_interval	= get_rr_interval_grr,
	.update_curr		= update_curr_grr,
};
