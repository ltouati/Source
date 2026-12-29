/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>

#include "scheduler_policy.h"


static const int32_t kLowLatency = 0;
static const int32_t kPowerSaving = 1;

static int sFailures = 0;

#define CHECK(expr)                                                           \
	do {                                                                      \
		if (!(expr)) {                                                        \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
			sFailures++;                                                      \
		}                                                                     \
	} while (0)


struct SimulatedDaemon {
	bool hasAC;
	bool acOnline;
	bool lidClosed;
	bool lidLowPowerEnabled;
	int32_t savedPreLidMode;
	int32_t currentMode;

	SimulatedDaemon(bool acPresent, bool initialACOnline)
		:
		hasAC(acPresent),
		acOnline(initialACOnline),
		lidClosed(false),
		lidLowPowerEnabled(true),
		savedPreLidMode(-1),
		currentMode(kLowLatency)
	{
		if (hasAC)
			ApplyACMode();
	}

	bool LidLowPowerActive() const
	{
		return lidClosed && lidLowPowerEnabled;
	}

	void ApplyACMode()
	{
		if (!power_scheduler_should_apply_ac(hasAC, LidLowPowerActive()))
			return;
		currentMode = power_scheduler_mode_for_ac(acOnline, kLowLatency,
			kPowerSaving);
	}

	void OnACChange(bool online)
	{
		hasAC = true;
		acOnline = online;
		ApplyACMode();
	}

	void OnLidClose()
	{
		lidClosed = true;
		if (lidLowPowerEnabled) {
			savedPreLidMode = currentMode;
			currentMode = kPowerSaving;
		}
	}

	void OnLidOpen()
	{
		lidClosed = false;
		int32_t next = power_scheduler_mode_on_lid_open(hasAC, acOnline,
			savedPreLidMode, kLowLatency, kPowerSaving);
		savedPreLidMode = -1;
		if (next >= 0)
			currentMode = next;
	}
};


static void
test_boot_and_ac_toggle()
{
	SimulatedDaemon onBattery(true, false);
	CHECK(onBattery.currentMode == kPowerSaving);

	onBattery.OnACChange(true);
	CHECK(onBattery.currentMode == kLowLatency);

	onBattery.OnACChange(false);
	CHECK(onBattery.currentMode == kPowerSaving);

	SimulatedDaemon onAC(true, true);
	CHECK(onAC.currentMode == kLowLatency);
}


static void
test_ac_close_lid_unplug_open_lid_stays_power_saving()
{
	// AC -> close lid -> unplug AC -> open lid (on battery):
	// must NOT restore stale kLowLatency snapshot.
	SimulatedDaemon d(true, true);
	CHECK(d.currentMode == kLowLatency);

	d.OnLidClose();
	CHECK(d.currentMode == kPowerSaving);

	d.OnACChange(false);
	CHECK(d.currentMode == kPowerSaving);

	d.OnLidOpen();
	CHECK(d.currentMode == kPowerSaving);
}


static void
test_battery_close_lid_plug_ac_stays_low_power_until_open()
{
	// Battery -> close lid -> plug AC -> must stay kPowerSaving while closed
	// -> open lid (on AC) -> must switch to kLowLatency (not stale snapshot).
	SimulatedDaemon d(true, false);
	CHECK(d.currentMode == kPowerSaving);

	d.OnLidClose();
	CHECK(d.currentMode == kPowerSaving);

	d.OnACChange(true);
	CHECK(d.currentMode == kPowerSaving);

	d.OnLidOpen();
	CHECK(d.currentMode == kLowLatency);
}


static void
test_no_ac_adapter_restores_pre_lid_snapshot()
{
	SimulatedDaemon d(false, false);
	d.currentMode = kLowLatency;

	d.OnLidClose();
	CHECK(d.currentMode == kPowerSaving);

	d.OnLidOpen();
	CHECK(d.currentMode == kLowLatency);
}


int
main()
{
	test_boot_and_ac_toggle();
	test_ac_close_lid_unplug_open_lid_stays_power_saving();
	test_battery_close_lid_plug_ac_stays_low_power_until_open();
	test_no_ac_adapter_restores_pre_lid_snapshot();

	if (sFailures != 0) {
		fprintf(stderr, "SchedulerPolicyTest: %d failure(s)\n", sFailures);
		return EXIT_FAILURE;
	}
	printf("SchedulerPolicyTest: all 4 tests passed\n");
	return EXIT_SUCCESS;
}
