/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "vmm_nvmm.h"
#include "linux_boot.h"
#include "pci_bus.h"
#include "uart16550.h"
#include "venus_pci_dev.h"

#include <graphics/venus/venus_ring.h>
#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_hybrid_policy.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __HAIKU__
#include <OS.h>
#include <nvmm.h>

#define VLAPIC_BASE_GPA		0xFEE00000ULL
#define VLAPIC_SIZE		0x00001000ULL
#define VIOAPIC_BASE_GPA	0xFEC00000ULL
#define VIOAPIC_SIZE		0x00001000ULL

#define MSR_IA32_APICBASE	0x0000001BU
#define MSR_IA32_PLATFORM_INFO	0x000000CEU
#define MSR_IA32_MISC_ENABLE	0x000001A0U
#define MSR_IA32_PAT		0x00000277U
#define MSR_IA32_EFER		0xC0000080U
#define MSR_PAT_DEFAULT		0x0007040600070406ULL
#define MICROVM_PID_FILE	"/var/run/gpu_microvm.pid"

static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_power_req = 0; /* 1=suspend, 2=resume */
static volatile sig_atomic_t g_watchdog_stop = 0;

struct microvm_pt_slot {
	bool active;
	uint32_t pt_handle;
	struct pci_device *pci_dev;
	struct nvmm_ioc_pci_attach info;
	struct microvm_state *vm;
	bool msi_mapped;
	uint64_t msi_addr;
	uint32_t msi_data;
};

struct microvm_state {
	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	uint8_t *ram_hva;
	uint64_t ram_size;
	uint8_t *shm_hva;
	uint64_t shm_size;
	area_id shm_area;

	struct uart16550 uart;
	struct pci_bus pci;
	struct venus_pci_dev venus_dev;
	struct microvm_pt_slot pt_slots[MICROVM_MAX_PT_DEVICES];
	uint32_t pt_active_count;
	bool iommu_ram_mapped;
	bool iommu_shm_mapped;
	uint32_t vioapic_regsel;

	pthread_mutex_t halt_lock;
	pthread_cond_t halt_cond;
	bool wakeup_pending;
	bool vcpu_paused;
	bool running;
	bool verbose;

	pthread_t power_thread;
	pthread_t vcpu_thread;
	bool power_thread_started;
	pthread_mutex_t power_lock;
	pthread_cond_t power_cond;
	int power_pending;
	bool power_stop;
	bool suspended;
	bool watchdog_tripped;
	uint32_t watchdog_sec;
	uint32_t kdl_notified_seq;
	bool kdl_sync_pending;
};

static struct microvm_state *g_vm = NULL;

static uint8_t *read_entire_file(const char *path, size_t *out_size);
static void vm_wake_vcpu(struct microvm_state *vm);


static void
handle_signal(int sig)
{
	/* Async-signal-safe only: HLT timedwait polls every 5 ms. */
	if (sig == SIGUSR1)
		g_power_req = 1;
	else if (sig == SIGUSR2)
		g_power_req = 2;
	else if (sig == SIGALRM)
		; /* Watchdog wakeup: break out of nvmm_vcpu_run with EINTR */
	else
		g_stop_requested = 1;
}


static uint64_t
vm_monotonic_sec(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec;
}


static uint32_t
vm_find_kdl_display_pt_handle(const struct microvm_state *vm)
{
	if (vm == NULL)
		return 0;
	uint32_t fallback = 0;
	for (uint32_t i = 0; i < MICROVM_MAX_PT_DEVICES; i++) {
		const struct microvm_pt_slot *s = &vm->pt_slots[i];
		if (!s->active || s->pt_handle == 0)
			continue;
		if (((s->info.class_code >> 16) & 0xFFU) != 0x03U)
			continue;
		if (s->info.vendor_id == 0x8086U)
			return s->pt_handle;
		if (fallback == 0)
			fallback = s->pt_handle;
	}
	return fallback;
}


