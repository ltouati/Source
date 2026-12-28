/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host and target unit tests for power_daemon battery aggregation, threshold,
 * hysteresis, and alert formatting policy.
 *
 * Build & run on host with:
 *   c++ -std=c++98 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I../../../servers/power BatteryAlertPolicyTest.cpp \
 *       -o /tmp/battery_alert_policy_test && /tmp/battery_alert_policy_test
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "battery_alert_policy.h"

static int sFailures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

static BatteryReading
make_reading(uint32_t state, uint32_t capacity, uint32_t lastFullCharge,
	uint32_t currentRate, uint32_t powerUnit = 0, uint32_t voltage = 11400)
{
	BatteryReading r;
	r.state = state;
	r.currentRate = currentRate;
	r.capacity = capacity;
	r.lastFullCharge = lastFullCharge;
	r.designCapacity = lastFullCharge;
	r.powerUnit = powerUnit;
	r.voltage = voltage;
	r.designVoltage = voltage;
	return r;
}

static AggregateBatteryStatus
single_status(uint32_t state, uint32_t cap, uint32_t full, uint32_t rate)
{
	BatteryReading r = make_reading(state, cap, full, rate);
	return aggregate_battery_readings(&r, 1);
}

static void
test_normal_discharge_low_then_critical_fires_once_each()
{
	BatteryAlertTracker tracker;

	AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 5000, 10000, 3000);
	CHECK(s.hasBattery && s.discharging && !s.charging);
	CHECK(s.percent == 50 && s.hasValidTime && s.timeRemainingSeconds == 6000);
	CHECK(tracker.Update(s) == kBatteryAlertNone);

	// 16% -> still above low threshold
	s = single_status(kBatteryStateDischarging, 1600, 10000, 2000);
	CHECK(s.percent == 16 && tracker.Update(s) == kBatteryAlertNone);

	// Cross low threshold (15%) -> fires Low once; 14% and 6% do not repeat
	s = single_status(kBatteryStateDischarging, 1500, 10000, 2000);
	CHECK(s.percent == 15 && tracker.Update(s) == kBatteryAlertLow);
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 1400, 10000, 2000)) == kBatteryAlertNone);
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 600, 10000, 2000)) == kBatteryAlertNone);

	// Cross critical threshold (5%) -> fires Critical once; 4% and 0% do not repeat
	s = single_status(kBatteryStateDischarging, 500, 10000, 2000);
	CHECK(s.percent == 5 && tracker.Update(s) == kBatteryAlertCritical);
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 400, 10000, 2000)) == kBatteryAlertNone);
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 0, 10000, 2000)) == kBatteryAlertNone);
}

static void
test_boot_or_resume_already_below_thresholds()
{
	// Booting already at 12% discharging fires Low immediately without prior > 15%
	{
		BatteryAlertTracker tracker;
		AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 1200, 10000, 1500);
		CHECK(tracker.Update(s) == kBatteryAlertLow);
		CHECK(tracker.Update(s) == kBatteryAlertNone);
	}
	// Booting already at 4% discharging fires Critical and suppresses Low on 6% rebound
	{
		BatteryAlertTracker tracker;
		AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 400, 10000, 1500);
		CHECK(tracker.Update(s) == kBatteryAlertCritical);
		CHECK(tracker.Update(s) == kBatteryAlertNone);
		CHECK(tracker.Update(single_status(kBatteryStateDischarging, 600, 10000, 1500)) == kBatteryAlertNone);
	}
	// Evaluate() + MarkNotified() retries until delivery succeeds (early boot)
	{
		BatteryAlertTracker tracker;
		AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 1000, 10000, 2000);
		CHECK(tracker.Evaluate(s) == kBatteryAlertLow);
		CHECK(tracker.Evaluate(s) == kBatteryAlertLow);
		tracker.MarkNotified(kBatteryAlertLow);
		CHECK(tracker.Evaluate(s) == kBatteryAlertNone);
	}
}

static void
test_ac_plug_and_charging_resets_without_spurious_alerts()
{
	BatteryAlertTracker tracker;

	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 400, 10000, 2000)) == kBatteryAlertCritical);
	// Plug in AC -> charging or idle on AC must NOT fire and resets notified flags
	CHECK(tracker.Update(single_status(kBatteryStateCharging, 400, 10000, 3000)) == kBatteryAlertNone);
	CHECK(tracker.Update(single_status(0, 400, 10000, 0)) == kBatteryAlertNone);
	// Unplugging AC while still at 12% re-notifies Low cleanly
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 1200, 10000, 2000)) == kBatteryAlertLow);
}

