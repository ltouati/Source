/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "pci_aspm_logic.h"

#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

#define RUN_TEST(fn) \
	do { \
		sTests++; \
		fn(); \
	} while (0)


static uint16_t
make_pcie_caps(uint8_t portType)
{
	return (uint16_t)((portType & 0x0Fu) << 4);
}


static uint32_t
make_lnkcap(uint8_t aspmSupport, uint8_t l1ExitLat, bool clkpm)
{
	uint32_t val = ((uint32_t)(aspmSupport & 0x3u) << 10)
		| ((uint32_t)(l1ExitLat & 0x7u) << 15);
	if (clkpm)
		val |= PCIE_LNKCAP_CLKPM_BIT;
	return val;
}


static uint32_t
make_devcap(uint8_t l1AcceptLat, bool rber = true)
{
	uint32_t val = (uint32_t)(l1AcceptLat & 0x7u) << 9;
	if (rber)
		val |= PCIE_DEVCAP_RBER_BIT;
	return val;
}


static void
test_aspm_l1_and_clkpm_enabled()
{
	pci_aspm_link_plan plan;
	// Root Port (4) + Endpoint (0), CCC=1 on both, exit lat 4 <= accept lat 6, CLKPM=1
	CHECK(pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L0S_BIT | PCIE_ASPM_L1_BIT, 3, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(6),
		make_lnkcap(PCIE_ASPM_L1_BIT, 4, true),
		0x0040,
		&plan));
	CHECK(plan.enable_l1);
	CHECK(plan.enable_clkpm);
	CHECK(plan.parent_lnkctl == 0x0042);
	CHECK(plan.child_lnkctl == 0x0142);

	// L0s preserved only when both ends support L0s; stripped otherwise
	CHECK(pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L0S_BIT | PCIE_ASPM_L1_BIT, 2, false),
		0x0041,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L0S_BIT | PCIE_ASPM_L1_BIT, 2, false),
		0x0041,
		&plan));
	CHECK(plan.preserve_l0s);
	CHECK(plan.parent_lnkctl == 0x0043);
	CHECK(plan.child_lnkctl == 0x0043);

	CHECK(pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L0S_BIT | PCIE_ASPM_L1_BIT, 2, false),
		0x0041,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L1_BIT, 2, false),
		0x0041,
		&plan));
	CHECK(!plan.preserve_l0s);
	CHECK(plan.parent_lnkctl == 0x0042);
	CHECK(plan.child_lnkctl == 0x0042);
}


static void
test_aspm_l1_latency_rejected_clkpm_still_allowed()
{
	pci_aspm_link_plan plan;
	// Parent exit latency 6 > endpoint acceptable latency 2 -> L1 rejected, CLKPM still enabled
	CHECK(pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 6, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(2),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, true),
		0x0040,
		&plan));
	CHECK(!plan.enable_l1);
	CHECK(plan.enable_clkpm);
	CHECK(plan.parent_lnkctl == 0x0040);
	CHECK(plan.child_lnkctl == 0x0140);

	// L1Exit == 7 vs AcceptLat == 6 rejected, AcceptLat == 7 (no limit) accepted
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 7, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(6),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		&plan));
	CHECK(pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 7, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		&plan));
	CHECK(plan.enable_l1);
}


static void
test_aspm_rejections_and_invalid_reads()
{
	pci_aspm_link_plan plan;

	// Missing Common Clock Configuration -> L1 skipped
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0000,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		&plan));

	// Switch ports excluded in single-hop policy
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_DOWNSTREAM),
		make_lnkcap(PCIE_ASPM_L1_BIT, 5, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_UPSTREAM),
		0,
		make_lnkcap(PCIE_ASPM_L1_BIT, 5, false),
		0x0040,
		&plan));

	// Root Complex Integrated Endpoint (9) -> no link
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		make_pcie_caps(0x9),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		&plan));

	// All-1s invalid config reads rejected
	CHECK(!pci_aspm_compute_link(
		0xFFFFu, 0xFFFFFFFFu, 0xFFFFu,
		0xFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFu,
		&plan));

	// Pre-PCIe 1.1 endpoint (missing RBER bit 15 in DEVCAP) -> L1 skipped
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7, false),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		&plan));

	// Known no-ASPM quirk list (SK hynix PC300 NVMe)
	CHECK(pci_aspm_device_has_quirk(0x1c5cu, 0x1285u));
	CHECK(!pci_aspm_device_has_quirk(0x8086u, 0x8c10u));

	// NULL plan
	CHECK(!pci_aspm_compute_link(
		make_pcie_caps(PCIE_PORT_ROOT),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		make_pcie_caps(PCIE_PORT_ENDPOINT),
		make_devcap(7),
		make_lnkcap(PCIE_ASPM_L1_BIT, 1, false),
		0x0040,
		NULL));
}


int
main()
{
	RUN_TEST(test_aspm_l1_and_clkpm_enabled);
	RUN_TEST(test_aspm_l1_latency_rejected_clkpm_still_allowed);
	RUN_TEST(test_aspm_rejections_and_invalid_reads);

	printf("PciAspmTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