static void *
vm_power_thread(void *opaque)
{
	struct microvm_state *vm = (struct microvm_state *)opaque;
	sigset_t sigmask;
	sigemptyset(&sigmask);
	sigaddset(&sigmask, SIGINT);
	sigaddset(&sigmask, SIGTERM);
	sigaddset(&sigmask, SIGUSR1);
	sigaddset(&sigmask, SIGUSR2);
	sigaddset(&sigmask, SIGALRM);
	(void)pthread_sigmask(SIG_BLOCK, &sigmask, NULL);

	bool hb_armed = false;
	uint64_t last_hb = 0;
	uint64_t boot_sec = vm_monotonic_sec();
	uint64_t last_hb_sec = boot_sec;
	uint32_t boot_timeout_sec = (vm->watchdog_sec * 3U > 45U)
		? (vm->watchdog_sec * 3U) : 45U;
	bool dgpu_policy_synced = false;
	bool dgpu_guest_supported = true;
	enum venus_dgpu_policy last_dgpu_policy = VENUS_DGPU_POLICY_AUTO;
	bool last_ac_online = true;
	uint64_t next_policy_retry_sec = 0;
	uint32_t policy_retry_backoff = 1U;
	uint32_t last_kdl_seq = 0;
	bool kdl_registered = false;
	bool kdl_logged = false;
	char sock_path[sizeof(vm->venus_dev.socket_path)];
	snprintf(sock_path, sizeof(sock_path), "%s", vm->venus_dev.socket_path);

	for (;;) {
		pthread_mutex_lock(&vm->power_lock);
		if (vm->power_pending == 0 && !vm->kdl_sync_pending && !vm->power_stop) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_sec += 1;
			(void)pthread_cond_timedwait(&vm->power_cond,
				&vm->power_lock, &ts);
		}
		int req = vm->power_pending;
		vm->power_pending = 0;
		vm->kdl_sync_pending = false;
		bool stop = vm->power_stop;
		pthread_mutex_unlock(&vm->power_lock);

		if (stop)
			break;

		/*
		 * Sync live linear scanout aperture from ch0 SHM -> nvmm ->
		 * frame_buffer_update() so On-Screen KDL renders directly onto the
		 * active GPU display surface even while Linux microVM is frozen.
		 */
		uint32_t kdl_pt_handle = vm_find_kdl_display_pt_handle(vm);
		if (kdl_pt_handle != 0 && vm->shm_hva != NULL && !vm->suspended
		    && !vm->watchdog_tripped && !g_stop_requested) {
			const struct venus_shm_header *khdr =
				(const struct venus_shm_header *)vm->shm_hva;
			uint32_t kseq = venus_atomic_load_acq(&khdr->kdl_scanout.seq);
			if (kseq != last_kdl_seq && (kseq & 1U) == 0) {
				struct venus_kdl_scanout_snapshot ksnap;
				uint32_t read_seq = 0;
				if (venus_kdl_scanout_read(&khdr->kdl_scanout, &ksnap,
				    &read_seq)) {
					if (ksnap.valid != 0U) {
						if (nvmm_pci_set_kdl_fb(&vm->mach,
						    kdl_pt_handle, true,
						    ksnap.bar_index, ksnap.bar_offset,
						    ksnap.width, ksnap.height,
						    ksnap.stride, ksnap.depth) == 0) {
							kdl_registered = true;
							if (!kdl_logged) {
								kdl_logged = true;
								fprintf(stderr,
									"gpu_microvm: On-Screen KDL scanout synced "
									"BAR%u+0x%llx %ux%u %ubpp stride=%u\n",
									ksnap.bar_index,
									(unsigned long long)ksnap.bar_offset,
									ksnap.width, ksnap.height,
									ksnap.depth, ksnap.stride);
								fflush(stderr);
							}
						} else if (kdl_registered) {
							(void)nvmm_pci_set_kdl_fb(&vm->mach,
								kdl_pt_handle, false,
								0, 0, 0, 0, 0, 0);
							kdl_registered = false;
						}
					} else if (kdl_registered) {
						(void)nvmm_pci_set_kdl_fb(&vm->mach,
							kdl_pt_handle, false,
							0, 0, 0, 0, 0, 0);
						kdl_registered = false;
					}
					last_kdl_seq = read_seq;
				}
			}
		}

		if (req == 1 || req == 2) {
			uint32_t target = (req == 1) ? VENUS_POWER_CMD_SUSPEND
				: VENUS_POWER_CMD_RESUME;

			/* On RESUME, unpark vCPU FIRST so venus_guestd can handle the RPC */
			if (target == VENUS_POWER_CMD_RESUME) {
				pthread_mutex_lock(&vm->halt_lock);
				vm->vcpu_paused = false;
				vm->wakeup_pending = true;
				pthread_cond_broadcast(&vm->halt_cond);
				pthread_mutex_unlock(&vm->halt_lock);
			}

			struct venus_client *vc = NULL;
			int err = venus_client_connect_ex(sock_path,
				"gpu_microvm_power", VENUS_CHAN_CLASS_KMS_REALTIME, &vc);
			if (err == 0 && vc != NULL) {
				struct venus_rsp_power_state rsp;
				memset(&rsp, 0, sizeof(rsp));
				err = venus_client_power_state(vc, target, &rsp);
				venus_client_disconnect(vc);
				if (err == 0) {
					vm->suspended = (rsp.suspended != 0);
					if (vm->suspended) {
						/* Clear live KDL scanout immediately before parking vCPU */
						if (kdl_registered && kdl_pt_handle != 0) {
							(void)nvmm_pci_set_kdl_fb(&vm->mach,
								kdl_pt_handle, false,
								0, 0, 0, 0, 0, 0);
							kdl_registered = false;
						}
						/* Park vCPU after guest quiesced DRM/Vulkan -> ~0% CPU */
						pthread_mutex_lock(&vm->halt_lock);
						vm->vcpu_paused = true;
						vm->wakeup_pending = true;
						pthread_cond_broadcast(&vm->halt_cond);
						pthread_mutex_unlock(&vm->halt_lock);
						(void)pthread_kill(vm->vcpu_thread, SIGALRM);
					} else {
						hb_armed = false;
						last_hb_sec = vm_monotonic_sec();
					}
				}
				fprintf(stderr, "gpu_microvm: host power %s -> %s (suspended=%u, vcpu_paused=%d)\n",
					(target == VENUS_POWER_CMD_SUSPEND) ? "SUSPEND" : "RESUME",
					(err == 0) ? "ok" : venus_strerror(err),
					rsp.suspended, vm->suspended ? 1 : 0);
				fflush(stderr);
			} else {
				fprintf(stderr, "gpu_microvm: host power %s connect failed: %s\n",
					(target == VENUS_POWER_CMD_SUSPEND) ? "SUSPEND" : "RESUME",
					venus_strerror(err));
				fflush(stderr);
			}
		}

		/* Live AC-adapter & dGPU policy sync to venus_guestd (PRIME offload / D3cold) */
		if (dgpu_guest_supported && !vm->suspended && !vm->watchdog_tripped
		    && vm->shm_hva != NULL && !g_stop_requested) {
			const struct venus_shm_header *hdr =
				(const struct venus_shm_header *)vm->shm_hva;
			uint32_t gstat = venus_atomic_load_acq(&hdr->guest_status);
			uint64_t pnow = vm_monotonic_sec();
			if ((gstat & VENUS_STATUS_GUEST_READY) != 0
			    && pnow >= next_policy_retry_sec) {
				enum venus_dgpu_policy cur_policy =
					venus_dgpu_read_policy_file(VENUS_DGPU_CONF_PATH);
				bool cur_ac = venus_host_query_ac_online();
				if (!dgpu_policy_synced || cur_policy != last_dgpu_policy
				    || cur_ac != last_ac_online) {
					struct venus_client *vc = NULL;
					int perr = venus_client_connect_ex(
						sock_path, "gpu_microvm_power",
						VENUS_CHAN_CLASS_KMS_REALTIME, &vc);
					if (perr == 0 && vc != NULL) {
						const struct venus_rsp_hello *hi =
							venus_client_info(vc);
						if (hi == NULL || (hi->server_features
						    & VENUS_FEAT_HYBRID_PRIME) == 0) {
							dgpu_guest_supported = false;
						} else {
							struct venus_cmd_gpu_policy pcmd;
							struct venus_rsp_gpu_policy prsp;
							memset(&pcmd, 0, sizeof(pcmd));
							memset(&prsp, 0, sizeof(prsp));
							pcmd.action = VENUS_GPU_POLICY_ACTION_SET;
							pcmd.policy = (uint32_t)cur_policy;
							pcmd.on_ac = cur_ac ? 1U : 0U;
							int prc = venus_client_gpu_policy(vc,
								&pcmd, &prsp);
							if (prc == 0) {
								dgpu_policy_synced = true;
								last_dgpu_policy = cur_policy;
								last_ac_online = cur_ac;
								policy_retry_backoff = 1U;
								next_policy_retry_sec = 0;
								(void)venus_dgpu_write_state_file(
									VENUS_DGPU_STATE_PATH,
									prsp.has_dgpu != 0,
									prsp.dgpu_active != 0,
									prsp.igpu_name,
									prsp.dgpu_name);
								fprintf(stderr,
									"gpu_microvm: dGPU policy=%s AC=%s -> "
									"has_dgpu=%u dgpu_active=%u pm_d3=%u\n",
									venus_dgpu_policy_name(cur_policy),
									cur_ac ? "online" : "battery",
									prsp.has_dgpu, prsp.dgpu_active,
									prsp.dgpu_runtime_pm);
								fflush(stderr);
							} else if (prc == VENUS_ERR_NOSYS) {
								dgpu_guest_supported = false;
							} else {
								next_policy_retry_sec = pnow + policy_retry_backoff;
								if (policy_retry_backoff < 16U)
									policy_retry_backoff *= 2U;
							}
						}
						venus_client_disconnect(vc);
					} else {
						next_policy_retry_sec = pnow + policy_retry_backoff;
						if (policy_retry_backoff < 16U)
							policy_retry_backoff *= 2U;
					}
				}
			}
		}

		/* Guest heartbeat watchdog: detects guest kernel hang or venus_guestd freeze */
		if (vm->watchdog_sec > 0 && !vm->suspended && !vm->watchdog_tripped &&
		    vm->shm_hva != NULL && !g_stop_requested) {
			const struct venus_shm_header *hdr =
				(const struct venus_shm_header *)vm->shm_hva;
			uint32_t gstat = venus_atomic_load_acq(&hdr->guest_status);
			uint64_t hb = venus_atomic_load_acq(&hdr->guest_heartbeat);
			uint64_t now_sec = vm_monotonic_sec();

			if ((gstat & VENUS_STATUS_GUEST_READY) != 0) {
				if (!hb_armed || hb != last_hb) {
					hb_armed = true;
					last_hb = hb;
					last_hb_sec = now_sec;
				} else if (now_sec >= last_hb_sec
					&& (now_sec - last_hb_sec) >= vm->watchdog_sec) {
					fprintf(stderr,
						"gpu_microvm: watchdog: venus_guestd heartbeat stalled "
						"for %us (hb=%llu); triggering recovery\n",
						vm->watchdog_sec, (unsigned long long)hb);
					fflush(stderr);
					vm->watchdog_tripped = true;
					g_watchdog_stop = 1;
				}
			} else if (now_sec >= boot_sec
				&& (now_sec - boot_sec) >= boot_timeout_sec) {
				fprintf(stderr,
					"gpu_microvm: watchdog: guest did not reach READY within %us; "
					"triggering recovery\n",
					boot_timeout_sec);
				fflush(stderr);
				vm->watchdog_tripped = true;
				g_watchdog_stop = 1;
			}
		}

		/*
		 * Once tripped, keep waking the vCPU thread every 100 ms until the
		 * main loop exits and sets power_stop so a SIGALRM racing with
		 * nvmm_vcpu_run() entry can never leave a hung vCPU stranded.
		 */
		if (vm->watchdog_tripped) {
			for (;;) {
				vm_wake_vcpu(vm);
				(void)pthread_kill(vm->vcpu_thread, SIGALRM);
				pthread_mutex_lock(&vm->power_lock);
				if (!vm->power_stop) {
					struct timespec ts;
					clock_gettime(CLOCK_REALTIME, &ts);
					ts.tv_nsec += 100000000L;
					if (ts.tv_nsec >= 1000000000L) {
						ts.tv_sec++;
						ts.tv_nsec -= 1000000000L;
					}
					(void)pthread_cond_timedwait(&vm->power_cond,
						&vm->power_lock, &ts);
				}
				bool done = vm->power_stop;
				pthread_mutex_unlock(&vm->power_lock);
				if (done)
					break;
			}
			break;
		}
	}
	uint32_t exit_kdl_handle = vm_find_kdl_display_pt_handle(vm);
	if (kdl_registered && exit_kdl_handle != 0) {
		(void)nvmm_pci_set_kdl_fb(&vm->mach, exit_kdl_handle,
			false, 0, 0, 0, 0, 0, 0);
	}
	return NULL;
}


static void
vm_wake_vcpu(struct microvm_state *vm)
{
	pthread_mutex_lock(&vm->halt_lock);
	vm->wakeup_pending = true;
	pthread_cond_signal(&vm->halt_cond);
	pthread_mutex_unlock(&vm->halt_lock);
}


static void
uart_tx_handler(void *opaque, uint8_t ch)
{
	(void)opaque;
	fputc((int)ch, stdout);
	if (ch == '\n')
		fflush(stdout);
}


static void
vm_irq_line_handler(void *opaque, int irq, bool level)
{
	struct microvm_state *vm = (struct microvm_state *)opaque;
	(void)nvmm_vioapic_set_irq(&vm->mach, irq, level);
	if (irq < 16)
		(void)nvmm_vpic_set_irq(&vm->mach, irq, level);
	if (level)
		vm_wake_vcpu(vm);
}


static void
vm_msi_handler(void *opaque, uint64_t addr, uint32_t data)
{
	struct microvm_state *vm = (struct microvm_state *)opaque;
	if (nvmm_vlapic_msi(&vm->mach, addr, data) == 0)
		vm_wake_vcpu(vm);
}


