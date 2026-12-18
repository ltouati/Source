/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * RenkuOS Reverse-Venus Vulkan 1.0/1.3 ICD & Mode-A WSI
 * (libvulkan_renku_venus.so).
 *
 * Bridges standard Vulkan applications (and Mesa Zink for OpenGL 4.6) over
 * libvenus_transport.so zero-copy BAR2 SHM rings into the Linux GPU microVM.
 */

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_protocol.h>
#include <graphics/venus/venus_vk_icd.h>
#include <graphics/venus/venus_vk_wire.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Khronos ICD loader magic placed at offset 0 of every dispatchable handle */
#define ICD_LOADER_MAGIC	0x01CDC0DEULL
#define ICD_MAX_SWAPCHAIN_IMGS	4U
#define ICD_MAX_MEM_TRACK	256U
#define ICD_MAX_OBJ_REQS	256U

/* -------------------------------------------------------------------------- */
/* Internal ICD Handle Structures                                             */
/* -------------------------------------------------------------------------- */

struct rvk_mem_record {
	bool in_use;
	uint32_t id;
	uint64_t size;
	uint32_t mem_type_index;
	bool host_visible;
	bool mapped;
	struct venus_blob shm_blob;
};

struct rvk_obj_reqs {
	bool in_use;
	uint32_t id;
	VkMemoryRequirements reqs;
};

struct VkPhysicalDevice_T {
	uintptr_t loader_magic;
	struct VkInstance_T *instance;
	struct rvk_rsp_phys_props props;
};

struct VkInstance_T {
	uintptr_t loader_magic;
	struct venus_client *client;
	uint32_t ctx_id;
	struct VkPhysicalDevice_T phys_dev;
	bool phys_loaded;
	bool present_crc;
	bool mode_b_no_readback;
	uint64_t present_min_interval_ns;
	uint64_t last_readback_ns;
	pthread_mutex_t lock;
};

struct VkQueue_T {
	uintptr_t loader_magic;
	struct VkDevice_T *device;
	uint32_t family_index;
	uint64_t last_gpu_submit_ns;
};

struct VkDevice_T {
	uintptr_t loader_magic;
	struct VkInstance_T *instance;
	struct VkPhysicalDevice_T *phys;
	struct VkQueue_T queue;
	uint32_t next_id;
	struct rvk_mem_record mems[ICD_MAX_MEM_TRACK];
	struct rvk_obj_reqs buf_reqs[ICD_MAX_OBJ_REQS];
	struct rvk_obj_reqs img_reqs[ICD_MAX_OBJ_REQS];
	struct venus_blob cmd_blob;
	uint64_t cmd_blob_cap;
	bool has_async_submit;
	pthread_mutex_t lock;
};

struct VkCommandBuffer_T {
	uintptr_t loader_magic;
	struct VkDevice_T *device;
	uint8_t *buf;
	uint32_t len;
	uint32_t cap;
	bool recording;
	bool oom;
};

struct rvk_surface_obj {
	struct VkInstance_T *instance;
	uint32_t flags;
};

struct rvk_swapchain_obj {
	struct VkDevice_T *device;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	int format;
	uint32_t image_count;
	uint32_t next_acquire;
	VkImage images[ICD_MAX_SWAPCHAIN_IMGS];
	VkDeviceMemory image_mems[ICD_MAX_SWAPCHAIN_IMGS];
	struct venus_blob present_blobs[ICD_MAX_SWAPCHAIN_IMGS];
	uint32_t last_crc[ICD_MAX_SWAPCHAIN_IMGS];
	uint64_t last_present_ns[ICD_MAX_SWAPCHAIN_IMGS];
};

struct rvk_fence_obj {
	bool signaled;
};

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static uint32_t
icd_alloc_id(struct VkDevice_T *dev)
{
	pthread_mutex_lock(&dev->lock);
	uint32_t id = ++dev->next_id;
	if (id == 0)
		id = ++dev->next_id;
	pthread_mutex_unlock(&dev->lock);
	return id;
}

static VkResult
icd_exec(struct VkInstance_T *inst, const void *req, uint32_t req_size,
	void *out_payload, uint32_t out_cap, uint32_t *out_len)
{
	uint8_t rsp_buf[sizeof(struct rvk_rsp_hdr) + 4096];
	uint32_t got = 0;

	int rc = venus_client_vk_exec(inst->client, inst->ctx_id,
		req, req_size, rsp_buf, sizeof(rsp_buf), &got);
	if (rc < 0 || got < sizeof(struct rvk_rsp_hdr))
		return VK_ERROR_DEVICE_LOST;

	struct rvk_rsp_hdr rh;
	memcpy(&rh, rsp_buf, sizeof(rh));
	if (rh.magic != RVK_WIRE_MAGIC)
		return VK_ERROR_DEVICE_LOST;

	uint32_t avail = got - (uint32_t)sizeof(rh);
	if (rh.payload_size < avail)
		avail = rh.payload_size;
	if (out_payload != NULL && out_cap > 0 && avail > 0) {
		uint32_t copy = (avail < out_cap) ? avail : out_cap;
		memcpy(out_payload, rsp_buf + sizeof(rh), copy);
	}
	if (out_len != NULL)
		*out_len = avail;
	return rh.vk_result;
}

static struct rvk_mem_record *
icd_find_mem(struct VkDevice_T *dev, uint32_t id)
{
	for (uint32_t i = 0; i < ICD_MAX_MEM_TRACK; i++) {
		if (dev->mems[i].in_use && dev->mems[i].id == id)
			return &dev->mems[i];
	}
	return NULL;
}

static void
icd_store_reqs(struct rvk_obj_reqs *tbl, uint32_t id,
	const VkMemoryRequirements *mr)
{
	for (uint32_t i = 0; i < ICD_MAX_OBJ_REQS; i++) {
		if (!tbl[i].in_use) {
			tbl[i].in_use = true;
			tbl[i].id = id;
			tbl[i].reqs = *mr;
			return;
		}
	}
}

static bool
icd_get_reqs(const struct rvk_obj_reqs *tbl, uint32_t id,
	VkMemoryRequirements *out)
{
	for (uint32_t i = 0; i < ICD_MAX_OBJ_REQS; i++) {
		if (tbl[i].in_use && tbl[i].id == id) {
			*out = tbl[i].reqs;
			return true;
		}
	}
	return false;
}

static void
icd_del_reqs(struct rvk_obj_reqs *tbl, uint32_t id)
{
	for (uint32_t i = 0; i < ICD_MAX_OBJ_REQS; i++) {
		if (tbl[i].in_use && tbl[i].id == id) {
			tbl[i].in_use = false;
			return;
		}
	}
}

static bool
cb_append(struct VkCommandBuffer_T *cb, const void *data, uint32_t size)
{
	if (cb == NULL || !cb->recording || cb->oom)
		return false;
	if (cb->len + size < cb->len || cb->len + size > (4U << 20)) {
		cb->oom = true;
		return false;
	}
	if (cb->len + size > cb->cap) {
		uint32_t new_cap = cb->cap ? cb->cap * 2U : 4096U;
		while (new_cap < cb->len + size)
			new_cap *= 2U;
		uint8_t *nb = (uint8_t *)realloc(cb->buf, new_cap);
		if (nb == NULL) {
			cb->oom = true;
			return false;
		}
		cb->buf = nb;
		cb->cap = new_cap;
	}
	memcpy(cb->buf + cb->len, data, size);
	cb->len += size;
	return true;
}

/* -------------------------------------------------------------------------- */
/* Instance & Physical Device                                                 */
/* -------------------------------------------------------------------------- */

static const char *const kInstExtensions[] = {
	"VK_KHR_surface",
	"VK_EXT_headless_surface",
	"VK_KHR_get_physical_device_properties2",
};

static const char *const kDevExtensions[] = {
	"VK_KHR_swapchain",
};

