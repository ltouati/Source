/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _GPU_MICROVM_VENUS_PCI_DEV_H_
#define _GPU_MICROVM_VENUS_PCI_DEV_H_

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <graphics/venus/venus_protocol.h>
#include "pci_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_PCI_SLOT		1U
#define VENUS_PCI_IRQ_LINE	11U
#define VENUS_PCI_IRQ_PIN	1U
#define VENUS_DEFAULT_BAR0_GPA	0xFE000000ULL
#define VENUS_DEFAULT_BAR2_GPA	0xD0000000ULL

typedef void (*venus_msi_cb_t)(void *opaque, uint64_t addr, uint32_t data);
typedef void (*venus_intx_cb_t)(void *opaque, int irq, bool level);

struct venus_pci_dev {
	struct pci_device *pci_dev;

	uint64_t bar0_gpa;
	uint64_t shm_gpa;
	uint64_t shm_size;
	void *shm_hva;
	int32_t shm_area_id;	/* Haiku B_CLONEABLE_AREA area_id, or -1 */
	int shm_fd;		/* POSIX fallback shm/memfd, or -1 */

	uint32_t status;
	uint32_t features;
	uint32_t irq_status;
	uint32_t irq_mask;
	bool intx_asserted;

	uint64_t g2h_doorbell_count;
	uint64_t h2g_irq_count;

	venus_msi_cb_t msi_cb;
	venus_intx_cb_t intx_cb;
	void *opaque;

	/* Host client control socket */
	int listen_fd;
	int client_fd;
	int wake_pipe[2];
	char socket_path[108];
	pthread_t ctrl_thread;
	bool ctrl_started;
	bool ctrl_running;
	pthread_mutex_t lock;
};

int venus_pci_dev_init(struct venus_pci_dev *dev, struct pci_bus *bus,
	uint64_t bar0_gpa, uint64_t shm_gpa, uint64_t shm_size,
	void *shm_hva, int32_t shm_area_id, int shm_fd,
	venus_msi_cb_t msi_cb, venus_intx_cb_t intx_cb, void *opaque);

void venus_pci_dev_destroy(struct venus_pci_dev *dev);

int venus_pci_dev_start_ctrl_server(struct venus_pci_dev *dev,
	const char *socket_path);

void venus_pci_dev_stop_ctrl_server(struct venus_pci_dev *dev);

/* Raise H2G interrupt into guest (MSI if enabled by guest, else INTx). */
void venus_pci_dev_kick_guest(struct venus_pci_dev *dev);

/* BAR0 MMIO dispatch (offset relative to BAR0 base). */
uint32_t venus_pci_dev_mmio_read(struct venus_pci_dev *dev, uint32_t offset);
void venus_pci_dev_mmio_write(struct venus_pci_dev *dev, uint32_t offset,
	uint32_t val);

bool venus_pci_dev_match_bar0(const struct venus_pci_dev *dev, uint64_t gpa,
	uint32_t *offset_out);

#ifdef __cplusplus
}
#endif

#endif /* _GPU_MICROVM_VENUS_PCI_DEV_H_ */
