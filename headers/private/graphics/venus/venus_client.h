/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _RENKU_VENUS_CLIENT_H_
#define _RENKU_VENUS_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "venus_protocol.h"
#include "venus_kms_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

struct venus_client;

struct venus_blob {
	uint32_t resource_id;
	uint64_t shm_offset;
	uint64_t size;
	void *host_ptr;
};

/*
 * Connect to a running gpu_microvm (or loopback venus_guestd) over its Unix
 * control socket, map the client's isolated zero-copy shared memory channel
 * (via clone_area() on RenkuOS or SCM_RIGHTS fd mmap on POSIX), and perform
 * the HELLO handshake.
 *
 * venus_client_connect() attaches with VENUS_CHAN_CLASS_CLIENT_NORMAL.
 * Privileged display/power clients (app_server VenusHWInterface, gpu_microvm
 * power hooks) use venus_client_connect_ex(..., VENUS_CHAN_CLASS_KMS_REALTIME).
 */
int venus_client_connect(const char *socket_path, const char *client_name,
	struct venus_client **out_client);

int venus_client_connect_ex(const char *socket_path, const char *client_name,
	uint32_t channel_class, struct venus_client **out_client);

uint32_t venus_client_channel_id(const struct venus_client *client);
uint32_t venus_client_channel_flags(const struct venus_client *client);

void venus_client_disconnect(struct venus_client *client);

const struct venus_rsp_hello *venus_client_info(
	const struct venus_client *client);

int venus_client_ping(struct venus_client *client, uint32_t timeout_ms);

int venus_client_get_capset(struct venus_client *client, uint32_t capset_id,
	uint32_t capset_version, struct venus_rsp_get_capset *out_capset);

int venus_client_ctx_create(struct venus_client *client, uint32_t capset_id,
	const char *name, uint32_t *out_ctx_id);

int venus_client_ctx_create_ex(struct venus_client *client, uint32_t capset_id,
	uint32_t flags, const char *name, uint32_t *out_ctx_id);

int venus_client_ctx_destroy(struct venus_client *client, uint32_t ctx_id);

int venus_client_blob_create(struct venus_client *client, uint32_t ctx_id,
	uint32_t blob_mem, uint32_t blob_flags, uint64_t blob_id, uint64_t size,
	struct venus_blob *out_blob);

int venus_client_blob_destroy(struct venus_client *client, uint32_t ctx_id,
	struct venus_blob *blob);

int venus_client_blob_sync(struct venus_client *client, uint32_t ctx_id,
	const struct venus_blob *blob, uint32_t direction,
	uint64_t offset, uint64_t size);

int venus_client_blob_sync_range(struct venus_client *client, uint32_t ctx_id,
	const struct venus_blob *blob, uint32_t direction,
	uint64_t offset, uint64_t size,
	uint64_t *dirty_start_out, uint64_t *dirty_end_out);

int venus_client_blob_get_map_info(struct venus_client *client, uint32_t ctx_id,
	uint32_t resource_id, struct venus_rsp_blob_map_info *out_info);

int venus_client_blob_export_scanout(struct venus_client *client, uint32_t ctx_id,
	const struct venus_cmd_blob_export_scanout *cmd,
	struct venus_rsp_blob_export_scanout *out_rsp);

/*
 * Submit a Venus command stream.
 * If cs_blob != NULL, submits zero-copy from cs_blob->shm_offset + cs_offset.
 * If cs_blob == NULL, submits inline from inline_data (up to VENUS_MAX_MSG_PAYLOAD).
 * If out_fence_id != NULL, assigns and requests a timeline fence.
 */
int venus_client_submit_cs(struct venus_client *client, uint32_t ctx_id,
	const struct venus_blob *cs_blob, uint64_t cs_offset,
	const void *inline_data, uint32_t cs_size, uint32_t ring_idx,
	bool wait_reply, uint64_t *out_fence_id);

int venus_client_wait_fence(struct venus_client *client, uint64_t fence_id,
	uint32_t timeout_ms);

