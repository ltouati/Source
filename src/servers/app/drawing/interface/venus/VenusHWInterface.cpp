/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "VenusHWInterface.h"

#include "ScreenRotation.h"

#include <Autolock.h>
#include <algorithm>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __HAIKU__
#include <safemode_defs.h>
#include <syscalls.h>
#endif


VenusHWInterface::VenusHWInterface(uint32 outputIndex)
	:
	HWInterface(),
	fOutputIndex(outputIndex),
	fClient(NULL),
	fClientLock("venus client lock"),
	fContextId(0),
	fDPMSState(B_DPMS_ON),
	fBrightness(1.0f),
	fFrameSeq(0),
	fPageFlipping(false),
	fPresentPaced(0),
	fCursorUploaded(false),
	fClientDead(0),
	fRefreshIntervalUs(16667),
	fLastPresentTime(0),
	fConfigLock("venus kms config"),
	fOverlayLock("venus 3d overlays"),
	fHotplugThread(-1),
	fStopHotplugWatcher(0),
	fHotplugPending(0),
	fColorConfPresent(false),
	fColorConfMtime(0),
	fColorConfSize(0)
{
	memset(fSocketPath, 0, sizeof(fSocketPath));
	memset(&fKmsConfig, 0, sizeof(fKmsConfig));
	memset(&fDesktopBlob, 0, sizeof(fDesktopBlob));
	memset(&fCursorBlob, 0, sizeof(fCursorBlob));
	memset(&fDisplayMode, 0, sizeof(fDisplayMode));
	memset(fOverlayActive, 0, sizeof(fOverlayActive));
	memset(fOverlays, 0, sizeof(fOverlays));
}


VenusHWInterface::~VenusHWInterface()
{
	Shutdown();
}


bool
VenusHWInterface::IsDisabledBySafeMode()
{
	const char* env = getenv("RENKU_DISABLE_GPU_MICROVM");
	if (env != NULL && env[0] != '\0')
		return strcmp(env, "0") != 0;

#ifdef __HAIKU__
	char buf[16];
	size_t bufSize = sizeof(buf);
	if (_kern_get_safemode_option(B_SAFEMODE_FAIL_SAFE_VIDEO_MODE, buf, &bufSize) == B_OK
		&& (strcmp(buf, "true") == 0 || strcmp(buf, "on") == 0
			|| strcmp(buf, "1") == 0)) {
		return true;
	}
	bufSize = sizeof(buf);
	if (_kern_get_safemode_option("disable_gpu_microvm", buf, &bufSize) == B_OK
		&& (strcmp(buf, "true") == 0 || strcmp(buf, "on") == 0
			|| strcmp(buf, "1") == 0)) {
		return true;
	}
#endif

	FILE* f = fopen("/boot/system/settings/kernel/drivers/venus", "r");
	if (f != NULL) {
		char line[128];
		bool disabled = false;
		while (fgets(line, sizeof(line), f) != NULL) {
			if (strstr(line, "disable_gpu_microvm") != NULL
				&& (strstr(line, "true") != NULL || strstr(line, "1") != NULL)) {
				disabled = true;
				break;
			}
		}
		fclose(f);
		if (disabled)
			return true;
	}
	return false;
}


void
VenusHWInterface::_KmsModeToDisplayMode(const struct venus_kms_mode& kms,
	display_mode& out)
{
	memset(&out, 0, sizeof(out));
	out.timing.pixel_clock = kms.pixel_clock_khz ? kms.pixel_clock_khz : 148500;
	out.timing.h_display = (uint16)kms.width;
	out.timing.h_sync_start = kms.h_sync_start ? kms.h_sync_start : (uint16)(kms.width + 48);
	out.timing.h_sync_end = kms.h_sync_end ? kms.h_sync_end : (uint16)(kms.width + 80);
	out.timing.h_total = kms.h_total ? kms.h_total : (uint16)(kms.width + 160);
	out.timing.v_display = (uint16)kms.height;
	out.timing.v_sync_start = kms.v_sync_start ? kms.v_sync_start : (uint16)(kms.height + 3);
	out.timing.v_sync_end = kms.v_sync_end ? kms.v_sync_end : (uint16)(kms.height + 8);
	out.timing.v_total = kms.v_total ? kms.v_total : (uint16)(kms.height + 30);
	out.space = B_RGB32;
	out.virtual_width = (uint16)kms.width;
	out.virtual_height = (uint16)kms.height;
	out.flags = B_8_BIT_DAC | B_HARDWARE_CURSOR | B_PARALLEL_ACCESS | B_DPMS;
}


status_t
VenusHWInterface::Initialize()
{
	if (IsDisabledBySafeMode())
		return B_NOT_ALLOWED;

	const char* sock = getenv("RENKU_VENUS_SOCKET");
	if (sock == NULL || sock[0] == '\0')
		sock = VENUS_CTRL_DEFAULT_SOCKET;
	snprintf(fSocketPath, sizeof(fSocketPath), "%s", sock);

	// Fast non-blocking probe when no microVM is starting. If the root boot
	// service created /tmp/renku-venus.booting (verified regular file owned
	// by root to prevent unprivileged /tmp DoS/symlink spoofing), wait up to
	// 15 seconds for Linux + DRM/KMS + venus_guestd to finish booting before
	// falling back cleanly to AccelerantHWInterface.
	const char* bootMarker = "/tmp/renku-venus.booting";
	auto hasTrustedBootMarker = [bootMarker]() -> bool {
		struct stat st;
		return lstat(bootMarker, &st) == 0 && S_ISREG(st.st_mode)
			&& st.st_uid == 0;
	};
	bigtime_t deadline = system_time() + 15000000LL;
	while (access(sock, F_OK) != 0 && hasTrustedBootMarker()
		&& system_time() < deadline) {
		snooze(100000);
	}
	if (access(sock, F_OK) != 0)
		return B_ENTRY_NOT_FOUND;

	int connectRc = -1;
	for (;;) {
		connectRc = venus_client_connect_ex(sock, "app_server-kms",
			VENUS_CHAN_CLASS_KMS_REALTIME, &fClient);
		if (connectRc == 0)
			break;
		if (!hasTrustedBootMarker() || system_time() >= deadline)
			return B_ERROR;
		snooze(200000);
	}

	const struct venus_rsp_hello* info = venus_client_info(fClient);
	if (info == NULL || (info->server_features & VENUS_FEAT_KMS_DISPLAY) == 0) {
		Shutdown();
		return B_UNSUPPORTED;
	}

	if (venus_client_ctx_create(fClient, VENUS_CAPSET_ID_VENUS,
		"app_server-kms", &fContextId) != 0) {
		Shutdown();
		return B_ERROR;
	}

	if (venus_client_kms_get_config(fClient, &fKmsConfig) != 0
		|| fKmsConfig.output_count == 0
		|| fOutputIndex >= fKmsConfig.output_count) {
		Shutdown();
		return B_ERROR;
	}

	const struct venus_kms_output_info& out = fKmsConfig.outputs[fOutputIndex];
	_KmsModeToDisplayMode(out.current_mode, fDisplayMode);
	_UpdateRefreshInterval(out.current_mode.refresh_mhz);

	status_t status = _AllocateDesktopSurface(out.current_mode.width,
		out.current_mode.height);
	if (status != B_OK) {
		Shutdown();
		return status;
	}

	// Optional 64x64 hardware cursor SHM blob
	(void)venus_client_blob_create(fClient, fContextId, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0,
		(uint64_t)VENUS_KMS_MAX_CURSOR_DIM * VENUS_KMS_MAX_CURSOR_DIM * 4ULL,
		&fCursorBlob);

	status = HWInterface::Initialize();
	if (status != B_OK) {
		Shutdown();
		return status;
	}

	_LoadAndApplyColorConfig(true);
	_StartHotplugWatcher();

	return B_OK;
}


