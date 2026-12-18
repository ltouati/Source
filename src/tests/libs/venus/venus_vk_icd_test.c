/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * End-to-end verification suite for RenkuOS Milestone 3:
 *  - Khronos Vulkan ICD loader negotiation & proc dispatch
 *  - Physical device / memory / queue / extension queries
 *  - SPIR-V 1.0 Compute pipeline dispatch + coherent memory readback
 *  - SPIR-V 1.0 Graphics pipeline + Mode-A VK_KHR_swapchain present
 *  - Mesa Venus / Zink winsys adapter (venus_mesa_winsys.h)
 *  - Malformed RVKS wire protocol bounds & error handling
 *
 * Usage:
 *   venus_vk_icd_test --guestd /path/to/venus_guestd
 *   venus_vk_icd_test --socket /path/to/existing.sock
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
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
#include <graphics/venus/venus_mesa_winsys.h>
#include <graphics/venus/venus_vk_icd.h>
#include <graphics/venus/venus_vk_wire.h>

static int g_failures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
		g_failures++; \
		return -1; \
	} \
} while (0)

/* Minimal SPIR-V 1.0 compute shader: data[i] = data[i] * 2u + 7u */
static const uint32_t kTestComputeSpv[142] = {
	0x07230203U, 0x00010000U, 0x00000000U, 0x00000018U, 0x00000000U, 0x00020011U,
	0x00000001U, 0x0003000eU, 0x00000000U, 0x00000001U, 0x0006000fU, 0x00000005U,
	0x00000003U, 0x6e69616dU, 0x00000000U, 0x00000007U, 0x00060010U, 0x00000003U,
	0x00000011U, 0x00000040U, 0x00000001U, 0x00000001U, 0x00040047U, 0x00000007U,
	0x0000000bU, 0x0000001cU, 0x00040047U, 0x00000008U, 0x00000006U, 0x00000004U,
	0x00030047U, 0x00000009U, 0x00000003U, 0x00050048U, 0x00000009U, 0x00000000U,
	0x00000023U, 0x00000000U, 0x00040047U, 0x0000000bU, 0x00000022U, 0x00000000U,
	0x00040047U, 0x0000000bU, 0x00000021U, 0x00000000U, 0x00020013U, 0x00000001U,
	0x00030021U, 0x00000002U, 0x00000001U, 0x00040015U, 0x00000004U, 0x00000020U,
	0x00000000U, 0x00040017U, 0x00000005U, 0x00000004U, 0x00000003U, 0x00040020U,
	0x00000006U, 0x00000001U, 0x00000005U, 0x0004003bU, 0x00000006U, 0x00000007U,
	0x00000001U, 0x0003001dU, 0x00000008U, 0x00000004U, 0x0003001eU, 0x00000009U,
	0x00000008U, 0x00040020U, 0x0000000aU, 0x00000002U, 0x00000009U, 0x0004003bU,
	0x0000000aU, 0x0000000bU, 0x00000002U, 0x0004002bU, 0x00000004U, 0x0000000cU,
	0x00000000U, 0x0004002bU, 0x00000004U, 0x0000000dU, 0x00000002U, 0x0004002bU,
	0x00000004U, 0x0000000eU, 0x00000007U, 0x00040020U, 0x0000000fU, 0x00000002U,
	0x00000004U, 0x00040020U, 0x00000017U, 0x00000001U, 0x00000004U, 0x00050036U,
	0x00000001U, 0x00000003U, 0x00000000U, 0x00000002U, 0x000200f8U, 0x00000010U,
	0x00050041U, 0x00000017U, 0x00000011U, 0x00000007U, 0x0000000cU, 0x0004003dU,
	0x00000004U, 0x00000012U, 0x00000011U, 0x00060041U, 0x0000000fU, 0x00000013U,
	0x0000000bU, 0x0000000cU, 0x00000012U, 0x0004003dU, 0x00000004U, 0x00000014U,
	0x00000013U, 0x00050084U, 0x00000004U, 0x00000015U, 0x00000014U, 0x0000000dU,
	0x00050080U, 0x00000004U, 0x00000016U, 0x00000015U, 0x0000000eU, 0x0003003eU,
	0x00000013U, 0x00000016U, 0x000100fdU, 0x00010038U,
};

