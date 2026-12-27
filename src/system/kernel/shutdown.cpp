/*
 * Copyright 2009, Olivier Coursière. All rights reserved.
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <new>

#include <OS.h>
#include <kernel.h>
#include <syscalls.h>
#include <team.h>
#include <vfs.h>


namespace {

static const bigtime_t kTcpShutdownDrainTime = 200000;

struct bounded_shutdown_context {
	sem_id	doneSem;
	int32	refCount;
	size_t	closedCount;
};


static void
release_bounded_shutdown_context(bounded_shutdown_context* context)
{
	if (atomic_add(&context->refCount, -1) == 1) {
		delete_sem(context->doneSem);
		delete context;
	}
}


static int32
tcp_shutdown_worker(void* data)
{
	bounded_shutdown_context* context
		= static_cast<bounded_shutdown_context*>(data);
	context->closedCount = socket_shutdown_connections();
	release_sem(context->doneSem);
	release_bounded_shutdown_context(context);
	return B_OK;
}


static int32
sync_shutdown_worker(void* data)
{
	bounded_shutdown_context* context
		= static_cast<bounded_shutdown_context*>(data);
	sync();
	release_sem(context->doneSem);
	release_bounded_shutdown_context(context);
	return B_OK;
}


static bool
run_bounded_shutdown_worker(const char* threadName, const char* semName,
	int32 (*workerEntry)(void*), bool drainRemainderOnClosed)
{
	bounded_shutdown_context* context
		= new(std::nothrow) bounded_shutdown_context;
	if (context == NULL)
		return false;

	context->doneSem = create_sem(0, semName);
	if (context->doneSem < 0) {
		delete context;
		return false;
	}
	context->refCount = 2;
	context->closedCount = 0;

	thread_id worker = spawn_kernel_thread(workerEntry, threadName,
		B_NORMAL_PRIORITY, context);
	if (worker < 0) {
		delete_sem(context->doneSem);
		delete context;
		return false;
	}

	bigtime_t start = system_time();
	resume_thread(worker);

	status_t waitStatus = acquire_sem_etc(context->doneSem, 1,
		B_RELATIVE_TIMEOUT, kTcpShutdownDrainTime);
	bool hadActivity = (waitStatus != B_OK) || (context->closedCount > 0);
	if (drainRemainderOnClosed && waitStatus == B_OK && context->closedCount > 0) {
		bigtime_t elapsed = system_time() - start;
		if (elapsed >= 0 && elapsed < kTcpShutdownDrainTime)
			snooze(kTcpShutdownDrainTime - elapsed);
	}

	release_bounded_shutdown_context(context);
	return hadActivity;
}

}	// namespace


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

	// Best-effort TCP teardown after syncing disks (so network-backed volumes
	// like nbd/NFSv4 stay connected through the initial sync()), bounded to
	// 200 ms on a worker thread so a stalled NIC driver cannot hang shutdown.
	// Note: if arch_cpu_shutdown(false) returns B_NOT_SUPPORTED (for example
	// on x86_64 without working ACPI), these TCP connections remain shut down
	// because there is no pre-check for power-off support, so mounted network
	// disks such as nbd may block on later writes or a subsequent reboot sync().
	bool tcpActivity = run_bounded_shutdown_worker("tcp shutdown",
		"tcp shutdown drain", &tcp_shutdown_worker, true);

	// On power-off userland processes are still running and may write state
	// during the 200 ms TCP drain window; flush local disks with a bounded
	// sync() so a disconnected network volume cannot hang power-off.
	if (!reboot && tcpActivity) {
		run_bounded_shutdown_worker("shutdown sync", "shutdown sync drain",
			&sync_shutdown_worker, false);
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