status_t
VenusHWInterface::Shutdown()
{
	_StopHotplugWatcher();
	fBackBuffer.Unset();
	AutoWriteLocker clientWrite(fClientLock);
	const bool dead = _IsClientDead();
	if (!dead)
		_FreeDesktopSurface();
	else
		fFrontBuffer.Unset();
	if (fClient != NULL) {
		if (!dead && fCursorBlob.resource_id != 0) {
			(void)venus_client_blob_destroy(fClient, fContextId, &fCursorBlob);
			memset(&fCursorBlob, 0, sizeof(fCursorBlob));
		}
		if (!dead && fContextId != 0) {
			(void)venus_client_ctx_destroy(fClient, fContextId);
			fContextId = 0;
		}
		venus_client_disconnect(fClient);
		fClient = NULL;
	}
	return B_OK;
}


status_t
VenusHWInterface::_AllocateDesktopSurface(uint32 width, uint32 height)
{
	_FreeDesktopSurface();
	if (width < 64 || width > 8192 || height < 64 || height > 8192)
		return B_BAD_VALUE;

	uint32 stride = width * 4U;
	uint64_t bytes = ((uint64_t)stride * (uint64_t)height + 4095ULL) & ~4095ULL;
	if (venus_client_blob_create(fClient, fContextId, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_SHAREABLE,
		0, bytes, &fDesktopBlob) != 0 || fDesktopBlob.host_ptr == NULL) {
		if (fDesktopBlob.resource_id != 0) {
			(void)venus_client_blob_destroy(fClient, fContextId, &fDesktopBlob);
			memset(&fDesktopBlob, 0, sizeof(fDesktopBlob));
		}
		return B_NO_MEMORY;
	}

	memset(fDesktopBlob.host_ptr, 0, (size_t)stride * (size_t)height);
	fFrontBuffer.SetTo(fDesktopBlob.host_ptr, width, height, stride, B_RGBA32);
	return B_OK;
}


void
VenusHWInterface::_FreeDesktopSurface()
{
	fFrontBuffer.Unset();
	if (fClient != NULL && fDesktopBlob.resource_id != 0) {
		(void)venus_client_blob_destroy(fClient, fContextId, &fDesktopBlob);
		memset(&fDesktopBlob, 0, sizeof(fDesktopBlob));
	}
}


status_t
VenusHWInterface::_UpdateBackBuffer()
{
	if (fRotation == 0 || fFrontBuffer.InitCheck() != B_OK) {
		fBackBuffer.Unset();
		return B_OK;
	}

	uint32 width = fFrontBuffer.Width();
	uint32 height = fFrontBuffer.Height();
	if (fRotation == 90 || fRotation == 270)
		std::swap(width, height);

	if (fBackBuffer.IsSet() && fBackBuffer->Width() == width
		&& fBackBuffer->Height() == height) {
		return B_OK;
	}

	fBackBuffer.Unset();
	fBackBuffer.SetTo(new(std::nothrow) MallocBuffer(width, height));
	status_t status = fBackBuffer.IsSet()
		? fBackBuffer->InitCheck() : B_NO_MEMORY;
	if (status < B_OK) {
		fBackBuffer.Unset();
		return status;
	}
	memset(fBackBuffer->Bits(), 255, fBackBuffer->BitsLength());
	return B_OK;
}


status_t
VenusHWInterface::SetMode(const display_mode& mode)
{
	AutoWriteLocker _(this);
	AutoWriteLocker clientWrite(fClientLock);

	(void)atomic_get_and_set(&fHotplugPending, 0);

	if (fClient == NULL || _IsClientDead())
		return _IsClientDead() ? B_OK : B_NO_INIT;

	struct venus_cmd_kms_set_mode cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = fOutputIndex;
	cmd.width = mode.virtual_width ? mode.virtual_width : mode.timing.h_display;
	cmd.height = mode.virtual_height ? mode.virtual_height : mode.timing.v_display;
	if (cmd.width < 64 || cmd.width > 8192 || cmd.height < 64 || cmd.height > 8192)
		return B_BAD_VALUE;

	uint32 refreshMhz = 60000U;
	if (mode.timing.pixel_clock > 0 && mode.timing.h_total > 0
		&& mode.timing.v_total > 0) {
		uint64_t totalPixels = (uint64_t)mode.timing.h_total
			* (uint64_t)mode.timing.v_total;
		uint64_t mhz = ((uint64_t)mode.timing.pixel_clock * 1000000ULL)
			/ totalPixels;
		if (mhz >= 24000ULL && mhz <= 360000ULL)
			refreshMhz = (uint32)mhz;
	}
	cmd.refresh_mhz = refreshMhz;
	cmd.vrr_enable = 0xFFFFFFFFU;

	int rc = venus_client_kms_set_mode(fClient, &cmd);
	if (rc == VENUS_ERR_PIPE) {
		_MarkClientDead();
		return B_OK;
	}
	if (rc != 0)
		return B_ERROR;

	status_t status = _AllocateDesktopSurface(cmd.width, cmd.height);
	if (status != B_OK)
		return status;

	status = _UpdateBackBuffer();
	if (status != B_OK)
		return status;

	fDisplayMode = mode;
	fDisplayMode.space = B_RGB32;
	fDisplayMode.timing.h_display = (uint16)cmd.width;
	fDisplayMode.timing.v_display = (uint16)cmd.height;
	fDisplayMode.virtual_width = (uint16)cmd.width;
	fDisplayMode.virtual_height = (uint16)cmd.height;
	fDisplayMode.flags = B_8_BIT_DAC | B_HARDWARE_CURSOR | B_PARALLEL_ACCESS
		| B_DPMS;
	_UpdateRefreshInterval(refreshMhz);

	_NotifyFrameBufferChanged();
	return B_OK;
}


status_t
VenusHWInterface::SetRotation(int32 degrees)
{
	if (!IsValidRotation(degrees))
		return B_BAD_VALUE;

	{
		AutoWriteLocker _(this);

		if (degrees == fRotation)
			return B_OK;

		if (fFrontBuffer.InitCheck() != B_OK)
			return B_NO_INIT;

		int32 previous = fRotation;
		fRotation = degrees;
		status_t status = _UpdateBackBuffer();
		if (status != B_OK) {
			fRotation = previous;
			_UpdateBackBuffer();
			_NotifyFrameBufferChanged();
			return status;
		}

		if (fRotation != 0)
			fHardwareCursorEnabled = false;

		_NotifyFrameBufferChanged();
	}

	// Hide KMS hardware cursor when rotated (software cursor is drawn into
	// the rotated back buffer); re-enable it when returning to 0 degrees.
	{
		AutoReadLocker clientRead(fClientLock);
		if (degrees != 0 && fClient != NULL && !_IsClientDead() && fCursorUploaded) {
			struct venus_cmd_kms_set_cursor cmd;
			memset(&cmd, 0, sizeof(cmd));
			cmd.output_id = fOutputIndex;
			cmd.visible = 0;
			if (venus_client_kms_set_cursor(fClient, &cmd) == VENUS_ERR_PIPE)
				_MarkClientDead();
		}
	}

	ServerCursorReference cursor = Cursor();
	if (cursor.IsSet())
		SetCursor(cursor.Get());

	return B_OK;
}


void
VenusHWInterface::GetMode(display_mode* mode)
{
	if (mode != NULL && LockParallelAccess()) {
		*mode = fDisplayMode;
		UnlockParallelAccess();
	}
}


status_t
VenusHWInterface::GetPreferredMode(display_mode* mode)
{
	if (mode == NULL)
		return B_BAD_VALUE;
	BAutolock locker(fConfigLock);
	if (fOutputIndex >= fKmsConfig.output_count)
		return B_BAD_VALUE;
	const struct venus_kms_output_info& out = fKmsConfig.outputs[fOutputIndex];
	for (uint32 i = 0; i < out.mode_count && i < VENUS_KMS_MAX_MODES; i++) {
		if ((out.modes[i].flags & 1U) != 0) {
			_KmsModeToDisplayMode(out.modes[i], *mode);
			return B_OK;
		}
	}
	_KmsModeToDisplayMode(out.current_mode, *mode);
	return B_OK;
}