/* Minimal SPIR-V 1.0 vertex & fragment shaders (mat4 push constant MVP) */
static const uint32_t kTestVertSpv[186] = {
	0x07230203U, 0x00010000U, 0x00000000U, 0x00000028U, 0x00000000U, 0x00020011U,
	0x00000001U, 0x0003000eU, 0x00000000U, 0x00000001U, 0x0009000fU, 0x00000000U,
	0x00000003U, 0x6e69616dU, 0x00000000U, 0x0000000cU, 0x0000000eU, 0x0000000fU,
	0x00000011U, 0x00040047U, 0x0000000cU, 0x0000000bU, 0x00000000U, 0x00040047U,
	0x0000000eU, 0x0000001eU, 0x00000000U, 0x00040047U, 0x0000000fU, 0x0000001eU,
	0x00000001U, 0x00040047U, 0x00000011U, 0x0000001eU, 0x00000000U, 0x00030047U,
	0x00000012U, 0x00000002U, 0x00040048U, 0x00000012U, 0x00000000U, 0x00000005U,
	0x00050048U, 0x00000012U, 0x00000000U, 0x00000023U, 0x00000000U, 0x00050048U,
	0x00000012U, 0x00000000U, 0x00000007U, 0x00000010U, 0x00020013U, 0x00000001U,
	0x00030021U, 0x00000002U, 0x00000001U, 0x00030016U, 0x00000004U, 0x00000020U,
	0x00040017U, 0x00000005U, 0x00000004U, 0x00000003U, 0x00040017U, 0x00000006U,
	0x00000004U, 0x00000004U, 0x00040018U, 0x00000007U, 0x00000006U, 0x00000004U,
	0x00040015U, 0x00000009U, 0x00000020U, 0x00000001U, 0x0004002bU, 0x00000004U,
	0x00000008U, 0x3f800000U, 0x0004002bU, 0x00000009U, 0x0000000aU, 0x00000000U,
	0x00040020U, 0x0000000bU, 0x00000003U, 0x00000006U, 0x0004003bU, 0x0000000bU,
	0x0000000cU, 0x00000003U, 0x00040020U, 0x0000000dU, 0x00000001U, 0x00000005U,
	0x0004003bU, 0x0000000dU, 0x0000000eU, 0x00000001U, 0x0004003bU, 0x0000000dU,
	0x0000000fU, 0x00000001U, 0x00040020U, 0x00000010U, 0x00000003U, 0x00000005U,
	0x0004003bU, 0x00000010U, 0x00000011U, 0x00000003U, 0x0003001eU, 0x00000012U,
	0x00000007U, 0x00040020U, 0x00000013U, 0x00000009U, 0x00000012U, 0x0004003bU,
	0x00000013U, 0x00000014U, 0x00000009U, 0x00040020U, 0x00000015U, 0x00000009U,
	0x00000007U, 0x00050036U, 0x00000001U, 0x00000003U, 0x00000000U, 0x00000002U,
	0x000200f8U, 0x00000016U, 0x0004003dU, 0x00000005U, 0x00000017U, 0x0000000eU,
	0x00050051U, 0x00000004U, 0x00000018U, 0x00000017U, 0x00000000U, 0x00050051U,
	0x00000004U, 0x00000019U, 0x00000017U, 0x00000001U, 0x00050051U, 0x00000004U,
	0x0000001aU, 0x00000017U, 0x00000002U, 0x00070050U, 0x00000006U, 0x0000001bU,
	0x00000018U, 0x00000019U, 0x0000001aU, 0x00000008U, 0x00050041U, 0x00000015U,
	0x0000001cU, 0x00000014U, 0x0000000aU, 0x0004003dU, 0x00000007U, 0x0000001dU,
	0x0000001cU, 0x00050091U, 0x00000006U, 0x0000001eU, 0x0000001dU, 0x0000001bU,
	0x0003003eU, 0x0000000cU, 0x0000001eU, 0x0004003dU, 0x00000005U, 0x0000001fU,
	0x0000000fU, 0x0003003eU, 0x00000011U, 0x0000001fU, 0x000100fdU, 0x00010038U,
};

static const uint32_t kTestFragSpv[102] = {
	0x07230203U, 0x00010000U, 0x00000000U, 0x00000019U, 0x00000000U, 0x00020011U,
	0x00000001U, 0x0003000eU, 0x00000000U, 0x00000001U, 0x0007000fU, 0x00000004U,
	0x00000003U, 0x6e69616dU, 0x00000000U, 0x0000000aU, 0x0000000cU, 0x00030010U,
	0x00000003U, 0x00000007U, 0x00040047U, 0x0000000aU, 0x0000001eU, 0x00000000U,
	0x00040047U, 0x0000000cU, 0x0000001eU, 0x00000000U, 0x00020013U, 0x00000001U,
	0x00030021U, 0x00000002U, 0x00000001U, 0x00030016U, 0x00000004U, 0x00000020U,
	0x00040017U, 0x00000005U, 0x00000004U, 0x00000003U, 0x00040017U, 0x00000006U,
	0x00000004U, 0x00000004U, 0x0004002bU, 0x00000004U, 0x00000008U, 0x3f800000U,
	0x00040020U, 0x00000009U, 0x00000001U, 0x00000005U, 0x0004003bU, 0x00000009U,
	0x0000000aU, 0x00000001U, 0x00040020U, 0x0000000bU, 0x00000003U, 0x00000006U,
	0x0004003bU, 0x0000000bU, 0x0000000cU, 0x00000003U, 0x00050036U, 0x00000001U,
	0x00000003U, 0x00000000U, 0x00000002U, 0x000200f8U, 0x0000000dU, 0x0004003dU,
	0x00000005U, 0x0000000eU, 0x0000000aU, 0x00050051U, 0x00000004U, 0x0000000fU,
	0x0000000eU, 0x00000000U, 0x00050051U, 0x00000004U, 0x00000010U, 0x0000000eU,
	0x00000001U, 0x00050051U, 0x00000004U, 0x00000011U, 0x0000000eU, 0x00000002U,
	0x00070050U, 0x00000006U, 0x00000012U, 0x0000000fU, 0x00000010U, 0x00000011U,
	0x00000008U, 0x0003003eU, 0x0000000cU, 0x00000012U, 0x000100fdU, 0x00010038U,
};

static uint32_t
find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
	VkFlags req)
{
	for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
		if ((bits & (1U << i)) != 0
			&& (mp->memoryTypes[i].propertyFlags & req) == req)
			return i;
	}
	return UINT32_MAX;
}

