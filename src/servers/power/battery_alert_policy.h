/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BATTERY_ALERT_POLICY_H
#define _BATTERY_ALERT_POLICY_H


#include <stddef.h>
#include <stdint.h>
#include <stdio.h>


// Bitmask values matching headers/private/device/power_managment.h
static const uint32_t kBatteryStateDischarging = 0x01;
static const uint32_t kBatteryStateCharging = 0x02;
static const uint32_t kBatteryStateCritical = 0x04;
static const uint32_t kBatteryStateNotCharging = 0x08;

static const uint32_t kAcpiBatteryUnitMW = 0;
static const uint32_t kAcpiBatteryUnitMA = 1;
static const uint32_t kAcpiBatteryUnknown = 0xffffffffU;

// Alert thresholds & hysteresis
static const int32_t kBatteryLowPercent = 15;
static const int32_t kBatteryCriticalPercent = 5;
static const int32_t kBatteryHysteresisPercent = 3;

static const int64_t kBatteryLowTimeSeconds = 30 * 60;
static const int64_t kBatteryCriticalTimeSeconds = 10 * 60;
static const int64_t kBatteryTimeHysteresisSeconds = 5 * 60;
static const int64_t kBatteryMaxValidTimeSeconds = 100 * 3600;


enum BatteryAlertLevel {
	kBatteryAlertNone = 0,
	kBatteryAlertLow = 1,
	kBatteryAlertCritical = 2
};


struct BatteryReading {
	uint32_t	state;
	uint32_t	currentRate;
	uint32_t	capacity;
	uint32_t	lastFullCharge;
	uint32_t	designCapacity;
	uint32_t	powerUnit;
	uint32_t	voltage;
	uint32_t	designVoltage;
};


struct AggregateBatteryStatus {
	bool		hasBattery;
	bool		discharging;
	bool		charging;
	bool		criticalState;
	uint32_t	validBatteryCount;
	int32_t		percent;
	bool		hasValidTime;
	int64_t		timeRemainingSeconds;
};


inline AggregateBatteryStatus
aggregate_battery_readings(const BatteryReading* readings, size_t count)
{
	AggregateBatteryStatus result;
	result.hasBattery = false;
	result.discharging = false;
	result.charging = false;
	result.criticalState = false;
	result.validBatteryCount = 0;
	result.percent = 0;
	result.hasValidTime = false;
	result.timeRemainingSeconds = -1;

	if (readings == NULL || count == 0)
		return result;

	// Check whether valid batteries mix mW and mA units.
	bool sawMW = false;
	bool sawMA = false;
	for (size_t i = 0; i < count; ++i) {
		const BatteryReading& r = readings[i];
		if (r.lastFullCharge == 0 || r.lastFullCharge == kAcpiBatteryUnknown
			|| r.capacity == kAcpiBatteryUnknown) {
			continue;
		}
		if (r.powerUnit == kAcpiBatteryUnitMA)
			sawMA = true;
		else
			sawMW = true;
	}
	const bool normalizeToMW = sawMW && sawMA;

	uint64_t totalCapacity = 0;
	uint64_t totalFull = 0;
	uint64_t totalRate = 0;
	bool anyDischarging = false;
	bool anyCharging = false;
	bool allCritical = true;

	for (size_t i = 0; i < count; ++i) {
		const BatteryReading& r = readings[i];
		if (r.lastFullCharge == 0 || r.lastFullCharge == kAcpiBatteryUnknown
			|| r.capacity == kAcpiBatteryUnknown) {
			continue;
		}

		uint64_t full = r.lastFullCharge;
		uint64_t cap = r.capacity <= r.lastFullCharge ? r.capacity : full;
		uint64_t rate = (r.currentRate != kAcpiBatteryUnknown)
			? r.currentRate : 0;

		if (normalizeToMW && r.powerUnit == kAcpiBatteryUnitMA) {
			uint64_t mv = (r.designVoltage != 0
				&& r.designVoltage != kAcpiBatteryUnknown)
				? r.designVoltage
				: ((r.voltage != 0 && r.voltage != kAcpiBatteryUnknown)
					? r.voltage : 0);
			if (mv > 0) {
				full = (full * mv) / 1000ULL;
				cap = (cap * mv) / 1000ULL;
				rate = (rate * mv) / 1000ULL;
			}
		}

		if (full == 0)
			continue;

		result.validBatteryCount++;
		totalCapacity += cap;
		totalFull += full;
		totalRate += rate;

		if ((r.state & kBatteryStateDischarging) != 0)
			anyDischarging = true;
		if ((r.state & kBatteryStateCharging) != 0)
			anyCharging = true;
		if ((r.state & kBatteryStateCritical) == 0)
			allCritical = false;
	}

	if (result.validBatteryCount == 0 || totalFull == 0)
		return result;

	result.hasBattery = true;
	result.charging = anyCharging;
	result.discharging = anyDischarging && !anyCharging;
	result.criticalState = allCritical;

	uint64_t pct = (totalCapacity * 100ULL + (totalFull / 2ULL)) / totalFull;
	if (pct > 100ULL)
		pct = 100ULL;
	result.percent = (int32_t)pct;

	if (result.discharging && totalRate > 0) {
		uint64_t secs = (totalCapacity * 3600ULL) / totalRate;
		if (secs <= (uint64_t)kBatteryMaxValidTimeSeconds) {
			result.hasValidTime = true;
			result.timeRemainingSeconds = (int64_t)secs;
		}
	}

	return result;
}


