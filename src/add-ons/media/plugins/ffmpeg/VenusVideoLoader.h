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
#include <string.h>

#include <new>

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
		VenusVideoBridge* bridge = new(std::nothrow) VenusVideoBridge(vt,
			handle);
		if (bridge == NULL && vt->destroy != NULL)
			vt->destroy(handle);
		return bridge;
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

	void ReleaseScanout(uint32 scanoutToken)
	{
		if (fHandle != NULL && fVTable != NULL
			&& fVTable->release_scanout != NULL && scanoutToken != 0) {
			fVTable->release_scanout(fHandle, scanoutToken);
		}
	}

	const char* DriverName() const
	{
		if (fHandle != NULL && fVTable != NULL && fVTable->driver_name != NULL)
			return fVTable->driver_name(fHandle);
		return "venus-vaapi";
	}

private:
	typedef void* (*create_fn)(int codecId, int width, int height,
		const uint8_t* extradata, int extradataSize);
	typedef void (*destroy_fn)(void* handle);
	typedef status_t (*decode_fn)(void* handle, const uint8_t* data,
		size_t size, int64_t pts, bool wantBgra32, bool exportScanout,
		bool skipCpuCopy, AVFrame* outFrame, bool* outFrameReady,
		uint32* outScanoutToken, bool* outSkippedCpuCopy);
	typedef status_t (*flush_fn)(void* handle, bool wantBgra32,
		bool exportScanout, bool skipCpuCopy, AVFrame* outFrame,
		bool* outFrameReady, uint32* outScanoutToken,
		bool* outSkippedCpuCopy);
	typedef void (*reset_fn)(void* handle);
	typedef void (*release_scanout_fn)(void* handle, uint32 scanoutToken);
	typedef const char* (*driver_name_fn)(const void* handle);
	typedef uint32 (*abi_version_fn)(void);

	struct VTable {
		create_fn			create;
		destroy_fn			destroy;
		decode_fn			decode;
		flush_fn			flush;
		reset_fn			reset;
		release_scanout_fn	release_scanout;
		driver_name_fn		driver_name;
	};

	VenusVideoBridge(const VTable* vt, void* handle)
		: fVTable(vt), fHandle(handle) {}

#ifndef VENUS_VIDEO_BRIDGE_PATH
#define VENUS_VIDEO_BRIDGE_PATH "/boot/system/lib/libvenus_video_bridge.so"
#endif

	template <typename Fn>
	static void _LoadSym(void* lib, const char* name, Fn* out)
	{
		void* sym = dlsym(lib, name);
		if (sym != NULL)
			memcpy(out, &sym, sizeof(*out));
	}

	static inline uint32 ExpectedAbiVersion()
	{
		return ((uint32)LIBAVUTIL_VERSION_MAJOR << 16)
			| ((uint32)sizeof(AVFrame) & 0xFFFFU);
	}

	static const VTable* _LoadVTable()
	{
		static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
		static bool sLoaded = false;
		static VTable sVTable;
		static bool sValid = false;

		pthread_mutex_lock(&sLock);
		if (!sLoaded) {
			sLoaded = true;
			memset(&sVTable, 0, sizeof(sVTable));
			void* lib = dlopen(VENUS_VIDEO_BRIDGE_PATH, RTLD_NOW | RTLD_LOCAL);
			if (lib != NULL) {
				abi_version_fn abiVersion = NULL;
				_LoadSym(lib, "renku_venus_video_abi_version", &abiVersion);
				_LoadSym(lib, "renku_venus_video_create", &sVTable.create);
				_LoadSym(lib, "renku_venus_video_destroy", &sVTable.destroy);
				_LoadSym(lib, "renku_venus_video_decode", &sVTable.decode);
				_LoadSym(lib, "renku_venus_video_flush", &sVTable.flush);
				_LoadSym(lib, "renku_venus_video_reset", &sVTable.reset);
				_LoadSym(lib, "renku_venus_video_release_scanout",
					&sVTable.release_scanout);
				_LoadSym(lib, "renku_venus_video_driver_name",
					&sVTable.driver_name);
				if (abiVersion != NULL && abiVersion() == ExpectedAbiVersion()
					&& sVTable.create != NULL && sVTable.destroy != NULL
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
