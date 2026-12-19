/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "boot_probe.h"
#include "vmm_nvmm.h"

#include <graphics/venus/venus_hybrid_policy.h>
#include <graphics/venus/venus_protocol.h>
#include <graphics/venus/venus_safemode.h>

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


#define MICROVM_AUTO_DEFAULT_RAM_MB 768ULL
#define MICROVM_AUTO_DEFAULT_SHM_MB 256ULL


static bool
resolve_auto_config(struct microvm_config* cfg, bool ram_explicit,
	bool shm_explicit, char* kernel_path, size_t kernel_cap, char* initrd_path,
	size_t initrd_cap, bool log_reason)
{
	struct microvm_probe_state probe;
	enum microvm_iommu_status iommu;
	if (microvm_probe_host(&probe, &iommu) != 0) {
		if (log_reason)
			fprintf(stderr, "gpu_microvm: auto-probe: PCI enumeration unavailable\n");
		return false;
	}
	if (iommu != MICROVM_IOMMU_AVAILABLE) {
		if (log_reason)
			fprintf(stderr, "gpu_microvm: auto-probe: NVMM IOMMU unavailable\n");
		return false;
	}

	struct microvm_hybrid_selection sel;
	if (!microvm_probe_select_hybrid(&probe, &sel)) {
		if (log_reason)
			fprintf(stderr, "gpu_microvm: auto-probe: no supported GPU topology\n");
		return false;
	}

	const char* vendor = microvm_profile_name(sel.primary_profile);
	if (vendor == NULL)
		return false;

	bool is_modular = false;
	bool attach_dgpu = false;
	const char* resolved_profile = vendor;

	// If both an iGPU and dGPU are present, pass both into the unified hybrid
	// microVM when a hybrid guest image is installed and the dGPU passes NVMM
	// IOMMU preflight. Otherwise fall back cleanly to iGPU-only mode.
	if (sel.has_dgpu && microvm_guest_profile_resolve_in(MICROVM_GUEST_DIR,
			"hybrid", kernel_path, kernel_cap, initrd_path, initrd_cap,
			&is_modular) && microvm_probe_pci_eligible(&sel.dgpu.address)) {
		attach_dgpu = true;
		resolved_profile = "hybrid";
	} else if (!microvm_guest_profile_resolve_in(MICROVM_GUEST_DIR, vendor,
			kernel_path, kernel_cap, initrd_path, initrd_cap, &is_modular)) {
		if (log_reason) {
			fprintf(stderr, "gpu_microvm: auto-probe: guest image for '%s' not installed\n",
				vendor);
		}
		return false;
	}

	if (!microvm_probe_pci_eligible(&sel.primary.address)) {
		if (log_reason) {
			fprintf(stderr,
				"gpu_microvm: auto-probe: GPU %02x:%02x.%u failed NVMM IOMMU preflight\n",
				sel.primary.address.bus, sel.primary.address.dev,
				sel.primary.address.func);
		}
		return false;
	}

	if (cfg == NULL)
		return true;

	cfg->kernel_path = kernel_path;
	cfg->initrd_path = initrd_path;
	if (!ram_explicit)
		cfg->ram_size = MICROVM_AUTO_DEFAULT_RAM_MB * 1024ULL * 1024ULL;
	if (!shm_explicit)
		cfg->shm_size = MICROVM_AUTO_DEFAULT_SHM_MB * 1024ULL * 1024ULL;

	/*
	 * Place primary GPU at pt_devs[0] (guest 00:02.0) and its companion HDA
	 * at pt_devs[1] (guest 00:03.0, matching Intel IGD+HDA layout), followed
	 * by dGPU and dGPU companion HDA so guest slots are deterministic and
	 * passed explicitly via renku.dgpu_bdf / renku.dgpu_hda_bdf.
	 */
	cfg->pt_devs[0] = sel.primary.address;
	cfg->pt_count = 1;

	struct microvm_pci_function hda;
	int primary_hda_idx = -1;
	int dgpu_idx = -1;
	int dgpu_hda_idx = -1;

	if (cfg->pt_count < MICROVM_MAX_PT_DEVICES
		&& microvm_probe_find_companion_audio_for(&probe, &sel.primary,
			sel.primary_profile, &hda)
		&& microvm_probe_pci_eligible(&hda.address)) {
		primary_hda_idx = (int)cfg->pt_count;
		cfg->pt_devs[cfg->pt_count++] = hda.address;
	}
	if (attach_dgpu && cfg->pt_count < MICROVM_MAX_PT_DEVICES) {
		dgpu_idx = (int)cfg->pt_count;
		cfg->pt_devs[cfg->pt_count++] = sel.dgpu.address;
	}
	if (attach_dgpu && dgpu_idx >= 0 && cfg->pt_count < MICROVM_MAX_PT_DEVICES
		&& microvm_probe_find_companion_audio_for(&probe, &sel.dgpu,
			sel.dgpu_profile, &hda)
		&& microvm_probe_pci_eligible(&hda.address)) {
		dgpu_hda_idx = (int)cfg->pt_count;
		cfg->pt_devs[cfg->pt_count++] = hda.address;
	}

	if (cfg->cmdline == NULL) {
		if (attach_dgpu && dgpu_idx >= 0) {
			static char hybrid_cmdline[512];
			uint8_t dgpu_slot = (uint8_t)(2U + (unsigned int)dgpu_idx);
			int dgpu_hda_slot = (dgpu_hda_idx >= 0)
				? (int)(2U + (unsigned int)dgpu_hda_idx) : -1;
			if (microvm_build_hybrid_cmdline(sel.primary_profile,
					sel.dgpu_profile, dgpu_slot, dgpu_hda_slot,
					hybrid_cmdline, sizeof(hybrid_cmdline))) {
				cfg->cmdline = hybrid_cmdline;
			}
		}
		if (cfg->cmdline == NULL)
			cfg->cmdline = microvm_profile_default_cmdline(sel.primary_profile);
	}

	if (sel.primary_profile == MICROVM_GPU_INTEL) {
		cfg->has_igd_host_id = true;
		cfg->igd_host_vid = 0x8086;
		cfg->igd_host_did = probe.intel_host_id;
		cfg->has_igd_lpc_id = true;
		cfg->igd_lpc_vid = 0x8086;
		cfg->igd_lpc_did = probe.intel_lpc_id;
	}

	if (log_reason) {
		enum venus_dgpu_policy dgpu_pol = venus_dgpu_read_policy_file(
			VENUS_DGPU_CONF_PATH);
		bool on_ac = venus_host_query_ac_online();
		fprintf(stderr,
			"gpu_microvm: auto-probe selected %s (%s) GPU %02x:%02x.%u",
			resolved_profile, is_modular ? "modular" : "legacy",
			sel.primary.address.bus, sel.primary.address.dev,
			sel.primary.address.func);
		if (attach_dgpu) {
			fprintf(stderr, " + dGPU %02x:%02x.%u (policy=%s, AC=%s, active=%s)",
				sel.dgpu.address.bus, sel.dgpu.address.dev,
				sel.dgpu.address.func,
				venus_dgpu_policy_name(dgpu_pol),
				on_ac ? "online" : "battery",
				venus_dgpu_should_enable(dgpu_pol, on_ac, true)
					? "yes" : "D3cold");
		}
		if (primary_hda_idx >= 0) {
			fprintf(stderr, " + HDA %02x:%02x.%u",
				cfg->pt_devs[primary_hda_idx].bus,
				cfg->pt_devs[primary_hda_idx].dev,
				cfg->pt_devs[primary_hda_idx].func);
		}
		if (dgpu_hda_idx >= 0) {
			fprintf(stderr, " + dGPU-HDA %02x:%02x.%u",
				cfg->pt_devs[dgpu_hda_idx].bus,
				cfg->pt_devs[dgpu_hda_idx].dev,
				cfg->pt_devs[dgpu_hda_idx].func);
		}
		fprintf(stderr, "\n");
	}
	return true;
}


