// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Copyright (C) 2007-2010 Lawrence Livermore National Security, LLC.
 *  Copyright (C) 2007 The Regents of the University of California.
 *  Produced at Lawrence Livermore National Laboratory (cf, DISCLAIMER).
 *  Written by Brian Behlendorf <behlendorf1@llnl.gov>.
 *  UCRL-CODE-235197
 *
 *  This file is part of the SPL, Solaris Porting Layer.
 *
 *  The SPL is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or (at your
 *  option) any later version.
 *
 *  The SPL is distributed in the hope that it will be useful, but WITHOUT
 *  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 *  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with the SPL.  If not, see <http://www.gnu.org/licenses/>.
 *
 *  Solaris Porting Layer (SPL) Thread Implementation.
 */

#include <sys/thread.h>
#include <sys/kmem.h>
#include <sys/tsd.h>
#include <sys/string.h>
#include <sys/misc.h>
#include <linux/kthread_compat.h>
#if defined(HAVE_HK_TYPE_DOMAIN) || defined(HAVE_HK_FLAG_DOMAIN)
#include <linux/rcupdate.h>
#include <linux/sched/isolation.h>
#endif
#if defined(HAVE_CPUSET_CPU_IS_ISOLATED)
#include <linux/cpuset.h>
#endif

#if defined(HAVE_HK_TYPE_DOMAIN)
#define	SPL_HK_TYPE_DOMAIN	HK_TYPE_DOMAIN
#define	SPL_HK_TYPE_TICK	HK_TYPE_TICK
#if defined(HAVE_KTHREAD_AFFINE_PREFERRED)
#define	SPL_HK_TYPE_DOMAIN_BOOT	HK_TYPE_DOMAIN_BOOT
#endif
#elif defined(HAVE_HK_FLAG_DOMAIN)
#define	SPL_HK_TYPE_DOMAIN	HK_FLAG_DOMAIN
#define	SPL_HK_TYPE_TICK	HK_FLAG_TICK
#endif

/*
 * Thread interfaces
 */
typedef struct thread_priv_s {
	unsigned long tp_magic;		/* Magic */
	int tp_name_size;		/* Name size */
	char *tp_name;			/* Name (without _thread suffix) */
	void (*tp_func)(void *);	/* Registered function */
	void *tp_args;			/* Args to be passed to function */
	size_t tp_len;			/* Len to be passed to function */
	int tp_state;			/* State to start thread at */
	pri_t tp_pri;			/* Priority to start threat at */
} thread_priv_t;

static int
thread_generic_wrapper(void *arg)
{
	thread_priv_t *tp = (thread_priv_t *)arg;
	void (*func)(void *);
	void *args;

	ASSERT(tp->tp_magic == TP_MAGIC);
	func = tp->tp_func;
	args = tp->tp_args;
	if (!(current->flags & PF_NO_SETAFFINITY))
		spl_housekeeping_affine_tsk(current);
	set_current_state(tp->tp_state);
	set_user_nice((kthread_t *)current, PRIO_TO_NICE(tp->tp_pri));
	kmem_free(tp->tp_name, tp->tp_name_size);
	kmem_free(tp, sizeof (thread_priv_t));

	if (func) {
		scoped_with_init_fs()
		    func(args);
	}

	return (0);
}

/*
 * Solaris style callers generally do not check for a NULL return because
 * thread_create() is expected to succeed.  Free our private state and
 * return NULL if thread creation fails.
 */
kthread_t *
__thread_create(caddr_t stk, size_t  stksize, thread_func_t func,
    const char *name, void *args, size_t len, proc_t *pp, int state, pri_t pri)
{
	thread_priv_t *tp;
	struct task_struct *tsk;
	char *p;

	/* Option pp is simply ignored */
	/* Variable stack size unsupported */
	ASSERT0P(stk);

	tp = kmem_alloc(sizeof (thread_priv_t), KM_PUSHPAGE);
	if (tp == NULL)
		return (NULL);

	tp->tp_magic = TP_MAGIC;
	tp->tp_name_size = strlen(name) + 1;

	tp->tp_name = kmem_alloc(tp->tp_name_size, KM_PUSHPAGE);
	if (tp->tp_name == NULL) {
		kmem_free(tp, sizeof (thread_priv_t));
		return (NULL);
	}

	strlcpy(tp->tp_name, name, tp->tp_name_size);

	/*
	 * Strip trailing "_thread" from passed name which will be the func
	 * name since the exposed API has no parameter for passing a name.
	 */
	p = strstr(tp->tp_name, "_thread");
	if (p)
		p[0] = '\0';

	tp->tp_func  = func;
	tp->tp_args  = args;
	tp->tp_len   = len;
	tp->tp_state = state;
	tp->tp_pri   = pri;

	tsk = spl_kthread_create(thread_generic_wrapper, (void *)tp,
	    "%s", tp->tp_name);
	if (tsk == NULL) {
		printk(KERN_WARNING "SPL: failed to create thread %s\n",
		    tp->tp_name);
		kmem_free(tp->tp_name, tp->tp_name_size);
		kmem_free(tp, sizeof (thread_priv_t));
		return (NULL);
	}

#if defined(HAVE_KTHREAD_AFFINE_PREFERRED)
	spl_kthread_affine_housekeeping(tsk);
#endif
	wake_up_process(tsk);
	return ((kthread_t *)tsk);
}
EXPORT_SYMBOL(__thread_create);

