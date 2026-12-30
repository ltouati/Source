/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_vtd_dmar.h"

static void
test_vtd_caps_and_fault_decode(void)
{
	/* Realistic Intel Skylake+/Alder Lake VT-d CAP & ECAP */
	uint64_t cap = (2ULL << 0)	/* ND = 256 domains */
		| (1ULL << 4)		/* RWBF = 1 */
		| (0x06ULL << 8)	/* SAGAW: 39-bit + 48-bit */
		| (47ULL << 16)		/* MGAW = 48 bits */
		| (0x22ULL << 24)	/* FRO = 0x220 */
		| (1ULL << 40);		/* NFR = 2 regs */
	uint64_t ecap = (0ULL << 0)	/* C = 0 (non-coherent -> clflush needed) */
		| (1ULL << 1)		/* QI = 1 */
		| (1ULL << 6)		/* PT = 1 (pass-through supported) */
		| (1ULL << 7)		/* SC = 1 (snoop control) */
		| (0x10ULL << 8);	/* IRO = 0x100 */

	struct vtd_caps caps;
	vtd_decode_caps(cap, ecap, &caps);
	assert(caps.max_domains == 256);
	assert(caps.rwbf);
	assert(caps.levels == 4);
	assert(caps.aw_code == VTD_CTX_AW_48BIT);
	assert(caps.mgaw == 48);
	assert(caps.fro_offset == 0x220);
	assert(caps.nfr == 2);
	assert(!caps.coherent);
	assert(caps.passthrough);
	assert(caps.snoop_control);
	assert(caps.iro_offset == 0x100);

	/* C4: Register window bounds validation */
	size_t reg_size = 0;
	assert(vtd_caps_required_reg_size(&caps, &reg_size));
	assert(reg_size == 4096);

	/* Extended FRO beyond 4 KiB requires multi-page mapping */
	struct vtd_caps big_caps = caps;
	big_caps.fro_offset = 0x1000;
	big_caps.nfr = 16;
	assert(vtd_caps_required_reg_size(&big_caps, &reg_size));
	assert(reg_size == 8192);

	/* Reject IRO/FRO overlapping core fixed regs (<0x40) or dead all-1s MMIO */
	struct vtd_caps bad_caps = caps;
	bad_caps.iro_offset = 0x020;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	bad_caps = caps;
	bad_caps.fro_offset = 0x030;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	/* QEMU intel-iommu uses IRO=0xA0 (valid!) */
	struct vtd_caps qemu_caps = caps;
	qemu_caps.iro_offset = 0x0A0;
	assert(vtd_caps_required_reg_size(&qemu_caps, &reg_size));
	assert(reg_size == 4096);
	bad_caps = caps;
	bad_caps.levels = 0;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));

	/* 39-bit-only hardware selects 3-level SLPT */
	uint64_t cap39 = (1ULL << 9); /* SAGAW bit 1 only */
	vtd_decode_caps(cap39, 1ULL, &caps);
	assert(caps.levels == 3);
	assert(caps.aw_code == VTD_CTX_AW_39BIT);
	assert(caps.coherent);
	assert(vtd_caps_supports_level(&caps, 3));
	assert(!vtd_caps_supports_level(&caps, 4));
	assert(!vtd_caps_supports_level(&caps, 2));

	uint64_t cap48 = (1ULL << 10); /* 48-bit-only is not 39-bit support. */
	vtd_decode_caps(cap48, 1ULL, &caps);
	assert(vtd_caps_supports_level(&caps, 4));
	assert(!vtd_caps_supports_level(&caps, 3));
	/* Units with disjoint SAGAW support cannot share one VM domain. */
	assert(vtd_level_from_sagaw((uint8_t)((cap39 & cap48) >> 8)) == 0);

	/* FRCD fault record decoding */
	uint64_t frcd_lo = 0x0000000123456000ULL;
	uint64_t frcd_hi = (1ULL << 63) | (1ULL << 62) | (0x06ULL << 32)
		| vtd_make_bdf(1, 0, 0);
	struct vtd_fault_info fi;
	vtd_decode_frcd(frcd_lo, frcd_hi, &fi);
	assert(fi.valid);
	assert(fi.is_read);
	assert(fi.reason == 0x06);
	assert(fi.source_id == 0x0100);
	assert(fi.fault_addr == 0x0000000123456000ULL);

	printf("  [PASS] test_vtd_caps_and_fault_decode\n");
}


/* -------------------------------------------------------------------------- */
/* 2. ACPI DMAR Table Parser (Multi-DRHD + RMRR + Corruption Rejection)       */
/* -------------------------------------------------------------------------- */

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)(v & 0xFFFFFFFFULL));
	put32(p + 4, (uint32_t)(v >> 32));
}

