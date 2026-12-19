/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _VENUS_AUDIO_ADDON_H_
#define _VENUS_AUDIO_ADDON_H_


#include <Locker.h>
#include <MediaAddOn.h>
#include <MediaDefs.h>

#include <graphics/venus/venus_kms_wire.h>


class VenusAudioAddOn : public BMediaAddOn {
public:
								VenusAudioAddOn(image_id image);
	virtual						~VenusAudioAddOn();

	virtual	status_t			InitCheck(const char** _failureText);
	virtual	int32				CountFlavors();
	virtual	status_t			GetFlavorAt(int32 index,
									const flavor_info** _info);
	virtual	BMediaNode*			InstantiateNodeFor(const flavor_info* info,
									BMessage* config, status_t* _error);
	virtual	status_t			GetConfigurationFor(BMediaNode* node,
									BMessage* message);
	virtual	bool				WantsAutoStart();
	virtual	status_t			AutoStart(int count, BMediaNode** _node,
									int32* _internalID, bool* _hasMore);

			const char*			SocketPath() const;

private:
			void				_ProbeDevicesLocked();
			void				_BuildFlavorLocked(uint32 index);

	mutable	BLocker				fLock;
			status_t			fInitStatus;
			bigtime_t			fLastProbeTime;
			char				fSocketPath[128];
			uint32				fDeviceCount;
			struct venus_audio_device_info fDevices[VENUS_AUDIO_MAX_DEVICES];
			char				fFlavorNames[VENUS_AUDIO_MAX_DEVICES][64];
			flavor_info			fFlavors[VENUS_AUDIO_MAX_DEVICES];
			media_format		fFormats[VENUS_AUDIO_MAX_DEVICES];
};


#endif /* _VENUS_AUDIO_ADDON_H_ */
