/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _GPU_MICROVM_LINUX_BOOT_H_
#define _GPU_MICROVM_LINUX_BOOT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard guest physical memory layout for 64-bit direct Linux boot */
#define MICROVM_GDT_GPA			0x00001000ULL
#define MICROVM_PML4_GPA		0x00002000ULL
#define MICROVM_PDPT_GPA		0x00003000ULL
#define MICROVM_PD_GPA			0x00004000ULL	/* 4 pages: 0..4 GiB */
#define MICROVM_BOOT_PARAMS_GPA		0x00010000ULL
#define MICROVM_CMDLINE_GPA		0x00020000ULL
#define MICROVM_BOOT_STACK_GPA		0x00090000ULL
#define MICROVM_ACPI_RSDP_GPA		0x000E0000ULL
#define MICROVM_ACPI_XSDT_GPA		0x000E0100ULL
#define MICROVM_ACPI_MADT_GPA		0x000E0200ULL
#define MICROVM_ACPI_FADT_GPA		0x000E0400ULL
#define MICROVM_ACPI_DSDT_GPA		0x000E0600ULL
#define MICROVM_ACPI_EXTRA_GPA		0x000E1000ULL	/* 108 KiB extra ACPI tables */
#define MICROVM_IGD_OPREGION_GPA	0x000FC000ULL	/* 8 KiB Intel IGD OpRegion */
#define MICROVM_IGD_OPREGION_SIZE	0x00002000U
#define MICROVM_IGD_OPREGION_SIG	"IntelGraphicsMem"
#define MICROVM_KERNEL_GPA		0x00100000ULL

#define MICROVM_GDT_CODE64_SEL		0x0008U
#define MICROVM_GDT_DATA64_SEL		0x0010U

#define MICROVM_MMIO_HOLE_START		0xC0000000ULL

struct linux_boot_info {
	uint64_t entry_rip;		/* 64-bit startup_64 entry GPA */
	uint64_t boot_params_gpa;	/* Passed in RSI */
	uint64_t pml4_gpa;		/* Passed in CR3 */
	uint64_t gdt_gpa;		/* Flat 64-bit GDT */
	uint16_t gdt_limit;
	uint64_t stack_rsp;
	uint64_t initrd_gpa;
	uint64_t initrd_size;
	uint16_t boot_protocol_version;
	uint64_t acpi_extra_cursor_gpa;	/* Next free GPA in extra ACPI region */
};

/*
 * Build 64-bit identity page tables (2 MiB hugepages covering 0..4 GiB),
 * flat 64-bit GDT, checksummed ACPI RSDP/XSDT/MADT/FADT tables, and load
 * a Linux x86_64 bzImage + optional initrd + cmdline into guest_ram.
 */
int linux_boot_prepare(uint8_t *guest_ram, uint64_t ram_size,
	uint32_t num_vcpus,
	const uint8_t *bzimage, size_t bzimage_size,
	const uint8_t *initrd, size_t initrd_size,
	const char *cmdline,
	struct linux_boot_info *out_info);

/*
 * Patch Entry 0's PCI bus/device/function in an AMD ACPI VFCT table
 * (GOP VBIOS image header at VBIOSImageOffset) and recompute its ACPI
 * checksum so Linux amdgpu binds the forwarded VBIOS to the guest GPU BDF.
 */
int linux_boot_patch_vfct_bdf(uint8_t *vfct, size_t len,
	uint8_t guest_bus, uint8_t guest_dev, uint8_t guest_func);

/*
 * Inject an additional ACPI SDT table (such as VFCT for AMD iGPU VBIOS)
 * into guest_ram and append its GPA to the XSDT with updated checksums.
 */
int linux_boot_add_acpi_table(uint8_t *guest_ram, uint64_t ram_size,
	struct linux_boot_info *info,
	const uint8_t *table, size_t table_size);

/*
 * Validate and install an Intel IGD ACPI OpRegion (signed "IntelGraphicsMem",
 * up to MICROVM_IGD_OPREGION_SIZE bytes) at MICROVM_IGD_OPREGION_GPA inside
 * the reserved E820 BIOS region so guest i915 can read VBT/panel config via
 * PCI config offset 0xFC (ASLS).
 */
int linux_boot_install_igd_opregion(uint8_t *guest_ram, uint64_t ram_size,
	const uint8_t *opregion, size_t opregion_size);

uint8_t acpi_checksum(const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* _GPU_MICROVM_LINUX_BOOT_H_ */