static int
test_icd_loader_negotiation(void)
{
	printf("[TEST] Khronos ICD loader negotiation & proc dispatch\n");
	uint32_t ver = 7;
	CHECK(vk_icdNegotiateLoaderICDInterfaceVersion(&ver) == VK_SUCCESS,
		"vk_icdNegotiateLoaderICDInterfaceVersion failed");
	CHECK(ver == 5, "negotiated ICD interface version should clamp to 5");
	CHECK(vk_icdNegotiateLoaderICDInterfaceVersion(NULL) == VK_ERROR_INITIALIZATION_FAILED,
		"NULL version pointer should fail");

	CHECK(vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance") != NULL,
		"global vkCreateInstance proc lookup failed");
	CHECK(vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties") != NULL,
		"global vkEnumerateInstanceExtensionProperties lookup failed");
	CHECK(vk_icdGetInstanceProcAddr(NULL, "vkNonExistentFunc") == NULL,
		"unknown proc should return NULL");

	uint32_t ext_count = 0;
	CHECK(vkEnumerateInstanceExtensionProperties(NULL, &ext_count, NULL) == VK_SUCCESS,
		"vkEnumerateInstanceExtensionProperties count query failed");
	CHECK(ext_count >= 2, "expected at least VK_KHR_surface + VK_EXT_headless_surface");
	printf("  [PASS] ICD interface v%u, %u instance extensions\n", ver, ext_count);
	return 0;
}

