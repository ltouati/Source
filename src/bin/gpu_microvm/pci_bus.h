/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _GPU_MICROVM_PCI_BUS_H_
#define _GPU_MICROVM_PCI_BUS_H_

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCI_CONFIG_ADDR_PORT	0xCF8U
#define PCI_CONFIG_DATA_PORT	0xCFCU
#define PCI_MAX_DEVICES		16U
#define PCI_MSI_CAP_OFFSET	0x50U
#define PCI_IGD_MSI_CAP_OFFSET	0x90U

struct pci_device;
typedef void (*pci_cfg_write_cb_t)(void *opaque, struct pci_device *pdev,
	uint8_t reg, size_t size, uint32_t val);

struct pci_bar {
	uint64_t base;
	uint64_t size;		/* Power of two; 0 if unused */
	bool is_64bit;
	bool prefetchable;
	bool sizing_lo;
	bool sizing_hi;
};

struct pci_device {
	bool present;
	uint8_t dev;
	uint8_t func;
	uint8_t config[256];
	struct pci_bar bars[6];
	bool has_msi;
	uint8_t msi_cap_offset;
	pci_cfg_write_cb_t cfg_write_cb;
	void *cfg_opaque;
	pthread_mutex_t lock;
};

struct pci_bus {
	uint32_t config_addr;
	struct pci_device devices[PCI_MAX_DEVICES];
};

void pci_bus_init(struct pci_bus *bus);
void pci_bus_destroy(struct pci_bus *bus);

struct pci_device *pci_bus_add_device(struct pci_bus *bus, uint8_t dev,
	uint8_t func, uint16_t vendor_id, uint16_t device_id,
	uint32_t class_code, uint8_t revision, uint16_t subsys_vid,
	uint16_t subsys_id, uint8_t irq_line, uint8_t irq_pin);

struct pci_device *pci_bus_find_device(struct pci_bus *bus, uint8_t bus_num,
	uint8_t dev, uint8_t func);

int pci_bus_set_host_bridge_ids(struct pci_bus *bus, uint16_t vendor_id,
	uint16_t device_id, uint8_t revision, uint16_t subsys_vid,
	uint16_t subsys_id);

struct pci_device *pci_bus_set_lpc_bridge(struct pci_bus *bus,
	uint16_t vendor_id, uint16_t device_id, uint8_t revision,
	uint16_t subsys_vid, uint16_t subsys_id);

int pci_device_set_bar(struct pci_device *pdev, uint8_t bar_idx,
	uint64_t base, uint64_t size, bool is_64bit, bool prefetchable);

void pci_device_enable_msi_cap(struct pci_device *pdev);
void pci_device_enable_msi_cap_at(struct pci_device *pdev, uint8_t offset);
void pci_device_set_config16(struct pci_device *pdev, uint8_t offset,
	uint16_t val);
void pci_device_set_config32(struct pci_device *pdev, uint8_t offset,
	uint32_t val);
void pci_device_set_cfg_write_cb(struct pci_device *pdev,
	pci_cfg_write_cb_t cb, void *opaque);

bool pci_device_get_msi(const struct pci_device *pdev,
	uint64_t *addr_out, uint32_t *data_out);

uint64_t pci_device_get_bar_base(const struct pci_device *pdev,
	uint8_t bar_idx);

bool pci_device_mem_enabled(const struct pci_device *pdev);

void pci_bus_io_read(struct pci_bus *bus, uint16_t port, size_t size,
	uint8_t *data);

void pci_bus_io_write(struct pci_bus *bus, uint16_t port, size_t size,
	const uint8_t *data);

#ifdef __cplusplus
}
#endif

#endif /* _GPU_MICROVM_PCI_BUS_H_ */
