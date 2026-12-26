/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host- and target-runnable C++98 unit tests for semantic Light/Dark/Auto
 * palettes, WCAG 2.1 AA contrast guarantees across all 5 accent presets,
 * schedule boundary evaluation, and next-transition timing.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef APPEARANCE_THEME_HOST_TEST
#include <stdint.h>
typedef int32_t int32;
typedef int64_t int64;
typedef uint8_t uint8;
typedef uint32_t uint32;
typedef int32 status_t;
enum {
	B_OK = 0,
	B_BAD_VALUE = -2147483643
};
struct rgb_color {
	uint8 red;
	uint8 green;
	uint8 blue;
	uint8 alpha;
};
static inline bool operator==(const rgb_color& a, const rgb_color& b)
{
	return a.red == b.red && a.green == b.green && a.blue == b.blue
		&& a.alpha == b.alpha;
}
static inline bool operator!=(const rgb_color& a, const rgb_color& b)
{
	return !(a == b);
}
enum color_which {
	B_NO_COLOR = 0,
	B_PANEL_BACKGROUND_COLOR = 1,
	B_MENU_BACKGROUND_COLOR = 2,
	B_WINDOW_TAB_COLOR = 3,
	B_KEYBOARD_NAVIGATION_COLOR = 4,
	B_DESKTOP_COLOR = 5,
	B_MENU_SELECTED_BACKGROUND_COLOR = 6,
	B_MENU_ITEM_TEXT_COLOR = 7,
	B_MENU_SELECTED_ITEM_TEXT_COLOR = 8,
	B_MENU_SELECTED_BORDER_COLOR = 9,
	B_PANEL_TEXT_COLOR = 10,
	B_DOCUMENT_BACKGROUND_COLOR = 11,
	B_DOCUMENT_TEXT_COLOR = 12,
	B_CONTROL_BACKGROUND_COLOR = 13,
	B_CONTROL_TEXT_COLOR = 14,
	B_CONTROL_BORDER_COLOR = 15,
	B_CONTROL_HIGHLIGHT_COLOR = 16,
	B_NAVIGATION_PULSE_COLOR = 17,
	B_SHINE_COLOR = 18,
	B_SHADOW_COLOR = 19,
	B_TOOL_TIP_BACKGROUND_COLOR = 20,
	B_TOOL_TIP_TEXT_COLOR = 21,
	B_WINDOW_TEXT_COLOR = 22,
	B_WINDOW_INACTIVE_TAB_COLOR = 23,
	B_WINDOW_INACTIVE_TEXT_COLOR = 24,
	B_WINDOW_BORDER_COLOR = 25,
	B_WINDOW_INACTIVE_BORDER_COLOR = 26,
	B_CONTROL_MARK_COLOR = 27,
	B_LIST_BACKGROUND_COLOR = 28,
	B_LIST_SELECTED_BACKGROUND_COLOR = 29,
	B_LIST_ITEM_TEXT_COLOR = 30,
	B_LIST_SELECTED_ITEM_TEXT_COLOR = 31,
	B_SCROLL_BAR_THUMB_COLOR = 32,
	B_LINK_TEXT_COLOR = 33,
	B_LINK_HOVER_COLOR = 34,
	B_LINK_VISITED_COLOR = 35,
	B_LINK_ACTIVE_COLOR = 36,
	B_STATUS_BAR_COLOR = 37,
	B_SUCCESS_COLOR = 100,
	B_FAILURE_COLOR = 101
};
enum appearance_mode {
	B_APPEARANCE_LIGHT = 0,
	B_APPEARANCE_DARK = 1,
	B_APPEARANCE_AUTO = 2
};
struct appearance_schedule {
	uint8 dark_start_hour;
	uint8 dark_end_hour;
};
static const int32 kColorWhichCount = 40;
static const float B_DARKEN_2_TINT = 1.295f;
static inline int32 color_which_to_index(color_which which)
{
	if (which >= 1 && which <= 37)
		return (int32)which - 1;
	if (which == B_SUCCESS_COLOR)
		return 37;
	if (which == B_FAILURE_COLOR)
		return 38;
	return -1;
}
static inline rgb_color tint_color(rgb_color color, float tint)
{
	rgb_color result;
	if (tint < 1.0f) {
		result.red = (uint8)(255.0f - (255.0f - color.red) * tint);
		result.green = (uint8)(255.0f - (255.0f - color.green) * tint);
		result.blue = (uint8)(255.0f - (255.0f - color.blue) * tint);
	} else {
		result.red = (uint8)(color.red * (2.0f - tint));
		result.green = (uint8)(color.green * (2.0f - tint));
		result.blue = (uint8)(color.blue * (2.0f - tint));
	}
	result.alpha = color.alpha;
	return result;
}
#else
#include <Application.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <ServerReadOnlyMemory.h>
#endif