static int
vm_venus_slot_alloc(void *opaque, uint32_t ch_id, uint64_t slot_gpa,
	uint64_t slot_size, void **hva_out, int32_t *area_id_out, int *shm_fd_out,
	bool *iommu_mapped_out)
{
	struct microvm_state *vm = (struct microvm_state *)opaque;
	(void)ch_id;

	void *hva = mmap(NULL, (size_t)slot_size, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (hva == MAP_FAILED)
		return venus_from_errno(errno);

	if (nvmm_hva_map(&vm->mach, (uintptr_t)hva, (size_t)slot_size) == -1) {
		int err = venus_from_errno(errno);
		munmap(hva, (size_t)slot_size);
		return err;
	}
	if (nvmm_gpa_map(&vm->mach, (uintptr_t)hva, slot_gpa, (size_t)slot_size,
	    PROT_READ | PROT_WRITE) == -1) {
		int err = venus_from_errno(errno);
		(void)nvmm_hva_unmap(&vm->mach, (uintptr_t)hva, (size_t)slot_size);
		return err;
	}

	area_id aid = area_for(hva);
	if (aid < 0) {
		(void)nvmm_gpa_unmap(&vm->mach, (uintptr_t)hva, slot_gpa,
			(size_t)slot_size);
		(void)nvmm_hva_unmap(&vm->mach, (uintptr_t)hva, (size_t)slot_size);
		return VENUS_ERR_FAULT;
	}
	if (set_area_protection(aid,
	    B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA) != B_OK) {
		(void)nvmm_gpa_unmap(&vm->mach, (uintptr_t)hva, slot_gpa,
			(size_t)slot_size);
		(void)nvmm_hva_unmap(&vm->mach, (uintptr_t)hva, (size_t)slot_size);
		return VENUS_ERR_ACCES;
	}

	bool iommu_mapped = false;
	if (vm->iommu_shm_mapped) {
		if (nvmm_iommu_map(&vm->mach, (uintptr_t)hva, slot_gpa,
		    (size_t)slot_size, NVMM_PROT_READ | NVMM_PROT_WRITE) == 0) {
			iommu_mapped = true;
		} else {
			int error = errno;
			fprintf(stderr, "gpu_microvm: nvmm_iommu_map(ch=%u gpa=0x%llx) failed: %s\n",
				ch_id, (unsigned long long)slot_gpa, strerror(error));
			// Both unmaps are refused if the driver retained this backing.
			(void)nvmm_gpa_unmap(&vm->mach, (uintptr_t)hva, slot_gpa, (size_t)slot_size);
			(void)nvmm_hva_unmap(&vm->mach, (uintptr_t)hva, (size_t)slot_size);
			return venus_from_errno(error);
		}
	}

	*hva_out = hva;
	*area_id_out = (int32_t)aid;
	*shm_fd_out = -1;
	*iommu_mapped_out = iommu_mapped;
	return VENUS_OK;
}


static void
vm_venus_slot_free(void *opaque, uint32_t ch_id, uint64_t slot_gpa,
	uint64_t slot_size, void *hva, int32_t area_id, int shm_fd,
	bool iommu_mapped)
{
	struct microvm_state *vm = (struct microvm_state *)opaque;
	(void)ch_id;
	(void)area_id;
	(void)shm_fd;

	if (hva == NULL || slot_size == 0)
		return;
	if (iommu_mapped && nvmm_iommu_unmap(&vm->mach, slot_gpa,
	    (size_t)slot_size) == -1) {
		fprintf(stderr, "gpu_microvm: client DMA unmap refused: %s\n", strerror(errno));
		return; // NVMM retains the range until a confirmed revocation.
	}
	(void)nvmm_gpa_unmap(&vm->mach, (uintptr_t)hva, slot_gpa,
		(size_t)slot_size);
	(void)nvmm_hva_unmap(&vm->mach, (uintptr_t)hva, (size_t)slot_size);
}


static void
vm_pt_cfg_write_cb(void *opaque, struct pci_device *pdev,
	uint8_t reg, size_t size, uint32_t val)
{
	struct microvm_pt_slot *slot = (struct microvm_pt_slot *)opaque;
	struct microvm_state *vm = slot->vm;

	/* Forward Command register writes (e.g., Bus Master / Memory Space enable) */
	if (reg == 0x04U && (size == 2 || size == 4)) {
		(void)nvmm_pci_config_write(&vm->mach, slot->pt_handle,
			0x04U, 2, val & 0xFFFFU);
	}

	/* Synchronize guest MSI programming with in-kernel hardware MSI forwarding */
	uint8_t msi_off = pdev->msi_cap_offset;
	if (pdev->has_msi && reg >= msi_off && reg < msi_off + 16U) {
		uint64_t msi_addr = 0;
		uint32_t msi_data = 0;
		if (pci_device_get_msi(pdev, &msi_addr, &msi_data)) {
			if (!slot->msi_mapped || slot->msi_addr != msi_addr ||
			    slot->msi_data != msi_data) {
				if (nvmm_pci_msi_map(&vm->mach, slot->pt_handle, 0,
				    false, msi_addr, msi_data) == 0) {
					slot->msi_mapped = true;
					slot->msi_addr = msi_addr;
					slot->msi_data = msi_data;
				}
			}
		} else if (slot->msi_mapped) {
			(void)nvmm_pci_msi_unmap(&vm->mach, slot->pt_handle);
			slot->msi_mapped = false;
			slot->msi_addr = 0;
			slot->msi_data = 0;
		}
	}
}


static uint64_t
align_up_pow2(uint64_t val, uint64_t align)
{
	if (align <= 4096ULL)
		align = 4096ULL;
	return (val + align - 1ULL) & ~(align - 1ULL);
}


static void
vm_setup_intel_igd(struct microvm_state *vm, struct microvm_pt_slot *slot,
	const struct microvm_config *cfg)
{
	struct pci_device *pdev = slot->pci_dev;

	if (cfg->has_igd_host_id) {
		(void)pci_bus_set_host_bridge_ids(&vm->pci,
			cfg->igd_host_vid, cfg->igd_host_did, 0x08U,
			cfg->igd_host_vid, cfg->igd_host_did);
		fprintf(stderr, "gpu_microvm: Intel IGD host bridge 00:00.0 -> %04x:%04x\n",
			cfg->igd_host_vid, cfg->igd_host_did);
	}
	if (cfg->has_igd_lpc_id) {
		if (pci_bus_set_lpc_bridge(&vm->pci,
		    cfg->igd_lpc_vid, cfg->igd_lpc_did, 0x05U,
		    cfg->igd_lpc_vid, cfg->igd_lpc_did) != NULL) {
			fprintf(stderr, "gpu_microvm: Intel IGD LPC/ISA bridge 00:1f.0 -> %04x:%04x\n",
				cfg->igd_lpc_vid, cfg->igd_lpc_did);
		}
	}

	/*
	 * Forward hardware GGC (offset 0x50) with stolen-memory GMS bits (7:3)
	 * cleared so guest i915 does not touch host-owned stolen RAM, while
	 * preserving GGMS (bits 9:8) so i915 sizes the hardware GGTT in BAR0.
	 */
	uint32_t raw_ggc = 0;
	if (nvmm_pci_config_read(&vm->mach, slot->pt_handle, 0x50U, 2,
	    &raw_ggc) == 0) {
		uint16_t ggc = (uint16_t)(raw_ggc & ~0x00F8U);
		pci_device_set_config16(pdev, 0x50U, ggc);
		struct pci_device *hb = pci_bus_find_device(&vm->pci, 0, 0, 0);
		if (hb != NULL)
			pci_device_set_config16(hb, 0x50U, ggc);
		fprintf(stderr, "gpu_microvm: Intel IGD GGC 0x%04x -> 0x%04x (GMS=0)\n",
			(unsigned)(raw_ggc & 0xFFFFU), (unsigned)ggc);
	}
	/* Clear BDSM (Base of Data Stolen Memory) at 0x5C to match GMS=0. */
	pci_device_set_config32(pdev, 0x5CU, 0U);

	/* Forward Intel ACPI OpRegion (VBT/display config) via ASLS (0xFC). */
	uint8_t *opregion_buf = NULL;
	size_t opregion_sz = 0;
	uint32_t host_asls = 0;
	if (cfg->igd_opregion_path != NULL && cfg->igd_opregion_path[0] != '\0') {
		opregion_buf = read_entire_file(cfg->igd_opregion_path, &opregion_sz);
		if (opregion_buf == NULL) {
			fprintf(stderr, "gpu_microvm: warning: failed to read --igd-opregion '%s': %s\n",
				cfg->igd_opregion_path, strerror(errno));
		}
	} else if (nvmm_pci_config_read(&vm->mach, slot->pt_handle, 0xFCU, 4,
	    &host_asls) == 0) {
		fprintf(stderr, "gpu_microvm: Intel IGD host ASLS=0x%08x\n", host_asls);
		if (host_asls >= 0x10000U &&
		    host_asls <= 0xFFFFFFFFU - MICROVM_IGD_OPREGION_SIZE) {
			int mem_fd = open("/dev/misc/mem", O_RDONLY | O_CLOEXEC);
			if (mem_fd >= 0) {
				opregion_buf = (uint8_t *)malloc(MICROVM_IGD_OPREGION_SIZE);
				if (opregion_buf != NULL) {
					ssize_t n = pread(mem_fd, opregion_buf,
						MICROVM_IGD_OPREGION_SIZE, (off_t)host_asls);
					if (n >= 256) {
						opregion_sz = (size_t)n;
					} else {
						fprintf(stderr,
							"gpu_microvm: warning: pread(/dev/misc/mem, 0x%08x) -> %zd (%s)\n",
							host_asls, n, strerror(errno));
						free(opregion_buf);
						opregion_buf = NULL;
					}
				}
				close(mem_fd);
			} else {
				fprintf(stderr, "gpu_microvm: warning: open(/dev/misc/mem) failed: %s\n",
					strerror(errno));
			}
		}
	}

	if (opregion_buf != NULL) {
		if (linux_boot_install_igd_opregion(vm->ram_hva, vm->ram_size,
		    opregion_buf, opregion_sz) == 0) {
			pci_device_set_config32(pdev, 0xFCU,
				(uint32_t)MICROVM_IGD_OPREGION_GPA);
			fprintf(stderr, "gpu_microvm: injected Intel IGD OpRegion "
				"(host_asls=0x%08x size=%zu -> gpa=0x%llx)\n",
				host_asls, opregion_sz,
				(unsigned long long)MICROVM_IGD_OPREGION_GPA);
		} else {
			fprintf(stderr, "gpu_microvm: warning: Intel IGD OpRegion signature "
				"invalid (host_asls=0x%08x size=%zu); skipping ASLS\n",
				host_asls, opregion_sz);
		}
		free(opregion_buf);
	}
}


static int
vm_attach_passthrough_devices(struct microvm_state *vm,
	const struct microvm_config *cfg)
{
	if (cfg->pt_count == 0)
		return 0;

	// Reject the entire configured set before attaching the first endpoint.
	for (uint32_t i = 0; i < cfg->pt_count; i++) {
		const struct microvm_pt_bdf *bdf = &cfg->pt_devs[i];
		for (uint32_t j = 0; j < i; j++) {
			const struct microvm_pt_bdf *other = &cfg->pt_devs[j];
			if (bdf->segment == other->segment && bdf->bus == other->bus
				&& bdf->dev == other->dev && bdf->func == other->func) {
				fprintf(stderr, "gpu_microvm: duplicate passthrough device %02x:%02x.%u\n",
					bdf->bus, bdf->dev, bdf->func);
				return VENUS_ERR_INVALID;
			}
		}
		if (nvmm_pci_check(bdf->segment, bdf->bus, bdf->dev, bdf->func) == -1) {
			int error = errno;
			fprintf(stderr, "gpu_microvm: preflight rejected %02x:%02x.%u: %s\n",
				bdf->bus, bdf->dev, bdf->func, strerror(error));
			return venus_from_errno(error);
		}
	}

	struct nvmm_ioc_iommu_info iommu;
	if (nvmm_iommu_info(&iommu) == -1 || !iommu.available) {
		fprintf(stderr, "gpu_microvm: IOMMU (Intel VT-d / AMD-Vi) not available; "
			"cannot pass through PCIe devices safely\n");
		return VENUS_ERR_NOTSUP;
	}
	const char *iommu_kind = (iommu.available == NVMM_IOMMU_AMD_VI)
		? "AMD-Vi" : "Intel VT-d";
	fprintf(stderr, "gpu_microvm: %s IOMMU ready (units=%u HAW=%u AGAW=%u "
		"coherent=%u PT=%u)\n",
		iommu_kind, iommu.drhd_count, iommu.host_addr_width, iommu.agaw_bits,
		iommu.snoop_coherent, iommu.passthrough_supported);

	/* Pin Guest RAM and BAR2 shared memory into VT-d IOMMU domain */
	if (g_stop_requested)
		return VENUS_ERR_IO;
	if (nvmm_iommu_map(&vm->mach, (uintptr_t)vm->ram_hva, 0,
	    (size_t)vm->ram_size, NVMM_PROT_READ | NVMM_PROT_WRITE) == -1) {
		fprintf(stderr, "gpu_microvm: nvmm_iommu_map(RAM) failed: %s\n",
			strerror(errno));
		return venus_from_errno(errno);
	}
	vm->iommu_ram_mapped = true;
	if (g_stop_requested)
		return VENUS_ERR_IO;
	if (nvmm_iommu_map(&vm->mach, (uintptr_t)vm->shm_hva,
	    VENUS_DEFAULT_BAR2_GPA, (size_t)vm->shm_size,
	    NVMM_PROT_READ | NVMM_PROT_WRITE) == -1) {
		fprintf(stderr, "gpu_microvm: nvmm_iommu_map(BAR2 SHM) failed: %s\n",
			strerror(errno));
		return venus_from_errno(errno);
	}
	vm->iommu_shm_mapped = true;

	uint64_t next_bar32_gpa = 0xE0000000ULL;
	uint64_t next_bar64_gpa = 0x200000000ULL; /* 8 GiB high-MMIO for large/ReBAR */

	for (uint32_t i = 0; i < cfg->pt_count; i++) {
		struct microvm_pt_slot *slot = &vm->pt_slots[i];
		const struct microvm_pt_bdf *bdf = &cfg->pt_devs[i];

		if (g_stop_requested)
			return VENUS_ERR_IO;
		if (nvmm_pci_attach(&vm->mach, bdf->segment, bdf->bus, bdf->dev,
		    bdf->func, &slot->info) == -1) {
			fprintf(stderr, "gpu_microvm: nvmm_pci_attach(%02x:%02x.%u) failed: %s\n",
				bdf->bus, bdf->dev, bdf->func, strerror(errno));
			return venus_from_errno(errno);
		}
		slot->pt_handle = slot->info.pt_handle;
		slot->vm = vm;
		slot->active = true;
		if (g_stop_requested)
			return VENUS_ERR_IO;

		/*
		 * Headless GPU microVMs do not execute legacy VGA Option ROMs.
		 * Expose passed-through VGA GPUs (0x0300xx) as non-VGA controllers
		 * so Linux vgaarb does not mark them as already-POSTed boot VGA:
		 * use 0x030200 (3D Controller) for NVIDIA so nvidia.ko's PCI table
		 * matches, and 0x038000 (Display Controller) for AMD/others so
		 * amdgpu runs ATOM BIOS ASIC_Init from VFCT.
		 */
		uint32_t guest_class = slot->info.class_code;
		if ((guest_class & 0xFFFF00U) == 0x030000U)
			guest_class = (slot->info.vendor_id == 0x10DEU) ? 0x030200U : 0x038000U;

		struct pci_device *pdev = pci_bus_add_device(&vm->pci,
			(uint8_t)(VENUS_PCI_SLOT + 1U + i), 0,
			slot->info.vendor_id, slot->info.device_id,
			guest_class, slot->info.revision,
			slot->info.subsys_vendor_id, slot->info.subsys_id,
			(uint8_t)(12U + i), 1U);
		if (pdev == NULL)
			return VENUS_ERR_NOMEM;
		/*
		 * Hardware device starts with Memory Space & Bus Master disabled
		 * after nvmm_pt_do_flr(). Reflect that in virtual config space so
		 * Linux pci_enable_device()/pci_set_master() always write PCI_CMD
		 * and trigger vm_pt_cfg_write_cb() to enable real hardware DMA.
		 */
		pdev->config[0x04] = 0x00U;
		pdev->config[0x05] = 0x00U;
		slot->pci_dev = pdev;

		for (uint8_t b = 0; b < 6; b++) {
			const struct nvmm_pci_bar *bar = &slot->info.bars[b];
			if (bar->hpa == 0 || bar->size < 4096ULL ||
			    (bar->flags & NVMM_PCI_BAR_IO) != 0)
				continue;
			/* PCI BAR sizes must be power-of-two */
			if ((bar->size & (bar->size - 1ULL)) != 0)
				return VENUS_ERR_INVALID;

			bool is_64 = (bar->flags & NVMM_PCI_BAR_64BIT) != 0;
			bool is_prefetch = (bar->flags & NVMM_PCI_BAR_PREFETCH) != 0;
			if (is_64 && b >= 5)
				return VENUS_ERR_INVALID;

			uint64_t bar_gpa;
			if (is_64 && is_prefetch) {
				bar_gpa = align_up_pow2(next_bar64_gpa, bar->size);
				if (bar_gpa + bar->size < bar_gpa)
					return VENUS_ERR_INVALID;
				next_bar64_gpa = bar_gpa + bar->size;
			} else {
				bar_gpa = align_up_pow2(next_bar32_gpa, bar->size);
				if (bar_gpa + bar->size < bar_gpa ||
				    bar_gpa + bar->size > VIOAPIC_BASE_GPA) {
					fprintf(stderr,
						"gpu_microvm: non-prefetchable BAR%u (size 0x%llx) exceeds "
						"32-bit MMIO window\n",
						b, (unsigned long long)bar->size);
					return VENUS_ERR_NOMEM;
				}
				next_bar32_gpa = bar_gpa + bar->size;
			}

			if (pci_device_set_bar(pdev, b, bar_gpa, bar->size,
			    is_64, is_prefetch) < 0)
				return VENUS_ERR_INVALID;

			if (g_stop_requested)
				return VENUS_ERR_IO;
			uint32_t memtype = is_prefetch ? NVMM_MMIO_WC : NVMM_MMIO_UC;
			if (nvmm_gpa_map_mmio(&vm->mach, slot->pt_handle, bar_gpa,
			    bar->hpa, bar->size, memtype) == -1) {
				fprintf(stderr, "gpu_microvm: nvmm_gpa_map_mmio(BAR%u) failed: %s\n",
					b, strerror(errno));
				return venus_from_errno(errno);
			}
			fprintf(stderr, "gpu_microvm: PT %02x:%02x.%u BAR%u hpa=0x%llx -> "
				"gpa=0x%llx size=0x%llx (%s)\n",
				bdf->bus, bdf->dev, bdf->func, b,
				(unsigned long long)bar->hpa,
				(unsigned long long)bar_gpa,
				(unsigned long long)bar->size,
				memtype == NVMM_MMIO_WC ? "WC" : "UC");
			if (is_64)
				b++; /* Upper 32-bit half consumed by 64-bit BAR */
		}

		bool is_intel_igd = (slot->info.vendor_id == 0x8086U &&
			((slot->info.class_code >> 16) & 0xFFU) == 0x03U);
		if (is_intel_igd) {
			pci_device_enable_msi_cap_at(pdev, PCI_IGD_MSI_CAP_OFFSET);
			vm_setup_intel_igd(vm, slot, cfg);
		} else {
			pci_device_enable_msi_cap(pdev);
		}
		pci_device_set_cfg_write_cb(pdev, vm_pt_cfg_write_cb, slot);
		vm->pt_active_count++;
	}

	return 0;
}


static void
vm_io_callback(struct nvmm_io *io)
{
	struct microvm_state *vm = g_vm;
	uint16_t port = io->port;

	if (io->size == 0 || io->data == NULL)
		return;

	if (port >= UART_COM1_BASE && port <= UART_COM1_END) {
		if (io->in) {
			io->data[0] = uart16550_read(&vm->uart,
				(uint16_t)(port - UART_COM1_BASE));
		} else {
			uart16550_write(&vm->uart,
				(uint16_t)(port - UART_COM1_BASE), io->data[0]);
		}
		return;
	}

	if (port >= PCI_CONFIG_ADDR_PORT && port <= PCI_CONFIG_DATA_PORT + 3U) {
		if (io->in)
			pci_bus_io_read(&vm->pci, port, io->size, io->data);
		else
			pci_bus_io_write(&vm->pci, port, io->size, io->data);
		return;
	}

	/* ACPI PM1a_EVT (0x600), PM1a_CNT (0x604), PM_TMR (0x608, 3.579545 MHz) */
	if (port >= 0x600U && port <= 0x60BU) {
		if (io->in) {
			uint32_t val = 0;
			if (port == 0x604U) {
				val = 1U; /* SCI_EN = 1 (ACPI already enabled) */
			} else if (port == 0x608U) {
				struct timespec ts;
				clock_gettime(CLOCK_MONOTONIC, &ts);
				uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL
					+ (uint64_t)ts.tv_nsec;
				val = (uint32_t)(((ns * 3579545ULL) / 1000000000ULL)
					& 0x00FFFFFFULL);
			}
			memcpy(io->data, &val, io->size <= 4 ? io->size : 4);
		}
		return;
	}

	/* Standard reboot port 0xCF9 / keyboard controller 0x64 reset. */
	if (!io->in && ((port == 0xCF9U && (io->data[0] & 0x06U) != 0) ||
	    (port == 0x64U && io->data[0] == 0xFEU))) {
		vm->running = false;
		return;
	}

	/* Benign legacy ports (POST 0x80, speaker 0x61, CMOS 0x70/0x71). */
	if (io->in) {
		if (port == 0x61U)
			io->data[0] = 0x20U;
		else if (port == 0x71U)
			io->data[0] = 0x00U;
		else
			memset(io->data, 0xFF, io->size);
	}
}


static void
vm_mem_callback(struct nvmm_mem *mem)
{
	struct microvm_state *vm = g_vm;
	uint64_t gpa = mem->gpa;
	uint32_t bar0_off = 0;

	/* In-kernel vLAPIC MMIO */
	if (gpa >= VLAPIC_BASE_GPA && gpa < VLAPIC_BASE_GPA + VLAPIC_SIZE) {
		uint64_t reg = gpa - VLAPIC_BASE_GPA;
		if (mem->write) {
			uint64_t val = 0;
			memcpy(&val, mem->data, mem->size <= 8 ? mem->size : 8);
			(void)nvmm_vlapic_write(mem->mach, mem->vcpu, reg, val);
		} else {
			uint64_t val = 0;
			(void)nvmm_vlapic_read(mem->mach, mem->vcpu, reg, &val);
			memcpy(mem->data, &val, mem->size <= 8 ? mem->size : 8);
		}
		return;
	}

	/* In-kernel vIOAPIC MMIO */
	/* Virtual I/O APIC MMIO: 0x00=IOREGSEL, 0x10=IOWIN, 0x40=EOIR */
	if (gpa >= VIOAPIC_BASE_GPA && gpa < VIOAPIC_BASE_GPA + VIOAPIC_SIZE) {
		uint32_t off = (uint32_t)(gpa - VIOAPIC_BASE_GPA);
		if (off == 0x00U) {
			if (mem->write) {
				uint32_t sel = 0;
				memcpy(&sel, mem->data, mem->size <= 4 ? mem->size : 4);
				vm->vioapic_regsel = sel & 0xFFU;
			} else {
				uint32_t sel = vm->vioapic_regsel;
				memcpy(mem->data, &sel, mem->size <= 4 ? mem->size : 4);
			}
		} else if (off == 0x10U) {
			if (mem->write) {
				uint64_t val = 0;
				memcpy(&val, mem->data, mem->size <= 4 ? mem->size : 4);
				(void)nvmm_vioapic_write(mem->mach, vm->vioapic_regsel, val);
			} else {
				uint64_t val = 0;
				(void)nvmm_vioapic_read(mem->mach, vm->vioapic_regsel, &val);
				memcpy(mem->data, &val, mem->size <= 4 ? mem->size : 4);
			}
		} else if (off == 0x40U && mem->write) {
			uint64_t val = 0;
			memcpy(&val, mem->data, mem->size <= 4 ? mem->size : 4);
			(void)nvmm_vioapic_write(mem->mach, 0x40U, val);
		} else if (!mem->write) {
			memset(mem->data, 0, mem->size);
		}
		return;
	}

	/* Reverse Venus PCI BAR0 Control & Doorbell MMIO */
	if (venus_pci_dev_match_bar0(&vm->venus_dev, gpa, &bar0_off)) {
		if (mem->write) {
			uint32_t val = 0;
			memcpy(&val, mem->data, mem->size <= 4 ? mem->size : 4);
			venus_pci_dev_mmio_write(&vm->venus_dev, bar0_off, val);
			if (bar0_off == VENUS_REG_DOORBELL_G2H && vm->shm_hva != NULL
			    && vm->power_thread_started) {
				const struct venus_shm_header *khdr =
					(const struct venus_shm_header *)vm->shm_hva;
				uint32_t kseq = venus_atomic_load_rlx(&khdr->kdl_scanout.seq);
				if (kseq != vm->kdl_notified_seq && (kseq & 1U) == 0
				    && pthread_mutex_trylock(&vm->power_lock) == 0) {
					vm->kdl_notified_seq = kseq;
					vm->kdl_sync_pending = true;
					pthread_cond_signal(&vm->power_cond);
					pthread_mutex_unlock(&vm->power_lock);
				}
			}
		} else {
			uint32_t val = venus_pci_dev_mmio_read(&vm->venus_dev,
				bar0_off);
			memcpy(mem->data, &val, mem->size <= 4 ? mem->size : 4);
		}
		return;
	}

	if (!mem->write)
		memset(mem->data, 0xFF, mem->size);
}


static uint8_t *
read_entire_file(const char *path, size_t *out_size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return NULL;

	struct stat st;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
	    (uint64_t)st.st_size > (512ULL * 1024ULL * 1024ULL)) {
		close(fd);
		errno = EINVAL;
		return NULL;
	}

	size_t total = (size_t)st.st_size;
	uint8_t *buf = (uint8_t *)malloc(total);
	if (buf == NULL) {
		close(fd);
		return NULL;
	}

	size_t off = 0;
	while (off < total) {
		ssize_t n = read(fd, buf + off, total - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (n == 0)
			break;
		off += (size_t)n;
	}
	close(fd);

	if (off != total) {
		free(buf);
		return NULL;
	}
	*out_size = total;
	return buf;
}


static void
init_code64_seg(struct nvmm_x64_state_seg *seg, uint16_t sel)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
	seg->attrib.type = 0xB;	/* Execute/Read, accessed */
	seg->attrib.s = 1;
	seg->attrib.dpl = 0;
	seg->attrib.p = 1;
	seg->attrib.avl = 0;
	seg->attrib.l = 1;	/* 64-bit mode */
	seg->attrib.def = 0;
	seg->attrib.g = 1;
	seg->limit = 0xFFFFFFFFU;
	seg->base = 0;
}


