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

static volatile sig_atomic_t g_stop_requested = 0;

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

	pthread_mutex_t halt_lock;
	pthread_cond_t halt_cond;
	bool wakeup_pending;
	bool running;
	bool verbose;
};

static struct microvm_state *g_vm = NULL;


static void
handle_signal(int sig)
{
	(void)sig;
	/* Async-signal-safe only: HLT timedwait polls every 5 ms. */
	g_stop_requested = 1;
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
	if (gpa >= VIOAPIC_BASE_GPA && gpa < VIOAPIC_BASE_GPA + VIOAPIC_SIZE) {
		uint32_t reg = (uint32_t)(gpa - VIOAPIC_BASE_GPA);
		if (mem->write) {
			uint64_t val = 0;
			memcpy(&val, mem->data, mem->size <= 8 ? mem->size : 8);
			(void)nvmm_vioapic_write(mem->mach, reg, val);
		} else {
			uint64_t val = 0;
			(void)nvmm_vioapic_read(mem->mach, reg, &val);
			memcpy(mem->data, &val, mem->size <= 8 ? mem->size : 8);
		}
		return;
	}

	/* Reverse Venus PCI BAR0 Control & Doorbell MMIO */
	if (venus_pci_dev_match_bar0(&vm->venus_dev, gpa, &bar0_off)) {
		if (mem->write) {
			uint32_t val = 0;
			memcpy(&val, mem->data, mem->size <= 4 ? mem->size : 4);
			venus_pci_dev_mmio_write(&vm->venus_dev, bar0_off, val);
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
	int fd = open(path, O_RDONLY);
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

	g_vm = &vm;
	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);

	fprintf(stderr, "gpu_microvm: booting Linux (proto 0x%04x, RAM %llu MiB, "
		"BAR2 SHM %llu MiB area_id=%d, socket=%s)\n",
		boot_info.boot_protocol_version,
		(unsigned long long)(vm.ram_size >> 20),
		(unsigned long long)(vm.shm_size >> 20),
		(int)vm.shm_area,
		vm.venus_dev.socket_path);

	while (vm.running && !g_stop_requested) {
		if (nvmm_vcpu_run(&vm.mach, &vm.vcpu) == -1) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "gpu_microvm: nvmm_vcpu_run failed: %s\n",
				strerror(errno));
			rc = venus_from_errno(errno);
			break;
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
				ts.tv_nsec += 5000000L; /* 5 ms */
				if (ts.tv_nsec >= 1000000000L) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000L;
				}
				pthread_mutex_lock(&vm.halt_lock);
				if (!vm.wakeup_pending && vm.running && !g_stop_requested)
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

			case NVMM_VCPU_EXIT_SHUTDOWN:
				fprintf(stderr, "gpu_microvm: guest shutdown\n");
				vm.running = false;
				break;

			default:
				if (vm.verbose) {
					fprintf(stderr, "gpu_microvm: exit reason 0x%llx\n",
						(unsigned long long)vm.vcpu.exit->reason);
				}
				vm.running = false;
				break;
		}
	}

out:
	g_vm = NULL;
	venus_pci_dev_destroy(&vm.venus_dev);
	pci_bus_destroy(&vm.pci);
	if (vcpu_created)
		nvmm_vcpu_destroy(&vm.mach, &vm.vcpu);
	if (shm_mapped) {
		nvmm_gpa_unmap(&vm.mach, (uintptr_t)vm.shm_hva,
			VENUS_DEFAULT_BAR2_GPA, (size_t)vm.shm_size);
		nvmm_hva_unmap(&vm.mach, (uintptr_t)vm.shm_hva, (size_t)vm.shm_size);
	} else if (vm.shm_hva != NULL) {
		munmap(vm.shm_hva, (size_t)vm.shm_size);
	}
	if (ram_mapped) {
		nvmm_gpa_unmap(&vm.mach, (uintptr_t)vm.ram_hva, 0,
			(size_t)vm.ram_size);
		nvmm_hva_unmap(&vm.mach, (uintptr_t)vm.ram_hva, (size_t)vm.ram_size);
	} else if (vm.ram_hva != NULL) {
		munmap(vm.ram_hva, (size_t)vm.ram_size);
	}
	if (mach_created)
		nvmm_machine_destroy(&vm.mach);
	free(initrd);
	free(bzimage);
	pthread_cond_destroy(&vm.halt_cond);
	pthread_mutex_destroy(&vm.halt_lock);
	return rc;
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
