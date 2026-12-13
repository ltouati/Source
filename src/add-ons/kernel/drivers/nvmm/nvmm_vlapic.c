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

/*
 * Helper to find the highest priority pending interrupt.
 * Returns 0 if none.
 */
static uint8_t
nvmm_vlapic_find_highest_irr(struct nvmm_vlapic *vlapic)
{
	int i, j;
	uint32_t val;

	/* 
	 * Search IRR registers from highest vector (255) down to 16.
	 * IRR is at offset 0x200 to 0x270 (8 registers of 32 bits).
	 * Register 7 covers vectors 224-255.
	 * Register 0 covers vectors 0-31.
	 */
	for (i = 7; i >= 0; i--) {
		val = *(uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16)]; // Each reg uses 16 bytes stride? No, 0x10 stride is common in APIC MMIO but registers are packed or 128-bit aligned?
		// Standard LAPIC registers are 16-byte aligned.
		// So IRR0 is at 0x200, IRR1 at 0x210, etc.
		if (val == 0) continue;

		// dprintf("NVMM: find_highest_irr: IRR[%d] = %08x\n", i, val);
		for (j = 31; j >= 0; j--) {
			if (val & (1 << j)) {
				return (i * 32) + j;
			}
		}
	}
	return 0;
}

static int32
nvmm_vlapic_timer_hook(struct timer *t)
{
	struct nvmm_vlapic *vlapic = (struct nvmm_vlapic *)((char *)t - offsetof(struct nvmm_vlapic, timer));
	uint32_t lvt = *(uint32_t *)&vlapic->regs[VLAPIC_LVT_TIMER];

	if (vlapic->vcpu == NULL)
		return B_HANDLED_INTERRUPT;

	if ((lvt & (1 << 16)) == 0) {
		// dprintf("NVMM: LAPIC Timer hook firing vector %u\n", lvt & 0xFF);
		nvmm_vlapic_set_irr(vlapic->vcpu, lvt & 0xFF);
	}
	return B_HANDLED_INTERRUPT;
}

static void
nvmm_vlapic_timer_start(struct nvmm_vlapic *vlapic)
{
	uint32_t tmict = vlapic->tmict;
	uint32_t lvt = *(uint32_t *)&vlapic->regs[VLAPIC_LVT_TIMER];
	uint32_t tdcr = *(uint32_t *)&vlapic->regs[VLAPIC_TDCR];
	uint32_t divisor;

	cancel_timer(&vlapic->timer);

	if (tmict == 0) {
		return;
	}

	/* TDCR: Bits 0, 1, 3 determine divisor. */
	switch ((tdcr & 0x3) | ((tdcr & 0x8) >> 1)) {
	case 0: divisor = 2; break;
	case 1: divisor = 4; break;
	case 2: divisor = 8; break;
	case 3: divisor = 16; break;
	case 4: divisor = 32; break;
	case 5: divisor = 64; break;
	case 6: divisor = 128; break;
	case 7: divisor = 1; break;
	default: divisor = 1; break;
	}

	/* 
	 * Period calculation:
	 * We use a 1GHz base frequency for the APIC timer.
	 * period = (tmict * divisor) / 1GHz
	 */
	uint64_t period_ns = (uint64_t)tmict * divisor;
	bigtime_t period_us = period_ns / 1000;
	if (period_us == 0) period_us = 1;

	vlapic->count_load_time = system_time();

	uint32_t mode = (lvt >> 17) & 0x3;

	if (mode == 1) { /* Periodic */
		add_timer(&vlapic->timer, nvmm_vlapic_timer_hook, period_us, B_PERIODIC_TIMER);
	} else if (mode == 2) { /* TSC Deadline - not handled yet, fallback to one-shot or ignore */
		/* TSC Deadline requires special handling, typically via MSR. */
	} else { /* One-shot or reserved */
		add_timer(&vlapic->timer, nvmm_vlapic_timer_hook, period_us, B_ONE_SHOT_RELATIVE_TIMER);
	}
}

