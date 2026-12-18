/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Reverse-Venus Vulkan Command Stream (RVKS) wire definitions shared between
 * the RenkuOS Vulkan ICD (libvulkan_renku_venus.so) and the Linux GPU microVM
 * daemon (venus_guestd).
 */

#ifndef _RENKU_VENUS_VK_WIRE_H_
#define _RENKU_VENUS_VK_WIRE_H_

#include <stdint.h>
#include <stddef.h>

#include "venus_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RVK_WIRE_MAGIC			0x534B5652U	/* "RVKS" */
#define RVK_WIRE_VERSION		1U
#define RVK_SUBMIT_FLAG_SKIP_MEM_SYNC	0x00000001U
#define RVK_SUBMIT_FLAG_ASYNC		0x00000002U
#define RVK_PRESENT_FLAG_NO_READBACK	0x00000001U
#define RVK_MAX_PUSH_CONST_BYTES	256U
#define RVK_MAX_VERTEX_BINDINGS		8U
#define RVK_MAX_VERTEX_ATTRS		16U
#define RVK_MAX_DESC_BINDINGS		16U
#define RVK_MAX_ATTACHMENTS		4U
#define RVK_MAX_INLINE_SPIRV		(48U * 1024U)

/* -------------------------------------------------------------------------- */
/* Top-level RVKS Request Opcodes (carried inside VENUS_CMD_VK_EXEC)          */
/* -------------------------------------------------------------------------- */

enum rvk_opcode {
	RVK_OP_GET_PHYS_PROPS		= 1,
	RVK_OP_ALLOC_MEM		= 2,
	RVK_OP_FREE_MEM			= 3,
	RVK_OP_FLUSH_MEM		= 4,	/* Host SHM -> Guest VkDeviceMemory */
	RVK_OP_INVALIDATE_MEM		= 5,	/* Guest VkDeviceMemory -> Host SHM */
	RVK_OP_CREATE_BUFFER		= 6,
	RVK_OP_DESTROY_BUFFER		= 7,
	RVK_OP_BIND_BUFFER_MEM		= 8,
	RVK_OP_CREATE_IMAGE		= 9,
	RVK_OP_DESTROY_IMAGE		= 10,
	RVK_OP_BIND_IMAGE_MEM		= 11,
	RVK_OP_CREATE_IMAGE_VIEW	= 12,
	RVK_OP_DESTROY_IMAGE_VIEW	= 13,
	RVK_OP_CREATE_SHADER		= 14,
	RVK_OP_DESTROY_SHADER		= 15,
	RVK_OP_CREATE_DESC_SET_LAYOUT	= 16,
	RVK_OP_DESTROY_DESC_SET_LAYOUT	= 17,
	RVK_OP_CREATE_DESC_POOL		= 18,
	RVK_OP_DESTROY_DESC_POOL	= 19,
	RVK_OP_ALLOC_DESC_SET		= 20,
	RVK_OP_UPDATE_DESC_BUFFER	= 21,
	RVK_OP_CREATE_PIPELINE_LAYOUT	= 22,
	RVK_OP_DESTROY_PIPELINE_LAYOUT	= 23,
	RVK_OP_CREATE_RENDER_PASS	= 24,
	RVK_OP_DESTROY_RENDER_PASS	= 25,
	RVK_OP_CREATE_FRAMEBUFFER	= 26,
	RVK_OP_DESTROY_FRAMEBUFFER	= 27,
	RVK_OP_CREATE_GRAPHICS_PIPE	= 28,
	RVK_OP_CREATE_COMPUTE_PIPE	= 29,
	RVK_OP_DESTROY_PIPELINE		= 30,
	RVK_OP_SUBMIT_CMDS		= 31,
	RVK_OP_PRESENT_IMAGE		= 32,
};

/* Common RVKS Request & Reply Envelope (16 bytes) */
struct rvk_req_hdr {
	uint32_t magic;		/* RVK_WIRE_MAGIC */
	uint32_t op;		/* enum rvk_opcode */
	uint32_t obj_id;	/* Client-assigned handle ID (or 0) */
	uint32_t flags;
};
VENUS_STATIC_ASSERT(sizeof(struct rvk_req_hdr) == 16, "rvk_req_hdr size");

struct rvk_rsp_hdr {
	uint32_t magic;		/* RVK_WIRE_MAGIC */
	int32_t vk_result;	/* Standard VkResult (0 = VK_SUCCESS) */
	uint32_t obj_id;
	uint32_t payload_size;
};
VENUS_STATIC_ASSERT(sizeof(struct rvk_rsp_hdr) == 16, "rvk_rsp_hdr size");

