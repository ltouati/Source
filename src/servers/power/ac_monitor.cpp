/*
 * Copyright 2013, 2026, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2005, Nathan Whitehorn.
 *
 * Distributed under the terms of the MIT License.
 */


#include "ac_monitor.h"

#include "battery_monitor.h"
#include "lid_monitor.h"
#include "scheduler_policy.h"

#include <errno.h>
#include <fcntl.h>
#include <scheduler.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>


ACMonitor::ACMonitor(BatteryMonitor* batteryMonitor, LidMonitor* lidMonitor)
	:
	fBatteryMonitor(batteryMonitor),
	fLidMonitor(lidMonitor),
	fACOnline(true),
	fHasStatus(false)
{
	int fd = open("/dev/power/acpi_ac/0", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd >= 0) {
		fFDs.insert(fd);
		uint8 status = 0;
		ssize_t bytesRead;
		do {
			bytesRead = pread(fd, &status, sizeof(status), 0);
		} while (bytesRead < 0 && errno == EINTR);
		if (bytesRead == (ssize_t)sizeof(status)) {
			fACOnline = status != 0;
			fHasStatus = true;
			if (fBatteryMonitor != NULL)
				fBatteryMonitor->SetACOnline(fACOnline);
			ApplySchedulerMode();
		}
	}
}


ACMonitor::~ACMonitor()
{
	for (std::set<int>::iterator it = fFDs.begin(); it != fFDs.end(); ++it)
		close(*it);
}


void
ACMonitor::ApplySchedulerMode()
{
	bool lidLowPower = fLidMonitor != NULL && fLidMonitor->IsLowPowerActive();
	if (!power_scheduler_should_apply_ac(fHasStatus, lidLowPower))
		return;

	int32 targetMode = power_scheduler_mode_for_ac(fACOnline,
		SCHEDULER_MODE_LOW_LATENCY, SCHEDULER_MODE_POWER_SAVING);
	if (get_scheduler_mode() == targetMode)
		return;

	status_t status = set_scheduler_mode(targetMode);
	if (status != B_OK) {
		syslog(LOG_ERR, "power_daemon: failed to switch scheduler mode: %s\n",
			strerror(status));
	} else {
		syslog(LOG_INFO, "power_daemon: AC %s, scheduler set to %s\n",
			fACOnline ? "online" : "offline",
			fACOnline ? "low latency" : "power saving");
	}
}


void
ACMonitor::HandleEvent(int fd)
{
	uint8 status = 0;
	ssize_t bytesRead;
	do {
		bytesRead = pread(fd, &status, sizeof(status), 0);
	} while (bytesRead < 0 && errno == EINTR);
	if (bytesRead != (ssize_t)sizeof(status))
		return;

	fACOnline = status != 0;
	fHasStatus = true;
	ApplySchedulerMode();

	if (fBatteryMonitor != NULL) {
		fBatteryMonitor->SetACOnline(fACOnline);
		fBatteryMonitor->TriggerCheck();
	}
}
