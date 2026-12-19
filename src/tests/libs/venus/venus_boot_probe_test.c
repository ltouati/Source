/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */

#include "boot_probe.h"

#include <graphics/venus/venus_hybrid_policy.h>
#include <graphics/venus/venus_kdl_scanout.h>
#include <graphics/venus/venus_ring.h>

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


static void
test_hybrid_topologies(void)
{
	struct microvm_pci_function intel = pci(0, 0, 2, 0, 0x8086, 0x0d26, 3, 0);
	struct microvm_pci_function host = pci(0, 0, 0, 0, 0x8086, 0x0d04, 6, 0);
	struct microvm_pci_function lpc = pci(0, 0, 0x1f, 0, 0x8086, 0x8c4b, 6, 1);
	struct microvm_pci_function intel_hda = pci(0, 0, 3, 0, 0x8086, 0x0d0c, 4, 3);
	struct microvm_pci_function nv_dgpu = pci(0, 1, 0, 0, 0x10de, 0x25a2, 3, 2);
	struct microvm_pci_function nv_hda = pci(0, 1, 0, 1, 0x10de, 0x228e, 4, 3);
	struct microvm_pci_function amd_dgpu = pci(0, 1, 0, 0, 0x1002, 0x73ff, 3, 0);
	struct microvm_pci_function amd_apu = pci(0, 0, 1, 0, 0x1002, 0x164e, 3, 0);
	struct microvm_pci_function amd_apu2 = pci(0, 2, 0, 0, 0x1002, 0x73df, 3, 0);

	// 1. Intel iGPU + NVIDIA dGPU + both companion HDAs
	struct microvm_probe_state state = {0};
	struct microvm_hybrid_selection sel = {0};
	microvm_probe_observe(&state, &host);
	microvm_probe_observe(&state, &lpc);
	microvm_probe_observe(&state, &intel);
	microvm_probe_observe(&state, &intel_hda);
	microvm_probe_observe(&state, &nv_dgpu);
	microvm_probe_observe(&state, &nv_hda);
	CHECK(microvm_probe_select(&state) == MICROVM_GPU_NONE);
	CHECK(microvm_probe_select_hybrid(&state, &sel));
	CHECK(sel.primary_profile == MICROVM_GPU_INTEL);
	CHECK(sel.has_dgpu && sel.dgpu_profile == MICROVM_GPU_NVIDIA);
	CHECK(sel.primary.device_id == 0x0d26 && sel.dgpu.device_id == 0x25a2);

	struct microvm_pci_function audio = {0};
	CHECK(microvm_probe_find_companion_audio_for(&state, &sel.primary,
		sel.primary_profile, &audio));
	CHECK(audio.device_id == 0x0d0c);
	CHECK(microvm_probe_find_companion_audio_for(&state, &sel.dgpu,
		sel.dgpu_profile, &audio));
	CHECK(audio.device_id == 0x228e);

	// 2. Intel iGPU + AMD dGPU
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &host);
	microvm_probe_observe(&state, &lpc);
	microvm_probe_observe(&state, &amd_dgpu);
	microvm_probe_observe(&state, &intel);
	CHECK(microvm_probe_select_hybrid(&state, &sel));
	CHECK(sel.primary_profile == MICROVM_GPU_INTEL);
	CHECK(sel.has_dgpu && sel.dgpu_profile == MICROVM_GPU_AMD);

	// 3. AMD APU iGPU (bus 0) + NVIDIA dGPU (bus 1)
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &nv_dgpu);
	microvm_probe_observe(&state, &amd_apu);
	CHECK(microvm_probe_select_hybrid(&state, &sel));
	CHECK(sel.primary_profile == MICROVM_GPU_AMD);
	CHECK(sel.has_dgpu && sel.dgpu_profile == MICROVM_GPU_NVIDIA);

	// 4. Intel hybrid missing host/LPC bridge -> rejected
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &intel);
	microvm_probe_observe(&state, &nv_dgpu);
	CHECK(!microvm_probe_select_hybrid(&state, &sel));

	// 5. 3 GPUs -> rejected
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &host);
	microvm_probe_observe(&state, &lpc);
	microvm_probe_observe(&state, &intel);
	microvm_probe_observe(&state, &nv_dgpu);
	microvm_probe_observe(&state, &amd_apu2);
	CHECK(!microvm_probe_select_hybrid(&state, &sel));

	// 6. Ryzen APU on internal PCIe bus (VGA) + NVIDIA 3D controller -> hybrid
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &nv_dgpu);
	microvm_probe_observe(&state, &amd_apu2);
	CHECK(microvm_probe_select_hybrid(&state, &sel));
	CHECK(sel.primary_profile == MICROVM_GPU_AMD
		&& sel.has_dgpu && sel.dgpu_profile == MICROVM_GPU_NVIDIA);

	// 7. Two discrete desktop VGA cards on non-zero buses -> rejected
	struct microvm_pci_function nv_vga = pci(0, 1, 0, 0, 0x10de, 0x2684, 3, 0);
	state = (struct microvm_probe_state){0};
	microvm_probe_observe(&state, &nv_vga);
	microvm_probe_observe(&state, &amd_apu2);
	CHECK(!microvm_probe_select_hybrid(&state, &sel));
}


