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

#define PIC_LOCK(s)		os_mtx_lock(&(s)->lock)
#define PIC_UNLOCK(s)		os_mtx_unlock(&(s)->lock)

/*
 * set irq level. If an edge is detected, then the IRR is set to 1
 */
static inline int
pic_set_irq1(struct nvmm_kpic_state *s, int irq, int level)
{
	int mask, ret = 1;
	mask = 1 << irq;
	if (s->elcr & mask) {
		/* level triggered */
		if (level) {
			ret = !(s->irr & mask);
			s->irr |= mask;
			s->last_irr |= mask;
		} else {
			s->irr &= ~mask;
			s->last_irr &= ~mask;
		}
	} else {
		/* edge triggered */
		if (level) {
			if ((s->last_irr & mask) == 0) {
				ret = !(s->irr & mask);
				s->irr |= mask;
			}
			s->last_irr |= mask;
		} else {
			s->last_irr &= ~mask;
		}
	}

	return (s->imr & mask) ? -1 : ret;
}

/*
 * return the highest priority found in mask (highest = smallest
 * number). Return 8 if no irq
 */
static inline int
get_priority(struct nvmm_kpic_state *s, int mask)
{
	int priority;
	if (mask == 0)
		return 8;
	priority = 0;
	while ((mask & (1 << ((priority + s->priority_add) & 7))) == 0)
		priority++;
	return priority;
}

/*
 * return the pic wanted interrupt. return -1 if none
 */
static int
pic_get_irq(struct nvmm_kpic_state *s)
{
	int mask, cur_priority, priority;

	mask = s->irr & ~s->imr;
	priority = get_priority(s, mask);
	if (priority == 8)
		return -1;
	/*
	 * compute current priority. If special fully nested mode on the
	 * master, the IRQ coming from the slave is not taken into account
	 * for the priority computation.
	 */
	mask = s->isr;
	if (s->special_fully_nested_mode && s == &s->pics_state->pics[0])
		mask &= ~(1 << 2);
	cur_priority = get_priority(s, mask);
	if (priority < cur_priority) {
		/*
		 * higher priority found: an irq should be generated
		 */
		return (priority + s->priority_add) & 7;
	} else {
		return -1;
	}
}

/*
 * raise irq to CPU if necessary. must be called every time the active
 * irq may change
 */
static void
pic_update_irq(struct nvmm_vpic *s)
{
	int irq2, irq;

	irq2 = pic_get_irq(&s->pics[1]);
	if (irq2 >= 0) {
		/*
		 * if irq request by slave pic, signal master PIC
		 */
		pic_set_irq1(&s->pics[0], 2, 1);
		pic_set_irq1(&s->pics[0], 2, 0);
	}
	irq = pic_get_irq(&s->pics[0]);
	
	/* Output to CPU: stored in 'output' for now, checked by injection logic */
	int old_output = s->output;
	if (irq >= 0) {
		s->output = 1;
		s->irq_pending = 1; /* sticky latch: cleared only on INTA */
	} else {
		s->output = 0;
	}

	(void)old_output; /* suppress unused warning */
}



static void
pic_clear_isr(struct nvmm_kpic_state *s, int irq)
{
	s->isr &= ~(1 << irq);
	/*
	 * We are dropping lock while calling ack notifiers since ack
	 * notifier callbacks for assigned devices call into PIC recursively.
	 * ... skipped for now in NVMM port ...
	 */
	// if (s != &s->pics_state->pics[0])
	// 	irq += 8;
	// kvm_notify_acked_irq(s->pics_state->kvm, SELECT_PIC(irq), irq);
}

