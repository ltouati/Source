/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_protocol.h>
#include <graphics/venus/venus_ring.h>

#include "linux_boot.h"
#include "pci_bus.h"
#include "uart16550.h"
#include "venus_pci_dev.h"

/* -------------------------------------------------------------------------- */
/* 1. Shared-Memory Header & Validation Tests                                 */
/* -------------------------------------------------------------------------- */

static void
test_shm_header_and_validation(void)
{
	uint64_t shm_size = 2ULL * 1024ULL * 1024ULL;
	uint8_t *buf = (uint8_t *)calloc(1, (size_t)shm_size);
	assert(buf != NULL);

	/* Reject non-power-of-two ring size and undersized SHM */
	assert(venus_shm_init(buf, shm_size, 12345) == VENUS_ERR_INVALID);
	assert(venus_shm_init(buf, 8192, 4096) == VENUS_ERR_NOSPC);

	assert(venus_shm_init(buf, shm_size, 64U * 1024U) == VENUS_OK);
	struct venus_shm_header *hdr = (struct venus_shm_header *)buf;
	assert(venus_shm_validate(hdr, shm_size) == VENUS_OK);
	assert(hdr->h2g_size == 64U * 1024U);
	assert(hdr->g2h_size == 64U * 1024U);
	assert(hdr->arena_offset == VENUS_SHM_HEADER_SIZE + 128U * 1024U);
	assert(hdr->arena_offset + hdr->arena_size == shm_size);

	/* Detect corrupted magic / version / truncated mapping */
	hdr->magic ^= 1U;
	assert(venus_shm_validate(hdr, shm_size) == VENUS_ERR_PROTO);
	hdr->magic = VENUS_SHM_MAGIC;

	hdr->version = 99U;
	assert(venus_shm_validate(hdr, shm_size) == VENUS_ERR_PROTONOSUPPORT);
	hdr->version = VENUS_PROTOCOL_VERSION;

	assert(venus_shm_validate(hdr, 4096) == VENUS_ERR_INVALID);

	/* Reject unaligned ring offsets & unaligned arena */
	struct venus_shm_layout layout;
	assert(venus_shm_validate_layout(hdr, shm_size, &layout) == VENUS_OK);
	hdr->h2g_offset += 1;
	assert(venus_shm_validate_layout(hdr, shm_size, &layout) == VENUS_ERR_INVALID);
	hdr->h2g_offset -= 1;
	hdr->arena_offset += 64;
	hdr->arena_size -= 64;
	assert(venus_shm_validate_layout(hdr, shm_size, &layout) == VENUS_ERR_INVALID);

	free(buf);
	printf("  [PASS] test_shm_header_and_validation\n");
}


/* -------------------------------------------------------------------------- */
/* 2. Lock-Free Ring Wrap-Around & Notification Suppression Tests             */
/* -------------------------------------------------------------------------- */

static void
test_ring_basic_and_wraparound(void)
{
	uint64_t shm_size = 64ULL * 1024ULL;
	uint8_t *buf = (uint8_t *)calloc(1, (size_t)shm_size);
	assert(buf != NULL);
	assert(venus_shm_init(buf, shm_size, 4096) == 0);

	struct venus_shm_header *hdr = (struct venus_shm_header *)buf;
	struct venus_ring_view host_h2g, guest_h2g;
	venus_ring_bind_h2g(hdr, true, &host_h2g);
	venus_ring_bind_h2g(hdr, false, &guest_h2g);

	/* Pop on empty -> VENUS_ERR_AGAIN */
	struct venus_msg_header out_hdr;
	uint8_t rx_buf[512];
	assert(venus_ring_pop(&guest_h2g, &out_hdr, rx_buf, sizeof(rx_buf)) == VENUS_ERR_AGAIN);

	/* Push & pop 200 variable-size messages crossing the 4096-byte boundary many times */
	uint32_t i;
	for (i = 0; i < 200; i++) {
		uint8_t tx[257];
		uint32_t plen = 1U + (i * 37U) % 256U;
		uint32_t j;
		for (j = 0; j < plen; j++)
			tx[j] = (uint8_t)((i + j * 13U) & 0xFFU);

		/* Verify peer_waiting notification suppression */
		venus_atomic_store_rel(&hdr->guest_waiting, (i & 1U));
		bool need_notify = false;

		struct venus_msg_header msg;
		memset(&msg, 0, sizeof(msg));
		msg.opcode = VENUS_CMD_PING;
		msg.request_id = i + 1ULL;
		msg.ctx_id = i & 7U;

		assert(venus_ring_push(&host_h2g, &msg, tx, plen, &need_notify) == VENUS_OK);
		assert(need_notify == ((i & 1U) != 0));

		/* Peek must inspect header without consuming */
		struct venus_msg_header peek_hdr;
		memset(&peek_hdr, 0, sizeof(peek_hdr));
		assert(venus_ring_peek_header(&guest_h2g, &peek_hdr) == VENUS_OK);
		assert(peek_hdr.opcode == VENUS_CMD_PING);
		assert(peek_hdr.request_id == i + 1ULL);
		assert(peek_hdr.payload_size == plen);

		/* Undersized dst_cap must fail with VENUS_ERR_NOBUFS without consuming */
		if (plen > 1) {
			assert(venus_ring_pop(&guest_h2g, &out_hdr, rx_buf, plen - 1)
				== VENUS_ERR_NOBUFS);
		}

		assert(venus_ring_pop(&guest_h2g, &out_hdr, rx_buf, sizeof(rx_buf)) == VENUS_OK);
		assert(out_hdr.opcode == VENUS_CMD_PING);
		assert(out_hdr.request_id == i + 1ULL);
		assert(out_hdr.payload_size == plen);
		assert(memcmp(tx, rx_buf, plen) == 0);
	}

	/* Empty ring peek must return VENUS_ERR_AGAIN */
	{
		struct venus_msg_header empty_hdr;
		assert(venus_ring_peek_header(&guest_h2g, &empty_hdr) == VENUS_ERR_AGAIN);
	}

	/* Fill ring until VENUS_ERR_AGAIN */
	struct venus_msg_header msg;
	memset(&msg, 0, sizeof(msg));
	msg.opcode = VENUS_CMD_PING;
	uint8_t block[512];
	memset(block, 0xA5, sizeof(block));
	int pushed = 0;
	while (venus_ring_push(&host_h2g, &msg, block, sizeof(block), NULL) == VENUS_OK)
		pushed++;
	assert(pushed == 7); /* 7 * (32 + 512) = 3808 <= 4096 < 8 * 544 */
	assert(venus_ring_push(&host_h2g, &msg, block, sizeof(block), NULL) == VENUS_ERR_AGAIN);

	free(buf);
	printf("  [PASS] test_ring_basic_and_wraparound\n");
}


