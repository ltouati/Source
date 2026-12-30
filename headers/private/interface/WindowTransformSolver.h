/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _WINDOW_TRANSFORM_SOLVER_H
#define _WINDOW_TRANSFORM_SOLVER_H


#include <math.h>
#include <stddef.h>
#include <stdint.h>

#ifndef HOST_UNIT_TEST
#include <Rect.h>
#include <SupportDefs.h>
#endif


namespace BPrivate {

static const int32 kMaxWindowTransforms = 64;
static const uint32 kMaxWindowTransformDurationMs = 2000;
static const float kMaxWindowTransformCoord = 32768.0f;


static inline bool
_IsFiniteTransformFloat(float v)
{
	return v == v && (v - v) == 0.0f;
}


/*!	Validates a client-supplied window transform destination rectangle.
	Rejects NaN/Inf, inverted or tiny rects (< 4x4), and wildly out-of-range
	coordinates so compositor band drawing and 16.16 fixed-point math stay
	strictly bounded.
*/
static inline bool
ValidateWindowTransformTarget(const BRect& target)
{
	if (!_IsFiniteTransformFloat(target.left)
		|| !_IsFiniteTransformFloat(target.top)
		|| !_IsFiniteTransformFloat(target.right)
		|| !_IsFiniteTransformFloat(target.bottom)) {
		return false;
	}
	if (target.left < -kMaxWindowTransformCoord
		|| target.top < -kMaxWindowTransformCoord
		|| target.right > kMaxWindowTransformCoord
		|| target.bottom > kMaxWindowTransformCoord) {
		return false;
	}
	float w = target.right - target.left + 1.0f;
	float h = target.bottom - target.top + 1.0f;
	return w >= 4.0f && h >= 4.0f
		&& w <= kMaxWindowTransformCoord
		&& h <= kMaxWindowTransformCoord;
}


/*!	Computes EaseOutCubic progress in [0.0, 1.0] for a transform animation.
*/
static inline float
EaseOutCubicProgress(bigtime_t now, bigtime_t startTime, bigtime_t durationUs)
{
	if (durationUs <= 0)
		return 1.0f;
	bigtime_t elapsed = now - startTime;
	if (elapsed <= 0)
		return 0.0f;
	if (elapsed >= durationUs)
		return 1.0f;
	float u = (float)elapsed / (float)durationUs;
	float inv = 1.0f - u;
	return 1.0f - inv * inv * inv;
}


static inline BRect
InterpolateTransformRect(const BRect& from, const BRect& to, float t)
{
	if (t <= 0.0f)
		return from;
	if (t >= 1.0f)
		return to;
	return BRect(
		from.left + (to.left - from.left) * t,
		from.top + (to.top - from.top) * t,
		from.right + (to.right - from.right) * t,
		from.bottom + (to.bottom - from.bottom) * t);
}


static inline uint8
InterpolateTransformAlpha(uint8 from, uint8 to, float t)
{
	if (t <= 0.0f)
		return from;
	if (t >= 1.0f)
		return to;
	float v = (float)from + ((float)to - (float)from) * t + 0.5f;
	if (v < 0.0f)
		return 0;
	if (v > 255.0f)
		return 255;
	return (uint8)v;
}


/*!	Maps a sub-rect \a sub inside \a srcBounds proportionally into \a dstBounds.
	Used both to map a hardware 3D underlay's content rect into a transformed
	window rect and to map non-rectangular Haiku window regions (tab + body)
	without allocating a per-pixel mask.
*/
static inline BRect
MapSubRectThroughTransform(const BRect& sub, const BRect& srcBounds,
	const BRect& dstBounds)
{
	float srcW = srcBounds.right - srcBounds.left + 1.0f;
	float srcH = srcBounds.bottom - srcBounds.top + 1.0f;
	float dstW = dstBounds.right - dstBounds.left + 1.0f;
	float dstH = dstBounds.bottom - dstBounds.top + 1.0f;
	if (srcW <= 0.0f || srcH <= 0.0f || dstW <= 0.0f || dstH <= 0.0f)
		return dstBounds;

	float sx = dstW / srcW;
	float sy = dstH / srcH;
	float left = dstBounds.left + (sub.left - srcBounds.left) * sx;
	float top = dstBounds.top + (sub.top - srcBounds.top) * sy;
	float right = dstBounds.left + (sub.right - srcBounds.left + 1.0f) * sx
		- 1.0f;
	float bottom = dstBounds.top + (sub.bottom - srcBounds.top + 1.0f) * sy
		- 1.0f;
	if (right < left)
		right = left;
	if (bottom < top)
		bottom = top;
	return BRect(left, top, right, bottom);
}


/*!	Computes fixed-point 16.16 source Y coordinate, clamped row pair (y0, y1),
	and 8-bit vertical interpolation weight (0..255) for destination row \a dstY.
*/
static inline void
ComputeScaledSourceRow(int32 dstY, int32 dstOriginY, int32 dstH, int32 srcH,
	int32& outY0, int32& outY1, uint32& outFy)
{
	if (srcH <= 1 || dstH <= 0) {
		outY0 = 0;
		outY1 = 0;
		outFy = 0;
		return;
	}
	int64 num = ((int64)(dstY - dstOriginY) * 2 + 1) * (int64)srcH;
	int64 fixed = (num << 15) / (int64)dstH - 32768;
	int64 maxFixed = ((int64)(srcH - 1)) << 16;
	if (fixed < 0)
		fixed = 0;
	else if (fixed > maxFixed)
		fixed = maxFixed;

	outY0 = (int32)(fixed >> 16);
	outY1 = (outY0 + 1 < srcH) ? (outY0 + 1) : outY0;
	outFy = (uint32)((fixed >> 8) & 0xFF);
}


static inline uint32
_LerpBgra32(uint32 a, uint32 b, uint32 w)
{
	uint32 inv = 256 - w;
	uint32 rb = (((a & 0x00FF00FFu) * inv + (b & 0x00FF00FFu) * w + 0x00800080u)
		>> 8) & 0x00FF00FFu;
	uint32 ga = ((((a >> 8) & 0x00FF00FFu) * inv
		+ ((b >> 8) & 0x00FF00FFu) * w + 0x00800080u) & 0xFF00FF00u);
	return rb | ga;
}


/*!	Bilinearly scales a single horizontal BGRA32 span [dstLeft..dstRight] from
	two adjacent source scanlines (\a srcRow0, \a srcRow1) of width \a srcW
	into \a dstRow (pointed at x = dstLeft). Strictly bounds-clamped, zero
	floating-point ops in the inner loop, C++98-safe for x86_gcc2h.
*/
static inline void
ScaleWindowRowBgra32(uint32* dstRow, int32 dstLeft, int32 dstRight,
	int32 dstOriginX, int32 dstW, const uint32* srcRow0, const uint32* srcRow1,
	int32 srcW, uint32 fy, uint8 alpha, bool forceOpaqueAlpha)
{
	if (dstRow == NULL || srcRow0 == NULL || srcRow1 == NULL
		|| dstLeft > dstRight || dstW <= 0 || srcW <= 0 || alpha == 0) {
		return;
	}

	const int64 stepX = ((int64)srcW << 16) / (int64)dstW;
	const int64 maxX = ((int64)(srcW - 1)) << 16;
	int64 fixedX = (((int64)(dstLeft - dstOriginX) * 2 + 1) * (int64)srcW
		<< 15) / (int64)dstW - 32768;

	const uint32 alphaMask = forceOpaqueAlpha ? 0xFF000000u : 0x00000000u;
	const uint32 wAlpha = (uint32)alpha + (alpha >> 7); // map 255 -> 256
	const uint32 invAlpha = 256 - wAlpha;

	for (int32 x = dstLeft; x <= dstRight; x++, dstRow++, fixedX += stepX) {
		int64 clamped = fixedX;
		if (clamped < 0)
			clamped = 0;
		else if (clamped > maxX)
			clamped = maxX;

		int32 x0 = (int32)(clamped >> 16);
		int32 x1 = (x0 + 1 < srcW) ? (x0 + 1) : x0;
		uint32 fx = (uint32)((clamped >> 8) & 0xFF);

		uint32 top = _LerpBgra32(srcRow0[x0], srcRow0[x1], fx);
		uint32 bot = _LerpBgra32(srcRow1[x0], srcRow1[x1], fx);
		uint32 sample = (fy == 0) ? top : _LerpBgra32(top, bot, fy);

		if (alpha == 255) {
			*dstRow = sample | alphaMask;
		} else {
			uint32 bg = *dstRow;
			uint32 rb = (((bg & 0x00FF00FFu) * invAlpha
				+ (sample & 0x00FF00FFu) * wAlpha + 0x00800080u) >> 8)
				& 0x00FF00FFu;
			uint32 ga = ((((bg >> 8) & 0x00FF00FFu) * invAlpha
				+ ((sample >> 8) & 0x00FF00FFu) * wAlpha + 0x00800080u)
				& 0xFF00FF00u);
			*dstRow = (rb | ga) | alphaMask;
		}
	}
}

}	// namespace BPrivate


#endif	// _WINDOW_TRANSFORM_SOLVER_H
