/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "vmm_nvmm.h"

#include <graphics/venus/venus_protocol.h>

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __HAIKU__
#include <syscalls.h>
#include <safemode_defs.h>
#endif


static bool
is_disabled_by_safemode(void)
{
	const char *env = getenv("RENKU_DISABLE_GPU_MICROVM");
	if (env != NULL && env[0] != '\0')
		return strcmp(env, "0") != 0;

#ifdef __HAIKU__
	char buf[16];
	size_t sz = sizeof(buf);
	if (_kern_get_safemode_option(B_SAFEMODE_FAIL_SAFE_VIDEO_MODE, buf, &sz) == B_OK &&
	    (strcmp(buf, "true") == 0 || strcmp(buf, "1") == 0))
		return true;

	sz = sizeof(buf);
	if (_kern_get_safemode_option("disable_gpu_microvm", buf, &sz) == B_OK &&
	    (strcmp(buf, "true") == 0 || strcmp(buf, "1") == 0))
		return true;
#endif
	return false;
}


static void
print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --kernel <bzImage> [options]\n"
		"Options:\n"
		"  -k, --kernel <path>     Linux x86_64 bzImage path (required)\n"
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
	struct microvm_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.ram_size = 512ULL * 1024ULL * 1024ULL;
	cfg.shm_size = VENUS_DEFAULT_SHM_SIZE;
	cfg.socket_path = VENUS_CTRL_DEFAULT_SOCKET;
	cfg.num_vcpus = 1;
	cfg.watchdog_sec = 15;

	enum {
		OPT_VFCT_BDF = 256,
		OPT_IGD_HOST_ID,
		OPT_IGD_LPC_ID,
		OPT_IGD_OPREGION,
	};

	static const struct option long_opts[] = {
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

	if (cfg.kernel_path == NULL) {
		print_usage(argv[0]);
		return 1;
	}

	if (is_disabled_by_safemode()) {
		fprintf(stderr,
			"gpu_microvm: disabled by safe-mode / disable_gpu_microvm setting\n");
		return 0;
	}

	int rc = microvm_run_nvmm(&cfg);
	return (rc >= 0 && rc <= 125) ? rc : MICROVM_EXIT_ERROR;
}
