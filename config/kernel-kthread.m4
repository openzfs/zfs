dnl # SPDX-License-Identifier: CDDL-1.0
AC_DEFUN([ZFS_AC_KERNEL_KTHREAD_COMPLETE_AND_EXIT], [
	dnl #
	dnl # 5.17 API,
	dnl # cead18552660702a4a46f58e65188fe5f36e9dfe ("exit: Rename complete_and_exit to kthread_complete_and_exit")
	dnl #
	dnl # Also moves the definition from include/linux/kernel.h to include/linux/kthread.h
	dnl #
	AC_MSG_CHECKING([whether kthread_complete_and_exit() is available])
	ZFS_LINUX_TEST_RESULT([kthread_complete_and_exit], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(SPL_KTHREAD_COMPLETE_AND_EXIT, kthread_complete_and_exit, [kthread_complete_and_exit() available])
	], [
		AC_MSG_RESULT(no)
		AC_DEFINE(SPL_KTHREAD_COMPLETE_AND_EXIT, complete_and_exit, [using complete_and_exit() instead])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_KTHREAD_DEQUEUE_SIGNAL], [
	dnl #
	dnl # prehistory:
	dnl #     int dequeue_signal(struct task_struct *task, sigset_t *mask,
	dnl #         siginfo_t *info)
	dnl #
	dnl # 4.20: kernel_siginfo_t introduced, replaces siginfo_t
	dnl #     int dequeue_signal(struct task_struct *task, sigset_t *mask,
	dnl           kernel_siginfo_t *info)
	dnl #
	dnl # 5.17: enum pid_type introduced as 4th arg
	dnl #     int dequeue_signal(struct task_struct *task, sigset_t *mask,
	dnl #         kernel_siginfo_t *info, enum pid_type *type)
	dnl #
	dnl # 6.12: first arg struct_task* removed
	dnl #     int dequeue_signal(sigset_t *mask, kernel_siginfo_t *info,
	dnl #         enum pid_type *type)
	dnl #
	AC_MSG_CHECKING([whether dequeue_signal() takes 4 arguments])
	ZFS_LINUX_TEST_RESULT([kthread_dequeue_signal_4arg], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_DEQUEUE_SIGNAL_4ARG, 1,
		    [dequeue_signal() takes 4 arguments])
	], [
		AC_MSG_RESULT(no)
		AC_MSG_CHECKING([whether 3-arg dequeue_signal() takes a type argument])
		ZFS_LINUX_TEST_RESULT([kthread_dequeue_signal_3arg_type], [
			AC_MSG_RESULT(yes)
			AC_DEFINE(HAVE_DEQUEUE_SIGNAL_3ARG_TYPE, 1,
			    [3-arg dequeue_signal() takes a type argument])
		], [
			AC_MSG_RESULT(no)
		])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_KTHREAD_COMPLETE_AND_EXIT], [
	ZFS_LINUX_TEST_SRC([kthread_complete_and_exit], [
		#include <linux/kthread.h>
	], [
		struct completion *completion = NULL;
		long code = 0;

		kthread_complete_and_exit(completion, code);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_KTHREAD_DEQUEUE_SIGNAL], [
	ZFS_LINUX_TEST_SRC([kthread_dequeue_signal_4arg], [
		#include <linux/sched/signal.h>
	], [
		struct task_struct *task = NULL;
		sigset_t *mask = NULL;
		kernel_siginfo_t *info = NULL;
		enum pid_type *type = NULL;
		int error __attribute__ ((unused));

		error = dequeue_signal(task, mask, info, type);
	])

	ZFS_LINUX_TEST_SRC([kthread_dequeue_signal_3arg_type], [
		#include <linux/sched/signal.h>
	], [
		sigset_t *mask = NULL;
		kernel_siginfo_t *info = NULL;
		enum pid_type *type = NULL;
		int error __attribute__ ((unused));

		error = dequeue_signal(mask, info, type);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_KTHREAD_HK_DOMAIN], [
	dnl #
	dnl # 5.18 API changed enum hk_flags to enum hk_type and renamed the
	dnl # HK_FLAG_* values to HK_TYPE_*.
	dnl #
	AC_MSG_CHECKING([whether housekeeping_cpumask(HK_TYPE_DOMAIN/HK_TYPE_TICK) is available])
	ZFS_LINUX_TEST_RESULT([housekeeping_cpumask_hk_type_domain], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_HK_TYPE_DOMAIN, 1,
		    [housekeeping_cpumask() takes enum hk_type])
	], [
		AC_MSG_RESULT(no)
		AC_MSG_CHECKING([whether housekeeping_cpumask(HK_FLAG_DOMAIN/HK_FLAG_TICK) is available])
		ZFS_LINUX_TEST_RESULT([housekeeping_cpumask_hk_flag_domain], [
			AC_MSG_RESULT(yes)
			AC_DEFINE(HAVE_HK_FLAG_DOMAIN, 1,
			    [housekeeping_cpumask() takes enum hk_flags])
		], [
			AC_MSG_RESULT(no)
		])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_KTHREAD_AFFINE_PREFERRED], [
	dnl #
	dnl # kthread_affine_preferred() was added in 6.14 and exported in 6.17;
	dnl # HK_TYPE_DOMAIN_BOOT was added in 7.0.  Requiring both selects
	dnl # preferred affinity, which follows dynamic cpuset isolated partition
	dnl # updates, on 7.0 and newer kernels.
	dnl #
	AC_MSG_CHECKING([whether kthread_affine_preferred() is available])
	ZFS_LINUX_TEST_RESULT_SYMBOL([kthread_affine_preferred],
	    [kthread_affine_preferred], [kernel/kthread.c], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_KTHREAD_AFFINE_PREFERRED, 1,
		    [kthread_affine_preferred() is available])
	], [
		AC_MSG_RESULT(no)
	])
])

AC_DEFUN([ZFS_AC_KERNEL_CPUSET_CPU_IS_ISOLATED], [
	dnl #
	dnl # cpuset_cpu_is_isolated() is available in 6.8-6.19 and was removed
	dnl # in 7.0, when cpuset isolated partitions moved to housekeeping updates.
	dnl #
	AC_MSG_CHECKING([whether cpuset_cpu_is_isolated() is available])
	ZFS_LINUX_TEST_RESULT_SYMBOL([cpuset_cpu_is_isolated],
	    [cpuset_cpu_is_isolated], [kernel/cgroup/cpuset.c], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_CPUSET_CPU_IS_ISOLATED, 1,
		    [cpuset_cpu_is_isolated() is available])
	], [
		AC_MSG_RESULT(no)
	])
])