static bool
print_boot_probe(void)
{
	struct microvm_probe_state probe;
	enum microvm_iommu_status iommu;
	if (microvm_probe_host(&probe, &iommu) != 0) {
		fprintf(stderr, "gpu_microvm: PCI enumeration unavailable\n");
		return false;
	}

	const char* iommu_text = "unknown (NVMM query failed)";
	if (iommu == MICROVM_IOMMU_AVAILABLE)
		iommu_text = "available";
	else if (iommu == MICROVM_IOMMU_UNAVAILABLE)
		iommu_text = "unavailable";
	printf("PCI display controllers: %u; NVMM IOMMU: %s\n",
		probe.display_count, iommu_text);

	for (unsigned int i = 0; i < probe.display_count
		&& i < MICROVM_PROBE_MAX_DISPLAYS; i++) {
		const struct microvm_pci_function* gpu = &probe.displays[i];
		printf("Display %04x:%02x:%02x.%u (%04x:%04x)\n",
			gpu->address.segment, gpu->address.bus, gpu->address.dev,
			gpu->address.func, gpu->vendor_id, gpu->device_id);
	}

	// Report a candidate independently of IOMMU availability.
	struct microvm_hybrid_selection sel;
	if (!microvm_probe_select_hybrid(&probe, &sel)) {
		puts("No supported single-GPU candidate");
		return false;
	}
	const char* vendor = microvm_profile_name(sel.primary_profile);
	if (vendor == NULL) {
		puts("No supported single-GPU candidate");
		return false;
	}

	char kernel_path[512];
	char initrd_path[512];
	bool is_modular = false;
	bool matched = false;
	if (sel.has_dgpu) {
		matched = microvm_guest_profile_resolve_in(MICROVM_GUEST_DIR, "hybrid",
			kernel_path, sizeof(kernel_path), initrd_path, sizeof(initrd_path),
			&is_modular);
	}
	if (!matched) {
		matched = microvm_guest_profile_resolve_in(MICROVM_GUEST_DIR, vendor,
			kernel_path, sizeof(kernel_path), initrd_path, sizeof(initrd_path),
			&is_modular);
	}
	printf("GPU profile: %s; guest vendor marker: %s\n", vendor,
		matched ? "matched" : "not matched");
	if (matched) {
		printf("Guest image layout: %s (%s)\n",
			is_modular ? "modular" : "legacy", kernel_path);
	}
	if (sel.has_dgpu) {
		enum venus_dgpu_policy pol = venus_dgpu_read_policy_file(
			VENUS_DGPU_CONF_PATH);
		bool on_ac = venus_host_query_ac_online();
		printf("Hybrid dGPU: %04x:%02x:%02x.%u (%04x:%04x, %s); policy: %s; power: %s\n",
			sel.dgpu.address.segment, sel.dgpu.address.bus,
			sel.dgpu.address.dev, sel.dgpu.address.func,
			sel.dgpu.vendor_id, sel.dgpu.device_id,
			microvm_profile_name(sel.dgpu_profile),
			venus_dgpu_policy_name(pol),
			on_ac ? "AC" : "battery");
	}
	if (sel.primary_profile == MICROVM_GPU_INTEL) {
		printf("Intel bridges: host 8086:%04x, LPC 8086:%04x\n",
			probe.intel_host_id, probe.intel_lpc_id);
	}
	struct microvm_pci_function hda;
	if (microvm_probe_find_companion_audio_for(&probe, &sel.primary,
			sel.primary_profile, &hda)) {
		printf("Companion HDMI/DP HDA: %04x:%02x:%02x.%u (%04x:%04x)\n",
			hda.address.segment, hda.address.bus, hda.address.dev,
			hda.address.func, hda.vendor_id, hda.device_id);
	}
	if (sel.has_dgpu && microvm_probe_find_companion_audio_for(&probe,
			&sel.dgpu, sel.dgpu_profile, &hda)) {
		printf("Hybrid dGPU HDMI/DP HDA: %04x:%02x:%02x.%u (%04x:%04x)\n",
			hda.address.segment, hda.address.bus, hda.address.dev,
			hda.address.func, hda.vendor_id, hda.device_id);
	}
	return iommu == MICROVM_IOMMU_AVAILABLE;
}