static void
init_data64_seg(struct nvmm_x64_state_seg *seg, uint16_t sel)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
	seg->attrib.type = 0x3;	/* Read/Write, accessed */
	seg->attrib.s = 1;
	seg->attrib.dpl = 0;
	seg->attrib.p = 1;
	seg->attrib.avl = 0;
	seg->attrib.l = 0;
	seg->attrib.def = 1;
	seg->attrib.g = 1;
	seg->limit = 0xFFFFFFFFU;
	seg->base = 0;
}


static int
setup_vcpu_64bit(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
	const struct linux_boot_info *boot)
{
	struct nvmm_x64_state *state = vcpu->state;
	memset(state, 0, sizeof(*state));

	init_code64_seg(&state->segs[NVMM_X64_SEG_CS], MICROVM_GDT_CODE64_SEL);
	init_data64_seg(&state->segs[NVMM_X64_SEG_DS], MICROVM_GDT_DATA64_SEL);
	init_data64_seg(&state->segs[NVMM_X64_SEG_ES], MICROVM_GDT_DATA64_SEL);
	init_data64_seg(&state->segs[NVMM_X64_SEG_SS], MICROVM_GDT_DATA64_SEL);
	init_data64_seg(&state->segs[NVMM_X64_SEG_FS], MICROVM_GDT_DATA64_SEL);
	init_data64_seg(&state->segs[NVMM_X64_SEG_GS], MICROVM_GDT_DATA64_SEL);

	state->segs[NVMM_X64_SEG_GDT].base = boot->gdt_gpa;
	state->segs[NVMM_X64_SEG_GDT].limit = boot->gdt_limit;

	state->segs[NVMM_X64_SEG_IDT].base = 0;
	state->segs[NVMM_X64_SEG_IDT].limit = 0;

	/* LDT unusable/empty, TR 64-bit busy TSS (required by VMX) */
	state->segs[NVMM_X64_SEG_LDT].attrib.type = 0x2;
	state->segs[NVMM_X64_SEG_LDT].attrib.p = 1;

	state->segs[NVMM_X64_SEG_TR].attrib.type = 0xB;
	state->segs[NVMM_X64_SEG_TR].attrib.p = 1;
	state->segs[NVMM_X64_SEG_TR].limit = 0x67;

	state->crs[NVMM_X64_CR_CR0] = 0x80050033ULL; /* PG|AM|WP|NE|ET|MP|PE */
	state->crs[NVMM_X64_CR_CR3] = boot->pml4_gpa;
	state->crs[NVMM_X64_CR_CR4] = 0x00000020ULL; /* PAE */

	state->msrs[NVMM_X64_MSR_EFER] = 0x00000D01ULL; /* NXE|LMA|LME|SCE */
	state->msrs[NVMM_X64_MSR_PAT] = MSR_PAT_DEFAULT;

	state->gprs[NVMM_X64_GPR_RIP] = boot->entry_rip;
	state->gprs[NVMM_X64_GPR_RSI] = boot->boot_params_gpa;
	state->gprs[NVMM_X64_GPR_RSP] = boot->stack_rsp;
	state->gprs[NVMM_X64_GPR_RFLAGS] = 0x00000002ULL;

	state->fpu.fx_cw = 0x037FU;
	state->fpu.fx_mxcsr = 0x1F80U;
	state->fpu.fx_mxcsr_mask = 0xFFFFU;

	return nvmm_vcpu_setstate(mach, vcpu, NVMM_X64_STATE_ALL);
}