/* -------------------------------------------------------------------------- */
/* 3. Concurrent Multi-Threaded SPSC Ring Stress Test                         */
/* -------------------------------------------------------------------------- */

struct stress_ctx {
	struct venus_ring_view prod;
	struct venus_ring_view cons;
	uint32_t count;
};

static void *
stress_producer(void *arg)
{
	struct stress_ctx *ctx = (struct stress_ctx *)arg;
	uint32_t i;
	for (i = 0; i < ctx->count; i++) {
		uint32_t payload[8];
		uint32_t k;
		for (k = 0; k < 7; k++)
			payload[k] = i * 2654435761U + k;
		payload[7] = venus_crc32(payload, 7 * sizeof(uint32_t));

		struct venus_msg_header msg;
		memset(&msg, 0, sizeof(msg));
		msg.opcode = VENUS_CMD_SUBMIT_CS;
		msg.request_id = i + 1ULL;

		while (venus_ring_push(&ctx->prod, &msg, payload,
		       sizeof(payload), NULL) == VENUS_ERR_AGAIN)
			sched_yield();
	}
	return NULL;
}

static void
test_ring_spsc_multithread_stress(void)
{
	uint64_t shm_size = 128ULL * 1024ULL;
	uint8_t *buf = (uint8_t *)calloc(1, (size_t)shm_size);
	assert(buf != NULL);
	assert(venus_shm_init(buf, shm_size, 16384) == 0);

	struct venus_shm_header *hdr = (struct venus_shm_header *)buf;
	struct stress_ctx ctx;
	venus_ring_bind_h2g(hdr, true, &ctx.prod);
	venus_ring_bind_h2g(hdr, false, &ctx.cons);
	ctx.count = 50000;

	pthread_t th;
	assert(pthread_create(&th, NULL, stress_producer, &ctx) == 0);

	uint32_t i;
	for (i = 0; i < ctx.count; i++) {
		struct venus_msg_header out;
		uint32_t payload[8];
		while (venus_ring_pop(&ctx.cons, &out, payload, sizeof(payload)) == VENUS_ERR_AGAIN)
			sched_yield();
		assert(out.request_id == i + 1ULL);
		assert(out.payload_size == sizeof(payload));
		assert(payload[7] == venus_crc32(payload, 7 * sizeof(uint32_t)));
	}

	pthread_join(th, NULL);
	assert(venus_ring_used(&ctx.cons) == 0);
	free(buf);
	printf("  [PASS] test_ring_spsc_multithread_stress (%u messages)\n", ctx.count);
}


/* -------------------------------------------------------------------------- */
/* 4. Coalescing Shared-Memory Arena Allocator Tests                          */
/* -------------------------------------------------------------------------- */

static void
test_arena_allocator(void)
{
	struct venus_shm_arena arena;
	const uint64_t base = 0x10000ULL;
	const uint64_t total = 64ULL * 1024ULL;
	assert(venus_arena_init(&arena, base, total) == 0);
	assert(venus_arena_free_bytes(&arena) == total);

	uint64_t a = 0, b = 0, c = 0, d = 0;
	assert(venus_arena_alloc(&arena, 100, &a) == 0);   /* rounded to 4 KiB */
	assert(a == base);
	assert(venus_arena_alloc(&arena, 16384, &b) == 0);
	assert(b == base + 4096);
	assert(venus_arena_alloc(&arena, 8192, &c) == 0);
	assert(c == base + 20480);

	/* Double free rejected; out-of-order frees coalesce back to 1 extent */
	assert(venus_arena_free(&arena, a, 100) == VENUS_OK);
	assert(venus_arena_free(&arena, a, 100) == VENUS_ERR_INVALID);
	assert(venus_arena_free(&arena, c, 8192) == VENUS_OK);
	assert(arena.free_count == 2);

	/* Free middle block -> 3-way coalesce into single full extent */
	assert(venus_arena_free(&arena, b, 16384) == VENUS_OK);
	assert(arena.free_count == 1);
	assert(venus_arena_free_bytes(&arena) == total);

	/* Full allocation & OOM */
	assert(venus_arena_alloc(&arena, total, &d) == VENUS_OK);
	assert(d == base);
	assert(venus_arena_alloc(&arena, 4096, &a) == VENUS_ERR_NOMEM);
	assert(venus_arena_free(&arena, d, total) == VENUS_OK);
	assert(venus_arena_free_bytes(&arena) == total);

	printf("  [PASS] test_arena_allocator\n");
}


/* -------------------------------------------------------------------------- */
/* 5. Virtual Device Tests (UART 16550, PCI Bus + MSI, Venus BAR0)            */
/* -------------------------------------------------------------------------- */

struct mock_irq_sink {
	char tx_log[64];
	size_t tx_len;
	int last_irq;
	bool irq_level;
	int irq_edges;
	uint64_t msi_addr;
	uint32_t msi_data;
	int msi_count;
};

static void
mock_uart_tx(void *opaque, uint8_t ch)
{
	struct mock_irq_sink *s = (struct mock_irq_sink *)opaque;
	if (s->tx_len + 1 < sizeof(s->tx_log))
		s->tx_log[s->tx_len++] = (char)ch;
}

static void
mock_irq_cb(void *opaque, int irq, bool level)
{
	struct mock_irq_sink *s = (struct mock_irq_sink *)opaque;
	s->last_irq = irq;
	s->irq_level = level;
	if (level)
		s->irq_edges++;
}

static void
mock_msi_cb(void *opaque, uint64_t addr, uint32_t data)
{
	struct mock_irq_sink *s = (struct mock_irq_sink *)opaque;
	s->msi_addr = addr;
	s->msi_data = data;
	s->msi_count++;
}

static void
test_uart16550(void)
{
	struct uart16550 u;
	struct mock_irq_sink sink;
	memset(&sink, 0, sizeof(sink));
	uart16550_init(&u, mock_uart_tx, mock_irq_cb, &sink);

	uart16550_write(&u, 0, 'O');
	uart16550_write(&u, 0, 'K');
	assert(strcmp(sink.tx_log, "OK") == 0);

	/* Enable RX interrupt and push byte */
	uart16550_write(&u, 1, 0x01); /* IER_RDI */
	const uint8_t rx_byte = 'X';
	uart16550_push_rx(&u, &rx_byte, 1);
	assert(sink.irq_level && sink.last_irq == UART_COM1_IRQ);
	assert((uart16550_read(&u, 5) & 0x01) != 0); /* LSR_DR */
	assert(uart16550_read(&u, 0) == 'X');
	assert(!sink.irq_level);

	printf("  [PASS] test_uart16550\n");
}