/* -------------------------------------------------------------------------- */
/* Query Physical Device & Memory Properties                                  */
/* -------------------------------------------------------------------------- */

struct rvk_mem_type_desc {
	uint32_t property_flags;
	uint32_t heap_index;
};

struct rvk_mem_heap_desc {
	uint64_t size;
	uint32_t flags;
	uint32_t reserved;
};

struct rvk_rsp_phys_props {
	uint32_t api_version;
	uint32_t driver_version;
	uint32_t vendor_id;
	uint32_t device_id;
	uint32_t device_type;
	uint32_t queue_flags;
	uint32_t queue_count;
	uint32_t has_ext_mem_host;
	char device_name[128];
	uint8_t pipeline_cache_uuid[16];
	uint32_t mem_type_count;
	uint32_t mem_heap_count;
	struct rvk_mem_type_desc mem_types[32];
	struct rvk_mem_heap_desc mem_heaps[16];
};

/* -------------------------------------------------------------------------- */
/* Memory, Buffer, Image, ImageView                                           */
/* -------------------------------------------------------------------------- */

struct rvk_req_alloc_mem {
	struct rvk_req_hdr hdr;
	uint64_t size;
	uint32_t mem_type_index;
	uint32_t shm_resource_id;	/* Non-zero if backed by BAR2 SHM blob */
	uint64_t shm_offset;		/* BAR2 SHM offset for host-visible */
};

struct rvk_req_mem_sync {
	struct rvk_req_hdr hdr;		/* hdr.obj_id = mem_id */
	uint64_t offset;
	uint64_t size;
};

struct rvk_req_create_buffer {
	struct rvk_req_hdr hdr;
	uint64_t size;
	uint32_t usage;
	uint32_t sharing_mode;
};

struct rvk_rsp_mem_reqs {
	struct rvk_rsp_hdr hdr;
	uint64_t size;
	uint64_t alignment;
	uint32_t memory_type_bits;
	uint32_t reserved;
};

struct rvk_req_bind_mem {
	struct rvk_req_hdr hdr;		/* hdr.obj_id = buffer_id or image_id */
	uint32_t mem_id;
	uint32_t reserved;
	uint64_t mem_offset;
};

struct rvk_req_create_image {
	struct rvk_req_hdr hdr;
	uint32_t image_type;
	uint32_t format;
	uint32_t width;
	uint32_t height;
	uint32_t depth;
	uint32_t mip_levels;
	uint32_t array_layers;
	uint32_t samples;
	uint32_t tiling;
	uint32_t usage;
	uint32_t initial_layout;
	uint32_t reserved;
};

struct rvk_req_create_image_view {
	struct rvk_req_hdr hdr;
	uint32_t image_id;
	uint32_t view_type;
	uint32_t format;
	uint32_t aspect_mask;
	uint32_t base_mip;
	uint32_t level_count;
	uint32_t base_layer;
	uint32_t layer_count;
};

/* -------------------------------------------------------------------------- */
/* Shaders, Descriptors, Layouts, RenderPass, Framebuffer, Pipelines          */
/* -------------------------------------------------------------------------- */

struct rvk_req_create_shader {
	struct rvk_req_hdr hdr;
	uint32_t code_size;		/* Bytes (must be multiple of 4) */
	uint32_t shm_resource_id;	/* If non-zero, SPIR-V lives in SHM */
	uint64_t shm_offset;
	/* If shm_resource_id == 0, code_size bytes of SPIR-V follow inline */
};

struct rvk_desc_binding_desc {
	uint32_t binding;
	uint32_t descriptor_type;
	uint32_t descriptor_count;
	uint32_t stage_flags;
};

struct rvk_req_create_desc_set_layout {
	struct rvk_req_hdr hdr;
	uint32_t binding_count;
	uint32_t reserved;
	struct rvk_desc_binding_desc bindings[RVK_MAX_DESC_BINDINGS];
};

struct rvk_req_create_desc_pool {
	struct rvk_req_hdr hdr;
	uint32_t max_sets;
	uint32_t pool_size_count;
	struct {
		uint32_t type;
		uint32_t count;
	} pool_sizes[8];
};

struct rvk_req_alloc_desc_set {
	struct rvk_req_hdr hdr;		/* hdr.obj_id = new desc_set_id */
	uint32_t pool_id;
	uint32_t layout_id;
};