static void
pic_ioport_write(struct nvmm_kpic_state *s, uint32_t addr, uint32_t val)
{
	int priority, cmd, irq;

	addr &= 1;
	if (addr == 0) { /* CMD / ICW1 */
		if (val & 0x10) { /* ICW1 */
			s->init4 = val & 1;
			if (val & 0x02) {
				dprintf("NVMM: PIC single mode not supported\n");
			}
			if (val & 0x08) {
				dprintf("NVMM: PIC level sensitive irq not supported in ICW1\n");
			}
			/* Reset */
			s->last_irr = 0;
			s->irr &= s->elcr;
			s->imr = 0;
			s->priority_add = 0;
			s->special_mask = 0;
			s->read_reg_select = 0;
			if (!s->init4) {
				s->special_fully_nested_mode = 0;
				s->auto_eoi = 0;
			}
			s->init_state = 1;
			/* Note: KVM does full reset here, we do simplified */
			
		} else if (val & 0x08) { /* OCW3 */
			if (val & 0x04)
				s->poll = 1;
			if (val & 0x02)
				s->read_reg_select = val & 1;
			if (val & 0x40)
				s->special_mask = (val >> 5) & 1;
		} else { /* OCW2 */
			cmd = val >> 5;
			switch (cmd) {
			case 0:
			case 4:
				s->rotate_on_auto_eoi = cmd >> 2;
				break;
			case 1:	/* end of interrupt */
			case 5:
				priority = get_priority(s, s->isr);
				if (priority != 8) {
					irq = (priority + s->priority_add) & 7;
					if (cmd == 5)
						s->priority_add = (irq + 1) & 7;
					pic_clear_isr(s, irq);
					pic_update_irq(s->pics_state);
				}
				break;
			case 3:
				irq = val & 7;
				pic_clear_isr(s, irq);
				pic_update_irq(s->pics_state);
				break;
			case 6:
				s->priority_add = (val + 1) & 7;
				pic_update_irq(s->pics_state);
				break;
			case 7:
				irq = val & 7;
				s->priority_add = (irq + 1) & 7;
				pic_clear_isr(s, irq);
				pic_update_irq(s->pics_state);
				break;
			default:
				break;	/* no operation */
			}
		}
	} else { /* DATA / ICW2,3,4 / OCW1 */
		switch (s->init_state) {
		case 0: { /* normal mode (OCW1) */
			s->imr = val;
			pic_update_irq(s->pics_state);
			break;
		}
		case 1: /* ICW2 */
			s->irq_base = val & 0xf8;
			s->init_state = 2;
			break;
		case 2: /* ICW3 */
			if (s->init4)
				s->init_state = 3;
			else
				s->init_state = 0;
			break;
		case 3: /* ICW4 */
			s->special_fully_nested_mode = (val >> 4) & 1;
			s->auto_eoi = (val >> 1) & 1;
			s->init_state = 0;
			break;
		}
	}
}

static uint32_t
pic_poll_read(struct nvmm_kpic_state *s, uint32_t addr1)
{
	int ret;

	ret = pic_get_irq(s);
	if (ret >= 0) {
		if (addr1 >> 7) {
			s->pics_state->pics[0].isr &= ~(1 << 2);
			s->pics_state->pics[0].irr &= ~(1 << 2);
		}
		s->irr &= ~(1 << ret);
		pic_clear_isr(s, ret);
		if (addr1 >> 7 || ret != 2)
			pic_update_irq(s->pics_state);
		/* Bit 7 is 1, means there's an interrupt */
		ret |= 0x80;
	} else {
		/* Bit 7 is 0, means there's no interrupt */
		ret = 0x07;
		pic_update_irq(s->pics_state);
	}

	return ret;
}

static uint32_t
pic_ioport_read(struct nvmm_kpic_state *s, uint32_t addr)
{
	int ret;

	if (s->poll) {
		ret = pic_poll_read(s, addr);
		s->poll = 0;
	} else {
		if ((addr & 1) == 0) {
			if (s->read_reg_select)
				ret = s->isr;
			else
				ret = s->irr;
		} else {
			ret = s->imr;
		}
	}
	return ret;
}

static void
elcr_ioport_write(struct nvmm_kpic_state *s, uint32_t val)
{
	s->elcr = val & s->elcr_mask;
}

static uint32_t
elcr_ioport_read(struct nvmm_kpic_state *s)
{
	return s->elcr;
}

/* -------------------------------------------------------------------------- */

int
nvmm_vpic_handle_io(struct nvmm_machine *mach, uint16_t port, bool in,
    void *data, size_t size)
{
	struct nvmm_vpic *s = mach->vpic;
	uint8_t *val = data;

	if (!s || !s->present)
		return -1;

	if (size != 1) {
		dprintf("NVMM: VPIC IO size != 1\n");
		return 0;
	}

	bool is_master = (port == VPIC_MASTER_CMD || port == VPIC_MASTER_DATA);
	bool is_slave = (port == VPIC_SLAVE_CMD || port == VPIC_SLAVE_DATA);
	bool is_elcr = (port == VPIC_ELCR_MASTER || port == VPIC_ELCR_SLAVE);

	if (!is_master && !is_slave && !is_elcr) {
		return -1;
	}

	PIC_LOCK(s);

	if (in) {
		switch (port) {
		case VPIC_MASTER_CMD:
		case VPIC_MASTER_DATA:
		case VPIC_SLAVE_CMD:
		case VPIC_SLAVE_DATA:
			*val = pic_ioport_read(&s->pics[(port >> 7) & 1], port);
			break;
		case VPIC_ELCR_MASTER:
		case VPIC_ELCR_SLAVE:
			*val = elcr_ioport_read(&s->pics[port & 1]);
			break;
		}
	} else {
		switch (port) {
		case VPIC_MASTER_CMD:
		case VPIC_SLAVE_CMD:
			pic_ioport_write(&s->pics[(port >> 7) & 1], port, *val);
			break;
		case VPIC_MASTER_DATA:
		case VPIC_SLAVE_DATA:
			pic_ioport_write(&s->pics[(port >> 7) & 1], port, *val);
			break;
		case VPIC_ELCR_MASTER:
		case VPIC_ELCR_SLAVE:
			elcr_ioport_write(&s->pics[port & 1], *val);
			break;
		}
	}

	PIC_UNLOCK(s);
	return 0;
}

