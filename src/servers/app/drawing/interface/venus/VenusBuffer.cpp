/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "VenusBuffer.h"


VenusBuffer::VenusBuffer()
	:
	fBits(NULL),
	fWidth(0),
	fHeight(0),
	fBytesPerRow(0),
	fColorSpace(B_NO_COLOR_SPACE)
{
}


VenusBuffer::~VenusBuffer()
{
}


void
VenusBuffer::SetTo(void* bits, uint32 width, uint32 height,
	uint32 bytesPerRow, color_space colorSpace)
{
	fBits = bits;
	fWidth = width;
	fHeight = height;
	fBytesPerRow = bytesPerRow;
	fColorSpace = colorSpace;
}


void
VenusBuffer::Unset()
{
	fBits = NULL;
	fWidth = 0;
	fHeight = 0;
	fBytesPerRow = 0;
	fColorSpace = B_NO_COLOR_SPACE;
}


status_t
VenusBuffer::InitCheck() const
{
	return (fBits != NULL && fWidth > 0 && fHeight > 0 && fBytesPerRow >= fWidth * 4)
		? B_OK : B_NO_INIT;
}


color_space
VenusBuffer::ColorSpace() const
{
	return InitCheck() == B_OK ? fColorSpace : B_NO_COLOR_SPACE;
}


void*
VenusBuffer::Bits() const
{
	return InitCheck() == B_OK ? fBits : NULL;
}


uint32
VenusBuffer::BytesPerRow() const
{
	return InitCheck() == B_OK ? fBytesPerRow : 0;
}


uint32
VenusBuffer::Width() const
{
	return InitCheck() == B_OK ? fWidth : 0;
}


uint32
VenusBuffer::Height() const
{
	return InitCheck() == B_OK ? fHeight : 0;
}
