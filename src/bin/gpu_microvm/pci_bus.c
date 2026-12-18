/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "pci_bus.h"

#include <errno.h>
#include <string.h>

#define PCI_CAP_ID_MSI		0x05U
#define PCI_MSI_CTRL_ENABLE	0x0001U
#define PCI_MSI_CTRL_64BIT	0x0080U
#define PCI_CMD_MEM_SPACE	0x0002U
#define PCI_STATUS_CAP_LIST	0x0010U


static void
write_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}


static void
write_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}


static uint16_t
read_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}


static uint32_t
read_le32(const uint8_t *p)
{
	return (uint32_t)p[0]
		| ((uint32_t)p[1] << 8)
		| ((uint32_t)p[2] << 16)
		| ((uint32_t)p[3] << 24);
}


struct pci_device *
pci_bus_find_device(struct pci_bus *bus, uint8_t bus_num, uint8_t dev,
	uint8_t func)
{
	size_t i;
	if (bus == NULL || bus_num != 0)
		return NULL;
	for (i = 0; i < PCI_MAX_DEVICES; i++) {
		if (bus->devices[i].present &&
		    bus->devices[i].dev == dev &&
		    bus->devices[i].func == func)
			return &bus->devices[i];
	}
	return NULL;
}


static struct pci_device *
pci_find_device(struct pci_bus *bus, uint8_t bus_num, uint8_t dev,
	uint8_t func)
{
	return pci_bus_find_device(bus, bus_num, dev, func);
}


void
pci_bus_init(struct pci_bus *bus)
{
	memset(bus, 0, sizeof(*bus));
	/* Add standard PCI host bridge at 00:00.0 so Linux detects Type-1 PCI. */
	pci_bus_add_device(bus, 0, 0, 0x8086U, 0x1237U, 0x060000U, 0x02U,
		0x1B36U, 0x0000U, 0, 0);
}


void
pci_bus_destroy(struct pci_bus *bus)
{
	size_t i;
	if (bus == NULL)
		return;
	for (i = 0; i < PCI_MAX_DEVICES; i++) {
		if (bus->devices[i].present) {
			pthread_mutex_destroy(&bus->devices[i].lock);
			bus->devices[i].present = false;
		}
	}
}


struct pci_device *
pci_bus_add_device(struct pci_bus *bus, uint8_t dev, uint8_t func,
	uint16_t vendor_id, uint16_t device_id, uint32_t class_code,
	uint8_t revision, uint16_t subsys_vid, uint16_t subsys_id,
	uint8_t irq_line, uint8_t irq_pin)
{
	size_t i;
	struct pci_device *pdev = NULL;

	for (i = 0; i < PCI_MAX_DEVICES; i++) {
		if (!bus->devices[i].present) {
			pdev = &bus->devices[i];
			break;
		}
	}
	if (pdev == NULL)
		return NULL;

	memset(pdev, 0, sizeof(*pdev));
	pthread_mutex_init(&pdev->lock, NULL);
	pdev->present = true;
	pdev->dev = dev;
	pdev->func = func;

	write_le16(&pdev->config[0x00], vendor_id);
	write_le16(&pdev->config[0x02], device_id);
	write_le16(&pdev->config[0x04], PCI_CMD_MEM_SPACE | 0x0004U);
	write_le16(&pdev->config[0x06], 0x0000U);
	pdev->config[0x08] = revision;
	pdev->config[0x09] = (uint8_t)(class_code & 0xFFU);
	pdev->config[0x0A] = (uint8_t)((class_code >> 8) & 0xFFU);
	pdev->config[0x0B] = (uint8_t)((class_code >> 16) & 0xFFU);
	pdev->config[0x0E] = 0x00U; /* Type 0 header */
	write_le16(&pdev->config[0x2C], subsys_vid);
	write_le16(&pdev->config[0x2E], subsys_id);
	pdev->config[0x3C] = irq_line;
	pdev->config[0x3D] = irq_pin;

	return pdev;
}


int
pci_bus_set_host_bridge_ids(struct pci_bus *bus, uint16_t vendor_id,
	uint16_t device_id, uint8_t revision, uint16_t subsys_vid,
	uint16_t subsys_id)
{
	struct pci_device *hb = pci_bus_find_device(bus, 0, 0, 0);
	if (hb == NULL)
		return -2;
	pthread_mutex_lock(&hb->lock);
	write_le16(&hb->config[0x00], vendor_id);
	write_le16(&hb->config[0x02], device_id);
	hb->config[0x08] = revision;
	write_le16(&hb->config[0x2C], subsys_vid);
	write_le16(&hb->config[0x2E], subsys_id);
	pthread_mutex_unlock(&hb->lock);
	return 0;
}


