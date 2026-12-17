/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Khronos-ABI-compatible Vulkan 1.0/1.3 & Mode-A WSI header for the RenkuOS
 * Reverse-Venus Vulkan ICD (libvulkan_renku_venus.so).
 */

#ifndef _RENKU_VENUS_VK_ICD_H_
#define _RENKU_VENUS_VK_ICD_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t VkResult;
typedef void (*PFN_vkVoidFunction)(void);

/* Dispatchable handles (pointer-sized; loader magic at offset 0) */
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandBuffer_T *VkCommandBuffer;

/* Non-dispatchable 64-bit handles */
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkShaderModule;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkRenderPass;
typedef uint64_t VkFramebuffer;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef uint64_t VkSemaphore;
typedef uint64_t VkSurfaceKHR;
typedef uint64_t VkSwapchainKHR;

#define VK_NULL_HANDLE			0
#define VK_TRUE				1U
#define VK_FALSE			0U
#define VK_WHOLE_SIZE			(~0ULL)
#define VK_QUEUE_FAMILY_IGNORED		(~0U)
#define VK_API_VERSION_1_0		((1U << 22) | (0U << 12) | 0U)
#define VK_API_VERSION_1_3		((1U << 22) | (3U << 12) | 0U)
#define VK_VERSION_MAJOR(v)		((uint32_t)(v) >> 22)
#define VK_VERSION_MINOR(v)		(((uint32_t)(v) >> 12) & 0x3FFU)
#define VK_VERSION_PATCH(v)		((uint32_t)(v) & 0xFFFU)

#define VK_SUCCESS				0
#define VK_NOT_READY				1
#define VK_TIMEOUT				2
#define VK_INCOMPLETE				5
#define VK_ERROR_OUT_OF_HOST_MEMORY		(-1)
#define VK_ERROR_OUT_OF_DEVICE_MEMORY		(-2)
#define VK_ERROR_INITIALIZATION_FAILED		(-3)
#define VK_ERROR_DEVICE_LOST			(-4)
#define VK_ERROR_MEMORY_MAP_FAILED		(-5)
#define VK_ERROR_EXTENSION_NOT_PRESENT		(-7)
#define VK_ERROR_INCOMPATIBLE_DRIVER		(-9)
#define VK_ERROR_UNKNOWN			(-13)

/* Structure types */
#define VK_STRUCTURE_TYPE_APPLICATION_INFO			0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO			1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO		2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO			3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO				4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO			5
#define VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE			6
#define VK_STRUCTURE_TYPE_FENCE_CREATE_INFO			8
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO			9
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO			12
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO			14
#define VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO		15
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO		16
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO	18
#define VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO 19
#define VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO 20
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO	22
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO 23
#define VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO 24
#define VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO 25
#define VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO 26
#define VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO	27
#define VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO		28
#define VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO		29
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO		30
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO	32
#define VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO		33
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO		34
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET			35
#define VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO		37
#define VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO		38
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO		39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO		40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO		42
#define VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO		43
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER			45
#define VK_STRUCTURE_TYPE_MEMORY_BARRIER			46
#define VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR		1000001000
#define VK_STRUCTURE_TYPE_PRESENT_INFO_KHR			1000001001
#define VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT	1000256000

/* Enums / flags */
#define VK_PHYSICAL_DEVICE_TYPE_OTHER		0
#define VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU	1
#define VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU	2
#define VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU	3
#define VK_PHYSICAL_DEVICE_TYPE_CPU		4

#define VK_QUEUE_GRAPHICS_BIT			0x00000001U
#define VK_QUEUE_COMPUTE_BIT			0x00000002U
#define VK_QUEUE_TRANSFER_BIT			0x00000004U

#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT	0x00000001U
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT	0x00000002U
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT	0x00000004U

#define VK_FORMAT_R8G8B8A8_UNORM		37
#define VK_FORMAT_B8G8R8A8_UNORM		44
#define VK_FORMAT_R32G32_SFLOAT			103
#define VK_FORMAT_R32G32B32_SFLOAT		106
#define VK_FORMAT_R32G32B32A32_SFLOAT		109
#define VK_FORMAT_D32_SFLOAT			126