static void
handle_rdmsr(struct microvm_state *vm)
{
	uint32_t msr = vm->vcpu.exit->u.rdmsr.msr;
	uint64_t val = 0;

	switch (msr) {
		case MSR_IA32_APICBASE:
			/* BSP | APIC Global Enable | base 0xFEE00000 */
			val = VLAPIC_BASE_GPA | (1ULL << 8) | (1ULL << 11);
			break;
		case MSR_IA32_MISC_ENABLE:
			val = 1ULL; /* Fast strings */
			break;
		case MSR_IA32_PAT:
			val = MSR_PAT_DEFAULT;
			break;
		case MSR_IA32_EFER:
			val = vm->vcpu.state->msrs[NVMM_X64_MSR_EFER];
			break;
		default:
			val = 0;
			break;
	}

	if (nvmm_vcpu_getstate(&vm->mach, &vm->vcpu, NVMM_X64_STATE_GPRS) == 0) {
		vm->vcpu.state->gprs[NVMM_X64_GPR_RAX] = val & 0xFFFFFFFFULL;
		vm->vcpu.state->gprs[NVMM_X64_GPR_RDX] = (val >> 32) & 0xFFFFFFFFULL;
		vm->vcpu.state->gprs[NVMM_X64_GPR_RIP] = vm->vcpu.exit->u.rdmsr.npc;
		(void)nvmm_vcpu_setstate(&vm->mach, &vm->vcpu, NVMM_X64_STATE_GPRS);
	}
}


