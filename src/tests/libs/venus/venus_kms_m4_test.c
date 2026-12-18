/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * End-to-end verification suite for RenkuOS Milestone 4:
 *  - Mode-B KMS display config, mode/DPMS/VRR set, hardware cursor
 *  - True Mode-B Zero-Readback 2D SHM + 3D VRAM GPU Compositing
 *    (Vulkan ICD renders into DEVICE_LOCAL VRAM VkImage; KMS compositor
 *     blits it directly onto the VRAM scanout target with zero readback)
 *  - Dirty-rect partial 2D desktop upload + overlay preservation
 *  - Host suspend/resume GPU quiescing (VENUS_CMD_POWER_STATE)
 *  - gpu_microvm ACPI VFCT table injection & PCI BDF auto-patching
 *
 * Usage:
 *   venus_kms_m4_test --guestd /path/to/venus_guestd [--vfct /path/to/vfct.bin]
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_kms_wire.h>
#include <graphics/venus/venus_vk_icd.h>

#include "linux_boot.h"

static int g_failures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
		g_failures++; \
		return -1; \
	} \
} while (0)


static double
now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}


static uint32_t
find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t type_bits,
	VkFlags required)
{
	for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
		if ((type_bits & (1U << i)) != 0 &&
		    (mp->memoryTypes[i].propertyFlags & required) == required)
			return i;
	}
	return UINT32_MAX;
}


/* -------------------------------------------------------------------------- */
/* Test 1: KMS Config, Mode Set, DPMS, VRR, and Hardware Cursor               */
/* -------------------------------------------------------------------------- */

