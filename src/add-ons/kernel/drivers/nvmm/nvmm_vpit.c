/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Clean-room Intel 8254 Programmable Interval Timer (vPIT) kernel wrapper
 * for NVMM.
 *
 * Locking & timer discipline:
 *   - cancel_timer() and add_timer() are NEVER called while holding vpit->lock
 *     because Haiku's cancel_timer() synchronously waits for an in-flight
 *     timer callback to return.
 *   - nvmm_vpit_destroy() stops the timer and joins the worker thread BEFORE
 *     vPIC, vIOAPIC, or vCPUs are torn down.
 */

#include <sys/types.h>
#include <errno.h>
#include <string.h>

#include <OS.h>
#include <kernel/timer.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_ioctl.h"
#include "nvmm_irqchip.h"

/* Floor host timer period at 100 us (10 kHz) to prevent timer-storm DoS. */
#define NVMM_VPIT_MIN_PERIOD_US		100

static int32
nvmm_vpit_timer_hook(timer *t)
{
	struct nvmm_vpit *vpit = (struct nvmm_vpit *)t->user_data;
	int32 count = 0;

	if (vpit == NULL || __atomic_load_n(&vpit->dying, __ATOMIC_ACQUIRE))
		return B_HANDLED_INTERRUPT;

	__atomic_store_n(&vpit->tick_pending, 1, __ATOMIC_RELEASE);

	/* Coalesce pending ticks so the semaphore never grows unbounded. */
	if (get_sem_count(vpit->sem, &count) == B_OK && count < 1)
		release_sem_etc(vpit->sem, 1, B_DO_NOT_RESCHEDULE);

	return B_HANDLED_INTERRUPT;
}

static int32
nvmm_vpit_worker(void *arg)
{
	struct nvmm_vpit *vpit = (struct nvmm_vpit *)arg;
	struct nvmm_machine *mach = vpit->mach;

	while (!__atomic_load_n(&vpit->exit_thread, __ATOMIC_ACQUIRE)) {
		status_t status = acquire_sem(vpit->sem);
		if (status != B_OK)
			break;
		if (__atomic_load_n(&vpit->exit_thread, __ATOMIC_ACQUIRE))
			break;

		/*
		 * Apply any deferred timer reprogramming here (preemption-enabled
		 * worker context) so nvmm_vpit_handle_io() never acquires sleeping
		 * timer_mtx while VMX/SVM preemption is disabled (SEC-17).
		 */
		bool do_reprogram = false;
		bool periodic = false;
		bigtime_t period_us = 0;
		os_irq_state_t st;
		os_spinlock_lock(&vpit->lock, st);
		if (!vpit->dying && vpit->reprogram_pending) {
			do_reprogram = true;
			periodic = vpit->pending_periodic;
			period_us = vpit->pending_period_us;
			vpit->reprogram_pending = false;
		}
		os_spinlock_unlock(&vpit->lock, st);

		if (do_reprogram) {
			os_mtx_lock(&vpit->timer_mtx);
			if (vpit->timer_armed) {
				cancel_timer(&vpit->timer);
				vpit->timer_armed = false;
			}
			if (!__atomic_load_n(&vpit->dying, __ATOMIC_ACQUIRE)) {
				uint32 flags = periodic ? B_PERIODIC_TIMER
				    : B_ONE_SHOT_RELATIVE_TIMER;
				vpit->timer.user_data = vpit;
				if (add_timer(&vpit->timer, nvmm_vpit_timer_hook,
				    period_us, flags) == B_OK) {
					vpit->timer_armed = true;
				}
			}
			os_mtx_unlock(&vpit->timer_mtx);
		}

		if (__atomic_exchange_n(&vpit->tick_pending, 0, __ATOMIC_ACQ_REL) == 0)
			continue;

		/*
		 * Pulse ISA IRQ 0 (PIC pin 0; IOAPIC GSI 2 per standard PC/AT
		 * MADT interrupt source override).
		 */
		if (mach->vpic != NULL) {
			nvmm_vpic_set_irq(mach, 0, true);
			nvmm_vpic_set_irq(mach, 0, false);
		}
		if (mach->vioapic != NULL) {
			nvmm_vioapic_set_irq(mach, 2, true);
			nvmm_vioapic_set_irq(mach, 2, false);
		}
	}

	return 0;
}

