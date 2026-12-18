/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */
#ifndef VENUS_BUFFER_H
#define VENUS_BUFFER_H


#include "RenderingBuffer.h"


class VenusBuffer : public RenderingBuffer {
public:
								VenusBuffer();
	virtual						~VenusBuffer();

			void				SetTo(void* bits, uint32 width, uint32 height,
									uint32 bytesPerRow,
									color_space colorSpace = B_RGBA32);
			void				Unset();

	virtual	status_t			InitCheck() const;
	virtual	color_space			ColorSpace() const;
	virtual	void*				Bits() const;
	virtual	uint32				BytesPerRow() const;
	virtual	uint32				Width() const;
	virtual	uint32				Height() const;

private:
			void*				fBits;
			uint32				fWidth;
			uint32				fHeight;
			uint32				fBytesPerRow;
			color_space			fColorSpace;
};


#endif // VENUS_BUFFER_H