/*
 * Build the housekeeping CPU mask.  When boot is set, use the boot-time
 * DOMAIN mask intersected with the tick mask for preferred affinity
 * managed by the kernel; otherwise fill mask with the live mask,
 * including cpuset isolated partition filtering where available.
 */
static void
spl_housekeeping_cpumask_impl(cpumask_t *mask, boolean_t boot)
{
#if defined(SPL_HK_TYPE_DOMAIN)
	const struct cpumask *domain;
	const struct cpumask *tick;
	boolean_t fallback = B_FALSE;

	/*
	 * Newer kernels publish the housekeeping masks via RCU and may
	 * replace and free them as cpuset isolated partitions change.
	 * This is harmless on kernels where the masks are boot-static.
	 */
	rcu_read_lock();
#if defined(HAVE_KTHREAD_AFFINE_PREFERRED)
	domain = housekeeping_cpumask(boot ? SPL_HK_TYPE_DOMAIN_BOOT :
	    SPL_HK_TYPE_DOMAIN);
#else
	(void) boot;
	domain = housekeeping_cpumask(SPL_HK_TYPE_DOMAIN);
#endif
	tick = housekeeping_cpumask(SPL_HK_TYPE_TICK);
	cpumask_and(mask, domain, tick);
	if (cpumask_empty(mask)) {
		/*
		 * DOMAIN and TICK come from independent boot isolations.
		 * If they are disjoint, no mask satisfies both; prefer
		 * DOMAIN so threads avoid isolcpus= CPUs rather than
		 * failing creation, and leave nohz_full= CPUs available.
		 */
		cpumask_copy(mask, domain);
		fallback = B_TRUE;
	}
	rcu_read_unlock();
	cpumask_and(mask, mask, cpu_possible_mask);
	if (cpumask_empty(mask)) {
		/*
		 * Deliberate last resort: an empty affinity mask cannot be
		 * applied, so keep threads runnable on all possible CPUs
		 * and warn once.
		 */
		pr_warn_once("spl: no housekeeping CPUs, using all possible "
		    "CPUs\n");
		cpumask_copy(mask, cpu_possible_mask);
	} else if (fallback) {
		pr_warn_once("spl: disjoint isolcpus=/nohz_full= CPU sets, "
		    "using isolcpus housekeeping CPUs\n");
	}
#if defined(HAVE_CPUSET_CPU_IS_ISOLATED)
	if (!boot) {
		int cpu;

		/*
		 * cpuset_cpu_is_isolated() reads the boot-allocated
		 * isolated_cpus mask without callback_lock.  A concurrent
		 * partition update can only return a transient/stale answer;
		 * the mask is never freed, and a stale bit only affects this
		 * best-effort mask.
		 */
		for_each_cpu(cpu, mask) {
			if (cpuset_cpu_is_isolated(cpu))
				cpumask_clear_cpu(cpu, mask);
		}
		if (cpumask_empty(mask)) {
			/* Last-resort fallback; see above. */
			pr_warn_once("spl: all housekeeping CPUs are in "
			    "isolated partitions, using all possible CPUs\n");
			cpumask_copy(mask, cpu_possible_mask);
		}
	}
#endif
#else
	(void) boot;
	cpumask_copy(mask, cpu_possible_mask);
#endif
}

/*
 * Fill mask with the possible CPUs which are allowed to run housekeeping
 * work.  With no CPU isolation configured this is all possible CPUs.  The
 * domain mask covers isolcpus= and the tick mask covers nohz_full=, so
 * intersect both.  Where the kernel exposes cpuset_cpu_is_isolated(), also
 * exclude CPUs in cpuset isolated partitions.  Threads are kept off CPUs
 * isolated by isolcpus=, nohz_full=, or an isolated partition, unless no
 * usable CPU remains and the fallback applies.
 */
void
spl_housekeeping_cpumask(cpumask_t *mask)
{
	spl_housekeeping_cpumask_impl(mask, B_FALSE);
}

/*
 * Restrict a thread to the housekeeping CPUs, warning on failure.
 */