AC_DEFUN([ZFS_AC_KERNEL_KTHREAD], [
	ZFS_AC_KERNEL_KTHREAD_COMPLETE_AND_EXIT
	ZFS_AC_KERNEL_KTHREAD_DEQUEUE_SIGNAL
	ZFS_AC_KERNEL_KTHREAD_HK_DOMAIN
	ZFS_AC_KERNEL_KTHREAD_AFFINE_PREFERRED
	ZFS_AC_KERNEL_CPUSET_CPU_IS_ISOLATED
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_KTHREAD_HK_DOMAIN], [
	ZFS_LINUX_TEST_SRC([housekeeping_cpumask_hk_type_domain], [
		#include <linux/sched/isolation.h>
	], [
		const struct cpumask *domain __attribute__ ((unused));
		const struct cpumask *tick __attribute__ ((unused));

		domain = housekeeping_cpumask(HK_TYPE_DOMAIN);
		tick = housekeeping_cpumask(HK_TYPE_TICK);
	])

	ZFS_LINUX_TEST_SRC([housekeeping_cpumask_hk_flag_domain], [
		#include <linux/sched/isolation.h>
	], [
		const struct cpumask *domain __attribute__ ((unused));
		const struct cpumask *tick __attribute__ ((unused));

		domain = housekeeping_cpumask(HK_FLAG_DOMAIN);
		tick = housekeeping_cpumask(HK_FLAG_TICK);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_KTHREAD_AFFINE_PREFERRED], [
	ZFS_LINUX_TEST_SRC([kthread_affine_preferred], [
		#include <linux/kthread.h>
		#include <linux/sched/isolation.h>
	], [
		const struct cpumask *mask __attribute__ ((unused));
		int (*affine_preferred)(struct task_struct *,
		    const struct cpumask *) __attribute__ ((unused));

		mask = housekeeping_cpumask(HK_TYPE_DOMAIN_BOOT);
		affine_preferred = kthread_affine_preferred;
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_CPUSET_CPU_IS_ISOLATED], [
	ZFS_LINUX_TEST_SRC([cpuset_cpu_is_isolated], [
		#include <linux/cpuset.h>
	], [
		bool isolated __attribute__ ((unused));

		isolated = cpuset_cpu_is_isolated(0);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_KTHREAD], [
	ZFS_AC_KERNEL_SRC_KTHREAD_COMPLETE_AND_EXIT
	ZFS_AC_KERNEL_SRC_KTHREAD_DEQUEUE_SIGNAL
	ZFS_AC_KERNEL_SRC_KTHREAD_HK_DOMAIN
	ZFS_AC_KERNEL_SRC_KTHREAD_AFFINE_PREFERRED
	ZFS_AC_KERNEL_SRC_CPUSET_CPU_IS_ISOLATED
])