static void
print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s (--kernel <bzImage> | --auto | --probe | --check-boot | --check-auto) [options]\n"
		"Options:\n"
		"      --auto             Auto-probe single GPU, companion HDA, and guest image\n"
		"      --check-auto       Check safe mode, IOMMU, PCI eligibility, and guest image\n"
		"      --probe            Report discovery without creating a VM or claiming PCI\n"
		"      --check-boot       Check the recovery policy without starting a VM\n"
		"  -k, --kernel <path>     Linux x86_64 bzImage path\n"
		"  -i, --initrd <path>     Initial ramdisk (cpio/cpio.gz) path\n"
		"  -c, --cmdline <str>     Linux kernel command line\n"
		"  -m, --mem <MiB>         Guest RAM in MiB (default: 512, auto: 768)\n"
		"  -s, --shm <MiB>         Reverse Venus BAR2 SHM in MiB, power-of-2 (default: 64, auto: 256)\n"
		"  -u, --socket <path>     Host control Unix socket (default: %s)\n"
		"  -p, --passthrough BDF   Pass through real PCIe device (bus:dev.func, repeatable)\n"
		"  -a, --acpi-table <path> Forward extra ACPI SDT table (e.g. AMD VFCT, repeatable)\n"
		"      --vfct-bdf <BDF>    Guest PCI BDF to patch into forwarded VFCT table\n"
		"      --igd-host-id V:D   Override 00:00.0 host bridge PCI ID for Intel IGD\n"
		"      --igd-lpc-id V:D    Add 00:1f.0 ISA/LPC bridge PCI ID for Intel IGD PCH\n"
		"      --igd-opregion <p>  Load Intel IGD ACPI OpRegion from file (default: /dev/misc/mem)\n"
		"  -w, --watchdog-sec <N>  Guest heartbeat hang timeout in seconds (default: 15, 0 = off)\n"
		"  -v, --verbose           Verbose exit logging\n"
		"  -h, --help              Show this message\n"
		"Signals:\n"
		"  SIGUSR1                 Quiesce GPU microVM for host suspend\n"
		"  SIGUSR2                 Resume GPU microVM after host wake\n",
		prog, VENUS_CTRL_DEFAULT_SOCKET);
}