static int
test_vulkan_compute_and_graphics(void)
{
	printf("[TEST] Vulkan ICD Compute + Graphics + Mode-A Swapchain E2E\n");

	VkApplicationInfo app;
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "venus_vk_icd_test";
	app.apiVersion = VK_API_VERSION_1_0;
	VkInstanceCreateInfo ici;
	memset(&ici, 0, sizeof(ici));
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;

	VkInstance inst = NULL;
	CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS && inst != NULL,
		"vkCreateInstance failed");

	CHECK(vk_icdGetInstanceProcAddr(inst, "vkCreateSwapchainKHR") != NULL,
		"instance proc lookup for vkCreateSwapchainKHR failed");
	CHECK(vk_icdGetInstanceProcAddr(inst, "vkGetRenkuSwapchainFrameEXT") != NULL,
		"instance proc lookup for vkGetRenkuSwapchainFrameEXT failed");

	uint32_t pd_cnt = 0;
	CHECK(vkEnumeratePhysicalDevices(inst, &pd_cnt, NULL) == VK_SUCCESS && pd_cnt == 1,
		"vkEnumeratePhysicalDevices count != 1");
	VkPhysicalDevice phys = NULL;
	CHECK(vkEnumeratePhysicalDevices(inst, &pd_cnt, &phys) == VK_SUCCESS && phys != NULL,
		"vkEnumeratePhysicalDevices handle query failed");

	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceProperties(phys, &props);
	vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	CHECK(props.deviceName[0] != '\0', "deviceName empty");
	CHECK(mp.memoryTypeCount > 0 && mp.memoryHeapCount > 0, "memory properties empty");

	uint32_t qf_cnt = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_cnt, NULL);
	CHECK(qf_cnt >= 1, "no queue families");
	VkQueueFamilyProperties qfp;
	qf_cnt = 1;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_cnt, &qfp);
	CHECK((qfp.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
		== (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT),
		"queue family missing graphics/compute flags");

	uint32_t dev_ext_cnt = 0;
	CHECK(vkEnumerateDeviceExtensionProperties(phys, NULL, &dev_ext_cnt, NULL) == VK_SUCCESS
		&& dev_ext_cnt >= 1, "device extension query failed");

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci;
	memset(&qci, 0, sizeof(qci));
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	VkDeviceCreateInfo dci;
	memset(&dci, 0, sizeof(dci));
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;

	VkDevice dev = NULL;
	VkQueue queue = NULL;
	CHECK(vkCreateDevice(phys, &dci, NULL, &dev) == VK_SUCCESS && dev != NULL,
		"vkCreateDevice failed");
	CHECK(vkGetDeviceProcAddr(dev, "vkCmdDispatch") != NULL,
		"vkGetDeviceProcAddr(vkCmdDispatch) failed");
	vkGetDeviceQueue(dev, 0, 0, &queue);
	CHECK(queue != NULL, "vkGetDeviceQueue returned NULL");

	VkCommandPool pool = 0;
	VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };
	CHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool) == VK_SUCCESS,
		"vkCreateCommandPool failed");

	/* --- Part A: SPIR-V Compute Pipeline (512 uint32s) --- */
	const uint32_t N = 512;
	VkBuffer cbuf = 0;
	VkDeviceMemory cmem = 0;
	VkBufferCreateInfo bci;
	memset(&bci, 0, sizeof(bci));
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = N * sizeof(uint32_t);
	bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	CHECK(vkCreateBuffer(dev, &bci, NULL, &cbuf) == VK_SUCCESS, "vkCreateBuffer failed");

	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(dev, cbuf, &mr);
	uint32_t mt = find_mem_type(&mp, mr.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	CHECK(mt != UINT32_MAX, "no host-visible coherent memory type");
	VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
	CHECK(vkAllocateMemory(dev, &mai, NULL, &cmem) == VK_SUCCESS, "vkAllocateMemory failed");
	CHECK(vkBindBufferMemory(dev, cbuf, cmem, 0) == VK_SUCCESS, "vkBindBufferMemory failed");

	uint32_t *ptr = NULL;
	CHECK(vkMapMemory(dev, cmem, 0, bci.size, 0, (void **)&ptr) == VK_SUCCESS && ptr != NULL,
		"vkMapMemory failed");
	for (uint32_t i = 0; i < N; i++)
		ptr[i] = i + 100U;
	VkMappedMemoryRange mmr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, cmem, 0, bci.size };
	CHECK(vkFlushMappedMemoryRanges(dev, 1, &mmr) == VK_SUCCESS,
		"vkFlushMappedMemoryRanges failed");

	VkShaderModule cs = 0;
	VkShaderModuleCreateInfo csci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		NULL, 0, sizeof(kTestComputeSpv), kTestComputeSpv };
	CHECK(vkCreateShaderModule(dev, &csci, NULL, &cs) == VK_SUCCESS,
		"compute vkCreateShaderModule failed");

	VkDescriptorSetLayoutBinding dslb = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_COMPUTE_BIT, NULL };
	VkDescriptorSetLayoutCreateInfo dslci = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &dslb };
	VkDescriptorSetLayout dsl = 0;
	CHECK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl) == VK_SUCCESS,
		"vkCreateDescriptorSetLayout failed");

	VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
	VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		NULL, 0, 1, 1, &dps };
	VkDescriptorPool dp = 0;
	CHECK(vkCreateDescriptorPool(dev, &dpci, NULL, &dp) == VK_SUCCESS,
		"vkCreateDescriptorPool failed");

	VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		NULL, dp, 1, &dsl };
	VkDescriptorSet ds = 0;
	CHECK(vkAllocateDescriptorSets(dev, &dsai, &ds) == VK_SUCCESS,
		"vkAllocateDescriptorSets failed");

	VkDescriptorBufferInfo dbi = { cbuf, 0, bci.size };
	VkWriteDescriptorSet wds;
	memset(&wds, 0, sizeof(wds));
	wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	wds.dstSet = ds;
	wds.dstBinding = 0;
	wds.descriptorCount = 1;
	wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	wds.pBufferInfo = &dbi;
	vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

	VkPipelineLayoutCreateInfo plci;
	memset(&plci, 0, sizeof(plci));
	plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plci.setLayoutCount = 1;
	plci.pSetLayouts = &dsl;
	VkPipelineLayout cpl = 0;
	CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &cpl) == VK_SUCCESS,
		"compute vkCreatePipelineLayout failed");

	VkComputePipelineCreateInfo cp_ci;
	memset(&cp_ci, 0, sizeof(cp_ci));
	cp_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	cp_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cp_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cp_ci.stage.module = cs;
	cp_ci.stage.pName = "main";
	cp_ci.layout = cpl;
	VkPipeline cpipe = 0;
	CHECK(vkCreateComputePipelines(dev, 0, 1, &cp_ci, NULL, &cpipe) == VK_SUCCESS,
		"vkCreateComputePipelines failed");

	VkCommandBuffer cmd = NULL;
	VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
	CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS,
		"vkAllocateCommandBuffers failed");

	VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
	CHECK(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS, "vkBeginCommandBuffer failed");
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &ds, 0, NULL);
	vkCmdDispatch(cmd, N / 64U, 1, 1);
	CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS, "vkEndCommandBuffer failed");

	VkFence fence = 0;
	VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
	CHECK(vkCreateFence(dev, &fci, NULL, &fence) == VK_SUCCESS, "vkCreateFence failed");
	VkSubmitInfo si;
	memset(&si, 0, sizeof(si));
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	CHECK(vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS, "compute vkQueueSubmit failed");
	CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS,
		"vkWaitForFences failed");
	CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &mmr) == VK_SUCCESS,
		"vkInvalidateMappedMemoryRanges failed");

	for (uint32_t i = 0; i < N; i++) {
		uint32_t expect = (i + 100U) * 2U + 7U;
		if (ptr[i] != expect) {
			fprintf(stderr, "  [FAIL] compute mismatch at [%u]: got %u expected %u\n",
				i, ptr[i], expect);
			g_failures++;
			return -1;
		}
	}
	vkUnmapMemory(dev, cmem);
	vkDestroyPipeline(dev, cpipe, NULL);
	vkDestroyPipelineLayout(dev, cpl, NULL);
	vkDestroyDescriptorPool(dev, dp, NULL);
	vkDestroyDescriptorSetLayout(dev, dsl, NULL);
	vkDestroyShaderModule(dev, cs, NULL);
	vkDestroyBuffer(dev, cbuf, NULL);
	vkFreeMemory(dev, cmem, NULL);
	printf("  [PASS] SPIR-V compute verified (%u/%u elements on '%s')\n",
		N, N, props.deviceName);

	/* --- Part B: SPIR-V Graphics Pipeline + Mode-A Swapchain Present --- */
	const uint32_t W = 128, H = 96;
	VkSurfaceKHR surface = 0;
	VkHeadlessSurfaceCreateInfoEXT hsci = {
		VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, NULL, 0 };
	CHECK(vkCreateHeadlessSurfaceEXT(inst, &hsci, NULL, &surface) == VK_SUCCESS,
		"vkCreateHeadlessSurfaceEXT failed");

	VkSwapchainCreateInfoKHR swci;
	memset(&swci, 0, sizeof(swci));
	swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swci.surface = surface;
	swci.minImageCount = 2;
	swci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
	swci.imageExtent.width = W;
	swci.imageExtent.height = H;
	swci.imageArrayLayers = 1;
	swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	VkSwapchainKHR swapchain = 0;
	CHECK(vkCreateSwapchainKHR(dev, &swci, NULL, &swapchain) == VK_SUCCESS,
		"vkCreateSwapchainKHR failed");

	uint32_t img_cnt = 4;
	VkImage sc_imgs[4] = { 0 };
	VkImageView sc_views[4] = { 0 };
	VkFramebuffer sc_fbs[4] = { 0 };
	CHECK(vkGetSwapchainImagesKHR(dev, swapchain, &img_cnt, sc_imgs) == VK_SUCCESS
		&& img_cnt == 2, "vkGetSwapchainImagesKHR failed");

	VkAttachmentDescription att;
	memset(&att, 0, sizeof(att));
	att.format = VK_FORMAT_B8G8R8A8_UNORM;
	att.samples = VK_SAMPLE_COUNT_1_BIT;
	att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sub;
	memset(&sub, 0, sizeof(sub));
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.colorAttachmentCount = 1;
	sub.pColorAttachments = &ref;
	VkRenderPassCreateInfo rpci;
	memset(&rpci, 0, sizeof(rpci));
	rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpci.attachmentCount = 1;
	rpci.pAttachments = &att;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &sub;
	VkRenderPass rp = 0;
	CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp) == VK_SUCCESS,
		"vkCreateRenderPass failed");

	for (uint32_t i = 0; i < img_cnt; i++) {
		VkImageViewCreateInfo ivci;
		memset(&ivci, 0, sizeof(ivci));
		ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ivci.image = sc_imgs[i];
		ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.subresourceRange.levelCount = 1;
		ivci.subresourceRange.layerCount = 1;
		CHECK(vkCreateImageView(dev, &ivci, NULL, &sc_views[i]) == VK_SUCCESS,
			"vkCreateImageView failed");

		VkFramebufferCreateInfo fbci;
		memset(&fbci, 0, sizeof(fbci));
		fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbci.renderPass = rp;
		fbci.attachmentCount = 1;
		fbci.pAttachments = &sc_views[i];
		fbci.width = W;
		fbci.height = H;
		fbci.layers = 1;
		CHECK(vkCreateFramebuffer(dev, &fbci, NULL, &sc_fbs[i]) == VK_SUCCESS,
			"vkCreateFramebuffer failed");
	}

	/* Single large colored triangle covering screen center */
	const float tri_verts[3 * 6] = {
		 0.0f,  0.8f, 0.5f,   1.0f, 0.0f, 0.0f,
		-0.8f, -0.8f, 0.5f,   0.0f, 1.0f, 0.0f,
		 0.8f, -0.8f, 0.5f,   0.0f, 0.0f, 1.0f,
	};
	VkBuffer vbo = 0;
	VkDeviceMemory vmem = 0;
	VkBufferCreateInfo vbci;
	memset(&vbci, 0, sizeof(vbci));
	vbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	vbci.size = sizeof(tri_verts);
	vbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	CHECK(vkCreateBuffer(dev, &vbci, NULL, &vbo) == VK_SUCCESS, "vbo create failed");
	vkGetBufferMemoryRequirements(dev, vbo, &mr);
	mt = find_mem_type(&mp, mr.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	CHECK(mt != UINT32_MAX, "vbo mem type not found");
	VkMemoryAllocateInfo vmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
	CHECK(vkAllocateMemory(dev, &vmai, NULL, &vmem) == VK_SUCCESS, "vbo alloc failed");
	CHECK(vkBindBufferMemory(dev, vbo, vmem, 0) == VK_SUCCESS, "vbo bind failed");
	void *vptr = NULL;
	CHECK(vkMapMemory(dev, vmem, 0, sizeof(tri_verts), 0, &vptr) == VK_SUCCESS, "vbo map failed");
	memcpy(vptr, tri_verts, sizeof(tri_verts));
	vkUnmapMemory(dev, vmem);

	VkShaderModule vs = 0, fs = 0;
	VkShaderModuleCreateInfo vsci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		NULL, 0, sizeof(kTestVertSpv), kTestVertSpv };
	VkShaderModuleCreateInfo fsci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		NULL, 0, sizeof(kTestFragSpv), kTestFragSpv };
	CHECK(vkCreateShaderModule(dev, &vsci, NULL, &vs) == VK_SUCCESS, "vs create failed");
	CHECK(vkCreateShaderModule(dev, &fsci, NULL, &fs) == VK_SUCCESS, "fs create failed");

	VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 };
	VkPipelineLayoutCreateInfo gplci;
	memset(&gplci, 0, sizeof(gplci));
	gplci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	gplci.pushConstantRangeCount = 1;
	gplci.pPushConstantRanges = &pcr;
	VkPipelineLayout gpl = 0;
	CHECK(vkCreatePipelineLayout(dev, &gplci, NULL, &gpl) == VK_SUCCESS,
		"graphics pipeline layout failed");

	VkPipelineShaderStageCreateInfo stages[2];
	memset(stages, 0, sizeof(stages));
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[0].pName = "main";
	stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fs;
	stages[1].pName = "main";

	VkVertexInputBindingDescription vbind = { 0, 6 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription vattrs[2] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12 },
	};
	VkPipelineVertexInputStateCreateInfo vi;
	memset(&vi, 0, sizeof(vi));
	vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vi.vertexBindingDescriptionCount = 1;
	vi.pVertexBindingDescriptions = &vbind;
	vi.vertexAttributeDescriptionCount = 2;
	vi.pVertexAttributeDescriptions = vattrs;

	VkPipelineInputAssemblyStateCreateInfo ia;
	memset(&ia, 0, sizeof(ia));
	ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
	VkRect2D sc = { { 0, 0 }, { W, H } };
	VkPipelineViewportStateCreateInfo vps;
	memset(&vps, 0, sizeof(vps));
	vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	vps.viewportCount = 1;
	vps.pViewports = &vp;
	vps.scissorCount = 1;
	vps.pScissors = &sc;

	VkPipelineRasterizationStateCreateInfo rs;
	memset(&rs, 0, sizeof(rs));
	rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo ms;
	memset(&ms, 0, sizeof(ms));
	ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineColorBlendAttachmentState cba;
	memset(&cba, 0, sizeof(cba));
	cba.colorWriteMask = 0xFU;
	VkPipelineColorBlendStateCreateInfo cbs;
	memset(&cbs, 0, sizeof(cbs));
	cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	cbs.attachmentCount = 1;
	cbs.pAttachments = &cba;

	VkGraphicsPipelineCreateInfo gpci;
	memset(&gpci, 0, sizeof(gpci));
	gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	gpci.stageCount = 2;
	gpci.pStages = stages;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vps;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pColorBlendState = &cbs;
	gpci.layout = gpl;
	gpci.renderPass = rp;

	VkPipeline gpipe = 0;
	CHECK(vkCreateGraphicsPipelines(dev, 0, 1, &gpci, NULL, &gpipe) == VK_SUCCESS,
		"vkCreateGraphicsPipelines failed");

	uint32_t crcs[2] = { 0, 0 };
	for (uint32_t f = 0; f < 2; f++) {
		uint32_t img_idx = 0;
		CHECK(vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, 0, 0, &img_idx) == VK_SUCCESS,
			"vkAcquireNextImageKHR failed");

		CHECK(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS, "graphics begin cmd failed");
		VkClearValue clear;
		memset(&clear, 0, sizeof(clear));
		clear.color.float32[0] = (f == 0) ? 0.1f : 0.25f;
		clear.color.float32[1] = 0.05f;
		clear.color.float32[2] = 0.15f;
		clear.color.float32[3] = 1.0f;
		VkRenderPassBeginInfo rbi;
		memset(&rbi, 0, sizeof(rbi));
		rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rbi.renderPass = rp;
		rbi.framebuffer = sc_fbs[img_idx];
		rbi.renderArea = sc;
		rbi.clearValueCount = 1;
		rbi.pClearValues = &clear;

		/* Identity mat4 push constant */
		const float id[16] = {
			1, 0, 0, 0,
			0, 1, 0, 0,
			0, 0, 1, 0,
			0, 0, 0, 1,
		};
		VkDeviceSize voff = 0;
		vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gpipe);
		vkCmdPushConstants(cmd, gpl, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, id);
		vkCmdBindVertexBuffers(cmd, 0, 1, &vbo, &voff);
		vkCmdDraw(cmd, 3, 1, 0, 0);
		vkCmdEndRenderPass(cmd);
		CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS, "graphics end cmd failed");

		vkResetFences(dev, 1, &fence);
		CHECK(vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS, "graphics submit failed");

		VkPresentInfoKHR pi;
		memset(&pi, 0, sizeof(pi));
		pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		pi.swapchainCount = 1;
		pi.pSwapchains = &swapchain;
		pi.pImageIndices = &img_idx;
		CHECK(vkQueuePresentKHR(queue, &pi) == VK_SUCCESS, "vkQueuePresentKHR failed");

		VkRenkuSwapchainFrameEXT finfo;
		memset(&finfo, 0, sizeof(finfo));
		CHECK(vkGetRenkuSwapchainFrameEXT(dev, swapchain, img_idx, &finfo) == VK_SUCCESS,
			"vkGetRenkuSwapchainFrameEXT failed");
		CHECK(finfo.pixels != NULL && finfo.width == W && finfo.height == H,
			"invalid presented frame metadata");
		CHECK(finfo.pixel_crc32 != 0, "presented frame CRC32 was zero");
		crcs[f] = finfo.pixel_crc32;

		/* Verify center pixel differs from background clear (triangle was rasterized) */
		const uint8_t *px = (const uint8_t *)finfo.pixels;
		const uint8_t *corner = px;
		const uint8_t *center = px + (size_t)(H / 2) * finfo.stride + (size_t)(W / 2) * 4;
		CHECK(memcmp(corner, center, 3) != 0,
			"center pixel matches corner clear color — triangle not rasterized");
	}
	CHECK(crcs[0] != crcs[1], "frame CRCs should differ across clear colors");
	printf("  [PASS] SPIR-V graphics + Mode-A swapchain verified (CRCs 0x%08x, 0x%08x)\n",
		crcs[0], crcs[1]);

	vkDestroyFence(dev, fence, NULL);
	vkFreeCommandBuffers(dev, pool, 1, &cmd);
	vkDestroyPipeline(dev, gpipe, NULL);
	vkDestroyPipelineLayout(dev, gpl, NULL);
	vkDestroyShaderModule(dev, vs, NULL);
	vkDestroyShaderModule(dev, fs, NULL);
	vkDestroyBuffer(dev, vbo, NULL);
	vkFreeMemory(dev, vmem, NULL);
	for (uint32_t i = 0; i < img_cnt; i++) {
		vkDestroyFramebuffer(dev, sc_fbs[i], NULL);
		vkDestroyImageView(dev, sc_views[i], NULL);
	}
	vkDestroyRenderPass(dev, rp, NULL);
	vkDestroySwapchainKHR(dev, swapchain, NULL);
	vkDestroySurfaceKHR(inst, surface, NULL);
	vkDestroyCommandPool(dev, pool, NULL);
	vkDestroyDevice(dev, NULL);
	vkDestroyInstance(inst, NULL);
	return 0;
}

