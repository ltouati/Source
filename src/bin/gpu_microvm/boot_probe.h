/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */
#ifndef _GPU_MICROVM_BOOT_PROBE_H_
#define _GPU_MICROVM_BOOT_PROBE_H_

#include "vmm_nvmm.h"

#include <stddef.h>

#define MICROVM_GUEST_DIR "/boot/system/data/venus"

struct microvm_pci_function {
	struct microvm_pt_bdf address;
	uint16_t vendor_id;
	uint16_t device_id;
	uint16_t base_class;
	uint16_t sub_class;
};

struct microvm_probe_state {
	unsigned int display_count;
	struct microvm_pci_function display;
	uint16_t intel_host_id;
	uint16_t intel_lpc_id;
};

enum microvm_gpu_profile {
	MICROVM_GPU_NONE = 0,
	MICROVM_GPU_INTEL,
	MICROVM_GPU_AMD,
	MICROVM_GPU_NVIDIA,
};

static inline bool
microvm_id_valid(uint16_t id)
{
	return id != 0 && id != UINT16_MAX;
}


static inline void
microvm_probe_observe(struct microvm_probe_state* state,
	const struct microvm_pci_function* function)
{
	if (function->base_class == 0x03) {
		if (state->display_count++ == 0)
			state->display = *function;
		return;
	}

	const struct microvm_pt_bdf* address = &function->address;
	if (function->vendor_id != 0x8086 || function->base_class != 0x06
		|| address->segment != 0 || address->bus != 0 || address->func != 0
		|| !microvm_id_valid(function->device_id)) {
		return;
	}
	if (address->dev == 0 && function->sub_class == 0)
		state->intel_host_id = function->device_id;
	else if (address->dev == 0x1f && function->sub_class == 1)
		state->intel_lpc_id = function->device_id;
}


static inline enum microvm_gpu_profile
microvm_probe_select(const struct microvm_probe_state* state, bool has_iommu)
{
	const struct microvm_pci_function* gpu = &state->display;
	if (!has_iommu || state->display_count != 1 || gpu->address.segment != 0
		|| gpu->address.dev >= 32 || gpu->address.func >= 8
		|| !microvm_id_valid(gpu->device_id)
		|| (gpu->sub_class != 0 && gpu->sub_class != 2 && gpu->sub_class != 0x80)) {
		return MICROVM_GPU_NONE;
	}

	switch (gpu->vendor_id) {
		case 0x8086:
			if (gpu->address.bus == 0 && gpu->address.dev == 2
				&& gpu->address.func == 0 && state->intel_host_id != 0
				&& state->intel_lpc_id != 0) {
				return MICROVM_GPU_INTEL;
			}
			break;
		case 0x1002:
			return MICROVM_GPU_AMD;
		case 0x10de:
			return MICROVM_GPU_NVIDIA;
	}
	return MICROVM_GPU_NONE;
}


static inline const char*
microvm_profile_name(enum microvm_gpu_profile profile)
{
	switch (profile) {
		case MICROVM_GPU_INTEL: return "intel";
		case MICROVM_GPU_AMD: return "amd";
		case MICROVM_GPU_NVIDIA: return "nvidia";
		default: return NULL;
	}
}

enum microvm_iommu_status {
	MICROVM_IOMMU_UNKNOWN = 0,
	MICROVM_IOMMU_UNAVAILABLE,
	MICROVM_IOMMU_AVAILABLE,
};

// Does not create a VM or reserve a PCI function.
int microvm_probe_host(struct microvm_probe_state* state,
	enum microvm_iommu_status* iommu);

#endif /* _GPU_MICROVM_BOOT_PROBE_H_ */
