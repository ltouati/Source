/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Standard Vulkan 1.0/1.3 Graphics + Compute Benchmark & Verifier running
 * through RenkuOS's Reverse-Venus Vulkan ICD (libvulkan_renku_venus.so).
 */

#include <graphics/venus/venus_vk_icd.h>

#include <getopt.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __HAIKU__
#include <Application.h>
#include <Bitmap.h>
#include <MessageRunner.h>
#include <View.h>
#include <Window.h>
#endif

/* Embedded SPIR-V 1.0 vertex & fragment shaders (mat4 push constant MVP) */
static const uint32_t kVertSpv[186] = {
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

static const uint32_t kFragSpv[102] = {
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

/* Embedded SPIR-V 1.0 compute shader: data[idx] = data[idx] * 2u + 7u */
static const uint32_t kComputeSpv[142] = {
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

struct BenchVertex {
	float pos[3];
	float col[3];
};

/* 8-face 3D Octahedron crystal (24 CCW vertices) */
static const BenchVertex kCrystalVerts[24] = {
	/* Top 4 faces */
	{{  0.0f,  1.4f,  0.0f }, { 0.95f, 0.98f, 1.00f }},
	{{ -1.0f,  0.0f,  1.0f }, { 0.10f, 0.78f, 0.96f }},
	{{  1.0f,  0.0f,  1.0f }, { 0.30f, 0.45f, 0.98f }},

	{{  0.0f,  1.4f,  0.0f }, { 0.95f, 0.98f, 1.00f }},
	{{  1.0f,  0.0f,  1.0f }, { 0.30f, 0.45f, 0.98f }},
	{{  1.0f,  0.0f, -1.0f }, { 0.65f, 0.28f, 0.96f }},

	{{  0.0f,  1.4f,  0.0f }, { 0.95f, 0.98f, 1.00f }},
	{{  1.0f,  0.0f, -1.0f }, { 0.65f, 0.28f, 0.96f }},
	{{ -1.0f,  0.0f, -1.0f }, { 0.96f, 0.32f, 0.65f }},

	{{  0.0f,  1.4f,  0.0f }, { 0.95f, 0.98f, 1.00f }},
	{{ -1.0f,  0.0f, -1.0f }, { 0.96f, 0.32f, 0.65f }},
	{{ -1.0f,  0.0f,  1.0f }, { 0.10f, 0.78f, 0.96f }},

	/* Bottom 4 faces */
	{{  0.0f, -1.4f,  0.0f }, { 1.00f, 0.80f, 0.22f }},
	{{  1.0f,  0.0f,  1.0f }, { 0.18f, 0.88f, 0.56f }},
	{{ -1.0f,  0.0f,  1.0f }, { 0.10f, 0.78f, 0.96f }},

	{{  0.0f, -1.4f,  0.0f }, { 1.00f, 0.80f, 0.22f }},
	{{  1.0f,  0.0f, -1.0f }, { 0.98f, 0.46f, 0.22f }},
	{{  1.0f,  0.0f,  1.0f }, { 0.18f, 0.88f, 0.56f }},

	{{  0.0f, -1.4f,  0.0f }, { 1.00f, 0.80f, 0.22f }},
	{{ -1.0f,  0.0f, -1.0f }, { 0.96f, 0.32f, 0.65f }},
	{{  1.0f,  0.0f, -1.0f }, { 0.98f, 0.46f, 0.22f }},

	{{  0.0f, -1.4f,  0.0f }, { 1.00f, 0.80f, 0.22f }},
	{{ -1.0f,  0.0f,  1.0f }, { 0.10f, 0.78f, 0.96f }},
	{{ -1.0f,  0.0f, -1.0f }, { 0.96f, 0.32f, 0.65f }},
};

static uint64_t
now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void
mat4_mul(float out[16], const float a[16], const float b[16])
{
	float r[16];
	for (int c = 0; c < 4; c++) {
		for (int row = 0; row < 4; row++) {
			float s = 0.0f;
			for (int k = 0; k < 4; k++)
				s += a[k * 4 + row] * b[c * 4 + k];
			r[c * 4 + row] = s;
		}
	}
	memcpy(out, r, sizeof(r));
}

static void
build_mvp(float mvp[16], uint32_t w, uint32_t h, uint32_t frame)
{
	float aspect = (float)w / (float)h;
	float f = 1.0f / tanf(45.0f * (3.14159265f / 180.0f) * 0.5f);
	float zn = 0.1f, zf = 20.0f;

	float proj[16] = {
		f / aspect, 0, 0, 0,
		0, -f, 0, 0,
		0, 0, zf / (zn - zf), -1.0f,
		0, 0, (zf * zn) / (zn - zf), 0
	};
	float view[16] = {
		1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, 0,
		0, 0, -4.4f, 1
	};
	float ay = (float)frame * 0.11f;
	float ax = 0.42f + 0.25f * sinf((float)frame * 0.05f);
	float cy = cosf(ay), sy = sinf(ay);
	float cx = cosf(ax), sx = sinf(ax);
	float ry[16] = { cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1 };
	float rx[16] = { 1, 0, 0, 0, 0, cx, sx, 0, 0, -sx, cx, 0, 0, 0, 0, 1 };
	float m[16], vp[16];
	mat4_mul(m, ry, rx);
	mat4_mul(vp, proj, view);
	mat4_mul(mvp, vp, m);
}

static uint32_t
find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t filter,
	VkFlags req)
{
	for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
		if ((filter & (1U << i)) != 0 &&
		    (mp->memoryTypes[i].propertyFlags & req) == req)
			return i;
	}
	return UINT32_MAX;
}

static int
run_compute_selftest(VkDevice dev, VkQueue queue, VkCommandPool pool,
	const VkPhysicalDeviceMemoryProperties *mp)
{
	const uint32_t kElems = 1024;
	const VkDeviceSize kBytes = kElems * sizeof(uint32_t);
	int ok = -1;

	VkBuffer buf = 0;
	VkDeviceMemory mem = 0;
	VkShaderModule cs = 0;
	VkDescriptorSetLayout dsl = 0;
	VkDescriptorPool dp = 0;
	VkDescriptorSet ds = 0;
	VkPipelineLayout pl = 0;
	VkPipeline pipe = 0;
	VkCommandBuffer cb = NULL;
	VkFence fence = 0;

	do {
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = kBytes;
		bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		if (vkCreateBuffer(dev, &bci, NULL, &buf) != VK_SUCCESS)
			break;

		VkMemoryRequirements mr;
		vkGetBufferMemoryRequirements(dev, buf, &mr);
		uint32_t mt = find_mem_type(mp, mr.memoryTypeBits,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		if (mt == UINT32_MAX)
			break;

		VkMemoryAllocateInfo mai = {};
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;
		if (vkAllocateMemory(dev, &mai, NULL, &mem) != VK_SUCCESS ||
		    vkBindBufferMemory(dev, buf, mem, 0) != VK_SUCCESS)
			break;

		void *ptr = NULL;
		if (vkMapMemory(dev, mem, 0, kBytes, 0, &ptr) != VK_SUCCESS)
			break;
		uint32_t *u = (uint32_t *)ptr;
		for (uint32_t i = 0; i < kElems; i++)
			u[i] = i * 3U + 1U;
		vkUnmapMemory(dev, mem);

		VkShaderModuleCreateInfo smci = {};
		smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		smci.codeSize = sizeof(kComputeSpv);
		smci.pCode = kComputeSpv;
		if (vkCreateShaderModule(dev, &smci, NULL, &cs) != VK_SUCCESS)
			break;

		VkDescriptorSetLayoutBinding bind = {};
		bind.binding = 0;
		bind.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bind.descriptorCount = 1;
		bind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		VkDescriptorSetLayoutCreateInfo dlci = {};
		dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dlci.bindingCount = 1;
		dlci.pBindings = &bind;
		if (vkCreateDescriptorSetLayout(dev, &dlci, NULL, &dsl) != VK_SUCCESS)
			break;

		VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
		VkDescriptorPoolCreateInfo dpci = {};
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.maxSets = 1;
		dpci.poolSizeCount = 1;
		dpci.pPoolSizes = &dps;
		if (vkCreateDescriptorPool(dev, &dpci, NULL, &dp) != VK_SUCCESS)
			break;

		VkDescriptorSetAllocateInfo dsai = {};
		dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		dsai.descriptorPool = dp;
		dsai.descriptorSetCount = 1;
		dsai.pSetLayouts = &dsl;
		if (vkAllocateDescriptorSets(dev, &dsai, &ds) != VK_SUCCESS)
			break;

		VkDescriptorBufferInfo dbi = { buf, 0, kBytes };
		VkWriteDescriptorSet wds = {};
		wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		wds.dstSet = ds;
		wds.dstBinding = 0;
		wds.descriptorCount = 1;
		wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		wds.pBufferInfo = &dbi;
		vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

		VkPipelineLayoutCreateInfo plci = {};
		plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		plci.setLayoutCount = 1;
		plci.pSetLayouts = &dsl;
		if (vkCreatePipelineLayout(dev, &plci, NULL, &pl) != VK_SUCCESS)
			break;

		VkComputePipelineCreateInfo cpci = {};
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpci.stage.module = cs;
		cpci.stage.pName = "main";
		cpci.layout = pl;
		if (vkCreateComputePipelines(dev, 0, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
			break;

		VkCommandBufferAllocateInfo cbai = {};
		cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cbai.commandPool = pool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(dev, &cbai, &cb) != VK_SUCCESS)
			break;

		VkCommandBufferBeginInfo cbbi = {};
		cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(cb, &cbbi);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
		vkCmdDispatch(cb, kElems / 64U, 1, 1);
		VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
			VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
		vkEndCommandBuffer(cb);

		VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
		vkCreateFence(dev, &fci, NULL, &fence);
		VkSubmitInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		si.commandBufferCount = 1;
		si.pCommandBuffers = &cb;
		if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS ||
		    vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL) != VK_SUCCESS)
			break;

		if (vkMapMemory(dev, mem, 0, kBytes, 0, &ptr) != VK_SUCCESS)
			break;
		u = (uint32_t *)ptr;
		uint32_t bad = 0;
		for (uint32_t i = 0; i < kElems; i++) {
			uint32_t expected = (i * 3U + 1U) * 2U + 7U;
			if (u[i] != expected)
				bad++;
		}
		vkUnmapMemory(dev, mem);
		ok = (bad == 0) ? 0 : -1;
	} while (0);

	if (fence) vkDestroyFence(dev, fence, NULL);
	if (cb) vkFreeCommandBuffers(dev, pool, 1, &cb);
	if (pipe) vkDestroyPipeline(dev, pipe, NULL);
	if (pl) vkDestroyPipelineLayout(dev, pl, NULL);
	if (dp) vkDestroyDescriptorPool(dev, dp, NULL);
	if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, NULL);
	if (cs) vkDestroyShaderModule(dev, cs, NULL);
	if (buf) vkDestroyBuffer(dev, buf, NULL);
	if (mem) vkFreeMemory(dev, mem, NULL);
	return ok;
}