void
nvmm_vlapic_interrupt_accepted(struct nvmm_vlapic *vlapic, uint8_t vector)
{
	int i = vector / 32;
	int j = vector % 32;
	uint32_t *irr_reg = (uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16)];

	/* Clear Bit in IRR */
	*irr_reg &= ~(1 << j);

	/* Set Bit in ISR */
	// dprintf("NVMM: Interrupt %u accepted. IRR[%d]: %08x -> %08x\n", 
	// 	vector, i, old_irr, *irr_reg);
	
	vlapic->isr[i] |= (1 << j);
	uint32_t *isr_reg = (uint32_t *)&vlapic->regs[VLAPIC_ISR_BASE + (i * 16)];
	*isr_reg |= (1 << j);
}

void
nvmm_vlapic_set_irr(struct nvmm_cpu *vcpu, uint8_t vector)
{
	struct nvmm_vlapic *vlapic = vcpu->vlapic;
	int i = vector / 32;
	int j = vector % 32;
	uint32_t *irr_reg = (uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16)];

	// dprintf("NVMM: Setting IRR %u (vcpu %d)\n", vector, vcpu->cpuid);
	*irr_reg |= (1 << j);
	nvmm_vcpu_kick(vcpu);
}

void
nvmm_vlapic_sync_interrupts(struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic = vcpu->vlapic;
	uint8_t irr_vec;

	if (vlapic == NULL || !vlapic->present)
		return;

	/* If something is already pending in the comm page, don't overwrite it. */
	if (vcpu->comm->event_commit || vcpu->comm->event.type != 0)
		return;

	irr_vec = nvmm_vlapic_find_highest_irr(vlapic);
	if (irr_vec != 0) {
		/* 
		 * Staging for injection. We do NOT clear the IRR bit here.
		 * It will be cleared (and moved to ISR) in nvmm_vlapic_interrupt_accepted
		 * once we are sure the guest has taken it.
		 */

		/* Move to comm page — the backend will inject on next VMRUN. */
		// dprintf("NVMM: Staging vLAPIC interrupt %u for vCPU %d\n", irr_vec, vcpu->cpuid);
		vcpu->comm->event.type = NVMM_VCPU_EVENT_INTR;
		vcpu->comm->event.vector = irr_vec;
		vcpu->comm->event.u.excp.error = 0;
		vcpu->comm->event_commit = true;
		return;
	}

	/* 
	 * No vLAPIC interrupt. Check for legacy ExtINT via PIC.
	 * Use irq_pending (sticky latch) rather than the transient output field
	 * to avoid the race where output goes 1->0 between set_irq and this sync.
	 * Legacy interrupts are delivered via LINT0 (Offset 0x350) in ExtINT mode.
	 */
	struct nvmm_machine *mach = vcpu->mach;
	if (mach->vpic && mach->vpic->irq_pending) {
		uint32_t lint0 = *(uint32_t *)&vlapic->regs[VLAPIC_LVT_LINT0];
		bool masked = (lint0 & (1 << 16)) != 0;
		uint8_t delmode = (lint0 >> 8) & 0x7;

		if (!masked && delmode == 7 /* ExtINT */) {
			int vector = nvmm_vpic_get_intr(mach);
			if (vector >= 0) {
				// dprintf("NVMM: Injecting PIC ExtINT vector %d (LINT0=0x%x)\n",
				// 	vector, lint0);
				vcpu->comm->event.type = NVMM_VCPU_EVENT_INTR;
				vcpu->comm->event.vector = (uint8_t)vector;
				vcpu->comm->event.u.excp.error = 0;
				vcpu->comm->event_commit = true;
			}
		} else {
			/* 
			 * PIC has a pending interrupt but LINT0 is not configured
			 * for ExtINT. Log once per second to aid debugging.
			 */
			static uint64_t last_warn = 0;
			if (system_time() - last_warn > 1000000) {

				last_warn = system_time();
			}
		}
	}
}

