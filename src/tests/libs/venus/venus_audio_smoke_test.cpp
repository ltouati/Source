/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, RenkuOS Contributors.
 */

#include <Application.h>
#include <MediaRoster.h>
#include <SoundPlayer.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <graphics/venus/venus_client.h>


static bool
ReadGuest(venus_rsp_audio_query& query)
{
	const char* socket = getenv("VENUS_SOCKET");
	if (socket == NULL || socket[0] == '\0')
		socket = VENUS_CTRL_DEFAULT_SOCKET;
	venus_client* client;
	int result = venus_client_connect(socket, "venus-audio-smoke-test", &client);
	if (result != VENUS_OK) {
		fprintf(stderr, "Venus connection: %s\n", venus_strerror(result));
		return false;
	}

	result = venus_client_audio_query(client, &query);
	venus_client_disconnect(client);
	if (result != VENUS_OK || query.device_count > VENUS_AUDIO_MAX_DEVICES) {
		fprintf(stderr, "Venus audio query: %s\n",
			venus_strerror(result != VENUS_OK ? result : VENUS_ERR_PROTO));
		return false;
	}

	return true;
}


static void
PrintGuest(const venus_rsp_audio_query& query)
{
	printf("Guest PCM devices: %" B_PRIu32 " (hardware=%" B_PRIu32 ")\n",
		query.device_count, query.hw_audio_active);
	for (uint32 i = 0; i < query.device_count; i++) {
		const venus_audio_device_info& device = query.devices[i];
		printf("  %" B_PRIu32 ": ALSA %" B_PRIu32 ":%" B_PRIu32
			" %s (%.48s)\n", device.device_id, device.alsa_card,
			device.alsa_device, device.connected ? "connected" : "no sink",
			device.name);
	}
}


static void
FillTone(void* cookie, void* buffer, size_t size,
	const media_raw_audio_format& format)
{
	uint32& phase = *static_cast<uint32*>(cookie);
	memset(buffer, 0, size);
	if (format.format != media_raw_audio_format::B_AUDIO_FLOAT
		|| format.channel_count != 2 || format.frame_rate != 48000.0f) {
		return;
	}

	// 1 kHz at 48 kHz, at low volume. Don't change the system default output.
	float* samples = static_cast<float*>(buffer);
	for (size_t i = 0; i + 1 < size / sizeof(float); i += 2) {
		float sample = 0.04f * sinf(phase * (6.283185307f / 48.0f));
		samples[i] = samples[i + 1] = sample;
		phase = (phase + 1) % 48;
	}
}


static status_t
PlayTone(BMediaRoster& roster, const media_node& node)
{
	media_multi_audio_format format = media_multi_audio_format::wildcard;
	format.frame_rate = 48000.0f;
	format.channel_count = 2;
	format.format = media_raw_audio_format::B_AUDIO_FLOAT;
	format.byte_order = B_MEDIA_HOST_ENDIAN;
	format.buffer_size = 1024 * 2 * sizeof(float);

	media_input input;
	int32 count;
	status_t result = roster.GetFreeInputsFor(node, &input, 1, &count,
		B_MEDIA_RAW_AUDIO);
	if (result != B_OK || count == 0)
		return result != B_OK ? result : B_BUSY;

	uint32 phase = 0;
	BSoundPlayer player(node, &format, "Venus HDMI/DP smoke test", &input,
		FillTone, NULL, &phase);
	result = player.InitCheck();
	if (result != B_OK)
		return result;

	// BSoundPlayer starts its producer, not the destination. This output is
	// ours for the duration of the test because we connected its only input.
	result = roster.StartNode(node, 0);
	if (result != B_OK)
		return result;
	result = player.Start();
	if (result == B_OK) {
		snooze(1000000);
		venus_rsp_audio_query query;
		if (!ReadGuest(query) || query.active_stream_id == 0) {
			fputs("Media Kit did not open a guest PCM stream.\n", stderr);
			result = B_IO_ERROR;
		} else {
			printf("Guest PCM stream %" B_PRIu32 " active.\n",
				query.active_stream_id);
			snooze(2000000);
		}
		player.Stop();
	}
	status_t stop = roster.StopNode(node, 0, true);
	return result != B_OK ? result : stop;
}


int
main(int argc, char** argv)
{
	long selected = -1;
	if (argc == 3 && strcmp(argv[1], "--play") == 0) {
		char* end;
		selected = strtol(argv[2], &end, 10);
		if (end == argv[2] || *end != '\0' || selected <= 0
			|| selected > INT32_MAX) {
			selected = -1;
		}
	}
	if (argc != 1 && selected < 0) {
		fprintf(stderr, "Usage: %s [--play node-id]\n", argv[0]);
		return 2;
	}

	venus_rsp_audio_query query;
	if (!ReadGuest(query))
		return 1;
	PrintGuest(query);
	if (selected >= 0 && query.active_stream_id != 0) {
		fputs("A guest PCM stream is already playing.\n", stderr);
		return 1;
	}
	BApplication app("application/x-vnd.RenkuOS-venus-audio-smoke-test");
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return 1;

	live_node_info nodes[64];
	int32 count = sizeof(nodes) / sizeof(nodes[0]);
	status_t result = roster->GetLiveNodes(nodes, &count, NULL, NULL, NULL,
		B_PHYSICAL_OUTPUT | B_BUFFER_CONSUMER);
	if (result != B_OK) {
		fprintf(stderr, "Media Kit enumeration: %s\n", strerror(result));
		return 1;
	}

	bool found = false;
	for (int32 i = 0; i < count; i++) {
		const live_node_info& entry = nodes[i];
		if (strncmp(entry.name, "Venus HDMI/DP ", 14) != 0)
			continue;
		found = true;
		printf("Media Kit node %" B_PRId32 ": %s\n", entry.node.node, entry.name);
		if (selected != entry.node.node)
			continue;

		media_node node;
		result = roster->GetNodeFor(entry.node.node, &node);
		if (result == B_OK) {
			result = PlayTone(*roster, node);
			roster->ReleaseNode(node);
		}
		if (result != B_OK) {
			fprintf(stderr, "Media Kit playback: %s\n", strerror(result));
			return 1;
		}
		puts("Playback request completed; verify the tone at the monitor.");
		return 0;
	}

	if (selected >= 0 || !found) {
		fprintf(stderr, "No matching live Venus HDMI/DP output.\n");
		return 1;
	}
	return query.device_count > 0 ? 0 : 1;
}
