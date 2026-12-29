/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "ahci_alpm_logic.h"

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


static void
test_alpm_full_support_and_devslp_gating()
{
	const uint32_t cap = AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT
		| AHCI_CAP_SSC_BIT;
	ahci_alpm_config cfg;

	// AHCI >= 1.3.1 with CAP2.SDS: DevSleep restricted, Partial & Slumber allowed
	CHECK(ahci_compute_alpm_config(cap, true, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(cfg.enable_alpe);
	CHECK(cfg.sctl_ipm_restrictions == AHCI_SCTL_IPM_NODEVSLP_BIT);

	// Pre-1.3.1 HBA (no DevSleep): must NOT set reserved NODEVSLP bit
	CHECK(ahci_compute_alpm_config(cap, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.sctl_ipm_restrictions == 0u);
}


static void
test_alpm_partial_slumber_hipm_dipm_combinations()
{
	ahci_alpm_config cfg;

	// PSC only + DIPM only (no HIPM)
	CHECK(ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, true,
		0, false, 0x0002, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);
	CHECK((cfg.sctl_ipm_restrictions & AHCI_SCTL_IPM_NOSLUM_BIT) != 0);
	CHECK((cfg.sctl_ipm_restrictions & AHCI_SCTL_IPM_NOPART_BIT) == 0);

	// SSC only (no PSC) + DIPM: DIPM enabled, ALPE disabled (requires PSC)
	CHECK(ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_SSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);
	CHECK(cfg.sctl_ipm_restrictions == AHCI_SCTL_IPM_NOPART_BIT);

	// HIPM only (no DIPM) with SALP + PSC: ALPE enabled
	CHECK(ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, 0x0000, &cfg));
	CHECK(cfg.supported);
	CHECK(!cfg.enable_dipm);
	CHECK(cfg.enable_alpe);

	// Missing SALP + HIPM + DIPM: DIPM still enabled, ALPE disabled
	CHECK(ahci_compute_alpm_config(AHCI_CAP_PSC_BIT | AHCI_CAP_SSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);
}


static void
test_alpm_rejections()
{
	const uint32_t fullCap = AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT
		| AHCI_CAP_SSC_BIT;
	ahci_alpm_config cfg;

	// ATAPI optical drive -> skip ALPM
	CHECK(!ahci_compute_alpm_config(fullCap, true, 0, true,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));

	// Hot-plug / external / cold-presence / mechanical-presence / port-multiplier
	const uint32_t excludedFlags[] = {
		AHCI_PORT_CMD_HPCP_BIT,
		AHCI_PORT_CMD_ESP_BIT,
		AHCI_PORT_CMD_CPD_BIT,
		AHCI_PORT_CMD_MPSP_BIT,
		AHCI_PORT_CMD_PMA_BIT
	};
	for (size_t i = 0; i < sizeof(excludedFlags) / sizeof(excludedFlags[0]);
			i++) {
		CHECK(!ahci_compute_alpm_config(fullCap, true, excludedFlags[i], false,
			AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));
	}

	// HBA has neither PSC nor SSC -> skip ALPM
	CHECK(!ahci_compute_alpm_config(AHCI_CAP_SALP_BIT, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, &cfg));

	// Invalid IDENTIFY words (0x0000 or 0xFFFF) -> skip ALPM
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false, 0x0000, 0x0000,
		&cfg));
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false, 0xFFFF, 0xFFFF,
		&cfg));

	// NULL output
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, NULL));
}


int
main()
{
	RUN_TEST(test_alpm_full_support_and_devslp_gating);
	RUN_TEST(test_alpm_partial_slumber_hipm_dipm_combinations);
	RUN_TEST(test_alpm_rejections);

	printf("AhciAlpmTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
