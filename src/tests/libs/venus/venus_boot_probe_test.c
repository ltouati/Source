/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */

#include "boot_probe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(1); \
	} \
} while (0)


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
	struct microvm_pci_function pch_hda = pci(0, 0, 0x1b, 0, 0x8086, 0x8c20, 4, 3);
	struct microvm_pci_function other = pci(1, 0, 0x1f, 0, 0x8086, 0x1234, 6, 1);

	microvm_probe_observe(&state, &lpc);
	microvm_probe_observe(&state, &pch_hda);
	microvm_probe_observe(&state, &hda);
	microvm_probe_observe(&state, &gpu);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	microvm_probe_observe(&state, &host);
	microvm_probe_observe(&state, &other);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_INTEL);
	CHECK(state.display_count == 1);
	CHECK(state.intel_host_id == 0x0d04 && state.intel_lpc_id == 0x8c4b);

	struct microvm_pci_function audio = {0};
	CHECK(microvm_probe_find_companion_audio(&state, MICROVM_GPU_INTEL, &audio));
	CHECK(audio.address.bus == 0 && audio.address.dev == 3
		&& audio.address.func == 0 && audio.device_id == 0x0d0c);
	CHECK(strstr(microvm_profile_default_cmdline(MICROVM_GPU_INTEL),
		"i915.modeset=1") != NULL);

	// PCH analog HDA alone must never be matched as companion HDMI audio.
	struct microvm_probe_state pch_only = {0};
	microvm_probe_observe(&pch_only, &gpu);
	microvm_probe_observe(&pch_only, &host);
	microvm_probe_observe(&pch_only, &lpc);
	microvm_probe_observe(&pch_only, &pch_hda);
	CHECK(!microvm_probe_find_companion_audio(&pch_only, MICROVM_GPU_INTEL, &audio));

	// Don't select either device on a hybrid system in the single-GPU phase.
	other = pci(0, 1, 0, 0, 0x10de, 0x25a2, 3, 2);
	microvm_probe_observe(&state, &other);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
}


static void
test_discrete_and_unsupported(void)
{
	struct microvm_probe_state state = {0};
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	CHECK(microvm_profile_default_cmdline(MICROVM_GPU_NONE) == NULL);

	struct microvm_pci_function gpu = pci(0, 1, 0, 0, 0x1002, 0x164e, 3, 0);
	struct microvm_pci_function hda_other = pci(0, 2, 0, 1, 0x1002, 0x9999, 4, 3);
	struct microvm_pci_function hda_match = pci(0, 1, 0, 1, 0x1002, 0xab28, 4, 3);
	microvm_probe_observe(&state, &hda_other);
	microvm_probe_observe(&state, &hda_match);
	microvm_probe_observe(&state, &gpu);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_AMD);
	CHECK(strcmp(microvm_profile_name(MICROVM_GPU_AMD), "amd") == 0);
	CHECK(strstr(microvm_profile_default_cmdline(MICROVM_GPU_AMD),
		"amdgpu.modeset=1") != NULL);

	struct microvm_pci_function audio = {0};
	CHECK(microvm_probe_find_companion_audio(&state, MICROVM_GPU_AMD, &audio));
	CHECK(audio.address.bus == 1 && audio.address.dev == 0
		&& audio.address.func == 1 && audio.device_id == 0xab28);

	state = (struct microvm_probe_state){0};
	gpu = pci(0, 3, 0, 0, 0x10de, 0x25a2, 3, 2);
	hda_match = pci(0, 3, 0, 1, 0x10de, 0x228e, 4, 3);
	microvm_probe_observe(&state, &gpu);
	microvm_probe_observe(&state, &hda_match);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NVIDIA);
	CHECK(strcmp(microvm_profile_name(MICROVM_GPU_NVIDIA), "nvidia") == 0);
	CHECK(strstr(microvm_profile_default_cmdline(MICROVM_GPU_NVIDIA),
		"nvidia-drm.modeset=1") != NULL);
	CHECK(microvm_probe_find_companion_audio(&state, MICROVM_GPU_NVIDIA, &audio));
	CHECK(audio.address.bus == 3 && audio.address.dev == 0
		&& audio.address.func == 1 && audio.device_id == 0x228e);

	state.display.address.segment = 1;
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	state.display.address.segment = 0;
	state.display.sub_class = 1;
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	state.display.sub_class = 0;
	state.display.vendor_id = 0x1234; // QEMU VGA
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	CHECK(microvm_profile_name(MICROVM_GPU_NONE) == NULL);
}