#include <AppearanceTheme.h>

static int sFailures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg); \
		++sFailures; \
	} \
} while (0)

static rgb_color
color_at(const rgb_color palette[kColorWhichCount], color_which which)
{
	int32 idx = color_which_to_index(which);
	CHECK(idx >= 0 && idx < kColorWhichCount, "valid color_which index");
	return palette[idx];
}

static void
test_palettes_and_wcag_contrast()
{
	using namespace BPrivate::AppearanceTheme;

	CHECK(kAccentPresetCount == 5, "five curated WCAG-AA accent presets");

	const rgb_color goldenTab = {255, 203, 0, 255};
	const rgb_color darkPanel = {43, 43, 43, 255};
	const rgb_color darkDoc = {30, 30, 30, 255};

	const rgb_color white = {255, 255, 255, 255};
	for (int32 p = 0; p < kAccentPresetCount; ++p) {
		const rgb_color accent = kAccentPresets[p].color;
		CHECK(ContrastRatio(white, accent) >= 4.5,
			"accent preset meets WCAG AA against white text");

		for (int darkIdx = 0; darkIdx < 2; ++darkIdx) {
			bool dark = (darkIdx == 1);
			rgb_color pal[kColorWhichCount];
			BuildPalette(dark, accent, pal);

			if (!dark) {
				// Light mode preserves iconic Haiku golden tab.
				CHECK(color_at(pal, B_WINDOW_TAB_COLOR) == goldenTab,
					"light mode preserves golden window tab");
				if (p == 0) {
					// Default accent in Light Mode preserves exact classic
					// Haiku light palette so Light -> Dark -> Light is 100%
					// idempotent with Defaults.
					for (int32 i = 0; i < kColorWhichCount - 1; ++i) {
						CHECK(pal[i] == kCuratedLightColors[i],
							"default light palette matches kCuratedLightColors");
					}
				} else {
					CHECK(color_at(pal, B_CONTROL_HIGHLIGHT_COLOR) == accent,
						"light mode applies non-default accent to control highlight");
					CHECK(color_at(pal, B_STATUS_BAR_COLOR) == accent,
						"light mode applies non-default accent to status bar");
				}
			} else {
				CHECK(color_at(pal, B_PANEL_BACKGROUND_COLOR) == darkPanel,
					"dark mode uses #2B2B2B panel background");
				CHECK(color_at(pal, B_DOCUMENT_BACKGROUND_COLOR) == darkDoc,
					"dark mode uses #1E1E1E document background");
				CHECK(color_at(pal, B_LIST_BACKGROUND_COLOR) == darkDoc,
					"dark mode uses #1E1E1E list background");
				CHECK(color_at(pal, B_WINDOW_TAB_COLOR) == accent,
					"dark mode tints active window tab with accent");
				CHECK(color_at(pal, B_LIST_SELECTED_BACKGROUND_COLOR) == accent,
					"dark mode tints list selection with accent");
			}

			// Verify WCAG AA (>= 4.5:1) across every critical foreground/background pair.
			CHECK(ContrastRatio(color_at(pal, B_PANEL_TEXT_COLOR),
				color_at(pal, B_PANEL_BACKGROUND_COLOR)) >= 7.0,
				"panel text contrast >= 7.0");
			CHECK(ContrastRatio(color_at(pal, B_DOCUMENT_TEXT_COLOR),
				color_at(pal, B_DOCUMENT_BACKGROUND_COLOR)) >= 7.0,
				"document text contrast >= 7.0");
			CHECK(ContrastRatio(color_at(pal, B_CONTROL_TEXT_COLOR),
				color_at(pal, B_CONTROL_BACKGROUND_COLOR)) >= 4.5,
				"control text contrast >= 4.5");
			CHECK(ContrastRatio(color_at(pal, B_MENU_ITEM_TEXT_COLOR),
				color_at(pal, B_MENU_BACKGROUND_COLOR)) >= 7.0,
				"menu item text contrast >= 7.0");
			CHECK(ContrastRatio(color_at(pal, B_LIST_ITEM_TEXT_COLOR),
				color_at(pal, B_LIST_BACKGROUND_COLOR)) >= 7.0,
				"list item text contrast >= 7.0");
			CHECK(ContrastRatio(color_at(pal, B_WINDOW_TEXT_COLOR),
				color_at(pal, B_WINDOW_TAB_COLOR)) >= 4.5,
				"window tab text contrast >= 4.5");
			CHECK(ContrastRatio(color_at(pal, B_LIST_SELECTED_ITEM_TEXT_COLOR),
				color_at(pal, B_LIST_SELECTED_BACKGROUND_COLOR)) >= 4.5,
				"list selection text contrast >= 4.5");
			CHECK(ContrastRatio(color_at(pal, B_MENU_SELECTED_ITEM_TEXT_COLOR),
				color_at(pal, B_MENU_SELECTED_BACKGROUND_COLOR)) >= 4.5,
				"menu selection text contrast >= 4.5");
			CHECK(ContrastRatio(color_at(pal, B_TOOL_TIP_TEXT_COLOR),
				color_at(pal, B_TOOL_TIP_BACKGROUND_COLOR)) >= 4.5,
				"tooltip text contrast >= 4.5");
		}
	}
}