status_t
VenusHWInterface::GetDeviceInfo(accelerant_device_info* info)
{
	if (info == NULL)
		return B_BAD_VALUE;
	BAutolock locker(fConfigLock);
	memset(info, 0, sizeof(*info));
	info->version = 1;
	snprintf(info->name, sizeof(info->name), "RenkuOS Reverse Venus KMS");
	snprintf(info->chipset, sizeof(info->chipset), "%s",
		fKmsConfig.driver_name[0] ? fKmsConfig.driver_name : "venus-kms");
	snprintf(info->serial_no, sizeof(info->serial_no), "mode-b-vram");
	info->memory = 256 * 1024 * 1024;
	return B_OK;
}


status_t
VenusHWInterface::GetMonitorInfo(monitor_info* info)
{
	if (info == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fConfigLock);
	if (fOutputIndex >= fKmsConfig.output_count)
		return B_BAD_VALUE;

	const struct venus_kms_output_info& out = fKmsConfig.outputs[fOutputIndex];
	memset(info, 0, sizeof(*info));
	info->version = 1;
	snprintf(info->vendor, sizeof(info->vendor), "%s",
		fKmsConfig.driver_name[0] ? fKmsConfig.driver_name : "RenkuOS");

	if (fOutputIndex == 0 && fKmsConfig.output_count > 1) {
		snprintf(info->name, sizeof(info->name), "%s+%s",
			out.name[0] ? out.name : "Display-0",
			fKmsConfig.outputs[1].name[0] ? fKmsConfig.outputs[1].name : "Ext");
	} else {
		snprintf(info->name, sizeof(info->name), "%s",
			out.name[0] ? out.name : "Venus-Display");
	}
	snprintf(info->serial_number, sizeof(info->serial_number), "kms-%u-%u",
		out.connector_id, fKmsConfig.output_count);

	uint32 hash = 2166136261U;
	for (const char* p = info->name; *p != '\0'; p++) {
		hash ^= (uint8)*p;
		hash *= 16777619U;
	}
	info->product_id = hash;
	info->width = (out.phys_width_mm > 0) ? (float)out.phys_width_mm / 10.0f : 33.0f;
	info->height = (out.phys_height_mm > 0) ? (float)out.phys_height_mm / 10.0f : 21.0f;

	uint32 maxPclk = 148500;
	uint32 minHz = 60, maxHz = 60;
	for (uint32 i = 0; i < out.mode_count && i < VENUS_KMS_MAX_MODES; i++) {
		if (out.modes[i].pixel_clock_khz > maxPclk)
			maxPclk = out.modes[i].pixel_clock_khz;
		uint32 hz = (out.modes[i].refresh_mhz + 500U) / 1000U;
		if (hz >= 24 && hz <= 360) {
			if (i == 0 || hz < minHz)
				minHz = hz;
			if (i == 0 || hz > maxHz)
				maxHz = hz;
		}
	}
	info->min_vertical_frequency = minHz;
	info->max_vertical_frequency = maxHz;
	info->min_horizontal_frequency = 30;
	info->max_horizontal_frequency = 250;
	info->max_pixel_clock = maxPclk;
	return B_OK;
}


status_t
VenusHWInterface::GetModeList(display_mode** _modeList, uint32* _count)
{
	if (_modeList == NULL || _count == NULL)
		return B_BAD_VALUE;
	BAutolock locker(fConfigLock);
	if (fOutputIndex >= fKmsConfig.output_count)
		return B_BAD_VALUE;
	const struct venus_kms_output_info& out = fKmsConfig.outputs[fOutputIndex];
	uint32 count = out.mode_count;
	if (count == 0)
		count = 1;
	if (count > VENUS_KMS_MAX_MODES)
		count = VENUS_KMS_MAX_MODES;

	display_mode* list = new(std::nothrow) display_mode[count];
	if (list == NULL)
		return B_NO_MEMORY;

	for (uint32 i = 0; i < count; i++) {
		_KmsModeToDisplayMode(
			out.mode_count ? out.modes[i] : out.current_mode, list[i]);
	}
	*_modeList = list;
	*_count = count;
	return B_OK;
}


status_t
VenusHWInterface::GetPixelClockLimits(display_mode* mode,
	uint32* _low, uint32* _high)
{
	(void)mode;
	if (_low != NULL)
		*_low = 25000;
	if (_high != NULL)
		*_high = 600000;
	return B_OK;
}


status_t
VenusHWInterface::GetTimingConstraints(display_timing_constraints* constraints)
{
	if (constraints == NULL)
		return B_BAD_VALUE;
	memset(constraints, 0, sizeof(*constraints));
	return B_OK;
}


status_t
VenusHWInterface::ProposeMode(display_mode* candidate,
	const display_mode* low, const display_mode* high)
{
	(void)low;
	(void)high;
	if (candidate == NULL)
		return B_BAD_VALUE;
	uint32 w = candidate->virtual_width ? candidate->virtual_width
		: candidate->timing.h_display;
	uint32 h = candidate->virtual_height ? candidate->virtual_height
		: candidate->timing.v_display;
	if (w < 64 || w > 8192 || h < 64 || h > 8192)
		return B_BAD_VALUE;
	candidate->space = B_RGB32;
	candidate->flags = B_8_BIT_DAC | B_HARDWARE_CURSOR | B_PARALLEL_ACCESS
		| B_DPMS;
	return B_OK;
}


sem_id
VenusHWInterface::RetraceSemaphore()
{
	return B_BAD_SEM_ID;
}


void
VenusHWInterface::_UpdateRefreshInterval(uint32 refreshMhz)
{
	if (refreshMhz >= 24000U && refreshMhz <= 360000U)
		fRefreshIntervalUs = (bigtime_t)(1000000000ULL / (uint64_t)refreshMhz);
	else
		fRefreshIntervalUs = 16667;
}


void
VenusHWInterface::_StartHotplugWatcher()
{
	if (fHotplugThread >= 0 || fClient == NULL)
		return;

	atomic_set(&fStopHotplugWatcher, 0);
	fHotplugThread = spawn_thread(_HotplugWatcherEntry,
		"venus hotplug watcher", B_NORMAL_PRIORITY, this);
	if (fHotplugThread < 0 || resume_thread(fHotplugThread) != B_OK) {
		if (fHotplugThread >= 0) {
			kill_thread(fHotplugThread);
			fHotplugThread = -1;
		}
	}
}


void
VenusHWInterface::_StopHotplugWatcher()
{
	if (fHotplugThread < 0)
		return;

	atomic_set(&fStopHotplugWatcher, 1);
	status_t exitValue;
	wait_for_thread(fHotplugThread, &exitValue);
	fHotplugThread = -1;
}


/*static*/ status_t
VenusHWInterface::_HotplugWatcherEntry(void* data)
{
	return static_cast<VenusHWInterface*>(data)->_HotplugWatcher();
}


