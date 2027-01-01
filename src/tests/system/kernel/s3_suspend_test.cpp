/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "s3_context.h"


static void
test_struct_layout_and_offsets()
{
	assert(offsetof(S3CpuContext, rbx) == S3_CTX_RBX);
	assert(offsetof(S3CpuContext, rbp) == S3_CTX_RBP);
	assert(offsetof(S3CpuContext, r12) == S3_CTX_R12);
	assert(offsetof(S3CpuContext, r13) == S3_CTX_R13);
	assert(offsetof(S3CpuContext, r14) == S3_CTX_R14);
	assert(offsetof(S3CpuContext, r15) == S3_CTX_R15);
	assert(offsetof(S3CpuContext, rsp) == S3_CTX_RSP);
	assert(offsetof(S3CpuContext, rip) == S3_CTX_RIP);
	assert(offsetof(S3CpuContext, rflags) == S3_CTX_RFLAGS);
	assert(offsetof(S3CpuContext, cr0) == S3_CTX_CR0);
	assert(offsetof(S3CpuContext, cr3) == S3_CTX_CR3);
	assert(offsetof(S3CpuContext, cr4) == S3_CTX_CR4);
	assert(offsetof(S3CpuContext, gdtr) == S3_CTX_GDTR);
	assert(offsetof(S3CpuContext, idtr) == S3_CTX_IDTR);
	assert(offsetof(S3CpuContext, tr) == S3_CTX_TR);
	assert(offsetof(S3CpuContext, gs_base) == S3_CTX_GS_BASE);

	assert(offsetof(S3TrampolineHeader, gdt_limit) == S3_HDR_GDTR);
	assert(offsetof(S3TrampolineHeader, gdt_base) == S3_HDR_GDTR + 2);
	assert(offsetof(S3TrampolineHeader, temp_pml4) == S3_HDR_TEMP_PML4);
	assert(offsetof(S3TrampolineHeader, efer_mask) == S3_HDR_EFER_MASK);
	assert(offsetof(S3TrampolineHeader, entry_32) == S3_HDR_ENTRY_32);
	assert(offsetof(S3TrampolineHeader, entry_64) == S3_HDR_ENTRY_64);
	assert(offsetof(S3TrampolineHeader, context_ptr) == S3_HDR_CONTEXT_PTR);
	assert(offsetof(S3TrampolineHeader, restore_fn) == S3_HDR_RESTORE_FN);
	assert(offsetof(S3TrampolineHeader, gdt) == S3_HDR_GDT);
	assert(sizeof(S3TrampolineHeader) <= 128);
}


static void
test_clear_tss_busy_bit()
{
	// Simulated 64-bit TSS descriptor: type 0xB (busy) at bits 43..40, P=1.
	uint64 busy = 0x00008b0000000067ULL | 0x12340000ULL;
	uint64 expected = 0x0000890000000067ULL | 0x12340000ULL;

	s3_clear_tss_busy_bit(&busy);
	assert(busy == expected);

	// Idempotent when already clear.
	s3_clear_tss_busy_bit(&busy);
	assert(busy == expected);

	// Safe on NULL.
	s3_clear_tss_busy_bit(NULL);
}


static void
test_build_temp_page_tables()
{
	uint64 pml4[512];
	uint64 pdpt[512];
	uint64 pd[512];
	uint64 kernelPml4[512];

	memset(pml4, 0xaa, sizeof(pml4));
	memset(pdpt, 0xaa, sizeof(pdpt));
	memset(pd, 0xaa, sizeof(pd));
	memset(kernelPml4, 0, sizeof(kernelPml4));
	kernelPml4[256] = 0x12345003ULL;
	kernelPml4[511] = 0x98765003ULL;

	// Reject unaligned, too-low, too-high, and NULL arguments.
	assert(!s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, 0x4001));
	assert(!s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, 0x3000));
	assert(!s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, 0x8d000));
	assert(!s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, 0x90000));
	assert(!s3_build_temp_page_tables(NULL, pdpt, pd, kernelPml4, 0x8000));
	assert(!s3_build_temp_page_tables(pml4, pdpt, pd, NULL, 0x8000));

	// Valid trampoline address below 1 MiB (4-page layout).
	const uint64 phys = 0x8000ULL;
	assert(s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, phys));
	assert(pml4[0] == ((phys + 0x2000ULL) | 0x3ULL));
	for (int i = 1; i < 256; i++)
		assert(pml4[i] == 0);
	assert(pml4[256] == kernelPml4[256]);
	assert(pml4[511] == kernelPml4[511]);
	assert(pdpt[0] == ((phys + 0x3000ULL) | 0x3ULL));
	for (int i = 1; i < 512; i++)
		assert(pdpt[i] == 0);
	assert(pd[0] == 0x83ULL);
	for (int i = 1; i < 512; i++)
		assert(pd[i] == 0);
	// Exact upper boundary (0x8c000 + 4*0x1000 == 0x90000) succeeds.
	assert(s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4, 0x8c000));

	// SIPI vector check (page frame <= 0x90).
	assert((phys >> 12) == 0x08);
}


static void
test_timeout_and_flags()
{
	assert(s3_timeout_ms_to_rtc_seconds(0) == 0);
	assert(s3_timeout_ms_to_rtc_seconds(1) == 1);
	assert(s3_timeout_ms_to_rtc_seconds(1000) == 1);
	assert(s3_timeout_ms_to_rtc_seconds(1001) == 2);
	assert(s3_timeout_ms_to_rtc_seconds(3000) == 3);
	assert(s3_timeout_ms_to_rtc_seconds(0xffffffffU) == 4294968U);

	assert(s3_validate_flags(0, 0x7));
	assert(s3_validate_flags(0x5, 0x7));
	assert(!s3_validate_flags(0x8, 0x7));
	assert(!s3_validate_flags(0x8000, 0x7));
}


int
main()
{
	test_struct_layout_and_offsets();
	test_clear_tss_busy_bit();
	test_build_temp_page_tables();
	test_timeout_and_flags();
	printf("s3_suspend_test: PASS (4/4 test groups)\n");
	return 0;
}