VkResult
vkEnumerateInstanceExtensionProperties(const char *pLayerName,
	uint32_t *pPropertyCount, VkExtensionProperties *pProperties)
{
	(void)pLayerName;
	uint32_t total = (uint32_t)(sizeof(kInstExtensions) / sizeof(kInstExtensions[0]));
	if (pPropertyCount == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pProperties == NULL) {
		*pPropertyCount = total;
		return VK_SUCCESS;
	}
	uint32_t n = (*pPropertyCount < total) ? *pPropertyCount : total;
	for (uint32_t i = 0; i < n; i++) {
		memset(&pProperties[i], 0, sizeof(pProperties[i]));
		snprintf(pProperties[i].extensionName,
			sizeof(pProperties[i].extensionName), "%s", kInstExtensions[i]);
		pProperties[i].specVersion = 1;
	}
	*pPropertyCount = n;
	return (n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult
vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo,
	const void *pAllocator, VkInstance *pInstance)
{
	(void)pAllocator;
	if (pInstance == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	*pInstance = NULL;

	struct VkInstance_T *inst = (struct VkInstance_T *)calloc(1, sizeof(*inst));
	if (inst == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	inst->loader_magic = ICD_LOADER_MAGIC;
	pthread_mutex_init(&inst->lock, NULL);

	const char *crc_env = getenv("RENKU_VENUS_PRESENT_CRC");
	inst->present_crc = (crc_env != NULL && crc_env[0] != '\0'
		&& strcmp(crc_env, "0") != 0);
	const char *modeb_env = getenv("RENKU_VENUS_MODE_B");
	inst->mode_b_no_readback = (modeb_env != NULL && modeb_env[0] != '\0'
		&& strcmp(modeb_env, "0") != 0);
	const char *hz_env = getenv("RENKU_VENUS_PRESENT_HZ");
	if (hz_env != NULL && hz_env[0] != '\0') {
		unsigned long hz = strtoul(hz_env, NULL, 10);
		if (hz >= 1 && hz <= 1000)
			inst->present_min_interval_ns = 1000000000ULL / (uint64_t)hz;
	}

	const char *sock = getenv("RENKU_VENUS_SOCKET");
	if (sock == NULL || sock[0] == '\0')
		sock = VENUS_CTRL_DEFAULT_SOCKET;

	const char *app_name = "renku-vk-app";
	if (pCreateInfo != NULL && pCreateInfo->pApplicationInfo != NULL &&
	    pCreateInfo->pApplicationInfo->pApplicationName != NULL)
		app_name = pCreateInfo->pApplicationInfo->pApplicationName;

	int rc = venus_client_connect(sock, app_name, &inst->client);
	if (rc < 0) {
		pthread_mutex_destroy(&inst->lock);
		free(inst);
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	rc = venus_client_ctx_create(inst->client, VENUS_CAPSET_ID_VENUS,
		app_name, &inst->ctx_id);
	if (rc < 0) {
		venus_client_disconnect(inst->client);
		pthread_mutex_destroy(&inst->lock);
		free(inst);
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	/* Query guest physical device properties */
	struct rvk_req_hdr qreq = { RVK_WIRE_MAGIC, RVK_OP_GET_PHYS_PROPS, 0, 0 };
	uint32_t got = 0;
	VkResult vr = icd_exec(inst, &qreq, sizeof(qreq),
		&inst->phys_dev.props, sizeof(inst->phys_dev.props), &got);
	if (vr != VK_SUCCESS || got < sizeof(inst->phys_dev.props)) {
		venus_client_ctx_destroy(inst->client, inst->ctx_id);
		venus_client_disconnect(inst->client);
		pthread_mutex_destroy(&inst->lock);
		free(inst);
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	if (inst->phys_dev.props.mem_type_count > 32U)
		inst->phys_dev.props.mem_type_count = 32U;
	if (inst->phys_dev.props.mem_heap_count > 16U)
		inst->phys_dev.props.mem_heap_count = 16U;
	inst->phys_dev.props.device_name[sizeof(inst->phys_dev.props.device_name) - 1] = '\0';
	inst->phys_dev.loader_magic = ICD_LOADER_MAGIC;
	inst->phys_dev.instance = inst;
	inst->phys_loaded = true;
	*pInstance = inst;
	return VK_SUCCESS;
}

void
vkDestroyInstance(VkInstance instance, const void *pAllocator)
{
	(void)pAllocator;
	if (instance == NULL)
		return;
	if (instance->client != NULL) {
		if (instance->ctx_id != 0)
			(void)venus_client_ctx_destroy(instance->client, instance->ctx_id);
		venus_client_disconnect(instance->client);
	}
	pthread_mutex_destroy(&instance->lock);
	free(instance);
}

VkResult
vkEnumeratePhysicalDevices(VkInstance instance, uint32_t *pPhysicalDeviceCount,
	VkPhysicalDevice *pPhysicalDevices)
{
	if (instance == NULL || pPhysicalDeviceCount == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pPhysicalDevices == NULL) {
		*pPhysicalDeviceCount = 1;
		return VK_SUCCESS;
	}
	if (*pPhysicalDeviceCount == 0)
		return VK_INCOMPLETE;
	pPhysicalDevices[0] = &instance->phys_dev;
	*pPhysicalDeviceCount = 1;
	return VK_SUCCESS;
}

void
vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice,
	VkPhysicalDeviceProperties *pProperties)
{
	if (physicalDevice == NULL || pProperties == NULL)
		return;
	const struct rvk_rsp_phys_props *src = &physicalDevice->props;
	memset(pProperties, 0, sizeof(*pProperties));
	pProperties->apiVersion = src->api_version;
	pProperties->driverVersion = src->driver_version;
	pProperties->vendorID = src->vendor_id;
	pProperties->deviceID = src->device_id;
	pProperties->deviceType = src->device_type;
	snprintf(pProperties->deviceName, sizeof(pProperties->deviceName),
		"RenkuVenus (%s)", src->device_name);
	memcpy(pProperties->pipelineCacheUUID, src->pipeline_cache_uuid, 16);
}

void
vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice,
	VkPhysicalDeviceMemoryProperties *pMemoryProperties)
{
	if (physicalDevice == NULL || pMemoryProperties == NULL)
		return;
	const struct rvk_rsp_phys_props *src = &physicalDevice->props;
	memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
	pMemoryProperties->memoryTypeCount = src->mem_type_count;
	for (uint32_t i = 0; i < src->mem_type_count && i < 32; i++) {
		pMemoryProperties->memoryTypes[i].propertyFlags = src->mem_types[i].property_flags;
		pMemoryProperties->memoryTypes[i].heapIndex = src->mem_types[i].heap_index;
	}
	pMemoryProperties->memoryHeapCount = src->mem_heap_count;
	for (uint32_t i = 0; i < src->mem_heap_count && i < 16; i++) {
		pMemoryProperties->memoryHeaps[i].size = src->mem_heaps[i].size;
		pMemoryProperties->memoryHeaps[i].flags = src->mem_heaps[i].flags;
	}
}

void
vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physicalDevice,
	uint32_t *pQueueFamilyPropertyCount,
	VkQueueFamilyProperties *pQueueFamilyProperties)
{
	if (physicalDevice == NULL || pQueueFamilyPropertyCount == NULL)
		return;
	if (pQueueFamilyProperties == NULL) {
		*pQueueFamilyPropertyCount = 1;
		return;
	}
	if (*pQueueFamilyPropertyCount == 0)
		return;
	memset(&pQueueFamilyProperties[0], 0, sizeof(pQueueFamilyProperties[0]));
	pQueueFamilyProperties[0].queueFlags = physicalDevice->props.queue_flags
		? physicalDevice->props.queue_flags
		: (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
	pQueueFamilyProperties[0].queueCount = 1;
	pQueueFamilyProperties[0].timestampValidBits = 64;
	pQueueFamilyProperties[0].minImageTransferGranularity.width = 1;
	pQueueFamilyProperties[0].minImageTransferGranularity.height = 1;
	pQueueFamilyProperties[0].minImageTransferGranularity.depth = 1;
	*pQueueFamilyPropertyCount = 1;
}

VkResult
vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
	const char *pLayerName, uint32_t *pPropertyCount,
	VkExtensionProperties *pProperties)
{
	(void)physicalDevice;
	(void)pLayerName;
	uint32_t total = (uint32_t)(sizeof(kDevExtensions) / sizeof(kDevExtensions[0]));
	if (pPropertyCount == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pProperties == NULL) {
		*pPropertyCount = total;
		return VK_SUCCESS;
	}
	uint32_t n = (*pPropertyCount < total) ? *pPropertyCount : total;
	for (uint32_t i = 0; i < n; i++) {
		memset(&pProperties[i], 0, sizeof(pProperties[i]));
		snprintf(pProperties[i].extensionName,
			sizeof(pProperties[i].extensionName), "%s", kDevExtensions[i]);
		pProperties[i].specVersion = 1;
	}
	*pPropertyCount = n;
	return (n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult
vkCreateDevice(VkPhysicalDevice physicalDevice,
	const VkDeviceCreateInfo *pCreateInfo, const void *pAllocator,
	VkDevice *pDevice)
{
	(void)pCreateInfo;
	(void)pAllocator;
	if (physicalDevice == NULL || pDevice == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;

	struct VkDevice_T *dev = (struct VkDevice_T *)calloc(1, sizeof(*dev));
	if (dev == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	dev->loader_magic = ICD_LOADER_MAGIC;
	dev->instance = physicalDevice->instance;
	dev->phys = physicalDevice;
	dev->queue.loader_magic = ICD_LOADER_MAGIC;
	dev->queue.device = dev;
	dev->queue.family_index = 0;
	pthread_mutex_init(&dev->lock, NULL);

	*pDevice = dev;
	return VK_SUCCESS;
}

void
vkDestroyDevice(VkDevice device, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL)
		return;
	/* Free any remaining tracked host SHM blobs */
	if (device->cmd_blob.resource_id != 0) {
		(void)venus_client_blob_destroy(device->instance->client,
			device->instance->ctx_id, &device->cmd_blob);
		memset(&device->cmd_blob, 0, sizeof(device->cmd_blob));
		device->cmd_blob_cap = 0;
	}
	for (uint32_t i = 0; i < ICD_MAX_MEM_TRACK; i++) {
		if (device->mems[i].in_use) {
			if (device->mems[i].shm_blob.resource_id != 0)
				(void)venus_client_blob_destroy(device->instance->client,
					device->instance->ctx_id, &device->mems[i].shm_blob);
			device->mems[i].in_use = false;
		}
	}
	pthread_mutex_destroy(&device->lock);
	free(device);
}

void
vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex,
	uint32_t queueIndex, VkQueue *pQueue)
{
	(void)queueFamilyIndex;
	(void)queueIndex;
	if (device != NULL && pQueue != NULL)
		*pQueue = &device->queue;
}

VkResult
vkDeviceWaitIdle(VkDevice device)
{
	(void)device;
	return VK_SUCCESS;
}

VkResult
vkQueueWaitIdle(VkQueue queue)
{
	(void)queue;
	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Memory (Zero-Copy BAR2 SHM for HOST_VISIBLE, Guest VRAM for DEVICE_LOCAL)  */
/* -------------------------------------------------------------------------- */

VkResult
vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
	const void *pAllocator, VkDeviceMemory *pMemory)
{
	(void)pAllocator;
	if (device == NULL || pAllocateInfo == NULL || pMemory == NULL ||
	    pAllocateInfo->allocationSize == 0 ||
	    pAllocateInfo->allocationSize > (1ULL << 30) ||
	    pAllocateInfo->memoryTypeIndex >= device->phys->props.mem_type_count)
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;

	uint32_t id = icd_alloc_id(device);
	bool host_vis = (device->phys->props.mem_types[pAllocateInfo->memoryTypeIndex].property_flags
		& VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;

	struct rvk_mem_record *rec = NULL;
	pthread_mutex_lock(&device->lock);
	for (uint32_t i = 0; i < ICD_MAX_MEM_TRACK; i++) {
		if (!device->mems[i].in_use) {
			rec = &device->mems[i];
			memset(rec, 0, sizeof(*rec));
			rec->in_use = true;
			/* Leave id == 0 until fully initialized so concurrent lookups skip it */
			break;
		}
	}
	pthread_mutex_unlock(&device->lock);
	if (rec == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;

	struct venus_blob shm_blob;
	memset(&shm_blob, 0, sizeof(shm_blob));
	if (host_vis) {
		uint64_t aligned = (pAllocateInfo->allocationSize + 4095ULL) & ~4095ULL;
		int rc = venus_client_blob_create(device->instance->client,
			device->instance->ctx_id, VENUS_BLOB_MEM_HOST3D_GUEST,
			VENUS_BLOB_FLAG_MAPPABLE, id, aligned, &shm_blob);
		if (rc < 0) {
			pthread_mutex_lock(&device->lock);
			memset(rec, 0, sizeof(*rec));
			pthread_mutex_unlock(&device->lock);
			return VK_ERROR_OUT_OF_DEVICE_MEMORY;
		}
	}

	struct rvk_req_alloc_mem req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_ALLOC_MEM;
	req.hdr.obj_id = id;
	req.size = pAllocateInfo->allocationSize;
	req.mem_type_index = pAllocateInfo->memoryTypeIndex;
	req.shm_resource_id = shm_blob.resource_id;
	req.shm_offset = shm_blob.shm_offset;

	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr != VK_SUCCESS) {
		if (shm_blob.resource_id != 0)
			(void)venus_client_blob_destroy(device->instance->client,
				device->instance->ctx_id, &shm_blob);
		pthread_mutex_lock(&device->lock);
		memset(rec, 0, sizeof(*rec));
		pthread_mutex_unlock(&device->lock);
		return vr;
	}

	pthread_mutex_lock(&device->lock);
	rec->size = pAllocateInfo->allocationSize;
	rec->mem_type_index = pAllocateInfo->memoryTypeIndex;
	rec->host_visible = host_vis;
	rec->mapped = false;
	rec->shm_blob = shm_blob;
	rec->id = id;
	pthread_mutex_unlock(&device->lock);

	*pMemory = (VkDeviceMemory)id;
	return VK_SUCCESS;
}

void
vkFreeMemory(VkDevice device, VkDeviceMemory memory, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || memory == 0)
		return;
	uint32_t id = (uint32_t)memory;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_FREE_MEM, id, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);

	pthread_mutex_lock(&device->lock);
	struct rvk_mem_record *rec = icd_find_mem(device, id);
	if (rec != NULL) {
		if (rec->shm_blob.resource_id != 0)
			(void)venus_client_blob_destroy(device->instance->client,
				device->instance->ctx_id, &rec->shm_blob);
		memset(rec, 0, sizeof(*rec));
	}
	pthread_mutex_unlock(&device->lock);
}

VkResult
vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
	VkDeviceSize size, VkFlags flags, void **ppData)
{
	(void)flags;
	if (device == NULL || memory == 0 || ppData == NULL)
		return VK_ERROR_MEMORY_MAP_FAILED;

	pthread_mutex_lock(&device->lock);
	struct rvk_mem_record *rec = icd_find_mem(device, (uint32_t)memory);
	if (rec == NULL || !rec->host_visible || rec->shm_blob.host_ptr == NULL ||
	    offset > rec->size ||
	    (size != VK_WHOLE_SIZE && (offset + size < offset || offset + size > rec->size))) {
		pthread_mutex_unlock(&device->lock);
		return VK_ERROR_MEMORY_MAP_FAILED;
	}
	rec->mapped = true;
	bool need_sync = device->has_async_submit;
	device->has_async_submit = false;
	*ppData = (uint8_t *)rec->shm_blob.host_ptr + offset;
	pthread_mutex_unlock(&device->lock);
	if (need_sync) {
		struct rvk_req_mem_sync req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_INVALIDATE_MEM;
		req.hdr.obj_id = (uint32_t)memory;
		req.offset = offset;
		req.size = size;
		(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	}
	return VK_SUCCESS;
}

void
vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
	if (device == NULL || memory == 0)
		return;
	uint32_t id = (uint32_t)memory;
	struct rvk_req_mem_sync req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_FLUSH_MEM;
	req.hdr.obj_id = id;
	req.offset = 0;
	req.size = VK_WHOLE_SIZE;
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);

	pthread_mutex_lock(&device->lock);
	struct rvk_mem_record *rec = icd_find_mem(device, id);
	if (rec != NULL)
		rec->mapped = false;
	pthread_mutex_unlock(&device->lock);
}

VkResult
vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
	const VkMappedMemoryRange *pMemoryRanges)
{
	if (device == NULL || (memoryRangeCount > 0 && pMemoryRanges == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < memoryRangeCount; i++) {
		struct rvk_req_mem_sync req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_FLUSH_MEM;
		req.hdr.obj_id = (uint32_t)pMemoryRanges[i].memory;
		req.offset = pMemoryRanges[i].offset;
		req.size = pMemoryRanges[i].size;
		VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
		if (vr != VK_SUCCESS)
			return vr;
	}
	return VK_SUCCESS;
}

VkResult
vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
	const VkMappedMemoryRange *pMemoryRanges)
{
	if (device == NULL || (memoryRangeCount > 0 && pMemoryRanges == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < memoryRangeCount; i++) {
		struct rvk_req_mem_sync req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_INVALIDATE_MEM;
		req.hdr.obj_id = (uint32_t)pMemoryRanges[i].memory;
		req.offset = pMemoryRanges[i].offset;
		req.size = pMemoryRanges[i].size;
		VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
		if (vr != VK_SUCCESS)
			return vr;
	}
	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Buffers, Images, ImageViews                                                */
/* -------------------------------------------------------------------------- */

VkResult
vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *pCreateInfo,
	const void *pAllocator, VkBuffer *pBuffer)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pBuffer == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;

	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_buffer req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_BUFFER;
	req.hdr.obj_id = id;
	req.size = pCreateInfo->size;
	req.usage = pCreateInfo->usage;
	req.sharing_mode = (uint32_t)pCreateInfo->sharingMode;

	struct {
		uint64_t size;
		uint64_t alignment;
		uint32_t memory_type_bits;
		uint32_t reserved;
	} mr_wire;
	memset(&mr_wire, 0, sizeof(mr_wire));
	uint32_t got = 0;
	VkResult vr = icd_exec(device->instance, &req, sizeof(req),
		&mr_wire, sizeof(mr_wire), &got);
	if (vr != VK_SUCCESS)
		return vr;

	VkMemoryRequirements mr = { mr_wire.size, mr_wire.alignment, mr_wire.memory_type_bits };
	pthread_mutex_lock(&device->lock);
	icd_store_reqs(device->buf_reqs, id, &mr);
	pthread_mutex_unlock(&device->lock);

	*pBuffer = (VkBuffer)id;
	return VK_SUCCESS;
}

void
vkDestroyBuffer(VkDevice device, VkBuffer buffer, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || buffer == 0)
		return;
	uint32_t id = (uint32_t)buffer;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_BUFFER, id, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	pthread_mutex_lock(&device->lock);
	icd_del_reqs(device->buf_reqs, id);
	pthread_mutex_unlock(&device->lock);
}