status_t
VenusHWInterface::_HotplugWatcher()
{
	uint64_t lastSeq = venus_client_kms_hotplug_seq(fClient);

	while (atomic_get(&fStopHotplugWatcher) == 0) {
		if (_IsClientDead()) {
			if (!_RecoverConnection(lastSeq)) {
				for (int i = 0; i < 8 && atomic_get(&fStopHotplugWatcher) == 0; i++)
					snooze(25000);
			}
			continue;
		}

		uint64_t newSeq = lastSeq;
		int rc = venus_client_kms_wait_hotplug(fClient, lastSeq, 100U, &newSeq);
		if (rc == VENUS_ERR_TIMEDOUT) {
			_LoadAndApplyColorConfig(false);
			continue;
		}
		if (rc == VENUS_ERR_PIPE) {
			_MarkClientDead();
			continue;
		}
		if (rc != 0 || newSeq <= lastSeq) {
			snooze(50000);
			continue;
		}

		// Debounce mechanical HPD bounce and allow monitor EDID to stabilize.
		for (int i = 0; i < 6 && atomic_get(&fStopHotplugWatcher) == 0; i++)
			snooze(25000);
		if (atomic_get(&fStopHotplugWatcher) != 0 || _IsClientDead())
			continue;

		lastSeq = venus_client_kms_hotplug_seq(fClient);

		struct venus_rsp_kms_get_config newConfig;
		memset(&newConfig, 0, sizeof(newConfig));
		int cfgRc = venus_client_kms_get_config(fClient, &newConfig);
		if (cfgRc == VENUS_ERR_PIPE) {
			_MarkClientDead();
			continue;
		}
		if (cfgRc != 0 || newConfig.output_count == 0)
			continue;

		{
			BAutolock locker(fConfigLock);
			fKmsConfig = newConfig;
		}
		atomic_set(&fHotplugPending, 1);
		_NotifyScreenChanged();
	}

	return B_OK;
}


bool
VenusHWInterface::_RecoverConnection(uint64_t& lastSeq)
{
	if (fSocketPath[0] == '\0' || atomic_get(&fStopHotplugWatcher) != 0)
		return false;

	struct venus_client* newClient = NULL;
	int rc = venus_client_connect_ex(fSocketPath, "app_server-kms",
		VENUS_CHAN_CLASS_KMS_REALTIME, &newClient);
	if (rc != 0 || newClient == NULL)
		return false;

	const struct venus_rsp_hello* info = venus_client_info(newClient);
	if (info == NULL || (info->server_features & VENUS_FEAT_KMS_DISPLAY) == 0) {
		venus_client_disconnect(newClient);
		return false;
	}

	uint32_t newCtxId = 0;
	if (venus_client_ctx_create(newClient, VENUS_CAPSET_ID_VENUS,
		"app_server-kms", &newCtxId) != 0) {
		venus_client_disconnect(newClient);
		return false;
	}

	struct venus_rsp_kms_get_config newConfig;
	memset(&newConfig, 0, sizeof(newConfig));
	if (venus_client_kms_get_config(newClient, &newConfig) != 0
		|| newConfig.output_count == 0
		|| fOutputIndex >= newConfig.output_count) {
		(void)venus_client_ctx_destroy(newClient, newCtxId);
		venus_client_disconnect(newClient);
		return false;
	}

	// Snapshot active desktop mode/power settings before configuring new microVM
	display_mode curMode;
	uint32 curDPMS = B_DPMS_ON;
	float curBrightness = 1.0f;
	memset(&curMode, 0, sizeof(curMode));
	if (LockParallelAccess()) {
		curMode = fDisplayMode;
		curDPMS = fDPMSState;
		curBrightness = fBrightness;
		UnlockParallelAccess();
	}

	const struct venus_kms_output_info& out = newConfig.outputs[fOutputIndex];
	uint32 width = curMode.virtual_width ? curMode.virtual_width
		: (curMode.timing.h_display ? curMode.timing.h_display
			: out.current_mode.width);
	uint32 height = curMode.virtual_height ? curMode.virtual_height
		: (curMode.timing.v_display ? curMode.timing.v_display
			: out.current_mode.height);
	if (width < 64 || width > 8192 || height < 64 || height > 8192) {
		width = out.current_mode.width;
		height = out.current_mode.height;
	}

	struct venus_cmd_kms_set_mode modeCmd;
	memset(&modeCmd, 0, sizeof(modeCmd));
	modeCmd.output_id = fOutputIndex;
	modeCmd.width = width;
	modeCmd.height = height;
	modeCmd.refresh_mhz = out.current_mode.refresh_mhz
		? out.current_mode.refresh_mhz : 60000U;
	modeCmd.dpms_state = curDPMS;
	modeCmd.vrr_enable = 0xFFFFFFFFU;
	modeCmd.brightness_milli = 1U + (uint32_t)(curBrightness * 1000.0f + 0.5f);
	if (modeCmd.brightness_milli > 1001U)
		modeCmd.brightness_milli = 1001U;

	if (venus_client_kms_set_mode(newClient, &modeCmd) != 0) {
		(void)venus_client_ctx_destroy(newClient, newCtxId);
		venus_client_disconnect(newClient);
		return false;
	}

	uint32 stride = width * 4U;
	uint64_t bytes = ((uint64_t)stride * (uint64_t)height + 4095ULL) & ~4095ULL;
	struct venus_blob newDesktopBlob;
	memset(&newDesktopBlob, 0, sizeof(newDesktopBlob));
	if (venus_client_blob_create(newClient, newCtxId, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_SHAREABLE,
		0, bytes, &newDesktopBlob) != 0 || newDesktopBlob.host_ptr == NULL) {
		if (newDesktopBlob.resource_id != 0)
			(void)venus_client_blob_destroy(newClient, newCtxId, &newDesktopBlob);
		(void)venus_client_ctx_destroy(newClient, newCtxId);
		venus_client_disconnect(newClient);
		return false;
	}

	struct venus_blob newCursorBlob;
	memset(&newCursorBlob, 0, sizeof(newCursorBlob));
	if (venus_client_blob_create(newClient, newCtxId, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0,
		(uint64_t)VENUS_KMS_MAX_CURSOR_DIM * VENUS_KMS_MAX_CURSOR_DIM * 4ULL,
		&newCursorBlob) != 0 || newCursorBlob.host_ptr == NULL) {
		if (newCursorBlob.resource_id != 0)
			(void)venus_client_blob_destroy(newClient, newCtxId, &newCursorBlob);
		memset(&newCursorBlob, 0, sizeof(newCursorBlob));
	}

	// Atomically swap transport, SHM desktop surface, and config under write locks
	struct venus_client* oldClient = NULL;
	{
		AutoWriteLocker hwWrite(this);
		{
			AutoWriteLocker clientWrite(fClientLock);

			if (fFrontBuffer.InitCheck() == B_OK && fFrontBuffer.Bits() != NULL
				&& fFrontBuffer.Width() == width
				&& fFrontBuffer.Height() == height
				&& fFrontBuffer.BytesPerRow() >= stride) {
				uint32 oldBpr = fFrontBuffer.BytesPerRow();
				const uint8* src = (const uint8*)fFrontBuffer.Bits();
				uint8* dst = (uint8*)newDesktopBlob.host_ptr;
				for (uint32 y = 0; y < height; y++)
					memcpy(dst + (size_t)y * stride, src + (size_t)y * oldBpr, stride);
			} else {
				memset(newDesktopBlob.host_ptr, 0, (size_t)stride * (size_t)height);
			}

			oldClient = fClient;
			fClient = newClient;
			fContextId = newCtxId;
			fDesktopBlob = newDesktopBlob;
			fCursorBlob = newCursorBlob;
			fFrontBuffer.SetTo(fDesktopBlob.host_ptr, width, height, stride,
				B_RGBA32);
			fCursorUploaded = false;
			atomic_set(&fPresentPaced, 0);
			(void)_UpdateBackBuffer();

			{
				BAutolock ovLock(fOverlayLock);
				memset(fOverlayActive, 0, sizeof(fOverlayActive));
				memset(fOverlays, 0, sizeof(fOverlays));
			}
			{
				BAutolock cfgLock(fConfigLock);
				fKmsConfig = newConfig;
			}
			_UpdateRefreshInterval(modeCmd.refresh_mhz);
			__atomic_store_n(&fClientDead, 0, __ATOMIC_RELEASE);
		}
		_NotifyFrameBufferChanged();
	}

	// Disconnect old dead client with zero locks held (no thread holds a reference)
	if (oldClient != NULL)
		venus_client_disconnect(oldClient);

	lastSeq = venus_client_kms_hotplug_seq(fClient);

	// Re-apply color profile (Night Shift / gamma / CTM / HDR / 10-bit)
	_LoadAndApplyColorConfig(true);

	// Re-upload cursor and present recovered desktop immediately
	ServerCursorReference cursor = Cursor();
	if (cursor.IsSet())
		SetCursor(cursor.Get());

	if (LockParallelAccess()) {
		BAutolock _(fFloatingOverlaysLock);
		if (fRotation != 0 && fBackBuffer.IsSet()) {
			_PresentRotatedFrame(fBackBuffer->Bounds(), false);
		} else {
			_PresentWithOptionalCursor(0, 0, width, height, false);
		}
		UnlockParallelAccess();
	}

	atomic_set(&fHotplugPending, 1);
	_NotifyScreenChanged();
	return true;
}


