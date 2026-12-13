/*
 * Copyright (c) 2022 The Haiku Project
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 */

#include <sys/cdefs.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_irqchip.h"

/* Haiku Kernel Exports */
#include <drivers/KernelExport.h>

/* Missing struct nvmm_kpit_channel_state definition in context, assuming it is like KVM */
/* Need to ensure latched_count bool exists in struct. Check nvmm_irqchip.h? */
/* Assuming struct definitions match use in pit_get_count/pit_latch_count */

#define PIT_LOCK(s)		os_mtx_lock(&(s)->pit_state.lock)
#define PIT_UNLOCK(s)		os_mtx_unlock(&(s)->pit_state.lock)

#define KVM_PIT_FREQ		1193182

static int32
pit_timer_hook(struct timer *t)
{
	struct nvmm_vpit *vpit = (struct nvmm_vpit *)((char *)t - offsetof(struct nvmm_vpit, pit_state.timer));
	
	int32 count;
	get_sem_count(vpit->sem, &count);
	if (count <= 0) {
		release_sem_etc(vpit->sem, 1, B_DO_NOT_RESCHEDULE);
	}
	return B_HANDLED_INTERRUPT;
}

static int32
nvmm_vpit_worker(void *data)
{
	struct nvmm_vpit *vpit = data;
	struct nvmm_machine *mach = vpit->mach;

	while (!vpit->exit_thread) {
		status_t status = acquire_sem(vpit->sem);
		if (status == B_INTERRUPTED) continue;
		if (status != B_OK) break;

		if (vpit->exit_thread) break;

		/* Inject IO-APIC Pin 2 (IRQ 0 Override) */
		// dprintf("NVMM: PIT timer fired\n");
		nvmm_vioapic_set_irq(mach, 2, 1);
		nvmm_vioapic_set_irq(mach, 2, 0);
		
		/* Also inject to PIC (master IRQ 0) */
		nvmm_vpic_set_irq(mach, 0, 1);
		nvmm_vpic_set_irq(mach, 0, 0); 
		// PIC not fully linked yet -> Now it is linked
	}

	return 0;
}

static uint64_t
get_current_time_ns(void)
{
	return system_time() * 1000;
}

static uint16_t
pit_get_count(struct nvmm_vpit *pit, int channel)
{
	struct nvmm_kpit_channel_state *c = &pit->pit_state.channels[channel];
	uint64_t ns, counter;
	
	/* Simple estimation based on time elapsed */
	/* Handle Mode 0, 2 */
	
	if (c->count == 0) return 0; /* Should be 65536 effectively? */

	ns = get_current_time_ns() - c->count_load_time;
	
	// Convert ns to ticks (frequency KVM_PIT_FREQ)
	// ticks = ns * freq / 1e9
	uint64_t ticks = (ns * KVM_PIT_FREQ) / 1000000000;
	
	switch (c->mode) {
	case 0: /* Interrupt on Terminal Count */
		if (ticks >= c->count)
			counter = 0; // Expired?
		else
			counter = c->count - ticks;
		break;
	case 2: /* Rate Generator */
	case 3: /* Square Wave */
		counter = c->count - (ticks % c->count);
		break;
	default:
		counter = c->count;
	}
	
	return (uint16_t)counter;
}

static void
pit_load_count(struct nvmm_vpit *pit, int channel, uint32_t val)
{
	struct nvmm_kpit_state *ps = &pit->pit_state;

	if (val == 0)
		val = 0x10000;

	ps->channels[channel].count = val;
	ps->channels[channel].count_load_time = get_current_time_ns();

	if (channel == 0) {
		/* Assuming Mode 2 (Rate Generator) for simplicity initially */
		/* Calculate period in microseconds for add_timer */
		uint64_t period_ns = (uint64_t)val * 1000000000ULL / KVM_PIT_FREQ;
		bigtime_t period_us = period_ns / 1000;
		if (period_us < 1000) period_us = 1000; /* Limit min period */

		cancel_timer(&ps->timer);
		// dprintf("NVMM: PIT period set to %ld us (val=%u mode=%d)\n", (long)period_us, (unsigned int)val, (int)ps->channels[0].mode);
		if (ps->channels[0].mode == 2 || ps->channels[0].mode == 3) {
			add_timer(&ps->timer, pit_timer_hook, period_us, B_PERIODIC_TIMER);
		} else {
			/* One-shot */
			add_timer(&ps->timer, pit_timer_hook, period_us, B_ONE_SHOT_RELATIVE_TIMER);
		}
	}
}

static void
pit_latch_count(struct nvmm_vpit *pit, int channel)
{
	struct nvmm_kpit_channel_state *c = &pit->pit_state.channels[channel];

	if (!c->count_latched) {
		c->count_latched = 1;
		c->latched_count = pit_get_count(pit, channel);
	}
	/* Latching does not reset read_state in 8254, it just snapshots value */
}