static int
test_mesa_winsys_bridge(const char *sock_path)
{
	printf("[TEST] Mesa Venus / Zink winsys adapter (venus_mesa_winsys.h)\n");
	struct renku_vn_winsys *ws = NULL;
	CHECK(renku_vn_winsys_open(sock_path, "zink-test", &ws) == 0 && ws != NULL,
		"renku_vn_winsys_open failed");
	CHECK(ws->vulkan_device_name[0] != '\0', "winsys vulkan_device_name empty");

	uint32_t capset[64];
	memset(capset, 0, sizeof(capset));
	size_t cap_size = 0;
	CHECK(renku_vn_winsys_get_capset(ws, 0, capset, sizeof(capset), &cap_size) == 0,
		"renku_vn_winsys_get_capset failed");
	CHECK(cap_size >= 32 && capset[0] == 1U, "invalid Venus wire_format_version in capset");
	if (renku_vn_winsys_has_virgl_venus(ws)) {
		CHECK(cap_size >= 160, "expected real virglrenderer Venus capset (>=160 bytes)");
		CHECK(capset[4] == 1U, "expected supports_blob_id_0 == 1");
	}

	struct renku_vn_shmem shmem;
	CHECK(renku_vn_winsys_shmem_create(ws, 16384, &shmem) == 0 && shmem.mmap_ptr != NULL,
		"renku_vn_winsys_shmem_create failed");
	memset(shmem.mmap_ptr, 0xA5, 4096);

	/* blob_id=0 GUEST shmem BO + map_info + sync */
	struct renku_vn_bo bo;
	CHECK(renku_vn_winsys_bo_create(ws, 0, 65536,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_SHAREABLE, &bo) == 0
		&& bo.mmap_ptr != NULL, "renku_vn_winsys_bo_create(blob_id=0) failed");
	memset(bo.mmap_ptr, 0x5A, 4096);

	struct venus_rsp_blob_map_info minfo;
	memset(&minfo, 0, sizeof(minfo));
	CHECK(renku_vn_winsys_bo_get_map_info(ws, &bo, &minfo) == 0,
		"renku_vn_winsys_bo_get_map_info failed");
	CHECK(minfo.resource_id == bo.res_id && minfo.mapped_size >= 65536,
		"unexpected blob map info");
	CHECK(renku_vn_winsys_bo_sync(ws, &bo, VENUS_BLOB_SYNC_TO_DEVICE, 0, 4096) == 0,
		"renku_vn_winsys_bo_sync(TO_DEVICE) failed");
	CHECK(renku_vn_winsys_bo_sync(ws, &bo, VENUS_BLOB_SYNC_FROM_DEVICE, 0, 4096) == 0,
		"renku_vn_winsys_bo_sync(FROM_DEVICE) failed");

	/* When real virglrenderer Venus is active, unknown HOST3D blob_id must be rejected */
	if (renku_vn_winsys_has_virgl_venus(ws)) {
		struct renku_vn_bo bad_bo;
		CHECK(renku_vn_winsys_bo_create(ws, 999999ULL, 4096,
			VENUS_BLOB_FLAG_MAPPABLE, &bad_bo) < 0,
			"virglrenderer Venus must reject unallocated HOST3D blob_id");
	}

	/* Concurrent second virglrenderer Venus winsys client (isolated channel) */
	struct renku_vn_winsys *ws2 = NULL;
	CHECK(renku_vn_winsys_open(sock_path, "zink-test-2", &ws2) == 0 && ws2 != NULL,
		"second concurrent renku_vn_winsys_open failed");
	struct renku_vn_shmem shmem2;
	CHECK(renku_vn_winsys_shmem_create(ws2, 8192, &shmem2) == 0 && shmem2.mmap_ptr != NULL,
		"second concurrent renku_vn_winsys_shmem_create failed");
	renku_vn_winsys_shmem_destroy(ws2, &shmem2);
	renku_vn_winsys_close(ws2);

	uint32_t has_virgl = renku_vn_winsys_has_virgl_venus(ws) ? 1U : 0U;
	uint32_t has_video = renku_vn_winsys_has_video_decode(ws) ? 1U : 0U;
	renku_vn_winsys_bo_destroy(ws, &bo);
	renku_vn_winsys_shmem_destroy(ws, &shmem);
	renku_vn_winsys_close(ws);
	printf("  [PASS] Mesa winsys adapter (virgl_venus=%u, video=%u, capset=%zu bytes, 2x isolated ctx OK)\n",
		has_virgl, has_video, cap_size);
	return 0;
}