static bool
write_ppm_bgra(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h,
	uint32_t stride)
{
	FILE *f = fopen(path, "wb");
	if (f == NULL)
		return false;
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *row = bgra + (size_t)y * stride;
		for (uint32_t x = 0; x < w; x++) {
			uint8_t rgb[3] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0] };
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	return true;
}

static int
cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a, db = *(const double *)b;
	return (da > db) - (da < db);
}

int
main(int argc, char **argv)
{
	uint32_t width = 640, height = 480, frames = 30, draws = 1;
	bool headless = false;
	const char *dump_ppm = NULL;
	int win_x = 80;
	int win_y = 80;

	static const struct option opts[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "width", required_argument, NULL, 'w' },
		{ "height", required_argument, NULL, 'h' },
		{ "frames", required_argument, NULL, 'f' },
		{ "draws", required_argument, NULL, 'd' },
		{ "headless", no_argument, NULL, 'H' },
		{ "dump-ppm", required_argument, NULL, 'o' },
		{ "x", required_argument, NULL, 'x' },
		{ "y", required_argument, NULL, 'y' },
		{ "mode-b", no_argument, NULL, 'B' },
		{ "present-hz", required_argument, NULL, 'P' },
		{ NULL, 0, NULL, 0 }
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "s:w:h:f:d:Ho:x:y:BP:", opts, NULL)) != -1) {
		switch (opt) {
			case 's': setenv("RENKU_VENUS_SOCKET", optarg, 1); break;
			case 'w': width = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'h': height = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'f': frames = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'd': draws = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'H': headless = true; break;
			case 'o': dump_ppm = optarg; break;
			case 'x': win_x = (int)strtol(optarg, NULL, 10); break;
			case 'y': win_y = (int)strtol(optarg, NULL, 10); break;
			case 'B': setenv("RENKU_VENUS_MODE_B", "1", 1); break;
			case 'P': setenv("RENKU_VENUS_PRESENT_HZ", optarg, 1); break;
			default: return 1;
		}
	}
	if (draws == 0 || draws > 10000)
		return 1;
	if (!headless) {
#ifndef __HAIKU__
		headless = true;
#endif
	}
	if (width < 64 || width > 4096 || height < 64 || height > 4096 || frames == 0)
		return 1;

	VkApplicationInfo app = {};
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "venus_vkbench";
	app.apiVersion = VK_API_VERSION_1_0;
	VkInstanceCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;

	VkInstance inst = NULL;
	if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
		fprintf(stderr, "venus_vkbench: vkCreateInstance failed\n");
		return 1;
	}

	uint32_t pd_count = 1;
	VkPhysicalDevice phys = NULL;
	vkEnumeratePhysicalDevices(inst, &pd_count, &phys);
	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceProperties(phys, &props);
	vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	printf("venus_vkbench: GPU='%s' API=%u.%u.%u type=%u\n",
		props.deviceName,
		VK_VERSION_MAJOR(props.apiVersion),
		VK_VERSION_MINOR(props.apiVersion),
		VK_VERSION_PATCH(props.apiVersion),
		props.deviceType);

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {};
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	VkDeviceCreateInfo dci = {};
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;

	VkDevice dev = NULL;
	VkQueue queue = NULL;
	if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS)
		return 1;
	vkGetDeviceQueue(dev, 0, 0, &queue);

	VkCommandPool pool = 0;
	VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };
	vkCreateCommandPool(dev, &cpci, NULL, &pool);

	/* 1. Verify Vulkan Compute SPIR-V execution */
	if (run_compute_selftest(dev, queue, pool, &mp) != 0) {
		fprintf(stderr, "venus_vkbench: Vulkan compute self-test FAILED!\n");
		return 1;
	}
	printf("venus_vkbench: [PASS] Vulkan SPIR-V compute self-test (1024 uint32s verified)\n");

	/* 2. Build Swapchain + Graphics Pipeline */
	VkSurfaceKHR surface = 0;
	VkHeadlessSurfaceCreateInfoEXT sci = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, NULL, 0 };
	vkCreateHeadlessSurfaceEXT(inst, &sci, NULL, &surface);

	VkSwapchainCreateInfoKHR swci = {};
	swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swci.surface = surface;
	swci.minImageCount = 2;
	swci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
	swci.imageExtent.width = width;
	swci.imageExtent.height = height;
	swci.imageArrayLayers = 1;
	swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	VkSwapchainKHR swapchain = 0;
	if (vkCreateSwapchainKHR(dev, &swci, NULL, &swapchain) != VK_SUCCESS) {
		fprintf(stderr, "venus_vkbench: vkCreateSwapchainKHR failed\n");
		return 1;
	}

	uint32_t img_cnt = 4;
	VkImage sc_imgs[4] = {};
	VkImageView sc_views[4] = {};
	VkFramebuffer sc_fbs[4] = {};
	vkGetSwapchainImagesKHR(dev, swapchain, &img_cnt, sc_imgs);

	VkAttachmentDescription color_att = {};
	color_att.format = VK_FORMAT_B8G8R8A8_UNORM;
	color_att.samples = VK_SAMPLE_COUNT_1_BIT;
	color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	color_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	color_att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	VkAttachmentReference color_ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &color_ref;
	VkRenderPassCreateInfo rpci = {};
	rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpci.attachmentCount = 1;
	rpci.pAttachments = &color_att;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &subpass;
	VkRenderPass rp = 0;
	vkCreateRenderPass(dev, &rpci, NULL, &rp);

	for (uint32_t i = 0; i < img_cnt; i++) {
		VkImageViewCreateInfo ivci = {};
		ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ivci.image = sc_imgs[i];
		ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.subresourceRange.levelCount = 1;
		ivci.subresourceRange.layerCount = 1;
		vkCreateImageView(dev, &ivci, NULL, &sc_views[i]);

		VkFramebufferCreateInfo fbci = {};
		fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbci.renderPass = rp;
		fbci.attachmentCount = 1;
		fbci.pAttachments = &sc_views[i];
		fbci.width = width;
		fbci.height = height;
		fbci.layers = 1;
		vkCreateFramebuffer(dev, &fbci, NULL, &sc_fbs[i]);
	}

	/* Upload vertex buffer */
	VkBuffer vbo = 0;
	VkDeviceMemory vbo_mem = 0;
	VkBufferCreateInfo vbci = {};
	vbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	vbci.size = sizeof(kCrystalVerts);
	vbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	vkCreateBuffer(dev, &vbci, NULL, &vbo);
	VkMemoryRequirements vmr;
	vkGetBufferMemoryRequirements(dev, vbo, &vmr);
	uint32_t vmt = find_mem_type(&mp, vmr.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	VkMemoryAllocateInfo vmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, vmr.size, vmt };
	vkAllocateMemory(dev, &vmai, NULL, &vbo_mem);
	vkBindBufferMemory(dev, vbo, vbo_mem, 0);
	void *vptr = NULL;
	vkMapMemory(dev, vbo_mem, 0, sizeof(kCrystalVerts), 0, &vptr);
	memcpy(vptr, kCrystalVerts, sizeof(kCrystalVerts));
	vkUnmapMemory(dev, vbo_mem);

	VkShaderModule vs = 0, fs = 0;
	VkShaderModuleCreateInfo vsci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(kVertSpv), kVertSpv };
	VkShaderModuleCreateInfo fsci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(kFragSpv), kFragSpv };
	vkCreateShaderModule(dev, &vsci, NULL, &vs);
	vkCreateShaderModule(dev, &fsci, NULL, &fs);

	VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 };
	VkPipelineLayoutCreateInfo plci = {};
	plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plci.pushConstantRangeCount = 1;
	plci.pPushConstantRanges = &pcr;
	VkPipelineLayout pl = 0;
	vkCreatePipelineLayout(dev, &plci, NULL, &pl);

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[0].pName = "main";
	stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fs;
	stages[1].pName = "main";

	VkVertexInputBindingDescription vbind = { 0, sizeof(BenchVertex), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription vattrs[2] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12 },
	};
	VkPipelineVertexInputStateCreateInfo vi = {};
	vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vi.vertexBindingDescriptionCount = 1;
	vi.pVertexBindingDescriptions = &vbind;
	vi.vertexAttributeDescriptionCount = 2;
	vi.pVertexAttributeDescriptions = vattrs;

	VkPipelineInputAssemblyStateCreateInfo ia = {};
	ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkViewport vp = { 0, 0, (float)width, (float)height, 0.0f, 1.0f };
	VkRect2D sc = { { 0, 0 }, { width, height } };
	VkPipelineViewportStateCreateInfo vps = {};
	vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	vps.viewportCount = 1;
	vps.pViewports = &vp;
	vps.scissorCount = 1;
	vps.pScissors = &sc;

	VkPipelineRasterizationStateCreateInfo rs = {};
	rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_BACK_BIT;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo ms = {};
	ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineColorBlendAttachmentState cba = {};
	cba.colorWriteMask = 0xFU;
	VkPipelineColorBlendStateCreateInfo cb_st = {};
	cb_st.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	cb_st.attachmentCount = 1;
	cb_st.pAttachments = &cba;

	VkGraphicsPipelineCreateInfo gpci = {};
	gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	gpci.stageCount = 2;
	gpci.pStages = stages;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vps;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pColorBlendState = &cb_st;
	gpci.layout = pl;
	gpci.renderPass = rp;

	VkPipeline pipe = 0;
	if (vkCreateGraphicsPipelines(dev, 0, 1, &gpci, NULL, &pipe) != VK_SUCCESS) {
		fprintf(stderr, "venus_vkbench: vkCreateGraphicsPipelines failed\n");
		return 1;
	}

	VkCommandBuffer cmd = NULL;
	VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
	vkAllocateCommandBuffers(dev, &cbai, &cmd);
	VkFence fence = 0;
	VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
	vkCreateFence(dev, &fci, NULL, &fence);

	double *frame_ms = (double *)calloc(frames, sizeof(double));
	if (frame_ms == NULL) {
		fprintf(stderr, "venus_vkbench: out of memory\n");
		return 1;
	}
	uint32_t first_crc = 0, last_crc = 0;
	bool pixels_ok = true;
	const char *crc_env = getenv("RENKU_VENUS_PRESENT_CRC");
	bool verify_crc = (crc_env != NULL && crc_env[0] != '\0'
		&& strcmp(crc_env, "0") != 0);