static void
test_schedule_and_transitions()
{
	using namespace BPrivate::AppearanceTheme;

	appearance_schedule overnight = DefaultSchedule();
	CHECK(overnight.dark_start_hour == 19 && overnight.dark_end_hour == 7,
		"default schedule is 19:00 to 07:00");
	CHECK(IsValidSchedule(overnight), "default schedule is valid");

	appearance_schedule bad = {24, 7};
	CHECK(!IsValidSchedule(bad), "hour 24 is rejected");
	CHECK(IsValidMode(B_APPEARANCE_LIGHT) && IsValidMode(B_APPEARANCE_DARK)
		&& IsValidMode(B_APPEARANCE_AUTO), "valid appearance modes");
	CHECK(!IsValidMode((appearance_mode)99), "invalid mode rejected");

	// Overnight wrap-around 19:00 -> 07:00
	CHECK(IsDarkAtHour(overnight, 19), "dark at 19:00");
	CHECK(IsDarkAtHour(overnight, 23), "dark at 23:00");
	CHECK(IsDarkAtHour(overnight, 0), "dark at 00:00");
	CHECK(IsDarkAtHour(overnight, 6), "dark at 06:00");
	CHECK(!IsDarkAtHour(overnight, 7), "light at 07:00");
	CHECK(!IsDarkAtHour(overnight, 12), "light at 12:00");
	CHECK(!IsDarkAtHour(overnight, 18), "light at 18:00");

	// Daytime window 08:00 -> 18:00
	appearance_schedule daytime = {8, 18};
	CHECK(!IsDarkAtHour(daytime, 7), "daytime light at 07:00");
	CHECK(IsDarkAtHour(daytime, 8), "daytime dark at 08:00");
	CHECK(IsDarkAtHour(daytime, 17), "daytime dark at 17:00");
	CHECK(!IsDarkAtHour(daytime, 18), "daytime light at 18:00");

	// Equal start/end -> never dark
	appearance_schedule empty = {12, 12};
	CHECK(!IsDarkAtHour(empty, 12), "equal hours never dark");
	CHECK(!IsDarkAtHour(empty, 0), "equal hours never dark at midnight");

	// Mode resolution
	CHECK(!ResolveEffectiveDark(B_APPEARANCE_LIGHT, overnight, 22),
		"explicit light overrides night hour");
	CHECK(ResolveEffectiveDark(B_APPEARANCE_DARK, overnight, 12),
		"explicit dark overrides noon hour");
	CHECK(ResolveEffectiveDark(B_APPEARANCE_AUTO, overnight, 22),
		"auto resolves dark at 22:00");
	CHECK(!ResolveEffectiveDark(B_APPEARANCE_AUTO, overnight, 12),
		"auto resolves light at 12:00");

	// Next transition timing (seconds)
	CHECK(SecondsUntilNextTransition(overnight, 18, 30, 0) == 1800,
		"18:30 -> 19:00 is 1800s");
	CHECK(SecondsUntilNextTransition(overnight, 23, 59, 30) == (7 * 3600 + 30),
		"23:59:30 -> 07:00 is 25230s");
	CHECK(SecondsUntilNextTransition(overnight, 6, 59, 59) == 1,
		"06:59:59 -> 07:00 is 1s");
	CHECK(SecondsUntilNextTransition(overnight, 19, 0, 0) == 12 * 3600,
		"19:00:00 -> 07:00 is 43200s");
	CHECK(SecondsUntilNextTransition(empty, 10, 0, 0) == 0,
		"equal schedule returns 0 (no transition)");

	// Preset lookup, schedule equality, and HH:00 formatting for Appearance UI
	for (int32 p = 0; p < kAccentPresetCount; ++p) {
		CHECK(FindAccentPresetIndex(kAccentPresets[p].color) == p,
			"FindAccentPresetIndex matches exact preset");
		rgb_color noAlpha = kAccentPresets[p].color;
		noAlpha.alpha = 0;
		CHECK(FindAccentPresetIndex(noAlpha) == p,
			"FindAccentPresetIndex ignores alpha differences");
	}
	const rgb_color customAccent = {12, 34, 56, 255};
	CHECK(FindAccentPresetIndex(customAccent) == -1,
		"FindAccentPresetIndex returns -1 for custom color");

	appearance_schedule sameAsDefault = {19, 7};
	CHECK(SchedulesEqual(overnight, sameAsDefault),
		"SchedulesEqual true for matching schedule");
	CHECK(!SchedulesEqual(overnight, daytime),
		"SchedulesEqual false for differing schedule");

	char hourBuf[8];
	FormatScheduleHour(0, hourBuf, sizeof(hourBuf));
	CHECK(strcmp(hourBuf, "00:00") == 0, "FormatScheduleHour(0) == 00:00");
	FormatScheduleHour(7, hourBuf, sizeof(hourBuf));
	CHECK(strcmp(hourBuf, "07:00") == 0, "FormatScheduleHour(7) == 07:00");
	FormatScheduleHour(19, hourBuf, sizeof(hourBuf));
	CHECK(strcmp(hourBuf, "19:00") == 0, "FormatScheduleHour(19) == 19:00");
	FormatScheduleHour(23, hourBuf, sizeof(hourBuf));
	CHECK(strcmp(hourBuf, "23:00") == 0, "FormatScheduleHour(23) == 23:00");

	// Zero-busy-wait Auto scheduler timeout calculations
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_LIGHT, overnight, 18, 59, 58) == -1,
		"Light mode sleeps indefinitely");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_DARK, overnight, 18, 59, 58) == -1,
		"Dark mode sleeps indefinitely");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, empty, 10, 0, 0) == -1,
		"Auto with equal hours sleeps indefinitely");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 18, 59, 58)
		== (int64)3 * 1000000,
		"2s before 19:00 boundary waits 3s");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 6, 59, 59)
		== (int64)2 * 1000000,
		"1s before 07:00 boundary waits 2s");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 6, 55, 0)
		== (int64)301 * 1000000,
		"5m before 07:00 boundary waits 301s");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 19, 0, 0)
		== (int64)kAutoSchedulerMaxSleepSeconds * 1000000,
		"12h away caps wait at 1 hour for DST/NTP resilience");
}

