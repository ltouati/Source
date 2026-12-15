/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure architectural state-machine logic for NVMM in-kernel IRQCHIP
 * components and VMX/SVM interrupt delivery checks.
 *
 * This header has zero kernel dependencies so it can be compiled and
 * tested directly on the host with sanitizers enabled.
 */

#ifndef _NVMM_IRQCHIP_LOGIC_H_
#define _NVMM_IRQCHIP_LOGIC_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * vIOAPIC pure logic
 * ========================================================================= */

#define NVMM_VIOAPIC_RTE_VECTOR_MASK	0x00000000000000FFULL
#define NVMM_VIOAPIC_RTE_DELMODE_SHIFT	8
#define NVMM_VIOAPIC_RTE_DELMODE_MASK	0x0000000000000700ULL
#define NVMM_VIOAPIC_RTE_DESTMODE	(1ULL << 11)
#define NVMM_VIOAPIC_RTE_DELIVS		(1ULL << 12)
#define NVMM_VIOAPIC_RTE_POLARITY	(1ULL << 13)
#define NVMM_VIOAPIC_RTE_REMOTE_IRR	(1ULL << 14)
#define NVMM_VIOAPIC_RTE_TRIGMODE	(1ULL << 15)
#define NVMM_VIOAPIC_RTE_MASK		(1ULL << 16)
#define NVMM_VIOAPIC_RTE_DEST_SHIFT	56

static inline bool
nvmm_vioapic_dest_matches(uint8_t dest, uint8_t dest_mode, uint32_t apic_id)
{
	if (dest_mode == 0) {
		/* Physical destination mode (0xFF = broadcast) */
		return (dest == 0xFFU) || (apic_id == (uint32_t)dest);
	}

	/* Logical flat destination mode (0xFF = broadcast) */
	if (dest == 0xFFU)
		return true;
	if (apic_id >= 8U)
		return false;
	return ((uint32_t)dest & (1U << apic_id)) != 0;
}

static inline bool
nvmm_vioapic_rte_delmode_supported(uint64_t rte)
{
	uint64_t delmode = (rte & NVMM_VIOAPIC_RTE_DELMODE_MASK)
	    >> NVMM_VIOAPIC_RTE_DELMODE_SHIFT;
	/* Only Fixed (0) and Lowest Priority (1) deliver vectors via IRR/EOI */
	return delmode == 0ULL || delmode == 1ULL;
}

static inline uint64_t
nvmm_vioapic_rte_write_lo(uint64_t old_rte, uint32_t new_lo,
    bool pin_asserted, bool *should_inject)
{
	const uint64_t ro_mask = NVMM_VIOAPIC_RTE_DELIVS |
	    NVMM_VIOAPIC_RTE_REMOTE_IRR;
	uint64_t rte = (old_rte & 0xFFFFFFFF00000000ULL) |
	    ((uint64_t)new_lo & ~ro_mask) | (old_rte & ro_mask);

	if ((rte & NVMM_VIOAPIC_RTE_TRIGMODE) == 0) {
		/* Edge-triggered pins never hold Remote-IRR */
		rte &= ~NVMM_VIOAPIC_RTE_REMOTE_IRR;
	}

	bool inject = false;
	if ((rte & NVMM_VIOAPIC_RTE_TRIGMODE) != 0 &&
	    (rte & NVMM_VIOAPIC_RTE_MASK) == 0 &&
	    (rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) == 0 &&
	    nvmm_vioapic_rte_delmode_supported(rte) &&
	    pin_asserted) {
		uint8_t vec = (uint8_t)(rte & NVMM_VIOAPIC_RTE_VECTOR_MASK);
		if (vec >= 16U) {
			rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
			inject = true;
		}
	}

	if (should_inject != NULL)
		*should_inject = inject;
	return rte;
}