static int
test_malformed_rvks_rejection(const char *sock_path)
{
	printf("[TEST] Malformed RVKS wire protocol bounds & error handling\n");
	struct venus_client *client = NULL;
	CHECK(venus_client_connect(sock_path, "rvks-neg", &client) == 0,
		"venus_client_connect failed");
	uint32_t ctx_id = 0;
	CHECK(venus_client_ctx_create(client, VENUS_CAPSET_ID_VENUS, "neg", &ctx_id) == 0,
		"venus_client_ctx_create failed");

	uint8_t rsp[256];
	uint32_t rsp_len = 0;

	/* 1. Truncated request (< sizeof(rvk_req_hdr)) */
	uint8_t tiny[4] = { 1, 2, 3, 4 };
	CHECK(venus_client_vk_exec(client, ctx_id, tiny, sizeof(tiny),
		rsp, sizeof(rsp), &rsp_len) == 0 && rsp_len >= sizeof(struct rvk_rsp_hdr),
		"truncated RVKS should return clean error header");
	struct rvk_rsp_hdr hdr;
	memcpy(&hdr, rsp, sizeof(hdr));
	CHECK(hdr.vk_result != VK_SUCCESS, "truncated RVKS must not succeed");

	/* 2. Bad magic */
	struct rvk_req_hdr bad_magic = { 0xDEADBEEFU, RVK_OP_GET_PHYS_PROPS, 0, 0 };
	CHECK(venus_client_vk_exec(client, ctx_id, &bad_magic, sizeof(bad_magic),
		rsp, sizeof(rsp), &rsp_len) == 0 && rsp_len >= sizeof(hdr),
		"bad magic RVKS should return error header");
	memcpy(&hdr, rsp, sizeof(hdr));
	CHECK(hdr.vk_result != VK_SUCCESS, "bad magic RVKS must fail");

	/* 3. Invalid shader module (non-multiple-of-4 size) */
	struct {
		struct rvk_req_create_shader r;
		uint8_t junk[3];
	} bad_spv;
	memset(&bad_spv, 0, sizeof(bad_spv));
	bad_spv.r.hdr.magic = RVK_WIRE_MAGIC;
	bad_spv.r.hdr.op = RVK_OP_CREATE_SHADER;
	bad_spv.r.hdr.obj_id = 9999;
	bad_spv.r.code_size = 3;
	CHECK(venus_client_vk_exec(client, ctx_id, &bad_spv, sizeof(bad_spv),
		rsp, sizeof(rsp), &rsp_len) == 0 && rsp_len >= sizeof(hdr),
		"bad SPIR-V request should return error header");
	memcpy(&hdr, rsp, sizeof(hdr));
	CHECK(hdr.vk_result != VK_SUCCESS, "unaligned SPIR-V must fail");

	/* 4. Present with nonexistent image handle */
	struct rvk_req_present_image bad_pres;
	memset(&bad_pres, 0, sizeof(bad_pres));
	bad_pres.hdr.magic = RVK_WIRE_MAGIC;
	bad_pres.hdr.op = RVK_OP_PRESENT_IMAGE;
	bad_pres.hdr.obj_id = 0xBADF00DU;
	bad_pres.width = 64;
	bad_pres.height = 64;
	bad_pres.stride = 256;
	CHECK(venus_client_vk_exec(client, ctx_id, &bad_pres, sizeof(bad_pres),
		rsp, sizeof(rsp), &rsp_len) == 0 && rsp_len >= sizeof(hdr),
		"bad present handle should return error header");
	memcpy(&hdr, rsp, sizeof(hdr));
	CHECK(hdr.vk_result != VK_SUCCESS, "nonexistent present image must fail");

	/* 5. Flush with wraparound offset + size overflow */
	struct rvk_req_mem_sync bad_sync;
	memset(&bad_sync, 0, sizeof(bad_sync));
	bad_sync.hdr.magic = RVK_WIRE_MAGIC;
	bad_sync.hdr.op = RVK_OP_FLUSH_MEM;
	bad_sync.hdr.obj_id = 1;
	bad_sync.offset = UINT64_MAX;
	bad_sync.size = 16;
	CHECK(venus_client_vk_exec(client, ctx_id, &bad_sync, sizeof(bad_sync),
		rsp, sizeof(rsp), &rsp_len) == 0 && rsp_len >= sizeof(hdr),
		"wraparound flush should return error header");
	memcpy(&hdr, rsp, sizeof(hdr));
	CHECK(hdr.vk_result != VK_SUCCESS, "wraparound flush must fail");

	/* 6. Verify daemon is still healthy via ping */
	CHECK(venus_client_ping(client, 2000) == 0, "daemon unhealthy after negative tests");

	venus_client_ctx_destroy(client, ctx_id);
	venus_client_disconnect(client);
	printf("  [PASS] All malformed RVKS wire inputs cleanly rejected\n");
	return 0;
}