void
vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
	VkMemoryRequirements *pMemoryRequirements)
{
	if (device == NULL || pMemoryRequirements == NULL)
		return;
	memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
	pthread_mutex_lock(&device->lock);
	(void)icd_get_reqs(device->buf_reqs, (uint32_t)buffer, pMemoryRequirements);
	pthread_mutex_unlock(&device->lock);
}

VkResult
vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
	VkDeviceSize memoryOffset)
{
	if (device == NULL || buffer == 0 || memory == 0)
		return VK_ERROR_INITIALIZATION_FAILED;
	struct rvk_req_bind_mem req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_BIND_BUFFER_MEM;
	req.hdr.obj_id = (uint32_t)buffer;
	req.mem_id = (uint32_t)memory;
	req.mem_offset = memoryOffset;
	return icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
	const void *pAllocator, VkImage *pImage)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pImage == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;

	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_image req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_IMAGE;
	req.hdr.obj_id = id;
	req.image_type = (uint32_t)pCreateInfo->imageType;
	req.format = (uint32_t)pCreateInfo->format;
	req.width = pCreateInfo->extent.width;
	req.height = pCreateInfo->extent.height;
	req.depth = pCreateInfo->extent.depth;
	req.mip_levels = pCreateInfo->mipLevels;
	req.array_layers = pCreateInfo->arrayLayers;
	req.samples = (uint32_t)pCreateInfo->samples;
	req.tiling = (uint32_t)pCreateInfo->tiling;
	req.usage = pCreateInfo->usage;
	req.initial_layout = (uint32_t)pCreateInfo->initialLayout;

	struct {
		uint64_t size;
		uint64_t alignment;
		uint32_t memory_type_bits;
		uint32_t reserved;
	} mr_wire;
	memset(&mr_wire, 0, sizeof(mr_wire));
	uint32_t got = 0;
	VkResult vr = icd_exec(device->instance, &req, sizeof(req),
		&mr_wire, sizeof(mr_wire), &got);
	if (vr != VK_SUCCESS)
		return vr;

	VkMemoryRequirements mr = { mr_wire.size, mr_wire.alignment, mr_wire.memory_type_bits };
	pthread_mutex_lock(&device->lock);
	icd_store_reqs(device->img_reqs, id, &mr);
	pthread_mutex_unlock(&device->lock);

	*pImage = (VkImage)id;
	return VK_SUCCESS;
}

void
vkDestroyImage(VkDevice device, VkImage image, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || image == 0)
		return;
	uint32_t id = (uint32_t)image;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_IMAGE, id, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	pthread_mutex_lock(&device->lock);
	icd_del_reqs(device->img_reqs, id);
	pthread_mutex_unlock(&device->lock);
}

void
vkGetImageMemoryRequirements(VkDevice device, VkImage image,
	VkMemoryRequirements *pMemoryRequirements)
{
	if (device == NULL || pMemoryRequirements == NULL)
		return;
	memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
	pthread_mutex_lock(&device->lock);
	(void)icd_get_reqs(device->img_reqs, (uint32_t)image, pMemoryRequirements);
	pthread_mutex_unlock(&device->lock);
}

VkResult
vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
	VkDeviceSize memoryOffset)
{
	if (device == NULL || image == 0 || memory == 0)
		return VK_ERROR_INITIALIZATION_FAILED;
	struct rvk_req_bind_mem req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_BIND_IMAGE_MEM;
	req.hdr.obj_id = (uint32_t)image;
	req.mem_id = (uint32_t)memory;
	req.mem_offset = memoryOffset;
	return icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *pCreateInfo,
	const void *pAllocator, VkImageView *pView)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pView == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_image_view req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_IMAGE_VIEW;
	req.hdr.obj_id = id;
	req.image_id = (uint32_t)pCreateInfo->image;
	req.view_type = (uint32_t)pCreateInfo->viewType;
	req.format = (uint32_t)pCreateInfo->format;
	req.aspect_mask = pCreateInfo->subresourceRange.aspectMask;
	req.base_mip = pCreateInfo->subresourceRange.baseMipLevel;
	req.level_count = pCreateInfo->subresourceRange.levelCount;
	req.base_layer = pCreateInfo->subresourceRange.baseArrayLayer;
	req.layer_count = pCreateInfo->subresourceRange.layerCount;

	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pView = (VkImageView)id;
	return vr;
}

void
vkDestroyImageView(VkDevice device, VkImageView imageView, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || imageView == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_IMAGE_VIEW, (uint32_t)imageView, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

/* -------------------------------------------------------------------------- */
/* Shaders, Descriptors, Layouts, RenderPass, Framebuffer, Pipelines          */
/* -------------------------------------------------------------------------- */

VkResult
vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *pCreateInfo,
	const void *pAllocator, VkShaderModule *pShaderModule)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pShaderModule == NULL ||
	    pCreateInfo->codeSize == 0 || (pCreateInfo->codeSize & 3U) != 0 ||
	    pCreateInfo->codeSize > (4U << 20) ||
	    pCreateInfo->pCode == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;

	uint32_t id = icd_alloc_id(device);
	if (pCreateInfo->codeSize <= RVK_MAX_INLINE_SPIRV) {
		size_t total = sizeof(struct rvk_req_create_shader) + pCreateInfo->codeSize;
		uint8_t *buf = (uint8_t *)malloc(total);
		if (buf == NULL)
			return VK_ERROR_OUT_OF_HOST_MEMORY;
		struct rvk_req_create_shader req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_CREATE_SHADER;
		req.hdr.obj_id = id;
		req.code_size = (uint32_t)pCreateInfo->codeSize;
		memcpy(buf, &req, sizeof(req));
		memcpy(buf + sizeof(req), pCreateInfo->pCode, pCreateInfo->codeSize);
		VkResult vr = icd_exec(device->instance, buf, (uint32_t)total, NULL, 0, NULL);
		free(buf);
		if (vr == VK_SUCCESS)
			*pShaderModule = (VkShaderModule)id;
		return vr;
	}

	/* Large SPIR-V module: zero-copy upload via temporary BAR2 SHM blob */
	uint64_t aligned = (pCreateInfo->codeSize + 4095ULL) & ~4095ULL;
	struct venus_blob blob;
	if (venus_client_blob_create(device->instance->client,
	    device->instance->ctx_id, VENUS_BLOB_MEM_GUEST,
	    VENUS_BLOB_FLAG_MAPPABLE, 0, aligned, &blob) < 0)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	memcpy(blob.host_ptr, pCreateInfo->pCode, pCreateInfo->codeSize);

	struct rvk_req_create_shader req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_SHADER;
	req.hdr.obj_id = id;
	req.code_size = (uint32_t)pCreateInfo->codeSize;
	req.shm_resource_id = blob.resource_id;
	req.shm_offset = blob.shm_offset;
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	(void)venus_client_blob_destroy(device->instance->client,
		device->instance->ctx_id, &blob);
	if (vr == VK_SUCCESS)
		*pShaderModule = (VkShaderModule)id;
	return vr;
}