#define VK_IMAGE_TYPE_2D			1
#define VK_IMAGE_VIEW_TYPE_2D			1
#define VK_IMAGE_TILING_OPTIMAL			0
#define VK_IMAGE_TILING_LINEAR			1
#define VK_IMAGE_USAGE_TRANSFER_SRC_BIT		0x00000001U
#define VK_IMAGE_USAGE_TRANSFER_DST_BIT		0x00000002U
#define VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT	0x00000010U
#define VK_IMAGE_ASPECT_COLOR_BIT		0x00000001U
#define VK_IMAGE_LAYOUT_UNDEFINED		0
#define VK_IMAGE_LAYOUT_GENERAL			1
#define VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL 2
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL	6
#define VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL	7
#define VK_IMAGE_LAYOUT_PRESENT_SRC_KHR		1000001002

#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT	0x00000001U
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT	0x00000002U
#define VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT	0x00000010U
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT	0x00000020U
#define VK_BUFFER_USAGE_INDEX_BUFFER_BIT	0x00000040U
#define VK_BUFFER_USAGE_VERTEX_BUFFER_BIT	0x00000080U

#define VK_SHARING_MODE_EXCLUSIVE		0
#define VK_SAMPLE_COUNT_1_BIT			1
#define VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER	6
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER	7
#define VK_SHADER_STAGE_VERTEX_BIT		0x00000001U
#define VK_SHADER_STAGE_FRAGMENT_BIT		0x00000010U
#define VK_SHADER_STAGE_COMPUTE_BIT		0x00000020U
#define VK_VERTEX_INPUT_RATE_VERTEX		0
#define VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST	3
#define VK_POLYGON_MODE_FILL			0
#define VK_CULL_MODE_NONE			0
#define VK_CULL_MODE_BACK_BIT			2
#define VK_FRONT_FACE_COUNTER_CLOCKWISE		0
#define VK_DYNAMIC_STATE_VIEWPORT		0
#define VK_DYNAMIC_STATE_SCISSOR		1
#define VK_ATTACHMENT_LOAD_OP_LOAD		0
#define VK_ATTACHMENT_LOAD_OP_CLEAR		1
#define VK_ATTACHMENT_LOAD_OP_DONT_CARE		2
#define VK_ATTACHMENT_STORE_OP_STORE		0
#define VK_ATTACHMENT_STORE_OP_DONT_CARE	1
#define VK_PIPELINE_BIND_POINT_GRAPHICS		0
#define VK_PIPELINE_BIND_POINT_COMPUTE		1
#define VK_SUBPASS_CONTENTS_INLINE		0
#define VK_COMMAND_BUFFER_LEVEL_PRIMARY		0
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT 0x00000001U
#define VK_FENCE_CREATE_SIGNALED_BIT		0x00000001U
#define VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT	0x00000001U
#define VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT 0x00000400U
#define VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT	0x00000800U
#define VK_PIPELINE_STAGE_TRANSFER_BIT		0x00001000U
#define VK_PIPELINE_STAGE_HOST_BIT		0x00004000U
#define VK_ACCESS_SHADER_READ_BIT		0x00000020U
#define VK_ACCESS_SHADER_WRITE_BIT		0x00000040U
#define VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT	0x00000100U
#define VK_ACCESS_TRANSFER_READ_BIT		0x00000800U
#define VK_ACCESS_TRANSFER_WRITE_BIT		0x00001000U
#define VK_ACCESS_HOST_READ_BIT			0x00002000U
#define VK_COLOR_SPACE_SRGB_NONLINEAR_KHR	0
#define VK_PRESENT_MODE_FIFO_KHR		2
#define VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR	0x00000001U
#define VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR	0x00000001U

