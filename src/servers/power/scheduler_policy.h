/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _POWER_SCHEDULER_POLICY_H
#define _POWER_SCHEDULER_POLICY_H


#include <stdint.h>


static inline int32_t
power_scheduler_mode_for_ac(bool acOnline, int32_t lowLatencyMode,
	int32_t powerSavingMode)
{
	return acOnline ? lowLatencyMode : powerSavingMode;
}


static inline bool
power_scheduler_should_apply_ac(bool autoSwitchEnabled, bool hasACStatus,
	bool lidLowPowerActive)
{
	return autoSwitchEnabled && hasACStatus && !lidLowPowerActive;
}


static inline int32_t
power_scheduler_mode_on_lid_open(bool autoSwitchEnabled, bool hasACStatus,
	bool acOnline, bool acChangedWhileClosed, int32_t savedPreLidMode,
	int32_t lowLatencyMode, int32_t powerSavingMode)
{
	if (autoSwitchEnabled && hasACStatus && acChangedWhileClosed) {
		return power_scheduler_mode_for_ac(acOnline, lowLatencyMode,
			powerSavingMode);
	}
	return savedPreLidMode;
}


#endif // _POWER_SCHEDULER_POLICY_H