#ifdef __HAIKU__
	BApplication *haiku_app = NULL;
	BWindow *haiku_win = NULL;
	BView *haiku_view = NULL;
	BBitmap *haiku_bmp = NULL;
	if (!headless) {
		haiku_app = new BApplication("application/x-vnd.RenkuOS-VenusVkBench");
		char title[300];
		snprintf(title, sizeof(title), "RenkuOS Vulkan - %.255s", props.deviceName);
		haiku_win = new BWindow(
			BRect(win_x, win_y, win_x + width - 1, win_y + height - 1),
			title, B_TITLED_WINDOW, B_QUIT_ON_WINDOW_CLOSE);
		haiku_view = new BView(haiku_win->Bounds(), "vk_view",
			B_FOLLOW_ALL, B_WILL_DRAW);
		haiku_view->SetViewColor(B_TRANSPARENT_COLOR);
		haiku_win->AddChild(haiku_view);
		haiku_bmp = new BBitmap(BRect(0, 0, width - 1, height - 1), B_RGBA32);
		haiku_win->Show();
	}
#endif
	uint64_t t_bench_start = now_ns();

	for (uint32_t f = 0; f < frames; f++) {
		uint64_t tf0 = now_ns();
		uint32_t img_idx = 0;
		vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, 0, 0, &img_idx);

		VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
		vkBeginCommandBuffer(cmd, &bi);

		VkClearValue clear = {};
		clear.color.float32[0] = 0.05f;
		clear.color.float32[1] = 0.08f;
		clear.color.float32[2] = 0.14f;
		clear.color.float32[3] = 1.0f;
		VkRenderPassBeginInfo rbi = {};
		rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rbi.renderPass = rp;
		rbi.framebuffer = sc_fbs[img_idx];
		rbi.renderArea = sc;
		rbi.clearValueCount = 1;
		rbi.pClearValues = &clear;

		float mvp[16];
		build_mvp(mvp, width, height, f);
		VkDeviceSize voff = 0;

		vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
		vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, mvp);
		vkCmdBindVertexBuffers(cmd, 0, 1, &vbo, &voff);
		vkCmdDraw(cmd, 24, draws, 0, 0);
		vkCmdEndRenderPass(cmd);
		vkEndCommandBuffer(cmd);

		vkResetFences(dev, 1, &fence);
		VkSubmitInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		si.commandBufferCount = 1;
		si.pCommandBuffers = &cmd;
		if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) {
			fprintf(stderr, "venus_vkbench: vkQueueSubmit failed on frame %u\n", f);
			return 1;
		}

		VkPresentInfoKHR pi = {};
		pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		pi.swapchainCount = 1;
		pi.pSwapchains = &swapchain;
		pi.pImageIndices = &img_idx;
		if (vkQueuePresentKHR(queue, &pi) != VK_SUCCESS) {
			fprintf(stderr, "venus_vkbench: vkQueuePresentKHR failed on frame %u\n", f);
			return 1;
		}

		VkRenkuSwapchainFrameEXT frame_info = {};
		vkGetRenkuSwapchainFrameEXT(dev, swapchain, img_idx, &frame_info);
		if (frame_info.pixels == NULL)
			pixels_ok = false;
		if (f == 0)
			first_crc = frame_info.pixel_crc32;
		last_crc = frame_info.pixel_crc32;
		if (dump_ppm != NULL && f == frames / 2U && frame_info.pixels != NULL)
			(void)write_ppm_bgra(dump_ppm, (const uint8_t *)frame_info.pixels,
				frame_info.width, frame_info.height, frame_info.stride);