void
VenusHWInterface::_LoadAndApplyColorConfig(bool force)
{
	static const char* const kColorConfPath = "/boot/system/settings/venus/color.conf";

	struct stat st;
	if (lstat(kColorConfPath, &st) != 0 || !S_ISREG(st.st_mode)
		|| st.st_uid != 0 || st.st_size < 0 || st.st_size > 4096) {
		bool hadConf = false;
		{
			BAutolock cfgLock(fConfigLock);
			hadConf = fColorConfPresent;
			fColorConfPresent = false;
			fColorConfMtime = 0;
			fColorConfSize = 0;
		}
		if (!hadConf)
			return;

		AutoReadLocker clientRead(fClientLock);
		if (fClient != NULL && !_IsClientDead()) {
			struct venus_cmd_kms_set_color cmd;
			memset(&cmd, 0, sizeof(cmd));
			cmd.output_id = fOutputIndex;
			cmd.flags = VENUS_KMS_COLOR_RESET;
			if (venus_client_kms_set_color(fClient, &cmd) == VENUS_ERR_PIPE)
				_MarkClientDead();
		}
		return;
	}

	{
		BAutolock cfgLock(fConfigLock);
		if (!force && fColorConfPresent && st.st_mtime == fColorConfMtime
			&& st.st_size == fColorConfSize) {
			return;
		}
	}

	int fd = open(kColorConfPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return;
	struct stat fst;
	if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != 0
		|| fst.st_size < 0 || fst.st_size > 4096) {
		close(fd);
		return;
	}

	char buf[4097];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return;
	buf[n] = '\0';

	{
		BAutolock cfgLock(fConfigLock);
		fColorConfPresent = true;
		fColorConfMtime = fst.st_mtime;
		fColorConfSize = fst.st_size;
	}

	struct venus_cmd_kms_set_color cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = fOutputIndex;
	cmd.flags = VENUS_KMS_COLOR_RESET | VENUS_KMS_COLOR_SET_GAMMA
		| VENUS_KMS_COLOR_SET_HDR | VENUS_KMS_COLOR_SET_10BIT;
	cmd.color_temp_k = 6500U;
	cmd.gamma_x1000 = 1000U;
	cmd.hdr.enabled = 0U;
	cmd.hdr.eotf = VENUS_HDR_EOTF_SMPTE_ST2084;
	// Standard BT.2020 / D65 mastering display primaries (0.00002 units)
	cmd.hdr.display_primaries_x[0] = 35400U;
	cmd.hdr.display_primaries_y[0] = 14600U;
	cmd.hdr.display_primaries_x[1] = 8500U;
	cmd.hdr.display_primaries_y[1] = 39850U;
	cmd.hdr.display_primaries_x[2] = 6550U;
	cmd.hdr.display_primaries_y[2] = 2300U;
	cmd.hdr.white_point_x = 15635U;
	cmd.hdr.white_point_y = 16450U;
	cmd.hdr.max_display_mastering_luminance = 1000U;
	cmd.hdr.min_display_mastering_luminance = 50U;
	cmd.hdr.max_cll = 1000U;
	cmd.hdr.max_fall = 400U;

	char* line = buf;
	while (*line != '\0') {
		char* nl = strchr(line, '\n');
		if (nl != NULL)
			*nl = '\0';
		while (*line == ' ' || *line == '\t')
			line++;
		if (*line != '\0' && *line != '#') {
			if (strncmp(line, "TEMP=", 5) == 0) {
				unsigned long v = strtoul(line + 5, NULL, 10);
				if (v >= 1000 && v <= 10000)
					cmd.color_temp_k = (uint32_t)v;
			} else if (strncmp(line, "GAMMA=", 6) == 0) {
				double g = strtod(line + 6, NULL);
				if (g >= 0.5 && g <= 3.0)
					cmd.gamma_x1000 = (uint32_t)(g * 1000.0 + 0.5);
				else if (g >= 500.0 && g <= 3000.0)
					cmd.gamma_x1000 = (uint32_t)(g + 0.5);
			} else if (strncmp(line, "HDR=", 4) == 0) {
				cmd.hdr.enabled = (strtoul(line + 4, NULL, 10) != 0) ? 1U : 0U;
			} else if (strncmp(line, "EOTF=", 5) == 0) {
				unsigned long e = strtoul(line + 5, NULL, 10);
				if (e <= VENUS_HDR_EOTF_BT2100_HLG)
					cmd.hdr.eotf = (uint32_t)e;
			} else if (strncmp(line, "MAX_NITS=", 9) == 0) {
				unsigned long m = strtoul(line + 9, NULL, 10);
				if (m >= 100 && m <= 10000)
					cmd.hdr.max_display_mastering_luminance = (uint16_t)m;
			} else if (strncmp(line, "MAX_CLL=", 8) == 0) {
				unsigned long m = strtoul(line + 8, NULL, 10);
				if (m >= 50 && m <= 10000)
					cmd.hdr.max_cll = (uint16_t)m;
			} else if (strncmp(line, "MAX_FALL=", 9) == 0) {
				unsigned long m = strtoul(line + 9, NULL, 10);
				if (m >= 10 && m <= 10000)
					cmd.hdr.max_fall = (uint16_t)m;
			} else if (strncmp(line, "BIT10=", 6) == 0) {
				cmd.enable_10bit = (strtoul(line + 6, NULL, 10) != 0) ? 1U : 0U;
			} else if (strncmp(line, "CTM=", 4) == 0) {
				double vals[9];
				char* p = line + 4;
				int parsed = 0;
				for (int i = 0; i < 9; i++) {
					char* endp = NULL;
					vals[i] = strtod(p, &endp);
					if (endp == p || !(vals[i] >= -1000.0 && vals[i] <= 1000.0))
						break;
					parsed++;
					p = endp;
					if (*p == ',')
						p++;
				}
				if (parsed == 9) {
					for (int i = 0; i < 9; i++)
						cmd.ctm[i] = venus_double_to_drm_ctm(vals[i]);
					cmd.flags |= VENUS_KMS_COLOR_SET_CTM;
				}
			}
		}
		if (nl == NULL)
			break;
		line = nl + 1;
	}

	AutoReadLocker clientRead(fClientLock);
	if (fClient != NULL && !_IsClientDead()) {
		if (venus_client_kms_set_color(fClient, &cmd) == VENUS_ERR_PIPE)
			_MarkClientDead();
	}
}


status_t
VenusHWInterface::WaitForRetrace(bigtime_t timeout)
{
	// One-shot handshake: if the previous frame completed a real hardware
	// DRM VSync page flip in venus_guestd, don't sleep a second time here.
	// Consuming the flag ensures callers that loop WaitForRetrace() without
	// presenting fall through to timer pacing and never spin at 100% CPU.
	if (fPageFlipping && atomic_test_and_set(&fPresentPaced, 0, 1) == 1)
		return B_OK;

	bigtime_t now = system_time();
	bigtime_t interval = fRefreshIntervalUs > 0 ? fRefreshIntervalUs : 16667;
	bigtime_t nextVblank = fLastPresentTime + interval;
	if (fLastPresentTime == 0 || now >= nextVblank)
		return B_OK;

	bigtime_t remain = nextVblank - now;
	if (timeout >= 0 && timeout < remain) {
		if (timeout > 0)
			snooze(timeout);
		return B_TIMED_OUT;
	}
	snooze(remain);
	return B_OK;
}