static int
test_kms_config_and_cursor(struct venus_client *vc, uint32_t ctx_id)
{
	printf("[TEST 1] KMS config, mode/DPMS/VRR set, hardware cursor...\n");
	struct venus_rsp_kms_get_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	int rc = venus_client_kms_get_config(vc, &cfg);
	CHECK(rc == 0, "venus_client_kms_get_config failed");
	CHECK(cfg.output_count >= 1, "expected at least 1 KMS output");
	CHECK(cfg.outputs[0].mode_count >= 1, "expected at least 1 display mode");
	printf("  Driver='%s' Output 0='%s' current=%ux%u modes=%u vrr=%u vram_comp=%u\n",
		cfg.driver_name, cfg.outputs[0].name,
		cfg.outputs[0].current_mode.width, cfg.outputs[0].current_mode.height,
		cfg.outputs[0].mode_count,
		(cfg.outputs[0].flags & VENUS_KMS_OUT_VRR_CAPABLE) ? 1U : 0U,
		cfg.vram_composite_active);

	/* Switch to 1280x720@60Hz with VRR requested */
	struct venus_cmd_kms_set_mode sm;
	memset(&sm, 0, sizeof(sm));
	sm.output_id = cfg.outputs[0].output_id;
	sm.width = 1280;
	sm.height = 720;
	sm.refresh_mhz = 60000;
	sm.dpms_state = VENUS_KMS_DPMS_ON;
	sm.vrr_enable = 1;
	rc = venus_client_kms_set_mode(vc, &sm);
	CHECK(rc == 0, "venus_client_kms_set_mode(1280x720) failed");

	/* Verify DPMS OFF then back ON */
	sm.dpms_state = VENUS_KMS_DPMS_OFF;
	sm.vrr_enable = 0;
	rc = venus_client_kms_set_mode(vc, &sm);
	CHECK(rc == 0, "venus_client_kms_set_mode(DPMS_OFF) failed");
	sm.dpms_state = VENUS_KMS_DPMS_ON;
	sm.vrr_enable = 1;
	rc = venus_client_kms_set_mode(vc, &sm);
	CHECK(rc == 0, "venus_client_kms_set_mode(DPMS_ON) failed");

	/* Hardware cursor upload + move + hide */
	struct venus_blob cursor_blob;
	rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE, 1001, 64U * 64U * 4U, &cursor_blob);
	CHECK(rc == 0, "cursor blob create failed");
	uint32_t *cpix = (uint32_t *)cursor_blob.host_ptr;
	for (uint32_t i = 0; i < 64U * 64U; i++)
		cpix[i] = 0xFFFFFFFFU;

	struct venus_cmd_kms_set_cursor cur;
	memset(&cur, 0, sizeof(cur));
	cur.output_id = cfg.outputs[0].output_id;
	cur.visible = 1;
	cur.x = 320;
	cur.y = 240;
	cur.hot_x = 2;
	cur.hot_y = 2;
	cur.width = 64;
	cur.height = 64;
	cur.cursor_resource_id = cursor_blob.resource_id;
	cur.cursor_shm_offset = cursor_blob.shm_offset;
	rc = venus_client_kms_set_cursor(vc, &cur);
	CHECK(rc == 0, "venus_client_kms_set_cursor(visible) failed");

	cur.x = 400;
	cur.y = 300;
	rc = venus_client_kms_set_cursor(vc, &cur);
	CHECK(rc == 0, "venus_client_kms_set_cursor(move) failed");

	cur.visible = 0;
	rc = venus_client_kms_set_cursor(vc, &cur);
	CHECK(rc == 0, "venus_client_kms_set_cursor(hide) failed");

	venus_client_blob_destroy(vc, ctx_id, &cursor_blob);
	printf("  [PASS] KMS config, mode/DPMS/VRR, hardware cursor\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 2: Mode-B Zero-Readback 2D + 3D VRAM Compositing                      */
/* -------------------------------------------------------------------------- */

static int
test_mode_b_vram_compositing(struct venus_client *vc, uint32_t ctx_id,
	const char *socket_path)
{
	printf("[TEST 2] Mode-B Zero-Readback 2D SHM + 3D VRAM GPU Compositing...\n");
	const uint32_t W = 1280, H = 720, STRIDE = W * 4U;

	struct venus_blob fb;
	int rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE, 2001, (uint64_t)STRIDE * H, &fb);
	CHECK(rc == 0, "desktop 2D framebuffer blob create failed");

	/* Paint solid 2D desktop background (dark slate blue) */
	uint32_t *pix = (uint32_t *)fb.host_ptr;
	for (uint32_t i = 0; i < W * H; i++)
		pix[i] = 0xFF102030U;

	struct venus_cmd_kms_present_frame pf;
	memset(&pf, 0, sizeof(pf));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb.shm_offset;
	pf.desktop_width = W;
	pf.desktop_height = H;
	pf.desktop_stride = STRIDE;
	pf.frame_seq = 1;

	struct venus_rsp_kms_present_frame rep_bg;
	rc = venus_client_kms_present_frame(vc, &pf, &rep_bg);
	CHECK(rc == 0, "initial 2D present failed");
	CHECK(rep_bg.overlays_composited == 0, "expected 0 overlays on bg-only");
	CHECK(rep_bg.used_vram_gpu == 1, "expected GPU VRAM scanout path");
	CHECK(rep_bg.composited_crc32 != 0, "expected non-zero scanout CRC32");

	/* Open a real Vulkan ICD client (second app) and render a 3D VRAM VkImage */
	setenv("RENKU_VENUS_SOCKET", socket_path, 1);

	VkApplicationInfo app = { 0 };
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "venus_kms_m4_test";
	app.apiVersion = VK_API_VERSION_1_3;

	VkInstanceCreateInfo ici = { 0 };
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;

	VkInstance inst = NULL;
	CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS, "vkCreateInstance failed");

	uint32_t pdev_cnt = 1;
	VkPhysicalDevice pdev = NULL;
	CHECK(vkEnumeratePhysicalDevices(inst, &pdev_cnt, &pdev) == VK_SUCCESS && pdev_cnt == 1,
		"vkEnumeratePhysicalDevices failed");

	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(pdev, &props);
	printf("  Active Vulkan GPU: %s\n", props.deviceName);

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { 0 };
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;

	VkDeviceCreateInfo dci = { 0 };
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;

	VkDevice dev = NULL;
	CHECK(vkCreateDevice(pdev, &dci, NULL, &dev) == VK_SUCCESS, "vkCreateDevice failed");

	VkQueue queue = NULL;
	vkGetDeviceQueue(dev, 0, 0, &queue);

	/* Create 320x240 DEVICE_LOCAL VRAM 3D render target */
	const uint32_t OW = 320, OH = 240;
	VkImageCreateInfo imci = { 0 };
	imci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imci.imageType = VK_IMAGE_TYPE_2D;
	imci.format = VK_FORMAT_B8G8R8A8_UNORM;
	imci.extent.width = OW;
	imci.extent.height = OH;
	imci.extent.depth = 1;
	imci.mipLevels = 1;
	imci.arrayLayers = 1;
	imci.samples = VK_SAMPLE_COUNT_1_BIT;
	imci.tiling = VK_IMAGE_TILING_OPTIMAL;
	imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	imci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkImage vram_img = VK_NULL_HANDLE;
	CHECK(vkCreateImage(dev, &imci, NULL, &vram_img) == VK_SUCCESS, "vkCreateImage failed");

	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(dev, vram_img, &mr);
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(pdev, &mp);
	uint32_t mem_idx = find_mem_type(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mem_idx == UINT32_MAX)
		mem_idx = find_mem_type(&mp, mr.memoryTypeBits, 0);
	CHECK(mem_idx != UINT32_MAX, "no suitable VRAM memory type");

	VkMemoryAllocateInfo mai = { 0 };
	mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	mai.allocationSize = mr.size;
	mai.memoryTypeIndex = mem_idx;
	VkDeviceMemory img_mem = VK_NULL_HANDLE;
	CHECK(vkAllocateMemory(dev, &mai, NULL, &img_mem) == VK_SUCCESS, "vkAllocateMemory failed");
	CHECK(vkBindImageMemory(dev, vram_img, img_mem, 0) == VK_SUCCESS, "vkBindImageMemory failed");

	VkImageViewCreateInfo ivci = { 0 };
	ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	ivci.image = vram_img;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	VkImageView view = VK_NULL_HANDLE;
	CHECK(vkCreateImageView(dev, &ivci, NULL, &view) == VK_SUCCESS, "vkCreateImageView failed");

	/* Render pass clears VRAM image to vibrant coral-red & transitions to TRANSFER_SRC_OPTIMAL */
	VkAttachmentDescription att = { 0 };
	att.format = VK_FORMAT_B8G8R8A8_UNORM;
	att.samples = VK_SAMPLE_COUNT_1_BIT;
	att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

	VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription subp = { 0 };
	subp.colorAttachmentCount = 1;
	subp.pColorAttachments = &cref;

	VkRenderPassCreateInfo rpci = { 0 };
	rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpci.attachmentCount = 1;
	rpci.pAttachments = &att;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &subp;
	VkRenderPass rp = VK_NULL_HANDLE;
	CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp) == VK_SUCCESS, "vkCreateRenderPass failed");

	VkFramebufferCreateInfo fbci = { 0 };
	fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	fbci.renderPass = rp;
	fbci.attachmentCount = 1;
	fbci.pAttachments = &view;
	fbci.width = OW;
	fbci.height = OH;
	fbci.layers = 1;
	VkFramebuffer vfb = VK_NULL_HANDLE;
	CHECK(vkCreateFramebuffer(dev, &fbci, NULL, &vfb) == VK_SUCCESS, "vkCreateFramebuffer failed");

	VkCommandPoolCreateInfo cpci = { 0 };
	cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	VkCommandPool cpool = VK_NULL_HANDLE;
	CHECK(vkCreateCommandPool(dev, &cpci, NULL, &cpool) == VK_SUCCESS, "vkCreateCommandPool failed");

	VkCommandBufferAllocateInfo cbai = { 0 };
	cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	cbai.commandPool = cpool;
	cbai.commandBufferCount = 1;
	VkCommandBuffer cb = NULL;
	CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS, "vkAllocateCommandBuffers failed");

	VkCommandBufferBeginInfo cbbi = { 0 };
	cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	CHECK(vkBeginCommandBuffer(cb, &cbbi) == VK_SUCCESS, "vkBeginCommandBuffer failed");

	VkClearValue clear;
	memset(&clear, 0, sizeof(clear));
	clear.color.float32[0] = 0.95f;
	clear.color.float32[1] = 0.25f;
	clear.color.float32[2] = 0.10f;
	clear.color.float32[3] = 1.0f;

	VkRenderPassBeginInfo rpbi = { 0 };
	rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rpbi.renderPass = rp;
	rpbi.framebuffer = vfb;
	rpbi.renderArea.extent.width = OW;
	rpbi.renderArea.extent.height = OH;
	rpbi.clearValueCount = 1;
	rpbi.pClearValues = &clear;
	vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdEndRenderPass(cb);
	CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS, "vkEndCommandBuffer failed");

	VkSubmitInfo si = { 0 };
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cb;
	CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "vkQueueSubmit failed");
	CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS, "vkQueueWaitIdle failed");

	/* Now composite the 3D VRAM image directly onto the 2D scanout in GPU VRAM! */
	pf.frame_seq = 2;
	pf.overlay_count = 1;
	pf.overlays[0].vk_image_id = (uint32_t)vram_img;
	pf.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_VRAM_VK;
	pf.overlays[0].dst_x = 200;
	pf.overlays[0].dst_y = 120;
	pf.overlays[0].dst_w = OW;
	pf.overlays[0].dst_h = OH;
	pf.overlays[0].src_w = OW;
	pf.overlays[0].src_h = OH;

	struct venus_rsp_kms_present_frame rep_3d;
	rc = venus_client_kms_present_frame(vc, &pf, &rep_3d);
	CHECK(rc == 0, "Mode-B VRAM composite present failed");
	CHECK(rep_3d.overlays_composited == 1, "expected 1 VRAM overlay composited");
	CHECK(rep_3d.used_vram_gpu == 1, "expected GPU VRAM compositor");
	CHECK(rep_3d.composited_crc32 != rep_bg.composited_crc32,
		"composited 2D+3D CRC must differ from 2D-only CRC");

	/* Dirty-rect 2D desktop update outside overlay (16x16 bright green patch) */
	for (uint32_t y = 16; y < 32; y++) {
		for (uint32_t x = 16; x < 32; x++)
			pix[y * W + x] = 0xFF00FF40U;
	}
	pf.frame_seq = 3;
	pf.dirty_x = 16;
	pf.dirty_y = 16;
	pf.dirty_w = 16;
	pf.dirty_h = 16;

	struct venus_rsp_kms_present_frame rep_dirty;
	rc = venus_client_kms_present_frame(vc, &pf, &rep_dirty);
	CHECK(rc == 0, "dirty-rect Mode-B present failed");
	CHECK(rep_dirty.overlays_composited == 1, "expected 1 overlay on dirty present");
	CHECK(rep_dirty.composited_crc32 != rep_3d.composited_crc32,
		"dirty-rect 2D update must change scanout CRC");

	/* Benchmark 60 frames of true zero-readback Mode-B compositing (flags = 0) */
	pf.flags = 0;
	pf.dirty_x = 16;
	pf.dirty_y = 16;
	pf.dirty_w = 64;
	pf.dirty_h = 64;
	const int N = 60;
	double t0 = now_sec();
	for (int f = 0; f < N; f++) {
		pf.frame_seq = (uint64_t)(4 + f);
		struct venus_rsp_kms_present_frame rep_fast;
		rc = venus_client_kms_present_frame(vc, &pf, &rep_fast);
		CHECK(rc == 0, "zero-readback Mode-B frame failed");
		CHECK(rep_fast.overlays_composited == 1, "expected 1 overlay in fast loop");
	}
	double dt = now_sec() - t0;
	printf("  Mode-B Zero-Readback 1280x720 + 3D VRAM overlay: %d frames in %.3fs (%.1f FPS)\n",
		N, dt, (dt > 0.0) ? ((double)N / dt) : 0.0);
	printf("  CRCs: bg=0x%08x  bg+3D=0x%08x  dirty+3D=0x%08x\n",
		rep_bg.composited_crc32, rep_3d.composited_crc32, rep_dirty.composited_crc32);

	/* Cleanup Vulkan client */
	vkFreeCommandBuffers(dev, cpool, 1, &cb);
	vkDestroyCommandPool(dev, cpool, NULL);
	vkDestroyFramebuffer(dev, vfb, NULL);
	vkDestroyRenderPass(dev, rp, NULL);
	vkDestroyImageView(dev, view, NULL);
	vkDestroyImage(dev, vram_img, NULL);
	vkFreeMemory(dev, img_mem, NULL);
	vkDestroyDevice(dev, NULL);
	vkDestroyInstance(inst, NULL);
	venus_client_blob_destroy(vc, ctx_id, &fb);

	printf("  [PASS] Mode-B Zero-Readback 2D + 3D VRAM Compositing\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 3: Host Suspend / Resume GPU Quiescing                                */
/* -------------------------------------------------------------------------- */

static int
test_power_suspend_resume(struct venus_client *vc, uint32_t ctx_id)
{
	printf("[TEST 3] Host suspend/resume GPU quiescing...\n");
	struct venus_blob fb;
	int rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE, 3001, 640U * 480U * 4U, &fb);
	CHECK(rc == 0, "power test fb create failed");
	memset(fb.host_ptr, 0x44, 640U * 480U * 4U);

	struct venus_rsp_power_state prsp;
	rc = venus_client_power_state(vc, VENUS_POWER_CMD_SUSPEND, &prsp);
	CHECK(rc == 0, "power_state(SUSPEND) failed");
	CHECK(prsp.suspended == 1, "expected suspended=1");

	/* Presents while quiesced must fail with VENUS_ERR_AGAIN */
	struct venus_cmd_kms_present_frame pf;
	memset(&pf, 0, sizeof(pf));
	pf.desktop_resource_id = fb.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb.shm_offset;
	pf.desktop_width = 640;
	pf.desktop_height = 480;
	pf.desktop_stride = 640U * 4U;
	pf.frame_seq = 100;

	struct venus_rsp_kms_present_frame rep;
	rc = venus_client_kms_present_frame(vc, &pf, &rep);
	CHECK(rc == VENUS_ERR_AGAIN, "expected VENUS_ERR_AGAIN while GPU quiesced");

	rc = venus_client_power_state(vc, VENUS_POWER_CMD_RESUME, &prsp);
	CHECK(rc == 0, "power_state(RESUME) failed");
	CHECK(prsp.suspended == 0, "expected suspended=0 after resume");

	pf.frame_seq = 101;
	rc = venus_client_kms_present_frame(vc, &pf, &rep);
	CHECK(rc == 0, "present after resume failed");

	venus_client_blob_destroy(vc, ctx_id, &fb);
	printf("  [PASS] Host suspend/resume GPU quiescing\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 4: gpu_microvm ACPI VFCT Forwarding & BDF Auto-Patching               */
/* -------------------------------------------------------------------------- */

static uint32_t
rd32_le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
		| ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64_le(const uint8_t *p)
{
	return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

static void
wr32_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static int
test_acpi_vfct_forwarding(const char *real_vfct_path)
{
	printf("[TEST 4] gpu_microvm ACPI VFCT table injection & BDF patching...\n");

	const uint64_t ram_size = 32ULL * 1024ULL * 1024ULL;
	uint8_t *ram = (uint8_t *)calloc(1, (size_t)ram_size);
	CHECK(ram != NULL, "guest RAM alloc failed");

	uint8_t bz[4096];
	memset(bz, 0, sizeof(bz));
	bz[0x1F1] = 4;
	memcpy(bz + 0x202, "HdrS", 4);
	bz[0x206] = 0x0F;
	bz[0x207] = 0x02;

	struct linux_boot_info info;
	int rc = linux_boot_prepare(ram, ram_size, 1, bz, sizeof(bz),
		NULL, 0, "console=ttyS0", &info);
	CHECK(rc == 0, "linux_boot_prepare failed");
	CHECK(info.acpi_extra_cursor_gpa == MICROVM_ACPI_EXTRA_GPA,
		"initial acpi_extra_cursor_gpa mismatch");

	uint8_t *vfct = NULL;
	size_t vfct_len = 0;
	bool used_real = false;
	if (real_vfct_path != NULL) {
		int fd = open(real_vfct_path, O_RDONLY);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0 && st.st_size >= 76 && st.st_size <= 120000) {
				vfct = (uint8_t *)malloc((size_t)st.st_size);
				if (vfct != NULL) {
					ssize_t n = read(fd, vfct, (size_t)st.st_size);
					if (n == st.st_size) {
						vfct_len = (size_t)st.st_size;
						used_real = true;
					}
				}
			}
			close(fd);
		}
	}
	if (!used_real) {
		free(vfct);
		vfct_len = 256;
		vfct = (uint8_t *)calloc(1, vfct_len);
		CHECK(vfct != NULL, "synthetic VFCT alloc failed");
		memcpy(vfct, "VFCT", 4);
		wr32_le(vfct + 4, (uint32_t)vfct_len);
		vfct[8] = 1;
		wr32_le(vfct + 52, 0x4CU);
		wr32_le(vfct + 0x4C + 0, 0x11U);
		wr32_le(vfct + 0x4C + 4, 0x00U);
		wr32_le(vfct + 0x4C + 8, 0x00U);
		vfct[9] = acpi_checksum(vfct, vfct_len);
	}

	rc = linux_boot_patch_vfct_bdf(vfct, vfct_len, 0x00, 0x02, 0x00);
	CHECK(rc == 0, "linux_boot_patch_vfct_bdf failed");
	CHECK(acpi_checksum(vfct, rd32_le(vfct + 4)) == 0, "patched VFCT checksum non-zero");

	rc = linux_boot_add_acpi_table(ram, ram_size, &info, vfct, vfct_len);
	CHECK(rc == 0, "linux_boot_add_acpi_table failed");

	const uint8_t *xsdt = ram + MICROVM_ACPI_XSDT_GPA;
	uint32_t xsdt_len = rd32_le(xsdt + 4);
	CHECK(xsdt_len == 36U + 3U * 8U, "XSDT should now hold 3 entries");
	CHECK(acpi_checksum(xsdt, xsdt_len) == 0, "XSDT checksum invalid after VFCT add");

	uint64_t vfct_gpa = rd64_le(xsdt + 36U + 16U);
	CHECK(vfct_gpa == MICROVM_ACPI_EXTRA_GPA, "VFCT GPA mismatch");
	const uint8_t *guest_vfct = ram + vfct_gpa;
	CHECK(memcmp(guest_vfct, "VFCT", 4) == 0, "guest VFCT signature mismatch");
	uint32_t voff = rd32_le(guest_vfct + 52);
	CHECK(rd32_le(guest_vfct + voff + 0) == 0U &&
		rd32_le(guest_vfct + voff + 4) == 2U &&
		rd32_le(guest_vfct + voff + 8) == 0U,
		"guest VFCT patched BDF must be 00:02.0");
	CHECK(acpi_checksum(guest_vfct, rd32_le(guest_vfct + 4)) == 0,
		"guest VFCT checksum invalid");

	printf("  Injected %s VFCT (%zu bytes) at GPA 0x%llx -> guest BDF 00:02.0\n",
		used_real ? "real host" : "synthetic", vfct_len,
		(unsigned long long)vfct_gpa);

	free(vfct);
	free(ram);
	printf("  [PASS] gpu_microvm ACPI VFCT injection & BDF patching\n");
	return 0;
}


int
main(int argc, char **argv)
{
	const char *guestd_path = NULL;
	const char *socket_path = NULL;
	const char *vfct_path = NULL;

	static const struct option opts[] = {
		{ "guestd", required_argument, NULL, 'g' },
		{ "socket", required_argument, NULL, 's' },
		{ "vfct", required_argument, NULL, 'f' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "g:s:f:", opts, NULL)) != -1) {
		switch (opt) {
			case 'g': guestd_path = optarg; break;
			case 's': socket_path = optarg; break;
			case 'f': vfct_path = optarg; break;
			default: return 1;
		}
	}

	char tmp_sock[128];
	pid_t child = -1;
	if (socket_path == NULL) {
		if (guestd_path == NULL) {
			fprintf(stderr, "Usage: %s --guestd <path> [--vfct <path>]\n", argv[0]);
			return 1;
		}
		snprintf(tmp_sock, sizeof(tmp_sock), "/tmp/venus_m4_%d.sock", (int)getpid());
		unlink(tmp_sock);
		socket_path = tmp_sock;

		child = fork();
		if (child == 0) {
			execl(guestd_path, guestd_path,
				"--loopback", socket_path,
				"--shm-mb", "32",
				"--hardware-vk",
				(char *)NULL);
			_exit(127);
		}
		if (child < 0) {
			perror("fork");
			return 1;
		}

		bool ready = false;
		for (int i = 0; i < 100; i++) {
			struct stat st;
			if (stat(socket_path, &st) == 0) {
				ready = true;
				break;
			}
			struct timespec ts = { 0, 50000000L };
			nanosleep(&ts, NULL);
		}
		if (!ready) {
			fprintf(stderr, "venus_guestd did not create socket '%s'\n", socket_path);
			kill(child, SIGTERM);
			waitpid(child, NULL, 0);
			return 1;
		}
	}

	struct venus_client *vc = NULL;
	int rc = venus_client_connect_ex(socket_path, "venus_kms_m4_test",
		VENUS_CHAN_CLASS_KMS_REALTIME, &vc);
	if (rc != 0 || vc == NULL) {
		fprintf(stderr, "venus_client_connect('%s') failed: %s\n",
			socket_path, venus_strerror(rc));
		if (child > 0) {
			kill(child, SIGTERM);
			waitpid(child, NULL, 0);
			unlink(socket_path);
		}
		return 1;
	}

	uint32_t ctx_id = 0;
	rc = venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "kms_test", &ctx_id);
	if (rc != 0) {
		fprintf(stderr, "venus_client_ctx_create failed: %s\n", venus_strerror(rc));
		g_failures++;
	} else {
		if (test_kms_config_and_cursor(vc, ctx_id) == 0 &&
		    test_mode_b_vram_compositing(vc, ctx_id, socket_path) == 0 &&
		    test_power_suspend_resume(vc, ctx_id) == 0) {
			(void)test_acpi_vfct_forwarding(vfct_path);
		}
		venus_client_ctx_destroy(vc, ctx_id);
	}

	venus_client_disconnect(vc);

	if (child > 0) {
		kill(child, SIGTERM);
		waitpid(child, NULL, 0);
		unlink(socket_path);
	}

	if (g_failures == 0) {
		printf("\nAll Milestone 4 Mode-B KMS & VFCT tests PASSED!\n");
		return 0;
	}
	fprintf(stderr, "\nMilestone 4 tests FAILED (%d failures)\n", g_failures);
	return 1;
}
