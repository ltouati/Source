/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Tests for TouchpadContactTracker clickpad button emulation.

	Build and run (on Haiku, from the top of the source tree):
		S=src/add-ons/kernel/drivers/input/hid_shared
		T=src/tests/add-ons/kernel/drivers/input/hid_shared
		g++ -std=gnu++17 -I $S -I headers/private/input \
			$S/TouchpadContactTracker.cpp $T/TouchpadContactTrackerTest.cpp \
			-o TouchpadContactTrackerTest
		./TouchpadContactTrackerTest
*/


#include "TouchpadContactTracker.h"

#include <stdio.h>
#include <stdlib.h>


static int sPassed = 0;
static int sFailed = 0;


static void
check(bool condition, const char* name)
{
	if (condition) {
		printf("PASS: %s\n", name);
		sPassed++;
	} else {
		fprintf(stderr, "FAIL: %s\n", name);
		sFailed++;
	}
}


static void
test_bottom_right_single_finger_click_is_left()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	touchpad_contact frame[1] = { { 1, 3500, 200 } };
	touchpad_movement mov;

	// Land finger in bottom-right corner (x > maxX/2, y < maxY/5)
	int count = tracker.AssignSlotsByProximity(frame, 1);
	check(tracker.ProcessFrame(count, 0, &mov), "bottom-right hover emits");
	tracker.CommitMovement(mov);

	// Press clickpad with 1 finger in bottom-right: must remain LEFT so
	// userspace software_button_areas preference controls corner right-click
	count = tracker.AssignSlotsByProximity(frame, 1);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"bottom-right 1-finger press emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT,
		"bottom-right 1-finger click stays TOUCHPAD_BUTTON_LEFT");
	check(mov.xPosition == 3500 && mov.yPosition == 200,
		"bottom-right 1-finger click preserves coordinates");
	tracker.CommitMovement(mov);

	// Release click
	count = tracker.AssignSlotsByProximity(frame, 1);
	check(tracker.ProcessFrame(count, 0, &mov),
		"bottom-right 1-finger release emits");
	check(mov.buttons == 0, "bottom-right 1-finger release clears buttons");
	tracker.CommitMovement(mov);
}


static void
test_thumb_bottom_right_with_index_drag_is_left()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	// Index finger in upper middle + thumb pressing bottom-right
	touchpad_contact frame[2] = { { 1, 2000, 1800 }, { 2, 3400, 250 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(frame, 2);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"index + bottom-right thumb click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT,
		"index + bottom-right thumb click stays TOUCHPAD_BUTTON_LEFT");
	tracker.CommitMovement(mov);
}


static void
test_multi_finger_click_emulation()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	// Two fingers in main area -> right click
	touchpad_contact two[2] = { { 1, 1500, 1400 }, { 2, 2200, 1450 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(two, 2);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"2-finger click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_RIGHT,
		"2-finger click maps to TOUCHPAD_BUTTON_RIGHT");
	tracker.CommitMovement(mov);

	// Release all fingers
	count = tracker.AssignSlotsByProximity(NULL, 0);
	tracker.ProcessFrame(count, 0, &mov);
	tracker.CommitMovement(mov);

	// Three fingers -> middle click
	touchpad_contact three[3]
		= { { 1, 1200, 1400 }, { 2, 2000, 1450 }, { 3, 2800, 1400 } };
	count = tracker.AssignSlotsByProximity(three, 3);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"3-finger click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_MIDDLE,
		"3-finger click maps to TOUCHPAD_BUTTON_MIDDLE");
	tracker.CommitMovement(mov);
}


static void
test_two_finger_tap_emulation()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	touchpad_contact two[2] = { { 1, 1500, 1400 }, { 2, 2200, 1450 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(two, 2);
	tracker.ProcessFrame(count, 0, &mov);
	tracker.CommitMovement(mov);

	count = tracker.AssignSlotsByProximity(NULL, 0);
	check(tracker.ProcessFrame(count, 0, &mov), "2-finger tap lift emits");
	check(mov.buttons == TOUCHPAD_BUTTON_RIGHT,
		"2-finger tap emits TOUCHPAD_BUTTON_RIGHT");
	tracker.CommitMovement(mov);

	check(tracker.PopPendingMovement(&mov) && mov.buttons == 0,
		"2-finger tap queues matching button release");
}


int
main()
{
	test_bottom_right_single_finger_click_is_left();
	test_thumb_bottom_right_with_index_drag_is_left();
	test_multi_finger_click_emulation();
	test_two_finger_tap_emulation();

	printf("\nTouchpadContactTrackerTest: %d passed, %d failed\n",
		sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