struct rvk_req_update_desc_buffer {
	struct rvk_req_hdr hdr;		/* hdr.obj_id = desc_set_id */
	uint32_t binding;
	uint32_t descriptor_type;
	uint32_t buffer_id;
	uint32_t reserved;
	uint64_t offset;
	uint64_t range;
};

struct rvk_req_create_pipeline_layout {
	struct rvk_req_hdr hdr;
	uint32_t set_layout_count;
	uint32_t push_range_count;
	uint32_t set_layout_ids[4];
	struct {
		uint32_t stage_flags;
		uint32_t offset;
		uint32_t size;
	} push_ranges[4];
};

struct rvk_attachment_desc {
	uint32_t format;
	uint32_t samples;
	uint32_t load_op;
	uint32_t store_op;
	uint32_t initial_layout;
	uint32_t final_layout;
};

struct rvk_req_create_render_pass {
	struct rvk_req_hdr hdr;
	uint32_t color_count;
	uint32_t has_depth;
	struct rvk_attachment_desc color[RVK_MAX_ATTACHMENTS];
	struct rvk_attachment_desc depth;
};

struct rvk_req_create_framebuffer {
	struct rvk_req_hdr hdr;
	uint32_t render_pass_id;
	uint32_t attachment_count;
	uint32_t attachment_view_ids[RVK_MAX_ATTACHMENTS + 1];
	uint32_t width;
	uint32_t height;
	uint32_t layers;
};

struct rvk_vertex_binding_desc {
	uint32_t binding;
	uint32_t stride;
	uint32_t input_rate;
};

struct rvk_vertex_attr_desc {
	uint32_t location;
	uint32_t binding;
	uint32_t format;
	uint32_t offset;
};

struct rvk_req_create_graphics_pipe {
	struct rvk_req_hdr hdr;
	uint32_t vert_shader_id;
	uint32_t frag_shader_id;
	uint32_t layout_id;
	uint32_t render_pass_id;
	uint32_t topology;
	uint32_t polygon_mode;
	uint32_t cull_mode;
	uint32_t front_face;
	uint32_t depth_test_enable;
	uint32_t depth_write_enable;
	uint32_t depth_compare_op;
	uint32_t blend_enable;
	float viewport_x;
	float viewport_y;
	float viewport_w;
	float viewport_h;
	float viewport_min_depth;
	float viewport_max_depth;
	int32_t scissor_x;
	int32_t scissor_y;
	uint32_t scissor_w;
	uint32_t scissor_h;
	uint32_t dynamic_viewport;
	uint32_t dynamic_scissor;
	uint32_t vertex_binding_count;
	uint32_t vertex_attr_count;
	struct rvk_vertex_binding_desc vertex_bindings[RVK_MAX_VERTEX_BINDINGS];
	struct rvk_vertex_attr_desc vertex_attrs[RVK_MAX_VERTEX_ATTRS];
};

struct rvk_req_create_compute_pipe {
	struct rvk_req_hdr hdr;
	uint32_t comp_shader_id;
	uint32_t layout_id;
	char entry_name[32];
};

/* -------------------------------------------------------------------------- */
/* Batched Command Stream (recorded client-side, submitted in 1 IPC)          */
/* -------------------------------------------------------------------------- */

enum rvk_cmd_op {
	RVK_CMD_BEGIN_RENDER_PASS	= 1,
	RVK_CMD_END_RENDER_PASS		= 2,
	RVK_CMD_BIND_PIPELINE		= 3,
	RVK_CMD_SET_VIEWPORT		= 4,
	RVK_CMD_SET_SCISSOR		= 5,
	RVK_CMD_BIND_VERTEX_BUFFER	= 6,
	RVK_CMD_BIND_INDEX_BUFFER	= 7,
	RVK_CMD_BIND_DESC_SET		= 8,
	RVK_CMD_PUSH_CONSTANTS		= 9,
	RVK_CMD_DRAW			= 10,
	RVK_CMD_DRAW_INDEXED		= 11,
	RVK_CMD_DISPATCH		= 12,
	RVK_CMD_COPY_BUFFER		= 13,
	RVK_CMD_COPY_IMAGE_TO_BUFFER	= 14,
	RVK_CMD_COPY_BUFFER_TO_IMAGE	= 15,
	RVK_CMD_IMAGE_BARRIER		= 16,
	RVK_CMD_MEMORY_BARRIER		= 17,
};

struct rvk_cmd_hdr {
	uint32_t op;
	uint32_t size;		/* Total bytes of this command including hdr */
};