void
vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule,
	const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || shaderModule == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_SHADER, (uint32_t)shaderModule, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateDescriptorSetLayout(VkDevice device,
	const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
	const void *pAllocator, VkDescriptorSetLayout *pSetLayout)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pSetLayout == NULL ||
	    pCreateInfo->bindingCount > RVK_MAX_DESC_BINDINGS ||
	    (pCreateInfo->bindingCount > 0 && pCreateInfo->pBindings == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_desc_set_layout req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_DESC_SET_LAYOUT;
	req.hdr.obj_id = id;
	req.binding_count = pCreateInfo->bindingCount;
	for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++) {
		req.bindings[i].binding = pCreateInfo->pBindings[i].binding;
		req.bindings[i].descriptor_type = (uint32_t)pCreateInfo->pBindings[i].descriptorType;
		req.bindings[i].descriptor_count = pCreateInfo->pBindings[i].descriptorCount;
		req.bindings[i].stage_flags = pCreateInfo->pBindings[i].stageFlags;
	}
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pSetLayout = (VkDescriptorSetLayout)id;
	return vr;
}

void
vkDestroyDescriptorSetLayout(VkDevice device,
	VkDescriptorSetLayout descriptorSetLayout, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || descriptorSetLayout == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_DESC_SET_LAYOUT,
		(uint32_t)descriptorSetLayout, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateDescriptorPool(VkDevice device,
	const VkDescriptorPoolCreateInfo *pCreateInfo, const void *pAllocator,
	VkDescriptorPool *pDescriptorPool)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pDescriptorPool == NULL ||
	    pCreateInfo->poolSizeCount == 0 || pCreateInfo->poolSizeCount > 8 ||
	    pCreateInfo->pPoolSizes == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_desc_pool req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_DESC_POOL;
	req.hdr.obj_id = id;
	req.max_sets = pCreateInfo->maxSets;
	req.pool_size_count = pCreateInfo->poolSizeCount;
	for (uint32_t i = 0; i < pCreateInfo->poolSizeCount; i++) {
		req.pool_sizes[i].type = (uint32_t)pCreateInfo->pPoolSizes[i].type;
		req.pool_sizes[i].count = pCreateInfo->pPoolSizes[i].descriptorCount;
	}
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pDescriptorPool = (VkDescriptorPool)id;
	return vr;
}

void
vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
	const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || descriptorPool == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_DESC_POOL,
		(uint32_t)descriptorPool, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkAllocateDescriptorSets(VkDevice device,
	const VkDescriptorSetAllocateInfo *pAllocateInfo,
	VkDescriptorSet *pDescriptorSets)
{
	if (device == NULL || pAllocateInfo == NULL || pDescriptorSets == NULL ||
	    (pAllocateInfo->descriptorSetCount > 0 && pAllocateInfo->pSetLayouts == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; i++) {
		uint32_t id = icd_alloc_id(device);
		struct rvk_req_alloc_desc_set req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_ALLOC_DESC_SET;
		req.hdr.obj_id = id;
		req.pool_id = (uint32_t)pAllocateInfo->descriptorPool;
		req.layout_id = (uint32_t)pAllocateInfo->pSetLayouts[i];
		VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
		if (vr != VK_SUCCESS)
			return vr;
		pDescriptorSets[i] = (VkDescriptorSet)id;
	}
	return VK_SUCCESS;
}

void
vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount,
	const VkWriteDescriptorSet *pDescriptorWrites,
	uint32_t descriptorCopyCount, const void *pDescriptorCopies)
{
	(void)descriptorCopyCount;
	(void)pDescriptorCopies;
	if (device == NULL || (descriptorWriteCount > 0 && pDescriptorWrites == NULL))
		return;
	for (uint32_t i = 0; i < descriptorWriteCount; i++) {
		if (pDescriptorWrites[i].pBufferInfo == NULL)
			continue;
		struct rvk_req_update_desc_buffer req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_UPDATE_DESC_BUFFER;
		req.hdr.obj_id = (uint32_t)pDescriptorWrites[i].dstSet;
		req.binding = pDescriptorWrites[i].dstBinding;
		req.descriptor_type = (uint32_t)pDescriptorWrites[i].descriptorType;
		req.buffer_id = (uint32_t)pDescriptorWrites[i].pBufferInfo->buffer;
		req.offset = pDescriptorWrites[i].pBufferInfo->offset;
		req.range = pDescriptorWrites[i].pBufferInfo->range;
		(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	}
}

VkResult
vkCreatePipelineLayout(VkDevice device,
	const VkPipelineLayoutCreateInfo *pCreateInfo, const void *pAllocator,
	VkPipelineLayout *pPipelineLayout)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pPipelineLayout == NULL ||
	    pCreateInfo->setLayoutCount > 4 || pCreateInfo->pushConstantRangeCount > 4 ||
	    (pCreateInfo->setLayoutCount > 0 && pCreateInfo->pSetLayouts == NULL) ||
	    (pCreateInfo->pushConstantRangeCount > 0 && pCreateInfo->pPushConstantRanges == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_pipeline_layout req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_PIPELINE_LAYOUT;
	req.hdr.obj_id = id;
	req.set_layout_count = pCreateInfo->setLayoutCount;
	req.push_range_count = pCreateInfo->pushConstantRangeCount;
	for (uint32_t i = 0; i < pCreateInfo->setLayoutCount; i++)
		req.set_layout_ids[i] = (uint32_t)pCreateInfo->pSetLayouts[i];
	for (uint32_t i = 0; i < pCreateInfo->pushConstantRangeCount; i++) {
		req.push_ranges[i].stage_flags = pCreateInfo->pPushConstantRanges[i].stageFlags;
		req.push_ranges[i].offset = pCreateInfo->pPushConstantRanges[i].offset;
		req.push_ranges[i].size = pCreateInfo->pPushConstantRanges[i].size;
	}
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pPipelineLayout = (VkPipelineLayout)id;
	return vr;
}

void
vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout pipelineLayout,
	const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || pipelineLayout == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_PIPELINE_LAYOUT,
		(uint32_t)pipelineLayout, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *pCreateInfo,
	const void *pAllocator, VkRenderPass *pRenderPass)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pRenderPass == NULL ||
	    pCreateInfo->subpassCount == 0 || pCreateInfo->pSubpasses == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	const VkSubpassDescription *sp = &pCreateInfo->pSubpasses[0];
	if (sp->colorAttachmentCount > RVK_MAX_ATTACHMENTS ||
	    (sp->colorAttachmentCount > 0 &&
	     (sp->pColorAttachments == NULL || pCreateInfo->pAttachments == NULL)) ||
	    (sp->pDepthStencilAttachment != NULL && pCreateInfo->pAttachments == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;

	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_render_pass req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_RENDER_PASS;
	req.hdr.obj_id = id;
	req.color_count = sp->colorAttachmentCount;
	for (uint32_t i = 0; i < sp->colorAttachmentCount; i++) {
		uint32_t ai = sp->pColorAttachments[i].attachment;
		if (ai >= pCreateInfo->attachmentCount)
			return VK_ERROR_INITIALIZATION_FAILED;
		const VkAttachmentDescription *a = &pCreateInfo->pAttachments[ai];
		req.color[i].format = (uint32_t)a->format;
		req.color[i].samples = (uint32_t)a->samples;
		req.color[i].load_op = (uint32_t)a->loadOp;
		req.color[i].store_op = (uint32_t)a->storeOp;
		req.color[i].initial_layout = (uint32_t)a->initialLayout;
		req.color[i].final_layout = (uint32_t)a->finalLayout;
	}
	if (sp->pDepthStencilAttachment != NULL &&
	    sp->pDepthStencilAttachment->attachment < pCreateInfo->attachmentCount) {
		const VkAttachmentDescription *a =
			&pCreateInfo->pAttachments[sp->pDepthStencilAttachment->attachment];
		req.has_depth = 1;
		req.depth.format = (uint32_t)a->format;
		req.depth.samples = (uint32_t)a->samples;
		req.depth.load_op = (uint32_t)a->loadOp;
		req.depth.store_op = (uint32_t)a->storeOp;
		req.depth.initial_layout = (uint32_t)a->initialLayout;
		req.depth.final_layout = (uint32_t)a->finalLayout;
	}
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pRenderPass = (VkRenderPass)id;
	return vr;
}

void
vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass,
	const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || renderPass == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_RENDER_PASS,
		(uint32_t)renderPass, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo *pCreateInfo,
	const void *pAllocator, VkFramebuffer *pFramebuffer)
{
	(void)pAllocator;
	if (device == NULL || pCreateInfo == NULL || pFramebuffer == NULL ||
	    pCreateInfo->attachmentCount > RVK_MAX_ATTACHMENTS + 1 ||
	    (pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	uint32_t id = icd_alloc_id(device);
	struct rvk_req_create_framebuffer req;
	memset(&req, 0, sizeof(req));
	req.hdr.magic = RVK_WIRE_MAGIC;
	req.hdr.op = RVK_OP_CREATE_FRAMEBUFFER;
	req.hdr.obj_id = id;
	req.render_pass_id = (uint32_t)pCreateInfo->renderPass;
	req.attachment_count = pCreateInfo->attachmentCount;
	for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++)
		req.attachment_view_ids[i] = (uint32_t)pCreateInfo->pAttachments[i];
	req.width = pCreateInfo->width;
	req.height = pCreateInfo->height;
	req.layers = pCreateInfo->layers;
	VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
	if (vr == VK_SUCCESS)
		*pFramebuffer = (VkFramebuffer)id;
	return vr;
}

void
vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
	const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || framebuffer == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_FRAMEBUFFER,
		(uint32_t)framebuffer, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

VkResult
vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache,
	uint32_t createInfoCount, const VkGraphicsPipelineCreateInfo *pCreateInfos,
	const void *pAllocator, VkPipeline *pPipelines)
{
	(void)pipelineCache;
	(void)pAllocator;
	if (device == NULL || pCreateInfos == NULL || pPipelines == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;

	for (uint32_t n = 0; n < createInfoCount; n++) {
		const VkGraphicsPipelineCreateInfo *ci = &pCreateInfos[n];
		uint32_t id = icd_alloc_id(device);
		struct rvk_req_create_graphics_pipe req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_CREATE_GRAPHICS_PIPE;
		req.hdr.obj_id = id;
		req.layout_id = (uint32_t)ci->layout;
		req.render_pass_id = (uint32_t)ci->renderPass;

		if (ci->stageCount > 0 && ci->pStages == NULL)
			return VK_ERROR_INITIALIZATION_FAILED;
		for (uint32_t s = 0; s < ci->stageCount; s++) {
			if (ci->pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT)
				req.vert_shader_id = (uint32_t)ci->pStages[s].module;
			else if (ci->pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
				req.frag_shader_id = (uint32_t)ci->pStages[s].module;
		}
		if (ci->pInputAssemblyState != NULL)
			req.topology = (uint32_t)ci->pInputAssemblyState->topology;
		if (ci->pRasterizationState != NULL) {
			req.polygon_mode = (uint32_t)ci->pRasterizationState->polygonMode;
			req.cull_mode = ci->pRasterizationState->cullMode;
			req.front_face = (uint32_t)ci->pRasterizationState->frontFace;
		}
		if (ci->pColorBlendState != NULL && ci->pColorBlendState->attachmentCount > 0 &&
		    ci->pColorBlendState->pAttachments != NULL)
			req.blend_enable = ci->pColorBlendState->pAttachments[0].blendEnable;
		if (ci->pViewportState != NULL) {
			if (ci->pViewportState->pViewports != NULL) {
				req.viewport_x = ci->pViewportState->pViewports[0].x;
				req.viewport_y = ci->pViewportState->pViewports[0].y;
				req.viewport_w = ci->pViewportState->pViewports[0].width;
				req.viewport_h = ci->pViewportState->pViewports[0].height;
				req.viewport_min_depth = ci->pViewportState->pViewports[0].minDepth;
				req.viewport_max_depth = ci->pViewportState->pViewports[0].maxDepth;
			}
			if (ci->pViewportState->pScissors != NULL) {
				req.scissor_x = ci->pViewportState->pScissors[0].offset.x;
				req.scissor_y = ci->pViewportState->pScissors[0].offset.y;
				req.scissor_w = ci->pViewportState->pScissors[0].extent.width;
				req.scissor_h = ci->pViewportState->pScissors[0].extent.height;
			}
		}
		if (ci->pDynamicState != NULL && ci->pDynamicState->pDynamicStates != NULL) {
			for (uint32_t d = 0; d < ci->pDynamicState->dynamicStateCount; d++) {
				if (ci->pDynamicState->pDynamicStates[d] == VK_DYNAMIC_STATE_VIEWPORT)
					req.dynamic_viewport = 1;
				else if (ci->pDynamicState->pDynamicStates[d] == VK_DYNAMIC_STATE_SCISSOR)
					req.dynamic_scissor = 1;
			}
		}
		if (ci->pVertexInputState != NULL) {
			req.vertex_binding_count = ci->pVertexInputState->vertexBindingDescriptionCount;
			req.vertex_attr_count = ci->pVertexInputState->vertexAttributeDescriptionCount;
			if (req.vertex_binding_count > RVK_MAX_VERTEX_BINDINGS ||
			    req.vertex_attr_count > RVK_MAX_VERTEX_ATTRS ||
			    (req.vertex_binding_count > 0 && ci->pVertexInputState->pVertexBindingDescriptions == NULL) ||
			    (req.vertex_attr_count > 0 && ci->pVertexInputState->pVertexAttributeDescriptions == NULL))
				return VK_ERROR_INITIALIZATION_FAILED;
			for (uint32_t i = 0; i < req.vertex_binding_count; i++) {
				req.vertex_bindings[i].binding = ci->pVertexInputState->pVertexBindingDescriptions[i].binding;
				req.vertex_bindings[i].stride = ci->pVertexInputState->pVertexBindingDescriptions[i].stride;
				req.vertex_bindings[i].input_rate = (uint32_t)ci->pVertexInputState->pVertexBindingDescriptions[i].inputRate;
			}
			for (uint32_t i = 0; i < req.vertex_attr_count; i++) {
				req.vertex_attrs[i].location = ci->pVertexInputState->pVertexAttributeDescriptions[i].location;
				req.vertex_attrs[i].binding = ci->pVertexInputState->pVertexAttributeDescriptions[i].binding;
				req.vertex_attrs[i].format = (uint32_t)ci->pVertexInputState->pVertexAttributeDescriptions[i].format;
				req.vertex_attrs[i].offset = ci->pVertexInputState->pVertexAttributeDescriptions[i].offset;
			}
		}

		VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
		if (vr != VK_SUCCESS)
			return vr;
		pPipelines[n] = (VkPipeline)id;
	}
	return VK_SUCCESS;
}

VkResult
vkCreateComputePipelines(VkDevice device, VkPipelineCache pipelineCache,
	uint32_t createInfoCount, const VkComputePipelineCreateInfo *pCreateInfos,
	const void *pAllocator, VkPipeline *pPipelines)
{
	(void)pipelineCache;
	(void)pAllocator;
	if (device == NULL || pCreateInfos == NULL || pPipelines == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t n = 0; n < createInfoCount; n++) {
		uint32_t id = icd_alloc_id(device);
		struct rvk_req_create_compute_pipe req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_CREATE_COMPUTE_PIPE;
		req.hdr.obj_id = id;
		req.comp_shader_id = (uint32_t)pCreateInfos[n].stage.module;
		req.layout_id = (uint32_t)pCreateInfos[n].layout;
		snprintf(req.entry_name, sizeof(req.entry_name), "%s",
			pCreateInfos[n].stage.pName ? pCreateInfos[n].stage.pName : "main");
		VkResult vr = icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
		if (vr != VK_SUCCESS)
			return vr;
		pPipelines[n] = (VkPipeline)id;
	}
	return VK_SUCCESS;
}

void
vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const void *pAllocator)
{
	(void)pAllocator;
	if (device == NULL || pipeline == 0)
		return;
	struct rvk_req_hdr req = { RVK_WIRE_MAGIC, RVK_OP_DESTROY_PIPELINE,
		(uint32_t)pipeline, 0 };
	(void)icd_exec(device->instance, &req, sizeof(req), NULL, 0, NULL);
}

/* -------------------------------------------------------------------------- */
/* Client-Side Command Recording & Batched Submission                         */
/* -------------------------------------------------------------------------- */

VkResult
vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
	const void *pAllocator, VkCommandPool *pCommandPool)
{
	(void)pCreateInfo;
	(void)pAllocator;
	if (device == NULL || pCommandPool == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	*pCommandPool = (VkCommandPool)icd_alloc_id(device);
	return VK_SUCCESS;
}

void
vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool,
	const void *pAllocator)
{
	(void)device;
	(void)commandPool;
	(void)pAllocator;
}