/* Structs (Khronos Vulkan 1.0/1.3 ABI exact) */
typedef struct VkApplicationInfo {
	int sType;
	const void *pNext;
	const char *pApplicationName;
	uint32_t applicationVersion;
	const char *pEngineName;
	uint32_t engineVersion;
	uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	const VkApplicationInfo *pApplicationInfo;
	uint32_t enabledLayerCount;
	const char *const *ppEnabledLayerNames;
	uint32_t enabledExtensionCount;
	const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkExtensionProperties {
	char extensionName[256];
	uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkPhysicalDeviceProperties {
	uint32_t apiVersion;
	uint32_t driverVersion;
	uint32_t vendorID;
	uint32_t deviceID;
	uint32_t deviceType;
	char deviceName[256];
	uint8_t pipelineCacheUUID[16];
	uint8_t limits_and_sparse[1024];
} VkPhysicalDeviceProperties;

typedef struct VkMemoryType {
	VkFlags propertyFlags;
	uint32_t heapIndex;
} VkMemoryType;

typedef struct VkMemoryHeap {
	VkDeviceSize size;
	VkFlags flags;
} VkMemoryHeap;

typedef struct VkPhysicalDeviceMemoryProperties {
	uint32_t memoryTypeCount;
	VkMemoryType memoryTypes[32];
	uint32_t memoryHeapCount;
	VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

typedef struct VkExtent3D {
	uint32_t width;
	uint32_t height;
	uint32_t depth;
} VkExtent3D;

typedef struct VkExtent2D {
	uint32_t width;
	uint32_t height;
} VkExtent2D;

typedef struct VkOffset2D {
	int32_t x;
	int32_t y;
} VkOffset2D;

typedef struct VkOffset3D {
	int32_t x;
	int32_t y;
	int32_t z;
} VkOffset3D;

typedef struct VkRect2D {
	VkOffset2D offset;
	VkExtent2D extent;
} VkRect2D;

typedef struct VkViewport {
	float x, y, width, height, minDepth, maxDepth;
} VkViewport;

typedef struct VkQueueFamilyProperties {
	VkFlags queueFlags;
	uint32_t queueCount;
	uint32_t timestampValidBits;
	VkExtent3D minImageTransferGranularity;
} VkQueueFamilyProperties;

typedef struct VkDeviceQueueCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueFamilyIndex;
	uint32_t queueCount;
	const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct VkDeviceCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueCreateInfoCount;
	const VkDeviceQueueCreateInfo *pQueueCreateInfos;
	uint32_t enabledLayerCount;
	const char *const *ppEnabledLayerNames;
	uint32_t enabledExtensionCount;
	const char *const *ppEnabledExtensionNames;
	const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct VkMemoryRequirements {
	VkDeviceSize size;
	VkDeviceSize alignment;
	uint32_t memoryTypeBits;
} VkMemoryRequirements;

typedef struct VkMemoryAllocateInfo {
	int sType;
	const void *pNext;
	VkDeviceSize allocationSize;
	uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct VkMappedMemoryRange {
	int sType;
	const void *pNext;
	VkDeviceMemory memory;
	VkDeviceSize offset;
	VkDeviceSize size;
} VkMappedMemoryRange;

typedef struct VkBufferCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkDeviceSize size;
	VkFlags usage;
	int sharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct VkImageCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	int imageType;
	int format;
	VkExtent3D extent;
	uint32_t mipLevels;
	uint32_t arrayLayers;
	int samples;
	int tiling;
	VkFlags usage;
	int sharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
	int initialLayout;
} VkImageCreateInfo;

typedef struct VkComponentMapping {
	int r, g, b, a;
} VkComponentMapping;

typedef struct VkImageSubresourceRange {
	VkFlags aspectMask;
	uint32_t baseMipLevel;
	uint32_t levelCount;
	uint32_t baseArrayLayer;
	uint32_t layerCount;
} VkImageSubresourceRange;

typedef struct VkImageSubresourceLayers {
	VkFlags aspectMask;
	uint32_t mipLevel;
	uint32_t baseArrayLayer;
	uint32_t layerCount;
} VkImageSubresourceLayers;

typedef struct VkImageViewCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkImage image;
	int viewType;
	int format;
	VkComponentMapping components;
	VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;

typedef struct VkShaderModuleCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	size_t codeSize;
	const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct VkDescriptorSetLayoutBinding {
	uint32_t binding;
	int descriptorType;
	uint32_t descriptorCount;
	VkFlags stageFlags;
	const void *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct VkDescriptorSetLayoutCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t bindingCount;
	const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct VkDescriptorPoolSize {
	int type;
	uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct VkDescriptorPoolCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t maxSets;
	uint32_t poolSizeCount;
	const VkDescriptorPoolSize *pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct VkDescriptorSetAllocateInfo {
	int sType;
	const void *pNext;
	VkDescriptorPool descriptorPool;
	uint32_t descriptorSetCount;
	const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct VkDescriptorBufferInfo {
	VkBuffer buffer;
	VkDeviceSize offset;
	VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct VkWriteDescriptorSet {
	int sType;
	const void *pNext;
	VkDescriptorSet dstSet;
	uint32_t dstBinding;
	uint32_t dstArrayElement;
	uint32_t descriptorCount;
	int descriptorType;
	const void *pImageInfo;
	const VkDescriptorBufferInfo *pBufferInfo;
	const void *pTexelBufferView;
} VkWriteDescriptorSet;

typedef struct VkPushConstantRange {
	VkFlags stageFlags;
	uint32_t offset;
	uint32_t size;
} VkPushConstantRange;

typedef struct VkPipelineLayoutCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t setLayoutCount;
	const VkDescriptorSetLayout *pSetLayouts;
	uint32_t pushConstantRangeCount;
	const VkPushConstantRange *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct VkAttachmentDescription {
	VkFlags flags;
	int format;
	int samples;
	int loadOp;
	int storeOp;
	int stencilLoadOp;
	int stencilStoreOp;
	int initialLayout;
	int finalLayout;
} VkAttachmentDescription;

typedef struct VkAttachmentReference {
	uint32_t attachment;
	int layout;
} VkAttachmentReference;

typedef struct VkSubpassDescription {
	VkFlags flags;
	int pipelineBindPoint;
	uint32_t inputAttachmentCount;
	const VkAttachmentReference *pInputAttachments;
	uint32_t colorAttachmentCount;
	const VkAttachmentReference *pColorAttachments;
	const VkAttachmentReference *pResolveAttachments;
	const VkAttachmentReference *pDepthStencilAttachment;
	uint32_t preserveAttachmentCount;
	const uint32_t *pPreserveAttachments;
} VkSubpassDescription;

typedef struct VkRenderPassCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t attachmentCount;
	const VkAttachmentDescription *pAttachments;
	uint32_t subpassCount;
	const VkSubpassDescription *pSubpasses;
	uint32_t dependencyCount;
	const void *pDependencies;
} VkRenderPassCreateInfo;

typedef struct VkFramebufferCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkRenderPass renderPass;
	uint32_t attachmentCount;
	const VkImageView *pAttachments;
	uint32_t width;
	uint32_t height;
	uint32_t layers;
} VkFramebufferCreateInfo;

typedef struct VkPipelineShaderStageCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkFlags stage;
	VkShaderModule module;
	const char *pName;
	const void *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct VkVertexInputBindingDescription {
	uint32_t binding;
	uint32_t stride;
	int inputRate;
} VkVertexInputBindingDescription;

typedef struct VkVertexInputAttributeDescription {
	uint32_t location;
	uint32_t binding;
	int format;
	uint32_t offset;
} VkVertexInputAttributeDescription;

typedef struct VkPipelineVertexInputStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t vertexBindingDescriptionCount;
	const VkVertexInputBindingDescription *pVertexBindingDescriptions;
	uint32_t vertexAttributeDescriptionCount;
	const VkVertexInputAttributeDescription *pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;

typedef struct VkPipelineInputAssemblyStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	int topology;
	VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;

typedef struct VkPipelineViewportStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t viewportCount;
	const VkViewport *pViewports;
	uint32_t scissorCount;
	const VkRect2D *pScissors;
} VkPipelineViewportStateCreateInfo;

typedef struct VkPipelineRasterizationStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkBool32 depthClampEnable;
	VkBool32 rasterizerDiscardEnable;
	int polygonMode;
	VkFlags cullMode;
	int frontFace;
	VkBool32 depthBiasEnable;
	float depthBiasConstantFactor;
	float depthBiasClamp;
	float depthBiasSlopeFactor;
	float lineWidth;
} VkPipelineRasterizationStateCreateInfo;

typedef struct VkPipelineMultisampleStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	int rasterizationSamples;
	VkBool32 sampleShadingEnable;
	float minSampleShading;
	const uint32_t *pSampleMask;
	VkBool32 alphaToCoverageEnable;
	VkBool32 alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;

typedef struct VkPipelineColorBlendAttachmentState {
	VkBool32 blendEnable;
	int srcColorBlendFactor;
	int dstColorBlendFactor;
	int colorBlendOp;
	int srcAlphaBlendFactor;
	int dstAlphaBlendFactor;
	int alphaBlendOp;
	VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;

typedef struct VkPipelineColorBlendStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkBool32 logicOpEnable;
	int logicOp;
	uint32_t attachmentCount;
	const VkPipelineColorBlendAttachmentState *pAttachments;
	float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;

typedef struct VkPipelineDynamicStateCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t dynamicStateCount;
	const int *pDynamicStates;
} VkPipelineDynamicStateCreateInfo;

typedef struct VkGraphicsPipelineCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t stageCount;
	const VkPipelineShaderStageCreateInfo *pStages;
	const VkPipelineVertexInputStateCreateInfo *pVertexInputState;
	const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState;
	const void *pTessellationState;
	const VkPipelineViewportStateCreateInfo *pViewportState;
	const VkPipelineRasterizationStateCreateInfo *pRasterizationState;
	const VkPipelineMultisampleStateCreateInfo *pMultisampleState;
	const void *pDepthStencilState;
	const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
	const VkPipelineDynamicStateCreateInfo *pDynamicState;
	VkPipelineLayout layout;
	VkRenderPass renderPass;
	uint32_t subpass;
	VkPipeline basePipelineHandle;
	int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

typedef struct VkComputePipelineCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkPipelineShaderStageCreateInfo stage;
	VkPipelineLayout layout;
	VkPipeline basePipelineHandle;
	int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

typedef struct VkCommandPoolCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct VkCommandBufferAllocateInfo {
	int sType;
	const void *pNext;
	VkCommandPool commandPool;
	int level;
	uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct VkCommandBufferBeginInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
	const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef union VkClearColorValue {
	float float32[4];
	int32_t int32[4];
	uint32_t uint32[4];
} VkClearColorValue;

typedef union VkClearValue {
	VkClearColorValue color;
	struct { float depth; uint32_t stencil; } depthStencil;
} VkClearValue;

typedef struct VkRenderPassBeginInfo {
	int sType;
	const void *pNext;
	VkRenderPass renderPass;
	VkFramebuffer framebuffer;
	VkRect2D renderArea;
	uint32_t clearValueCount;
	const VkClearValue *pClearValues;
} VkRenderPassBeginInfo;

typedef struct VkBufferCopy {
	VkDeviceSize srcOffset;
	VkDeviceSize dstOffset;
	VkDeviceSize size;
} VkBufferCopy;

typedef struct VkBufferImageCopy {
	VkDeviceSize bufferOffset;
	uint32_t bufferRowLength;
	uint32_t bufferImageHeight;
	VkImageSubresourceLayers imageSubresource;
	VkOffset3D imageOffset;
	VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct VkMemoryBarrier {
	int sType;
	const void *pNext;
	VkFlags srcAccessMask;
	VkFlags dstAccessMask;
} VkMemoryBarrier;

typedef struct VkImageMemoryBarrier {
	int sType;
	const void *pNext;
	VkFlags srcAccessMask;
	VkFlags dstAccessMask;
	int oldLayout;
	int newLayout;
	uint32_t srcQueueFamilyIndex;
	uint32_t dstQueueFamilyIndex;
	VkImage image;
	VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef struct VkFenceCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
} VkFenceCreateInfo;

typedef struct VkSemaphoreCreateInfo {
	int sType;
	const void *pNext;
	VkFlags flags;
} VkSemaphoreCreateInfo;

typedef struct VkSubmitInfo {
	int sType;
	const void *pNext;
	uint32_t waitSemaphoreCount;
	const VkSemaphore *pWaitSemaphores;
	const VkFlags *pWaitDstStageMask;
	uint32_t commandBufferCount;
	const VkCommandBuffer *pCommandBuffers;
	uint32_t signalSemaphoreCount;
	const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;

/* WSI: VK_KHR_surface + VK_KHR_swapchain + VK_EXT_headless_surface + Renku Mode-A */
typedef struct VkHeadlessSurfaceCreateInfoEXT {
	int sType;
	const void *pNext;
	VkFlags flags;
} VkHeadlessSurfaceCreateInfoEXT;

typedef struct VkSurfaceCapabilitiesKHR {
	uint32_t minImageCount;
	uint32_t maxImageCount;
	VkExtent2D currentExtent;
	VkExtent2D minImageExtent;
	VkExtent2D maxImageExtent;
	uint32_t maxImageArrayLayers;
	VkFlags supportedTransforms;
	VkFlags currentTransform;
	VkFlags supportedCompositeAlpha;
	VkFlags supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;

typedef struct VkSurfaceFormatKHR {
	int format;
	int colorSpace;
} VkSurfaceFormatKHR;

typedef struct VkSwapchainCreateInfoKHR {
	int sType;
	const void *pNext;
	VkFlags flags;
	VkSurfaceKHR surface;
	uint32_t minImageCount;
	int imageFormat;
	int imageColorSpace;
	VkExtent2D imageExtent;
	uint32_t imageArrayLayers;
	VkFlags imageUsage;
	int imageSharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
	VkFlags preTransform;
	VkFlags compositeAlpha;
	int presentMode;
	VkBool32 clipped;
	VkSwapchainKHR oldSwapchain;
} VkSwapchainCreateInfoKHR;

typedef struct VkPresentInfoKHR {
	int sType;
	const void *pNext;
	uint32_t waitSemaphoreCount;
	const VkSemaphore *pWaitSemaphores;
	uint32_t swapchainCount;
	const VkSwapchainKHR *pSwapchains;
	const uint32_t *pImageIndices;
	VkResult *pResults;
} VkPresentInfoKHR;

/* RenkuOS Mode-A zero-copy swapchain frame readback descriptor */
typedef struct VkRenkuSwapchainFrameEXT {
	const void *pixels;		/* Direct pointer into zero-copy BAR2 SHM */
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	int format;
	uint32_t pixel_crc32;
	uint64_t present_time_ns;
	uint64_t last_gpu_submit_ns;
} VkRenkuSwapchainFrameEXT;

/* Khronos ICD Loader Entry Points */
VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion);
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *pName);
PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *pName);

/* Core & WSI Vulkan Functions exported by libvulkan_renku_venus.so */
VkResult vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties);
VkResult vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo, const void *pAllocator, VkInstance *pInstance);
void vkDestroyInstance(VkInstance instance, const void *pAllocator);
VkResult vkEnumeratePhysicalDevices(VkInstance instance, uint32_t *pPhysicalDeviceCount, VkPhysicalDevice *pPhysicalDevices);
void vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties);
void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties *pMemoryProperties);
void vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount, VkQueueFamilyProperties *pQueueFamilyProperties);
VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties);
VkResult vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo, const void *pAllocator, VkDevice *pDevice);
void vkDestroyDevice(VkDevice device, const void *pAllocator);
void vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue);
VkResult vkDeviceWaitIdle(VkDevice device);
VkResult vkQueueWaitIdle(VkQueue queue);

VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo, const void *pAllocator, VkDeviceMemory *pMemory);
void vkFreeMemory(VkDevice device, VkDeviceMemory memory, const void *pAllocator);
VkResult vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkFlags flags, void **ppData);
void vkUnmapMemory(VkDevice device, VkDeviceMemory memory);
VkResult vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange *pMemoryRanges);
VkResult vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange *pMemoryRanges);

VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *pCreateInfo, const void *pAllocator, VkBuffer *pBuffer);
void vkDestroyBuffer(VkDevice device, VkBuffer buffer, const void *pAllocator);
void vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements *pMemoryRequirements);
VkResult vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize memoryOffset);

VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo, const void *pAllocator, VkImage *pImage);
void vkDestroyImage(VkDevice device, VkImage image, const void *pAllocator);
void vkGetImageMemoryRequirements(VkDevice device, VkImage image, VkMemoryRequirements *pMemoryRequirements);
VkResult vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize memoryOffset);
VkResult vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *pCreateInfo, const void *pAllocator, VkImageView *pView);
void vkDestroyImageView(VkDevice device, VkImageView imageView, const void *pAllocator);

VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *pCreateInfo, const void *pAllocator, VkShaderModule *pShaderModule);
void vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule, const void *pAllocator);
VkResult vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *pCreateInfo, const void *pAllocator, VkDescriptorSetLayout *pSetLayout);
void vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout descriptorSetLayout, const void *pAllocator);
VkResult vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo *pCreateInfo, const void *pAllocator, VkDescriptorPool *pDescriptorPool);
void vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, const void *pAllocator);
VkResult vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *pAllocateInfo, VkDescriptorSet *pDescriptorSets);
void vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount, const VkWriteDescriptorSet *pDescriptorWrites, uint32_t descriptorCopyCount, const void *pDescriptorCopies);
VkResult vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *pCreateInfo, const void *pAllocator, VkPipelineLayout *pPipelineLayout);
void vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout pipelineLayout, const void *pAllocator);
VkResult vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *pCreateInfo, const void *pAllocator, VkRenderPass *pRenderPass);
void vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass, const void *pAllocator);
VkResult vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo *pCreateInfo, const void *pAllocator, VkFramebuffer *pFramebuffer);
void vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const void *pAllocator);
VkResult vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount, const VkGraphicsPipelineCreateInfo *pCreateInfos, const void *pAllocator, VkPipeline *pPipelines);
VkResult vkCreateComputePipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount, const VkComputePipelineCreateInfo *pCreateInfos, const void *pAllocator, VkPipeline *pPipelines);
void vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const void *pAllocator);

