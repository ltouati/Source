/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "VenusAudioNode.h"

#include <Autolock.h>
#include <Buffer.h>
#include <Message.h>
#include <ParameterWeb.h>
#include <TimeSource.h>

#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include "VenusAudioAddOn.h"


static const float kMinGainDb = -60.0f;
static const float kMaxGainDb = 0.0f;
static const bigtime_t kDefaultLatencyUs = 20000LL;


VenusAudioNode::VenusAudioNode(VenusAudioAddOn* addOn, const char* name,
	int32 internalID, uint32 deviceID, uint32 maxChannels, uint32 ratesMask,
	BMessage* config)
	:
	BMediaNode(name),
	BBufferConsumer(B_MEDIA_RAW_AUDIO),
	BControllable(),
	BMediaEventLooper(),
	fAddOn(addOn),
	fInternalID(internalID),
	fDeviceID(deviceID),
	fMaxChannels(maxChannels >= 2 ? maxChannels : 2),
	fRatesMask(ratesMask != 0 ? ratesMask : VENUS_AUDIO_RATE_48000),
	fInitStatus(B_OK),
	fLock("venus_audio node"),
	fConnected(false),
	fProducerDataStatus(B_DATA_AVAILABLE),
	fMute(0),
	fGainDb(0.0f),
	fMuteChangeTime(0),
	fGainChangeTime(0),
	fClient(NULL),
	fStreamID(0),
	fStreamRate(48000),
	fStreamChannels(2),
	fStreamFormat(VENUS_AUDIO_FMT_F32_LE),
	fBytesPerSample(4),
	fLatency(kDefaultLatencyUs)
{
	AddNodeKind(B_PHYSICAL_OUTPUT);

	fPreferredFormat = media_format();
	fPreferredFormat.type = B_MEDIA_RAW_AUDIO;
	fPreferredFormat.u.raw_audio.frame_rate = 48000.0f;
	fPreferredFormat.u.raw_audio.channel_count = 2;
	fPreferredFormat.u.raw_audio.format = media_raw_audio_format::B_AUDIO_FLOAT;
	fPreferredFormat.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;
	fPreferredFormat.u.raw_audio.buffer_size = 1024 * 2 * sizeof(float);

	fInput = media_input();
	fInput.format = fPreferredFormat;
	fInput.source = media_source::null;
	fInput.destination = media_destination::null;
	strlcpy(fInput.name, "HDMI/DP Audio In", sizeof(fInput.name));

	if (config != NULL) {
		int32 mute = 0;
		float gain = 0.0f;
		if (config->FindInt32("mute", &mute) == B_OK)
			fMute = (mute != 0) ? 1 : 0;
		if (config->FindFloat("gain_db", &gain) == B_OK) {
			if (gain < kMinGainDb)
				gain = kMinGainDb;
			else if (gain > kMaxGainDb)
				gain = kMaxGainDb;
			fGainDb = gain;
		}
	}
}


VenusAudioNode::~VenusAudioNode()
{
	BMediaEventLooper::Quit();

	BAutolock locker(fLock);
	_CloseStreamLocked(false);
}


status_t
VenusAudioNode::InitCheck() const
{
	return fInitStatus;
}


status_t
VenusAudioNode::GetConfigurationFor(BMessage* message)
{
	if (message == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fLock);
	message->MakeEmpty();
	message->AddInt32("mute", fMute);
	message->AddFloat("gain_db", fGainDb);
	return B_OK;
}


BMediaAddOn*
VenusAudioNode::AddOn(int32* _internalID) const
{
	if (_internalID != NULL)
		*_internalID = fInternalID;
	return fAddOn;
}


void
VenusAudioNode::NodeRegistered()
{
	{
		BAutolock locker(fLock);
		fInput.node = Node();
		fInput.destination.port = ControlPort();
		fInput.destination.id = 0;
		fInput.source = media_source::null;
		fInput.format = fPreferredFormat;
	}

	SetParameterWeb(_MakeParameterWeb());
	SetEventLatency(fLatency);
	SetPriority(B_REAL_TIME_PRIORITY);
	Run();
}


