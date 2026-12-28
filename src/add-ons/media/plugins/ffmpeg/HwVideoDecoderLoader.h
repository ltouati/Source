/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Optional runtime dlopen() plugin loader for hardware video decoder add-ons
 * installed under /boot/system/add-ons/media/hw_decoders/ (.so). When no
 * compatible add-on is installed, Create() returns NULL and AVCodecDecoder
 * falls back to software decoding.
 */

#ifndef HW_VIDEO_DECODER_LOADER_H
#define HW_VIDEO_DECODER_LOADER_H

#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <new>

#include <SupportDefs.h>

extern "C" {
	#include "avcodec.h"
}

class HwVideoDecoderBridge {
public:
	static HwVideoDecoderBridge* Create(AVCodecID codecId, int width,
		int height, const uint8_t* extradata, int extradataSize)
	{
		size_t count = 0;
		const VTable* backends = _LoadBackends(&count);
		for (size_t i = 0; i < count; i++) {
			const VTable* vt = &backends[i];
			if (vt->create == NULL)
				continue;
			void* handle = vt->create((int)codecId, width, height, extradata,
				extradataSize);
			if (handle == NULL)
				continue;
			HwVideoDecoderBridge* bridge
				= new(std::nothrow) HwVideoDecoderBridge(vt, handle);
			if (bridge == NULL) {
				if (vt->destroy != NULL)
					vt->destroy(handle);
				return NULL;
			}
			return bridge;
		}
		return NULL;
	}

	~HwVideoDecoderBridge()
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
		return "hw-video";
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

	static const size_t kMaxBackends = 16;

	HwVideoDecoderBridge(const VTable* vt, void* handle)
		: fVTable(vt), fHandle(handle) {}

#ifndef HW_VIDEO_DECODER_ADDONS_DIR
#define HW_VIDEO_DECODER_ADDONS_DIR "/boot/system/add-ons/media/hw_decoders"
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

	static bool _HasSoSuffix(const char* name)
	{
		size_t len = strlen(name);
		return len > 3 && strcmp(name + len - 3, ".so") == 0;
	}

	static bool _TryLoadPlugin(const char* path, VTable* out)
	{
		memset(out, 0, sizeof(*out));
		void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
		if (lib == NULL)
			return false;

		abi_version_fn abiVersion = NULL;
		_LoadSym(lib, "renku_hw_video_abi_version", &abiVersion);
		_LoadSym(lib, "renku_hw_video_create", &out->create);
		_LoadSym(lib, "renku_hw_video_destroy", &out->destroy);
		_LoadSym(lib, "renku_hw_video_decode", &out->decode);
		_LoadSym(lib, "renku_hw_video_flush", &out->flush);
		_LoadSym(lib, "renku_hw_video_reset", &out->reset);
		_LoadSym(lib, "renku_hw_video_release_scanout", &out->release_scanout);
		_LoadSym(lib, "renku_hw_video_driver_name", &out->driver_name);

		if (abiVersion != NULL && abiVersion() == ExpectedAbiVersion()
			&& out->create != NULL && out->destroy != NULL
			&& out->decode != NULL && out->flush != NULL
			&& out->reset != NULL) {
			return true;
		}
		dlclose(lib);
		memset(out, 0, sizeof(*out));
		return false;
	}

	static const VTable* _LoadBackends(size_t* outCount)
	{
		static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
		static bool sLoaded = false;
		static VTable sBackends[kMaxBackends];
		static size_t sCount = 0;

		pthread_mutex_lock(&sLock);
		if (!sLoaded) {
			sLoaded = true;
			sCount = 0;
			DIR* dir = opendir(HW_VIDEO_DECODER_ADDONS_DIR);
			if (dir != NULL) {
				char names[kMaxBackends][NAME_MAX + 1];
				size_t nameCount = 0;
				struct dirent* ent;
				while ((ent = readdir(dir)) != NULL
					&& nameCount < kMaxBackends) {
					if (!_HasSoSuffix(ent->d_name))
						continue;
					size_t nlen = strlen(ent->d_name);
					if (nlen == 0 || nlen > NAME_MAX)
						continue;
					memcpy(names[nameCount], ent->d_name, nlen + 1);
					nameCount++;
				}
				closedir(dir);

				// Sort deterministically by filename
				for (size_t i = 1; i < nameCount; i++) {
					char key[NAME_MAX + 1];
					memcpy(key, names[i], sizeof(key));
					size_t j = i;
					while (j > 0 && strcmp(names[j - 1], key) > 0) {
						memcpy(names[j], names[j - 1], sizeof(key));
						j--;
					}
					memcpy(names[j], key, sizeof(key));
				}

				for (size_t i = 0; i < nameCount && sCount < kMaxBackends;
						i++) {
					char path[PATH_MAX];
					int plen = snprintf(path, sizeof(path), "%s/%s",
						HW_VIDEO_DECODER_ADDONS_DIR, names[i]);
					if (plen <= 0 || (size_t)plen >= sizeof(path))
						continue;
					struct stat st;
					if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
						continue;
					if (_TryLoadPlugin(path, &sBackends[sCount]))
						sCount++;
				}
			}
		}
		*outCount = sCount;
		pthread_mutex_unlock(&sLock);
		return sCount > 0 ? sBackends : NULL;
	}

	const VTable*	fVTable;
	void*			fHandle;
};

#endif // HW_VIDEO_DECODER_LOADER_H
