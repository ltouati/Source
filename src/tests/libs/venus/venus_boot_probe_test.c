/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */

#include "boot_probe.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>


static struct microvm_pci_function
pci(uint16_t domain, uint8_t bus, uint8_t dev, uint8_t func,
	uint16_t vendor, uint16_t device, uint16_t base, uint16_t sub)
{
	struct microvm_pci_function function = {
		.address = {domain, bus, dev, func},
		.vendor_id = vendor,
		.device_id = device,
		.base_class = base,
		.sub_class = sub,
	};
	return function;
}


static void
test_intel_bridge_pair(void)
{
	struct microvm_probe_state state = {0};
	struct microvm_pci_function gpu = pci(0, 0, 2, 0, 0x8086, 0x0d26, 3, 0);
	struct microvm_pci_function host = pci(0, 0, 0, 0, 0x8086, 0x0d04, 6, 0);
	struct microvm_pci_function lpc = pci(0, 0, 0x1f, 0, 0x8086, 0x8c4b, 6, 1);
	struct microvm_pci_function hda = pci(0, 0, 3, 0, 0x8086, 0x0d0c, 4, 3);
	struct microvm_pci_function other = pci(1, 0, 0x1f, 0, 0x8086, 0x1234, 6, 1);

	microvm_probe_observe(&state, &lpc);
	microvm_probe_observe(&state, &hda);
	microvm_probe_observe(&state, &gpu);
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);
	microvm_probe_observe(&state, &host);
	microvm_probe_observe(&state, &other);
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_INTEL);
	assert(microvm_probe_select(&state, false) == MICROVM_GPU_NONE);
	assert(state.display_count == 1);
	assert(state.intel_host_id == 0x0d04 && state.intel_lpc_id == 0x8c4b);

	// Don't select either device on a hybrid system in the single-GPU phase.
	other = pci(0, 1, 0, 0, 0x10de, 0x25a2, 3, 2);
	microvm_probe_observe(&state, &other);
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);
}


static void
test_discrete_and_fallback(void)
{
	struct microvm_probe_state state = {0};
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);

	struct microvm_pci_function gpu = pci(0, 1, 0, 0, 0x1002, 0x164e, 3, 0);
	microvm_probe_observe(&state, &gpu);
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_AMD);
	assert(strcmp(microvm_profile_name(MICROVM_GPU_AMD), "amd") == 0);
	assert(microvm_probe_select(&state, false) == MICROVM_GPU_NONE);

	state = (struct microvm_probe_state){0};
	gpu = pci(0, 1, 0, 0, 0x10de, 0x25a2, 3, 2);
	microvm_probe_observe(&state, &gpu);
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NVIDIA);
	assert(strcmp(microvm_profile_name(MICROVM_GPU_NVIDIA), "nvidia") == 0);

	state.display.address.segment = 1;
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);
	state.display.address.segment = 0;
	state.display.sub_class = 1;
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);
	state.display.sub_class = 0;
	state.display.vendor_id = 0x1234; // QEMU VGA
	assert(microvm_probe_select(&state, true) == MICROVM_GPU_NONE);
	assert(microvm_profile_name(MICROVM_GPU_NONE) == NULL);
}


int
main(void)
{
	test_intel_bridge_pair();
	test_discrete_and_fallback();
	puts("PASS: single-GPU boot selection, bridge discovery, and native fallback");
	return 0;
}
