/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "boot_probe.h"
#include "vmm_nvmm.h"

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


static bool
has_guest_profile(const char* vendor)
{
	struct stat kernel, initrd;
	if (stat(MICROVM_GUEST_DIR "/bzImage", &kernel) < 0
		|| stat(MICROVM_GUEST_DIR "/initramfs.cpio.gz", &initrd) < 0
		|| !S_ISREG(kernel.st_mode) || kernel.st_size == 0
		|| !S_ISREG(initrd.st_mode) || initrd.st_size == 0) {
		return false;
	}

	char value[16];
	size_t length = strlen(vendor);
	if (length >= sizeof(value))
		return false;

	int fd = open(MICROVM_GUEST_DIR "/profile", O_RDONLY | O_NONBLOCK
		| O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;
	struct stat st;
	ssize_t size = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
		&& st.st_size == (off_t)(length + 1)) {
		size = read(fd, value, sizeof(value));
	}
	close(fd);
	return size == (ssize_t)(length + 1) && value[length] == '\n'
		&& memcmp(value, vendor, length) == 0;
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

	if (probe.display_count == 1) {
		const struct microvm_pci_function* gpu = &probe.display;
		printf("Display %04x:%02x:%02x.%u (%04x:%04x)\n",
			gpu->address.segment, gpu->address.bus, gpu->address.dev,
			gpu->address.func, gpu->vendor_id, gpu->device_id);
	}

	// Report a candidate independently of IOMMU availability.
	enum microvm_gpu_profile profile = microvm_probe_select(&probe);
	const char* vendor = microvm_profile_name(profile);
	if (vendor == NULL) {
		puts("No supported single-GPU candidate");
		return false;
	}
	printf("GPU profile: %s; guest vendor marker: %s\n", vendor,
		has_guest_profile(vendor) ? "matched" : "not matched");
	if (profile == MICROVM_GPU_INTEL) {
		printf("Intel bridges: host 8086:%04x, LPC 8086:%04x\n",
			probe.intel_host_id, probe.intel_lpc_id);
	}
	return iommu == MICROVM_IOMMU_AVAILABLE;
}

static void
print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s (--kernel <bzImage> | --probe | --check-boot) [options]\n"
		"Options:\n"
		"      --probe            Report discovery without creating a VM or claiming PCI\n"
		"      --check-boot       Check the recovery policy without starting a VM\n"
		"  -k, --kernel <path>     Linux x86_64 bzImage path\n"
		"  -i, --initrd <path>     Initial ramdisk (cpio/cpio.gz) path\n"
		"  -c, --cmdline <str>     Linux kernel command line\n"
		"  -m, --mem <MiB>         Guest RAM in MiB (default: 512)\n"
		"  -s, --shm <MiB>         Reverse Venus BAR2 SHM in MiB, power-of-2 (default: 64)\n"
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

	struct microvm_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.ram_size = 512ULL * 1024ULL * 1024ULL;
	cfg.shm_size = VENUS_DEFAULT_SHM_SIZE;
	cfg.socket_path = VENUS_CTRL_DEFAULT_SOCKET;
	cfg.num_vcpus = 1;
	cfg.watchdog_sec = 15;
	bool probe_only = false;

	enum {
		OPT_VFCT_BDF = 256,
		OPT_IGD_HOST_ID,
		OPT_IGD_LPC_ID,
		OPT_IGD_OPREGION,
		OPT_PROBE,
	};

	static const struct option long_opts[] = {
		{ "probe", no_argument, NULL, OPT_PROBE },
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
				unsigned long mib = strtoul(optarg, NULL, 10);
				if (mib < 64 || mib > 2048) {
					fprintf(stderr, "gpu_microvm: --mem must be 64..2048 MiB\n");
					return 1;
				}
				cfg.ram_size = (uint64_t)mib * 1024ULL * 1024ULL;
				break;
			}
			case 's': {
				unsigned long mib = strtoul(optarg, NULL, 10);
				if (mib < 4 || mib > 512 || (mib & (mib - 1)) != 0) {
					fprintf(stderr, "gpu_microvm: --shm must be a power of 2 in 4..512 MiB\n");
					return 1;
				}
				cfg.shm_size = (uint64_t)mib * 1024ULL * 1024ULL;
				break;
			}
			case 'u':
				cfg.socket_path = optarg;
				break;
			case 'p': {
				unsigned int bus = 0, dev = 0, func = 0;
				if (cfg.pt_count >= MICROVM_MAX_PT_DEVICES) {
					fprintf(stderr, "gpu_microvm: at most %u passthrough devices supported\n",
						MICROVM_MAX_PT_DEVICES);
					return 1;
				}
				if (sscanf(optarg, "%x:%x.%x", &bus, &dev, &func) != 3 ||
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
				if (sscanf(optarg, "%x:%x.%x", &bus, &dev, &func) != 3 ||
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
				if (errno != 0 || end == optarg || *end != '\0' || sec > 3600) {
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

	if (optind != argc || (!probe_only && cfg.kernel_path == NULL)
		|| (probe_only && (cfg.kernel_path != NULL || cfg.initrd_path != NULL
			|| cfg.pt_count != 0 || cfg.acpi_table_count != 0 || cfg.has_vfct_bdf
			|| cfg.has_igd_host_id || cfg.has_igd_lpc_id || cfg.igd_opregion_path != NULL))) {
		print_usage(argv[0]);
		return 1;
	}

	if (venus_disabled_by_safe_mode()) {
		fprintf(stderr, "gpu_microvm: disabled by safe mode or driver setting\n");
		return probe_only ? 2 : 0;
	}

	if (probe_only)
		return print_boot_probe() ? 0 : 2;

	int rc = microvm_run_nvmm(&cfg);
	return (rc >= 0 && rc <= 125) ? rc : MICROVM_EXIT_ERROR;
}