static uint32_t
pci_cfg_read32(struct pci_bus *bus, uint8_t dev, uint8_t reg)
{
	uint32_t addr = 0x80000000U | ((uint32_t)dev << 11) | (reg & 0xFCU);
	uint8_t a[4], d[4];
	memcpy(a, &addr, 4);
	pci_bus_io_write(bus, PCI_CONFIG_ADDR_PORT, 4, a);
	pci_bus_io_read(bus, PCI_CONFIG_DATA_PORT, 4, d);
	uint32_t out;
	memcpy(&out, d, 4);
	return out;
}

static void
pci_cfg_write32(struct pci_bus *bus, uint8_t dev, uint8_t reg, uint32_t val)
{
	uint32_t addr = 0x80000000U | ((uint32_t)dev << 11) | (reg & 0xFCU);
	uint8_t a[4], d[4];
	memcpy(a, &addr, 4);
	memcpy(d, &val, 4);
	pci_bus_io_write(bus, PCI_CONFIG_ADDR_PORT, 4, a);
	pci_bus_io_write(bus, PCI_CONFIG_DATA_PORT, 4, d);
}

static void
test_pci_and_venus_device(void)
{
	struct pci_bus bus;
	struct venus_pci_dev vdev;
	struct mock_irq_sink sink;
	const uint64_t shm_size = 16ULL * 1024ULL * 1024ULL;
	uint8_t *shm = (uint8_t *)calloc(1, (size_t)shm_size);
	assert(shm != NULL);

	memset(&sink, 0, sizeof(sink));
	pci_bus_init(&bus);
	assert(venus_pci_dev_init(&vdev, &bus,
		VENUS_DEFAULT_BAR0_GPA, VENUS_DEFAULT_BAR2_GPA, shm_size,
		shm, -1, -1, mock_msi_cb, mock_irq_cb, &sink) == 0);

	/* Verify host bridge at 00:00.0 and renku-venus at 00:01.0 */
	assert(pci_cfg_read32(&bus, 0, 0x00) == 0x12378086U);
	assert(pci_cfg_read32(&bus, 1, 0x00)
		== ((RENKU_VENUS_PCI_DEVICE_ID << 16) | RENKU_VENUS_PCI_VENDOR_ID));

	/* Verify BAR0 4 KiB sizing & restore */
	pci_cfg_write32(&bus, 1, 0x10, 0xFFFFFFFFU);
	assert(pci_cfg_read32(&bus, 1, 0x10) == 0xFFFFF000U);
	pci_cfg_write32(&bus, 1, 0x10, (uint32_t)VENUS_DEFAULT_BAR0_GPA);
	assert(pci_cfg_read32(&bus, 1, 0x10) == (uint32_t)VENUS_DEFAULT_BAR0_GPA);

	/* Verify BAR2 64-bit 16 MiB prefetchable sizing & restore */
	pci_cfg_write32(&bus, 1, 0x18, 0xFFFFFFFFU);
	pci_cfg_write32(&bus, 1, 0x1C, 0xFFFFFFFFU);
	assert(pci_cfg_read32(&bus, 1, 0x18) == (0xFF000000U | 0x0CU));
	assert(pci_cfg_read32(&bus, 1, 0x1C) == 0xFFFFFFFFU);
	pci_cfg_write32(&bus, 1, 0x18, (uint32_t)VENUS_DEFAULT_BAR2_GPA);
	pci_cfg_write32(&bus, 1, 0x1C, 0U);

	/* Verify BAR0 MMIO registers */
	uint32_t off = 0;
	assert(venus_pci_dev_match_bar0(&vdev, VENUS_DEFAULT_BAR0_GPA + VENUS_REG_MAGIC, &off));
	assert(venus_pci_dev_mmio_read(&vdev, off) == VENUS_SHM_MAGIC);
	assert(venus_pci_dev_mmio_read(&vdev, VENUS_REG_VERSION) == VENUS_PROTOCOL_VERSION);
	assert(venus_pci_dev_mmio_read(&vdev, VENUS_REG_SHM_GPA_LO) == (uint32_t)VENUS_DEFAULT_BAR2_GPA);
	assert(venus_pci_dev_mmio_read(&vdev, VENUS_REG_SHM_SIZE_LO) == (uint32_t)shm_size);

	/* Before MSI is enabled, kick_guest asserts legacy INTx */
	venus_pci_dev_kick_guest(&vdev);
	assert(sink.irq_level && sink.last_irq == VENUS_PCI_IRQ_LINE);
	assert(sink.msi_count == 0);
	venus_pci_dev_mmio_write(&vdev, VENUS_REG_DOORBELL_H2G_ACK, VENUS_IRQ_H2G_RING);
	assert(!sink.irq_level);

	/* Program PCI MSI capability (addr 0xFEE00000, vector 0x45, enable=1) */
	pci_cfg_write32(&bus, 1, PCI_MSI_CAP_OFFSET + 4, 0xFEE00000U);
	pci_cfg_write32(&bus, 1, PCI_MSI_CAP_OFFSET + 8, 0U);
	pci_cfg_write32(&bus, 1, PCI_MSI_CAP_OFFSET + 12, 0x0045U);
	pci_cfg_write32(&bus, 1, PCI_MSI_CAP_OFFSET, (0x0081U << 16) | 0x0005U);

	/* 1-byte write to MSI control byte must keep 64-bit bit set & Cap ID intact */
	uint32_t msi_addr = 0x80000000U | (1U << 11) | PCI_MSI_CAP_OFFSET;
	uint8_t a4[4], b1 = 0x01U;
	memcpy(a4, &msi_addr, 4);
	pci_bus_io_write(&bus, PCI_CONFIG_ADDR_PORT, 4, a4);
	pci_bus_io_write(&bus, PCI_CONFIG_DATA_PORT + 2, 1, &b1);
	uint32_t msi_hdr = pci_cfg_read32(&bus, 1, PCI_MSI_CAP_OFFSET);
	assert((msi_hdr & 0xFFFFU) == 0x0005U);
	assert(((msi_hdr >> 16) & 0xFFFFU) == 0x0081U);

	venus_pci_dev_kick_guest(&vdev);
	assert(sink.msi_count == 1);
	assert(sink.msi_addr == 0xFEE00000ULL);
	assert(sink.msi_data == 0x0045U);
	assert(!sink.irq_level);

	/* Guest doorbell write increments counter */
	venus_pci_dev_mmio_write(&vdev, VENUS_REG_DOORBELL_G2H, 1U);
	assert(vdev.g2h_doorbell_count == 1);

	/* Verify control socket is created with strict 0600 permissions */
	char ctrl_sock[96];
	snprintf(ctrl_sock, sizeof(ctrl_sock), "/tmp/renku-venus-perm-%d.sock",
		(int)getpid());
	assert(venus_pci_dev_start_ctrl_server(&vdev, ctrl_sock) == VENUS_OK);
	struct stat st;
	assert(stat(ctrl_sock, &st) == 0);
	assert((st.st_mode & 0777) == 0600);
	venus_pci_dev_stop_ctrl_server(&vdev);

	/* Verify Intel IGD host bridge, 00:1f.0 LPC bridge, MSI@0x90 & GGC/ASLS */
	assert(pci_bus_set_host_bridge_ids(&bus, 0x8086U, 0x0D04U, 0x08U,
		0x8086U, 0x0D04U) == 0);
	assert(pci_cfg_read32(&bus, 0, 0x00) == 0x0D048086U);
	struct pci_device *lpc = pci_bus_set_lpc_bridge(&bus, 0x8086U, 0x8C4BU,
		0x05U, 0x8086U, 0x8C4BU);
	assert(lpc != NULL);
	assert(pci_cfg_read32(&bus, 0x1FU, 0x00) == 0x8C4B8086U);
	assert((pci_cfg_read32(&bus, 0x1FU, 0x08) >> 8) == 0x060100U);

	struct pci_device *igd = pci_bus_add_device(&bus, 2, 0, 0x8086U, 0x0D26U,
		0x038000U, 0x08U, 0x106BU, 0x0115U, 12, 1);
	assert(igd != NULL);
	pci_device_enable_msi_cap_at(igd, PCI_IGD_MSI_CAP_OFFSET);
	pci_device_set_config16(igd, 0x50U, 0x0200U); /* GGMS=2MB, GMS=0 */
	pci_device_set_config32(igd, 0x5CU, 0U);      /* BDSM=0 */
	pci_device_set_config32(igd, 0xFCU, (uint32_t)MICROVM_IGD_OPREGION_GPA);
	assert((pci_cfg_read32(&bus, 2, 0x34) & 0xFFU) == PCI_IGD_MSI_CAP_OFFSET);
	assert((pci_cfg_read32(&bus, 2, 0x50) & 0xFFFFU) == 0x0200U);
	assert(pci_cfg_read32(&bus, 2, 0x5C) == 0U);
	assert(pci_cfg_read32(&bus, 2, 0xFC) == (uint32_t)MICROVM_IGD_OPREGION_GPA);
	/* Enable MSI at offset 0x90 and verify GGC at 0x50 is untouched */
	pci_cfg_write32(&bus, 2, PCI_IGD_MSI_CAP_OFFSET + 4U, 0xFEE00000U);
	pci_cfg_write32(&bus, 2, PCI_IGD_MSI_CAP_OFFSET + 8U, 0x00000000U);
	pci_cfg_write32(&bus, 2, PCI_IGD_MSI_CAP_OFFSET + 12U, 0x00000051U);
	pci_cfg_write32(&bus, 2, PCI_IGD_MSI_CAP_OFFSET, 0x00810005U);
	uint64_t igd_msi_addr = 0;
	uint32_t igd_msi_data = 0;
	assert(pci_device_get_msi(igd, &igd_msi_addr, &igd_msi_data));
	assert(igd_msi_addr == 0xFEE00000ULL && igd_msi_data == 0x0051U);
	assert((pci_cfg_read32(&bus, 2, 0x50) & 0xFFFFU) == 0x0200U);

	venus_pci_dev_destroy(&vdev);
	pci_bus_destroy(&bus);
	free(shm);
	printf("  [PASS] test_pci_and_venus_device\n");
}


