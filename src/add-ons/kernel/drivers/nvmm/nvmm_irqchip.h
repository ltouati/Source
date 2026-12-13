/*
 * Copyright (c) 2022 The Haiku Project
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 */

#ifndef _NVMM_IRQCHIP_H_
#define _NVMM_IRQCHIP_H_

#include "nvmm_internal.h"

/* -------------------------------------------------------------------------- */

/*
 * Virtual LAPIC
 */

#define VLAPIC_BASE			0xFEE00000
#define VLAPIC_SIZE			0x400

#define VLAPIC_ID			0x0020
#define VLAPIC_VER			0x0030
#define VLAPIC_TPR			0x0080
#define VLAPIC_EOI			0x00B0
#define VLAPIC_LDR			0x00D0
#define VLAPIC_DFR			0x00E0
#define VLAPIC_SVR			0x00F0
#define VLAPIC_ESR			0x0280
#define VLAPIC_ICRL			0x0300
#define VLAPIC_ICRH			0x0310
#define VLAPIC_LVT_TIMER		0x0320
#define VLAPIC_LVT_LINT0		0x0350
#define VLAPIC_LVT_LINT1		0x0360
#define VLAPIC_LVT_ERROR		0x0370
#define VLAPIC_TMICT			0x0380
#define VLAPIC_TMCCT			0x0390
#define VLAPIC_TDCR			0x03E0

#define VLAPIC_ISR_BASE		0x0100
#define VLAPIC_TMR_BASE		0x0180
#define VLAPIC_IRR_BASE		0x0200

/* 
 * We assume the vLAPIC state is stored in the CPU data or similar. 
 * For now, we define a structure that can be part of it.
 */
struct nvmm_vlapic {
	bool present;
	uint8_t regs[PAGE_SIZE];
	uint8_t last_isr_vec; /* last vector moved from IRR -> comm, for EOI tracking */
	uint32_t isr[8]; /* In-Service Register (256 bits) */

	/* Timer logic */
	timer timer;
	bigtime_t count_load_time;
	uint32_t tmict;
	struct nvmm_cpu *vcpu;
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual IOAPIC
 */

#define VIOAPIC_BASE			0xFEC00000
#define VIOAPIC_SIZE			0x14

#define VIOAPIC_IOREGSEL		0x00
#define VIOAPIC_IOWIN			0x10

#define VIOAPIC_REG_ID			0x00
#define VIOAPIC_REG_VER			0x01
#define VIOAPIC_REG_ARB			0x02
#define VIOAPIC_REG_RTE_BASE		0x10

#define VIOAPIC_RTE_CNT			24
#define VIOAPIC_RTE_VECTOR		__BITS(7,0)
#define VIOAPIC_RTE_DELMODE		__BITS(10,8)
#define VIOAPIC_RTE_DESTMODE		__BIT(11)
#define VIOAPIC_RTE_DELIVS		__BIT(12)
#define VIOAPIC_RTE_POLARITY		__BIT(13)
#define VIOAPIC_RTE_REMOTE_IRR		__BIT(14)
#define VIOAPIC_RTE_TRIGMODE		__BIT(15)
#define VIOAPIC_RTE_MASK		__BIT(16)
#define VIOAPIC_RTE_DEST		__BITS(63,56)

struct nvmm_vioapic {
	bool present;
	os_mtx_t lock;
	uint32_t ioregsel;
	uint32_t id;
	uint64_t rtes[VIOAPIC_RTE_CNT];
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual PIC (8259)
 */

#define VPIC_MASTER_CMD		0x20
#define VPIC_MASTER_DATA	0x21
#define VPIC_SLAVE_CMD		0xA0
#define VPIC_SLAVE_DATA		0xA1
#define VPIC_ELCR_MASTER	0x4D0
#define VPIC_ELCR_SLAVE		0x4D1

#define VPIC_NUM_PINS		16

struct nvmm_kpic_state {
	uint8_t last_irr;	/* edge detection */
	uint8_t irr;		/* interrupt request register */
	uint8_t imr;		/* interrupt mask register */
	uint8_t isr;		/* interrupt service register */
	uint8_t priority_add;	/* highest irq priority */
	uint8_t irq_base;
	uint8_t read_reg_select;
	uint8_t poll;
	uint8_t special_mask;
	uint8_t init_state;
	uint8_t auto_eoi;
	uint8_t rotate_on_auto_eoi;
	uint8_t special_fully_nested_mode;
	uint8_t init4;		/* true if 4 byte init */
	uint8_t elcr;		/* PIIX edge/trigger selection */
	uint8_t elcr_mask;
	uint8_t isr_ack;	/* interrupt ack detection */
	struct nvmm_vpic *pics_state;
};

struct nvmm_vpic {
	bool present;
	os_mtx_t lock;
	bool wakeup_needed;
	unsigned pending_acks;
	struct nvmm_machine *mach;
	struct nvmm_kpic_state pics[2]; /* 0 is master pic, 1 is slave pic */
	int output;		/* intr from master PIC */
	int irq_pending;	/* sticky: set when output goes 1, cleared on INTA */
	unsigned long irq_states[VPIC_NUM_PINS];
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual PIT (8254)
 */

#define VPIT_CHANNEL_MASK	0x3

struct nvmm_kpit_channel_state {
	uint32_t count; /* can be 65536 */
	uint16_t latched_count;
	uint8_t count_latched;
	uint8_t status_latched;
	uint8_t status;
	uint8_t read_state;
	uint8_t write_state;
	uint8_t write_latch;
	uint8_t rw_mode;
	uint8_t mode;
	uint8_t bcd; /* not supported */
	uint8_t gate; /* timer start */
	bigtime_t count_load_time;
};

struct nvmm_kpit_state {
	struct nvmm_kpit_channel_state channels[3];
	uint32_t flags;
	bool is_periodic;
	bigtime_t period; 	/* unit: ns */
	/* hrtimer equivalent in Haiku kernel needed, likely timer_t or similar */
	timer timer; 