#ifdef __HAIKU__
		if (!headless && haiku_win != NULL && haiku_bmp != NULL
			&& frame_info.pixels != NULL && haiku_win->Lock()) {
			size_t copy_bytes = (size_t)frame_info.stride * (size_t)frame_info.height;
			size_t bmp_bytes = (size_t)haiku_bmp->BitsLength();
			if (copy_bytes <= bmp_bytes) {
				memcpy(haiku_bmp->Bits(), frame_info.pixels, copy_bytes);
				haiku_view->DrawBitmap(haiku_bmp, haiku_view->Bounds());
				haiku_view->Sync();
			}
			if ((f & 15U) == 15U) {
				double el = (double)(now_ns() - t_bench_start) / 1e9;
				double live_fps = (el > 0.0) ? ((double)(f + 1U) / el) : 0.0;
				char live_title[320];
				snprintf(live_title, sizeof(live_title),
					"RenkuOS Vulkan — %.180s (%.1f FPS)",
					props.deviceName, live_fps);
				haiku_win->SetTitle(live_title);
				printf("venus_vkbench: live frame %u/%u -> %.1f FPS (%s)\n",
					f + 1U, frames, live_fps, props.deviceName);
				fflush(stdout);
			}
			haiku_win->Unlock();
		}
#endif

		uint64_t tf1 = now_ns();
		frame_ms[f] = (double)(tf1 - tf0) / 1e6;
	}

	uint64_t t_bench_end = now_ns();
	double total_s = (double)(t_bench_end - t_bench_start) / 1e9;
	double fps = (total_s > 0.0) ? ((double)frames / total_s) : 0.0;
	qsort(frame_ms, frames, sizeof(double), cmp_double);
	double p50 = frame_ms[frames / 2];
	double p95 = frame_ms[(frames * 95) / 100];
	double p99 = frame_ms[(frames * 99) / 100];

	printf("venus_vkbench: [PASS] Rendered %u frames (%ux%u) in %.3fs -> %.1f FPS "
		"(p50=%.2fms p95=%.2fms p99=%.2fms, crc 0x%08x -> 0x%08x)\n",
		frames, width, height, total_s, fps, p50, p95, p99, first_crc, last_crc);

	free(frame_ms);
#ifdef __HAIKU__
	if (haiku_win != NULL && haiku_win->Lock())
		haiku_win->Quit();
	delete haiku_bmp;
	delete haiku_app;
#endif
	vkDestroyFence(dev, fence, NULL);
	vkFreeCommandBuffers(dev, pool, 1, &cmd);
	vkDestroyPipeline(dev, pipe, NULL);
	vkDestroyPipelineLayout(dev, pl, NULL);
	vkDestroyShaderModule(dev, vs, NULL);
	vkDestroyShaderModule(dev, fs, NULL);
	vkDestroyBuffer(dev, vbo, NULL);
	vkFreeMemory(dev, vbo_mem, NULL);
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
	if (verify_crc)
		return (pixels_ok && first_crc != 0
			&& (frames == 1 || first_crc != last_crc)) ? 0 : 1;
	return pixels_ok ? 0 : 1;
}