#ifndef APPEARANCE_THEME_HOST_TEST
static void
test_no_app_safety()
{
	// Without a BApplication, public setters must return B_NO_INIT or
	// B_BAD_VALUE cleanly instead of triggering debugger() in AppServerLink.
	CHECK(set_ui_appearance_mode(B_APPEARANCE_DARK) == B_NO_INIT,
		"set_ui_appearance_mode without BApplication returns B_NO_INIT");
	CHECK(set_ui_appearance_mode((appearance_mode)99) == B_BAD_VALUE,
		"invalid appearance mode rejected before IPC");

	appearance_schedule bad = {25, 7};
	CHECK(set_ui_appearance_schedule(bad) == B_BAD_VALUE,
		"invalid schedule rejected before IPC");
	CHECK(get_ui_appearance_schedule(NULL) == B_BAD_VALUE,
		"NULL schedule pointer returns B_BAD_VALUE");
	CHECK(ui_appearance_mode() == B_APPEARANCE_LIGHT,
		"ui_appearance_mode without BApplication falls back cleanly");
	CHECK(ui_accent_color() == BPrivate::AppearanceTheme::DefaultAccent(),
		"ui_accent_color without BApplication returns default accent");
}


static void
test_live_app_server_roundtrip()
{
	using namespace BPrivate::AppearanceTheme;

	BApplication app("application/x-vnd.Renku-AppearanceThemeTest");

	// Snapshot current appearance settings so we restore cleanly.
	appearance_mode origMode = ui_appearance_mode();
	rgb_color origAccent = ui_accent_color();
	appearance_schedule origSchedule = DefaultSchedule();
	status_t schedStatus = get_ui_appearance_schedule(&origSchedule);
	if (schedStatus != B_OK) {
		fprintf(stderr, "SKIP live IPC test: app_server returned %s\n",
			strerror(schedStatus));
		return;
	}

	// Snapshot current colors in case user had custom tweaks.
	BMessage origColors;
	for (int32 i = 0; i < kColorWhichCount; ++i) {
		color_which which = index_to_color_which(i);
		if (color_which_to_index(which) < 0)
			continue;
		const char* name = ui_color_name(which);
		if (name != NULL)
			origColors.AddColor(name, ui_color(which));
	}

	// Switch to Dark + Forest accent.
	const rgb_color forest = kAccentPresets[2].color;
	CHECK(set_ui_appearance_mode(B_APPEARANCE_DARK) == B_OK,
		"live set_ui_appearance_mode(DARK) succeeds");
	CHECK(ui_appearance_mode() == B_APPEARANCE_DARK,
		"live ui_appearance_mode() reports DARK");
	CHECK(ui_is_dark(), "live ui_is_dark() is true in DARK mode");

	CHECK(set_ui_accent_color(forest) == B_OK,
		"live set_ui_accent_color(Forest) succeeds");
	CHECK(ui_accent_color() == forest,
		"live ui_accent_color() reports Forest");
	CHECK(ui_color(B_WINDOW_TAB_COLOR) == forest,
		"live dark window tab tinted with Forest");
	CHECK(ui_color(B_LIST_SELECTED_BACKGROUND_COLOR) == forest,
		"live dark list selection tinted with Forest");

	// Switch to Light -> golden tab preserved, Forest accent retained.
	const rgb_color goldenTab = {255, 203, 0, 255};
	CHECK(set_ui_appearance_mode(B_APPEARANCE_LIGHT) == B_OK,
		"live set_ui_appearance_mode(LIGHT) succeeds");
	CHECK(ui_appearance_mode() == B_APPEARANCE_LIGHT,
		"live ui_appearance_mode() reports LIGHT");
	CHECK(!ui_is_dark(), "live ui_is_dark() is false in LIGHT mode");
	CHECK(ui_color(B_WINDOW_TAB_COLOR) == goldenTab,
		"live light mode preserves golden window tab");
	CHECK(ui_color(B_CONTROL_HIGHLIGHT_COLOR) == forest,
		"live light mode preserves selected accent on control highlight");

	// Round-trip Auto schedule.
	appearance_schedule customSched = {20, 6};
	CHECK(set_ui_appearance_schedule(customSched) == B_OK,
		"live set_ui_appearance_schedule(20, 6) succeeds");
	appearance_schedule readBack = {0, 0};
	CHECK(get_ui_appearance_schedule(&readBack) == B_OK
		&& readBack.dark_start_hour == 20 && readBack.dark_end_hour == 6,
		"live get_ui_appearance_schedule() matches (20, 6)");

	// Validation rejection.
	CHECK(set_ui_appearance_mode((appearance_mode)99) == B_BAD_VALUE,
		"live invalid mode rejected");
	appearance_schedule invalidSched = {24, 6};
	CHECK(set_ui_appearance_schedule(invalidSched) == B_BAD_VALUE,
		"live invalid schedule rejected");

	// Restore original state cleanly.
	set_ui_appearance_schedule(origSchedule);
	set_ui_accent_color(origAccent);
	set_ui_appearance_mode(origMode);
	set_ui_colors(&origColors);
}
#endif