VkResult vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo, const void *pAllocator, VkCommandPool *pCommandPool);
void vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool, const void *pAllocator);
VkResult vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo, VkCommandBuffer *pCommandBuffers);
void vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers);
VkResult vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo);
VkResult vkEndCommandBuffer(VkCommandBuffer commandBuffer);
VkResult vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkFlags flags);

void vkCmdBeginRenderPass(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *pRenderPassBegin, int contents);
void vkCmdEndRenderPass(VkCommandBuffer commandBuffer);
void vkCmdBindPipeline(VkCommandBuffer commandBuffer, int pipelineBindPoint, VkPipeline pipeline);
void vkCmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport *pViewports);
void vkCmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D *pScissors);
void vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer *pBuffers, const VkDeviceSize *pOffsets);
void vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, int indexType);
void vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, int pipelineBindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet *pDescriptorSets, uint32_t dynamicOffsetCount, const uint32_t *pDynamicOffsets);
void vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout, VkFlags stageFlags, uint32_t offset, uint32_t size, const void *pValues);
void vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
void vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
void vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
void vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy *pRegions);
void vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage, int srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy *pRegions);
void vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage, int dstImageLayout, uint32_t regionCount, const VkBufferImageCopy *pRegions);
void vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, VkFlags srcStageMask, VkFlags dstStageMask, VkFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier *pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const void *pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier *pImageMemoryBarriers);