static void
test_vtd_dmar_parser(void)
{
	uint8_t dmar[256];
	memset(dmar, 0, sizeof(dmar));

	/* Header (48 bytes) */
	memcpy(dmar, "DMAR", 4);
	dmar[36] = 38; /* HAW = 39 bits */
	dmar[37] = 1;  /* INTR_REMAP */

	size_t off = 48;

	/* DRHD 0: Dedicated Intel iGPU VT-d unit (00:02.0) */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 24); /* 16 + 8 byte endpoint scope */
	dmar[off + 4] = 0;         /* Not INCLUDE_PCI_ALL */
	put16(dmar + off + 6, 0);  /* Segment 0 */
	put64(dmar + off + 8, 0xFED90000ULL);
	dmar[off + 16 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 16 + 1] = 8;
	dmar[off + 16 + 5] = 0; /* bus 0 */
	dmar[off + 16 + 6] = 2; /* dev 2 */
	dmar[off + 16 + 7] = 0; /* func 0 */
	off += 24;

	/* DRHD 1: Main INCLUDE_PCI_ALL VT-d unit */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 16);
	dmar[off + 4] = VTD_DRHD_INCLUDE_ALL;
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0xFED91000ULL);
	off += 16;

	/* RMRR 0: iGPU stolen memory region */
	put16(dmar + off + 0, VTD_DMAR_TYPE_RMRR);
	put16(dmar + off + 2, 32);
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0x7B000000ULL);
	put64(dmar + off + 16, 0x7EFFFFFFULL);
	dmar[off + 24 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 24 + 1] = 8;
	dmar[off + 24 + 5] = 0;
	dmar[off + 24 + 6] = 2;
	dmar[off + 24 + 7] = 0;
	off += 32;

	put32(dmar + 4, (uint32_t)off);
	dmar[9] = (uint8_t)(0U - vtd_acpi_sum(dmar, off));

	struct vtd_dmar_info info;
	assert(vtd_parse_dmar(dmar, off, &info) == 0);
	assert(info.host_addr_width == 39);
	assert(info.drhd_count == 2);
	assert(info.rmrr_count == 1);
	assert(info.drhds[0].reg_base == 0xFED90000ULL);
	assert(info.drhds[1].reg_base == 0xFED91000ULL);
	assert(info.rmrrs[0].base_addr == 0x7B000000ULL);

	/* Explicit scope routes iGPU 00:02.0 -> DRHD 0; dGPU 01:00.0 -> DRHD 1 */
	assert(vtd_find_drhd_for_device(&info, 0, 0, 2, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 0) == 1);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 1) == 1);
	assert(vtd_find_drhd_for_device(&info, 1, 0, 0, 0) == -1);

	/* Dedicated single-endpoint DRHD detection for Intel IGD without ECAP.PT */
	assert(vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 2, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 3, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[1], 0, 1, 0, 0));

	/* H2: RMRR detection identifies iGPU 00:02.0 but not dGPU 01:00.0 */
	assert(vtd_device_has_rmrr(&info, 0, 0, 2, 0));
	assert(!vtd_device_has_rmrr(&info, 0, 1, 0, 0));

	/* Bad checksum & truncated table rejected */
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off, &info) < 0);
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off - 4, &info) < 0);

	/* M4: Inverted RMRR (limit < base) rejected */
	uint8_t bad_rmrr[256];
	memcpy(bad_rmrr, dmar, off);
	put64(bad_rmrr + 48 + 24 + 16 + 8, 0x80000000ULL);
	put64(bad_rmrr + 48 + 24 + 16 + 16, 0x70000000ULL);
	bad_rmrr[9] = 0;
	bad_rmrr[9] = (uint8_t)(0U - vtd_acpi_sum(bad_rmrr, off));
	assert(vtd_parse_dmar(bad_rmrr, off, &info) < 0);

	/* M4: Multi-hop scope (slen=10, path_hops=2) must NOT match root-bus endpoint */
	uint8_t multihop[128];
	memset(multihop, 0, sizeof(multihop));
	memcpy(multihop, "DMAR", 4);
	multihop[36] = 38;
	size_t moff = 48;
	put16(multihop + moff + 0, VTD_DMAR_TYPE_DRHD);
	put16(multihop + moff + 2, 26); /* 16 + 10 byte 2-hop scope */
	multihop[moff + 4] = 0;
	put16(multihop + moff + 6, 0);
	put64(multihop + moff + 8, 0xFED90000ULL);
	multihop[moff + 16 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	multihop[moff + 16 + 1] = 10; /* 2 hops */
	multihop[moff + 16 + 5] = 0;
	multihop[moff + 16 + 6] = 1;  /* root port dev 1 */
	multihop[moff + 16 + 7] = 0;
	multihop[moff + 16 + 8] = 0;  /* downstream endpoint */
	multihop[moff + 16 + 9] = 0;
	moff += 26;
	put32(multihop + 4, (uint32_t)moff);
	multihop[9] = (uint8_t)(0U - vtd_acpi_sum(multihop, moff));
	assert(vtd_parse_dmar(multihop, moff, &info) == 0);
	assert(info.drhds[0].scope_count == 1);
	assert(info.drhds[0].scopes[0].path_hops == 2);
	assert(vtd_find_drhd_for_device(&info, 0, 0, 1, 0) == -1);

	printf("  [PASS] test_vtd_dmar_parser\n");
}


/* -------------------------------------------------------------------------- */
/* 3. Root / Context Entries & 4-Level / 3-Level SLPT Engine                  */
/* -------------------------------------------------------------------------- */


int
main(void)
{
	puts("Running Intel VT-d DMAR/capability logic unit tests...");
	test_vtd_caps_and_fault_decode();
	test_vtd_dmar_parser();
	puts("ALL VT-D DMAR UNIT TESTS PASSED!");
	return 0;
}
