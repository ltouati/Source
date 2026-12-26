/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Single source of truth for RenkuOS semantic Light/Dark/Auto palettes,
 * curated WCAG 2.1 AA accent presets, contrast calculations, and Auto
 * schedule evaluation. Pure C++98 header safe for both x86_64 and x86_gcc2h.
 */
#ifndef _APPEARANCE_THEME_H
#define _APPEARANCE_THEME_H


#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef APPEARANCE_THEME_HOST_TEST
#include <InterfaceDefs.h>
#include <ServerReadOnlyMemory.h>
#endif


namespace BPrivate {
namespace AppearanceTheme {


enum {
	kAppearanceMaskMode		= 0x01,
	kAppearanceMaskAccent	= 0x02,
	kAppearanceMaskSchedule	= 0x04,
	kAppearanceMaskAll		= 0x07
};


struct AccentPreset {
	const char*	name;
	rgb_color	color;
};


static const int32 kAccentPresetCount = 5;

static const AccentPreset kAccentPresets[kAccentPresetCount] = {
	{ "Renku Blue",	{ 51, 102, 152, 255 } },	// #336698
	{ "Amber",		{ 154, 91, 0, 255 } },		// #9A5B00
	{ "Forest",		{ 45, 110, 66, 255 } },		// #2D6E42
	{ "Graphite",	{ 82, 92, 102, 255 } },		// #525C66
	{ "Plum",		{ 115, 70, 145, 255 } }		// #734691
};


static inline rgb_color
DefaultAccent()
{
	return kAccentPresets[0].color;
}


static inline bool
ColorsMatchRGB(rgb_color a, rgb_color b)
{
	return a.red == b.red && a.green == b.green && a.blue == b.blue;
}


static inline int32
FindAccentPresetIndex(rgb_color color)
{
	for (int32 i = 0; i < kAccentPresetCount; ++i) {
		if (ColorsMatchRGB(kAccentPresets[i].color, color))
			return i;
	}
	return -1;
}


static inline appearance_schedule
DefaultSchedule()
{
	appearance_schedule schedule;
	schedule.dark_start_hour = 19;
	schedule.dark_end_hour = 7;
	return schedule;
}


static inline bool
SchedulesEqual(const appearance_schedule& a, const appearance_schedule& b)
{
	return a.dark_start_hour == b.dark_start_hour
		&& a.dark_end_hour == b.dark_end_hour;
}


static inline void
FormatScheduleHour(uint8 hour, char* buffer, size_t bufferSize)
{
	if (buffer == NULL || bufferSize == 0)
		return;
	snprintf(buffer, bufferSize, "%02u:00", (unsigned)(hour % 24));
}


static inline bool
IsValidMode(appearance_mode mode)
{
	return mode == B_APPEARANCE_LIGHT
		|| mode == B_APPEARANCE_DARK
		|| mode == B_APPEARANCE_AUTO;
}


static inline bool
IsValidSchedule(const appearance_schedule& schedule)
{
	return schedule.dark_start_hour < 24 && schedule.dark_end_hour < 24;
}


static inline appearance_schedule
ClampSchedule(const appearance_schedule& raw)
{
	appearance_schedule out;
	out.dark_start_hour = (uint8)(raw.dark_start_hour % 24);
	out.dark_end_hour = (uint8)(raw.dark_end_hour % 24);
	return out;
}


static inline bool
IsDarkAtHour(const appearance_schedule& schedule, uint8 localHour)
{
	uint8 hour = (uint8)(localHour % 24);
	uint8 start = (uint8)(schedule.dark_start_hour % 24);
	uint8 end = (uint8)(schedule.dark_end_hour % 24);
	if (start == end)
		return false;
	if (start > end)
		return hour >= start || hour < end;
	return hour >= start && hour < end;
}


static inline bool
ResolveEffectiveDark(appearance_mode mode, const appearance_schedule& schedule,
	uint8 localHour)
{
	if (mode == B_APPEARANCE_DARK)
		return true;
	if (mode == B_APPEARANCE_AUTO)
		return IsDarkAtHour(schedule, localHour);
	return false;
}


/*!	Returns the number of seconds from (localHour:localMinute:localSecond) until
	the next Light<->Dark schedule transition, or 0 if start == end.
*/
static inline int32
SecondsUntilNextTransition(const appearance_schedule& schedule,
	int32 localHour, int32 localMinute, int32 localSecond)
{
	int32 start = (int32)(schedule.dark_start_hour % 24);
	int32 end = (int32)(schedule.dark_end_hour % 24);
	if (start == end)
		return 0;

	int32 hour = localHour % 24;
	if (hour < 0)
		hour += 24;
	int32 minute = localMinute % 60;
	if (minute < 0)
		minute += 60;
	int32 second = localSecond % 60;
	if (second < 0)
		second += 60;

	int32 nowSec = hour * 3600 + minute * 60 + second;
	int32 startSec = start * 3600;
	int32 endSec = end * 3600;
	int32 daySec = 24 * 3600;

	int32 toStart = startSec - nowSec;
	if (toStart <= 0)
		toStart += daySec;

	int32 toEnd = endSec - nowSec;
	if (toEnd <= 0)
		toEnd += daySec;

	return toStart < toEnd ? toStart : toEnd;
}


static const int32 kAutoSchedulerMaxSleepSeconds = 3600;


/*!	Computes the scheduler wait duration in microseconds for `mode` and
	`schedule` at local time (hour:minute:second). Returns -1 (caller blocks
	indefinitely) when Auto mode is inactive or start == end. Otherwise wakes
	1 second past the next transition boundary, capped at 1 hour so DST,
	timezone, or NTP clock adjustments are picked up while idling at 0.0% CPU.
*/
static inline int64
AutoSchedulerWaitMicroseconds(appearance_mode mode,
	const appearance_schedule& schedule, int32 localHour, int32 localMinute,
	int32 localSecond)
{
	if (mode != B_APPEARANCE_AUTO)
		return -1;

	int32 secUntil = SecondsUntilNextTransition(schedule, localHour,
		localMinute, localSecond);
	if (secUntil <= 0)
		return -1;

	int32 sleepSec = secUntil + 1;
	if (sleepSec > kAutoSchedulerMaxSleepSeconds)
		sleepSec = kAutoSchedulerMaxSleepSeconds;

	return (int64)sleepSec * (int64)1000000;
}


static inline double
_LinearizeChannel(uint8 channel)
{
	double s = (double)channel / 255.0;
	if (s <= 0.04045)
		return s / 12.92;
	return pow((s + 0.055) / 1.055, 2.4);
}


static inline double
RelativeLuminance(rgb_color color)
{
	return 0.2126 * _LinearizeChannel(color.red)
		+ 0.7152 * _LinearizeChannel(color.green)
		+ 0.0722 * _LinearizeChannel(color.blue);
}


static inline double
ContrastRatio(rgb_color fg, rgb_color bg)
{
	double l1 = RelativeLuminance(fg);
	double l2 = RelativeLuminance(bg);
	double hi = l1 >= l2 ? l1 : l2;
	double lo = l1 >= l2 ? l2 : l1;
	return (hi + 0.05) / (lo + 0.05);
}


static inline rgb_color
ContrastingTextFor(rgb_color background)
{
	const rgb_color white = { 255, 255, 255, 255 };
	const rgb_color black = { 0, 0, 0, 255 };
	return ContrastRatio(white, background) >= ContrastRatio(black, background)
		? white : black;
}


static const rgb_color kCuratedLightColors[kColorWhichCount] = {
	{ 216, 216, 216, 255 },	// B_PANEL_BACKGROUND_COLOR
	{ 216, 216, 216, 255 },	// B_MENU_BACKGROUND_COLOR
	{ 255, 203, 0, 255 },	// B_WINDOW_TAB_COLOR
	{ 0, 0, 229, 255 },		// B_KEYBOARD_NAVIGATION_COLOR
	{ 51, 102, 152, 255 },	// B_DESKTOP_COLOR
	{ 153, 153, 153, 255 },	// B_MENU_SELECTED_BACKGROUND_COLOR
	{ 0, 0, 0, 255 },		// B_MENU_ITEM_TEXT_COLOR
	{ 0, 0, 0, 255 },		// B_MENU_SELECTED_ITEM_TEXT_COLOR
	{ 0, 0, 0, 255 },		// B_MENU_SELECTED_BORDER_COLOR
	{ 0, 0, 0, 255 },		// B_PANEL_TEXT_COLOR
	{ 255, 255, 255, 255 },	// B_DOCUMENT_BACKGROUND_COLOR
	{ 0, 0, 0, 255 },		// B_DOCUMENT_TEXT_COLOR
	{ 222, 222, 222, 255 },	// B_CONTROL_BACKGROUND_COLOR
	{ 0, 0, 0, 255 },		// B_CONTROL_TEXT_COLOR
	{ 172, 172, 172, 255 },	// B_CONTROL_BORDER_COLOR
	{ 102, 152, 203, 255 },	// B_CONTROL_HIGHLIGHT_COLOR
	{ 0, 0, 0, 255 },		// B_NAVIGATION_PULSE_COLOR
	{ 255, 255, 255, 255 },	// B_SHINE_COLOR
	{ 0, 0, 0, 255 },		// B_SHADOW_COLOR
	{ 255, 255, 216, 255 },	// B_TOOL_TIP_BACKGROUND_COLOR
	{ 0, 0, 0, 255 },		// B_TOOL_TIP_TEXT_COLOR
	{ 0, 0, 0, 255 },		// B_WINDOW_TEXT_COLOR
	{ 232, 232, 232, 255 },	// B_WINDOW_INACTIVE_TAB_COLOR
	{ 80, 80, 80, 255 },	// B_WINDOW_INACTIVE_TEXT_COLOR
	{ 224, 224, 224, 255 },	// B_WINDOW_BORDER_COLOR
	{ 232, 232, 232, 255 },	// B_WINDOW_INACTIVE_BORDER_COLOR
	{ 27, 82, 140, 255 },	// B_CONTROL_MARK_COLOR
	{ 255, 255, 255, 255 },	// B_LIST_BACKGROUND_COLOR
	{ 190, 190, 190, 255 },	// B_LIST_SELECTED_BACKGROUND_COLOR
	{ 0, 0, 0, 255 },		// B_LIST_ITEM_TEXT_COLOR
	{ 0, 0, 0, 255 },		// B_LIST_SELECTED_ITEM_TEXT_COLOR
	{ 216, 216, 216, 255 },	// B_SCROLL_BAR_THUMB_COLOR
	{ 51, 102, 187, 255 },	// B_LINK_TEXT_COLOR
	{ 102, 152, 203, 255 },	// B_LINK_HOVER_COLOR
	{ 145, 112, 155, 255 },	// B_LINK_VISITED_COLOR
	{ 121, 142, 203, 255 },	// B_LINK_ACTIVE_COLOR
	{ 50, 150, 255, 255 },	// B_STATUS_BAR_COLOR
	// 100...
	{ 46, 204, 64, 255 },	// B_SUCCESS_COLOR
	{ 255, 65, 54, 255 },	// B_FAILURE_COLOR
	{ 0, 0, 0, 0 }
};


static const rgb_color kCuratedDarkColors[kColorWhichCount] = {
	{ 43, 43, 43, 255 },	// B_PANEL_BACKGROUND_COLOR (#2B2B2B)
	{ 34, 34, 34, 255 },	// B_MENU_BACKGROUND_COLOR (#222222)
	{ 51, 102, 152, 255 },	// B_WINDOW_TAB_COLOR (#336698)
	{ 51, 102, 152, 255 },	// B_KEYBOARD_NAVIGATION_COLOR
	{ 51, 102, 152, 255 },	// B_DESKTOP_COLOR
	{ 51, 102, 152, 255 },	// B_MENU_SELECTED_BACKGROUND_COLOR
	{ 236, 236, 236, 255 },	// B_MENU_ITEM_TEXT_COLOR (#ECECEC)
	{ 255, 255, 255, 255 },	// B_MENU_SELECTED_ITEM_TEXT_COLOR
	{ 24, 24, 24, 255 },	// B_MENU_SELECTED_BORDER_COLOR
	{ 236, 236, 236, 255 },	// B_PANEL_TEXT_COLOR (#ECECEC)
	{ 30, 30, 30, 255 },	// B_DOCUMENT_BACKGROUND_COLOR (#1E1E1E)
	{ 236, 236, 236, 255 },	// B_DOCUMENT_TEXT_COLOR (#ECECEC)
	{ 60, 60, 60, 255 },	// B_CONTROL_BACKGROUND_COLOR (#3C3C3C)
	{ 240, 240, 240, 255 },	// B_CONTROL_TEXT_COLOR (#F0F0F0)
	{ 90, 90, 90, 255 },	// B_CONTROL_BORDER_COLOR (#5A5A5A)
	{ 51, 102, 152, 255 },	// B_CONTROL_HIGHLIGHT_COLOR
	{ 108, 166, 232, 255 },	// B_NAVIGATION_PULSE_COLOR (#6CA6E8)
	{ 96, 96, 96, 255 },	// B_SHINE_COLOR
	{ 16, 16, 16, 255 },	// B_SHADOW_COLOR
	{ 54, 54, 58, 255 },	// B_TOOL_TIP_BACKGROUND_COLOR (#36363A)
	{ 242, 242, 242, 255 },	// B_TOOL_TIP_TEXT_COLOR (#F2F2F2)
	{ 255, 255, 255, 255 },	// B_WINDOW_TEXT_COLOR
	{ 58, 58, 58, 255 },	// B_WINDOW_INACTIVE_TAB_COLOR (#3A3A3A)
	{ 184, 184, 184, 255 },	// B_WINDOW_INACTIVE_TEXT_COLOR (#B8B8B8)
	{ 51, 102, 152, 255 },	// B_WINDOW_BORDER_COLOR
	{ 58, 58, 58, 255 },	// B_WINDOW_INACTIVE_BORDER_COLOR (#3A3A3A)
	{ 51, 102, 152, 255 },	// B_CONTROL_MARK_COLOR
	{ 30, 30, 30, 255 },	// B_LIST_BACKGROUND_COLOR (#1E1E1E)
	{ 51, 102, 152, 255 },	// B_LIST_SELECTED_BACKGROUND_COLOR
	{ 236, 236, 236, 255 },	// B_LIST_ITEM_TEXT_COLOR (#ECECEC)
	{ 255, 255, 255, 255 },	// B_LIST_SELECTED_ITEM_TEXT_COLOR
	{ 78, 78, 78, 255 },	// B_SCROLL_BAR_THUMB_COLOR (#4E4E4E)
	{ 108, 166, 232, 255 },	// B_LINK_TEXT_COLOR (#6CA6E8)
	{ 140, 190, 245, 255 },	// B_LINK_HOVER_COLOR
	{ 180, 146, 212, 255 },	// B_LINK_VISITED_COLOR
	{ 121, 178, 240, 255 },	// B_LINK_ACTIVE_COLOR
	{ 51, 102, 152, 255 },	// B_STATUS_BAR_COLOR
	// 100...
	{ 74, 222, 128, 255 },	// B_SUCCESS_COLOR (#4ADE80)
	{ 248, 113, 113, 255 },	// B_FAILURE_COLOR (#F87171)
	{ 0, 0, 0, 0 }
};


static inline void
_SetSlot(rgb_color outColors[kColorWhichCount], color_which which,
	rgb_color color)
{
	int32 idx = color_which_to_index(which);
	if (idx >= 0 && idx < kColorWhichCount)
		outColors[idx] = color;
}


/*!	Builds the full curated Light or Dark system palette derived from `accent`.
	Light Mode preserves Haiku's iconic #FFCB00 golden window tab while tinting
	controls/highlights; Dark Mode also tints active tabs and selections.
*/
static inline void
BuildPalette(bool dark, rgb_color accent,
	rgb_color outColors[kColorWhichCount])
{
	accent.alpha = 255;
	const rgb_color* base = dark ? kCuratedDarkColors : kCuratedLightColors;
	for (int32 i = 0; i < kColorWhichCount; ++i)
		outColors[i] = base[i];

	if (!dark && ColorsMatchRGB(accent, DefaultAccent()))
		return;

	_SetSlot(outColors, B_CONTROL_HIGHLIGHT_COLOR, accent);
	_SetSlot(outColors, B_KEYBOARD_NAVIGATION_COLOR, accent);
	_SetSlot(outColors, B_STATUS_BAR_COLOR, accent);

	if (dark) {
		rgb_color onAccent = ContrastingTextFor(accent);
		_SetSlot(outColors, B_CONTROL_MARK_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_TAB_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_BORDER_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_TEXT_COLOR, onAccent);
		_SetSlot(outColors, B_LIST_SELECTED_BACKGROUND_COLOR, accent);
		_SetSlot(outColors, B_LIST_SELECTED_ITEM_TEXT_COLOR, onAccent);
		_SetSlot(outColors, B_MENU_SELECTED_BACKGROUND_COLOR, accent);
		_SetSlot(outColors, B_MENU_SELECTED_ITEM_TEXT_COLOR, onAccent);
	} else {
		_SetSlot(outColors, B_CONTROL_MARK_COLOR,
			tint_color(accent, B_DARKEN_2_TINT));
	}
}


}	// namespace AppearanceTheme
}	// namespace BPrivate


#endif	// _APPEARANCE_THEME_H