int
nvmm_vlapic_handle_mmio(struct nvmm_cpu *vcpu, gpaddr_t gpa, bool is_write,
    void *data, size_t size)
{
	struct nvmm_vlapic *vlapic = vcpu->vlapic;
	uint64_t offset = gpa - VLAPIC_BASE;
	uint32_t val;
	uint32_t *reg;

	if (vlapic == NULL || !vlapic->present)
		return -1;

	/* 
	 * MMIO accesses to LAPIC are generally 32-bit aligned and 32-bit wide.
	 */
	if (size != 4 || (offset & 3) != 0) {
		return EINVAL; 
	}

	val = *(uint32_t *)data;

	// In a complete implementation, we'd map offset to specific logic.
	// We operate directly on the regs array for simplicity where applicable.
	reg = (uint32_t *)&vlapic->regs[offset];

	switch (offset) {
	case VLAPIC_ID:
	case VLAPIC_VER:
		if (is_write) {
			// Read-only
			/* In systems, writing to ID might be ignored or cause error */
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_TPR:
		if (is_write) {
			*reg = val & 0xFF;
			// TODO: Update CR8 (Long Mode) or PPR
		} else {
			*(uint32_t *)data = *reg & 0xFF;
		}
		break;

	case VLAPIC_EOI:
		if (is_write) {
			/*
			 * Clear highest priority bit in ISR.
			 */
			int i, j;
			for (i = 7; i >= 0; i--) {
				if (vlapic->isr[i] != 0) {
					j = fls(vlapic->isr[i]) - 1;
					vlapic->isr[i] &= ~(1 << j);
					
					uint32_t *isr_reg = (uint32_t *)&vlapic->regs[VLAPIC_ISR_BASE + (i * 16)];
					*isr_reg &= ~(1 << j);

					uint8_t vector = (i * 32) + j;
					nvmm_vioapic_eoi(vcpu->mach, vector);
					break;
				}
			}
		}
		break;
	
	case VLAPIC_SVR:
	case VLAPIC_ESR:
		if (is_write) {
			*reg = val;
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_ICRL:
		if (is_write) {
			*reg = val;
			uint32_t icrh = *(uint32_t *)&vlapic->regs[VLAPIC_ICRH];
			uint8_t vector = val & 0xFF;
			uint8_t delivery_mode = (val >> 8) & 0x7;
			uint8_t dest_mode = (val >> 11) & 0x1;
			uint8_t shorthand = (val >> 18) & 0x3;
			uint8_t dest = (icrh >> 24) & 0xFF;

			/* Fast path for IPIs used in SMP sync */
			if (delivery_mode == 0 || delivery_mode == 1) { /* Fixed or Lowest Priority */
				nvmm_cpuid_t i;
				for (i = 0; i < NVMM_MAX_VCPUS; i++) {
					struct nvmm_cpu *target;
					bool match = false;
					bool is_self = (i == vcpu->cpuid);

					if (is_self) {
						target = vcpu;
					} else {
						if (nvmm_vcpu_get(vcpu->mach, i, &target) != 0)
							continue;
					}

					if (shorthand == 0) {
						/* No shorthand, use dest */
						if (dest_mode == 0) { /* Physical */
							if (target->cpuid == dest)
								match = true;
						} else { /* Logical (Flat model assumption) */
							if (dest & (1 << (target->cpuid & 0x7)))
								match = true;
							if (dest == 0xFF)
								match = true;
						}
					} else if (shorthand == 1) {
						/* Self */
						if (is_self)
							match = true;
					} else if (shorthand == 2) {
						/* All including self */
						match = true;
					} else if (shorthand == 3) {
						/* All excluding self */
						if (!is_self)
							match = true;
					}

					if (match) {
						if (delivery_mode == 0 || delivery_mode == 1) {
							nvmm_vlapic_set_irr(target, vector);
						} else if (delivery_mode == 5) { /* INIT */

							/* TODO: Implement full INIT state. For now just reset RIP etc. */
							// This requires backend assistance.
						} else if (delivery_mode == 6) { /* SIPI */


							struct nvmm_x64_state *state = &target->comm->state;
							memset(state, 0, sizeof(*state));
							
							state->segs[NVMM_X64_SEG_CS].selector = (uint16_t)vector << 8;
							state->segs[NVMM_X64_SEG_CS].base = (uint64_t)vector << 12;
							state->segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
							state->segs[NVMM_X64_SEG_CS].attrib.p = 1;
							state->segs[NVMM_X64_SEG_CS].attrib.s = 1;
							state->segs[NVMM_X64_SEG_CS].attrib.type = 0xB;

							for (int k = 0; k < NVMM_X64_NSEG; k++) {
								if (k == NVMM_X64_SEG_CS || k == NVMM_X64_SEG_GDT || k == NVMM_X64_SEG_IDT)
									continue;
								state->segs[k].selector = 0;
								state->segs[k].base = 0;
								state->segs[k].limit = 0xFFFF;
								state->segs[k].attrib.p = 1;
								state->segs[k].attrib.s = 1;
								state->segs[k].attrib.type = 0x3;
							}
							
							state->gprs[NVMM_X64_GPR_RIP] = 0;
							state->gprs[NVMM_X64_GPR_RFLAGS] = 0x2;
							state->crs[NVMM_X64_CR_CR0] = 0x60000010;

							target->comm->state_wanted = NVMM_X64_STATE_ALL;
							target->comm->state_cached = 0;
							nvmm_impl->vcpu_setstate(target);

							nvmm_vcpu_kick(target);
						}
					}

					if (!is_self)
						nvmm_vcpu_put(target);
				}
			}
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_ICRH:
	case VLAPIC_LVT_LINT0:
	case VLAPIC_LVT_LINT1:
	case VLAPIC_LVT_ERROR:
		if (is_write) {
			*reg = val;
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_LVT_TIMER:
	case VLAPIC_TDCR:
		if (is_write) {
			*reg = val;

			nvmm_vlapic_timer_start(vlapic);
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_TMICT:
		if (is_write) {
			*reg = val;
			vlapic->tmict = val;

			nvmm_vlapic_timer_start(vlapic);
		} else {
			*(uint32_t *)data = *reg;
		}
		break;

	case VLAPIC_TMCCT:
		if (is_write) {
			/* Read-only */
		} else {
			if (vlapic->tmict == 0) {
				*(uint32_t *)data = 0;
			} else {
				/* Calculate remaining ticks */
				bigtime_t now = system_time();
				bigtime_t elapsed = now - vlapic->count_load_time;
				uint32_t lvt = *(uint32_t *)&vlapic->regs[VLAPIC_LVT_TIMER];
				uint32_t mode = (lvt >> 17) & 0x3;
				
				uint32_t tdcr = *(uint32_t *)&vlapic->regs[VLAPIC_TDCR];
				uint32_t divisor;
				switch ((tdcr & 0x3) | ((tdcr & 0x8) >> 1)) {
				case 0: divisor = 2; break;
				case 1: divisor = 4; break;
				case 2: divisor = 8; break;
				case 3: divisor = 16; break;
				case 4: divisor = 32; break;
				case 5: divisor = 64; break;
				case 6: divisor = 128; break;
				case 7: divisor = 1; break;
				default: divisor = 1; break;
				}

				uint64_t total_ticks = (uint64_t)vlapic->tmict * divisor;
				uint64_t elapsed_ticks = (elapsed * 1000) ; /* 1GHz assumption */

				if (mode == 1) { /* Periodic */
					uint64_t rem = total_ticks - (elapsed_ticks % total_ticks);
					*(uint32_t *)data = (uint32_t)(rem / divisor);
				} else {
					if (elapsed_ticks >= total_ticks) {
						*(uint32_t *)data = 0;
					} else {
						*(uint32_t *)data = (uint32_t)((total_ticks - elapsed_ticks) / divisor);
					}
				}
			}
		}
		break;
		
	default:
		// Fallback for registers we don't treat specially but support storage of
		if (offset < PAGE_SIZE) {
			if (is_write) {
				*reg = val;
			} else {
				*(uint32_t *)data = *reg;
			}
		} else {
			return -1;
		}
	}

	return 0;
}

int
nvmm_vlapic_ioctl(struct nvmm_cpu *vcpu, unsigned long cmd, void *data)
{
	struct nvmm_ioc_lapic_ctrl *args = data;
	struct nvmm_vlapic *vlapic = vcpu->vlapic;

	if (cmd != NVMM_IOC_LAPIC_CTRL)
		return EINVAL;

	if (vlapic == NULL || !vlapic->present)
		return EINVAL;

	/* 
	 * Allow direct R/W to registers.
	 */
	uint64_t offset = args->reg;
	
	if (offset >= PAGE_SIZE || (offset & 3) != 0)
		return EINVAL;

	uint32_t *reg = (uint32_t *)&vlapic->regs[offset];

	if (args->write) {
		/*
		 * If we just write to memory, the handle_mmio logic isn't triggered.
		 * We construct a fake MMIO call to ensure side effects (like EOI) are respected.
		 */
		
		uint32_t val = (uint32_t)args->val;
		nvmm_vlapic_handle_mmio(vcpu, VLAPIC_BASE + offset, true, &val, 4);
	} else {
		/* Read */
		args->val = *reg;
	}

	return 0;
}
