/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_ARCH_SYSTEM_SUSPEND_H
#define _KERNEL_ARCH_SYSTEM_SUSPEND_H

#include <Errors.h>
#include <SupportDefs.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__x86_64__)
status_t arch_system_suspend_s3(uint32 timeoutSeconds, bool* _rtcWoke,
	bool* _apOnline);
#else
static inline status_t
arch_system_suspend_s3(uint32 timeoutSeconds, bool* _rtcWoke, bool* _apOnline)
{
	(void)timeoutSeconds;
	(void)_rtcWoke;
	(void)_apOnline;
	return B_NOT_SUPPORTED;
}
#endif

#ifdef __cplusplus
}
#endif

#endif	/* _KERNEL_ARCH_SYSTEM_SUSPEND_H */
