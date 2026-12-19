/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _VENUS_AUDIO_NODE_H_
#define _VENUS_AUDIO_NODE_H_


#include <BufferConsumer.h>
#include <Controllable.h>
#include <Locker.h>
#include <MediaEventLooper.h>

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_kms_wire.h>


class VenusAudioAddOn;


class VenusAudioNode : public BBufferConsumer, public BControllable,
	public BMediaEventLooper {
public:
								VenusAudioNode(VenusAudioAddOn* addOn,
									const char* name, int32 internalID,
									uint32 deviceID, uint32 maxChannels,
									uint32 ratesMask, BMessage* config);
	virtual						~VenusAudioNode();

			status_t			InitCheck() const;
			status_t			GetConfigurationFor(BMessage* message);

	// BMediaNode
	virtual	BMediaAddOn*		AddOn(int32* _internalID) const;
	virtual	void				NodeRegistered();
	virtual	status_t			HandleMessage(int32 message, const void* data,
									size_t size);

	// BBufferConsumer
	virtual	status_t			AcceptFormat(const media_destination& dest,
									media_format* format);
	virtual	status_t			GetNextInput(int32* cookie,
									media_input* _input);
	virtual	void				DisposeInputCookie(int32 cookie);
	virtual	void				BufferReceived(BBuffer* buffer);
	virtual	void				ProducerDataStatus(
									const media_destination& forWhom,
									int32 status,
									bigtime_t atPerformanceTime);
	virtual	status_t			GetLatencyFor(
									const media_destination& forWhom,
									bigtime_t* _latency,
									media_node_id* _timesource);
	virtual	status_t			Connected(const media_source& producer,
									const media_destination& where,
									const media_format& withFormat,
									media_input* _input);
	virtual	void				Disconnected(const media_source& producer,
									const media_destination& where);
	virtual	status_t			FormatChanged(const media_source& producer,
									const media_destination& consumer,
									int32 changeTag,
									const media_format& format);

	// BControllable
	virtual	status_t			GetParameterValue(int32 id,
									bigtime_t* _lastChange, void* value,
									size_t* ioSize);
	virtual	void				SetParameterValue(int32 id, bigtime_t when,
									const void* value, size_t size);

protected:
	// BMediaEventLooper
	virtual	void				HandleEvent(const media_timed_event* event,
									bigtime_t lateness,
									bool realTimeEvent = false);

private:
			enum {
				kParamGroupMain = 1,
				kParamMute = 10,
				kParamGain = 11
			};

			BParameterWeb*		_MakeParameterWeb();
			bool				_FormatToVenus(
									const media_raw_audio_format& raw,
									uint32* _rate, uint32* _channels,
									uint32* _venusFmt,
									uint32* _bytesPerSample) const;
			status_t			_OpenStreamLocked();
			void				_CloseStreamLocked(bool drain);
			void				_HandleBuffer(BBuffer* buffer);
			void				_ApplyGainAndWriteLocked(const uint8* data,
									size_t bytes);

			VenusAudioAddOn*	fAddOn;
			int32				fInternalID;
			uint32				fDeviceID;
			uint32				fMaxChannels;
			uint32				fRatesMask;
			status_t			fInitStatus;

	mutable	BLocker				fLock;
			media_input			fInput;
			media_format		fPreferredFormat;
			bool				fConnected;
			int32				fProducerDataStatus;

			int32				fMute;
			float				fGainDb;
			bigtime_t			fMuteChangeTime;
			bigtime_t			fGainChangeTime;

			struct venus_client* fClient;
			uint32				fStreamID;
			uint32				fStreamRate;
			uint32				fStreamChannels;
			uint32				fStreamFormat;
			uint32				fBytesPerSample;
			bigtime_t			fLatency;
			uint8				fScratchBuf[VENUS_AUDIO_MAX_WRITE_BYTES];
};


#endif /* _VENUS_AUDIO_NODE_H_ */
