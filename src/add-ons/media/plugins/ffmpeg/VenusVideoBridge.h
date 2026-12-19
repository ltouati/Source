/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * RenkuOS Reverse Venus hardware video decode bridge for AVCodecDecoder.
 * Dynamically loads libvenus_transport.so via dlopen() on x86_64 and
 * delegates H.264/HEVC/VP9/AV1/MPEG-2/VC-1 decoding to guest VA-API.
 */

#ifndef VENUS_VIDEO_BRIDGE_H
#define VENUS_VIDEO_BRIDGE_H

#include <SupportDefs.h>

extern "C" {
	#include "avcodec.h"
}

class VenusVideoBridge {
public:
	static	VenusVideoBridge*	Create(AVCodecID codecId, int width, int height,
									const uint8_t* extradata,
									int extradataSize);

								~VenusVideoBridge();

			status_t			DecodePacket(const uint8_t* data, size_t size,
									int64_t pts, bool wantBgra32,
									bool exportScanout, bool skipCpuCopy,
									AVFrame* outFrame, bool* outFrameReady,
									uint32* outScanoutToken,
									bool* outSkippedCpuCopy);

			status_t			FlushDrain(bool wantBgra32, bool exportScanout,
									bool skipCpuCopy, AVFrame* outFrame,
									bool* outFrameReady,
									uint32* outScanoutToken,
									bool* outSkippedCpuCopy);

			void				Reset();

			const char*			DriverName() const { return fDriverName; }

private:
								VenusVideoBridge();
			bool				_EnsureBitstreamCapacity(size_t needed);
			bool				_EnsureOutputCapacity(size_t needed);
			void				_FillAVFrame(AVFrame* outFrame,
									uint32 width, uint32 height, uint32 stride,
									uint32 uvOffset, uint32 uvStride,
									uint32 outPixfmt, int64_t pts,
									uint32 interlaced, bool zeroCopy) const;

			struct venus_client*	fClient;
			uint32					fCtxId;
			uint32					fSessionId;
			void*					fBitstreamBlob;
			void*					fOutputBlob;
			bool					fSupportsZeroCopyScanout;
			char					fDriverName[48];
};

#endif // VENUS_VIDEO_BRIDGE_H