/*
 * Mode-A present blit / Milestone 1 offscreen render into shared-memory blob.
 */
int venus_client_present_blit(struct venus_client *client, uint32_t ctx_id,
	uint32_t src_resource_id, const struct venus_blob *dst_blob,
	uint32_t width, uint32_t height, uint32_t stride, uint32_t format,
	uint32_t frame_index, struct venus_rsp_present_blit *out_rsp);

/*
 * Execute a synchronous Reverse-Venus Vulkan CS request (RVKS) on the guest
 * GPU daemon and receive its response payload.
 */
int venus_client_vk_exec(struct venus_client *client, uint32_t ctx_id,
	const void *req_data, uint32_t req_size,
	void *rsp_buf, uint32_t rsp_cap, uint32_t *out_rsp_size);

/*
 * Mode-B Single-GPU KMS display & zero-readback VRAM compositor API
 * (used by app_server's VenusHWInterface and gpu_microvm power hooks).
 */
int venus_client_kms_get_config(struct venus_client *client,
	struct venus_rsp_kms_get_config *out_cfg);

int venus_client_kms_set_mode(struct venus_client *client,
	const struct venus_cmd_kms_set_mode *cmd);

int venus_client_kms_present_frame(struct venus_client *client,
	const struct venus_cmd_kms_present_frame *cmd,
	struct venus_rsp_kms_present_frame *out_rsp);

int venus_client_kms_set_cursor(struct venus_client *client,
	const struct venus_cmd_kms_set_cursor *cmd);

int venus_client_power_state(struct venus_client *client, uint32_t command,
	struct venus_rsp_power_state *out_rsp);

uint64_t venus_client_kms_hotplug_seq(const struct venus_client *client);

uint64_t venus_client_guest_heartbeat(const struct venus_client *client);

int venus_client_kms_wait_hotplug(struct venus_client *client,
	uint64_t after_seq, uint32_t timeout_ms, uint64_t *out_seq);

int venus_client_kms_hotplug_test(struct venus_client *client,
	const struct venus_cmd_kms_hotplug_test *cmd);

int venus_client_kms_set_color(struct venus_client *client,
	const struct venus_cmd_kms_set_color *cmd);

void venus_color_temp_to_rgb(uint32_t kelvin, float *out_r, float *out_g,
	float *out_b);

uint64_t venus_double_to_drm_ctm(double val);

/*
 * Hardware Video Decode Bridge API (VA-API in Linux guest -> RenkuOS host).
 */
int venus_client_video_query_caps(struct venus_client *client,
	struct venus_rsp_video_query_caps *out_caps);

int venus_client_video_session_create(struct venus_client *client,
	const struct venus_cmd_video_session_create *cmd,
	struct venus_rsp_video_session_create *out_rsp);

int venus_client_video_decode(struct venus_client *client,
	const struct venus_cmd_video_decode *cmd,
	struct venus_rsp_video_decode *out_rsp);

int venus_client_video_session_destroy(struct venus_client *client,
	uint32_t session_id);

/*
 * HDMI / DisplayPort Digital Audio Bridge API (Guest ALSA -> Host media_server).
 */
int venus_client_audio_query(struct venus_client *client,
	struct venus_rsp_audio_query *out_rsp);

int venus_client_audio_open(struct venus_client *client,
	const struct venus_cmd_audio_open *cmd,
	struct venus_rsp_audio_open *out_rsp);

int venus_client_audio_write(struct venus_client *client,
	const struct venus_cmd_audio_write *cmd,
	const void *pcm_data,
	struct venus_rsp_audio_write *out_rsp);

int venus_client_audio_close(struct venus_client *client,
	uint32_t stream_id);

/*
 * Hybrid Multi-GPU PRIME Offload & Battery-Aware dGPU Policy API.
 */
int venus_client_gpu_policy(struct venus_client *client,
	const struct venus_cmd_gpu_policy *cmd,
	struct venus_rsp_gpu_policy *out_rsp);

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_CLIENT_H_ */