/* -------------------------------------------------------------------------- */
/* 6. Linux 64-bit Direct Boot & ACPI Table Checksum Verification             */
/* -------------------------------------------------------------------------- */

static void
test_linux_boot_loader(void)
{
	const uint64_t ram_size = 64ULL * 1024ULL * 1024ULL;
	uint8_t *ram = (uint8_t *)calloc(1, (size_t)ram_size);
	assert(ram != NULL);

	/* Synthesize minimal valid bzImage (4 setup sectors + 4 KiB payload) */
	size_t bz_size = 5 * 512 + 4096;
	uint8_t *bz = (uint8_t *)calloc(1, bz_size);
	assert(bz != NULL);
	bz[0x1F1] = 4;					/* setup_sects */
	memcpy(bz + 0x202, "HdrS", 4);			/* magic */
	bz[0x206] = 0x0F; bz[0x207] = 0x02;		/* proto 2.15 */
	memset(bz + 5 * 512, 0x90, 4096);		/* NOP sled payload */

	const uint8_t initrd[8192] = { 0x1F, 0x8B, 0x08 };
	struct linux_boot_info info;
	assert(linux_boot_prepare(ram, ram_size, 2, bz, bz_size,
		initrd, sizeof(initrd), "console=ttyS0", &info) == 0);

	assert(info.entry_rip == MICROVM_KERNEL_GPA + 0x200ULL);
	assert(info.boot_params_gpa == MICROVM_BOOT_PARAMS_GPA);
	assert(info.pml4_gpa == MICROVM_PML4_GPA);
	assert(info.initrd_size == sizeof(initrd));
	assert(ram[MICROVM_KERNEL_GPA] == 0x90);

	/* Verify ACPI checksums (sum of all bytes in each table == 0 mod 256) */
	assert(acpi_checksum(ram + MICROVM_ACPI_RSDP_GPA, 20) == 0);
	assert(acpi_checksum(ram + MICROVM_ACPI_RSDP_GPA, 36) == 0);
	uint32_t xsdt_len, madt_len, fadt_len;
	memcpy(&xsdt_len, ram + MICROVM_ACPI_XSDT_GPA + 4, 4);
	memcpy(&madt_len, ram + MICROVM_ACPI_MADT_GPA + 4, 4);
	memcpy(&fadt_len, ram + MICROVM_ACPI_FADT_GPA + 4, 4);
	assert(acpi_checksum(ram + MICROVM_ACPI_XSDT_GPA, xsdt_len) == 0);
	assert(acpi_checksum(ram + MICROVM_ACPI_MADT_GPA, madt_len) == 0);
	assert(acpi_checksum(ram + MICROVM_ACPI_FADT_GPA, fadt_len) == 0);

	/* Verify 64-bit identity page table entry 0 maps phys 0 with P|RW|PS */
	uint64_t pml4e0, pdpte0, pde0;
	memcpy(&pml4e0, ram + MICROVM_PML4_GPA, 8);
	memcpy(&pdpte0, ram + MICROVM_PDPT_GPA, 8);
	memcpy(&pde0, ram + MICROVM_PD_GPA, 8);
	assert(pml4e0 == (MICROVM_PDPT_GPA | 0x3ULL));
	assert(pdpte0 == (MICROVM_PD_GPA | 0x3ULL));
	assert(pde0 == 0x83ULL);

	/* Verify Intel IGD OpRegion signature validation & placement */
	uint8_t opregion[MICROVM_IGD_OPREGION_SIZE];
	memset(opregion, 0, sizeof(opregion));
	assert(linux_boot_install_igd_opregion(ram, ram_size, opregion,
		sizeof(opregion)) < 0);
	memcpy(opregion, MICROVM_IGD_OPREGION_SIG, 16);
	opregion[0x100] = 0xA5U;
	assert(linux_boot_install_igd_opregion(ram, ram_size, opregion,
		sizeof(opregion)) == 0);
	assert(memcmp(ram + MICROVM_IGD_OPREGION_GPA, MICROVM_IGD_OPREGION_SIG, 16) == 0);
	assert(ram[MICROVM_IGD_OPREGION_GPA + 0x100] == 0xA5U);

	free(bz);
	free(ram);
	printf("  [PASS] test_linux_boot_loader\n");
}


