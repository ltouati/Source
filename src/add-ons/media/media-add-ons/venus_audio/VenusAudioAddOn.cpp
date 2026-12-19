/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "VenusAudioAddOn.h"

#include <Autolock.h>
#include <OS.h>

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <graphics/venus/venus_client.h>

#include "VenusAudioNode.h"


extern "C" _EXPORT BMediaAddOn*
make_media_addon(image_id image)
{
	return new (std::nothrow) VenusAudioAddOn(image);
}


VenusAudioAddOn::VenusAudioAddOn(image_id image)
	:
	BMediaAddOn(image),
	fLock("venus_audio addon"),
	fInitStatus(B_OK),
	fLastProbeTime(0),
	fDeviceCount(0)
{
	memset(fDevices, 0, sizeof(fDevices));
	memset(fFlavorNames, 0, sizeof(fFlavorNames));
	for (uint32 i = 0; i < VENUS_AUDIO_MAX_DEVICES; i++) {
		fFormats[i] = media_format();
		fFlavors[i].name = NULL;
		fFlavors[i].info = NULL;
		fFlavors[i].kinds = 0;
		fFlavors[i].flavor_flags = 0;
		fFlavors[i].internal_id = 0;
		fFlavors[i].possible_count = 0;
		fFlavors[i].in_format_count = 0;
		fFlavors[i].in_format_flags = 0;
		fFlavors[i].in_formats = NULL;
		fFlavors[i].out_format_count = 0;
		fFlavors[i].out_format_flags = 0;
		fFlavors[i].out_formats = NULL;
	}

	const char* envSock = getenv("VENUS_SOCKET");
	if (envSock != NULL && envSock[0] != '\0')
		strlcpy(fSocketPath, envSock, sizeof(fSocketPath));
	else
		strlcpy(fSocketPath, VENUS_CTRL_DEFAULT_SOCKET, sizeof(fSocketPath));

	BAutolock locker(fLock);
	_ProbeDevicesLocked();
}


VenusAudioAddOn::~VenusAudioAddOn()
{
}


const char*
VenusAudioAddOn::SocketPath() const
{
	return fSocketPath;
}


void
VenusAudioAddOn::_ProbeDevicesLocked()
{
	bigtime_t now = system_time();
	if (fLastProbeTime != 0 && (now - fLastProbeTime) < 2000000LL)
		return;
	fLastProbeTime = now;

	struct venus_client* client = NULL;
	int rc = venus_client_connect(fSocketPath, "venus_audio_probe", &client);
	if (rc != VENUS_OK || client == NULL)
		return;

	struct venus_rsp_audio_query query;
	memset(&query, 0, sizeof(query));
	rc = venus_client_audio_query(client, &query);
	venus_client_disconnect(client);

	if (rc != VENUS_OK)
		return;

	uint32 count = query.device_count;
	if (count > VENUS_AUDIO_MAX_DEVICES)
		count = VENUS_AUDIO_MAX_DEVICES;

	fDeviceCount = count;
	for (uint32 i = 0; i < count; i++) {
		fDevices[i] = query.devices[i];
		fDevices[i].name[sizeof(fDevices[i].name) - 1] = '\0';
		_BuildFlavorLocked(i);
	}
}


void
VenusAudioAddOn::_BuildFlavorLocked(uint32 index)
{
	char devName[48];
	strlcpy(devName, fDevices[index].name, sizeof(devName));
	if (devName[0] != '\0') {
		snprintf(fFlavorNames[index], sizeof(fFlavorNames[index]),
			"Venus %s", devName);
	} else {
		snprintf(fFlavorNames[index], sizeof(fFlavorNames[index]),
			"Venus HDMI/DP Audio %" B_PRIu32, index);
	}

	media_format& fmt = fFormats[index];
	fmt = media_format();
	fmt.type = B_MEDIA_RAW_AUDIO;
	fmt.u.raw_audio = media_raw_audio_format::wildcard;
	fmt.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;

	flavor_info& info = fFlavors[index];
	info.name = fFlavorNames[index];
	info.info = const_cast<char*>(
		"RenkuOS Reverse Venus HDMI/DisplayPort digital audio output");
	info.kinds = B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT | B_CONTROLLABLE;
	info.flavor_flags = 0;
	info.internal_id = (int32)index;
	info.possible_count = 1;
	info.in_format_count = 1;
	info.in_format_flags = 0;
	info.in_formats = &fFormats[index];
	info.out_format_count = 0;
	info.out_format_flags = 0;
	info.out_formats = NULL;
}


status_t
VenusAudioAddOn::InitCheck(const char** _failureText)
{
	if (_failureText != NULL)
		*_failureText = NULL;
	return fInitStatus;
}


int32
VenusAudioAddOn::CountFlavors()
{
	BAutolock locker(fLock);
	if (fDeviceCount == 0)
		_ProbeDevicesLocked();
	return (int32)fDeviceCount;
}


status_t
VenusAudioAddOn::GetFlavorAt(int32 index, const flavor_info** _info)
{
	if (_info == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fLock);
	if (index < 0 || (uint32)index >= fDeviceCount)
		return B_BAD_INDEX;

	*_info = &fFlavors[index];
	return B_OK;
}


BMediaNode*
VenusAudioAddOn::InstantiateNodeFor(const flavor_info* info, BMessage* config,
	status_t* _error)
{
	if (info == NULL) {
		if (_error != NULL)
			*_error = B_BAD_VALUE;
		return NULL;
	}

	BAutolock locker(fLock);
	int32 id = info->internal_id;
	if (id < 0 || (uint32)id >= fDeviceCount) {
		if (_error != NULL)
			*_error = B_BAD_INDEX;
		return NULL;
	}

	char name[64];
	strlcpy(name, fFlavorNames[id], sizeof(name));
	uint32 deviceId = fDevices[id].device_id;
	uint32 maxChannels = fDevices[id].max_channels;
	uint32 ratesMask = fDevices[id].rates_mask;
	locker.Unlock();

	VenusAudioNode* node = new (std::nothrow) VenusAudioNode(this, name, id,
		deviceId, maxChannels, ratesMask, config);
	if (node == NULL) {
		if (_error != NULL)
			*_error = B_NO_MEMORY;
		return NULL;
	}

	status_t err = node->InitCheck();
	if (_error != NULL)
		*_error = err;
	if (err != B_OK) {
		delete node;
		return NULL;
	}

	return node;
}


status_t
VenusAudioAddOn::GetConfigurationFor(BMediaNode* node, BMessage* message)
{
	VenusAudioNode* audioNode = dynamic_cast<VenusAudioNode*>(node);
	if (audioNode == NULL || message == NULL)
		return B_BAD_TYPE;
	return audioNode->GetConfigurationFor(message);
}


bool
VenusAudioAddOn::WantsAutoStart()
{
	return false;
}


status_t
VenusAudioAddOn::AutoStart(int count, BMediaNode** _node, int32* _internalID,
	bool* _hasMore)
{
	if (_hasMore != NULL)
		*_hasMore = false;
	return B_ERROR;
}