static void
test_hysteresis_prevents_oscillation_spam()
{
	BatteryAlertTracker tracker;
	AggregateBatteryStatus r15 = single_status(kBatteryStateDischarging, 1500, 10000, 1000);

	CHECK(tracker.Update(r15) == kBatteryAlertLow);
	// 17% is within +3% hysteresis band (17 <= 18) -> no reset, no spam on drop back to 15%
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 1700, 10000, 1000)) == kBatteryAlertNone);
	CHECK(tracker.Update(r15) == kBatteryAlertNone);
	// Recover above hysteresis (20% and > 35 min) -> resets Low
	CHECK(tracker.Update(single_status(kBatteryStateDischarging, 2000, 10000, 1000)) == kBatteryAlertNone);
	CHECK(tracker.Update(r15) == kBatteryAlertLow);
}

static void
test_time_remaining_thresholds_and_transient_zero_rate()
{
	BatteryAlertTracker tracker;

	// Transient current_rate == 0 at 80% must NOT trigger time-based alert
	AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 8000, 10000, 0);
	CHECK(s.hasBattery && !s.hasValidTime && s.timeRemainingSeconds < 0);
	CHECK(tracker.Update(s) == kBatteryAlertNone);

	// 25% under heavy load (2500/5000 = 30 min) -> Low; 20% at 10 min -> Critical
	s = single_status(kBatteryStateDischarging, 2500, 10000, 5000);
	CHECK(s.hasValidTime && s.timeRemainingSeconds == 1800 && tracker.Update(s) == kBatteryAlertLow);
	s = single_status(kBatteryStateDischarging, 2000, 10000, 12000);
	CHECK(s.hasValidTime && s.timeRemainingSeconds == 600 && tracker.Update(s) == kBatteryAlertCritical);

	// Transient zero rate at 12% still fires Low via percentage
	BatteryAlertTracker tracker2;
	s = single_status(kBatteryStateDischarging, 1200, 10000, 0);
	CHECK(!s.hasValidTime && tracker2.Update(s) == kBatteryAlertLow);
}

static void
test_critical_flag_handling()
{
	BatteryAlertTracker tracker;
	AggregateBatteryStatus s = single_status(
		kBatteryStateDischarging | kBatteryStateCritical, 1200, 10000, 1000);
	CHECK(s.criticalState && tracker.Update(s) == kBatteryAlertCritical);
	CHECK(tracker.Update(s) == kBatteryAlertNone);

	// BATTERY_CRITICAL_STATE while charging must NOT fire
	BatteryAlertTracker tracker2;
	CHECK(tracker2.Update(single_status(
		kBatteryStateCharging | kBatteryStateCritical, 300, 10000, 2000)) == kBatteryAlertNone);
}