status_t
VenusHWInterface::SetDPMSMode(uint32 state)
{
	if (state == 0 || (state & (state - 1)) != 0
		|| (state & DPMSCapabilities()) != state)
		return B_BAD_VALUE;

	uint32 prevState = fDPMSState;
	bool wakingUp = (state == B_DPMS_ON && prevState != B_DPMS_ON);

	{
		AutoReadLocker clientRead(fClientLock);
		if (fClient == NULL)
			return B_NO_INIT;
		if (_IsClientDead()) {
			fDPMSState = state;
			return B_OK;
		}
		struct venus_cmd_kms_set_mode cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.output_id = fOutputIndex;
		cmd.dpms_state = state;
		cmd.vrr_enable = 0xFFFFFFFFU;
		if (wakingUp) {
			cmd.brightness_milli = 1U + (uint32_t)(fBrightness * 1000.0f + 0.5f);
			if (cmd.brightness_milli > 1001U)
				cmd.brightness_milli = 1001U;
		}
		int rc = venus_client_kms_set_mode(fClient, &cmd);
		if (rc == VENUS_ERR_PIPE) {
			_MarkClientDead();
			fDPMSState = state;
			return B_OK;
		}
		if (rc != 0)
			return B_ERROR;
		fDPMSState = state;
	}

	if (wakingUp) {
		_LoadAndApplyColorConfig(true);
		ServerCursorReference cursor = Cursor();
		if (cursor.IsSet())
			SetCursor(cursor.Get());

		if (LockParallelAccess()) {
			BAutolock _(fFloatingOverlaysLock);
			if (fRotation != 0 && fBackBuffer.IsSet()) {
				_PresentRotatedFrame(fBackBuffer->Bounds(), false);
			} else if (fFrontBuffer.InitCheck() == B_OK) {
				_PresentWithOptionalCursor(0, 0, fFrontBuffer.Width(),
					fFrontBuffer.Height(), false);
			}
			UnlockParallelAccess();
		}
	}

	return B_OK;
}


uint32
VenusHWInterface::DPMSMode()
{
	return fDPMSState;
}


uint32
VenusHWInterface::DPMSCapabilities()
{
	uint32 caps = B_DPMS_ON | B_DPMS_STAND_BY | B_DPMS_SUSPEND | B_DPMS_OFF;
	BAutolock locker(fConfigLock);
	if (fOutputIndex == 0 && fKmsConfig.output_count > 1)
		caps |= B_DPMS_REDUCED_ON;
	return caps;
}


status_t
VenusHWInterface::SetBrightness(float brightness)
{
	if (brightness < 0.0f)
		brightness = 0.0f;
	if (brightness > 1.0f)
		brightness = 1.0f;
	fBrightness = brightness;

	AutoReadLocker clientRead(fClientLock);
	if (fClient != NULL && !_IsClientDead()) {
		struct venus_cmd_kms_set_mode cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.output_id = fOutputIndex;
		cmd.vrr_enable = 0xFFFFFFFFU;
		cmd.brightness_milli = 1U + (uint32_t)(brightness * 1000.0f + 0.5f);
		if (cmd.brightness_milli > 1001U)
			cmd.brightness_milli = 1001U;
		if (venus_client_kms_set_mode(fClient, &cmd) == VENUS_ERR_PIPE)
			_MarkClientDead();
	}
	return B_OK;
}


status_t
VenusHWInterface::GetBrightness(float* brightness)
{
	if (brightness == NULL)
		return B_BAD_VALUE;
	*brightness = fBrightness;
	return B_OK;
}


void
VenusHWInterface::SetCursor(ServerCursor* cursor)
{
	bool cursorUploaded = false;
	{
		AutoReadLocker clientRead(fClientLock);
		if (fRotation == 0 && fClient != NULL && !_IsClientDead()
			&& cursor != NULL && fCursorBlob.host_ptr != NULL
			&& cursor->Bits() != NULL) {
			uint32 w = (uint32)cursor->Width();
			uint32 h = (uint32)cursor->Height();
			if (w > 0 && h > 0 && w <= VENUS_KMS_MAX_CURSOR_DIM
				&& h <= VENUS_KMS_MAX_CURSOR_DIM) {
				uint8* dst = (uint8*)fCursorBlob.host_ptr;
				const uint8* src = (const uint8*)cursor->Bits();
				uint32 srcBpr = cursor->BytesPerRow();
				for (uint32 y = 0; y < h; y++)
					memcpy(dst + y * w * 4U, src + y * srcBpr, w * 4U);

				struct venus_cmd_kms_set_cursor cmd;
				memset(&cmd, 0, sizeof(cmd));
				cmd.output_id = fOutputIndex;
				cmd.visible = (IsCursorVisible() && fDragBitmap.Get() == NULL)
					? 1U : 0U;
				cmd.x = (int32)CursorPosition().x;
				cmd.y = (int32)CursorPosition().y;
				cmd.hot_x = (int32)cursor->GetHotSpot().x;
				cmd.hot_y = (int32)cursor->GetHotSpot().y;
				cmd.width = w;
				cmd.height = h;
				cmd.cursor_resource_id = fCursorBlob.resource_id;
				cmd.cursor_shm_offset = fCursorBlob.shm_offset;
				int rc = venus_client_kms_set_cursor(fClient, &cmd);
				if (rc == 0)
					cursorUploaded = true;
				else if (rc == VENUS_ERR_PIPE)
					_MarkClientDead();
			}
		}
	}

	fCursorUploaded = cursorUploaded;
	fHardwareCursorEnabled = (fRotation == 0) && cursorUploaded
		&& (fDragBitmap.Get() == NULL);
	HWInterface::SetCursor(cursor);
}


void
VenusHWInterface::SetCursorVisible(bool visible)
{
	HWInterface::SetCursorVisible(visible);
	AutoReadLocker clientRead(fClientLock);
	if (fClient == NULL || _IsClientDead() || !fHardwareCursorEnabled)
		return;
	struct venus_cmd_kms_set_cursor cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = fOutputIndex;
	cmd.visible = visible ? 1U : 0U;
	cmd.x = (int32)CursorPosition().x;
	cmd.y = (int32)CursorPosition().y;
	if (venus_client_kms_set_cursor(fClient, &cmd) == VENUS_ERR_PIPE)
		_MarkClientDead();
}


void
VenusHWInterface::MoveCursorTo(float x, float y)
{
	// Fast path: when KMS hardware cursor is active with no drag bitmap,
	// move the hardware cursor plane directly without triggering a 2D
	// desktop frame present on every pointer event.
	if (fRotation == 0 && !_IsClientDead()
		&& fHardwareCursorEnabled && fDragBitmap.Get() == NULL) {
		if (!LockParallelAccess())
			return;
		bool moved = false;
		bool needUnhide = false;
		bool visible = false;
		if (fFloatingOverlaysLock.Lock()) {
			BPoint p(x, y);
			if (p != fCursorLocation) {
				if (fCursorObscured) {
					fCursorObscured = false;
					fCursorVisible = true;
					needUnhide = true;
				}
				fCursorLocation = p;
				visible = fCursorVisible;
				moved = true;
			}
			fFloatingOverlaysLock.Unlock();
		}
		UnlockParallelAccess();

		if (moved || needUnhide) {
			AutoReadLocker clientRead(fClientLock);
			if (fClient != NULL && !_IsClientDead()) {
				struct venus_cmd_kms_set_cursor cmd;
				memset(&cmd, 0, sizeof(cmd));
				cmd.output_id = fOutputIndex;
				cmd.visible = visible ? 1U : 0U;
				cmd.x = (int32)x;
				cmd.y = (int32)y;
				if (venus_client_kms_set_cursor(fClient, &cmd) == VENUS_ERR_PIPE)
					_MarkClientDead();
			}
		}
		return;
	}

	HWInterface::MoveCursorTo(x, y);
}