static void
test_hybrid_policy_and_ac(void)
{
	// Decision matrix: Auto (AC only), Always On, iGPU Only, no dGPU
	CHECK(venus_dgpu_should_enable(VENUS_DGPU_POLICY_AUTO, true, true));
	CHECK(!venus_dgpu_should_enable(VENUS_DGPU_POLICY_AUTO, false, true));
	CHECK(!venus_dgpu_should_enable(VENUS_DGPU_POLICY_AUTO, true, false));
	CHECK(venus_dgpu_should_enable(VENUS_DGPU_POLICY_ALWAYS_ON, false, true));
	CHECK(!venus_dgpu_should_enable(VENUS_DGPU_POLICY_ALWAYS_ON, true, false));
	CHECK(!venus_dgpu_should_enable(VENUS_DGPU_POLICY_IGPU_ONLY, true, true));
	CHECK(!venus_dgpu_should_enable(VENUS_DGPU_POLICY_IGPU_ONLY, false, true));

	enum venus_dgpu_policy parsed = VENUS_DGPU_POLICY_IGPU_ONLY;
	CHECK(venus_dgpu_policy_parse("auto", &parsed) && parsed == VENUS_DGPU_POLICY_AUTO);
	CHECK(venus_dgpu_policy_parse("on", &parsed) && parsed == VENUS_DGPU_POLICY_ALWAYS_ON);
	CHECK(venus_dgpu_policy_parse("off", &parsed) && parsed == VENUS_DGPU_POLICY_IGPU_ONLY);
	CHECK(!venus_dgpu_policy_parse("invalid", &parsed));
	CHECK(strcmp(venus_dgpu_policy_name(VENUS_DGPU_POLICY_AUTO), "auto") == 0);
	CHECK(strcmp(venus_dgpu_policy_name(VENUS_DGPU_POLICY_ALWAYS_ON), "on") == 0);
	CHECK(strcmp(venus_dgpu_policy_name(VENUS_DGPU_POLICY_IGPU_ONLY), "off") == 0);

	char root[] = "/tmp/venus_dgpu_test_XXXXXX";
	CHECK(mkdtemp(root) != NULL);

	char conf[256], linkp[256], ac_bat[256], ac_line[256], ac_missing[256];
	snprintf(conf, sizeof(conf), "%s/dgpu.conf", root);
	snprintf(linkp, sizeof(linkp), "%s/dgpu_link.conf", root);
	snprintf(ac_bat, sizeof(ac_bat), "%s/ac_bat", root);
	snprintf(ac_line, sizeof(ac_line), "%s/ac_line", root);
	snprintf(ac_missing, sizeof(ac_missing), "%s/ac_missing", root);

	// Absent file fails safe to AUTO (AC only)
	CHECK(venus_dgpu_read_policy_file(conf) == VENUS_DGPU_POLICY_AUTO);

	// Atomic write + read round-trips
	CHECK(venus_dgpu_write_policy_file(conf, VENUS_DGPU_POLICY_ALWAYS_ON) == 0);
	CHECK(venus_dgpu_read_policy_file(conf) == VENUS_DGPU_POLICY_ALWAYS_ON);
	CHECK(venus_dgpu_write_policy_file(conf, VENUS_DGPU_POLICY_IGPU_ONLY) == 0);
	CHECK(venus_dgpu_read_policy_file(conf) == VENUS_DGPU_POLICY_IGPU_ONLY);
	CHECK(venus_dgpu_write_policy_file(conf, VENUS_DGPU_POLICY_AUTO) == 0);
	CHECK(venus_dgpu_read_policy_file(conf) == VENUS_DGPU_POLICY_AUTO);
	CHECK(venus_dgpu_write_policy_file(conf, (enum venus_dgpu_policy)99) == -EINVAL);

	// Symlink config file must be rejected (O_NOFOLLOW -> fails safe to AUTO)
	CHECK(venus_dgpu_write_policy_file(conf, VENUS_DGPU_POLICY_ALWAYS_ON) == 0);
	CHECK(symlink(conf, linkp) == 0);
	CHECK(venus_dgpu_read_policy_file(linkp) == VENUS_DGPU_POLICY_AUTO);

	// Synthetic ACPI AC device probe: 0=battery, 1=online, absent=online
	int fd = open(ac_bat, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0);
	uint8_t zero = 0;
	CHECK(write(fd, &zero, 1) == 1);
	close(fd);
	fd = open(ac_line, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0);
	uint8_t one = 1;
	CHECK(write(fd, &one, 1) == 1);
	close(fd);

	CHECK(!venus_host_query_ac_online_at(ac_bat));
	CHECK(venus_host_query_ac_online_at(ac_line));
	CHECK(venus_host_query_ac_online_at(ac_missing));

	// Live dGPU state file for Deskbar PowerStatus visibility gating + newline sanitization
	char statef[256], statelink[256];
	snprintf(statef, sizeof(statef), "%s/dgpu.state", root);
	snprintf(statelink, sizeof(statelink), "%s/dgpu_link.state", root);
	CHECK(!venus_dgpu_is_present_at(statef));
	CHECK(venus_dgpu_write_state_file(statef, true, true, "Intel\niGPU\r\x1b[31m",
		"NVIDIA\ndGPU") == 0);
	CHECK(venus_dgpu_is_present_at(statef));
	// Verify control characters / newlines were sanitized out of guest strings
	{
		char sbuf[256];
		int sfd = open(statef, O_RDONLY);
		CHECK(sfd >= 0);
		ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
		close(sfd);
		CHECK(sn > 0);
		sbuf[sn] = '\0';
		CHECK(strstr(sbuf, "IGPU=Intel iGPU  [31m\n") != NULL);
		CHECK(strstr(sbuf, "DGPU=NVIDIA dGPU\n") != NULL);
	}
	CHECK(symlink(statef, statelink) == 0);
	CHECK(!venus_dgpu_is_present_at(statelink));
	CHECK(venus_dgpu_write_state_file(statef, false, false, NULL, NULL) == 0);
	CHECK(!venus_dgpu_is_present_at(statef));

	// Portable negative-errno helper never returns positive error values
	CHECK(venus_policy_errno_neg(EINVAL) < 0);
	CHECK(venus_policy_errno_neg(ENOMEM) < 0);
	CHECK(venus_policy_errno_neg(0) < 0);
	CHECK(venus_dgpu_write_policy_file(conf, (enum venus_dgpu_policy)99) < 0);

	// Hybrid cmdline combines dGPU modeset=1 and explicit guest BDFs
	char hcmd[512];
	CHECK(microvm_build_hybrid_cmdline(MICROVM_GPU_INTEL, MICROVM_GPU_NVIDIA,
		4, 5, hcmd, sizeof(hcmd)));
	CHECK(strstr(hcmd, "i915.modeset=1") != NULL);
	CHECK(strstr(hcmd, "nvidia-drm.modeset=1") != NULL);
	CHECK(strstr(hcmd, "renku.dgpu_bdf=0000:00:04.0") != NULL);
	CHECK(strstr(hcmd, "renku.dgpu_hda_bdf=0000:00:05.0") != NULL);

	CHECK(unlink(statelink) == 0);
	CHECK(unlink(linkp) == 0);
	CHECK(unlink(conf) == 0);
	CHECK(unlink(ac_bat) == 0);
	CHECK(unlink(ac_line) == 0);
	CHECK(rmdir(root) == 0);
}