status_t
VenusAudioNode::HandleMessage(int32 message, const void* data, size_t size)
{
	if (BBufferConsumer::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	if (BControllable::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	if (BMediaEventLooper::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	if (BMediaNode::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	HandleBadMessage(message, data, size);
	return B_ERROR;
}


BParameterWeb*
VenusAudioNode::_MakeParameterWeb()
{
	BParameterWeb* web = new (std::nothrow) BParameterWeb();
	if (web == NULL)
		return NULL;

	BParameterGroup* main = web->MakeGroup("HDMI/DP Digital Audio");
	if (main == NULL)
		return web;

	BDiscreteParameter* mute = main->MakeDiscreteParameter(kParamMute,
		B_MEDIA_RAW_AUDIO, "Mute", B_MUTE);
	if (mute != NULL) {
		mute->AddItem(0, "Unmuted");
		mute->AddItem(1, "Muted");
	}

	main->MakeContinuousParameter(kParamGain, B_MEDIA_RAW_AUDIO,
		"Master Volume", B_GAIN, "dB", kMinGainDb, kMaxGainDb, 1.0f);

	return web;
}


bool
VenusAudioNode::_FormatToVenus(const media_raw_audio_format& raw,
	uint32* _rate, uint32* _channels, uint32* _venusFmt,
	uint32* _bytesPerSample) const
{
	if (!(raw.frame_rate >= 0.0f && raw.frame_rate <= 384000.0f))
		return false;
	uint32 rate = (uint32)(raw.frame_rate + 0.5f);
	if (rate == 0)
		rate = 48000U;
	uint32 rateBit = 0;
	switch (rate) {
		case 44100U:
			rateBit = VENUS_AUDIO_RATE_44100;
			break;
		case 48000U:
			rateBit = VENUS_AUDIO_RATE_48000;
			break;
		case 96000U:
			rateBit = VENUS_AUDIO_RATE_96000;
			break;
		case 192000U:
			rateBit = VENUS_AUDIO_RATE_192000;
			break;
		default:
			return false;
	}
	if ((fRatesMask & rateBit) == 0)
		return false;

	uint32 channels = raw.channel_count;
	if (channels == 0)
		channels = 2U;
	if ((channels != 2U && channels != 6U && channels != 8U)
		|| channels > fMaxChannels) {
		return false;
	}

	uint32 venusFmt = 0;
	uint32 bps = 0;
	switch (raw.format) {
		case 0:
		case media_raw_audio_format::B_AUDIO_FLOAT:
			venusFmt = VENUS_AUDIO_FMT_F32_LE;
			bps = 4U;
			break;
		case media_raw_audio_format::B_AUDIO_SHORT:
			venusFmt = VENUS_AUDIO_FMT_S16_LE;
			bps = 2U;
			break;
		case media_raw_audio_format::B_AUDIO_INT:
			venusFmt = VENUS_AUDIO_FMT_S32_LE;
			bps = 4U;
			break;
		default:
			return false;
	}

	if (raw.byte_order != 0 && raw.byte_order != B_MEDIA_HOST_ENDIAN)
		return false;

	if (_rate != NULL)
		*_rate = rate;
	if (_channels != NULL)
		*_channels = channels;
	if (_venusFmt != NULL)
		*_venusFmt = venusFmt;
	if (_bytesPerSample != NULL)
		*_bytesPerSample = bps;
	return true;
}


status_t
VenusAudioNode::AcceptFormat(const media_destination& dest,
	media_format* format)
{
	if (format == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fLock);
	if (dest != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	if (format->type == B_MEDIA_NO_TYPE)
		format->type = B_MEDIA_RAW_AUDIO;
	if (format->type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	media_raw_audio_format& raw = format->u.raw_audio;
	if (raw.frame_rate == media_raw_audio_format::wildcard.frame_rate)
		raw.frame_rate = 48000.0f;
	if (raw.channel_count == media_raw_audio_format::wildcard.channel_count)
		raw.channel_count = 2;
	if (raw.format == media_raw_audio_format::wildcard.format)
		raw.format = media_raw_audio_format::B_AUDIO_FLOAT;
	if (raw.byte_order == media_raw_audio_format::wildcard.byte_order)
		raw.byte_order = B_MEDIA_HOST_ENDIAN;

	uint32 rate = 0, channels = 0, vfmt = 0, bps = 0;
	if (!_FormatToVenus(raw, &rate, &channels, &vfmt, &bps))
		return B_MEDIA_BAD_FORMAT;

	raw.frame_rate = (float)rate;
	raw.channel_count = channels;
	if (raw.buffer_size == media_raw_audio_format::wildcard.buffer_size
		|| raw.buffer_size == 0) {
		raw.buffer_size = 1024U * channels * bps;
	}

	return B_OK;
}


status_t
VenusAudioNode::GetNextInput(int32* cookie, media_input* _input)
{
	if (cookie == NULL || _input == NULL)
		return B_BAD_VALUE;
	if (*cookie != 0)
		return B_BAD_INDEX;

	BAutolock locker(fLock);
	*_input = fInput;
	*cookie = 1;
	return B_OK;
}


void
VenusAudioNode::DisposeInputCookie(int32 cookie)
{
	(void)cookie;
}


void
VenusAudioNode::BufferReceived(BBuffer* buffer)
{
	if (buffer == NULL)
		return;

	if (RunState() != B_STARTED) {
		buffer->Recycle();
		return;
	}

	media_timed_event event(buffer->Header()->start_time,
		BTimedEventQueue::B_HANDLE_BUFFER, buffer,
		BTimedEventQueue::B_RECYCLE_BUFFER);
	if (EventQueue()->AddEvent(event) != B_OK)
		buffer->Recycle();
}


void
VenusAudioNode::ProducerDataStatus(const media_destination& forWhom,
	int32 status, bigtime_t atPerformanceTime)
{
	BAutolock locker(fLock);
	if (forWhom != fInput.destination)
		return;
	fProducerDataStatus = status;
	(void)atPerformanceTime;
}


status_t
VenusAudioNode::GetLatencyFor(const media_destination& forWhom,
	bigtime_t* _latency, media_node_id* _timesource)
{
	BAutolock locker(fLock);
	if (forWhom != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	if (_latency != NULL)
		*_latency = fLatency;
	if (_timesource != NULL)
		*_timesource = TimeSource()->ID();
	return B_OK;
}


status_t
VenusAudioNode::Connected(const media_source& producer,
	const media_destination& where, const media_format& withFormat,
	media_input* _input)
{
	BAutolock locker(fLock);
	if (where != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	if (fConnected)
		return B_MEDIA_ALREADY_CONNECTED;
	if (withFormat.type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	uint32 rate = 0, channels = 0, vfmt = 0, bps = 0;
	if (!_FormatToVenus(withFormat.u.raw_audio, &rate, &channels, &vfmt, &bps))
		return B_MEDIA_BAD_FORMAT;

	fInput.source = producer;
	fInput.format = withFormat;
	fStreamRate = rate;
	fStreamChannels = channels;
	fStreamFormat = vfmt;
	fBytesPerSample = bps;
	fConnected = true;

	if (_input != NULL)
		*_input = fInput;
	return B_OK;
}


void
VenusAudioNode::Disconnected(const media_source& producer,
	const media_destination& where)
{
	BAutolock locker(fLock);
	if (where != fInput.destination || fInput.source != producer)
		return;

	_CloseStreamLocked(false);
	fInput.source = media_source::null;
	fInput.format = fPreferredFormat;
	fConnected = false;
}


status_t
VenusAudioNode::FormatChanged(const media_source& producer,
	const media_destination& consumer, int32 changeTag,
	const media_format& format)
{
	(void)changeTag;

	BAutolock locker(fLock);
	if (consumer != fInput.destination || producer != fInput.source)
		return B_MEDIA_BAD_DESTINATION;
	if (format.type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	uint32 rate = 0, channels = 0, vfmt = 0, bps = 0;
	if (!_FormatToVenus(format.u.raw_audio, &rate, &channels, &vfmt, &bps))
		return B_MEDIA_BAD_FORMAT;

	bool wasOpen = (fStreamID != 0);
	if (wasOpen)
		_CloseStreamLocked(false);

	fInput.format = format;
	fStreamRate = rate;
	fStreamChannels = channels;
	fStreamFormat = vfmt;
	fBytesPerSample = bps;

	if (wasOpen)
		return _OpenStreamLocked();
	return B_OK;
}


status_t
VenusAudioNode::GetParameterValue(int32 id, bigtime_t* _lastChange,
	void* value, size_t* ioSize)
{
	if (value == NULL || ioSize == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fLock);
	switch (id) {
		case kParamMute:
			if (*ioSize < sizeof(int32))
				return B_NO_MEMORY;
			*(int32*)value = fMute;
			*ioSize = sizeof(int32);
			if (_lastChange != NULL)
				*_lastChange = fMuteChangeTime;
			return B_OK;

		case kParamGain:
			if (*ioSize < sizeof(float))
				return B_NO_MEMORY;
			*(float*)value = fGainDb;
			*ioSize = sizeof(float);
			if (_lastChange != NULL)
				*_lastChange = fGainChangeTime;
			return B_OK;

		default:
			return B_BAD_VALUE;
	}
}


void
VenusAudioNode::SetParameterValue(int32 id, bigtime_t when,
	const void* value, size_t size)
{
	if (value == NULL)
		return;

	BAutolock locker(fLock);
	switch (id) {
		case kParamMute:
			if (size >= sizeof(int32)) {
				fMute = (*(const int32*)value != 0) ? 1 : 0;
				fMuteChangeTime = when;
				BroadcastNewParameterValue(when, id, &fMute, sizeof(fMute));
			}
			break;

		case kParamGain:
			if (size >= sizeof(float)) {
				float db = *(const float*)value;
				if (!(db >= kMinGainDb && db <= kMaxGainDb)) {
					if (db < kMinGainDb)
						db = kMinGainDb;
					else if (db > kMaxGainDb)
						db = kMaxGainDb;
					else
						db = 0.0f;
				}
				fGainDb = db;
				fGainChangeTime = when;
				BroadcastNewParameterValue(when, id, &fGainDb, sizeof(fGainDb));
			}
			break;

		default:
			break;
	}
}


status_t
VenusAudioNode::_OpenStreamLocked()
{
	if (fStreamID != 0 && fClient != NULL)
		return B_OK;

	if (fClient == NULL) {
		const char* sockPath = (fAddOn != NULL)
			? fAddOn->SocketPath() : VENUS_CTRL_DEFAULT_SOCKET;
		int rc = venus_client_connect(sockPath, "venus_audio", &fClient);
		if (rc != VENUS_OK || fClient == NULL) {
			fClient = NULL;
			return B_IO_ERROR;
		}
	}

	struct venus_cmd_audio_open cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.device_id = fDeviceID;
	cmd.sample_rate = fStreamRate;
	cmd.channels = fStreamChannels;
	cmd.format = fStreamFormat;
	cmd.period_frames = 512U;

	struct venus_rsp_audio_open rsp;
	memset(&rsp, 0, sizeof(rsp));
	int rc = venus_client_audio_open(fClient, &cmd, &rsp);
	if (rc != VENUS_OK) {
		venus_client_disconnect(fClient);
		fClient = NULL;
		return B_BUSY;
	}

	fStreamID = rsp.stream_id;
	if (rsp.latency_us > 0)
		fLatency = (bigtime_t)rsp.latency_us;
	else
		fLatency = kDefaultLatencyUs;
	SetEventLatency(fLatency);
	return B_OK;
}


void
VenusAudioNode::_CloseStreamLocked(bool drain)
{
	if (fClient != NULL) {
		if (fStreamID != 0) {
			if (drain) {
				struct venus_cmd_audio_write wcmd;
				struct venus_rsp_audio_write wrsp;
				memset(&wcmd, 0, sizeof(wcmd));
				wcmd.stream_id = fStreamID;
				wcmd.flags = VENUS_AUDIO_WRITE_FLAG_DRAIN;
				(void)venus_client_audio_write(fClient, &wcmd, NULL, &wrsp);
			}
			(void)venus_client_audio_close(fClient, fStreamID);
			fStreamID = 0;
		}
		venus_client_disconnect(fClient);
		fClient = NULL;
	} else {
		fStreamID = 0;
	}
}


void
VenusAudioNode::_ApplyGainAndWriteLocked(const uint8* data, size_t bytes)
{
	uint32 frameBytes = fStreamChannels * fBytesPerSample;
	if (frameBytes == 0 || bytes < frameBytes)
		return;

	uint32 maxChunkBytes = (VENUS_AUDIO_MAX_WRITE_BYTES / frameBytes)
		* frameBytes;
	if (maxChunkBytes == 0)
		return;

	bool muted = (fMute != 0) || (fGainDb <= kMinGainDb);
	bool unity = (!muted && fGainDb >= -0.05f);
	float scale = muted ? 0.0f : (unity ? 1.0f : powf(10.0f, fGainDb / 20.0f));

	size_t offset = 0;
	while (offset + frameBytes <= bytes) {
		size_t chunkBytes = bytes - offset;
		if (chunkBytes > maxChunkBytes)
			chunkBytes = maxChunkBytes;
		chunkBytes = (chunkBytes / frameBytes) * frameBytes;
		uint32 frames = (uint32)(chunkBytes / frameBytes);

		const void* sendPtr = data + offset;
		if (muted) {
			memset(fScratchBuf, 0, chunkBytes);
			sendPtr = fScratchBuf;
		} else if (!unity) {
			uint32 samples = frames * fStreamChannels;
			if (fStreamFormat == VENUS_AUDIO_FMT_F32_LE) {
				float* dst = (float*)fScratchBuf;
				for (uint32 i = 0; i < samples; i++) {
					float s = 0.0f;
					memcpy(&s, data + offset + (size_t)i * sizeof(float),
						sizeof(float));
					s *= scale;
					if (s > 1.0f)
						s = 1.0f;
					else if (s < -1.0f)
						s = -1.0f;
					dst[i] = s;
				}
				sendPtr = fScratchBuf;
			} else if (fStreamFormat == VENUS_AUDIO_FMT_S16_LE) {
				int16* dst = (int16*)fScratchBuf;
				for (uint32 i = 0; i < samples; i++) {
					int16 s = 0;
					memcpy(&s, data + offset + (size_t)i * sizeof(int16),
						sizeof(int16));
					float v = (float)s * scale;
					if (v > 32767.0f)
						v = 32767.0f;
					else if (v < -32768.0f)
						v = -32768.0f;
					dst[i] = (int16)v;
				}
				sendPtr = fScratchBuf;
			} else if (fStreamFormat == VENUS_AUDIO_FMT_S32_LE) {
				int32* dst = (int32*)fScratchBuf;
				for (uint32 i = 0; i < samples; i++) {
					int32 s = 0;
					memcpy(&s, data + offset + (size_t)i * sizeof(int32),
						sizeof(int32));
					double v = (double)s * (double)scale;
					if (v > 2147483647.0)
						v = 2147483647.0;
					else if (v < -2147483648.0)
						v = -2147483648.0;
					dst[i] = (int32)v;
				}
				sendPtr = fScratchBuf;
			}
		}

		const uint8* slicePtr = (const uint8*)sendPtr;
		uint32 remainingFrames = frames;
		for (int attempt = 0; attempt < 3 && remainingFrames > 0; attempt++) {
			struct venus_cmd_audio_write wcmd;
			struct venus_rsp_audio_write rsp;
			memset(&wcmd, 0, sizeof(wcmd));
			wcmd.stream_id = fStreamID;
			wcmd.frames = remainingFrames;
			wcmd.byte_length = remainingFrames * frameBytes;
			int rc = venus_client_audio_write(fClient, &wcmd, slicePtr, &rsp);
			if (rc != VENUS_OK) {
				/* MicroVM may have restarted; tear down and reopen lazily next buffer */
				_CloseStreamLocked(false);
				return;
			}
			uint32 written = rsp.frames_written;
			if (written > remainingFrames)
				written = remainingFrames;
			slicePtr += (size_t)written * frameBytes;
			remainingFrames -= written;
			if (remainingFrames > 0 && attempt < 2)
				snooze(2000);
		}

		offset += chunkBytes;
	}
}


void
VenusAudioNode::_HandleBuffer(BBuffer* buffer)
{
	if (buffer == NULL)
		return;

	BAutolock locker(fLock);
	size_t bytes = buffer->SizeUsed();
	if (fConnected && buffer->Data() != NULL && bytes > 0
		&& bytes <= buffer->SizeAvailable()) {
		if (fStreamID == 0)
			(void)_OpenStreamLocked();
		if (fStreamID != 0 && fClient != NULL) {
			_ApplyGainAndWriteLocked((const uint8*)buffer->Data(), bytes);
		}
	}
	locker.Unlock();

	buffer->Recycle();
}


void
VenusAudioNode::HandleEvent(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	(void)lateness;
	(void)realTimeEvent;

	switch (event->type) {
		case BTimedEventQueue::B_START:
		{
			BAutolock locker(fLock);
			if (fConnected)
				(void)_OpenStreamLocked();
			break;
		}

		case BTimedEventQueue::B_STOP:
		{
			EventQueue()->FlushEvents(0, BTimedEventQueue::B_ALWAYS, true,
				BTimedEventQueue::B_HANDLE_BUFFER);
			BAutolock locker(fLock);
			_CloseStreamLocked(true);
			break;
		}

		case BTimedEventQueue::B_HANDLE_BUFFER:
		{
			BBuffer* buffer = (BBuffer*)event->pointer;
			if (RunState() == B_STARTED)
				_HandleBuffer(buffer);
			else if (buffer != NULL)
				buffer->Recycle();
			break;
		}

		default:
			break;
	}
}