	os_mtx_t lock;
	/* atomic_t reinject; */
	/* atomic_t pending; */
	/* atomic_t irq_ack; */
};

struct nvmm_vpit {
	bool present;
	struct nvmm_machine *mach;
	struct nvmm_kpit_state pit_state;
	int irq_source_id;
	
	sem_id sem;
	thread_id thread;
	volatile bool exit_thread;
};

int nvmm_vpic_handle_io(struct nvmm_machine *, uint16_t, bool, void *, size_t);
int nvmm_vpic_ioctl(struct nvmm_machine *, unsigned long, void *);
int nvmm_vlapic_ioctl(struct nvmm_cpu *, unsigned long, void *);
int nvmm_vioapic_ioctl(struct nvmm_machine *, unsigned long, void *);
int nvmm_vioapic_set_irq(struct nvmm_machine *, int, bool);
void nvmm_vioapic_eoi(struct nvmm_machine *, uint8_t);
void nvmm_vlapic_set_irr(struct nvmm_cpu *, uint8_t);
void nvmm_vlapic_interrupt_accepted(struct nvmm_vlapic *, uint8_t);
void nvmm_vlapic_sync_interrupts(struct nvmm_cpu *);
int nvmm_vlapic_handle_mmio(struct nvmm_cpu *, gpaddr_t, bool, void *, size_t);
int nvmm_vioapic_handle_mmio(struct nvmm_machine *, gpaddr_t, bool, void *, size_t);
int nvmm_vpic_set_irq(struct nvmm_machine *, int, bool);
int nvmm_vpic_get_intr(struct nvmm_machine *);

struct nvmm_vpic *nvmm_vpic_create(struct nvmm_machine *mach);
void nvmm_vpic_destroy(struct nvmm_vpic *vpic);

struct nvmm_vpit *nvmm_vpit_create(struct nvmm_machine *mach);
void nvmm_vpit_destroy(struct nvmm_vpit *vpit);
int nvmm_vpit_handle_io(struct nvmm_machine *, uint16_t, bool, void *, size_t);

#endif /* _NVMM_IRQCHIP_H_ */