struct pci_device *
pci_bus_set_lpc_bridge(struct pci_bus *bus, uint16_t vendor_id,
	uint16_t device_id, uint8_t revision, uint16_t subsys_vid,
	uint16_t subsys_id)
{
	struct pci_device *lpc = pci_bus_find_device(bus, 0, 0x1FU, 0);
	if (lpc != NULL) {
		pthread_mutex_lock(&lpc->lock);
		write_le16(&lpc->config[0x00], vendor_id);
		write_le16(&lpc->config[0x02], device_id);
		lpc->config[0x08] = revision;
		write_le16(&lpc->config[0x2C], subsys_vid);
		write_le16(&lpc->config[0x2E], subsys_id);
		pthread_mutex_unlock(&lpc->lock);
		return lpc;
	}
	return pci_bus_add_device(bus, 0x1FU, 0, vendor_id, device_id,
		0x060100U, revision, subsys_vid, subsys_id, 0, 0);
}


static uint32_t
pci_bar_flags(const struct pci_bar *bar)
{
	uint32_t flags = 0;
	if (bar->is_64bit)
		flags |= (2U << 1);
	if (bar->prefetchable)
		flags |= (1U << 3);
	return flags;
}


static void
pci_sync_bar_config(struct pci_device *pdev, uint8_t bar_idx)
{
	const struct pci_bar *bar = &pdev->bars[bar_idx];
	uint8_t off = (uint8_t)(0x10U + bar_idx * 4U);

	if (bar->size == 0) {
		write_le32(&pdev->config[off], 0);
		return;
	}

	uint32_t lo = (uint32_t)(bar->base & 0xFFFFFFF0ULL) | pci_bar_flags(bar);
	write_le32(&pdev->config[off], lo);
	if (bar->is_64bit && bar_idx + 1U < 6U) {
		write_le32(&pdev->config[off + 4U],
			(uint32_t)((bar->base >> 32) & 0xFFFFFFFFULL));
	}
}


int
pci_device_set_bar(struct pci_device *pdev, uint8_t bar_idx,
	uint64_t base, uint64_t size, bool is_64bit, bool prefetchable)
{
	if (pdev == NULL || bar_idx >= 6U || size < 16ULL ||
	    (size & (size - 1ULL)) != 0)
		return -22;
	if (is_64bit && bar_idx >= 5U)
		return -22;
	if ((base & (size - 1ULL)) != 0)
		return -22;

	pdev->bars[bar_idx].base = base;
	pdev->bars[bar_idx].size = size;
	pdev->bars[bar_idx].is_64bit = is_64bit;
	pdev->bars[bar_idx].prefetchable = prefetchable;
	pdev->bars[bar_idx].sizing_lo = false;
	pdev->bars[bar_idx].sizing_hi = false;

	pci_sync_bar_config(pdev, bar_idx);
	return 0;
}


void
pci_device_enable_msi_cap_at(struct pci_device *pdev, uint8_t offset)
{
	if (pdev == NULL || offset < 0x40U || (uint32_t)offset + 16U > 256U ||
	    (offset & 3U) != 0)
		return;
	pthread_mutex_lock(&pdev->lock);
	pdev->has_msi = true;
	pdev->msi_cap_offset = offset;
	uint16_t status = read_le16(&pdev->config[0x06]);
	write_le16(&pdev->config[0x06], (uint16_t)(status | PCI_STATUS_CAP_LIST));
	pdev->config[0x34] = offset;

	pdev->config[offset + 0] = PCI_CAP_ID_MSI;
	pdev->config[offset + 1] = 0x00U; /* Next cap = none */
	write_le16(&pdev->config[offset + 2], PCI_MSI_CTRL_64BIT);
	write_le32(&pdev->config[offset + 4], 0);
	write_le32(&pdev->config[offset + 8], 0);
	write_le16(&pdev->config[offset + 12], 0);
	pthread_mutex_unlock(&pdev->lock);
}


void
pci_device_enable_msi_cap(struct pci_device *pdev)
{
	pci_device_enable_msi_cap_at(pdev, PCI_MSI_CAP_OFFSET);
}


void
pci_device_set_config16(struct pci_device *pdev, uint8_t offset, uint16_t val)
{
	if (pdev == NULL || (uint32_t)offset + 2U > sizeof(pdev->config))
		return;
	pthread_mutex_lock(&pdev->lock);
	write_le16(&pdev->config[offset], val);
	pthread_mutex_unlock(&pdev->lock);
}


void
pci_device_set_config32(struct pci_device *pdev, uint8_t offset, uint32_t val)
{
	if (pdev == NULL || (uint32_t)offset + 4U > sizeof(pdev->config))
		return;
	pthread_mutex_lock(&pdev->lock);
	write_le32(&pdev->config[offset], val);
	pthread_mutex_unlock(&pdev->lock);
}