/* -------------------------------------------------------------------------- */
/* 7. Full End-to-End Integration Test with venus_guestd (Vulkan / lavapipe)  */
/* -------------------------------------------------------------------------- */

static void
test_end_to_end_guestd(const char *guestd_path)
{
	char sock_path[96];
	snprintf(sock_path, sizeof(sock_path), "/tmp/renku-venus-test-%d.sock",
		(int)getpid());
	unlink(sock_path);

	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		execl(guestd_path, guestd_path, "--loopback", sock_path,
			"--shm-mb", "16", (char *)NULL);
		_exit(127);
	}

	/* Wait for venus_guestd socket to come up */
	struct venus_client *client = NULL;
	int rc = -1;
	int tries;
	for (tries = 0; tries < 100; tries++) {
		rc = venus_client_connect(sock_path, "e2e-test", &client);
		if (rc == 0)
			break;
		usleep(20000);
	}
	assert(rc == 0 && client != NULL);

	const struct venus_rsp_hello *info = venus_client_info(client);
	assert(info->protocol_version == VENUS_PROTOCOL_VERSION);
	printf("  [INFO] e2e connected: backend='%s' device='%s' vk=%u.%u.%u\n",
		info->backend_name, info->device_name,
		info->vk_api_version >> 22,
		(info->vk_api_version >> 12) & 0x3FFU,
		info->vk_api_version & 0xFFFU);

	/* Ping round-trip */
	assert(venus_client_ping(client, 2000) == 0);

	/* Capset query */
	struct venus_rsp_get_capset capset;
	memset(&capset, 0, sizeof(capset));
	assert(venus_client_get_capset(client, VENUS_CAPSET_ID_VENUS, 0, &capset) == 0);
	assert(capset.data_size > 0);

	/* Context + zero-copy CS blob + framebuffer blob */
	uint32_t ctx_id = 0;
	assert(venus_client_ctx_create(client, VENUS_CAPSET_ID_VENUS,
		"e2e-ctx", &ctx_id) == 0);
	assert(ctx_id > 0);

	struct venus_blob cs_blob;
	assert(venus_client_blob_create(client, ctx_id, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 16384, &cs_blob) == 0);
	uint32_t dummy_cs[16];
	memset(dummy_cs, 0x42, sizeof(dummy_cs));
	memcpy(cs_blob.host_ptr, dummy_cs, sizeof(dummy_cs));

	uint64_t fence1 = 0, fence2 = 0;
	assert(venus_client_submit_cs(client, ctx_id, &cs_blob, 0, NULL,
		sizeof(dummy_cs), 0, true, &fence1) == 0);
	assert(venus_client_wait_fence(client, fence1, 2000) == 0);

	assert(venus_client_submit_cs(client, ctx_id, NULL, 0, dummy_cs,
		sizeof(dummy_cs), 0, false, &fence2) == 0);
	assert(fence2 > fence1);
	assert(venus_client_wait_fence(client, fence2, 2000) == 0);

	/* Mode-A present blit x3 frames -> verify real zero-copy pixel CRC32 */
	const uint32_t W = 128, H = 128, STRIDE = W * 4U;
	struct venus_blob fb_blob;
	assert(venus_client_blob_create(client, ctx_id, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, (uint64_t)STRIDE * H, &fb_blob) == 0);

	uint32_t crcs[3] = { 0, 0, 0 };
	uint32_t f;
	for (f = 0; f < 3; f++) {
		struct venus_rsp_present_blit rsp;
		assert(venus_client_present_blit(client, ctx_id, 0, &fb_blob,
			W, H, STRIDE, VENUS_PIXEL_FORMAT_BGRA8888, f, &rsp) == 0);
		uint32_t host_crc = venus_crc32(fb_blob.host_ptr, (size_t)STRIDE * H);
		assert(host_crc == rsp.pixel_crc32);
		crcs[f] = host_crc;
		if ((info->server_features & VENUS_FEAT_VULKAN_DIRECT) != 0)
			assert(rsp.used_vulkan == 1U);
	}
	/* Animated frames must produce distinct rendered pixel buffers */
	assert(crcs[0] != crcs[1]);
	assert(crcs[1] != crcs[2]);

	assert(venus_client_blob_destroy(client, ctx_id, &fb_blob) == 0);
	assert(venus_client_blob_destroy(client, ctx_id, &cs_blob) == 0);
	assert(venus_client_ctx_destroy(client, ctx_id) == 0);
	venus_client_disconnect(client);

	kill(pid, SIGTERM);
	int wstatus = 0;
	waitpid(pid, &wstatus, 0);
	unlink(sock_path);

	printf("  [PASS] test_end_to_end_guestd (3 frames verified, CRCs 0x%08x / 0x%08x / 0x%08x)\n",
		crcs[0], crcs[1], crcs[2]);
}


/* -------------------------------------------------------------------------- */
/* 8. Phase 1B: Multi-Client Broker, Isolation, Privilege & SIGKILL Tests     */
/* -------------------------------------------------------------------------- */

