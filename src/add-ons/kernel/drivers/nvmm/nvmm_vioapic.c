/*
 * Copyright (c) 2022 The Haiku Project
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 */

#ifndef __HAIKU__
#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/systm.h>
#endif

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_irqchip.h"
#include "nvmm_ioctl.h"



static void
nvmm_vioapic_inject(struct nvmm_machine *mach, uint64_t rte)
{
	struct nvmm_cpu *vcpu;
	uint8_t vector = __SHIFTOUT(rte, VIOAPIC_RTE_VECTOR);
	uint8_t dest = __SHIFTOUT(rte, VIOAPIC_RTE_DEST);
	uint8_t dest_mode = __SHIFTOUT(rte, VIOAPIC_RTE_DESTMODE);
	int i;

	/*
	 * Simple single-CPU / lowest-ID targeting for now.
	 * TODO: Implement full logical/physical destination logic.
	 */
	for (i = 0; i < NVMM_MAX_VCPUS; i++) {
		bool match = false;

		if (nvmm_vcpu_get(mach, i, &vcpu) != 0)
			continue;

		/*
		 * Check destination. 
		 */
		if (dest_mode == 0) {
			/* Physical Mode: dest is APIC ID (assume CPU ID) */
			if (vcpu->cpuid == dest)
				match = true;
		} else {
			/* Logical Mode: dest is bitmask (Flat Model assumption) */
			if (dest & (1 << (vcpu->cpuid & 0x7))) // Only 8 CPUs in flat model usually
				match = true;
            // Fallback for >8 CPUs or Cluster model? 
            // For now, Haiku/Linux on small VMs use Flat.
            // Also handle raw dest if it matches?
            if (dest == 0xFF) match = true; // Broadcast
		}

		if (match) {
			/*
			 * nvmm_vcpu_get() has already locked the VCPU.
			 */
			nvmm_vlapic_set_irr(vcpu, vector);
			
			nvmm_vcpu_put(vcpu); /* Unlocks VCPU */
			break; 
		}

		nvmm_vcpu_put(vcpu);
	}
}

static void
nvmm_vioapic_write(struct nvmm_machine *mach, struct nvmm_vioapic *vioapic, uint32_t val)
{
	uint32_t reg = vioapic->ioregsel;
	uint64_t *rte;
	int idx;

	if (reg == VIOAPIC_REG_ID) {
		/* ID modification not supported in this stub */
	} else if (reg >= VIOAPIC_REG_RTE_BASE && 
	           reg < VIOAPIC_REG_RTE_BASE + (VIOAPIC_RTE_CNT * 2)) {
		idx = (reg - VIOAPIC_REG_RTE_BASE) / 2;
		rte = &vioapic->rtes[idx];

		if (reg & 1) {
			// Upper 32 bits
			*rte &= 0xFFFFFFFFULL;
			*rte |= ((uint64_t)val << 32);
			// dprintf("NVMM: VIOAPIC write RTE[%d] upper: %08x -> %016lx\n", idx, val, *rte);
		} else {
			// Lower 32 bits, preserve upper AND Remote IRR bit
			uint64_t remote_irr = (*rte & VIOAPIC_RTE_REMOTE_IRR);
			uint32_t upper = (*rte >> 32);
			*rte = ((uint64_t)val & ~VIOAPIC_RTE_REMOTE_IRR) | ((uint64_t)upper << 32) | remote_irr;
			// dprintf("NVMM: VIOAPIC write RTE[%d] lower: %08x -> %016lx\n", idx, val, *rte);
		}
	}
}

static uint32_t
nvmm_vioapic_read(struct nvmm_vioapic *vioapic)
{
	uint32_t reg = vioapic->ioregsel;
	int idx;

	if (reg == VIOAPIC_REG_ID) {
		return 0x00000000; // ID 0
	} else if (reg == VIOAPIC_REG_VER) {
		return 0x00170020; // Version 0x20, Max RTE 23 (0x17)
	} else if (reg == VIOAPIC_REG_ARB) {
		return 0;
	} else if (reg >= VIOAPIC_REG_RTE_BASE && 
	           reg < VIOAPIC_REG_RTE_BASE + (VIOAPIC_RTE_CNT * 2)) {
		idx = (reg - VIOAPIC_REG_RTE_BASE) / 2;
		if (reg & 1) {
			return (uint32_t)(vioapic->rtes[idx] >> 32);
		} else {
			return (uint32_t)vioapic->rtes[idx];
		}
	}

	return 0;
}

