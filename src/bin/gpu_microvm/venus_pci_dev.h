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
#define VENUS_DEFAULT_BAR4_GPA	0x180000000ULL

#define VENUS_MAX_BROKER_CONNS	32U

typedef void (*venus_msi_cb_t)(void *opaque, uint64_t addr, uint32_t data);
typedef void (*venus_intx_cb_t)(void *opaque, int irq, bool level);

/*
 * Dynamic per-client isolated BAR4 slot callbacks.
 * Called WITHOUT dev->lock held to avoid lock inversion with vCPU MMIO exits.
 */
typedef int (*venus_slot_alloc_cb_t)(void *opaque, uint32_t ch_id,
	uint64_t slot_gpa, uint64_t slot_size,
	void **hva_out, int32_t *area_id_out, int *shm_fd_out,
	bool *iommu_mapped_out);
typedef void (*venus_slot_free_cb_t)(void *opaque, uint32_t ch_id,
	uint64_t slot_gpa, uint64_t slot_size,
	void *hva, int32_t area_id, int shm_fd, bool iommu_mapped);

enum venus_broker_slot_state {
	VENUS_SLOT_FREE		= 0,
	VENUS_SLOT_ALLOCATING	= 1,
	VENUS_SLOT_ACTIVE	= 2,
	VENUS_SLOT_CLOSING	= 3,
};

struct venus_broker_client {
	int fd;
	bool attached;
	uint32_t channel_id;
	uint32_t generation;
	uint32_t peer_pid;
	uint32_t peer_uid;
	uint32_t granted_flags;
	uint8_t rx_buf[sizeof(struct venus_ctrl_msg)];
	size_t rx_len;
};

struct venus_broker_slot {
	enum venus_broker_slot_state state;
	uint32_t generation;
	uint32_t flags;
	uint32_t peer_pid;
	uint32_t peer_uid;
	void *hva;
	uint64_t gpa;
	uint64_t size;
	int32_t area_id;
	int shm_fd;
	bool iommu_mapped;
};

struct venus_pci_dev {
	struct pci_device *pci_dev;

	uint64_t bar0_gpa;
	uint64_t shm_gpa;
	uint64_t shm_size;
	void *shm_hva;
	int32_t shm_area_id;	/* Haiku B_CLONEABLE_AREA area_id, or -1 */
	int shm_fd;		/* POSIX fallback shm/memfd, or -1 */

	uint64_t bar4_gpa;
	uint64_t bar4_size;
	uint64_t client_slot_size;

	uint32_t status;
	uint32_t features;
	uint32_t irq_status;
	uint32_t irq_mask;
	bool intx_asserted;
	bool guest_seen_ready;

	uint64_t g2h_doorbell_count;
	uint64_t h2g_irq_count;

	venus_msi_cb_t msi_cb;
	venus_intx_cb_t intx_cb;
	venus_slot_alloc_cb_t slot_alloc_cb;
	venus_slot_free_cb_t slot_free_cb;
	void *opaque;

	/* Multi-client host broker */
	int listen_fd;
	int wake_pipe[2];
	char socket_path[108];
	struct venus_broker_client clients[VENUS_MAX_BROKER_CONNS];
	struct venus_broker_slot slots[VENUS_MAX_CHANNELS];
	int kms_owner_idx;	/* Index in clients[] owning Channel 0, or -1 */
	uint32_t closing_slot_count;

	pthread_t ctrl_thread;
	bool ctrl_started;
	bool ctrl_running;
	pthread_mutex_t lock;
};

int venus_pci_dev_init(struct venus_pci_dev *dev, struct pci_bus *bus,
	uint64_t bar0_gpa, uint64_t shm_gpa, uint64_t shm_size,
	void *shm_hva, int32_t shm_area_id, int shm_fd,
	venus_msi_cb_t msi_cb, venus_intx_cb_t intx_cb, void *opaque);

void venus_pci_dev_set_slot_allocator(struct venus_pci_dev *dev,
	venus_slot_alloc_cb_t alloc_cb, venus_slot_free_cb_t free_cb,
	uint64_t client_slot_size);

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
