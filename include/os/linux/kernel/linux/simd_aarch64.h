// SPDX-License-Identifier: CDDL-1.0
/*
 * CDDL HEADER START
 *
 * The contents of this file are subject to the terms of the
 * Common Development and Distribution License (the "License").
 * You may not use this file except in compliance with the License.
 *
 * You can obtain a copy of the license at usr/src/OPENSOLARIS.LICENSE
 * or https://opensource.org/licenses/CDDL-1.0.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 *
 * When distributing Covered Code, include this CDDL HEADER in each
 * file and include the License file at usr/src/OPENSOLARIS.LICENSE.
 * If applicable, add the following below this CDDL HEADER, with the
 * fields enclosed by brackets "[]" replaced with your own identifying
 * information: Portions Copyright [yyyy] [name of copyright owner]
 *
 * CDDL HEADER END
 */

/*
 * Copyright (C) 2016 Romain Dolbeau <romain@dolbeau.org>.
 * Copyright (C) 2022 Tino Reichardt <milky-zfs@mcmilk.de>
 * Copyright (C) 2022 Sebastian Gottschall <s.gottschall@dd-wrt.com>
 */

/*
 * USER API:
 *
 * Kernel fpu methods:
 *	kfpu_allowed()
 *	kfpu_begin(kfpu_ctx_t *)
 *	kfpu_end(kfpu_ctx_t *)
 *	kfpu_init()
 *	kfpu_fini()
 *
 * A region of FPU use is bracketed by kfpu_begin() and kfpu_end(), which
 * take a kfpu_ctx_t that the caller declares for that region. It holds
 * whatever the platform needs to keep between the two calls.
 *
 * SIMD support:
 *
 * Following functions should be called to determine whether CPU feature
 * is supported. All functions are usable in kernel and user space.
 * If a SIMD algorithm is using more than one instruction set
 * all relevant feature test functions should be called.
 *
 * Supported features:
 *   zfs_neon_available()
 *   zfs_sha256_available()
 *   zfs_sha512_available()
 */

#ifndef _LINUX_SIMD_AARCH64_H
#define	_LINUX_SIMD_AARCH64_H

#include <sys/types.h>
#include <asm/neon.h>
#include <asm/elf.h>
#include <asm/hwcap.h>
#include <linux/version.h>
#include <asm/sysreg.h>

#define	ID_AA64PFR0_EL1		sys_reg(3, 0, 0, 1, 0)
#define	ID_AA64ISAR0_EL1	sys_reg(3, 0, 0, 6, 0)

#if defined(HAVE_KERNEL_NEON_STATE)
/*
 * Since Linux 7.0 the caller provides the buffer that holds the kernel mode
 * NEON state while it is live, so that the region can be preempted.
 */
typedef struct kfpu_ctx {
	struct user_fpsimd_state kc_state;
} kfpu_ctx_t;
#else
/* No state is kept between kfpu_begin() and kfpu_end(). */
typedef struct kfpu_ctx {
	char kfpu_unused;
} kfpu_ctx_t;
#endif

#if (defined(HAVE_KERNEL_NEON) && defined(CONFIG_KERNEL_MODE_NEON))
#define	kfpu_allowed()		1
#if defined(HAVE_KERNEL_NEON_STATE)
#define	kfpu_begin(ctx)		kernel_neon_begin(&(ctx)->kc_state)
#define	kfpu_end(ctx)		kernel_neon_end(&(ctx)->kc_state)
#else
#define	kfpu_begin(ctx)		((void) (ctx), kernel_neon_begin())
#define	kfpu_end(ctx)		((void) (ctx), kernel_neon_end())
#endif
#else
#define	kfpu_allowed()		0
#define	kfpu_begin(ctx)		((void) (ctx))
#define	kfpu_end(ctx)		((void) (ctx))
#endif
#define	kfpu_init()		(0)
#define	kfpu_fini()		do {} while (0)

/* BEGIN CSTYLED */
#define	get_ftr(id) ({				\
	unsigned long __val;			\
	asm("mrs %0, "#id : "=r" (__val));	\
	__val;					\
})
/* END CSTYLED */

/*
 * Check if NEON is available
 */
static inline boolean_t
zfs_neon_available(void)
{
	unsigned long ftr = (get_ftr(ID_AA64PFR0_EL1) >> 20) & 0xf;

	/*
	 * ID_AA64PFR0_EL1.AdvSIMD is a signed field: 0b1111 means not
	 * implemented, and any non-negative value means implemented.
	 */
	return (ftr < 0x8);
}

/*
 * Check if SHA256 is available
 */
static inline boolean_t
zfs_sha256_available(void)
{
	unsigned long ftr = (get_ftr(ID_AA64ISAR0_EL1) >> 12) & 0xf;
	return (ftr >= 1);
}

/*
 * Check if SHA512 is available
 */
static inline boolean_t
zfs_sha512_available(void)
{
	unsigned long ftr = (get_ftr(ID_AA64ISAR0_EL1) >> 12) & 0xf;
	return (ftr >= 2);
}

#endif /* _LINUX_SIMD_AARCH64_H */