int
nvmm_vpit_handle_io(struct nvmm_machine *mach, uint16_t port, bool is_in,
    void *data, size_t size)
{
	struct nvmm_vpit *vpit;
	os_irq_state_t st;
	uint64_t now_ns;
	uint8_t val = 0;
	bool arm_timer = false;
	bool periodic = false;
	uint64_t period_ns = 0;

	if (mach == NULL || mach->vpit == NULL || !mach->vpit->present)
		return ENOENT;
	if (!nvmm_pit_owns_port(port))
		return ENOENT;
	if (data == NULL || size != 1)
		return EINVAL;

	vpit = mach->vpit;
	now_ns = (uint64_t)system_time() * 1000ULL;

	if (is_in) {
		os_spinlock_lock(&vpit->lock, st);
		if (!vpit->dying)
			val = nvmm_pit_core_read(&vpit->core, port, now_ns);
		os_spinlock_unlock(&vpit->lock, st);
		memcpy(data, &val, 1);
		return 0;
	}

	memcpy(&val, data, 1);

	bool wake_worker = false;
	os_spinlock_lock(&vpit->lock, st);
	if (!vpit->dying) {
		nvmm_pit_core_write(&vpit->core, port, val, now_ns,
		    &arm_timer, &periodic, &period_ns);
		if (arm_timer) {
			bigtime_t period_us = (bigtime_t)(period_ns / 1000ULL);
			if (period_us < NVMM_VPIT_MIN_PERIOD_US)
				period_us = NVMM_VPIT_MIN_PERIOD_US;
			vpit->reprogram_pending = true;
			vpit->pending_periodic = periodic;
			vpit->pending_period_us = period_us;
			wake_worker = true;
		}
	}
	os_spinlock_unlock(&vpit->lock, st);

	if (wake_worker) {
		int32 count = 0;
		if (get_sem_count(vpit->sem, &count) == B_OK && count < 1)
			release_sem_etc(vpit->sem, 1, B_DO_NOT_RESCHEDULE);
	}

	return 0;
}

struct nvmm_vpit *
nvmm_vpit_create(struct nvmm_machine *mach)
{
	struct nvmm_vpit *vpit;

	vpit = os_mem_zalloc(sizeof(*vpit));
	if (vpit == NULL)
		return NULL;

	vpit->present = true;
	vpit->dying = false;
	vpit->timer_armed = false;
	vpit->mach = mach;
	vpit->exit_thread = false;
	os_spinlock_init(&vpit->lock);
	os_mtx_init(&vpit->timer_mtx);
	nvmm_pit_core_init(&vpit->core);
	vpit->timer.user_data = vpit;

	vpit->sem = create_sem(0, "nvmm_vpit_sem");
	if (vpit->sem < 0)
		goto fail_sem;

	vpit->thread = spawn_kernel_thread(nvmm_vpit_worker,
	    "nvmm_vpit_worker", B_URGENT_DISPLAY_PRIORITY, vpit);
	if (vpit->thread < 0)
		goto fail_thread;

	resume_thread(vpit->thread);
	return vpit;

fail_thread:
	delete_sem(vpit->sem);
fail_sem:
	os_mtx_destroy(&vpit->timer_mtx);
	os_spinlock_destroy(&vpit->lock);
	os_mem_free(vpit, sizeof(*vpit));
	return NULL;
}

void
nvmm_vpit_destroy(struct nvmm_vpit *vpit)
{
	os_irq_state_t st;
	status_t dummy;
	bool armed;

	if (vpit == NULL)
		return;

	os_mtx_lock(&vpit->timer_mtx);
	os_spinlock_lock(&vpit->lock, st);
	vpit->dying = true;
	os_spinlock_unlock(&vpit->lock, st);

	__atomic_store_n(&vpit->dying, true, __ATOMIC_RELEASE);

	armed = vpit->timer_armed;
	vpit->timer_armed = false;
	if (armed)
		cancel_timer(&vpit->timer);
	os_mtx_unlock(&vpit->timer_mtx);

	__atomic_store_n(&vpit->exit_thread, true, __ATOMIC_RELEASE);
	delete_sem(vpit->sem);
	wait_for_thread(vpit->thread, &dummy);

	os_mtx_destroy(&vpit->timer_mtx);
	os_spinlock_destroy(&vpit->lock);
	os_mem_free(vpit, sizeof(*vpit));
}