static int
raw_ctrl_attach_class(const char *sock_path, uint32_t chan_class,
	struct venus_ctrl_msg *rsp_out, int *fd_out)
{
	int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sfd < 0)
		return -1;
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(sfd);
		return -1;
	}
	struct venus_ctrl_msg req;
	memset(&req, 0, sizeof(req));
	req.magic = VENUS_CTRL_MAGIC;
	req.type = VENUS_CTRL_ATTACH_REQ;
	req.channel_class = chan_class;
	if (send(sfd, &req, sizeof(req), MSG_NOSIGNAL) != (ssize_t)sizeof(req)) {
		close(sfd);
		return -1;
	}

	struct iovec iov;
	struct msghdr msgh;
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cmsg_buf;
	memset(&msgh, 0, sizeof(msgh));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	iov.iov_base = rsp_out;
	iov.iov_len = sizeof(*rsp_out);
	msgh.msg_iov = &iov;
	msgh.msg_iovlen = 1;
	msgh.msg_control = cmsg_buf.buf;
	msgh.msg_controllen = sizeof(cmsg_buf.buf);
	*fd_out = -1;
	ssize_t n = recvmsg(sfd, &msgh, MSG_WAITALL);
	if (n != (ssize_t)sizeof(*rsp_out)) {
		close(sfd);
		return -1;
	}
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msgh); cm != NULL;
	     cm = CMSG_NXTHDR(&msgh, cm)) {
		if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
		    cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
			memcpy(fd_out, CMSG_DATA(cm), sizeof(int));
			break;
		}
	}
	return sfd;
}

static void
test_pci_broker_multi_client(void)
{
	struct pci_bus bus;
	pci_bus_init(&bus);

	uint64_t shm_size = 2ULL * 1024ULL * 1024ULL;
	char tmpl[] = "/tmp/renku-broker-test-XXXXXX";
	int bar2_fd = mkstemp(tmpl);
	assert(bar2_fd >= 0);
	unlink(tmpl);
	assert(ftruncate(bar2_fd, (off_t)shm_size) == 0);
	void *bar2_hva = mmap(NULL, (size_t)shm_size, PROT_READ | PROT_WRITE,
		MAP_SHARED, bar2_fd, 0);
	assert(bar2_hva != MAP_FAILED);

	struct venus_pci_dev vdev;
	assert(venus_pci_dev_init(&vdev, &bus, VENUS_DEFAULT_BAR0_GPA,
		VENUS_DEFAULT_BAR2_GPA, shm_size, bar2_hva, -1, bar2_fd,
		NULL, NULL, NULL) == 0);
	venus_pci_dev_set_slot_allocator(&vdev, NULL, NULL, 1024ULL * 1024ULL);

	/* Verify BAR4 MMIO geometry & feature bit */
	assert((venus_pci_dev_mmio_read(&vdev, VENUS_REG_FEATURES)
		& VENUS_FEAT_MULTI_CLIENT) != 0);
	uint64_t bar4_gpa = ((uint64_t)venus_pci_dev_mmio_read(&vdev, VENUS_REG_BAR4_GPA_HI) << 32)
		| venus_pci_dev_mmio_read(&vdev, VENUS_REG_BAR4_GPA_LO);
	uint64_t bar4_sz = ((uint64_t)venus_pci_dev_mmio_read(&vdev, VENUS_REG_BAR4_SIZE_HI) << 32)
		| venus_pci_dev_mmio_read(&vdev, VENUS_REG_BAR4_SIZE_LO);
	assert(bar4_gpa == VENUS_DEFAULT_BAR4_GPA);
	assert(bar4_sz == VENUS_BAR4_APERTURE_SIZE);

	/* Simulate guest ready so slot teardown enforces guest_state == DETACHED */
	venus_pci_dev_mmio_write(&vdev, VENUS_REG_STATUS, VENUS_STATUS_GUEST_READY);

	char sock_path[96];
	snprintf(sock_path, sizeof(sock_path), "/tmp/renku-broker-mc-%d.sock",
		(int)getpid());
	assert(venus_pci_dev_start_ctrl_server(&vdev, sock_path) == 0);

	/* 1. Attach KMS master -> must receive Channel 0 (BAR2) */
	struct venus_ctrl_msg kms_rsp;
	int kms_shm_fd = -1;
	int kms_sock = raw_ctrl_attach_class(sock_path, VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms_rsp, &kms_shm_fd);
	assert(kms_sock >= 0 && kms_rsp.status == VENUS_OK);
	assert(kms_rsp.channel_id == 0);
	assert((kms_rsp.channel_class & VENUS_CHAN_FLAG_KMS) != 0);
	assert(kms_shm_fd >= 0);

	/* 2. External process trying to hijack KMS Channel 0 -> MUST get VENUS_ERR_PERM */
	pid_t attacker = fork();
	assert(attacker >= 0);
	if (attacker == 0) {
		struct venus_ctrl_msg arsp;
		int afd = -1;
		int asock = raw_ctrl_attach_class(sock_path, VENUS_CHAN_CLASS_KMS_REALTIME,
			&arsp, &afd);
		int ok = (asock >= 0 && arsp.status == VENUS_ERR_PERM && afd < 0) ? 0 : 1;
		if (afd >= 0)
			close(afd);
		if (asock >= 0)
			close(asock);
		_exit(ok);
	}
	int wst = 0;
	assert(waitpid(attacker, &wst, 0) == attacker);
	assert(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);

	/* 3. Attach 3 normal clients -> must receive distinct isolated BAR4 channels 1..3 */
	int csocks[3] = { -1, -1, -1 };
	int cfds[3] = { -1, -1, -1 };
	uint8_t *cmaps[3] = { NULL, NULL, NULL };
	struct venus_ctrl_msg crsp[3];
	for (int i = 0; i < 3; i++) {
		csocks[i] = raw_ctrl_attach_class(sock_path, VENUS_CHAN_CLASS_CLIENT_NORMAL,
			&crsp[i], &cfds[i]);
		assert(csocks[i] >= 0 && crsp[i].status == VENUS_OK);
		assert(crsp[i].channel_id == (uint32_t)(i + 1));
		assert(crsp[i].channel_class == 0);
		assert(crsp[i].shm_gpa == VENUS_DEFAULT_BAR4_GPA + (uint64_t)i * 1024ULL * 1024ULL);
		assert(cfds[i] >= 0);
		cmaps[i] = (uint8_t *)mmap(NULL, (size_t)crsp[i].shm_size,
			PROT_READ | PROT_WRITE, MAP_SHARED, cfds[i], 0);
		assert(cmaps[i] != MAP_FAILED);
		/* Write distinct canary bytes into each client's arena */
		memset(cmaps[i] + 512 * 1024, (int)(0xA0 + i), 4096);
	}
	/* Verify complete memory isolation across clients and BAR2 */
	assert(cmaps[0][512 * 1024] == 0xA0);
	assert(cmaps[1][512 * 1024] == 0xA1);
	assert(cmaps[2][512 * 1024] == 0xA2);
	assert(((uint8_t *)bar2_hva)[512 * 1024] != 0xA0);

	/* 4. Disconnect client 1 (ch 2), ack detach as guest, verify slot reaped & gen bumped */
	struct venus_shm_header *hdr0 = (struct venus_shm_header *)bar2_hva;
	struct venus_channel_slot *slot2 = &hdr0->channel_dir.slots[2];
	uint32_t gen_before = venus_atomic_load_acq(&slot2->generation);
	assert(gen_before == 1U);

	munmap(cmaps[1], (size_t)crsp[1].shm_size);
	close(cfds[1]);
	close(csocks[1]);
	cmaps[1] = NULL;
	cfds[1] = -1;
	csocks[1] = -1;

	/* Wait for broker to mark slot 2 CLOSING */
	for (int t = 0; t < 50; t++) {
		if (venus_atomic_load_acq(&slot2->host_state) == VENUS_CHAN_STATE_CLOSING)
			break;
		usleep(5000);
	}
	assert(venus_atomic_load_acq(&slot2->host_state) == VENUS_CHAN_STATE_CLOSING);

	/* Guestd acknowledges detach + rings G2H doorbell -> broker reaps slot 2 to FREE */
	venus_atomic_store_rel(&slot2->guest_gen, gen_before);
	venus_atomic_store_rel(&slot2->guest_state, VENUS_CHAN_GUEST_DETACHED);
	venus_pci_dev_mmio_write(&vdev, VENUS_REG_DOORBELL_G2H, (1U << 2));

	for (int t = 0; t < 50; t++) {
		if (venus_atomic_load_acq(&slot2->host_state) == VENUS_CHAN_STATE_FREE)
			break;
		usleep(5000);
	}
	assert(venus_atomic_load_acq(&slot2->host_state) == VENUS_CHAN_STATE_FREE);

	/* Re-attach normal client -> reuses slot 2 with fresh zeroed memory & gen == 2 */
	csocks[1] = raw_ctrl_attach_class(sock_path, VENUS_CHAN_CLASS_CLIENT_NORMAL,
		&crsp[1], &cfds[1]);
	assert(csocks[1] >= 0 && crsp[1].status == VENUS_OK && crsp[1].channel_id == 2);
	assert(venus_atomic_load_acq(&slot2->generation) == gen_before + 1U);
	cmaps[1] = (uint8_t *)mmap(NULL, (size_t)crsp[1].shm_size,
		PROT_READ | PROT_WRITE, MAP_SHARED, cfds[1], 0);
	assert(cmaps[1] != MAP_FAILED);
	/* Old 0xA1 canary MUST NOT leak into new client's SHM! */
	assert(cmaps[1][512 * 1024] == 0x00);

	for (int i = 0; i < 3; i++) {
		if (cmaps[i] != NULL)
			munmap(cmaps[i], (size_t)crsp[i].shm_size);
		if (cfds[i] >= 0)
			close(cfds[i]);
		if (csocks[i] >= 0)
			close(csocks[i]);
	}
	close(kms_shm_fd);
	close(kms_sock);

	venus_pci_dev_destroy(&vdev);
	pci_bus_destroy(&bus);
	munmap(bar2_hva, (size_t)shm_size);
	close(bar2_fd);
	printf("  [PASS] test_pci_broker_multi_client (BAR4 isolation, KMS auth, gen-reap)\n");
}


