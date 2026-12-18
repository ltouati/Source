/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "linux_boot.h"
#include <graphics/venus/venus_protocol.h>

#include <stdio.h>
#include <string.h>

/* Linux x86 boot_params offsets (Documentation/arch/x86/boot.rst) */
#define BP_OFF_ACPI_RSDP_ADDR		0x070U
#define BP_OFF_E820_ENTRIES		0x1E8U
#define BP_OFF_SETUP_SECTS		0x1F1U
#define BP_OFF_HEADER_MAGIC		0x202U
#define BP_OFF_VERSION			0x206U
#define BP_OFF_TYPE_OF_LOADER		0x210U
#define BP_OFF_LOADFLAGS		0x211U
#define BP_OFF_CODE32_START		0x214U
#define BP_OFF_RAMDISK_IMAGE		0x218U
#define BP_OFF_RAMDISK_SIZE		0x21CU
#define BP_OFF_HEAP_END_PTR		0x224U
#define BP_OFF_CMD_LINE_PTR		0x228U
#define BP_OFF_E820_TABLE		0x2D0U

#define LINUX_HDRS_MAGIC		0x53726448U	/* "HdrS" */
#define LINUX_LOADFLAG_LOADED_HIGH	0x01U
#define LINUX_LOADFLAG_CAN_USE_HEAP	0x80U

#define E820_RAM			1U
#define E820_RESERVED			2U

#define PTE_PRESENT			(1ULL << 0)
#define PTE_RW				(1ULL << 1)
#define PTE_PS_2M			(1ULL << 7)


static void
put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}


static void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}


static void
put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
	put_le32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFULL));
}


static uint16_t
get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}


static uint32_t
get_le32(const uint8_t *p)
{
	return (uint32_t)p[0]
		| ((uint32_t)p[1] << 8)
		| ((uint32_t)p[2] << 16)
		| ((uint32_t)p[3] << 24);
}


uint8_t
acpi_checksum(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint8_t sum = 0;
	size_t i;
	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + p[i]);
	return (uint8_t)(0U - sum);
}


static void
acpi_init_sdt_header(uint8_t *table, const char sig[4], uint32_t length,
	uint8_t revision)
{
	memset(table, 0, length);
	memcpy(table + 0, sig, 4);
	put_le32(table + 4, length);
	table[8] = revision;
	memcpy(table + 10, "RENKU ", 6);
	memcpy(table + 16, "MICROVM ", 8);
	put_le32(table + 24, 1);
	memcpy(table + 28, "RNKU", 4);
	put_le32(table + 32, 1);
}