static inline bool
nvmm_vioapic_set_irq_eval(uint64_t *rte, uint32_t *irr_mask,
    uint8_t pin, bool level_high)
{
	if (pin >= 32U)
		return false;

	uint32_t bit = 1U << pin;
	bool prev_high = (*irr_mask & bit) != 0;

	if (level_high)
		*irr_mask |= bit;
	else
		*irr_mask &= ~bit;

	if (!level_high)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_MASK) != 0)
		return false;

	if (!nvmm_vioapic_rte_delmode_supported(*rte))
		return false;

	uint8_t vec = (uint8_t)(*rte & NVMM_VIOAPIC_RTE_VECTOR_MASK);
	if (vec < 16U)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_TRIGMODE) != 0) {
		/* Level-triggered: inject once until EOI clears Remote-IRR */
		if ((*rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0)
			return false;
		*rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
		return true;
	}

	/* Edge-triggered: inject only on 0 -> 1 rising edge */
	return !prev_high;
}

static inline bool
nvmm_vioapic_eoi_eval(uint64_t *rte, uint32_t irr_mask,
    uint8_t pin, uint8_t vector)
{
	if (pin >= 32U)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_TRIGMODE) == 0)
		return false;
	if ((uint8_t)(*rte & NVMM_VIOAPIC_RTE_VECTOR_MASK) != vector)
		return false;
	if ((*rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) == 0)
		return false;

	*rte &= ~NVMM_VIOAPIC_RTE_REMOTE_IRR;

	if ((irr_mask & (1U << pin)) != 0 &&
	    (*rte & NVMM_VIOAPIC_RTE_MASK) == 0 &&
	    vector >= 16U) {
		*rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
		return true;
	}

	return false;
}

/* =========================================================================
 * vLAPIC & MSI pure logic
 * ========================================================================= */

#define NVMM_VLAPIC_REG_ID		0x0020U
#define NVMM_VLAPIC_REG_VER		0x0030U
#define NVMM_VLAPIC_REG_DFR		0x00E0U
#define NVMM_VLAPIC_REG_SVR		0x00F0U
#define NVMM_VLAPIC_REG_LVT_TIMER	0x0320U
#define NVMM_VLAPIC_REG_LVT_THERM	0x0330U
#define NVMM_VLAPIC_REG_LVT_PERF	0x0340U
#define NVMM_VLAPIC_REG_LVT_LINT0	0x0350U
#define NVMM_VLAPIC_REG_LVT_LINT1	0x0360U
#define NVMM_VLAPIC_REG_LVT_ERROR	0x0370U

#define NVMM_VLAPIC_VER_RESET		0x00050014U
#define NVMM_VLAPIC_DFR_RESET		0xFFFFFFFFU
#define NVMM_VLAPIC_SVR_RESET		0x000000FFU
#define NVMM_VLAPIC_LVT_MASKED		(1U << 16)

static inline void
nvmm_vlapic_init_regs(uint8_t regs[4096], uint32_t cpuid)
{
	uint32_t id = (cpuid & 0xFFU) << 24;
	uint32_t ver = NVMM_VLAPIC_VER_RESET;
	uint32_t dfr = NVMM_VLAPIC_DFR_RESET;
	uint32_t svr = NVMM_VLAPIC_SVR_RESET;
	uint32_t masked = NVMM_VLAPIC_LVT_MASKED;

	memcpy(&regs[NVMM_VLAPIC_REG_ID], &id, sizeof(id));
	memcpy(&regs[NVMM_VLAPIC_REG_VER], &ver, sizeof(ver));
	memcpy(&regs[NVMM_VLAPIC_REG_DFR], &dfr, sizeof(dfr));
	memcpy(&regs[NVMM_VLAPIC_REG_SVR], &svr, sizeof(svr));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_TIMER], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_THERM], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_PERF], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_LINT0], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_LINT1], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_ERROR], &masked, sizeof(masked));
}

#define NVMM_MSI_ADDR_PREFIX_MASK	0xFFFFFFFFFFF00000ULL
#define NVMM_MSI_ADDR_PREFIX_VAL	0x00000000FEE00000ULL

struct nvmm_msi_decoded {
	uint8_t dest_id;
	uint8_t dest_mode;
	uint8_t vector;
	uint8_t delivery_mode;
};

/*
 * Validate and decode an x86 MSI message (addr, data).
 * Returns true if the address matches the x86 LAPIC MSI window (0xFEE00000)
 * and the message is a deliverable Fixed (0) or Lowest Priority (1) interrupt
 * with vector >= 16.
 *
 * Sets *bad_addr = true when the MSI address prefix is invalid.
 */