void
VenusHWInterface::SetDragBitmap(const ServerBitmap* bitmap,
	const BPoint& offsetFromCursor)
{
	{
		AutoReadLocker clientRead(fClientLock);
		if (fRotation == 0 && fClient != NULL && !_IsClientDead()
			&& fCursorUploaded) {
			bool enableHwCursor = (bitmap == NULL);
			fHardwareCursorEnabled = enableHwCursor;
			struct venus_cmd_kms_set_cursor cmd;
			memset(&cmd, 0, sizeof(cmd));
			cmd.output_id = fOutputIndex;
			cmd.visible = (enableHwCursor && IsCursorVisible()) ? 1U : 0U;
			cmd.x = (int32)CursorPosition().x;
			cmd.y = (int32)CursorPosition().y;
			if (venus_client_kms_set_cursor(fClient, &cmd) == VENUS_ERR_PIPE)
				_MarkClientDead();
		}
	}
	HWInterface::SetDragBitmap(bitmap, offsetFromCursor);
}


void
VenusHWInterface::_DrawCursor(IntRect area) const
{
	if (fRotation != 0 && fBackBuffer.IsSet()) {
		HWInterface::_DrawCursor(area);
		IntRect clipped = area & IntRect(0, 0,
			(int32)fBackBuffer->Width() - 1,
			(int32)fBackBuffer->Height() - 1);
		if (clipped.IsValid()) {
			const_cast<VenusHWInterface*>(this)->_PresentRotatedFrame(
				BRect(clipped.left, clipped.top, clipped.right, clipped.bottom),
				false);
		}
		return;
	}
	// Hardware cursor is scanned out on the KMS cursor plane; software cursor
	// and drag bitmaps are temporarily alpha-blended and restored inside
	// _PresentWithOptionalCursor() so the BAR2 SHM back buffer stays clean.
}


RenderingBuffer*
VenusHWInterface::FrontBuffer() const
{
	return const_cast<VenusBuffer*>(&fFrontBuffer);
}


RenderingBuffer*
VenusHWInterface::BackBuffer() const
{
	if (fBackBuffer.IsSet())
		return fBackBuffer.Get();
	if (fFrontBuffer.InitCheck() != B_OK)
		return NULL;
	return const_cast<VenusBuffer*>(&fFrontBuffer);
}


bool
VenusHWInterface::IsDoubleBuffered() const
{
	// The BAR2 SHM surface acts as the CPU compositing back buffer while the
	// Linux GPU microVM scans out from its VRAM VkImage front buffer (or the
	// rotated MallocBuffer when fRotation != 0).
	return fBackBuffer.IsSet() || fFrontBuffer.InitCheck() == B_OK;
}


void
VenusHWInterface::SetPageFlipping(bool enable)
{
	fPageFlipping = enable;
}


bool
VenusHWInterface::SupportsHardware3DOverlays() const
{
	AutoReadLocker clientRead(fClientLock);
	BAutolock locker(fConfigLock);
	return fRotation == 0 && !_IsClientDead() && fClient != NULL
		&& fKmsConfig.vram_composite_active != 0;
}


void
VenusHWInterface::SyncHardware3DOverlays(const HardwareOverlay3D* overlays,
	uint32 count)
{
	BAutolock locker(fOverlayLock);
	memset(fOverlayActive, 0, sizeof(fOverlayActive));
	memset(fOverlays, 0, sizeof(fOverlays));

	if (overlays == NULL)
		return;
	if (count > VENUS_KMS_MAX_OVERLAYS)
		count = VENUS_KMS_MAX_OVERLAYS;

	for (uint32 i = 0; i < count; i++) {
		if (overlays[i].imageId == 0 || overlays[i].dstW == 0
			|| overlays[i].dstH == 0) {
			continue;
		}
		struct venus_kms_overlay_rect& dst = fOverlays[i];
		dst.vk_image_id = overlays[i].imageId;
		if ((overlays[i].flags & VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN) != 0)
			dst.flags = overlays[i].flags;
		else
			dst.flags = VENUS_KMS_OVERLAY_SRC_VRAM_VK | overlays[i].flags;
		dst.dst_x = overlays[i].dstX;
		dst.dst_y = overlays[i].dstY;
		dst.dst_w = overlays[i].dstW;
		dst.dst_h = overlays[i].dstH;
		dst.src_w = overlays[i].srcW;
		dst.src_h = overlays[i].srcH;
		dst.z_order = overlays[i].zOrder;
		fOverlayActive[i] = true;
	}
}


status_t
VenusHWInterface::Set3DOverlay(uint32 slot,
	const struct venus_kms_overlay_rect& rect)
{
	if (slot >= VENUS_KMS_MAX_OVERLAYS)
		return B_BAD_VALUE;
	BAutolock locker(fOverlayLock);
	fOverlays[slot] = rect;
	fOverlayActive[slot] = true;
	return B_OK;
}


void
VenusHWInterface::Clear3DOverlay(uint32 slot)
{
	if (slot >= VENUS_KMS_MAX_OVERLAYS)
		return;
	BAutolock locker(fOverlayLock);
	fOverlayActive[slot] = false;
	memset(&fOverlays[slot], 0, sizeof(fOverlays[slot]));
}


void
VenusHWInterface::_NotifyObserversRegion(const BRegion& region)
{
	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++)
		_ScreenChanged(region.RectAt(i));
}


status_t
VenusHWInterface::_PresentDirtyRect(int32 x, int32 y, uint32 w, uint32 h,
	bool vsync)
{
	AutoReadLocker clientRead(fClientLock);
	if (fClient == NULL || fFrontBuffer.InitCheck() != B_OK)
		return B_NO_INIT;
	if (_IsClientDead())
		return B_OK;
	if (fDPMSState == B_DPMS_OFF || fDPMSState == B_DPMS_SUSPEND
		|| fDPMSState == B_DPMS_STAND_BY) {
		return B_OK;
	}

	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;
	if ((uint32)x >= fFrontBuffer.Width() || (uint32)y >= fFrontBuffer.Height())
		return B_OK;
	if (w == 0 || w > fFrontBuffer.Width() - (uint32)x)
		w = fFrontBuffer.Width() - (uint32)x;
	if (h == 0 || h > fFrontBuffer.Height() - (uint32)y)
		h = fFrontBuffer.Height() - (uint32)y;

	struct venus_cmd_kms_present_frame cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = fOutputIndex;
	cmd.flags = vsync ? VENUS_KMS_PRESENT_VSYNC : 0U;
	cmd.desktop_resource_id = fDesktopBlob.resource_id;
	cmd.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	cmd.desktop_shm_offset = fDesktopBlob.shm_offset;
	cmd.desktop_width = fFrontBuffer.Width();
	cmd.desktop_height = fFrontBuffer.Height();
	cmd.desktop_stride = fFrontBuffer.BytesPerRow();
	cmd.dirty_x = (uint32)x;
	cmd.dirty_y = (uint32)y;
	cmd.dirty_w = w;
	cmd.dirty_h = h;
	cmd.frame_seq = ++fFrameSeq;

	{
		BAutolock locker(fOverlayLock);
		uint32 n = 0;
		for (uint32 i = 0; i < VENUS_KMS_MAX_OVERLAYS; i++) {
			if (fOverlayActive[i])
				cmd.overlays[n++] = fOverlays[i];
		}
		cmd.overlay_count = n;
	}

	struct venus_rsp_kms_present_frame rsp;
	memset(&rsp, 0, sizeof(rsp));
	int rc = venus_client_kms_present_frame(fClient, &cmd, &rsp);
	if (rc == VENUS_ERR_PIPE) {
		_MarkClientDead();
		return B_OK;
	}
	if (rc == 0) {
		int32 paced = ((cmd.flags & VENUS_KMS_PRESENT_VSYNC) != 0
			&& rsp.drm_flipped != 0 && rsp.used_vram_gpu != 0) ? 1 : 0;
		atomic_set(&fPresentPaced, paced);
	}
	fLastPresentTime = system_time();
	return (rc == 0) ? B_OK : B_ERROR;
}