/* 
 * Re-implement this to call set_irq logic
 */
int
nvmm_vpic_ioctl(struct nvmm_machine *mach, unsigned long cmd, void *data)
{
	/* struct nvmm_ioc_pic_ctrl *args = data; */
	struct nvmm_vpic *vpic = mach->vpic;

	if (!vpic || !vpic->present)
		return EINVAL;

	/* Only handle CTRL for now - TODO for save/restore */
	return EINVAL;
}

int
nvmm_vpic_set_irq(struct nvmm_machine *mach, int irq, bool level) /* irq is int in prototype? checked header, it is int */
{
	struct nvmm_vpic *s = mach->vpic;
	int ret = -1;

	if (!s || !s->present)
		return -1;
	
	if (irq < 0 || irq >= VPIC_NUM_PINS)
		return -1;

	PIC_LOCK(s);
	// dprintf("NVMM: VPIC set irq %d level %d\n", irq, level); /* disabled: floods log */
	ret = pic_set_irq1(&s->pics[irq >> 3], irq & 7, level);
	pic_update_irq(s);
	PIC_UNLOCK(s);

	return ret;
}

/* -------------------------------------------------------------------------- */

int
nvmm_vpic_get_intr(struct nvmm_machine *mach)
{
	struct nvmm_vpic *s = mach->vpic;
	int ret = -1;

	if (!s || !s->present)
		return -1;

	PIC_LOCK(s);
	ret = pic_get_irq(&s->pics[0]);
	if (ret >= 0) {
		/* 
		 * Simulate INTACK: Set ISR, Clear IRR.
		 * This logic simplifies the 2-step INTA cycle. 
		 * We must handle the cascade (IRQ 2) specially.
		 */
		int irq = ret;
		struct nvmm_kpic_state *ps = &s->pics[0];
		
		/* Check collision/priority again? pic_get_irq did it. */
		
		/* If Master IRQ 2, it's from Slave */
		if (irq == 2) {
			int irq2 = pic_get_irq(&s->pics[1]);
			if (irq2 >= 0) {
				/* Slave INTACK */
				struct nvmm_kpic_state *slave = &s->pics[1];
				slave->isr |= (1 << irq2);
				slave->irr &= ~(1 << irq2);
				slave->last_irr &= ~(1 << irq2); 
				irq = irq2 + 8;
			}
		}
		
		/* Master INTACK */
		ps->isr |= (1 << (ret & 7));
		ps->irr &= ~(1 << (ret & 7));
		ps->last_irr &= ~(1 << (ret & 7));
		
		pic_update_irq(s);
		s->irq_pending = 0; /* interrupt acknowledged, clear sticky latch */
		
		/* Return the final vector (Master base + irq) or (Slave base + irq) */
		/* KVM calculates vector based on irq_base. */
		if (ret == 2) {
			/* Slave */
			ret = s->pics[1].irq_base + (irq & 7); 
		} else {
			/* Master */
			ret = s->pics[0].irq_base + (irq & 7);
		}
	}
	PIC_UNLOCK(s);

	return ret;
}

struct nvmm_vpic *
nvmm_vpic_create(struct nvmm_machine *mach)
{
	struct nvmm_vpic *s;

	s = os_mem_zalloc(sizeof(*s));
	if (!s) return NULL;

	s->mach = mach;
	os_mtx_init(&s->lock);
	s->present = true;

	/* Initialize to masked */
	s->pics[0].imr = 0xff;
	s->pics[1].imr = 0xff;
	s->pics[0].elcr_mask = 0xf8;
	s->pics[1].elcr_mask = 0xde;
	s->pics[0].pics_state = s;
	s->pics[1].pics_state = s;

	return s;
}

void
nvmm_vpic_destroy(struct nvmm_vpic *s)
{
	if (!s) return;
	os_mtx_destroy(&s->lock);
	os_mem_free(s, sizeof(*s));
}
