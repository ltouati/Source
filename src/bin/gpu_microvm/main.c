/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "vmm_nvmm.h"

#include <graphics/venus/venus_protocol.h>

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void
print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --kernel <bzImage> [options]\n"
		"Options:\n"
		"  -k, --kernel <path>   Linux x86_64 bzImage path (required)\n"
		"  -i, --initrd <path>   Initial ramdisk (cpio/cpio.gz) path\n"
		"  -c, --cmdline <str>   Linux kernel command line\n"
		"  -m, --mem <MiB>       Guest RAM in MiB (default: 512)\n"
		"  -s, --shm <MiB>       Reverse Venus BAR2 SHM in MiB, power-of-2 (default: 64)\n"
		"  -u, --socket <path>   Host control Unix socket (default: %s)\n"
		"  -v, --verbose         Verbose exit logging\n"
		"  -h, --help            Show this message\n",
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

	static const struct option long_opts[] = {
		{ "kernel", required_argument, NULL, 'k' },
		{ "initrd", required_argument, NULL, 'i' },
		{ "cmdline", required_argument, NULL, 'c' },
		{ "mem", required_argument, NULL, 'm' },
		{ "shm", required_argument, NULL, 's' },
		{ "socket", required_argument, NULL, 'u' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "k:i:c:m:s:u:vh", long_opts, NULL)) != -1) {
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

	int rc = microvm_run_nvmm(&cfg);
	return (rc == 0) ? 0 : 1;
}