status_t
VenusHWInterface::_PresentWithOptionalCursor(int32 x, int32 y, uint32 w,
	uint32 h, bool vsync)
{
	// Fast path: hardware cursor active or cursor hidden -> direct zero-copy
	// present from BAR2 SHM.
	if (fHardwareCursorEnabled || !fCursorVisible
		|| !fCursorAndDragBitmap.IsSet()
		|| fCursorAndDragBitmap->Bits() == NULL
		|| fFrontBuffer.Bits() == NULL) {
		return _PresentDirtyRect(x, y, w, h, vsync);
	}

	// Software cursor / drag bitmap fallback: temporarily blend onto the BAR2
	// SHM surface, present, and restore the saved pixels so Compositor's back
	// buffer never retains baked-in cursor pixels.
	IntRect cf = _CursorFrame();
	IntRect clip = fFrontBuffer.Bounds() & cf;
	if (!clip.IsValid())
		return _PresentDirtyRect(x, y, w, h, vsync);

	int32 cw = clip.right - clip.left + 1;
	int32 ch = clip.bottom - clip.top + 1;
	uint8* backup = new(std::nothrow) uint8[(size_t)cw * (size_t)ch * 4U];
	if (backup == NULL)
		return _PresentDirtyRect(x, y, w, h, vsync);

	uint32 fbBpr = fFrontBuffer.BytesPerRow();
	uint8* fbBase = (uint8*)fFrontBuffer.Bits()
		+ (size_t)clip.top * fbBpr + (size_t)clip.left * 4U;
	uint32 crsBpr = fCursorAndDragBitmap->BytesPerRow();
	const uint8* crsBase = (const uint8*)fCursorAndDragBitmap->Bits()
		+ (size_t)(clip.top - cf.top) * crsBpr
		+ (size_t)(clip.left - cf.left) * 4U;

	for (int32 row = 0; row < ch; row++) {
		uint8* dst = fbBase + (size_t)row * fbBpr;
		const uint8* crs = crsBase + (size_t)row * crsBpr;
		uint8* save = backup + (size_t)row * (size_t)cw * 4U;
		memcpy(save, dst, (size_t)cw * 4U);
		for (int32 col = 0; col < cw; col++) {
			int invAlpha = 255 - crs[3];
			dst[0] = (uint8)(((int)(dst[0] * invAlpha + 255) >> 8) + crs[0]);
			dst[1] = (uint8)(((int)(dst[1] * invAlpha + 255) >> 8) + crs[1]);
			dst[2] = (uint8)(((int)(dst[2] * invAlpha + 255) >> 8) + crs[2]);
			dst[3] = 255;
			dst += 4;
			crs += 4;
		}
	}

	// Ensure the submitted dirty rectangle covers the blended cursor/drag icon.
	int32 x1 = x + (int32)w - 1;
	int32 y1 = y + (int32)h - 1;
	if (clip.left < x)
		x = clip.left;
	if (clip.top < y)
		y = clip.top;
	if (clip.right > x1)
		x1 = clip.right;
	if (clip.bottom > y1)
		y1 = clip.bottom;

	status_t status = _PresentDirtyRect(x, y, (uint32)(x1 - x + 1),
		(uint32)(y1 - y + 1), vsync);

	for (int32 row = 0; row < ch; row++) {
		memcpy(fbBase + (size_t)row * fbBpr,
			backup + (size_t)row * (size_t)cw * 4U, (size_t)cw * 4U);
	}
	delete[] backup;
	return status;
}


status_t
VenusHWInterface::_PresentRotatedFrame(const BRect& frame, bool vsync)
{
	if (!fBackBuffer.IsSet() || fFrontBuffer.InitCheck() != B_OK)
		return B_NO_INIT;

	BRect clipped = frame & fBackBuffer->Bounds();
	if (!clipped.IsValid())
		return B_OK;

	int32 left = (int32)clipped.left;
	int32 top = (int32)clipped.top;
	int32 right = (int32)clipped.right;
	int32 bottom = (int32)clipped.bottom;
	rotate_rect(fRotation, (int32)fFrontBuffer.Width(),
		(int32)fFrontBuffer.Height(), left, top, right, bottom);
	if (left > right || top > bottom)
		return B_OK;

	return _PresentDirtyRect(left, top, (uint32)(right - left + 1),
		(uint32)(bottom - top + 1), vsync);
}


status_t
VenusHWInterface::PresentRegion(const BRegion& region)
{
	BAutolock _(fFloatingOverlaysLock);
	BRegion update(region);
	_TakeCursorDamage(update);
	if (update.CountRects() == 0)
		return B_OK;

	_NotifyObserversRegion(update);

	if (fRotation != 0 && fBackBuffer.IsSet()) {
		for (int32 i = 0; i < update.CountRects(); i++)
			HWInterface::CopyBackToFront(update.RectAt(i));
		return _PresentRotatedFrame(update.Frame(), fPageFlipping);
	}

	BRect bounds = update.Frame();
	if (!bounds.IsValid())
		return B_OK;

	return _PresentWithOptionalCursor((int32)bounds.left, (int32)bounds.top,
		(uint32)(bounds.IntegerWidth() + 1),
		(uint32)(bounds.IntegerHeight() + 1), fPageFlipping);
}


status_t
VenusHWInterface::InvalidateRegion(const BRegion& region)
{
	if (region.CountRects() == 0)
		return B_OK;

	_NotifyObserversRegion(region);

	BAutolock _(fFloatingOverlaysLock);
	if (fRotation != 0 && fBackBuffer.IsSet()) {
		for (int32 i = 0; i < region.CountRects(); i++)
			HWInterface::CopyBackToFront(region.RectAt(i));
		return _PresentRotatedFrame(region.Frame(), false);
	}

	BRect bounds = region.Frame();
	if (!bounds.IsValid())
		return B_OK;

	return _PresentWithOptionalCursor((int32)bounds.left, (int32)bounds.top,
		(uint32)(bounds.IntegerWidth() + 1),
		(uint32)(bounds.IntegerHeight() + 1), false);
}


status_t
VenusHWInterface::Invalidate(const BRect& frame)
{
	if (!frame.IsValid())
		return B_OK;

	_ScreenChanged(frame);
	BAutolock _(fFloatingOverlaysLock);
	if (fRotation != 0 && fBackBuffer.IsSet()) {
		HWInterface::CopyBackToFront(frame);
		return _PresentRotatedFrame(frame, false);
	}

	return _PresentWithOptionalCursor((int32)frame.left, (int32)frame.top,
		(uint32)(frame.IntegerWidth() + 1),
		(uint32)(frame.IntegerHeight() + 1), false);
}


status_t
VenusHWInterface::CopyBackToFront(const BRect& frame)
{
	if (!frame.IsValid())
		return B_OK;

	BAutolock _(fFloatingOverlaysLock);
	if (fRotation != 0 && fBackBuffer.IsSet()) {
		HWInterface::CopyBackToFront(frame);
		return _PresentRotatedFrame(frame, false);
	}

	return _PresentWithOptionalCursor((int32)frame.left, (int32)frame.top,
		(uint32)(frame.IntegerWidth() + 1),
		(uint32)(frame.IntegerHeight() + 1), false);
}