static void
write_file_bytes(const char* path, const char* data)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0);
	size_t len = strlen(data);
	if (len > 0)
		CHECK(write(fd, data, len) == (ssize_t)len);
	close(fd);
}


static void
test_guest_profile_layouts(void)
{
	char root[] = "/tmp/venus_probe_test_XXXXXX";
	CHECK(mkdtemp(root) != NULL);

	char kpath[512], ipath[512], p[256], sub[128], linkp[256];
	bool is_modular = false;

	// Empty root fails cleanly.
	CHECK(!microvm_guest_profile_resolve_in(root, "intel", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));

	// Path traversal in vendor name must be rejected.
	CHECK(!microvm_guest_profile_resolve_in(root, "../etc", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));

	// Legacy layout works and reports is_modular == false.
	snprintf(p, sizeof(p), "%s/bzImage", root);
	write_file_bytes(p, "kernel");
	snprintf(p, sizeof(p), "%s/initramfs.cpio.gz", root);
	write_file_bytes(p, "initrd");
	snprintf(p, sizeof(p), "%s/profile", root);
	write_file_bytes(p, "intel\n");
	CHECK(microvm_guest_profile_resolve_in(root, "intel", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));
	CHECK(!is_modular);
	CHECK(!microvm_guest_profile_resolve_in(root, "amd", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));

	// Modular layout takes precedence over legacy layout and supports multiple
	// vendors coexisting in the same root directory.
	snprintf(sub, sizeof(sub), "%s/intel", root);
	CHECK(mkdir(sub, 0755) == 0);
	snprintf(p, sizeof(p), "%s/bzImage", sub);
	write_file_bytes(p, "intel-k");
	snprintf(p, sizeof(p), "%s/initramfs.cpio.gz", sub);
	write_file_bytes(p, "intel-i");
	snprintf(p, sizeof(p), "%s/profile", sub);
	write_file_bytes(p, "intel\n");

	snprintf(sub, sizeof(sub), "%s/amd", root);
	CHECK(mkdir(sub, 0755) == 0);
	snprintf(p, sizeof(p), "%s/bzImage", sub);
	write_file_bytes(p, "amd-k");
	snprintf(p, sizeof(p), "%s/initramfs.cpio.gz", sub);
	write_file_bytes(p, "amd-i");
	snprintf(p, sizeof(p), "%s/profile", sub);
	write_file_bytes(p, "amd\n");

	CHECK(microvm_guest_profile_resolve_in(root, "intel", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));
	CHECK(is_modular && strstr(kpath, "/intel/bzImage") != NULL);
	CHECK(microvm_guest_profile_resolve_in(root, "amd", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));
	CHECK(is_modular && strstr(kpath, "/amd/bzImage") != NULL);

	// Symlink profile file must be rejected (O_NOFOLLOW).
	snprintf(sub, sizeof(sub), "%s/nvidia", root);
	CHECK(mkdir(sub, 0755) == 0);
	snprintf(p, sizeof(p), "%s/bzImage", sub);
	write_file_bytes(p, "nv-k");
	snprintf(p, sizeof(p), "%s/initramfs.cpio.gz", sub);
	write_file_bytes(p, "nv-i");
	snprintf(p, sizeof(p), "%s/real_profile", sub);
	write_file_bytes(p, "nvidia\n");
	snprintf(linkp, sizeof(linkp), "%s/profile", sub);
	CHECK(symlink(p, linkp) == 0);
	CHECK(!microvm_guest_profile_resolve_in(root, "nvidia", kpath, sizeof(kpath),
		ipath, sizeof(ipath), &is_modular));

	// Clean up temp tree without shelling out.
	static const char* const files[] = {
		"bzImage", "initramfs.cpio.gz", "profile",
		"intel/bzImage", "intel/initramfs.cpio.gz", "intel/profile",
		"amd/bzImage", "amd/initramfs.cpio.gz", "amd/profile",
		"nvidia/bzImage", "nvidia/initramfs.cpio.gz",
		"nvidia/real_profile", "nvidia/profile",
	};
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(p, sizeof(p), "%s/%s", root, files[i]);
		CHECK(unlink(p) == 0);
	}
	static const char* const dirs[] = { "intel", "amd", "nvidia" };
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(p, sizeof(p), "%s/%s", root, dirs[i]);
		CHECK(rmdir(p) == 0);
	}
	CHECK(rmdir(root) == 0);
}


int
main(void)
{
	test_intel_bridge_pair();
	test_discrete_and_unsupported();
	test_guest_profile_layouts();
	puts("PASS: single-GPU boot selection, companion HDA, modular/legacy profiles, and unsupported topologies");
	return 0;
}