static void
handle_wrmsr(struct microvm_state *vm)
{
	if (nvmm_vcpu_getstate(&vm->mach, &vm->vcpu, NVMM_X64_STATE_GPRS) == 0) {
		vm->vcpu.state->gprs[NVMM_X64_GPR_RIP] = vm->vcpu.exit->u.wrmsr.npc;
		(void)nvmm_vcpu_setstate(&vm->mach, &vm->vcpu, NVMM_X64_STATE_GPRS);
	}
}


int
microvm_run_nvmm(const struct microvm_config *cfg)
{
	struct microvm_state vm;
	struct linux_boot_info boot_info;
	uint8_t *bzimage = NULL;
	size_t bzimage_size = 0;
	uint8_t *initrd = NULL;
	size_t initrd_size = 0;
	bool mach_created = false;
	bool vcpu_created = false;
	bool ram_mapped = false;
	bool shm_mapped = false;
	bool venus_dev_init = false;
	bool guest_ready = false;
	bool dma_cleanup_failed = false;
	int rc = 0;

	if (cfg == NULL || cfg->kernel_path == NULL)
		return VENUS_ERR_INVALID;

	memset(&vm, 0, sizeof(vm));
	vm.ram_size = cfg->ram_size;
	vm.shm_size = cfg->shm_size;
	vm.shm_area = -1;
	vm.verbose = cfg->verbose;
	vm.running = true;
	pthread_mutex_init(&vm.halt_lock, NULL);
	pthread_cond_init(&vm.halt_cond, NULL);
	pthread_mutex_init(&vm.power_lock, NULL);
	pthread_cond_init(&vm.power_cond, NULL);

	bzimage = read_entire_file(cfg->kernel_path, &bzimage_size);
	if (bzimage == NULL) {
		fprintf(stderr, "gpu_microvm: failed to read kernel '%s': %s\n",
			cfg->kernel_path, strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}

	if (cfg->initrd_path != NULL && cfg->initrd_path[0] != '\0') {
		initrd = read_entire_file(cfg->initrd_path, &initrd_size);
		if (initrd == NULL) {
			fprintf(stderr, "gpu_microvm: failed to read initrd '%s': %s\n",
				cfg->initrd_path, strerror(errno));
			rc = venus_from_errno(errno);
			goto out;
		}
	}

	if (nvmm_init() == -1) {
		fprintf(stderr, "gpu_microvm: nvmm_init failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}

	if (nvmm_machine_create(&vm.mach) == -1) {
		fprintf(stderr, "gpu_microvm: nvmm_machine_create failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}
	mach_created = true;

	/* Reserve HVA & map Guest RAM */
	vm.ram_hva = (uint8_t *)mmap(NULL, (size_t)vm.ram_size,
		PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (vm.ram_hva == MAP_FAILED) {
		vm.ram_hva = NULL;
		rc = venus_from_errno(errno);
		goto out;
	}
	if (nvmm_hva_map(&vm.mach, (uintptr_t)vm.ram_hva, (size_t)vm.ram_size) == -1 ||
	    nvmm_gpa_map(&vm.mach, (uintptr_t)vm.ram_hva, 0,
	        (size_t)vm.ram_size, PROT_READ | PROT_WRITE | PROT_EXEC) == -1) {
		fprintf(stderr, "gpu_microvm: guest RAM map failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}
	ram_mapped = true;

	/* Reserve HVA & map dedicated zero-copy BAR2 SHM area */
	vm.shm_hva = (uint8_t *)mmap(NULL, (size_t)vm.shm_size,
		PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (vm.shm_hva == MAP_FAILED) {
		vm.shm_hva = NULL;
		rc = venus_from_errno(errno);
		goto out;
	}
	if (nvmm_hva_map(&vm.mach, (uintptr_t)vm.shm_hva, (size_t)vm.shm_size) == -1 ||
	    nvmm_gpa_map(&vm.mach, (uintptr_t)vm.shm_hva, VENUS_DEFAULT_BAR2_GPA,
	        (size_t)vm.shm_size, PROT_READ | PROT_WRITE) == -1) {
		fprintf(stderr, "gpu_microvm: BAR2 SHM map failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}
	shm_mapped = true;

	/* Mark the NVMM vmobj area cloneable so RenkuOS host apps map it zero-copy! */
	vm.shm_area = area_for(vm.shm_hva);
	if (vm.shm_area < 0) {
		fprintf(stderr, "gpu_microvm: area_for(shm_hva) failed: %d\n",
			(int)vm.shm_area);
		rc = VENUS_ERR_FAULT;
		goto out;
	}
	status_t st = set_area_protection(vm.shm_area,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (st != B_OK) {
		fprintf(stderr, "gpu_microvm: set_area_protection(B_CLONEABLE_AREA) "
			"failed: %s\n", strerror(st));
		rc = VENUS_ERR_ACCES;
		goto out;
	}

	/* Load Linux bzImage + ACPI + 64-bit identity tables into guest RAM */
	rc = linux_boot_prepare(vm.ram_hva, vm.ram_size, 1,
		bzimage, bzimage_size, initrd, initrd_size, cfg->cmdline,
		&boot_info);
	if (rc < 0) {
		fprintf(stderr, "gpu_microvm: linux_boot_prepare failed: %s\n",
			venus_strerror(rc));
		goto out;
	}

	/* Inject optional extra ACPI tables (e.g., AMD iGPU VFCT VBIOS) */
	for (uint32_t t = 0; t < cfg->acpi_table_count; t++) {
		size_t tsize = 0;
		uint8_t *tbuf = read_entire_file(cfg->acpi_tables[t], &tsize);
		if (tbuf == NULL) {
			fprintf(stderr, "gpu_microvm: failed to read ACPI table '%s': %s\n",
				cfg->acpi_tables[t], strerror(errno));
			rc = venus_from_errno(errno);
			goto out;
		}
		if (tsize >= 76U && memcmp(tbuf, "VFCT", 4) == 0 &&
		    (cfg->has_vfct_bdf || cfg->pt_count > 0)) {
			uint8_t gbus = cfg->has_vfct_bdf ? cfg->vfct_bdf.bus : 0U;
			uint8_t gdev = cfg->has_vfct_bdf ? cfg->vfct_bdf.dev
				: (uint8_t)(VENUS_PCI_SLOT + 1U);
			uint8_t gfunc = cfg->has_vfct_bdf ? cfg->vfct_bdf.func : 0U;
			int prc = linux_boot_patch_vfct_bdf(tbuf, tsize, gbus, gdev, gfunc);
			if (prc < 0) {
				fprintf(stderr, "gpu_microvm: VFCT BDF patch failed for '%s': %s\n",
					cfg->acpi_tables[t], venus_strerror(prc));
				free(tbuf);
				rc = prc;
				goto out;
			}
			fprintf(stderr, "gpu_microvm: patched ACPI VFCT BDF -> %02x:%02x.%u\n",
				gbus, gdev, gfunc);
		}
		int arc = linux_boot_add_acpi_table(vm.ram_hva, vm.ram_size,
			&boot_info, tbuf, tsize);
		free(tbuf);
		if (arc < 0) {
			fprintf(stderr, "gpu_microvm: failed to inject ACPI table '%s': %s\n",
				cfg->acpi_tables[t], venus_strerror(arc));
			rc = arc;
			goto out;
		}
		fprintf(stderr, "gpu_microvm: injected ACPI table '%s' (%zu bytes)\n",
			cfg->acpi_tables[t], tsize);
	}

	/* Initialize virtual devices */
	uart16550_init(&vm.uart, uart_tx_handler, vm_irq_line_handler, &vm);
	pci_bus_init(&vm.pci);

	rc = venus_pci_dev_init(&vm.venus_dev, &vm.pci,
		VENUS_DEFAULT_BAR0_GPA, VENUS_DEFAULT_BAR2_GPA, vm.shm_size,
		vm.shm_hva, (int32_t)vm.shm_area, -1,
		vm_msi_handler, vm_irq_line_handler, &vm);
	if (rc < 0) {
		fprintf(stderr, "gpu_microvm: venus_pci_dev_init failed: %s\n",
			venus_strerror(rc));
		goto out;
	}
	venus_dev_init = true;
	venus_pci_dev_set_slot_allocator(&vm.venus_dev,
		vm_venus_slot_alloc, vm_venus_slot_free, VENUS_CLIENT_SLOT_SIZE);

	rc = venus_pci_dev_start_ctrl_server(&vm.venus_dev, cfg->socket_path);
	if (rc < 0) {
		fprintf(stderr, "gpu_microvm: control server failed on '%s': %s\n",
			cfg->socket_path ? cfg->socket_path : VENUS_CTRL_DEFAULT_SOCKET,
			venus_strerror(rc));
		goto out;
	}

	if (nvmm_vcpu_create(&vm.mach, 0, &vm.vcpu) == -1) {
		fprintf(stderr, "gpu_microvm: nvmm_vcpu_create failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}
	vcpu_created = true;

	struct nvmm_assist_callbacks cbs;
	cbs.io = vm_io_callback;
	cbs.mem = vm_mem_callback;
	if (nvmm_vcpu_configure(&vm.mach, &vm.vcpu, NVMM_VCPU_CONF_CALLBACKS,
		&cbs) == -1) {
		rc = venus_from_errno(errno);
		goto out;
	}

	if (setup_vcpu_64bit(&vm.mach, &vm.vcpu, &boot_info) == -1) {
		fprintf(stderr, "gpu_microvm: setup_vcpu_64bit failed: %s\n",
			strerror(errno));
		rc = venus_from_errno(errno);
		goto out;
	}

	g_stop_requested = 0;
	g_power_req = 0;
	g_watchdog_stop = 0;
	vm.vcpu_thread = pthread_self();
	vm.watchdog_sec = cfg->watchdog_sec;
	g_vm = &vm;

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_signal;
	/* Omit SA_RESTART so SIGTERM/SIGINT/SIGALRM break out of nvmm_vcpu_run cleanly */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGALRM, &sa, NULL);

	// Finish guest-only setup and handle shutdown before touching host PCI.
	if (g_stop_requested)
		goto out;
	rc = vm_attach_passthrough_devices(&vm, cfg);
	if (rc < 0 || g_stop_requested)
		goto out;

	if (pthread_create(&vm.power_thread, NULL, vm_power_thread, &vm) == 0)
		vm.power_thread_started = true;

	/* Publish PID file safely so power_daemon / venus-ctl can signal suspend/resume */
	(void)mkdir("/var/run", 0755);
	(void)unlink(MICROVM_PID_FILE);
	{
		int pfd = open(MICROVM_PID_FILE,
			O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
		if (pfd >= 0) {
			char pbuf[32];
			int pn = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
			if (pn > 0 && (size_t)pn < sizeof(pbuf)) {
				ssize_t wn = write(pfd, pbuf, (size_t)pn);
				(void)wn;
			}
			close(pfd);
		}
	}

	fprintf(stderr, "gpu_microvm: booting Linux (proto 0x%04x, RAM %llu MiB, "
		"BAR2 SHM %llu MiB area_id=%d, socket=%s, watchdog=%us)\n",
		boot_info.boot_protocol_version,
		(unsigned long long)(vm.ram_size >> 20),
		(unsigned long long)(vm.shm_size >> 20),
		(int)vm.shm_area,
		vm.venus_dev.socket_path,
		vm.watchdog_sec);

	uint64_t exit_count = 0;
	while (vm.running && !g_stop_requested && !g_watchdog_stop) {
		int preq = (int)__atomic_exchange_n(&g_power_req, 0, __ATOMIC_ACQ_REL);
		if (preq != 0) {
			if (vm.power_thread_started) {
				pthread_mutex_lock(&vm.power_lock);
				vm.power_pending = preq;
				pthread_cond_signal(&vm.power_cond);
				pthread_mutex_unlock(&vm.power_lock);
			}
		}

		/* Park vCPU in deep idle while host is suspended (~0% CPU) */
		pthread_mutex_lock(&vm.halt_lock);
		if (vm.vcpu_paused && !g_stop_requested && !g_watchdog_stop &&
		    g_power_req == 0) {
			struct timespec pts;
			clock_gettime(CLOCK_REALTIME, &pts);
			pts.tv_nsec += 250000000L; /* 250 ms fallback for SIGTERM/SIGUSR2 */
			if (pts.tv_nsec >= 1000000000L) {
				pts.tv_sec++;
				pts.tv_nsec -= 1000000000L;
			}
			(void)pthread_cond_timedwait(&vm.halt_cond, &vm.halt_lock, &pts);
		}
		bool paused_now = vm.vcpu_paused;
		pthread_mutex_unlock(&vm.halt_lock);
		if (paused_now)
			continue;
		if (nvmm_vcpu_run(&vm.mach, &vm.vcpu) == -1) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "gpu_microvm: nvmm_vcpu_run failed: %s\n",
				strerror(errno));
			rc = venus_from_errno(errno);
			break;
		}
		if (!guest_ready) {
			const struct venus_shm_header *hdr =
				(const struct venus_shm_header *)vm.shm_hva;
			guest_ready = (venus_atomic_load_acq(&hdr->guest_status)
				& VENUS_STATUS_GUEST_READY) != 0;
		}
		if (g_stop_requested || g_watchdog_stop)
			break;
		exit_count++;
		if (vm.verbose && (exit_count <= 20 || (exit_count % 50000) == 0)) {
			uint64_t rip = 0;
			if (nvmm_vcpu_getstate(&vm.mach, &vm.vcpu, NVMM_X64_STATE_GPRS) == 0)
				rip = vm.vcpu.state->gprs[NVMM_X64_GPR_RIP];
			fprintf(stderr, "gpu_microvm: [exit #%llu] reason=0x%llx rip=0x%llx\n",
				(unsigned long long)exit_count,
				(unsigned long long)vm.vcpu.exit->reason,
				(unsigned long long)rip);
			fflush(stderr);
		}

		switch (vm.vcpu.exit->reason) {
			case NVMM_VCPU_EXIT_NONE:
				break;

			case NVMM_VCPU_EXIT_IO:
				if (nvmm_assist_io(&vm.mach, &vm.vcpu) == -1) {
					fprintf(stderr, "gpu_microvm: nvmm_assist_io failed\n");
					vm.running = false;
				}
				break;

			case NVMM_VCPU_EXIT_MEMORY:
				if (nvmm_assist_mem(&vm.mach, &vm.vcpu) == -1) {
					fprintf(stderr,
						"gpu_microvm: nvmm_assist_mem failed at gpa=0x%llx\n",
						(unsigned long long)vm.vcpu.exit->u.mem.gpa);
					vm.running = false;
				}
				break;

			case NVMM_VCPU_EXIT_HALTED: {
				struct timespec ts;
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 20000000L; /* 20 ms fallback; MSI/IRQ wakes immediately */
				if (ts.tv_nsec >= 1000000000L) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000L;
				}
				pthread_mutex_lock(&vm.halt_lock);
				if (!vm.wakeup_pending && vm.running
				    && !g_stop_requested && !g_watchdog_stop)
					pthread_cond_timedwait(&vm.halt_cond, &vm.halt_lock, &ts);
				vm.wakeup_pending = false;
				pthread_mutex_unlock(&vm.halt_lock);
				break;
			}

			case NVMM_VCPU_EXIT_RDMSR:
				handle_rdmsr(&vm);
				break;

			case NVMM_VCPU_EXIT_WRMSR:
				handle_wrmsr(&vm);
				break;

			case NVMM_VCPU_EXIT_INT_READY:
			case NVMM_VCPU_EXIT_NMI_READY:
			case NVMM_VCPU_EXIT_TPR_CHANGED:
				break;

			case NVMM_VCPU_EXIT_MONITOR:
			case NVMM_VCPU_EXIT_MWAIT:
				if (nvmm_vcpu_getstate(&vm.mach, &vm.vcpu,
				    NVMM_X64_STATE_GPRS) == 0) {
					vm.vcpu.state->gprs[NVMM_X64_GPR_RIP] =
						vm.vcpu.exit->u.insn.npc;
					(void)nvmm_vcpu_setstate(&vm.mach, &vm.vcpu,
						NVMM_X64_STATE_GPRS);
				}
				break;

			case NVMM_VCPU_EXIT_SHUTDOWN: {
				uint64_t rip = 0, cr0 = 0, cr3 = 0;
				if (nvmm_vcpu_getstate(&vm.mach, &vm.vcpu,
				    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_CRS) == 0) {
					rip = vm.vcpu.state->gprs[NVMM_X64_GPR_RIP];
					cr0 = vm.vcpu.state->crs[NVMM_X64_CR_CR0];
					cr3 = vm.vcpu.state->crs[NVMM_X64_CR_CR3];
				}
				fprintf(stderr, "gpu_microvm: guest shutdown "
					"(RIP=0x%llx CR0=0x%llx CR3=0x%llx)\n",
					(unsigned long long)rip,
					(unsigned long long)cr0,
					(unsigned long long)cr3);
				fflush(stderr);
				vm.running = false;
				break;
			}

			default: {
				uint64_t rip = 0, cr0 = 0, cr3 = 0;
				if (nvmm_vcpu_getstate(&vm.mach, &vm.vcpu,
				    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_CRS) == 0) {
					rip = vm.vcpu.state->gprs[NVMM_X64_GPR_RIP];
					cr0 = vm.vcpu.state->crs[NVMM_X64_CR_CR0];
					cr3 = vm.vcpu.state->crs[NVMM_X64_CR_CR3];
				}
				fprintf(stderr, "gpu_microvm: unhandled exit reason 0x%llx "
					"(RIP=0x%llx CR0=0x%llx CR3=0x%llx)\n",
					(unsigned long long)vm.vcpu.exit->reason,
					(unsigned long long)rip,
					(unsigned long long)cr0,
					(unsigned long long)cr3);
				fflush(stderr);
				vm.running = false;
				break;
			}
		}
	}

	/*
	 * On clean SIGTERM/SIGINT shutdown with an active passthrough GPU,
	 * ask venus_guestd to blank the panel backlight and disable DRM CRTC
	 * scanout before we tear down VT-d/PCI (avoids scrambled framebuffer
	 * noise right before reboot).
	 */
	pthread_mutex_lock(&vm.halt_lock);
	bool vcpu_was_paused = vm.vcpu_paused;
	pthread_mutex_unlock(&vm.halt_lock);
	if (g_stop_requested && vm.running && !vcpu_was_paused &&
	    vm.pt_active_count > 0 && vm.shm_hva != NULL) {
		struct venus_shm_header *hdr =
			(struct venus_shm_header *)vm.shm_hva;
		if ((venus_atomic_load_acq(&hdr->guest_status)
		    & VENUS_STATUS_GUEST_READY) != 0) {
			uint32_t hst = venus_atomic_load_rlx(&hdr->host_status);
			venus_atomic_store_rel(&hdr->host_status,
				hst | VENUS_STATUS_HOST_SHUTDOWN);
			venus_pci_dev_kick_guest(&vm.venus_dev);

			struct timespec start_ts, now_ts;
			clock_gettime(CLOCK_MONOTONIC, &start_ts);
			uint64_t start_ms = (uint64_t)start_ts.tv_sec * 1000ULL
				+ (uint64_t)start_ts.tv_nsec / 1000000ULL;
			unsigned int eintr_streak = 0;

			while ((venus_atomic_load_acq(&hdr->guest_status)
			    & VENUS_STATUS_GUEST_BLANKED) == 0) {
				clock_gettime(CLOCK_MONOTONIC, &now_ts);
				uint64_t now_ms = (uint64_t)now_ts.tv_sec * 1000ULL
					+ (uint64_t)now_ts.tv_nsec / 1000000ULL;
				if (now_ms - start_ms >= 150ULL)
					break;
				if (nvmm_vcpu_run(&vm.mach, &vm.vcpu) == -1) {
					if (errno == EINTR && ++eintr_streak < 8U)
						continue;
					break;
				}
				eintr_streak = 0;
				switch (vm.vcpu.exit->reason) {
					case NVMM_VCPU_EXIT_IO:
						if (nvmm_assist_io(&vm.mach, &vm.vcpu) == -1)
							goto out;
						break;
					case NVMM_VCPU_EXIT_MEMORY:
						if (nvmm_assist_mem(&vm.mach, &vm.vcpu) == -1)
							goto out;
						break;
					case NVMM_VCPU_EXIT_RDMSR:
						handle_rdmsr(&vm);
						break;
					case NVMM_VCPU_EXIT_WRMSR:
						handle_wrmsr(&vm);
						break;
					case NVMM_VCPU_EXIT_HALTED: {
						struct timespec ts;
						clock_gettime(CLOCK_REALTIME, &ts);
						ts.tv_nsec += 5000000L;
						if (ts.tv_nsec >= 1000000000L) {
							ts.tv_sec++;
							ts.tv_nsec -= 1000000000L;
						}
						pthread_mutex_lock(&vm.halt_lock);
						if (!vm.wakeup_pending)
							pthread_cond_timedwait(&vm.halt_cond, &vm.halt_lock, &ts);
						vm.wakeup_pending = false;
						pthread_mutex_unlock(&vm.halt_lock);
						break;
					}
					case NVMM_VCPU_EXIT_NONE:
					case NVMM_VCPU_EXIT_INT_READY:
					case NVMM_VCPU_EXIT_NMI_READY:
					case NVMM_VCPU_EXIT_TPR_CHANGED:
						break;
					default:
						goto out;
				}
			}
		}
	}

out:
	if (!guest_ready && venus_dev_init) {
		const struct venus_shm_header *hdr =
			(const struct venus_shm_header *)vm.shm_hva;
		guest_ready = (venus_atomic_load_acq(&hdr->guest_status)
			& VENUS_STATUS_GUEST_READY) != 0;
	}
	g_vm = NULL;
	{
		struct stat mst;
		if (lstat(MICROVM_PID_FILE, &mst) == 0 &&
		    S_ISREG(mst.st_mode) && mst.st_uid == geteuid()) {
			unlink(MICROVM_PID_FILE);
		}
	}
	if (vm.power_thread_started) {
		pthread_mutex_lock(&vm.power_lock);
		vm.power_stop = true;
		pthread_cond_signal(&vm.power_cond);
		pthread_mutex_unlock(&vm.power_lock);
	}
	/*
	 * Stop broker sockets BEFORE joining vm.power_thread so any in-flight
	 * power/policy RPC wakes immediately with VENUS_ERR_PIPE instead of
	 * stalling shutdown for VENUS_DEFAULT_TIMEOUT_MS after the vCPU stopped.
	 */
	if (venus_dev_init)
		venus_pci_dev_stop_ctrl_server(&vm.venus_dev);
	if (vm.power_thread_started)
		pthread_join(vm.power_thread, NULL);
	(void)venus_dgpu_write_state_file(VENUS_DGPU_STATE_PATH, false, false,
		NULL, NULL);
	if (venus_dev_init)
		venus_pci_dev_destroy(&vm.venus_dev);
	pci_bus_destroy(&vm.pci);
	if (vcpu_created)
		nvmm_vcpu_destroy(&vm.mach, &vm.vcpu);
	for (uint32_t i = 0; i < MICROVM_MAX_PT_DEVICES; i++) {
		if (!vm.pt_slots[i].active)
			continue;
		if (nvmm_pci_detach(&vm.mach, vm.pt_slots[i].pt_handle) == -1) {
			dma_cleanup_failed = true;
			break;
		}
		vm.pt_slots[i].active = false;
	}
	if (!dma_cleanup_failed && vm.iommu_shm_mapped) {
		dma_cleanup_failed = nvmm_iommu_unmap(&vm.mach, VENUS_DEFAULT_BAR2_GPA,
			(size_t)vm.shm_size) == -1;
	}
	if (!dma_cleanup_failed && vm.iommu_ram_mapped) {
		dma_cleanup_failed = nvmm_iommu_unmap(&vm.mach, 0,
			(size_t)vm.ram_size) == -1;
	}
	if (!dma_cleanup_failed && shm_mapped) {
		nvmm_gpa_unmap(&vm.mach, (uintptr_t)vm.shm_hva,
			VENUS_DEFAULT_BAR2_GPA, (size_t)vm.shm_size);
		nvmm_hva_unmap(&vm.mach, (uintptr_t)vm.shm_hva, (size_t)vm.shm_size);
	} else if (!shm_mapped && vm.shm_hva != NULL) {
		munmap(vm.shm_hva, (size_t)vm.shm_size);
	}
	if (!dma_cleanup_failed && ram_mapped) {
		nvmm_gpa_unmap(&vm.mach, (uintptr_t)vm.ram_hva, 0,
			(size_t)vm.ram_size);
		nvmm_hva_unmap(&vm.mach, (uintptr_t)vm.ram_hva, (size_t)vm.ram_size);
	} else if (!ram_mapped && vm.ram_hva != NULL) {
		munmap(vm.ram_hva, (size_t)vm.ram_size);
	}
	if (mach_created && nvmm_machine_destroy(&vm.mach) == -1)
		dma_cleanup_failed = true;
	if (dma_cleanup_failed) {
		fprintf(stderr, "gpu_microvm: DMA cleanup not confirmed; reboot with Venus disabled\n");
	}

	// Keep App Server's boot rendezvous until devices and mappings are released.
	struct stat marker;
	if (lstat("/tmp/renku-venus.booting", &marker) == 0
		&& S_ISREG(marker.st_mode) && marker.st_uid == geteuid()) {
		unlink("/tmp/renku-venus.booting");
	}
	free(initrd);
	free(bzimage);
	pthread_cond_destroy(&vm.power_cond);
	pthread_mutex_destroy(&vm.power_lock);
	pthread_cond_destroy(&vm.halt_cond);
	pthread_mutex_destroy(&vm.halt_lock);
	if (dma_cleanup_failed)
		return MICROVM_EXIT_DMA_UNCERTAIN;
	if (g_stop_requested)
		return MICROVM_EXIT_OK;
	if (cfg->pt_count > 0 && !guest_ready)
		return MICROVM_EXIT_PASSTHROUGH_STARTUP;
	if (vm.watchdog_tripped || g_watchdog_stop)
		return MICROVM_EXIT_WATCHDOG;
	if (rc != 0)
		return MICROVM_EXIT_ERROR;
	if (!vm.running)
		return MICROVM_EXIT_GUEST_CRASH;
	return MICROVM_EXIT_OK;
}

#else

int
microvm_run_nvmm(const struct microvm_config *cfg)
{
	(void)cfg;
	fprintf(stderr, "gpu_microvm: NVMM hypervisor backend requires RenkuOS/Haiku x86_64\n");
	return VENUS_ERR_NOSYS;
}

#endif