VkResult
vkAllocateCommandBuffers(VkDevice device,
	const VkCommandBufferAllocateInfo *pAllocateInfo,
	VkCommandBuffer *pCommandBuffers)
{
	if (device == NULL || pAllocateInfo == NULL || pCommandBuffers == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; i++) {
		struct VkCommandBuffer_T *cb =
			(struct VkCommandBuffer_T *)calloc(1, sizeof(*cb));
		if (cb == NULL) {
			for (uint32_t j = 0; j < i; j++) {
				free(pCommandBuffers[j]->buf);
				free(pCommandBuffers[j]);
			}
			return VK_ERROR_OUT_OF_HOST_MEMORY;
		}
		cb->loader_magic = ICD_LOADER_MAGIC;
		cb->device = device;
		pCommandBuffers[i] = cb;
	}
	return VK_SUCCESS;
}

void
vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
	uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers)
{
	(void)device;
	(void)commandPool;
	if (pCommandBuffers == NULL)
		return;
	for (uint32_t i = 0; i < commandBufferCount; i++) {
		if (pCommandBuffers[i] != NULL) {
			free(pCommandBuffers[i]->buf);
			free(pCommandBuffers[i]);
		}
	}
}

VkResult
vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *pBeginInfo)
{
	(void)pBeginInfo;
	if (cb == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	cb->len = 0;
	cb->oom = false;
	cb->recording = true;
	return VK_SUCCESS;
}

VkResult
vkEndCommandBuffer(VkCommandBuffer cb)
{
	if (cb == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	cb->recording = false;
	return cb->oom ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
}

VkResult
vkResetCommandBuffer(VkCommandBuffer cb, VkFlags flags)
{
	(void)flags;
	if (cb == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	cb->len = 0;
	cb->oom = false;
	cb->recording = false;
	return VK_SUCCESS;
}

void
vkCmdBeginRenderPass(VkCommandBuffer cb,
	const VkRenderPassBeginInfo *pRenderPassBegin, int contents)
{
	(void)contents;
	if (pRenderPassBegin == NULL)
		return;
	struct rvk_cmd_begin_rp c;
	memset(&c, 0, sizeof(c));
	c.hdr.op = RVK_CMD_BEGIN_RENDER_PASS;
	c.hdr.size = sizeof(c);
	c.render_pass_id = (uint32_t)pRenderPassBegin->renderPass;
	c.framebuffer_id = (uint32_t)pRenderPassBegin->framebuffer;
	c.area_x = pRenderPassBegin->renderArea.offset.x;
	c.area_y = pRenderPassBegin->renderArea.offset.y;
	c.area_w = pRenderPassBegin->renderArea.extent.width;
	c.area_h = pRenderPassBegin->renderArea.extent.height;
	c.clear_count = pRenderPassBegin->clearValueCount;
	if (pRenderPassBegin->clearValueCount >= 1 && pRenderPassBegin->pClearValues != NULL)
		memcpy(c.clear_color, pRenderPassBegin->pClearValues[0].color.float32,
			sizeof(c.clear_color));
	if (pRenderPassBegin->clearValueCount >= 2 && pRenderPassBegin->pClearValues != NULL) {
		c.clear_depth = pRenderPassBegin->pClearValues[1].depthStencil.depth;
		c.clear_stencil = pRenderPassBegin->pClearValues[1].depthStencil.stencil;
	}
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdEndRenderPass(VkCommandBuffer cb)
{
	struct rvk_cmd_hdr h = { RVK_CMD_END_RENDER_PASS, sizeof(h) };
	(void)cb_append(cb, &h, sizeof(h));
}

void
vkCmdBindPipeline(VkCommandBuffer cb, int pipelineBindPoint, VkPipeline pipeline)
{
	struct rvk_cmd_bind_pipe c = {
		{ RVK_CMD_BIND_PIPELINE, sizeof(c) },
		(uint32_t)pipelineBindPoint, (uint32_t)pipeline
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdSetViewport(VkCommandBuffer cb, uint32_t firstViewport,
	uint32_t viewportCount, const VkViewport *pViewports)
{
	(void)firstViewport;
	if (viewportCount == 0 || pViewports == NULL)
		return;
	struct rvk_cmd_viewport c = {
		{ RVK_CMD_SET_VIEWPORT, sizeof(c) },
		pViewports[0].x, pViewports[0].y, pViewports[0].width,
		pViewports[0].height, pViewports[0].minDepth, pViewports[0].maxDepth
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdSetScissor(VkCommandBuffer cb, uint32_t firstScissor,
	uint32_t scissorCount, const VkRect2D *pScissors)
{
	(void)firstScissor;
	if (scissorCount == 0 || pScissors == NULL)
		return;
	struct rvk_cmd_scissor c = {
		{ RVK_CMD_SET_SCISSOR, sizeof(c) },
		pScissors[0].offset.x, pScissors[0].offset.y,
		pScissors[0].extent.width, pScissors[0].extent.height
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t firstBinding,
	uint32_t bindingCount, const VkBuffer *pBuffers, const VkDeviceSize *pOffsets)
{
	if (pBuffers == NULL || pOffsets == NULL)
		return;
	for (uint32_t i = 0; i < bindingCount; i++) {
		struct rvk_cmd_bind_vb c = {
			{ RVK_CMD_BIND_VERTEX_BUFFER, sizeof(c) },
			firstBinding + i, (uint32_t)pBuffers[i], pOffsets[i]
		};
		(void)cb_append(cb, &c, sizeof(c));
	}
}

void
vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset,
	int indexType)
{
	struct rvk_cmd_bind_ib c = {
		{ RVK_CMD_BIND_INDEX_BUFFER, sizeof(c) },
		(uint32_t)buffer, (uint32_t)indexType, offset
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdBindDescriptorSets(VkCommandBuffer cb, int pipelineBindPoint,
	VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount,
	const VkDescriptorSet *pDescriptorSets, uint32_t dynamicOffsetCount,
	const uint32_t *pDynamicOffsets)
{
	(void)dynamicOffsetCount;
	(void)pDynamicOffsets;
	if (pDescriptorSets == NULL)
		return;
	for (uint32_t i = 0; i < descriptorSetCount; i++) {
		struct rvk_cmd_bind_desc_set c = {
			{ RVK_CMD_BIND_DESC_SET, sizeof(c) },
			(uint32_t)pipelineBindPoint, (uint32_t)layout,
			firstSet + i, (uint32_t)pDescriptorSets[i]
		};
		(void)cb_append(cb, &c, sizeof(c));
	}
}

void
vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout,
	VkFlags stageFlags, uint32_t offset, uint32_t size, const void *pValues)
{
	if (pValues == NULL || size == 0 || size > RVK_MAX_PUSH_CONST_BYTES)
		return;
	uint32_t padded = (size + 3U) & ~3U;
	uint8_t tmp[sizeof(struct rvk_cmd_push_constants) + RVK_MAX_PUSH_CONST_BYTES];
	struct rvk_cmd_push_constants c;
	memset(&c, 0, sizeof(c));
	c.hdr.op = RVK_CMD_PUSH_CONSTANTS;
	c.hdr.size = (uint32_t)sizeof(c) + padded;
	c.layout_id = (uint32_t)layout;
	c.stage_flags = stageFlags;
	c.offset = offset;
	c.data_size = size;
	memset(tmp, 0, c.hdr.size);
	memcpy(tmp, &c, sizeof(c));
	memcpy(tmp + sizeof(c), pValues, size);
	(void)cb_append(cb, tmp, c.hdr.size);
}

void
vkCmdDraw(VkCommandBuffer cb, uint32_t vertexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstInstance)
{
	struct rvk_cmd_draw c = {
		{ RVK_CMD_DRAW, sizeof(c) },
		vertexCount, instanceCount, firstVertex, firstInstance
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t indexCount,
	uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
	uint32_t firstInstance)
{
	struct rvk_cmd_draw_indexed c = {
		{ RVK_CMD_DRAW_INDEXED, sizeof(c) },
		indexCount, instanceCount, firstIndex, vertexOffset, firstInstance
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdDispatch(VkCommandBuffer cb, uint32_t groupCountX, uint32_t groupCountY,
	uint32_t groupCountZ)
{
	struct rvk_cmd_dispatch c = {
		{ RVK_CMD_DISPATCH, sizeof(c) },
		groupCountX, groupCountY, groupCountZ
	};
	(void)cb_append(cb, &c, sizeof(c));
}

void
vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer srcBuffer, VkBuffer dstBuffer,
	uint32_t regionCount, const VkBufferCopy *pRegions)
{
	if (pRegions == NULL)
		return;
	for (uint32_t i = 0; i < regionCount; i++) {
		struct rvk_cmd_copy_buffer c = {
			{ RVK_CMD_COPY_BUFFER, sizeof(c) },
			(uint32_t)srcBuffer, (uint32_t)dstBuffer,
			pRegions[i].srcOffset, pRegions[i].dstOffset, pRegions[i].size
		};
		(void)cb_append(cb, &c, sizeof(c));
	}
}

void
vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage srcImage, int srcImageLayout,
	VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
	if (pRegions == NULL)
		return;
	for (uint32_t i = 0; i < regionCount; i++) {
		struct rvk_cmd_copy_img_buf c = {
			{ RVK_CMD_COPY_IMAGE_TO_BUFFER, sizeof(c) },
			(uint32_t)srcImage, (uint32_t)dstBuffer, (uint32_t)srcImageLayout,
			pRegions[i].imageExtent.width, pRegions[i].imageExtent.height,
			pRegions[i].imageSubresource.aspectMask, pRegions[i].bufferOffset
		};
		(void)cb_append(cb, &c, sizeof(c));
	}
}

void
vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer srcBuffer, VkImage dstImage,
	int dstImageLayout, uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
	if (pRegions == NULL)
		return;
	for (uint32_t i = 0; i < regionCount; i++) {
		struct rvk_cmd_copy_img_buf c = {
			{ RVK_CMD_COPY_BUFFER_TO_IMAGE, sizeof(c) },
			(uint32_t)dstImage, (uint32_t)srcBuffer, (uint32_t)dstImageLayout,
			pRegions[i].imageExtent.width, pRegions[i].imageExtent.height,
			pRegions[i].imageSubresource.aspectMask, pRegions[i].bufferOffset
		};
		(void)cb_append(cb, &c, sizeof(c));
	}
}

void
vkCmdPipelineBarrier(VkCommandBuffer cb, VkFlags srcStageMask,
	VkFlags dstStageMask, VkFlags dependencyFlags, uint32_t memoryBarrierCount,
	const VkMemoryBarrier *pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
	const void *pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
	const VkImageMemoryBarrier *pImageMemoryBarriers)
{
	(void)dependencyFlags;
	(void)bufferMemoryBarrierCount;
	(void)pBufferMemoryBarriers;
	if (pMemoryBarriers != NULL) {
		for (uint32_t i = 0; i < memoryBarrierCount; i++) {
			struct rvk_cmd_memory_barrier c = {
				{ RVK_CMD_MEMORY_BARRIER, sizeof(c) },
				srcStageMask, dstStageMask,
				pMemoryBarriers[i].srcAccessMask, pMemoryBarriers[i].dstAccessMask
			};
			(void)cb_append(cb, &c, sizeof(c));
		}
	}
	if (pImageMemoryBarriers != NULL) {
		for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
			struct rvk_cmd_image_barrier c = {
				{ RVK_CMD_IMAGE_BARRIER, sizeof(c) },
				(uint32_t)pImageMemoryBarriers[i].image,
				srcStageMask, dstStageMask,
				pImageMemoryBarriers[i].srcAccessMask,
				pImageMemoryBarriers[i].dstAccessMask,
				(uint32_t)pImageMemoryBarriers[i].oldLayout,
				(uint32_t)pImageMemoryBarriers[i].newLayout,
				pImageMemoryBarriers[i].subresourceRange.aspectMask
			};
			(void)cb_append(cb, &c, sizeof(c));
		}
	}
}

/* -------------------------------------------------------------------------- */
/* Synchronization & Queue Submission                                         */
/* -------------------------------------------------------------------------- */

VkResult
vkCreateFence(VkDevice device, const VkFenceCreateInfo *pCreateInfo,
	const void *pAllocator, VkFence *pFence)
{
	(void)device;
	(void)pAllocator;
	if (pFence == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	struct rvk_fence_obj *f = (struct rvk_fence_obj *)calloc(1, sizeof(*f));
	if (f == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	if (pCreateInfo != NULL && (pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT) != 0)
		f->signaled = true;
	*pFence = (VkFence)(uintptr_t)f;
	return VK_SUCCESS;
}

void
vkDestroyFence(VkDevice device, VkFence fence, const void *pAllocator)
{
	(void)device;
	(void)pAllocator;
	free((void *)(uintptr_t)fence);
}

VkResult
vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence *pFences)
{
	(void)device;
	if (fenceCount > 0 && pFences == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < fenceCount; i++) {
		struct rvk_fence_obj *f = (struct rvk_fence_obj *)(uintptr_t)pFences[i];
		if (f != NULL)
			f->signaled = false;
	}
	return VK_SUCCESS;
}

VkResult
vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence *pFences,
	VkBool32 waitAll, uint64_t timeout)
{
	(void)device;
	(void)waitAll;
	(void)timeout;
	if (fenceCount > 0 && pFences == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	for (uint32_t i = 0; i < fenceCount; i++) {
		struct rvk_fence_obj *f = (struct rvk_fence_obj *)(uintptr_t)pFences[i];
		if (f != NULL && !f->signaled)
			return VK_TIMEOUT;
	}
	return VK_SUCCESS;
}

VkResult
vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo *pCreateInfo,
	const void *pAllocator, VkSemaphore *pSemaphore)
{
	(void)pCreateInfo;
	(void)pAllocator;
	if (device == NULL || pSemaphore == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	*pSemaphore = (VkSemaphore)icd_alloc_id(device);
	return VK_SUCCESS;
}

void
vkDestroySemaphore(VkDevice device, VkSemaphore semaphore, const void *pAllocator)
{
	(void)device;
	(void)semaphore;
	(void)pAllocator;
}

VkResult
vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits,
	VkFence fence)
{
	if (queue == NULL || queue->device == NULL ||
	    (submitCount > 0 && pSubmits == NULL))
		return VK_ERROR_INITIALIZATION_FAILED;
	struct VkDevice_T *dev = queue->device;
	uint64_t total_gpu_ns = 0;

	/* Check whether any host-visible memory is currently mapped (e.g. persistent
	 * compute staging buffers); if none are mapped, skip per-submit SHM sweeps
	 * and let guestd pipeline the GPU submission asynchronously. */
	bool any_mapped = false;
	pthread_mutex_lock(&dev->lock);
	for (uint32_t i = 0; i < ICD_MAX_MEM_TRACK; i++) {
		if (dev->mems[i].in_use && dev->mems[i].host_visible
			&& dev->mems[i].mapped) {
			any_mapped = true;
			break;
		}
	}
	pthread_mutex_unlock(&dev->lock);
	uint32_t submit_flags = any_mapped
		? 0U
		: (RVK_SUBMIT_FLAG_SKIP_MEM_SYNC | RVK_SUBMIT_FLAG_ASYNC);

	for (uint32_t s = 0; s < submitCount; s++) {
		if (pSubmits[s].commandBufferCount > 0 && pSubmits[s].pCommandBuffers == NULL)
			return VK_ERROR_INITIALIZATION_FAILED;
		for (uint32_t c = 0; c < pSubmits[s].commandBufferCount; c++) {
			struct VkCommandBuffer_T *cb = pSubmits[s].pCommandBuffers[c];
			if (cb == NULL || cb->len == 0)
				continue;

			uint64_t gpu_ns = 0;
			uint32_t got = 0;
			VkResult vr;

			if (cb->len <= RVK_MAX_INLINE_SPIRV) {
				size_t total = sizeof(struct rvk_req_submit_cmds) + cb->len;
				uint8_t *buf = (uint8_t *)malloc(total);
				if (buf == NULL)
					return VK_ERROR_OUT_OF_HOST_MEMORY;
				struct rvk_req_submit_cmds req;
				memset(&req, 0, sizeof(req));
				req.hdr.magic = RVK_WIRE_MAGIC;
				req.hdr.op = RVK_OP_SUBMIT_CMDS;
				req.hdr.flags = submit_flags;
				req.cmd_bytes = cb->len;
				memcpy(buf, &req, sizeof(req));
				memcpy(buf + sizeof(req), cb->buf, cb->len);
				vr = icd_exec(dev->instance, buf, (uint32_t)total,
					&gpu_ns, sizeof(gpu_ns), &got);
				free(buf);
			} else {
				uint64_t aligned = (cb->len + 4095ULL) & ~4095ULL;
				pthread_mutex_lock(&dev->lock);
				if (dev->cmd_blob.resource_id == 0 || dev->cmd_blob_cap < aligned) {
					if (dev->cmd_blob.resource_id != 0) {
						(void)venus_client_blob_destroy(dev->instance->client,
							dev->instance->ctx_id, &dev->cmd_blob);
						memset(&dev->cmd_blob, 0, sizeof(dev->cmd_blob));
						dev->cmd_blob_cap = 0;
					}
					if (venus_client_blob_create(dev->instance->client,
					    dev->instance->ctx_id, VENUS_BLOB_MEM_GUEST,
					    VENUS_BLOB_FLAG_MAPPABLE, 0, aligned, &dev->cmd_blob) < 0) {
						pthread_mutex_unlock(&dev->lock);
						return VK_ERROR_OUT_OF_HOST_MEMORY;
					}
					dev->cmd_blob_cap = aligned;
				}
				memcpy(dev->cmd_blob.host_ptr, cb->buf, cb->len);
				struct rvk_req_submit_cmds req;
				memset(&req, 0, sizeof(req));
				req.hdr.magic = RVK_WIRE_MAGIC;
				req.hdr.op = RVK_OP_SUBMIT_CMDS;
				req.hdr.flags = submit_flags;
				req.cmd_bytes = cb->len;
				req.shm_resource_id = dev->cmd_blob.resource_id;
				req.shm_offset = dev->cmd_blob.shm_offset;
				vr = icd_exec(dev->instance, &req, sizeof(req),
					&gpu_ns, sizeof(gpu_ns), &got);
				pthread_mutex_unlock(&dev->lock);
			}
			if (vr != VK_SUCCESS)
				return vr;
			if ((submit_flags & RVK_SUBMIT_FLAG_ASYNC) != 0) {
				pthread_mutex_lock(&dev->lock);
				dev->has_async_submit = true;
				pthread_mutex_unlock(&dev->lock);
			}
			total_gpu_ns += gpu_ns;
		}
	}

	queue->last_gpu_submit_ns = total_gpu_ns;
	if (fence != 0) {
		struct rvk_fence_obj *f = (struct rvk_fence_obj *)(uintptr_t)fence;
		f->signaled = true;
	}
	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Mode-A WSI: Surface, Swapchain & Zero-Copy BAR2 SHM Present                */
/* -------------------------------------------------------------------------- */

VkResult
vkCreateHeadlessSurfaceEXT(VkInstance instance,
	const VkHeadlessSurfaceCreateInfoEXT *pCreateInfo, const void *pAllocator,
	VkSurfaceKHR *pSurface)
{
	(void)pAllocator;
	if (instance == NULL || pSurface == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	struct rvk_surface_obj *s = (struct rvk_surface_obj *)calloc(1, sizeof(*s));
	if (s == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	s->instance = instance;
	if (pCreateInfo != NULL)
		s->flags = pCreateInfo->flags;
	*pSurface = (VkSurfaceKHR)(uintptr_t)s;
	return VK_SUCCESS;
}

void
vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
	const void *pAllocator)
{
	(void)instance;
	(void)pAllocator;
	free((void *)(uintptr_t)surface);
}

VkResult
vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
	uint32_t queueFamilyIndex, VkSurfaceKHR surface, VkBool32 *pSupported)
{
	(void)physicalDevice;
	(void)surface;
	if (pSupported == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	*pSupported = (queueFamilyIndex == 0) ? VK_TRUE : VK_FALSE;
	return VK_SUCCESS;
}

VkResult
vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice,
	VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *pCap)
{
	(void)physicalDevice;
	(void)surface;
	if (pCap == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	memset(pCap, 0, sizeof(*pCap));
	pCap->minImageCount = 2;
	pCap->maxImageCount = ICD_MAX_SWAPCHAIN_IMGS;
	pCap->currentExtent.width = 0xFFFFFFFFU;
	pCap->currentExtent.height = 0xFFFFFFFFU;
	pCap->minImageExtent.width = 1;
	pCap->minImageExtent.height = 1;
	pCap->maxImageExtent.width = 8192;
	pCap->maxImageExtent.height = 8192;
	pCap->maxImageArrayLayers = 1;
	pCap->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pCap->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pCap->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	pCap->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
		| VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	return VK_SUCCESS;
}

VkResult
vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
	VkSurfaceKHR surface, uint32_t *pCount, VkSurfaceFormatKHR *pFormats)
{
	(void)physicalDevice;
	(void)surface;
	static const VkSurfaceFormatKHR kFormats[2] = {
		{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
		{ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
	};
	if (pCount == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pFormats == NULL) {
		*pCount = 2;
		return VK_SUCCESS;
	}
	uint32_t n = (*pCount < 2) ? *pCount : 2;
	for (uint32_t i = 0; i < n; i++)
		pFormats[i] = kFormats[i];
	*pCount = n;
	return (n < 2) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult
vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *ci,
	const void *pAllocator, VkSwapchainKHR *pSwapchain)
{
	(void)pAllocator;
	if (device == NULL || ci == NULL || pSwapchain == NULL ||
	    ci->imageExtent.width == 0 || ci->imageExtent.height == 0 ||
	    ci->imageExtent.width > 8192 || ci->imageExtent.height > 8192)
		return VK_ERROR_INITIALIZATION_FAILED;

	struct rvk_swapchain_obj *sc =
		(struct rvk_swapchain_obj *)calloc(1, sizeof(*sc));
	if (sc == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;

	uint32_t cnt = ci->minImageCount;
	if (cnt < 2)
		cnt = 2;
	if (cnt > ICD_MAX_SWAPCHAIN_IMGS)
		cnt = ICD_MAX_SWAPCHAIN_IMGS;

	sc->device = device;
	sc->width = ci->imageExtent.width;
	sc->height = ci->imageExtent.height;
	sc->stride = sc->width * 4U;
	sc->format = ci->imageFormat ? ci->imageFormat : VK_FORMAT_B8G8R8A8_UNORM;
	sc->image_count = cnt;

	uint64_t fb_bytes = ((uint64_t)sc->stride * (uint64_t)sc->height + 4095ULL) & ~4095ULL;

	for (uint32_t i = 0; i < cnt; i++) {
		VkImageCreateInfo ici;
		memset(&ici, 0, sizeof(ici));
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = sc->format;
		ici.extent.width = sc->width;
		ici.extent.height = sc->height;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		VkResult vr = vkCreateImage(device, &ici, NULL, &sc->images[i]);
		if (vr != VK_SUCCESS)
			goto fail;

		VkMemoryRequirements mr;
		vkGetImageMemoryRequirements(device, sc->images[i], &mr);
		uint32_t mt = UINT32_MAX;
		for (uint32_t t = 0; t < device->phys->props.mem_type_count; t++) {
			if ((mr.memoryTypeBits & (1U << t)) != 0 &&
			    (device->phys->props.mem_types[t].property_flags
				& VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
				mt = t;
				break;
			}
		}
		if (mt == UINT32_MAX) {
			for (uint32_t t = 0; t < device->phys->props.mem_type_count; t++) {
				if ((mr.memoryTypeBits & (1U << t)) != 0) {
					mt = t;
					break;
				}
			}
		}
		if (mt == UINT32_MAX)
			goto fail;

		VkMemoryAllocateInfo mai;
		memset(&mai, 0, sizeof(mai));
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;
		vr = vkAllocateMemory(device, &mai, NULL, &sc->image_mems[i]);
		if (vr != VK_SUCCESS)
			goto fail;
		vr = vkBindImageMemory(device, sc->images[i], sc->image_mems[i], 0);
		if (vr != VK_SUCCESS)
			goto fail;

		if (venus_client_blob_create(device->instance->client,
		    device->instance->ctx_id, VENUS_BLOB_MEM_GUEST,
		    VENUS_BLOB_FLAG_MAPPABLE, 0, fb_bytes, &sc->present_blobs[i]) < 0)
			goto fail;
	}

	*pSwapchain = (VkSwapchainKHR)(uintptr_t)sc;
	return VK_SUCCESS;

fail:
	vkDestroySwapchainKHR(device, (VkSwapchainKHR)(uintptr_t)sc, NULL);
	return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

void
vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
	const void *pAllocator)
{
	(void)pAllocator;
	struct rvk_swapchain_obj *sc =
		(struct rvk_swapchain_obj *)(uintptr_t)swapchain;
	if (device == NULL || sc == NULL)
		return;
	for (uint32_t i = 0; i < sc->image_count; i++) {
		if (sc->present_blobs[i].resource_id != 0)
			(void)venus_client_blob_destroy(device->instance->client,
				device->instance->ctx_id, &sc->present_blobs[i]);
		if (sc->images[i] != 0)
			vkDestroyImage(device, sc->images[i], NULL);
		if (sc->image_mems[i] != 0)
			vkFreeMemory(device, sc->image_mems[i], NULL);
	}
	free(sc);
}

VkResult
vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
	uint32_t *pCount, VkImage *pImages)
{
	(void)device;
	struct rvk_swapchain_obj *sc =
		(struct rvk_swapchain_obj *)(uintptr_t)swapchain;
	if (sc == NULL || pCount == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pImages == NULL) {
		*pCount = sc->image_count;
		return VK_SUCCESS;
	}
	uint32_t n = (*pCount < sc->image_count) ? *pCount : sc->image_count;
	for (uint32_t i = 0; i < n; i++)
		pImages[i] = sc->images[i];
	*pCount = n;
	return (n < sc->image_count) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult
vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
	uint64_t timeout, VkSemaphore semaphore, VkFence fence,
	uint32_t *pImageIndex)
{
	(void)device;
	(void)timeout;
	(void)semaphore;
	struct rvk_swapchain_obj *sc =
		(struct rvk_swapchain_obj *)(uintptr_t)swapchain;
	if (sc == NULL || pImageIndex == NULL || sc->image_count == 0)
		return VK_ERROR_INITIALIZATION_FAILED;
	*pImageIndex = sc->next_acquire % sc->image_count;
	sc->next_acquire++;
	if (fence != 0) {
		struct rvk_fence_obj *f = (struct rvk_fence_obj *)(uintptr_t)fence;
		f->signaled = true;
	}
	return VK_SUCCESS;
}

VkResult
vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo)
{
	if (queue == NULL || queue->device == NULL || pPresentInfo == NULL ||
	    (pPresentInfo->swapchainCount > 0 &&
	     (pPresentInfo->pSwapchains == NULL || pPresentInfo->pImageIndices == NULL)))
		return VK_ERROR_INITIALIZATION_FAILED;
	struct VkDevice_T *dev = queue->device;
	VkResult overall = VK_SUCCESS;

	for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
		struct rvk_swapchain_obj *sc =
			(struct rvk_swapchain_obj *)(uintptr_t)pPresentInfo->pSwapchains[i];
		uint32_t idx = pPresentInfo->pImageIndices[i];
		if (sc == NULL || idx >= sc->image_count) {
			if (pPresentInfo->pResults != NULL)
				pPresentInfo->pResults[i] = VK_ERROR_INITIALIZATION_FAILED;
			overall = VK_ERROR_INITIALIZATION_FAILED;
			continue;
		}

		struct rvk_req_present_image req;
		memset(&req, 0, sizeof(req));
		req.hdr.magic = RVK_WIRE_MAGIC;
		req.hdr.op = RVK_OP_PRESENT_IMAGE;
		req.hdr.obj_id = (uint32_t)sc->images[idx];
		if (dev->instance->mode_b_no_readback) {
			req.hdr.flags |= RVK_PRESENT_FLAG_NO_READBACK;
		} else if (dev->instance->present_min_interval_ns > 0) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL
				+ (uint64_t)ts.tv_nsec;
			if (dev->instance->last_readback_ns != 0 &&
			    now_ns - dev->instance->last_readback_ns
			    < dev->instance->present_min_interval_ns) {
				req.hdr.flags |= RVK_PRESENT_FLAG_NO_READBACK;
			} else {
				dev->instance->last_readback_ns = now_ns;
			}
		}
		req.src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		req.dst_shm_resource_id = sc->present_blobs[idx].resource_id;
		req.dst_shm_offset = sc->present_blobs[idx].shm_offset;
		req.width = sc->width;
		req.height = sc->height;
		req.stride = sc->stride;
		req.compute_crc = dev->instance->present_crc ? 1U : 0U;

		struct {
			uint64_t present_time_ns;
			uint32_t pixel_crc32;
			uint32_t reserved;
		} out;
		memset(&out, 0, sizeof(out));
		uint32_t got = 0;
		VkResult vr = icd_exec(dev->instance, &req, sizeof(req),
			&out, sizeof(out), &got);
		if (vr == VK_SUCCESS) {
			sc->last_present_ns[idx] = out.present_time_ns;
			sc->last_crc[idx] = out.pixel_crc32;
			if ((req.hdr.flags & RVK_PRESENT_FLAG_NO_READBACK) == 0) {
				pthread_mutex_lock(&dev->lock);
				dev->has_async_submit = false;
				pthread_mutex_unlock(&dev->lock);
			}
		} else {
			overall = vr;
		}
		if (pPresentInfo->pResults != NULL)
			pPresentInfo->pResults[i] = vr;
	}
	return overall;
}

VkResult
vkGetRenkuSwapchainFrameEXT(VkDevice device, VkSwapchainKHR swapchain,
	uint32_t imageIndex, VkRenkuSwapchainFrameEXT *pOutFrame)
{
	struct rvk_swapchain_obj *sc =
		(struct rvk_swapchain_obj *)(uintptr_t)swapchain;
	if (device == NULL || sc == NULL || pOutFrame == NULL ||
	    imageIndex >= sc->image_count)
		return VK_ERROR_INITIALIZATION_FAILED;
	pOutFrame->pixels = sc->present_blobs[imageIndex].host_ptr;
	pOutFrame->width = sc->width;
	pOutFrame->height = sc->height;
	pOutFrame->stride = sc->stride;
	pOutFrame->format = sc->format;
	pOutFrame->pixel_crc32 = sc->last_crc[imageIndex];
	pOutFrame->present_time_ns = sc->last_present_ns[imageIndex];
	pOutFrame->last_gpu_submit_ns = device->queue.last_gpu_submit_ns;
	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Khronos ICD Loader Dispatch Table                                          */
/* -------------------------------------------------------------------------- */

VkResult
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
	if (pSupportedVersion == NULL)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (*pSupportedVersion > 5U)
		*pSupportedVersion = 5U;
	return VK_SUCCESS;
}

#define MATCH_FN(fn) if (strcmp(pName, #fn) == 0) return (PFN_vkVoidFunction)(fn)

PFN_vkVoidFunction
vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
	(void)device;
	if (pName == NULL)
		return NULL;
	MATCH_FN(vkGetDeviceProcAddr);
	MATCH_FN(vkDestroyDevice);
	MATCH_FN(vkGetDeviceQueue);
	MATCH_FN(vkDeviceWaitIdle);
	MATCH_FN(vkQueueWaitIdle);
	MATCH_FN(vkAllocateMemory);
	MATCH_FN(vkFreeMemory);
	MATCH_FN(vkMapMemory);
	MATCH_FN(vkUnmapMemory);
	MATCH_FN(vkFlushMappedMemoryRanges);
	MATCH_FN(vkInvalidateMappedMemoryRanges);
	MATCH_FN(vkCreateBuffer);
	MATCH_FN(vkDestroyBuffer);
	MATCH_FN(vkGetBufferMemoryRequirements);
	MATCH_FN(vkBindBufferMemory);
	MATCH_FN(vkCreateImage);
	MATCH_FN(vkDestroyImage);
	MATCH_FN(vkGetImageMemoryRequirements);
	MATCH_FN(vkBindImageMemory);
	MATCH_FN(vkCreateImageView);
	MATCH_FN(vkDestroyImageView);
	MATCH_FN(vkCreateShaderModule);
	MATCH_FN(vkDestroyShaderModule);
	MATCH_FN(vkCreateDescriptorSetLayout);
	MATCH_FN(vkDestroyDescriptorSetLayout);
	MATCH_FN(vkCreateDescriptorPool);
	MATCH_FN(vkDestroyDescriptorPool);
	MATCH_FN(vkAllocateDescriptorSets);
	MATCH_FN(vkUpdateDescriptorSets);
	MATCH_FN(vkCreatePipelineLayout);
	MATCH_FN(vkDestroyPipelineLayout);
	MATCH_FN(vkCreateRenderPass);
	MATCH_FN(vkDestroyRenderPass);
	MATCH_FN(vkCreateFramebuffer);
	MATCH_FN(vkDestroyFramebuffer);
	MATCH_FN(vkCreateGraphicsPipelines);
	MATCH_FN(vkCreateComputePipelines);
	MATCH_FN(vkDestroyPipeline);
	MATCH_FN(vkCreateCommandPool);
	MATCH_FN(vkDestroyCommandPool);
	MATCH_FN(vkAllocateCommandBuffers);
	MATCH_FN(vkFreeCommandBuffers);
	MATCH_FN(vkBeginCommandBuffer);
	MATCH_FN(vkEndCommandBuffer);
	MATCH_FN(vkResetCommandBuffer);
	MATCH_FN(vkCmdBeginRenderPass);
	MATCH_FN(vkCmdEndRenderPass);
	MATCH_FN(vkCmdBindPipeline);
	MATCH_FN(vkCmdSetViewport);
	MATCH_FN(vkCmdSetScissor);
	MATCH_FN(vkCmdBindVertexBuffers);
	MATCH_FN(vkCmdBindIndexBuffer);
	MATCH_FN(vkCmdBindDescriptorSets);
	MATCH_FN(vkCmdPushConstants);
	MATCH_FN(vkCmdDraw);
	MATCH_FN(vkCmdDrawIndexed);
	MATCH_FN(vkCmdDispatch);
	MATCH_FN(vkCmdCopyBuffer);
	MATCH_FN(vkCmdCopyImageToBuffer);
	MATCH_FN(vkCmdCopyBufferToImage);
	MATCH_FN(vkCmdPipelineBarrier);
	MATCH_FN(vkCreateFence);
	MATCH_FN(vkDestroyFence);
	MATCH_FN(vkResetFences);
	MATCH_FN(vkWaitForFences);
	MATCH_FN(vkCreateSemaphore);
	MATCH_FN(vkDestroySemaphore);
	MATCH_FN(vkQueueSubmit);
	MATCH_FN(vkCreateSwapchainKHR);
	MATCH_FN(vkDestroySwapchainKHR);
	MATCH_FN(vkGetSwapchainImagesKHR);
	MATCH_FN(vkAcquireNextImageKHR);
	MATCH_FN(vkQueuePresentKHR);
	MATCH_FN(vkGetRenkuSwapchainFrameEXT);
	return NULL;
}

PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
	(void)instance;
	if (pName == NULL)
		return NULL;
	MATCH_FN(vkGetInstanceProcAddr);
	MATCH_FN(vkEnumerateInstanceExtensionProperties);
	MATCH_FN(vkCreateInstance);
	MATCH_FN(vkDestroyInstance);
	MATCH_FN(vkEnumeratePhysicalDevices);
	MATCH_FN(vkGetPhysicalDeviceProperties);
	MATCH_FN(vkGetPhysicalDeviceMemoryProperties);
	MATCH_FN(vkGetPhysicalDeviceQueueFamilyProperties);
	MATCH_FN(vkEnumerateDeviceExtensionProperties);
	MATCH_FN(vkCreateDevice);
	MATCH_FN(vkCreateHeadlessSurfaceEXT);
	MATCH_FN(vkDestroySurfaceKHR);
	MATCH_FN(vkGetPhysicalDeviceSurfaceSupportKHR);
	MATCH_FN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
	MATCH_FN(vkGetPhysicalDeviceSurfaceFormatsKHR);
	return vkGetDeviceProcAddr(NULL, pName);
}

PFN_vkVoidFunction
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
	return vkGetInstanceProcAddr(instance, pName);
}

#undef MATCH_FN
