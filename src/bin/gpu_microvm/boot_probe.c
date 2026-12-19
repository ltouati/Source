/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */

#include "boot_probe.h"

#include <string.h>

#ifdef __HAIKU__
#include <drivers/bus/PCI.h>
#include <device_manager_defs.h>
#include <generic_syscall_defs.h>
#include <nvmm.h>
#include <syscalls.h>

#define PROBE_MAX_NODES 4096U
#define PROBE_MAX_DEPTH 32U
#define PROBE_MAX_ATTRIBUTES 128U


static bool
read_pci_function(device_node_cookie node, struct microvm_probe_state* probe,
	bool* is_function)
{
	struct microvm_pci_function function = {0};
	struct device_attr_info attribute = {0};
	attribute.node_cookie = node;
	bool pci = false;
	unsigned int fields = 0;
	status_t status = B_ERROR;

	for (unsigned int i = 0; i <= PROBE_MAX_ATTRIBUTES; i++) {
		attribute.value.raw.data = NULL;
		attribute.value.raw.length = 0;
		status = _kern_generic_syscall(DEVICE_MANAGER_SYSCALLS,
			DM_GET_NEXT_ATTRIBUTE, &attribute, sizeof(attribute));
		if (status != B_OK)
			break;
		if (i == PROBE_MAX_ATTRIBUTES)
			return false;

		const char* name = attribute.name;
		attribute.name[sizeof(attribute.name) - 1] = '\0';
		if (attribute.type == B_STRING_TYPE && strcmp(name, B_DEVICE_BUS) == 0) {
			attribute.value.string[sizeof(attribute.value.string) - 1] = '\0';
			pci = strcmp(attribute.value.string, "pci") == 0;
		} else if (attribute.type == B_UINT8_TYPE) {
			if (strcmp(name, B_PCI_DEVICE_DOMAIN) == 0) {
				function.address.segment = attribute.value.ui8;
				fields |= 1U;
			} else if (strcmp(name, B_PCI_DEVICE_BUS) == 0) {
				function.address.bus = attribute.value.ui8;
				fields |= 2U;
			} else if (strcmp(name, B_PCI_DEVICE_DEVICE) == 0) {
				function.address.dev = attribute.value.ui8;
				fields |= 4U;
			} else if (strcmp(name, B_PCI_DEVICE_FUNCTION) == 0) {
				function.address.func = attribute.value.ui8;
				fields |= 8U;
			}
		} else if (attribute.type == B_UINT16_TYPE) {
			if (strcmp(name, B_DEVICE_VENDOR_ID) == 0) {
				function.vendor_id = attribute.value.ui16;
				fields |= 16U;
			} else if (strcmp(name, B_DEVICE_ID) == 0) {
				function.device_id = attribute.value.ui16;
				fields |= 32U;
			} else if (strcmp(name, B_DEVICE_TYPE) == 0) {
				function.base_class = attribute.value.ui16;
				fields |= 64U;
			} else if (strcmp(name, B_DEVICE_SUB_TYPE) == 0) {
				function.sub_class = attribute.value.ui16;
				fields |= 128U;
			}
		}
	}

	if (status != B_ENTRY_NOT_FOUND)
		return false;
	if (!pci || fields == 0)
		return true; // A bus node is not a PCI function.
	if (fields != 255U)
		return false;

	*is_function = true;
	microvm_probe_observe(probe, &function);
	return true;
}


static bool
walk_devices(device_node_cookie node, unsigned int depth, unsigned int* budget,
	struct microvm_probe_state* probe)
{
	if (depth >= PROBE_MAX_DEPTH || *budget == 0)
		return false;
	--*budget;
	bool is_function = false;
	if (!read_pci_function(node, probe, &is_function))
		return false;
	// pci_root_traverse publishes every function directly under the root,
	// including functions behind bridges. Don't scan driver subtrees.
	if (is_function)
		return true;

	device_node_cookie child = node;
	status_t status = _kern_generic_syscall(DEVICE_MANAGER_SYSCALLS, DM_GET_CHILD,
		&child, sizeof(child));
	while (status == B_OK) {
		if (!walk_devices(child, depth + 1, budget, probe))
			return false;
		status = _kern_generic_syscall(DEVICE_MANAGER_SYSCALLS,
			DM_GET_NEXT_CHILD, &child, sizeof(child));
	}
	return status == B_ENTRY_NOT_FOUND;
}
#endif


int
microvm_probe_host(struct microvm_probe_state* probe, enum microvm_iommu_status* iommu)
{
	memset(probe, 0, sizeof(*probe));
	*iommu = MICROVM_IOMMU_UNKNOWN;
#ifdef __HAIKU__
	device_node_cookie root;
	unsigned int budget = PROBE_MAX_NODES;
	if (_kern_generic_syscall(DEVICE_MANAGER_SYSCALLS, DM_GET_ROOT,
			&root, sizeof(root)) != B_OK || !walk_devices(root, 0, &budget, probe)) {
		return -1;
	}

	uint32_t kind;
	if (nvmm_init() == 0 && nvmm_iommu_capability(&kind) == 0) {
		if (kind == NVMM_IOMMU_INTEL_VTD || kind == NVMM_IOMMU_AMD_VI)
			*iommu = MICROVM_IOMMU_AVAILABLE;
		else if (kind == NVMM_IOMMU_NONE)
			*iommu = MICROVM_IOMMU_UNAVAILABLE;
	}
	return 0;
#else
	return -1;
#endif
}


bool
microvm_probe_pci_eligible(const struct microvm_pt_bdf* address)
{
	if (address == NULL)
		return false;
#ifdef __HAIKU__
	if (nvmm_init() != 0)
		return false;
	return nvmm_pci_check(address->segment, address->bus, address->dev,
		address->func) == 0;
#else
	return false;
#endif
}