static void
test_kdl_scanout_aperture(void)
{
	uint64_t map_size = 0;

	// Valid Retina 2880x1800 XRGB8888 (32bpp) and XRGB2101010 (30bpp) in prefetchable 256 MiB BAR2
	CHECK(venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0x02000000ULL, 2880, 1800, 11520, 32, 4096, &map_size));
	CHECK(map_size == (((uint64_t)11520 * 1800 + 4095ULL) & ~4095ULL));
	CHECK(venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0x04000000ULL, 2880, 1800, 11520, 30, 4096, &map_size));

	// Non-prefetchable MMIO BAR0 must be rejected (prevents UC/WC PAT aliasing & register overwrite)
	CHECK(!venus_kdl_validate_bar_fb(0, 0xd0000000ULL, 256ULL << 20, false, false,
		0, 1920, 1080, 7680, 32, 4096, &map_size));

	// Reject invalid BAR, I/O BAR, unaligned HPA/offset, bad depth/dims/stride, >128 MiB cap
	CHECK(!venus_kdl_validate_bar_fb(6, 0xd0000000ULL, 256ULL << 20, false, true,
		0, 1920, 1080, 7680, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, true, true,
		0, 1920, 1080, 7680, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000001ULL, 256ULL << 20, false, true,
		0, 1920, 1080, 7680, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0x123ULL, 1920, 1080, 7680, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0, 1920, 1080, 7676, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0, 1920, 1080, 7680, 8, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		0, 32, 32, 128, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 512ULL << 20, false, true,
		0, 8192, 8192, 32768, 32, 4096, &map_size));
	// Reject OOB and uint64 overflow
	CHECK(!venus_kdl_validate_bar_fb(2, 0xd0000000ULL, 256ULL << 20, false, true,
		(256ULL << 20) - 4096ULL, 2880, 1800, 11520, 32, 4096, &map_size));
	CHECK(!venus_kdl_validate_bar_fb(2, UINT64_MAX - 0xFFFULL, 256ULL << 20, false, true,
		0x1000ULL, 1920, 1080, 7680, 32, 4096, &map_size));

	// Intel display register linear plane probing (Gen4-8 bytes, Gen9+ 64B, Pipe D, SURFLIVE)
	uint32_t regs[0x4000 / 4];
	memset(regs, 0, sizeof(regs));
	uint64_t surf_off = 0;

	// Pipe 0 disabled, Pipe 1 X-tiled (must skip), Pipe 2 rotated/CCS (must skip)
	regs[(1 * 0x1000 + VENUS_IGD_DISP_PLANE_CTL) / 4] =
		VENUS_IGD_DISP_PLANE_ENABLE | (1U << 10);
	regs[(1 * 0x1000 + VENUS_IGD_DISP_PLANE_STRIDE) / 4] = 11520U;
	regs[(1 * 0x1000 + VENUS_IGD_DISP_PLANE_SURF) / 4] = 0x01000000U;
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_CTL) / 4] =
		VENUS_IGD_DISP_PLANE_ENABLE | (1U << 15);
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_STRIDE) / 4] = 11520U;
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_SURF) / 4] = 0x02000000U;
	CHECK(!venus_kdl_igd_probe_linear_plane(regs, 11520U, 1800U, 256ULL << 20,
		&surf_off));

	// Pipe 2 linear Gen7.5 Haswell: SURFLIVE (0x1ac) takes precedence over SURF (0x19c)
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_CTL) / 4] =
		VENUS_IGD_DISP_PLANE_ENABLE;
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_SURF) / 4] = 0x02000000U | 0x345U;
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_SURFLIVE) / 4] = 0x04000000U;
	CHECK(venus_kdl_igd_probe_linear_plane_pipe(regs, 2, 11520U, 1800U,
		256ULL << 20, &surf_off));
	CHECK(surf_off == 0x04000000ULL);

	// Unaligned DSPLINOFF rejected; page-aligned DSPLINOFF added cleanly
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_LINOFF) / 4] = 0x100U;
	CHECK(!venus_kdl_igd_probe_linear_plane_pipe(regs, 2, 11520U, 1800U,
		256ULL << 20, &surf_off));
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_LINOFF) / 4] = 0x1000U;
	CHECK(venus_kdl_igd_probe_linear_plane_pipe(regs, 2, 11520U, 1800U,
		256ULL << 20, &surf_off));
	CHECK(surf_off == 0x04001000ULL);
	regs[(2 * 0x1000 + VENUS_IGD_DISP_PLANE_LINOFF) / 4] = 0U;

	// Gen12+ Pipe D (pipe 3) with 64-byte block stride & PLANE_OFFSET check
	memset(regs, 0, sizeof(regs));
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_CTL) / 4] =
		VENUS_IGD_DISP_PLANE_ENABLE;
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_STRIDE) / 4] = 11520U / 64U;
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_SURF) / 4] = 0x02000000U;
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_OFFSET) / 4] = 0x00100010U;
	CHECK(!venus_kdl_igd_probe_linear_plane_pipe(regs, 3, 11520U, 1800U,
		256ULL << 20, &surf_off));
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_OFFSET) / 4] = 0U;
	CHECK(venus_kdl_igd_probe_linear_plane_pipe(regs, 3, 11520U, 1800U,
		256ULL << 20, &surf_off));
	CHECK(surf_off == 0x02000000ULL);

	// Surface outside mappable GMADR BAR2 -> rejected
	regs[(3 * 0x1000 + VENUS_IGD_DISP_PLANE_SURF) / 4] = 0x0F000000U;
	CHECK(!venus_kdl_igd_probe_linear_plane(regs, 11520U, 1800U, 256ULL << 20,
		&surf_off));

	// All-ones MMIO (device gone) -> rejected
	memset(regs, 0xff, sizeof(regs));
	CHECK(!venus_kdl_igd_probe_linear_plane(regs, 11520U, 1800U, 256ULL << 20,
		&surf_off));

	// Seqlock publish/read round-trip and torn-odd rejection
	struct venus_kdl_scanout_info kinfo;
	memset(&kinfo, 0, sizeof(kinfo));
	struct venus_kdl_scanout_snapshot in = {
		.valid = 1, .bar_index = 2, .width = 2880, .height = 1800,
		.stride = 11520, .depth = 32, .bar_offset = 0x02000000ULL
	};
	struct venus_kdl_scanout_snapshot out = {0};
	uint32_t seq = 0;
	venus_kdl_scanout_publish(&kinfo, &in);
	CHECK(venus_kdl_scanout_read(&kinfo, &out, &seq));
	CHECK((seq & 1U) == 0 && seq == 2U && out.valid == 1U
		&& out.bar_offset == 0x02000000ULL && out.width == 2880U);

	// Clear to invalid
	memset(&in, 0, sizeof(in));
	venus_kdl_scanout_publish(&kinfo, &in);
	CHECK(venus_kdl_scanout_read(&kinfo, &out, &seq));
	CHECK(seq == 4U && out.valid == 0U);

	// Odd in-progress sequence must not return a torn snapshot
	venus_atomic_store_rel(&kinfo.seq, 5U);
	CHECK(!venus_kdl_scanout_read(&kinfo, &out, &seq));
}


int
main(void)
{
	test_intel_bridge_pair();
	test_discrete_and_unsupported();
	test_guest_profile_layouts();
	test_hybrid_topologies();
	test_hybrid_policy_and_ac();
	test_kdl_scanout_aperture();
	puts("PASS: single-GPU & hybrid boot selection, companion HDA, modular/legacy profiles, battery-aware dGPU policy, and KDL scanout aperture");
	return 0;
}
