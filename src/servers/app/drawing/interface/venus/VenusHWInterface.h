/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Mode-B Single-GPU Zero-Copy KMS HWInterface for RenkuOS app_server.
 * Renders the 2D desktop into a BAR2 shared-memory surface (clone_area)
 * and submits dirty rectangles + VRAM-resident 3D swapchain overlays to
 * the Linux GPU microVM for zero-readback GPU compositing & KMS scanout.
 */
#ifndef VENUS_HW_INTERFACE_H
#define VENUS_HW_INTERFACE_H


#include "HWInterface.h"
#include "MallocBuffer.h"
#include "VenusBuffer.h"

#include <AutoDeleter.h>
#include <Locker.h>

#include <graphics/venus/venus_client.h>


class VenusHWInterface : public HWInterface {
public:
								VenusHWInterface(uint32 outputIndex = 0);
	virtual						~VenusHWInterface();

	static	bool				IsDisabledBySafeMode();

	virtual	status_t			Initialize();
	virtual	status_t			Shutdown();

	virtual	status_t			SetMode(const display_mode& mode);
	virtual	void				GetMode(display_mode* mode);
	virtual	status_t			GetPreferredMode(display_mode* mode);
	virtual	status_t			SetRotation(int32 degrees);

	virtual	status_t			GetDeviceInfo(accelerant_device_info* info);
	virtual	status_t			GetMonitorInfo(monitor_info* info);
	virtual	status_t			GetModeList(display_mode** _modeList,
									uint32* _count);
	virtual	status_t			GetPixelClockLimits(display_mode* mode,
									uint32* _low, uint32* _high);
	virtual	status_t			GetTimingConstraints(
									display_timing_constraints* constraints);
	virtual	status_t			ProposeMode(display_mode* candidate,
									const display_mode* low,
									const display_mode* high);

	virtual	sem_id				RetraceSemaphore();
	virtual	status_t			WaitForRetrace(
									bigtime_t timeout = B_INFINITE_TIMEOUT);

	virtual	status_t			SetDPMSMode(uint32 state);
	virtual	uint32				DPMSMode();
	virtual	uint32				DPMSCapabilities();

	virtual	status_t			SetBrightness(float brightness);
	virtual	status_t			GetBrightness(float* brightness);

	// Hardware cursor forwarding
	virtual	void				SetCursor(ServerCursor* cursor);
	virtual	void				SetCursorVisible(bool visible);
	virtual	void				MoveCursorTo(float x, float y);
	virtual	void				SetDragBitmap(const ServerBitmap* bitmap,
									const BPoint& offsetFromCursor);

	// Framebuffer access (2D desktop BAR2 SHM back buffer -> GPU VRAM scanout)
	virtual	RenderingBuffer*	FrontBuffer() const;
	virtual	RenderingBuffer*	BackBuffer() const;
	virtual	bool				IsDoubleBuffered() const;

	virtual	status_t			InvalidateRegion(const BRegion& region);
	virtual	status_t			Invalidate(const BRect& frame);
	virtual	status_t			CopyBackToFront(const BRect& frame);
	virtual	status_t			PresentRegion(const BRegion& region);
	virtual	void				SetPageFlipping(bool enable);

	// Mode-B zero-readback 3D VRAM swapchain overlay registration
	virtual	bool				SupportsHardware3DOverlays() const;
	virtual	void				SyncHardware3DOverlays(
									const HardwareOverlay3D* overlays,
									uint32 count);
			status_t			Set3DOverlay(uint32 slot,
									const struct venus_kms_overlay_rect& rect);
			void				Clear3DOverlay(uint32 slot);

protected:
	virtual	void				_DrawCursor(IntRect area) const;

private:
			status_t			_AllocateDesktopSurface(uint32 width,
									uint32 height);
			void				_FreeDesktopSurface();
			status_t			_UpdateBackBuffer();
			status_t			_PresentRotatedFrame(const BRect& frame,
									bool vsync);
			status_t			_PresentDirtyRect(int32 x, int32 y,
									uint32 w, uint32 h, bool vsync);
			status_t			_PresentWithOptionalCursor(int32 x, int32 y,
									uint32 w, uint32 h, bool vsync);
			void				_NotifyObserversRegion(const BRegion& region);
			void				_UpdateRefreshInterval(uint32 refreshMhz);
			void				_StartHotplugWatcher();
			void				_StopHotplugWatcher();
	static	status_t			_HotplugWatcherEntry(void* data);
			status_t			_HotplugWatcher();
			bool				_RecoverConnection(uint64_t& lastSeq);
			void				_LoadAndApplyColorConfig(bool force);
	static	void				_KmsModeToDisplayMode(
									const struct venus_kms_mode& kms,
									display_mode& out);

private:
			uint32				fOutputIndex;
			char				fSocketPath[256];
			// Lock order: HWInterface -> fFloatingOverlaysLock -> fClientLock
			// -> fConfigLock / fOverlayLock. Only _HotplugWatcher() (joined by
			// Shutdown() before teardown) swaps fClient while active.
			struct venus_client* fClient;
			mutable MultiLocker	fClientLock;
			uint32_t			fContextId;
			struct venus_rsp_kms_get_config fKmsConfig;
			struct venus_blob	fDesktopBlob;
			struct venus_blob	fCursorBlob;
			VenusBuffer			fFrontBuffer;
			ObjectDeleter<MallocBuffer> fBackBuffer;
			display_mode		fDisplayMode;
			uint32				fDPMSState;
			float				fBrightness;
			uint64_t			fFrameSeq;
			bool				fPageFlipping;
			int32				fPresentPaced;
			bool				fCursorUploaded;
			int32				fClientDead;
			bigtime_t			fRefreshIntervalUs;
			bigtime_t			fLastPresentTime;
			mutable BLocker		fConfigLock;
			BLocker				fOverlayLock;
			thread_id			fHotplugThread;
			int32				fStopHotplugWatcher;
			int32				fHotplugPending;
			bool				fColorConfPresent;
			time_t				fColorConfMtime;
			off_t				fColorConfSize;

	inline	bool				_IsClientDead() const
								{
									return __atomic_load_n(&fClientDead,
										__ATOMIC_ACQUIRE) != 0;
								}
	inline	void				_MarkClientDead()
								{
									__atomic_store_n(&fClientDead, 1,
										__ATOMIC_RELEASE);
								}
			bool				fOverlayActive[VENUS_KMS_MAX_OVERLAYS];
			struct venus_kms_overlay_rect fOverlays[VENUS_KMS_MAX_OVERLAYS];
};


#endif // VENUS_HW_INTERFACE_H