static void
build_acpi_tables(uint8_t *ram, uint32_t num_vcpus)
{
	if (num_vcpus == 0)
		num_vcpus = 1;
	if (num_vcpus > 16)
		num_vcpus = 16;

	/* MADT ("APIC") */
	uint8_t *madt = ram + MICROVM_ACPI_MADT_GPA;
	uint32_t madt_off = 44; /* 36 SDT header + 8 MADT header */
	uint32_t i;

	uint32_t madt_len = 44 + (num_vcpus * 8U) + 12U + 10U;
	acpi_init_sdt_header(madt, "APIC", madt_len, 3);
	put_le32(madt + 36, 0xFEE00000U);	/* LAPIC address */
	put_le32(madt + 40, 0x00000001U);	/* PCAT_COMPAT */

	/* Processor Local APIC entries */
	for (i = 0; i < num_vcpus; i++) {
		madt[madt_off + 0] = 0;	/* Type 0: Local APIC */
		madt[madt_off + 1] = 8;
		madt[madt_off + 2] = (uint8_t)i;
		madt[madt_off + 3] = (uint8_t)i;
		put_le32(madt + madt_off + 4, 1U);	/* Enabled */
		madt_off += 8;
	}

	/* I/O APIC entry */
	madt[madt_off + 0] = 1;		/* Type 1: I/O APIC */
	madt[madt_off + 1] = 12;
	madt[madt_off + 2] = 0;		/* IOAPIC ID */
	madt[madt_off + 3] = 0;
	put_le32(madt + madt_off + 4, 0xFEC00000U);
	put_le32(madt + madt_off + 8, 0U);	/* GSI base */
	madt_off += 12;

	/* Interrupt Source Override: ISA IRQ 0 -> GSI 2 */
	madt[madt_off + 0] = 2;		/* Type 2: ISO */
	madt[madt_off + 1] = 10;
	madt[madt_off + 2] = 0;		/* Bus = ISA */
	madt[madt_off + 3] = 0;		/* Source IRQ 0 */
	put_le32(madt + madt_off + 4, 2U);	/* Global System Interrupt 2 */
	put_le16(madt + madt_off + 8, 0U);
	madt_off += 10;

	madt[9] = acpi_checksum(madt, madt_len);

	/* Minimal DSDT with \_SB.PCI0 (PNP0A03) root bridge + Bus/IO/Mem32/Mem64 _CRS */
	static const uint8_t kDsdtPci0Aml[] = {
		0x10, 0x42, 0x0A, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x4A, 0x09, 0x50,
		0x43, 0x49, 0x30, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0A,
		0x03, 0x08, 0x5F, 0x42, 0x42, 0x4E, 0x00, 0x08, 0x5F, 0x41, 0x44, 0x52,
		0x00, 0x08, 0x5F, 0x43, 0x52, 0x53, 0x11, 0x48, 0x07, 0x0A, 0x74, 0x88,
		0x0D, 0x00, 0x02, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00,
		0x00, 0x00, 0x01, 0x87, 0x17, 0x00, 0x01, 0x0C, 0x03, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x01, 0x00, 0x87, 0x17, 0x00, 0x00, 0x0C, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0xFF, 0xFF, 0xBF, 0xFE, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x3E, 0x8A, 0x2B, 0x00, 0x00, 0x0C,
		0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x0F, 0x00, 0x00, 0x00, 0x79, 0x00,
	};
	uint8_t *dsdt = ram + MICROVM_ACPI_DSDT_GPA;
	uint32_t dsdt_len = 36U + (uint32_t)sizeof(kDsdtPci0Aml);
	acpi_init_sdt_header(dsdt, "DSDT", dsdt_len, 2);
	memcpy(dsdt + 36U, kDsdtPci0Aml, sizeof(kDsdtPci0Aml));
	dsdt[9] = acpi_checksum(dsdt, dsdt_len);

	/* Minimal FADT ("FACP") pointing to our DSDT + ACPI PM1a/PM_TMR blocks */
	uint8_t *fadt = ram + MICROVM_ACPI_FADT_GPA;
	uint32_t fadt_len = 244;
	acpi_init_sdt_header(fadt, "FACP", fadt_len, 4);
	put_le32(fadt + 40, (uint32_t)MICROVM_ACPI_DSDT_GPA);
	put_le16(fadt + 46, 9U);		/* SCI_INT = IRQ 9 */
	put_le32(fadt + 56, 0x00000600U);	/* PM1a_EVT_BLK */
	put_le32(fadt + 64, 0x00000604U);	/* PM1a_CNT_BLK */
	put_le32(fadt + 76, 0x00000608U);	/* PM_TMR_BLK */
	fadt[88] = 4U;				/* PM1_EVT_LEN */
	fadt[89] = 2U;				/* PM1_CNT_LEN */
	fadt[91] = 4U;				/* PM_TMR_LEN */
	put_le32(fadt + 112, (1U << 0) | (1U << 2) | (1U << 4) | (1U << 5));
	put_le64(fadt + 140, MICROVM_ACPI_DSDT_GPA);
	fadt[9] = acpi_checksum(fadt, fadt_len);

	/* XSDT */
	uint8_t *xsdt = ram + MICROVM_ACPI_XSDT_GPA;
	uint32_t xsdt_len = 36 + 16;
	acpi_init_sdt_header(xsdt, "XSDT", xsdt_len, 1);
	put_le64(xsdt + 36, MICROVM_ACPI_MADT_GPA);
	put_le64(xsdt + 44, MICROVM_ACPI_FADT_GPA);
	xsdt[9] = acpi_checksum(xsdt, xsdt_len);

	/* RSDP v2 */
	uint8_t *rsdp = ram + MICROVM_ACPI_RSDP_GPA;
	memset(rsdp, 0, 36);
	memcpy(rsdp + 0, "RSD PTR ", 8);
	memcpy(rsdp + 9, "RENKU ", 6);
	rsdp[15] = 2;				/* Revision 2 */
	put_le32(rsdp + 20, 36);		/* Length */
	put_le64(rsdp + 24, MICROVM_ACPI_XSDT_GPA);
	rsdp[8] = acpi_checksum(rsdp, 20);
	rsdp[32] = acpi_checksum(rsdp, 36);
}