class BatteryAlertTracker {
public:
	BatteryAlertTracker()
		:
		fNotifiedLow(false),
		fNotifiedCritical(false)
	{
	}

	/*!	Updates hysteresis/reset state and returns the alert level that should
		be delivered for \a status without locking out retries until
		MarkNotified() is called.
	*/
	BatteryAlertLevel Evaluate(const AggregateBatteryStatus& status)
	{
		if (!status.hasBattery)
			return kBatteryAlertNone;

		if (!status.discharging) {
			fNotifiedLow = false;
			fNotifiedCritical = false;
			return kBatteryAlertNone;
		}

		// Reset hysteresis when charge & estimated runtime recover clearly
		// above each threshold while discharging (e.g. battery hot-swap or
		// heavy transient load ending).
		const bool aboveCriticalHysteresis
			= !status.criticalState
			&& status.percent > (kBatteryCriticalPercent
				+ kBatteryHysteresisPercent)
			&& (!status.hasValidTime
				|| status.timeRemainingSeconds > (kBatteryCriticalTimeSeconds
					+ kBatteryTimeHysteresisSeconds));
		if (aboveCriticalHysteresis)
			fNotifiedCritical = false;

		const bool aboveLowHysteresis
			= !status.criticalState
			&& status.percent > (kBatteryLowPercent + kBatteryHysteresisPercent)
			&& (!status.hasValidTime
				|| status.timeRemainingSeconds > (kBatteryLowTimeSeconds
					+ kBatteryTimeHysteresisSeconds));
		if (aboveLowHysteresis)
			fNotifiedLow = false;

		const bool isCritical = status.criticalState
			|| status.percent <= kBatteryCriticalPercent
			|| (status.hasValidTime
				&& status.timeRemainingSeconds <= kBatteryCriticalTimeSeconds);
		if (isCritical) {
			return fNotifiedCritical
				? kBatteryAlertNone : kBatteryAlertCritical;
		}

		const bool isLow = status.percent <= kBatteryLowPercent
			|| (status.hasValidTime
				&& status.timeRemainingSeconds <= kBatteryLowTimeSeconds);
		if (isLow) {
			return fNotifiedLow ? kBatteryAlertNone : kBatteryAlertLow;
		}

		return kBatteryAlertNone;
	}

	void MarkNotified(BatteryAlertLevel level)
	{
		if (level == kBatteryAlertCritical) {
			fNotifiedCritical = true;
			fNotifiedLow = true;
		} else if (level == kBatteryAlertLow) {
			fNotifiedLow = true;
		}
	}

	BatteryAlertLevel Update(const AggregateBatteryStatus& status)
	{
		BatteryAlertLevel alert = Evaluate(status);
		MarkNotified(alert);
		return alert;
	}

	bool HasNotifiedLow() const { return fNotifiedLow; }
	bool HasNotifiedCritical() const { return fNotifiedCritical; }

private:
	bool	fNotifiedLow;
	bool	fNotifiedCritical;
};


inline void
format_battery_alert(BatteryAlertLevel level,
	const AggregateBatteryStatus& status,
	char* titleOut, size_t titleSize,
	char* bodyOut, size_t bodySize)
{
	if (titleOut != NULL && titleSize > 0) {
		snprintf(titleOut, titleSize, "%s",
			level == kBatteryAlertCritical ? "Battery Critical" : "Battery Low");
	}

	if (bodyOut == NULL || bodySize == 0)
		return;

	char timeText[48];
	timeText[0] = '\0';
	if (status.hasValidTime && status.timeRemainingSeconds >= 0) {
		if (status.timeRemainingSeconds < 60) {
			snprintf(timeText, sizeof(timeText), " (< 1 min)");
		} else {
			int64_t totalMinutes = (status.timeRemainingSeconds + 30) / 60;
			int64_t hours = totalMinutes / 60;
			int64_t minutes = totalMinutes % 60;
			if (hours > 0) {
				snprintf(timeText, sizeof(timeText), " (%lld h %02lld min)",
					(long long)hours, (long long)minutes);
			} else {
				snprintf(timeText, sizeof(timeText), " (%lld min)",
					(long long)minutes);
			}
		}
	}

	const char* action = level == kBatteryAlertCritical
		? "Save your work and plug in your charger immediately."
		: "Plug in your charger soon.";

	snprintf(bodyOut, bodySize, "%d%% remaining%s. %s",
		(int)status.percent, timeText, action);
}


// Adaptive polling intervals (microseconds)
static const int64_t kBatteryPollNormalUs = 15 * 1000000LL;
static const int64_t kBatteryPollLowUs = 5 * 1000000LL;
static const int64_t kBatteryPollPendingDeliveryUs = 2 * 1000000LL;


inline int64_t
next_battery_poll_interval_us(const AggregateBatteryStatus& status,
	bool deliveryPending)
{
	if (deliveryPending)
		return kBatteryPollPendingDeliveryUs;

	if (status.hasBattery && status.discharging) {
		const bool nearThreshold = status.criticalState
			|| status.percent <= kBatteryLowPercent
			|| (status.hasValidTime
				&& status.timeRemainingSeconds <= kBatteryLowTimeSeconds);
		if (nearThreshold)
			return kBatteryPollLowUs;
	}

	return kBatteryPollNormalUs;
}


#endif // _BATTERY_ALERT_POLICY_H