struct mc_worker_arg {
	const char *sock_path;
	uint32_t worker_id;
	bool ok;
};

static void *
mc_3d_worker(void *opaque)
{
	struct mc_worker_arg *a = (struct mc_worker_arg *)opaque;
	struct venus_client *c = NULL;
	char name[32];
	snprintf(name, sizeof(name), "mc-3d-%u", a->worker_id);
	if (venus_client_connect(a->sock_path, name, &c) != 0 || c == NULL)
		return NULL;

	if (venus_client_channel_id(c) == 0 || venus_client_channel_flags(c) != 0) {
		venus_client_disconnect(c);
		return NULL;
	}

	uint32_t ctx_id = 0;
	if (venus_client_ctx_create(c, VENUS_CAPSET_ID_VENUS, name, &ctx_id) != 0) {
		venus_client_disconnect(c);
		return NULL;
	}

	const uint32_t W = 64, H = 64, STRIDE = W * 4U;
	struct venus_blob fb;
	if (venus_client_blob_create(c, ctx_id, VENUS_BLOB_MEM_GUEST,
	    VENUS_BLOB_FLAG_MAPPABLE, 0, (uint64_t)STRIDE * H, &fb) != 0) {
		venus_client_disconnect(c);
		return NULL;
	}

	bool all_ok = true;
	for (uint32_t f = 0; f < 5; f++) {
		struct venus_rsp_present_blit rsp;
		if (venus_client_present_blit(c, ctx_id, 0, &fb, W, H, STRIDE,
		    VENUS_PIXEL_FORMAT_BGRA8888, a->worker_id * 10U + f, &rsp) != 0) {
			all_ok = false;
			break;
		}
		uint32_t crc = venus_crc32(fb.host_ptr, (size_t)STRIDE * H);
		if (crc != rsp.pixel_crc32) {
			all_ok = false;
			break;
		}
	}

	(void)venus_client_blob_destroy(c, ctx_id, &fb);
	(void)venus_client_ctx_destroy(c, ctx_id);
	venus_client_disconnect(c);
	a->ok = all_ok;
	return NULL;
}