static void
build_identity_page_tables(uint8_t *ram)
{
	uint8_t *pml4 = ram + MICROVM_PML4_GPA;
	uint8_t *pdpt = ram + MICROVM_PDPT_GPA;
	uint32_t pd_idx, ent;

	memset(pml4, 0, 4096);
	memset(pdpt, 0, 4096);

	put_le64(pml4 + 0, MICROVM_PDPT_GPA | PTE_PRESENT | PTE_RW);

	/* Identity-map 0..4 GiB using 2 MiB hugepages (4 PD tables). */
	for (pd_idx = 0; pd_idx < 4; pd_idx++) {
		uint64_t pd_gpa = MICROVM_PD_GPA + (uint64_t)pd_idx * 4096ULL;
		uint8_t *pd = ram + pd_gpa;
		memset(pd, 0, 4096);
		put_le64(pdpt + pd_idx * 8U, pd_gpa | PTE_PRESENT | PTE_RW);

		for (ent = 0; ent < 512; ent++) {
			uint64_t phys = ((uint64_t)pd_idx << 30)
				+ ((uint64_t)ent << 21);
			put_le64(pd + ent * 8U,
				phys | PTE_PRESENT | PTE_RW | PTE_PS_2M);
		}
	}
}


static uint16_t
build_gdt(uint8_t *ram)
{
	uint8_t *gdt = ram + MICROVM_GDT_GPA;
	memset(gdt, 0, 64);

	/* Entry 0 (0x00): Null descriptor */
	put_le64(gdt + 0, 0ULL);
	/* Entry 1 (0x08): 64-bit code segment (L=1, P=1, S=1, RX) */
	put_le64(gdt + 8, 0x00AF9A000000FFFFULL);
	/* Entry 2 (0x10): 64-bit data segment (P=1, S=1, RW) */
	put_le64(gdt + 16, 0x00CF92000000FFFFULL);

	return (uint16_t)(3U * 8U - 1U);
}


static void
add_e820_entry(uint8_t *bp, uint8_t *count, uint64_t addr, uint64_t size,
	uint32_t type)
{
	uint8_t idx = *count;
	uint8_t *entry = bp + BP_OFF_E820_TABLE + (size_t)idx * 20U;
	put_le64(entry + 0, addr);
	put_le64(entry + 8, size);
	put_le32(entry + 16, type);
	*count = (uint8_t)(idx + 1U);
}


int
linux_boot_prepare(uint8_t *guest_ram, uint64_t ram_size,
	uint32_t num_vcpus,
	const uint8_t *bzimage, size_t bzimage_size,
	const uint8_t *initrd, size_t initrd_size,
	const char *cmdline,
	struct linux_boot_info *out_info)
{
	if (guest_ram == NULL || bzimage == NULL || out_info == NULL)
		return VENUS_ERR_INVALID;
	if (ram_size < 32ULL * 1024ULL * 1024ULL || ram_size > MICROVM_MMIO_HOLE_START)
		return VENUS_ERR_INVALID;
	if (bzimage_size < 1024U)
		return VENUS_ERR_INVALID;

	if (get_le32(bzimage + BP_OFF_HEADER_MAGIC) != LINUX_HDRS_MAGIC)
		return VENUS_ERR_NOEXEC;

	uint16_t proto_ver = get_le16(bzimage + BP_OFF_VERSION);
	if (proto_ver < 0x0208U)
		return VENUS_ERR_NOTSUP;

	uint8_t setup_sects = bzimage[BP_OFF_SETUP_SECTS];
	if (setup_sects == 0)
		setup_sects = 4;

	size_t kernel_file_off = ((size_t)setup_sects + 1U) * 512U;
	if (kernel_file_off >= bzimage_size)
		return VENUS_ERR_NOEXEC;
	size_t kernel_payload_size = bzimage_size - kernel_file_off;

	if (MICROVM_KERNEL_GPA + kernel_payload_size >= ram_size)
		return VENUS_ERR_NOMEM;

	/* Build GDT, 64-bit identity page tables, and ACPI tables. */
	uint16_t gdt_limit = build_gdt(guest_ram);
	build_identity_page_tables(guest_ram);
	build_acpi_tables(guest_ram, num_vcpus);

	/* Copy protected-mode kernel payload to 0x100000. */
	memcpy(guest_ram + MICROVM_KERNEL_GPA,
		bzimage + kernel_file_off, kernel_payload_size);