struct rvk_cmd_begin_rp {
	struct rvk_cmd_hdr hdr;
	uint32_t render_pass_id;
	uint32_t framebuffer_id;
	int32_t area_x;
	int32_t area_y;
	uint32_t area_w;
	uint32_t area_h;
	uint32_t clear_count;
	float clear_color[4];
	float clear_depth;
	uint32_t clear_stencil;
};

struct rvk_cmd_bind_pipe {
	struct rvk_cmd_hdr hdr;
	uint32_t bind_point;	/* 0 = graphics, 1 = compute */
	uint32_t pipeline_id;
};

struct rvk_cmd_viewport {
	struct rvk_cmd_hdr hdr;
	float x, y, w, h, min_depth, max_depth;
};

struct rvk_cmd_scissor {
	struct rvk_cmd_hdr hdr;
	int32_t x, y;
	uint32_t w, h;
};

struct rvk_cmd_bind_vb {
	struct rvk_cmd_hdr hdr;
	uint32_t binding;
	uint32_t buffer_id;
	uint64_t offset;
};

struct rvk_cmd_bind_ib {
	struct rvk_cmd_hdr hdr;
	uint32_t buffer_id;
	uint32_t index_type;
	uint64_t offset;
};

struct rvk_cmd_bind_desc_set {
	struct rvk_cmd_hdr hdr;
	uint32_t bind_point;
	uint32_t layout_id;
	uint32_t first_set;
	uint32_t desc_set_id;
};

struct rvk_cmd_push_constants {
	struct rvk_cmd_hdr hdr;
	uint32_t layout_id;
	uint32_t stage_flags;
	uint32_t offset;
	uint32_t data_size;
	/* data_size bytes follow (padded to 4 bytes) */
};

struct rvk_cmd_draw {
	struct rvk_cmd_hdr hdr;
	uint32_t vertex_count;
	uint32_t instance_count;
	uint32_t first_vertex;
	uint32_t first_instance;
};

struct rvk_cmd_draw_indexed {
	struct rvk_cmd_hdr hdr;
	uint32_t index_count;
	uint32_t instance_count;
	uint32_t first_index;
	int32_t vertex_offset;
	uint32_t first_instance;
};

struct rvk_cmd_dispatch {
	struct rvk_cmd_hdr hdr;
	uint32_t group_x;
	uint32_t group_y;
	uint32_t group_z;
};

struct rvk_cmd_copy_buffer {
	struct rvk_cmd_hdr hdr;
	uint32_t src_buffer_id;
	uint32_t dst_buffer_id;
	uint64_t src_offset;
	uint64_t dst_offset;
	uint64_t size;
};

struct rvk_cmd_copy_img_buf {
	struct rvk_cmd_hdr hdr;
	uint32_t image_id;
	uint32_t buffer_id;
	uint32_t image_layout;
	uint32_t width;
	uint32_t height;
	uint32_t aspect_mask;
	uint64_t buffer_offset;
};

struct rvk_cmd_image_barrier {
	struct rvk_cmd_hdr hdr;
	uint32_t image_id;
	uint32_t src_stage;
	uint32_t dst_stage;
	uint32_t src_access;
	uint32_t dst_access;
	uint32_t old_layout;
	uint32_t new_layout;
	uint32_t aspect_mask;
};

struct rvk_cmd_memory_barrier {
	struct rvk_cmd_hdr hdr;
	uint32_t src_stage;
	uint32_t dst_stage;
	uint32_t src_access;
	uint32_t dst_access;
};

struct rvk_req_submit_cmds {
	struct rvk_req_hdr hdr;
	uint32_t cmd_bytes;
	uint32_t shm_resource_id;	/* If non-zero, cmd stream is in SHM */
	uint64_t shm_offset;
	uint64_t fence_id;
	/* If shm_resource_id == 0, cmd_bytes follow inline */
};

struct rvk_rsp_submit_cmds {
	struct rvk_rsp_hdr hdr;
	uint64_t gpu_time_ns;
};

/* Mode-A Hardware Swapchain Present: GPU-copy VkImage -> BAR2 SHM blob */
struct rvk_req_present_image {
	struct rvk_req_hdr hdr;		/* hdr.obj_id = src VkImage ID */
	uint32_t src_layout;		/* Current layout of VkImage */
	uint32_t dst_shm_resource_id;
	uint64_t dst_shm_offset;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t compute_crc;		/* 1 = compute CRC32 for verification */
};

struct rvk_rsp_present_image {
	struct rvk_rsp_hdr hdr;
	uint64_t present_time_ns;
	uint32_t pixel_crc32;
	uint32_t reserved;
};

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_VK_WIRE_H_ */