static void
test_multi_battery_aggregation_and_invalid_readings()
{
	// Ignore last_full_charge == 0 and ACPI unknown (0xFFFFFFFF)
	BatteryReading readings[3] = {
		make_reading(kBatteryStateDischarging, 0, 0, 0),
		make_reading(kBatteryStateDischarging, 0xffffffffU, 0xffffffffU, 0xffffffffU),
		make_reading(kBatteryStateDischarging, 4000, 10000, 2000)
	};
	AggregateBatteryStatus s = aggregate_battery_readings(readings, 3);
	CHECK(s.hasBattery && s.validBatteryCount == 1 && s.percent == 40 && s.timeRemainingSeconds == 7200);

	// Dual battery: BAT0 depleted+critical, BAT1 at 80% idle -> aggregate 40%, NOT critical
	BatteryReading dual[2] = {
		make_reading(kBatteryStateDischarging | kBatteryStateCritical, 0, 10000, 2000),
		make_reading(0, 8000, 10000, 0)
	};
	s = aggregate_battery_readings(dual, 2);
	CHECK(s.hasBattery && s.validBatteryCount == 2 && s.discharging && !s.criticalState);
	CHECK(s.percent == 40 && s.hasValidTime && s.timeRemainingSeconds == 14400);

	// Both batteries critical -> aggregate criticalState is true
	dual[1] = make_reading(kBatteryStateDischarging | kBatteryStateCritical, 300, 10000, 1000);
	CHECK(aggregate_battery_readings(dual, 2).criticalState);

	// All invalid batteries -> hasBattery == false
	BatteryReading allInvalid[2] = {
		make_reading(kBatteryStateDischarging, 500, 0, 1000),
		make_reading(kBatteryStateDischarging, 0xffffffffU, 10000, 1000)
	};
	BatteryAlertTracker tracker;
	s = aggregate_battery_readings(allInvalid, 2);
	CHECK(!s.hasBattery && tracker.Update(s) == kBatteryAlertNone);

	// Unknown currentRate (0xFFFFFFFF) treated as unknown time; capacity > full clamps to 100%
	s = single_status(kBatteryStateDischarging, 5000, 10000, 0xffffffffU);
	CHECK(s.hasBattery && s.percent == 50 && !s.hasValidTime && tracker.Update(s) == kBatteryAlertNone);
	CHECK(single_status(kBatteryStateDischarging, 5050, 5000, 1000).percent == 100);

	// Mixed mW and mA batteries normalize cleanly to mW
	BatteryReading mixed[2] = {
		make_reading(kBatteryStateDischarging, 10000, 20000, 5000, kAcpiBatteryUnitMW, 10000),
		make_reading(kBatteryStateDischarging, 1000, 2000, 500, kAcpiBatteryUnitMA, 10000)
	};
	s = aggregate_battery_readings(mixed, 2);
	CHECK(s.hasBattery && s.validBatteryCount == 2 && s.percent == 50 && s.timeRemainingSeconds == 7200);

	// One battery charging + one discharging => system is charging, no alert
	BatteryReading mixedState[2] = {
		make_reading(kBatteryStateDischarging, 400, 10000, 1000),
		make_reading(kBatteryStateCharging, 500, 10000, 2000)
	};
	s = aggregate_battery_readings(mixedState, 2);
	CHECK(s.charging && !s.discharging && tracker.Update(s) == kBatteryAlertNone);

	// Adaptive poll intervals
	AggregateBatteryStatus lowS = single_status(kBatteryStateDischarging, 1400, 10000, 2000);
	AggregateBatteryStatus highS = single_status(kBatteryStateDischarging, 8000, 10000, 2000);
	CHECK(next_battery_poll_interval_us(lowS, true) == kBatteryPollPendingDeliveryUs);
	CHECK(next_battery_poll_interval_us(lowS, false) == kBatteryPollLowUs);
	CHECK(next_battery_poll_interval_us(highS, false) == kBatteryPollNormalUs);
}

static void
test_alert_message_formatting()
{
	AggregateBatteryStatus s = single_status(kBatteryStateDischarging, 1400, 10000, 3500);
	s.timeRemainingSeconds = 24 * 60;

	char title[64];
	char body[256];
	format_battery_alert(kBatteryAlertLow, s, title, sizeof(title), body, sizeof(body));
	CHECK(strcmp(title, "Battery Low") == 0 && strstr(body, "14%") != NULL && strstr(body, "24 min") != NULL);

	s.percent = 5;
	s.timeRemainingSeconds = 45;
	format_battery_alert(kBatteryAlertCritical, s, title, sizeof(title), body, sizeof(body));
	CHECK(strcmp(title, "Battery Critical") == 0 && strstr(body, "5%") != NULL && strstr(body, "< 1 min") != NULL);

	s.hasValidTime = false;
	s.timeRemainingSeconds = -1;
	format_battery_alert(kBatteryAlertLow, s, title, sizeof(title), body, sizeof(body));
	CHECK(strstr(body, "5%") != NULL && strstr(body, "min") == NULL);
}

int
main()
{
	test_normal_discharge_low_then_critical_fires_once_each();
	test_boot_or_resume_already_below_thresholds();
	test_ac_plug_and_charging_resets_without_spurious_alerts();
	test_hysteresis_prevents_oscillation_spam();
	test_time_remaining_thresholds_and_transient_zero_rate();
	test_critical_flag_handling();
	test_multi_battery_aggregation_and_invalid_readings();
	test_alert_message_formatting();

	if (sFailures > 0) {
		fprintf(stderr, "%d test(s) failed.\n", sFailures);
		return 1;
	}
	printf("All BatteryAlertPolicy tests passed.\n");
	return 0;
}