static void
test_end_to_end_multi_client_isolation(const char *guestd_path)
{
	char sock_path[96];
	snprintf(sock_path, sizeof(sock_path), "/tmp/renku-venus-mc-%d.sock",
		(int)getpid());
	unlink(sock_path);

	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		execl(guestd_path, guestd_path, "--loopback", sock_path,
			"--shm-mb", "16", (char *)NULL);
		_exit(127);
	}

	/* 1. Connect KMS_REALTIME master on Channel 0 */
	struct venus_client *kms = NULL;
	int rc = -1;
	for (int tries = 0; tries < 100; tries++) {
		rc = venus_client_connect_ex(sock_path, "kms-master",
			VENUS_CHAN_CLASS_KMS_REALTIME, &kms);
		if (rc == 0)
			break;
		usleep(20000);
	}
	assert(rc == 0 && kms != NULL);
	assert(venus_client_channel_id(kms) == 0);
	assert((venus_client_channel_flags(kms) & VENUS_CHAN_FLAG_KMS) != 0);
	assert((venus_client_info(kms)->server_features & VENUS_FEAT_MULTI_CLIENT) != 0);

	/* 2. Concurrent stress: 8 isolated 3D clients + KMS running simultaneously */
	pthread_t th[8];
	struct mc_worker_arg args[8];
	for (uint32_t i = 0; i < 8; i++) {
		args[i].sock_path = sock_path;
		args[i].worker_id = i + 1U;
		args[i].ok = false;
		assert(pthread_create(&th[i], NULL, mc_3d_worker, &args[i]) == 0);
	}

	/* Interleave KMS config & ping while all 8 3D clients are active */
	for (int k = 0; k < 10; k++) {
		struct venus_rsp_kms_get_config cfg;
		assert(venus_client_kms_get_config(kms, &cfg) == 0);
		assert(venus_client_ping(kms, 2000) == 0);
	}

	for (uint32_t i = 0; i < 8; i++) {
		pthread_join(th[i], NULL);
		assert(args[i].ok);
	}

	/* 3. Privilege escalation & cross-client resource spoofing rejection */
	struct venus_client *client_a = NULL;
	struct venus_client *client_b = NULL;
	assert(venus_client_connect(sock_path, "client-a", &client_a) == 0);
	assert(venus_client_connect(sock_path, "client-b", &client_b) == 0);
	assert(venus_client_channel_id(client_a) != venus_client_channel_id(client_b));
	assert(venus_client_channel_id(client_a) > 0 && venus_client_channel_id(client_b) > 0);

	/* Normal client MUST be denied KMS mutations & power state */
	struct venus_cmd_kms_set_mode smode;
	memset(&smode, 0, sizeof(smode));
	smode.width = 1280;
	smode.height = 720;
	assert(venus_client_kms_set_mode(client_a, &smode) == VENUS_ERR_PERM);

	struct venus_cmd_kms_set_cursor scur;
	memset(&scur, 0, sizeof(scur));
	assert(venus_client_kms_set_cursor(client_a, &scur) == VENUS_ERR_PERM);

	struct venus_cmd_kms_present_frame kpf;
	struct venus_rsp_kms_present_frame kpr;
	memset(&kpf, 0, sizeof(kpf));
	memset(&kpr, 0, sizeof(kpr));
	assert(venus_client_kms_present_frame(client_a, &kpf, &kpr) == VENUS_ERR_PERM);

	struct venus_rsp_power_state pwr;
	assert(venus_client_power_state(client_a, VENUS_POWER_CMD_QUERY, &pwr)
		== VENUS_ERR_PERM);

	/* Client A creates ctx_id=1 & blob_id=1; Client B tries to spoof/destroy them */
	uint32_t ctx_a = 0;
	struct venus_blob blob_a;
	assert(venus_client_ctx_create(client_a, VENUS_CAPSET_ID_VENUS, "ctx-a", &ctx_a) == 0);
	assert(venus_client_blob_create(client_a, ctx_a, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 8192, &blob_a) == 0);

	/* Client B has NOT created ctx_a or blob_a -> all cross-client attempts rejected */
	assert(venus_client_ctx_destroy(client_b, ctx_a) == VENUS_ERR_PERM);
	struct venus_blob spoof_blob = blob_a;
	assert(venus_client_blob_destroy(client_b, ctx_a, &spoof_blob) == VENUS_ERR_PERM);
	struct venus_blob b_try;
	assert(venus_client_blob_create(client_b, ctx_a, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 4096, &b_try) == VENUS_ERR_PERM);

	/* Client A's context & blob are completely unharmed */
	assert(venus_client_blob_destroy(client_a, ctx_a, &blob_a) == 0);
	assert(venus_client_ctx_destroy(client_a, ctx_a) == 0);
	venus_client_disconnect(client_a);
	venus_client_disconnect(client_b);

	/* 4. Abrupt SIGKILL crash cleanup & full channel reclamation */
	for (int k = 0; k < 4; k++) {
		pid_t victim = fork();
		assert(victim >= 0);
		if (victim == 0) {
			struct venus_client *vc = NULL;
			if (venus_client_connect(sock_path, "crash-victim", &vc) != 0)
				_exit(1);
			uint32_t vctx = 0;
			struct venus_blob vblob;
			if (venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "vctx", &vctx) != 0)
				_exit(2);
			if (venus_client_blob_create(vc, vctx, VENUS_BLOB_MEM_GUEST,
			    VENUS_BLOB_FLAG_MAPPABLE, 0, 16384, &vblob) != 0)
				_exit(3);
			/* Stay alive with active context/blob until SIGKILLed! */
			for (;;)
				pause();
		}
		usleep(40000);
		kill(victim, SIGKILL);
		int vst = 0;
		assert(waitpid(victim, &vst, 0) == victim);
	}
	usleep(50000);

	/* Verify KMS still responsive and all 15 client slots are cleanly available */
	assert(venus_client_ping(kms, 2000) == 0);
	struct venus_client *pool[VENUS_MAX_CLIENT_CHANNELS];
	for (uint32_t i = 0; i < VENUS_MAX_CLIENT_CHANNELS; i++) {
		assert(venus_client_connect(sock_path, "pool-check", &pool[i]) == 0);
		assert(venus_client_ping(pool[i], 2000) == 0);
	}
	/* 16th normal client must cleanly fail with VENUS_ERR_NOSPC (bounded table) */
	struct venus_client *overflow = NULL;
	assert(venus_client_connect(sock_path, "overflow", &overflow) == VENUS_ERR_NOSPC);
	assert(overflow == NULL);

	for (uint32_t i = 0; i < VENUS_MAX_CLIENT_CHANNELS; i++)
		venus_client_disconnect(pool[i]);
	venus_client_disconnect(kms);

	kill(pid, SIGTERM);
	int wstatus = 0;
	waitpid(pid, &wstatus, 0);
	unlink(sock_path);

	printf("  [PASS] test_end_to_end_multi_client_isolation (KMS + 8x3D + spoofing + 4xSIGKILL + 15-slot pool)\n");
}


int
main(int argc, char **argv)
{
	const char *guestd_path = NULL;
	int i;
	for (i = 1; i + 1 < argc; i++) {
		if (strcmp(argv[i], "--guestd") == 0)
			guestd_path = argv[i + 1];
	}

	printf("Running Reverse Venus Milestone 1 test suite...\n");
	test_shm_header_and_validation();
	test_ring_basic_and_wraparound();
	test_ring_spsc_multithread_stress();
	test_arena_allocator();
	test_uart16550();
	test_pci_and_venus_device();
	test_pci_broker_multi_client();
	test_linux_boot_loader();

	if (guestd_path != NULL) {
		test_end_to_end_guestd(guestd_path);
		test_end_to_end_multi_client_isolation(guestd_path);
	}

	printf("All Reverse Venus Milestone 1 tests PASSED!\n");
	return 0;
}