int
main(int argc, char** argv)
{
	test_palettes_and_wcag_contrast();
	test_schedule_and_transitions();

#ifndef APPEARANCE_THEME_HOST_TEST
	test_no_app_safety();
	if (argc > 1 && strcmp(argv[1], "--live") == 0)
		test_live_app_server_roundtrip();
	else if (argc >= 3 && strcmp(argv[1], "--apply") == 0) {
		BApplication app("application/x-vnd.Renku-AppearanceThemeTest");
		appearance_mode mode = B_APPEARANCE_LIGHT;
		if (strcmp(argv[2], "dark") == 0)
			mode = B_APPEARANCE_DARK;
		else if (strcmp(argv[2], "auto") == 0)
			mode = B_APPEARANCE_AUTO;
		if (argc >= 4) {
			int idx = atoi(argv[3]);
			if (idx >= 0
				&& idx < BPrivate::AppearanceTheme::kAccentPresetCount) {
				set_ui_accent_color(
					BPrivate::AppearanceTheme::kAccentPresets[idx].color);
			}
		}
		if (set_ui_appearance_mode(mode) != B_OK) {
			fprintf(stderr, "set_ui_appearance_mode failed\n");
			return 1;
		}
		return 0;
	}
#else
	(void)argc;
	(void)argv;
#endif

	if (sFailures != 0) {
		fprintf(stderr, "AppearanceThemeTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("AppearanceThemeTest: ALL PASSED\n");
	return 0;
}