	/* Place optional initrd near the top of low guest RAM (below 896 MiB,
	 * 4 KiB aligned) so kernels with initrd_addr_max=0x37FFFFFF do not
	 * reserve memory above the ramdisk on >1 GiB microVMs. */
	uint64_t initrd_gpa = 0;
	if (initrd != NULL && initrd_size > 0) {
		if (initrd_size > UINT32_MAX)
			return VENUS_ERR_NOMEM;
		uint64_t aligned_sz = ((uint64_t)initrd_size + 4095ULL) & ~4095ULL;
		uint64_t initrd_top = ram_size;
		if (initrd_top > 0x38000000ULL)
			initrd_top = 0x38000000ULL;
		if (MICROVM_KERNEL_GPA + kernel_payload_size + aligned_sz + 0x100000ULL
		    > initrd_top)
			return VENUS_ERR_NOMEM;
		initrd_gpa = (initrd_top - aligned_sz) & ~4095ULL;
		if (initrd_gpa > UINT32_MAX)
			return VENUS_ERR_NOMEM;
		memcpy(guest_ram + initrd_gpa, initrd, initrd_size);
	}

	/* Write kernel command line. */
	uint8_t *cmd_dst = guest_ram + MICROVM_CMDLINE_GPA;
	memset(cmd_dst, 0, 4096);
	if (cmdline != NULL && cmdline[0] != '\0') {
		snprintf((char *)cmd_dst, 4096, "%s", cmdline);
	} else {
		snprintf((char *)cmd_dst, 4096,
			"console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 "
			"no-kvmclock nopv reboot=k panic=1 pci=conf1");
	}

	/* Populate boot_params zero-page at 0x10000. */
	uint8_t *bp = guest_ram + MICROVM_BOOT_PARAMS_GPA;
	memset(bp, 0, 4096);

	/* Copy bzImage setup_header [0x1F1 .. 0x290). */
	size_t hdr_copy_end = 0x290U;
	if (hdr_copy_end > bzimage_size)
		hdr_copy_end = bzimage_size;
	memcpy(bp + BP_OFF_SETUP_SECTS, bzimage + BP_OFF_SETUP_SECTS,
		hdr_copy_end - BP_OFF_SETUP_SECTS);

	bp[BP_OFF_TYPE_OF_LOADER] = 0xFFU;
	bp[BP_OFF_LOADFLAGS] |= LINUX_LOADFLAG_LOADED_HIGH
		| LINUX_LOADFLAG_CAN_USE_HEAP;
	put_le16(bp + BP_OFF_HEAP_END_PTR, 0xFE00U);
	put_le32(bp + BP_OFF_CMD_LINE_PTR, (uint32_t)MICROVM_CMDLINE_GPA);
	put_le32(bp + BP_OFF_CODE32_START, (uint32_t)MICROVM_KERNEL_GPA);
	put_le32(bp + BP_OFF_RAMDISK_IMAGE, (uint32_t)initrd_gpa);
	put_le32(bp + BP_OFF_RAMDISK_SIZE, (uint32_t)initrd_size);
	put_le64(bp + BP_OFF_ACPI_RSDP_ADDR, MICROVM_ACPI_RSDP_GPA);

	/* Populate E820 memory map. */
	uint8_t e820_count = 0;
	add_e820_entry(bp, &e820_count, 0x00000000ULL, 0x0009FC00ULL, E820_RAM);
	add_e820_entry(bp, &e820_count, 0x0009FC00ULL, 0x00060400ULL, E820_RESERVED);
	add_e820_entry(bp, &e820_count, 0x00100000ULL,
		ram_size - 0x00100000ULL, E820_RAM);
	bp[BP_OFF_E820_ENTRIES] = e820_count;

	memset(out_info, 0, sizeof(*out_info));
	out_info->entry_rip = MICROVM_KERNEL_GPA + 0x200ULL;
	out_info->boot_params_gpa = MICROVM_BOOT_PARAMS_GPA;
	out_info->pml4_gpa = MICROVM_PML4_GPA;
	out_info->gdt_gpa = MICROVM_GDT_GPA;
	out_info->gdt_limit = gdt_limit;
	out_info->stack_rsp = MICROVM_BOOT_STACK_GPA;
	out_info->initrd_gpa = initrd_gpa;
	out_info->initrd_size = initrd_size;
	out_info->boot_protocol_version = proto_ver;
	out_info->acpi_extra_cursor_gpa = MICROVM_ACPI_EXTRA_GPA;

	return 0;
}


