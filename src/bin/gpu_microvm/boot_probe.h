/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */
#ifndef _GPU_MICROVM_BOOT_PROBE_H_
#define _GPU_MICROVM_BOOT_PROBE_H_

#include "vmm_nvmm.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MICROVM_GUEST_DIR "/boot/system/data/venus"
#define MICROVM_PROBE_MAX_DISPLAYS 4U
#define MICROVM_PROBE_MAX_HDA 8U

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
	struct microvm_pci_function displays[MICROVM_PROBE_MAX_DISPLAYS];
	unsigned int hda_count;
	struct microvm_pci_function hda[MICROVM_PROBE_MAX_HDA];
	uint16_t intel_host_id;
	uint16_t intel_lpc_id;
};

enum microvm_gpu_profile {
	MICROVM_GPU_NONE = 0,
	MICROVM_GPU_INTEL,
	MICROVM_GPU_AMD,
	MICROVM_GPU_NVIDIA,
};

struct microvm_hybrid_selection {
	enum microvm_gpu_profile primary_profile;
	enum microvm_gpu_profile dgpu_profile;
	struct microvm_pci_function primary;
	struct microvm_pci_function dgpu;
	bool has_dgpu;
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
		if (state->display_count == 0)
			state->display = *function;
		if (state->display_count < MICROVM_PROBE_MAX_DISPLAYS)
			state->displays[state->display_count] = *function;
		state->display_count++;
		return;
	}

	const struct microvm_pt_bdf* address = &function->address;
	if (function->base_class == 0x04 && function->sub_class == 0x03
		&& address->segment == 0 && microvm_id_valid(function->device_id)) {
		bool is_intel_hdmi = function->vendor_id == 0x8086
			&& address->bus == 0 && address->dev == 3 && address->func == 0;
		bool is_discrete_hdmi = (function->vendor_id == 0x1002
			|| function->vendor_id == 0x10de) && address->func == 1;
		if ((is_intel_hdmi || is_discrete_hdmi)
			&& state->hda_count < MICROVM_PROBE_MAX_HDA) {
			state->hda[state->hda_count++] = *function;
		}
		return;
	}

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
microvm_classify_gpu_function(const struct microvm_probe_state* state,
	const struct microvm_pci_function* gpu)
{
	if (gpu->address.segment != 0 || gpu->address.dev >= 32
		|| gpu->address.func >= 8 || !microvm_id_valid(gpu->device_id)
		|| (gpu->sub_class != 0 && gpu->sub_class != 2
			&& gpu->sub_class != 0x80)) {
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


static inline enum microvm_gpu_profile
microvm_probe_select(const struct microvm_probe_state* state)
{
	if (state->display_count != 1)
		return MICROVM_GPU_NONE;
	return microvm_classify_gpu_function(state, &state->display);
}


/*
 * Select either a single GPU or a hybrid iGPU + dGPU pair (Intel/AMD iGPU
 * paired with a discrete AMD or NVIDIA GPU for Linux PRIME offload).
 */
static inline bool
microvm_probe_select_hybrid(const struct microvm_probe_state* state,
	struct microvm_hybrid_selection* out)
{
	if (state == NULL || out == NULL)
		return false;
	memset(out, 0, sizeof(*out));

	if (state->display_count == 1) {
		enum microvm_gpu_profile p = microvm_probe_select(state);
		if (p == MICROVM_GPU_NONE)
			return false;
		out->primary_profile = p;
		out->primary = state->display;
		out->has_dgpu = false;
		return true;
	}

	if (state->display_count != 2)
		return false;

	const struct microvm_pci_function* g0 = &state->displays[0];
	const struct microvm_pci_function* g1 = &state->displays[1];
	enum microvm_gpu_profile p0 = microvm_classify_gpu_function(state, g0);
	enum microvm_gpu_profile p1 = microvm_classify_gpu_function(state, g1);
	if (p0 == MICROVM_GPU_NONE || p1 == MICROVM_GPU_NONE)
		return false;

	// Case 1: Intel IGD (00:02.0) + discrete AMD/NVIDIA dGPU.
	if (p0 == MICROVM_GPU_INTEL && (p1 == MICROVM_GPU_AMD || p1 == MICROVM_GPU_NVIDIA)) {
		out->primary_profile = p0;
		out->primary = *g0;
		out->dgpu_profile = p1;
		out->dgpu = *g1;
		out->has_dgpu = true;
		return true;
	}
	if (p1 == MICROVM_GPU_INTEL && (p0 == MICROVM_GPU_AMD || p0 == MICROVM_GPU_NVIDIA)) {
		out->primary_profile = p1;
		out->primary = *g1;
		out->dgpu_profile = p0;
		out->dgpu = *g0;
		out->has_dgpu = true;
		return true;
	}

	// Case 2: AMD APU iGPU + discrete AMD/NVIDIA dGPU.
	// An AMD GPU is treated as an APU iGPU either when it sits on bus 0
	// (root-complex APU) or when the paired discrete GPU is a render-only
	// PCI 3D controller (sub_class == 2, standard on Ryzen+NVIDIA/AMD laptops).
	// Two discrete VGA cards on non-zero buses are rejected as ambiguous.
	bool g0_igpu = (p0 == MICROVM_GPU_AMD && g0->sub_class != 2
		&& (g0->address.bus == 0 || g1->sub_class == 2));
	bool g1_igpu = (p1 == MICROVM_GPU_AMD && g1->sub_class != 2
		&& (g1->address.bus == 0 || g0->sub_class == 2));
	if (g0_igpu && (p1 == MICROVM_GPU_NVIDIA
			|| (p1 == MICROVM_GPU_AMD && g1->address.bus != g0->address.bus))) {
		out->primary_profile = p0;
		out->primary = *g0;
		out->dgpu_profile = p1;
		out->dgpu = *g1;
		out->has_dgpu = true;
		return true;
	}
	if (g1_igpu && (p0 == MICROVM_GPU_NVIDIA
			|| (p0 == MICROVM_GPU_AMD && g0->address.bus != g1->address.bus))) {
		out->primary_profile = p1;
		out->primary = *g1;
		out->dgpu_profile = p0;
		out->dgpu = *g0;
		out->has_dgpu = true;
		return true;
	}

	return false;
}


static inline bool
microvm_probe_find_companion_audio_for(const struct microvm_probe_state* state,
	const struct microvm_pci_function* gpu, enum microvm_gpu_profile profile,
	struct microvm_pci_function* out)
{
	if (gpu == NULL || profile == MICROVM_GPU_NONE)
		return false;

	for (unsigned int i = 0; i < state->hda_count; i++) {
		const struct microvm_pci_function* hda = &state->hda[i];
		if (hda->address.segment != gpu->address.segment
			|| hda->vendor_id != gpu->vendor_id) {
			continue;
		}
		if (profile == MICROVM_GPU_INTEL) {
			if (hda->address.bus == 0 && hda->address.dev == 3
				&& hda->address.func == 0) {
				if (out != NULL)
					*out = *hda;
				return true;
			}
		} else if (hda->address.bus == gpu->address.bus
			&& hda->address.dev == gpu->address.dev
			&& hda->address.func == 1) {
			if (out != NULL)
				*out = *hda;
			return true;
		}
	}
	return false;
}


static inline bool
microvm_probe_find_companion_audio(const struct microvm_probe_state* state,
	enum microvm_gpu_profile profile, struct microvm_pci_function* out)
{
	return microvm_probe_find_companion_audio_for(state, &state->display,
		profile, out);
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


static inline const char*
microvm_profile_default_cmdline(enum microvm_gpu_profile profile)
{
	switch (profile) {
		case MICROVM_GPU_INTEL:
			return "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 "
				"no-kvmclock nopv reboot=k panic=1 pci=conf1 rdinit=/init "
				"i915.modeset=1 snd_hda_intel.single_cmd=1 snd_hda_intel.snoop=0";
		case MICROVM_GPU_AMD:
			return "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 "
				"no-kvmclock nopv reboot=k panic=1 pci=conf1 rdinit=/init "
				"amdgpu.modeset=1";
		case MICROVM_GPU_NVIDIA:
			return "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 "
				"no-kvmclock nopv reboot=k panic=1 pci=conf1 rdinit=/init "
				"nvidia-drm.modeset=1";
		default:
			return NULL;
	}
}


static inline bool
microvm_build_hybrid_cmdline(enum microvm_gpu_profile primary,
	enum microvm_gpu_profile dgpu, uint8_t dgpu_guest_slot,
	int dgpu_hda_guest_slot, char* out, size_t cap)
{
	const char* base = microvm_profile_default_cmdline(primary);
	if (base == NULL || out == NULL || cap == 0)
		return false;

	const char* extra_modeset = "";
	if (dgpu == MICROVM_GPU_AMD && primary != MICROVM_GPU_AMD)
		extra_modeset = " amdgpu.modeset=1";
	else if (dgpu == MICROVM_GPU_NVIDIA && primary != MICROVM_GPU_NVIDIA)
		extra_modeset = " nvidia-drm.modeset=1";

	int n;
	if (dgpu_hda_guest_slot >= 0) {
		n = snprintf(out, cap,
			"%s%s renku.dgpu_bdf=0000:00:%02x.0 renku.dgpu_hda_bdf=0000:00:%02x.0",
			base, extra_modeset, (unsigned int)dgpu_guest_slot,
			(unsigned int)dgpu_hda_guest_slot);
	} else {
		n = snprintf(out, cap, "%s%s renku.dgpu_bdf=0000:00:%02x.0",
			base, extra_modeset, (unsigned int)dgpu_guest_slot);
	}
	return n > 0 && (size_t)n < cap;
}


static inline bool
microvm_guest_dir_matches(const char* dir, const char* vendor,
	char* kernel_path, size_t kernel_cap, char* initrd_path, size_t initrd_cap)
{
	char kernel[512];
	char initrd[512];
	char profile[512];
	int klen = snprintf(kernel, sizeof(kernel), "%s/bzImage", dir);
	int ilen = snprintf(initrd, sizeof(initrd), "%s/initramfs.cpio.gz", dir);
	int plen = snprintf(profile, sizeof(profile), "%s/profile", dir);
	if (klen <= 0 || (size_t)klen >= sizeof(kernel)
		|| ilen <= 0 || (size_t)ilen >= sizeof(initrd)
		|| plen <= 0 || (size_t)plen >= sizeof(profile)) {
		return false;
	}

	struct stat kst, ist;
	if (lstat(kernel, &kst) < 0 || lstat(initrd, &ist) < 0
		|| !S_ISREG(kst.st_mode) || kst.st_size == 0
		|| !S_ISREG(ist.st_mode) || ist.st_size == 0) {
		return false;
	}

	char value[16];
	size_t length = strlen(vendor);
	if (length == 0 || length >= sizeof(value))
		return false;

	int fd = open(profile, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;
	struct stat pst;
	ssize_t size = -1;
	if (fstat(fd, &pst) == 0 && S_ISREG(pst.st_mode)
		&& pst.st_size == (off_t)(length + 1)) {
		size = read(fd, value, sizeof(value));
	}
	close(fd);
	if (size != (ssize_t)(length + 1) || value[length] != '\n'
		|| memcmp(value, vendor, length) != 0) {
		return false;
	}

	if (kernel_path != NULL) {
		if ((size_t)klen >= kernel_cap)
			return false;
		memcpy(kernel_path, kernel, (size_t)klen + 1);
	}
	if (initrd_path != NULL) {
		if ((size_t)ilen >= initrd_cap)
			return false;
		memcpy(initrd_path, initrd, (size_t)ilen + 1);
	}
	return true;
}


static inline bool
microvm_guest_profile_resolve_in(const char* root_dir, const char* vendor,
	char* kernel_path, size_t kernel_cap, char* initrd_path, size_t initrd_cap,
	bool* is_modular_out)
{
	if (root_dir == NULL || vendor == NULL || vendor[0] == '\0')
		return false;
	for (const char* p = vendor; *p != '\0'; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')
			|| *p == '_' || *p == '-')) {
			return false;
		}
	}

	char modular_dir[448];
	int mlen = snprintf(modular_dir, sizeof(modular_dir), "%s/%s", root_dir,
		vendor);
	if (mlen > 0 && (size_t)mlen < sizeof(modular_dir)
		&& microvm_guest_dir_matches(modular_dir, vendor, kernel_path,
			kernel_cap, initrd_path, initrd_cap)) {
		if (is_modular_out != NULL)
			*is_modular_out = true;
		return true;
	}

	if (microvm_guest_dir_matches(root_dir, vendor, kernel_path, kernel_cap,
		initrd_path, initrd_cap)) {
		if (is_modular_out != NULL)
			*is_modular_out = false;
		return true;
	}

	return false;
}

enum microvm_iommu_status {
	MICROVM_IOMMU_UNKNOWN = 0,
	MICROVM_IOMMU_UNAVAILABLE,
	MICROVM_IOMMU_AVAILABLE,
};

// Does not create a VM or reserve a PCI function.
int microvm_probe_host(struct microvm_probe_state* state,
	enum microvm_iommu_status* iommu);
bool microvm_probe_pci_eligible(const struct microvm_pt_bdf* address);

#endif /* _GPU_MICROVM_BOOT_PROBE_H_ */