int
main(int argc, char **argv)
{
	const char *guestd_path = NULL;
	const char *sock_arg = NULL;
	char tmp_sock[128];
	pid_t child = -1;

	static const struct option opts[] = {
		{ "guestd", required_argument, NULL, 'g' },
		{ "socket", required_argument, NULL, 's' },
		{ NULL, 0, NULL, 0 }
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "g:s:", opts, NULL)) != -1) {
		switch (opt) {
			case 'g': guestd_path = optarg; break;
			case 's': sock_arg = optarg; break;
			default: return 1;
		}
	}

	if (sock_arg == NULL) {
		if (guestd_path == NULL) {
			fprintf(stderr, "Usage: %s --guestd <path> | --socket <path>\n", argv[0]);
			return 1;
		}
		snprintf(tmp_sock, sizeof(tmp_sock), "/tmp/renku-vk-icd-test-%d.sock",
			(int)getpid());
		unlink(tmp_sock);
		sock_arg = tmp_sock;

		child = fork();
		if (child < 0) {
			perror("fork");
			return 1;
		}
		if (child == 0) {
			execl(guestd_path, guestd_path, "--loopback", tmp_sock,
				"--shm-mb", "32", "--gpu", "auto", (char *)NULL);
			perror("execl venus_guestd");
			_exit(127);
		}
		/* Wait up to 3s for loopback socket to appear */
		bool ready = false;
		for (int i = 0; i < 150; i++) {
			struct stat st;
			if (stat(tmp_sock, &st) == 0) {
				ready = true;
				break;
			}
			struct timespec ts = { 0, 20 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
		if (!ready) {
			fprintf(stderr, "venus_vk_icd_test: timed out waiting for %s\n", tmp_sock);
			kill(child, SIGTERM);
			waitpid(child, NULL, 0);
			return 1;
		}
	}

	setenv("RENKU_VENUS_SOCKET", sock_arg, 1);
	setenv("RENKU_VENUS_PRESENT_CRC", "1", 1);

	(void)test_icd_loader_negotiation();
	(void)test_vulkan_compute_and_graphics();
	(void)test_mesa_winsys_bridge(sock_arg);
	(void)test_malformed_rvks_rejection(sock_arg);

	if (child > 0) {
		kill(child, SIGTERM);
		int status = 0;
		waitpid(child, &status, 0);
		unlink(tmp_sock);
		if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
			fprintf(stderr, "venus_vk_icd_test: guestd exited with %d\n",
				WEXITSTATUS(status));
			g_failures++;
		}
	}

	if (g_failures == 0) {
		printf("\n=== ALL MILESTONE 3 VULKAN ICD E2E TESTS PASSED ===\n");
		return 0;
	}
	fprintf(stderr, "\n=== FAILED: %d failure(s) ===\n", g_failures);
	return 1;
}