int
linux_boot_patch_vfct_bdf(uint8_t *vfct, size_t len,
	uint8_t guest_bus, uint8_t guest_dev, uint8_t guest_func)
{
	if (vfct == NULL || len < 76U)
		return VENUS_ERR_INVALID;
	if (memcmp(vfct, "VFCT", 4) != 0)
		return VENUS_ERR_INVALID;

	uint32_t tbl_len = get_le32(vfct + 4);
	if (tbl_len < 76U || tbl_len > len)
		return VENUS_ERR_INVALID;

	/* ACPI VFCT header: VBIOSImageOffset sits at offset 52 (typically 0x4C) */
	uint32_t vbios_off = get_le32(vfct + 52);
	if (vbios_off < 56U || vbios_off > tbl_len || tbl_len - vbios_off < 28U)
		return VENUS_ERR_INVALID;

	/* Patch GOP_VBIOS_CONTENT / VFCT_IMAGE_HEADER (PCIBus, PCIDevice, PCIFunc) */
	put_le32(vfct + vbios_off + 0, (uint32_t)guest_bus);
	put_le32(vfct + vbios_off + 4, (uint32_t)guest_dev);
	put_le32(vfct + vbios_off + 8, (uint32_t)guest_func);

	/* Recompute ACPI table checksum byte at offset 9 */
	vfct[9] = 0;
	vfct[9] = acpi_checksum(vfct, tbl_len);
	return 0;
}


int
linux_boot_add_acpi_table(uint8_t *guest_ram, uint64_t ram_size,
	struct linux_boot_info *info,
	const uint8_t *table, size_t table_size)
{
	if (guest_ram == NULL || info == NULL || table == NULL || table_size < 36U)
		return VENUS_ERR_INVALID;
	if (ram_size < MICROVM_KERNEL_GPA)
		return VENUS_ERR_INVALID;

	uint32_t tbl_len = get_le32(table + 4);
	if (tbl_len < 36U || tbl_len > table_size)
		return VENUS_ERR_INVALID;

	uint64_t cursor = info->acpi_extra_cursor_gpa;
	if (cursor < MICROVM_ACPI_EXTRA_GPA)
		cursor = MICROVM_ACPI_EXTRA_GPA;
	uint64_t dst_gpa = (cursor + 15ULL) & ~15ULL;
	if (dst_gpa < cursor || dst_gpa > MICROVM_IGD_OPREGION_GPA ||
	    (uint64_t)tbl_len > MICROVM_IGD_OPREGION_GPA - dst_gpa)
		return VENUS_ERR_NOMEM;

	uint8_t *xsdt = guest_ram + MICROVM_ACPI_XSDT_GPA;
	if (memcmp(xsdt, "XSDT", 4) != 0)
		return VENUS_ERR_INVALID;
	uint32_t xsdt_len = get_le32(xsdt + 4);
	/* XSDT window is 0xE0100..0xE01FF (256 bytes max before MADT) */
	if (xsdt_len < 36U || xsdt_len + 8U > 256U)
		return VENUS_ERR_NOMEM;

	uint8_t *dst = guest_ram + dst_gpa;
	memcpy(dst, table, tbl_len);
	dst[9] = 0;
	dst[9] = acpi_checksum(dst, tbl_len);

	put_le64(xsdt + xsdt_len, dst_gpa);
	xsdt_len += 8U;
	put_le32(xsdt + 4, xsdt_len);
	xsdt[9] = 0;
	xsdt[9] = acpi_checksum(xsdt, xsdt_len);

	info->acpi_extra_cursor_gpa = dst_gpa + tbl_len;
	return 0;
}


int
linux_boot_install_igd_opregion(uint8_t *guest_ram, uint64_t ram_size,
	const uint8_t *opregion, size_t opregion_size)
{
	if (guest_ram == NULL || opregion == NULL)
		return VENUS_ERR_INVALID;
	if (ram_size < MICROVM_IGD_OPREGION_GPA + MICROVM_IGD_OPREGION_SIZE)
		return VENUS_ERR_NOMEM;
	if (opregion_size < 256U || opregion_size > MICROVM_IGD_OPREGION_SIZE)
		return VENUS_ERR_INVALID;
	if (memcmp(opregion, MICROVM_IGD_OPREGION_SIG, 16) != 0)
		return VENUS_ERR_INVALID;

	uint8_t *dst = guest_ram + MICROVM_IGD_OPREGION_GPA;
	memset(dst, 0, MICROVM_IGD_OPREGION_SIZE);
	memcpy(dst, opregion, opregion_size);
	return 0;
}