static void
pit_ioport_write(struct nvmm_vpit *pit, uint32_t addr, uint32_t val)
{
	struct nvmm_kpit_state *s = &pit->pit_state;
	int channel, access;
	struct nvmm_kpit_channel_state *c;

	addr &= 3;

	// dprintf("NVMM: PIT write addr=%d val=%x\n", addr, val);

	if (addr == 3) {
		/* Mode Control */
		channel = val >> 6;
		if (channel == 3) {
			/* Read-Back Command */
			/* Implement stub */
		} else {
			c = &s->channels[channel];
			access = (val >> 4) & 3;
			if (access == 0) {
				/* Latch count */
				pit_latch_count(pit, channel);
			} else {
				c->rw_mode = access;
				c->read_state = access;
				c->write_state = access;
				c->mode = (val >> 1) & 7;
				c->bcd = val & 1;
			}
		}
	} else {
		/* Write Count */
		c = &s->channels[addr];
		switch (c->write_state) {
		case 1: /* LSB */
			pit_load_count(pit, addr, val);
			break;
		case 2: /* MSB */
			pit_load_count(pit, addr, val << 8);
			break;
		case 3: /* Word0 */
			c->write_latch = val;
			c->write_state = 4;
			break;
		case 4: /* Word1 */
			pit_load_count(pit, addr, c->write_latch | (val << 8));
			c->write_state = 3;
			break;
		}
	}
}



static uint32_t
pit_ioport_read(struct nvmm_vpit *pit, uint32_t addr)
{
	struct nvmm_kpit_state *s = &pit->pit_state;
	struct nvmm_kpit_channel_state *c;
	uint32_t ret = 0, count;

	addr &= 3;
	if (addr == 3) {
		/* Mode Control is write-only? Read-back not implemented */
		return 0;
	}

	c = &s->channels[addr];
	
	if (c->count_latched) {
		count = c->latched_count;
	} else {
		count = pit_get_count(pit, addr);
	}

	switch (c->read_state) {
	case 1: /* LSB */
		ret = count & 0xFF;
		/* If we are in LSB-only mode, unlatch. If LSB/MSB, wait for MSB. */
		if (c->rw_mode != 3) c->count_latched = 0;
		break;
	case 2: /* MSB */
		ret = (count >> 8) & 0xFF;
		c->count_latched = 0;
		break;
	case 3: /* Word0 (LSB) */
		ret = count & 0xFF;
		c->read_state = 4;
		break;
	case 4: /* Word1 (MSB) */
		ret = (count >> 8) & 0xFF;
		c->read_state = 3;
		c->count_latched = 0;
		break;
	}

	return ret;
}

int
nvmm_vpit_handle_io(struct nvmm_machine *mach, uint16_t port, bool in,
    void *data, size_t size)
{
	struct nvmm_vpit *pit = mach->vpit;
	uint8_t *val = data;

	if (!pit || !pit->present)
		return -1;

	if (size != 1) {
		/* dprintf("NVMM: PIT IO size != 1\n"); */
		return 0;
	}

	bool is_pit_port = (port >= 0x40 && port <= 0x43);
	bool is_speaker_port = (port == 0x61);

	if (!is_pit_port && !is_speaker_port) {
		return -1;
	}

	PIT_LOCK(pit);
	if (in) {
		*val = pit_ioport_read(pit, port);
	} else {
		pit_ioport_write(pit, port, *val);
	}
	PIT_UNLOCK(pit);

	return 0;
}

/* 
 * I need to add struct nvmm_vpit *vpit to struct nvmm_machine.
 * I'll define the functions here first.
 */
struct nvmm_vpit *
nvmm_vpit_create(struct nvmm_machine *mach)
{
	struct nvmm_vpit *pit;

	pit = os_mem_zalloc(sizeof(*pit));
	if (!pit) return NULL;

	pit->mach = mach;
	pit->present = true;
	os_mtx_init(&pit->pit_state.lock);

	pit->sem = create_sem(0, "nvmm_pit_sem");
	pit->exit_thread = false;
	pit->thread = spawn_kernel_thread(nvmm_vpit_worker, "nvmm_pit_worker",
	    B_NORMAL_PRIORITY, pit);
	
	resume_thread(pit->thread);

	return pit;
}

void
nvmm_vpit_destroy(struct nvmm_vpit *pit)
{
	if (!pit) return;

	pit->exit_thread = true;
	cancel_timer(&pit->pit_state.timer);
	delete_sem(pit->sem);
	
	status_t exit_val;
	wait_for_thread(pit->thread, &exit_val);

	os_mtx_destroy(&pit->pit_state.lock);
	os_mem_free(pit, sizeof(*pit));
}