static inline bool
nvmm_msi_decode(uint64_t addr, uint32_t data,
    struct nvmm_msi_decoded *out, bool *bad_addr)
{
	if (bad_addr != NULL)
		*bad_addr = false;

	if ((addr & NVMM_MSI_ADDR_PREFIX_MASK) != NVMM_MSI_ADDR_PREFIX_VAL) {
		if (bad_addr != NULL)
			*bad_addr = true;
		return false;
	}

	uint8_t dest_id = (uint8_t)((addr >> 12) & 0xFFU);
	uint8_t dest_mode = (uint8_t)((addr >> 2) & 0x1U);
	uint8_t vector = (uint8_t)(data & 0xFFU);
	uint8_t delivery_mode = (uint8_t)((data >> 8) & 0x7U);

	if (out != NULL) {
		out->dest_id = dest_id;
		out->dest_mode = dest_mode;
		out->vector = vector;
		out->delivery_mode = delivery_mode;
	}

	if (delivery_mode != 0U && delivery_mode != 1U)
		return false;

	if (vector < 16U)
		return false;

	return true;
}

static inline uint32_t
nvmm_vlapic_tdcr_divisor(uint32_t tdcr)
{
	uint32_t code = ((tdcr & 0x8U) >> 1) | (tdcr & 0x3U);
	return (code == 7U) ? 1U : (2U << code);
}

static inline uint8_t
nvmm_vlapic_find_highest_vector(const uint32_t words[8], bool skip_below_16)
{
	for (int i = 7; i >= 0; i--) {
		uint32_t word = words[i];
		if (word == 0)
			continue;
		for (int j = 31; j >= 0; j--) {
			if ((word & (1U << (unsigned int)j)) != 0) {
				uint8_t vec = (uint8_t)((unsigned int)i * 32U +
				    (unsigned int)j);
				if (skip_below_16 && vec < 16U)
					return 0;
				return vec;
			}
		}
	}
	return 0;
}

static inline uint32_t
nvmm_vlapic_tmcct_remaining(uint32_t tmict, uint32_t divisor,
    bool periodic, uint64_t elapsed_us)
{
	if (tmict == 0)
		return 0;

	uint64_t div = (divisor == 0U) ? 1U : (uint64_t)divisor;
	uint64_t q = elapsed_us / div;
	uint64_t r = elapsed_us % div;

	if (!periodic) {
		/* 1 GHz virtual bus clock -> 1000 ticks per microsecond */
		if (q > ((uint64_t)tmict / 1000ULL) + 1ULL)
			return 0;
		uint64_t ticks = q * 1000ULL + (r * 1000ULL) / div;
		if (ticks >= (uint64_t)tmict)
			return 0;
		return (uint32_t)((uint64_t)tmict - ticks);
	}

	/*
	 * Overflow-free periodic modulo:
	 * ticks = q * 1000 + (r * 1000) / div
	 * Both terms are reduced modulo tmict (<= UINT32_MAX).
	 */
	uint64_t rem_q = ((q % tmict) * (1000ULL % tmict)) % tmict;
	uint64_t rem_r = ((r * 1000ULL) / div) % tmict;
	uint64_t mod_ticks = (rem_q + rem_r) % tmict;
	return (uint32_t)((uint64_t)tmict - mod_ticks);
}

/* =========================================================================
 * VMX / SVM interrupt delivery & HLT wakeup pure logic
 * ========================================================================= */

static inline bool
nvmm_vmx_can_deliver_deferred_irq(bool evt_pending, bool intr_deferred,
    bool can_inject_ext_int)
{
	return !evt_pending && intr_deferred && can_inject_ext_int;
}

static inline bool
nvmm_vmx_should_accept_vlapic_irq(bool intr_pending, bool intr_from_vlapic,
    bool idt_vectoring_valid)
{
	return intr_pending && intr_from_vlapic && !idt_vectoring_valid;
}

/*
 * Determine whether a guest HLT exit should immediately resume the in-kernel
 * run loop to deliver a pending interrupt instead of parking in userland.
 */
static inline bool
nvmm_hlt_should_resume(bool rflags_if, bool pending_deferred_or_virq,
    bool vlapic_irr_pending)
{
	return rflags_if && (pending_deferred_or_virq || vlapic_irr_pending);
}

#endif /* _NVMM_IRQCHIP_LOGIC_H_ */