void
pci_device_set_cfg_write_cb(struct pci_device *pdev,
	pci_cfg_write_cb_t cb, void *opaque)
{
	if (pdev == NULL)
		return;
	pthread_mutex_lock(&pdev->lock);
	pdev->cfg_write_cb = cb;
	pdev->cfg_opaque = opaque;
	pthread_mutex_unlock(&pdev->lock);
}


bool
pci_device_get_msi(const struct pci_device *pdev,
	uint64_t *addr_out, uint32_t *data_out)
{
	if (pdev == NULL || !pdev->has_msi)
		return false;

	pthread_mutex_lock((pthread_mutex_t *)&pdev->lock);
	uint8_t off = pdev->msi_cap_offset;
	uint16_t ctrl = read_le16(&pdev->config[off + 2]);
	if ((ctrl & PCI_MSI_CTRL_ENABLE) == 0) {
		pthread_mutex_unlock((pthread_mutex_t *)&pdev->lock);
		return false;
	}

	uint32_t lo = read_le32(&pdev->config[off + 4]);
	uint32_t hi = read_le32(&pdev->config[off + 8]);
	uint16_t data = read_le16(&pdev->config[off + 12]);
	pthread_mutex_unlock((pthread_mutex_t *)&pdev->lock);

	if (addr_out != NULL)
		*addr_out = ((uint64_t)hi << 32) | (uint64_t)lo;
	if (data_out != NULL)
		*data_out = (uint32_t)data;
	return true;
}


uint64_t
pci_device_get_bar_base(const struct pci_device *pdev, uint8_t bar_idx)
{
	if (pdev == NULL || bar_idx >= 6U)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&pdev->lock);
	uint64_t base = pdev->bars[bar_idx].base;
	pthread_mutex_unlock((pthread_mutex_t *)&pdev->lock);
	return base;
}


bool
pci_device_mem_enabled(const struct pci_device *pdev)
{
	if (pdev == NULL)
		return false;
	pthread_mutex_lock((pthread_mutex_t *)&pdev->lock);
	bool enabled = (read_le16(&pdev->config[0x04]) & PCI_CMD_MEM_SPACE) != 0;
	pthread_mutex_unlock((pthread_mutex_t *)&pdev->lock);
	return enabled;
}


static uint32_t
pci_read_config32(struct pci_device *pdev, uint8_t reg)
{
	if (reg >= 0x10U && reg < 0x28U) {
		uint8_t idx = (uint8_t)((reg - 0x10U) / 4U);
		if (pdev->bars[idx].size > 0 && pdev->bars[idx].sizing_lo) {
			uint64_t mask = ~(pdev->bars[idx].size - 1ULL);
			return ((uint32_t)(mask & 0xFFFFFFF0ULL))
				| pci_bar_flags(&pdev->bars[idx]);
		}
		if (idx > 0 && pdev->bars[idx - 1U].size > 0 &&
		    pdev->bars[idx - 1U].is_64bit &&
		    pdev->bars[idx - 1U].sizing_hi) {
			uint64_t mask = ~(pdev->bars[idx - 1U].size - 1ULL);
			return (uint32_t)((mask >> 32) & 0xFFFFFFFFULL);
		}
	}
	return read_le32(&pdev->config[reg]);
}


