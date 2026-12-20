/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Optional runtime dlopen() bridge to the external renku-venus package's
 * libvenus_video_bridge.so. When renku-venus is not installed, Create()
 * returns NULL and AVCodecDecoder falls back to software decoding.
 */

#ifndef VENUS_VIDEO_LOADER_H
#define VENUS_VIDEO_LOADER_H

#include <dlfcn.h>
#include <pthread.h>

#include <SupportDefs.h>

extern "C" {
	#include "avcodec.h"
}

class VenusVideoBridge {
public:
	static VenusVideoBridge* Create(AVCodecID codecId, int width, int height,
		const uint8_t* extradata, int extradataSize)
	{
		const VTable* vt = _LoadVTable();
		if (vt == NULL || vt->create == NULL)
			return NULL;
		void* handle = vt->create((int)codecId, width, height, extradata,
			extradataSize);
		if (handle == NULL)
			return NULL;
		return new(std::nothrow) VenusVideoBridge(vt, handle);
	}

	~VenusVideoBridge()
	{
		if (fHandle != NULL && fVTable != NULL && fVTable->destroy != NULL)
			fVTable->destroy(fHandle);
	}

	status_t DecodePacket(const uint8_t* data, size_t size, int64_t pts,
		bool wantBgra32, bool exportScanout, bool skipCpuCopy,
		AVFrame* outFrame, bool* outFrameReady, uint32* outScanoutToken,
		bool* outSkippedCpuCopy)
	{
		if (fHandle == NULL || fVTable == NULL || fVTable->decode == NULL)
			return B_NO_INIT;
		return fVTable->decode(fHandle, data, size, pts, wantBgra32,
			exportScanout, skipCpuCopy, outFrame, outFrameReady,
			outScanoutToken, outSkippedCpuCopy);
	}

	status_t FlushDrain(bool wantBgra32, bool exportScanout, bool skipCpuCopy,
		AVFrame* outFrame, bool* outFrameReady, uint32* outScanoutToken,
		bool* outSkippedCpuCopy)
	{
		if (fHandle == NULL || fVTable == NULL || fVTable->flush == NULL)
			return B_NO_INIT;
		return fVTable->flush(fHandle, wantBgra32, exportScanout, skipCpuCopy,
			outFrame, outFrameReady, outScanoutToken, outSkippedCpuCopy);
	}

	void Reset()
	{
		if (fHandle != NULL && fVTable != NULL && fVTable->reset != NULL)
			fVTable->reset(fHandle);
	}

	const char* DriverName() const
	{
		if (fHandle != NULL && fVTable != NULL && fVTable->driver_name != NULL)
			return fVTable->driver_name(fHandle);
		return "venus-vaapi";
	}

private:
	struct VTable {
		void* (*create)(int codecId, int width, int height,
			const uint8_t* extradata, int extradataSize);
		void (*destroy)(void* handle);
		status_t (*decode)(void* handle, const uint8_t* data, size_t size,
			int64_t pts, bool wantBgra32, bool exportScanout, bool skipCpuCopy,
			AVFrame* outFrame, bool* outFrameReady, uint32* outScanoutToken,
			bool* outSkippedCpuCopy);
		status_t (*flush)(void* handle, bool wantBgra32, bool exportScanout,
			bool skipCpuCopy, AVFrame* outFrame, bool* outFrameReady,
			uint32* outScanoutToken, bool* outSkippedCpuCopy);
		void (*reset)(void* handle);
		const char* (*driver_name)(const void* handle);
	};

	VenusVideoBridge(const VTable* vt, void* handle)
		: fVTable(vt), fHandle(handle) {}

	static const VTable* _LoadVTable()
	{
		static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
		static bool sLoaded = false;
		static VTable sVTable = {};
		static bool sValid = false;

		pthread_mutex_lock(&sLock);
		if (!sLoaded) {
			sLoaded = true;
			static const char* kPaths[] = {
				"/boot/system/lib/libvenus_video_bridge.so",
				"/boot/system/non-packaged/lib/libvenus_video_bridge.so",
				"libvenus_video_bridge.so",
			};
			void* lib = NULL;
			for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); i++) {
				lib = dlopen(kPaths[i], RTLD_LAZY | RTLD_LOCAL);
				if (lib != NULL)
					break;
			}
			if (lib != NULL) {
				sVTable.create = (decltype(sVTable.create))dlsym(lib,
					"renku_venus_video_create");
				sVTable.destroy = (decltype(sVTable.destroy))dlsym(lib,
					"renku_venus_video_destroy");
				sVTable.decode = (decltype(sVTable.decode))dlsym(lib,
					"renku_venus_video_decode");
				sVTable.flush = (decltype(sVTable.flush))dlsym(lib,
					"renku_venus_video_flush");
				sVTable.reset = (decltype(sVTable.reset))dlsym(lib,
					"renku_venus_video_reset");
				sVTable.driver_name = (decltype(sVTable.driver_name))dlsym(lib,
					"renku_venus_video_driver_name");
				if (sVTable.create != NULL && sVTable.destroy != NULL
					&& sVTable.decode != NULL && sVTable.flush != NULL
					&& sVTable.reset != NULL) {
					sValid = true;
				} else {
					dlclose(lib);
				}
			}
		}
		pthread_mutex_unlock(&sLock);
		return sValid ? &sVTable : NULL;
	}

	const VTable*	fVTable;
	void*			fHandle;
};

#endif // VENUS_VIDEO_LOADER_H
