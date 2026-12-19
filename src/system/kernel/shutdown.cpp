/*
 * Copyright 2009, Olivier Coursière. All rights reserved.
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <kernel.h>
#include <smp.h>
#include <syscalls.h>
#include <team.h>
#include <util/AutoLock.h>


#define MAX_SHUTDOWN_HOOKS	16

struct shutdown_hook_entry {
	kernel_shutdown_hook	hook;
	void*					cookie;
};

static spinlock sShutdownHooksLock = B_SPINLOCK_INITIALIZER;
static shutdown_hook_entry sShutdownHooks[MAX_SHUTDOWN_HOOKS];
static int32 sShutdownHookCount = 0;


status_t
register_kernel_shutdown_hook(kernel_shutdown_hook hook, void* cookie)
{
	if (hook == NULL)
		return B_BAD_VALUE;

	InterruptsSpinLocker locker(sShutdownHooksLock);
	for (int32 i = 0; i < sShutdownHookCount; i++) {
		if (sShutdownHooks[i].hook == hook
			&& sShutdownHooks[i].cookie == cookie) {
			return B_OK;
		}
	}
	if (sShutdownHookCount >= MAX_SHUTDOWN_HOOKS)
		return B_NO_MEMORY;

	sShutdownHooks[sShutdownHookCount].hook = hook;
	sShutdownHooks[sShutdownHookCount].cookie = cookie;
	sShutdownHookCount++;
	return B_OK;
}


status_t
unregister_kernel_shutdown_hook(kernel_shutdown_hook hook, void* cookie)
{
	if (hook == NULL)
		return B_BAD_VALUE;

	InterruptsSpinLocker locker(sShutdownHooksLock);
	for (int32 i = 0; i < sShutdownHookCount; i++) {
		if (sShutdownHooks[i].hook == hook
			&& sShutdownHooks[i].cookie == cookie) {
			for (int32 j = i + 1; j < sShutdownHookCount; j++)
				sShutdownHooks[j - 1] = sShutdownHooks[j];
			sShutdownHookCount--;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


static void
run_shutdown_hooks(bool reboot)
{
	shutdown_hook_entry hooks[MAX_SHUTDOWN_HOOKS];
	int32 count = 0;

	cpu_status state = disable_interrupts();
	if (try_acquire_spinlock(&sShutdownHooksLock)) {
		count = sShutdownHookCount;
		for (int32 i = 0; i < count; i++)
			hooks[i] = sShutdownHooks[i];
		release_spinlock(&sShutdownHooksLock);
	}
	restore_interrupts(state);

	for (int32 i = count - 1; i >= 0; i--) {
		if (hooks[i].hook != NULL)
			hooks[i].hook(reboot, hooks[i].cookie);
	}
}


status_t
system_shutdown(bool reboot)
{
	int32 cookie = 0;
	team_info info;
	
	gKernelShutdown = true;
	
	// Now shutdown all system services!
	// TODO: Once we are sure we can shutdown the system on all hardware
	// checking reboot may not be necessary anymore.
	if (reboot) {
		while (get_next_team_info(&cookie, &info) == B_OK) {
			if (info.team == B_SYSTEM_TEAM)
				continue;
			kill_team(info.team);
		}
	}
	
	sync();

	// Give kernel drivers (e.g. IOMMU/VFIO passthrough) a chance to quiesce
	// hardware DMA and remapping before ACPI/firmware reset or power-off.
	run_shutdown_hooks(reboot);

	return arch_cpu_shutdown(reboot);
}


//	#pragma mark -


status_t
_user_shutdown(bool reboot)
{
	if (geteuid() != 0 || team_current_is_jailed())
		return B_NOT_ALLOWED;
	return system_shutdown(reboot);
}

