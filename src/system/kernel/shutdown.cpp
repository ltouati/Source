/*
 * Copyright 2009, Olivier Coursière. All rights reserved.
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <interrupts.h>
#include <kernel.h>
#include <syscalls.h>
#include <team.h>
#include <vfs.h>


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
	
	// Best-effort non-blocking TCP teardown before syncing disks so queued FIN
	// segments can leave the NIC while filesystems flush.
	size_t closedConnections = 0;
	bigtime_t shutdownStart = 0;
	if (are_interrupts_enabled()) {
		closedConnections = socket_shutdown_connections();
		if (closedConnections > 0)
			shutdownStart = system_time();
	}

	sync();

	if (closedConnections > 0 && are_interrupts_enabled()) {
		const bigtime_t kTcpShutdownDrainTime = 200000;
		bigtime_t elapsed = system_time() - shutdownStart;
		if (elapsed >= 0 && elapsed < kTcpShutdownDrainTime)
			snooze(kTcpShutdownDrainTime - elapsed);
	}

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