int
main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--check-boot") == 0) {
		if (venus_disabled_by_safe_mode()) {
			fprintf(stderr, "gpu_microvm: disabled by safe mode or driver setting\n");
			return 2;
		}
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--check-auto") == 0) {
		if (venus_disabled_by_safe_mode())
			return 2;
		char kernel_path[512];
		char initrd_path[512];
		return resolve_auto_config(NULL, false, false, kernel_path,
			sizeof(kernel_path), initrd_path, sizeof(initrd_path), false)
			? 0 : 2;
	}

	struct microvm_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.ram_size = 512ULL * 1024ULL * 1024ULL;
	cfg.shm_size = VENUS_DEFAULT_SHM_SIZE;
	cfg.socket_path = VENUS_CTRL_DEFAULT_SOCKET;
	cfg.num_vcpus = 1;
	cfg.watchdog_sec = 15;
	bool probe_only = false;
	bool auto_mode = false;
	bool ram_explicit = false;
	bool shm_explicit = false;

	enum {
		OPT_VFCT_BDF = 256,
		OPT_IGD_HOST_ID,
		OPT_IGD_LPC_ID,
		OPT_IGD_OPREGION,
		OPT_PROBE,
		OPT_AUTO,
	};

	static const struct option long_opts[] = {
		{ "probe", no_argument, NULL, OPT_PROBE },
		{ "auto", no_argument, NULL, OPT_AUTO },
		{ "kernel", required_argument, NULL, 'k' },
		{ "initrd", required_argument, NULL, 'i' },
		{ "cmdline", required_argument, NULL, 'c' },
		{ "mem", required_argument, NULL, 'm' },
		{ "shm", required_argument, NULL, 's' },
		{ "socket", required_argument, NULL, 'u' },
		{ "passthrough", required_argument, NULL, 'p' },
		{ "acpi-table", required_argument, NULL, 'a' },
		{ "vfct-bdf", required_argument, NULL, OPT_VFCT_BDF },
		{ "igd-host-id", required_argument, NULL, OPT_IGD_HOST_ID },
		{ "igd-lpc-id", required_argument, NULL, OPT_IGD_LPC_ID },
		{ "igd-opregion", required_argument, NULL, OPT_IGD_OPREGION },
		{ "watchdog-sec", required_argument, NULL, 'w' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "k:i:c:m:s:u:p:a:w:vh", long_opts, NULL)) != -1) {
		switch (opt) {
			case OPT_PROBE:
				probe_only = true;
				break;
			case OPT_AUTO:
				auto_mode = true;
				break;
			case 'k':
				cfg.kernel_path = optarg;
				break;
			case 'i':
				cfg.initrd_path = optarg;
				break;
			case 'c':
				cfg.cmdline = optarg;
				break;
			case 'm': {
				char *end = NULL;
				errno = 0;
				unsigned long mib = strtoul(optarg, &end, 10);
				if (strchr(optarg, '-') != NULL || errno != 0 || end == optarg
				    || *end != '\0' || mib < 64 || mib > 2048) {
					fprintf(stderr, "gpu_microvm: --mem must be 64..2048 MiB\n");
					return 1;
				}
				cfg.ram_size = (uint64_t)mib * 1024ULL * 1024ULL;
				ram_explicit = true;
				break;
			}
			case 's': {
				char *end = NULL;
				errno = 0;
				unsigned long mib = strtoul(optarg, &end, 10);
				if (strchr(optarg, '-') != NULL || errno != 0 || end == optarg
				    || *end != '\0' || mib < 4 || mib > 512
				    || (mib & (mib - 1)) != 0) {
					fprintf(stderr, "gpu_microvm: --shm must be a power of 2 in 4..512 MiB\n");
					return 1;
				}
				cfg.shm_size = (uint64_t)mib * 1024ULL * 1024ULL;
				shm_explicit = true;
				break;
			}
			case 'u':
				cfg.socket_path = optarg;
				break;
			case 'p': {
				unsigned int bus = 0, dev = 0, func = 0;
				char extra = '\0';
				if (cfg.pt_count >= MICROVM_MAX_PT_DEVICES) {
					fprintf(stderr, "gpu_microvm: at most %u passthrough devices supported\n",
						MICROVM_MAX_PT_DEVICES);
					return 1;
				}
				if (strchr(optarg, '-') != NULL ||
				    sscanf(optarg, "%x:%x.%x%c", &bus, &dev, &func, &extra) != 3 ||
				    bus > 255 || dev > 31 || func > 7) {
					fprintf(stderr, "gpu_microvm: invalid --passthrough BDF '%s' (expected BB:DD.F)\n",
						optarg);
					return 1;
				}
				cfg.pt_devs[cfg.pt_count].segment = 0;
				cfg.pt_devs[cfg.pt_count].bus = (uint8_t)bus;
				cfg.pt_devs[cfg.pt_count].dev = (uint8_t)dev;
				cfg.pt_devs[cfg.pt_count].func = (uint8_t)func;
				cfg.pt_count++;
				break;
			}
			case 'a':
				if (cfg.acpi_table_count >= MICROVM_MAX_ACPI_TABLES) {
					fprintf(stderr, "gpu_microvm: at most %u ACPI tables supported\n",
						MICROVM_MAX_ACPI_TABLES);
					return 1;
				}
				cfg.acpi_tables[cfg.acpi_table_count++] = optarg;
				break;
			case OPT_VFCT_BDF: {
				unsigned int bus = 0, dev = 0, func = 0;
				char extra = '\0';
				if (strchr(optarg, '-') != NULL ||
				    sscanf(optarg, "%x:%x.%x%c", &bus, &dev, &func, &extra) != 3 ||
				    bus > 255 || dev > 31 || func > 7) {
					fprintf(stderr, "gpu_microvm: invalid --vfct-bdf '%s' (expected BB:DD.F)\n",
						optarg);
					return 1;
				}
				cfg.has_vfct_bdf = true;
				cfg.vfct_bdf.bus = (uint8_t)bus;
				cfg.vfct_bdf.dev = (uint8_t)dev;
				cfg.vfct_bdf.func = (uint8_t)func;
				break;
			}
			case OPT_IGD_HOST_ID: {
				unsigned int vid = 0, did = 0;
				char extra = '\0';
				if (strchr(optarg, '-') != NULL ||
				    sscanf(optarg, "%x:%x%c", &vid, &did, &extra) != 2 ||
				    vid > 0xFFFFU || did > 0xFFFFU) {
					fprintf(stderr, "gpu_microvm: invalid --igd-host-id '%s' (expected VID:DID)\n",
						optarg);
					return 1;
				}
				cfg.has_igd_host_id = true;
				cfg.igd_host_vid = (uint16_t)vid;
				cfg.igd_host_did = (uint16_t)did;
				break;
			}
			case OPT_IGD_LPC_ID: {
				unsigned int vid = 0, did = 0;
				char extra = '\0';
				if (strchr(optarg, '-') != NULL ||
				    sscanf(optarg, "%x:%x%c", &vid, &did, &extra) != 2 ||
				    vid > 0xFFFFU || did > 0xFFFFU) {
					fprintf(stderr, "gpu_microvm: invalid --igd-lpc-id '%s' (expected VID:DID)\n",
						optarg);
					return 1;
				}
				cfg.has_igd_lpc_id = true;
				cfg.igd_lpc_vid = (uint16_t)vid;
				cfg.igd_lpc_did = (uint16_t)did;
				break;
			}
			case OPT_IGD_OPREGION:
				cfg.igd_opregion_path = optarg;
				break;
			case 'w': {
				char *end = NULL;
				errno = 0;
				unsigned long sec = strtoul(optarg, &end, 10);
				if (strchr(optarg, '-') != NULL || errno != 0 || end == optarg
				    || *end != '\0' || sec > 3600) {
					fprintf(stderr, "gpu_microvm: --watchdog-sec must be 0..3600\n");
					return 1;
				}
				cfg.watchdog_sec = (uint32_t)sec;
				break;
			}
			case 'v':
				cfg.verbose = true;
				break;
			case 'h':
				print_usage(argv[0]);
				return 0;
			default:
				print_usage(argv[0]);
				return 1;
		}
	}

	bool has_manual_hw_args = cfg.kernel_path != NULL || cfg.initrd_path != NULL
		|| cfg.pt_count != 0 || cfg.acpi_table_count != 0 || cfg.has_vfct_bdf
		|| cfg.has_igd_host_id || cfg.has_igd_lpc_id
		|| cfg.igd_opregion_path != NULL;
	if (optind != argc || (probe_only && auto_mode)
		|| (!probe_only && !auto_mode && cfg.kernel_path == NULL)
		|| ((probe_only || auto_mode) && has_manual_hw_args)) {
		print_usage(argv[0]);
		return 1;
	}

	if (venus_disabled_by_safe_mode()) {
		fprintf(stderr, "gpu_microvm: disabled by safe mode or driver setting\n");
		return probe_only ? 2 : 0;
	}

	if (probe_only)
		return print_boot_probe() ? 0 : 2;

	char auto_kernel[512];
	char auto_initrd[512];
	if (auto_mode) {
		if (!resolve_auto_config(&cfg, ram_explicit, shm_explicit,
				auto_kernel, sizeof(auto_kernel), auto_initrd,
				sizeof(auto_initrd), true)) {
			return MICROVM_EXIT_OK;
		}
	}

	int rc = microvm_run_nvmm(&cfg);
	return (rc >= 0 && rc <= 125) ? rc : MICROVM_EXIT_ERROR;
}