static void
pci_write_config(struct pci_device *pdev, uint8_t reg, size_t size,
	uint32_t val)
{
	/* Read-only vendor/device/class/header/cap-ptr fields. */
	if (reg < 0x04U || (reg >= 0x08U && reg < 0x0CU) || reg == 0x0EU ||
	    (reg >= 0x2CU && reg < 0x38U))
		return;

	/* BAR0..BAR5 writes (32-bit aligned). */
	if (reg >= 0x10U && reg < 0x28U && size == 4 && (reg & 3U) == 0) {
		uint8_t idx = (uint8_t)((reg - 0x10U) / 4U);
		if (pdev->bars[idx].size > 0) {
			if (val == 0xFFFFFFFFU) {
				pdev->bars[idx].sizing_lo = true;
			} else {
				uint64_t mask = ~(pdev->bars[idx].size - 1ULL);
				pdev->bars[idx].sizing_lo = false;
				pdev->bars[idx].base =
					(pdev->bars[idx].base & 0xFFFFFFFF00000000ULL)
					| ((uint64_t)val & mask & 0xFFFFFFF0ULL);
				pci_sync_bar_config(pdev, idx);
			}
			return;
		}
		if (idx > 0 && pdev->bars[idx - 1U].size > 0 &&
		    pdev->bars[idx - 1U].is_64bit) {
			if (val == 0xFFFFFFFFU) {
				pdev->bars[idx - 1U].sizing_hi = true;
			} else {
				uint64_t mask = ~(pdev->bars[idx - 1U].size - 1ULL);
				pdev->bars[idx - 1U].sizing_hi = false;
				pdev->bars[idx - 1U].base =
					(pdev->bars[idx - 1U].base & 0x00000000FFFFFFFFULL)
					| (((uint64_t)val << 32) & mask);
				pci_sync_bar_config(pdev, (uint8_t)(idx - 1U));
			}
			return;
		}
		return;
	}

	/* Writable generic fields (Command, IRQ line, MSI addr/data/ctrl). */
	size_t i;
	for (i = 0; i < size && (size_t)reg + i < sizeof(pdev->config); i++) {
		uint8_t pos = (uint8_t)(reg + i);
		uint8_t byte_val = (uint8_t)((val >> (i * 8U)) & 0xFFU);
		if (pdev->has_msi) {
			uint8_t msi_off = pdev->msi_cap_offset;
			/* Cap ID & Next Ptr at +0/+1 are read-only */
			if (pos == msi_off || pos == (uint8_t)(msi_off + 1U))
				continue;
			/* Message Control lo byte (+2): only bit 0 (Enable) + 64-bit bit 7 */
			if (pos == (uint8_t)(msi_off + 2U)) {
				pdev->config[pos] = (uint8_t)(PCI_MSI_CTRL_64BIT
					| (byte_val & PCI_MSI_CTRL_ENABLE));
				continue;
			}
			/* Message Control hi byte (+3) is read-only 0 */
			if (pos == (uint8_t)(msi_off + 3U))
				continue;
		}
		pdev->config[pos] = byte_val;
	}
}


void
pci_bus_io_read(struct pci_bus *bus, uint16_t port, size_t size, uint8_t *data)
{
	if (port == PCI_CONFIG_ADDR_PORT && size == 4) {
		write_le32(data, bus->config_addr);
		return;
	}
	if (port >= PCI_CONFIG_DATA_PORT && port < PCI_CONFIG_DATA_PORT + 4U) {
		if ((bus->config_addr & 0x80000000U) == 0) {
			memset(data, 0xFF, size);
			return;
		}
		uint8_t bus_num = (uint8_t)((bus->config_addr >> 16) & 0xFFU);
		uint8_t dev = (uint8_t)((bus->config_addr >> 11) & 0x1FU);
		uint8_t func = (uint8_t)((bus->config_addr >> 8) & 0x07U);
		uint8_t reg_base = (uint8_t)(bus->config_addr & 0xFCU);
		uint8_t sub_off = (uint8_t)(port - PCI_CONFIG_DATA_PORT);

		struct pci_device *pdev = pci_find_device(bus, bus_num, dev, func);
		if (pdev == NULL) {
			memset(data, 0xFF, size);
			return;
		}

		pthread_mutex_lock(&pdev->lock);
		uint32_t dword = pci_read_config32(pdev, reg_base);
		pthread_mutex_unlock(&pdev->lock);
		dword >>= (sub_off * 8U);
		size_t i;
		for (i = 0; i < size; i++)
			data[i] = (uint8_t)((dword >> (i * 8U)) & 0xFFU);
		return;
	}
	memset(data, 0xFF, size);
}


void
pci_bus_io_write(struct pci_bus *bus, uint16_t port, size_t size,
	const uint8_t *data)
{
	if (port == PCI_CONFIG_ADDR_PORT && size == 4) {
		bus->config_addr = read_le32(data);
		return;
	}
	if (port >= PCI_CONFIG_DATA_PORT && port < PCI_CONFIG_DATA_PORT + 4U) {
		if ((bus->config_addr & 0x80000000U) == 0)
			return;
		uint8_t bus_num = (uint8_t)((bus->config_addr >> 16) & 0xFFU);
		uint8_t dev = (uint8_t)((bus->config_addr >> 11) & 0x1FU);
		uint8_t func = (uint8_t)((bus->config_addr >> 8) & 0x07U);
		uint8_t reg_base = (uint8_t)(bus->config_addr & 0xFCU);
		uint8_t sub_off = (uint8_t)(port - PCI_CONFIG_DATA_PORT);

		struct pci_device *pdev = pci_find_device(bus, bus_num, dev, func);
		if (pdev == NULL)
			return;

		uint32_t val = 0;
		size_t i;
		for (i = 0; i < size; i++)
			val |= ((uint32_t)data[i]) << (i * 8U);
		uint8_t reg = (uint8_t)(reg_base + sub_off);
		pthread_mutex_lock(&pdev->lock);
		pci_write_config(pdev, reg, size, val);
		pci_cfg_write_cb_t cb = pdev->cfg_write_cb;
		void *opaque = pdev->cfg_opaque;
		pthread_mutex_unlock(&pdev->lock);
		if (cb != NULL)
			cb(opaque, pdev, reg, size, val);
	}
}