VkResult vkCreateFence(VkDevice device, const VkFenceCreateInfo *pCreateInfo, const void *pAllocator, VkFence *pFence);
void vkDestroyFence(VkDevice device, VkFence fence, const void *pAllocator);
VkResult vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence *pFences);
VkResult vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence *pFences, VkBool32 waitAll, uint64_t timeout);
VkResult vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo *pCreateInfo, const void *pAllocator, VkSemaphore *pSemaphore);
void vkDestroySemaphore(VkDevice device, VkSemaphore semaphore, const void *pAllocator);
VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence);

/* WSI Functions */
VkResult vkCreateHeadlessSurfaceEXT(VkInstance instance, const VkHeadlessSurfaceCreateInfoEXT *pCreateInfo, const void *pAllocator, VkSurfaceKHR *pSurface);
void vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const void *pAllocator);
VkResult vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex, VkSurfaceKHR surface, VkBool32 *pSupported);
VkResult vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *pSurfaceCapabilities);
VkResult vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, uint32_t *pSurfaceFormatCount, VkSurfaceFormatKHR *pSurfaceFormats);
VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo, const void *pAllocator, VkSwapchainKHR *pSwapchain);
void vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const void *pAllocator);
VkResult vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t *pSwapchainImageCount, VkImage *pSwapchainImages);
VkResult vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex);
VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo);

/* RenkuOS Mode-A zero-copy presented frame accessor */
VkResult vkGetRenkuSwapchainFrameEXT(VkDevice device, VkSwapchainKHR swapchain,
	uint32_t imageIndex, VkRenkuSwapchainFrameEXT *pOutFrame);

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_VK_ICD_H_ */