int
nvmm_vioapic_handle_mmio(struct nvmm_machine *mach, gpaddr_t gpa, bool is_write,
    void *data, size_t size)
{
	struct nvmm_vioapic *vioapic = mach->vioapic;
	uint64_t offset = gpa - VIOAPIC_BASE;
	uint32_t val;

	if (vioapic == NULL || !vioapic->present)
		return -1;

	if (size != 4 || (offset & 3) != 0)
		return EINVAL;

	val = *(uint32_t *)data;

	os_mtx_lock(&vioapic->lock);

	switch (offset) {
	case VIOAPIC_IOREGSEL:
		if (is_write) {
			vioapic->ioregsel = val;
		} else {
			*(uint32_t *)data = vioapic->ioregsel;
		}
		break;

	case VIOAPIC_IOWIN:
		if (is_write) {
			nvmm_vioapic_write(mach, vioapic, val);
		} else {
			*(uint32_t *)data = nvmm_vioapic_read(vioapic);
		}
		break;
	
	default:
		os_mtx_unlock(&vioapic->lock);
		return -1;
	}

	os_mtx_unlock(&vioapic->lock);
	return 0;
}

int
nvmm_vioapic_ioctl(struct nvmm_machine *mach, unsigned long cmd, void *data)
{
	struct nvmm_ioc_ioapic_ctrl *args = data;
	struct nvmm_vioapic *vioapic = mach->vioapic;

	if (cmd != NVMM_IOC_IOAPIC_CTRL)
		return EINVAL;

	if (vioapic == NULL || !vioapic->present)
		return EINVAL;

	os_mtx_lock(&vioapic->lock);

	if (args->write) {
		// Temporarily save current regsel
		uint32_t old_regsel = vioapic->ioregsel;
		
		vioapic->ioregsel = args->reg;
		nvmm_vioapic_write(mach, vioapic, (uint32_t)args->val);
		
		vioapic->ioregsel = old_regsel;
	} else {
		uint32_t old_regsel = vioapic->ioregsel;
		
		vioapic->ioregsel = args->reg;
		args->val = nvmm_vioapic_read(vioapic);
		
		vioapic->ioregsel = old_regsel;
	}

	os_mtx_unlock(&vioapic->lock);
	return 0;
}

int
nvmm_vioapic_set_irq(struct nvmm_machine *mach, int irq, bool level)
{
	struct nvmm_vioapic *vioapic = mach->vioapic;
	uint64_t rte;

	if (vioapic == NULL || !vioapic->present)
		return -1;

	if (irq < 0 || irq >= VIOAPIC_RTE_CNT)
		return -1;

	os_mtx_lock(&vioapic->lock);
	
	rte = vioapic->rtes[irq];
	
	/*
	 * If masked, ignore.
	 */
	if (rte & VIOAPIC_RTE_MASK) {
		// dprintf("NVMM: VIOAPIC irq %d masked\n", irq);
		os_mtx_unlock(&vioapic->lock);
		return 0;
	}

	/*
	 * If level-triggered and Remote IRR is set, the interrupt is already
	 * pending in the guest and not yet EOI'd. Avoid re-injection.
	 */
	if ((rte & VIOAPIC_RTE_TRIGMODE) && (rte & VIOAPIC_RTE_REMOTE_IRR)) {
		// dprintf("NVMM: VIOAPIC irq %d level suppressed (Remote IRR set)\n", irq);
		os_mtx_unlock(&vioapic->lock);
		return 0;
	}

	/*
	 * For now, we inject on level assert (used for PIT Edge logic in VMM userspace).
	 */
	if (level) {
		// dprintf("NVMM: VIOAPIC irq %d assert (rte=%016lx)\n", irq, rte);
		
		if (rte & VIOAPIC_RTE_TRIGMODE) {
			/* Set Remote IRR for level interrupts */
			vioapic->rtes[irq] |= VIOAPIC_RTE_REMOTE_IRR;
		}

		os_mtx_unlock(&vioapic->lock);
		nvmm_vioapic_inject(mach, rte);
		return 0;
	}

	os_mtx_unlock(&vioapic->lock);

	return 0;
}

void
nvmm_vioapic_eoi(struct nvmm_machine *mach, uint8_t vector)
{
	struct nvmm_vioapic *vioapic = mach->vioapic;
	int i;

	if (vioapic == NULL || !vioapic->present)
		return;

	os_mtx_lock(&vioapic->lock);

	for (i = 0; i < VIOAPIC_RTE_CNT; i++) {
		uint64_t *rte = &vioapic->rtes[i];

		if ((__SHIFTOUT(*rte, VIOAPIC_RTE_VECTOR) == vector) &&
		    (*rte & VIOAPIC_RTE_TRIGMODE)) {
			/* Clear Remote IRR */
			*rte &= ~VIOAPIC_RTE_REMOTE_IRR;
			// dprintf("NVMM: VIOAPIC EOI vector %u, cleared Remote IRR for IRQ %d\n", vector, i);
		}
	}

	os_mtx_unlock(&vioapic->lock);
}
