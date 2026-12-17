/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _GPU_MICROVM_VMM_NVMM_H_
#define _GPU_MICROVM_VMM_NVMM_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct microvm_config {
	const char *kernel_path;
	const char *initrd_path;
	const char *cmdline;
	const char *socket_path;
	uint64_t ram_size;	/* Bytes (default 512 MiB) */
	uint64_t shm_size;	/* Bytes, power of two (default 64 MiB) */
	uint32_t num_vcpus;	/* Default 1 */
	bool verbose;
};

int microvm_run_nvmm(const struct microvm_config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* _GPU_MICROVM_VMM_NVMM_H_ */