void
spl_housekeeping_affine_tsk(struct task_struct *tsk)
{
	cpumask_var_t mask;
	int err;

	if (!zalloc_cpumask_var(&mask, GFP_KERNEL)) {
		pr_warn_once("spl: unable to allocate CPU mask for %s\n",
		    tsk->comm);
		return;
	}
	spl_housekeeping_cpumask(mask);
	err = set_cpus_allowed_ptr(tsk, mask);
	if (err != 0) {
		pr_warn_once("spl: unable to set CPU mask for %s: %d\n",
		    tsk->comm, err);
	}
	free_cpumask_var(mask);
}

#if defined(HAVE_KTHREAD_AFFINE_PREFERRED)
static boolean_t
spl_kthread_affine_preferred_mask(struct task_struct *tsk,
    const struct cpumask *mask)
{
	int err = kthread_affine_preferred(tsk, mask);

	if (err != 0) {
		pr_warn_once("spl: unable to set preferred CPU mask for %s: "
		    "%d\n", tsk->comm, err);
		return (B_FALSE);
	}
	return (B_TRUE);
}

void
spl_kthread_affine_housekeeping(struct task_struct *tsk)
{
	cpumask_var_t mask;

	if (!zalloc_cpumask_var(&mask, GFP_KERNEL)) {
		pr_warn_once("spl: unable to allocate CPU mask for %s\n",
		    tsk->comm);
		return;
	}
	spl_housekeeping_cpumask_impl(mask, B_TRUE);
	(void) spl_kthread_affine_preferred_mask(tsk, mask);
	free_cpumask_var(mask);
}

boolean_t
spl_kthread_affine_cpu(struct task_struct *tsk, int cpu)
{
	return (spl_kthread_affine_preferred_mask(tsk, cpumask_of(cpu)));
}
#endif

/*
 * Return the number of online housekeeping CPUs.  Taskqs sized by CPU
 * count should scale with the CPUs their threads are allowed to run on.
 */
int
spl_housekeeping_cpu_count(void)
{
	cpumask_var_t mask;
	int count;

	if (!zalloc_cpumask_var(&mask, GFP_KERNEL))
		return (num_online_cpus());

	spl_housekeeping_cpumask(mask);
	cpumask_and(mask, mask, cpu_online_mask);
	count = cpumask_weight(mask);
	free_cpumask_var(mask);

	return (count);
}

/*
 * spl_kthread_create - Wrapper providing pre-3.13 semantics for
 * kthread_create() in which it is not killable and less likely
 * to return -ENOMEM.
 */
struct task_struct *
spl_kthread_create(int (*func)(void *), void *data, const char namefmt[], ...)
{
	struct task_struct *tsk;
	va_list args;
	char name[TASK_COMM_LEN];

	va_start(args, namefmt);
	vsnprintf(name, sizeof (name), namefmt, args);
	va_end(args);
	do {
		tsk = kthread_create(func, data, "%s", name);
		if (IS_ERR(tsk)) {
			if (signal_pending(current)) {
				clear_thread_flag(TIF_SIGPENDING);
				continue;
			}
			if (PTR_ERR(tsk) == -ENOMEM)
				continue;
			return (NULL);
		} else {
			spl_housekeeping_affine_tsk(tsk);
			return (tsk);
		}
	} while (1);
}
EXPORT_SYMBOL(spl_kthread_create);

/*
 * Extract the next pending signal from p_sig into p_cursig; stop the process
 * if a stop has been requested or if a traced signal is pending.
 */
int
issig(void)
{

	if (!signal_pending(current))
		return (0);

	spl_kernel_siginfo_t __info;
	sigset_t set;
	siginitsetinv(&set, 1ULL << (SIGSTOP - 1) | 1ULL << (SIGTSTP - 1));
	sigorsets(&set, &current->blocked, &set);

	spin_lock_irq(&current->sighand->siglock);
#if defined(HAVE_DEQUEUE_SIGNAL_4ARG)
	enum pid_type __type;
	if (dequeue_signal(current, &set, &__info, &__type) != 0) {
#elif defined(HAVE_DEQUEUE_SIGNAL_3ARG_TYPE)
	enum pid_type __type;
	if (dequeue_signal(&set, &__info, &__type) != 0) {
#else
	if (dequeue_signal(current, &set, &__info) != 0) {
#endif
		spin_unlock_irq(&current->sighand->siglock);
		kernel_signal_stop();

		/*
		 * Dequeued SIGSTOP/SIGTSTP.
		 * Check if process has other singal pending.
		 */
		if (signal_pending(current))
			return (1);

		return (0);
	}

	spin_unlock_irq(&current->sighand->siglock);

	return (1);
}

EXPORT_SYMBOL(issig);

/*
 * Check if the current thread is a memory reclaim thread.
 * Returns true if current thread is kswapd.
 */
int
current_is_reclaim_thread(void)
{
	return (current_is_kswapd());
}
EXPORT_SYMBOL(current_is_reclaim_thread);
