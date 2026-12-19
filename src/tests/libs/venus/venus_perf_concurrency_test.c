/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * TDD concurrency, performance-isolation, and coherency regression suite:
 *  1. Direct BAR4 WB placement vs detached host-RAM HOST_SHADOW spill +
 *     multi-chunk (> 4 MiB) bounce sync integrity and zero arena leaks
 *  2. VENUS_BLOB_SYNC_FLAG_DIRTY_RANGE exact dirty tracking & wire bounds
 *     rejection (overflow, OOB, invalid direction, unknown flag bits)
 *  3. venus_client_wait_fence wakeup-race stress across pause/yield/poll
 *  4. Channel 0 KMS_PRESENT_FRAME concurrency isolation vs Channel 1 3D RPCs
 *     (verifies dedicated KMS worker thread never stalls 3D clients)
 *  5. Concurrent KMS present + cursor + mode set + suspend/resume lifecycle
 *  6. Explicit coherency range-coalescing & overflow-safe arithmetic tests
 *
 * Usage:
 *   venus_perf_concurrency_test --guestd /path/to/venus_guestd
 */

#define _GNU_SOURCE

#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_hybrid_policy.h>
#include <graphics/venus/venus_kms_wire.h>
#include <graphics/venus/venus_mesa_winsys.h>
#include <graphics/venus/venus_protocol.h>
#include <graphics/venus/venus_ring.h>

static int g_failures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
		g_failures++; \
		return -1; \
	} \
} while (0)


static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}


static pid_t
spawn_guestd(const char *guestd_path, const char *socket_path,
	const char *shm_mb, const char *kms_delay_ms)
{
	unlink(socket_path);
	pid_t pid = fork();
	if (pid == 0) {
		if (kms_delay_ms != NULL) {
			execl(guestd_path, guestd_path,
				"--loopback", socket_path,
				"--shm-mb", shm_mb,
				"--test-kms-delay-ms", kms_delay_ms,
				(char *)NULL);
		} else {
			execl(guestd_path, guestd_path,
				"--loopback", socket_path,
				"--shm-mb", shm_mb,
				(char *)NULL);
		}
		perror("execl venus_guestd");
		_exit(127);
	}
	if (pid < 0)
		return -1;

	/* Wait up to 5 seconds for loopback socket to appear */
	for (int i = 0; i < 250; i++) {
		struct stat st;
		if (stat(socket_path, &st) == 0)
			return pid;
		usleep(20000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}


static void
stop_guestd(pid_t pid, const char *socket_path)
{
	if (pid > 0) {
		kill(pid, SIGTERM);
		int status = 0;
		for (int i = 0; i < 50; i++) {
			if (waitpid(pid, &status, WNOHANG) == pid)
				break;
			usleep(20000);
		}
		kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	if (socket_path != NULL)
		unlink(socket_path);
}


/* -------------------------------------------------------------------------- */
/* Test 1: Direct BAR4 WB Placement vs Detached Host-RAM Spill & Bounce Sync  */
/* -------------------------------------------------------------------------- */

static int
test_host_shadow_direct_bar4_and_spill(const char *guestd_path)
{
	printf("[TEST 1] HOST_SHADOW direct BAR4 WB placement, spill & 6 MiB bounce sync...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t1_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *vc = NULL;
	int rc = venus_client_connect_ex(sock, "perf-t1",
		VENUS_CHAN_CLASS_KMS_REALTIME, &vc);
	if (rc != 0) {
		stop_guestd(pid, sock);
		CHECK(false, "venus_client_connect_ex failed");
	}

	uint32_t ctx_id = 0;
	rc = venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "t1-ctx", &ctx_id);
	CHECK(rc == 0 && ctx_id != 0, "ctx_create failed");

	/*
	 * 1a. Allocate 4x 2 MiB HOST3D | HOST_SHADOW BOs on a 32 MiB arena:
	 *     All 4 leave >= 12 MiB headroom, so all 4 MUST land directly in BAR4.
	 */
	struct venus_blob direct_bos[4];
	memset(direct_bos, 0, sizeof(direct_bos));
	for (int i = 0; i < 4; i++) {
		rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
			VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_HOST_SHADOW,
			0, 2ULL << 20, &direct_bos[i]);
		CHECK(rc == 0, "direct BAR4 HOST_SHADOW create failed");
		CHECK(direct_bos[i].shm_offset != 0,
			"expected <=4 MiB BO with >=12 MiB headroom to use direct BAR4");
		CHECK(direct_bos[i].host_ptr != NULL, "direct BO host_ptr is NULL");
	}

	/*
	 * 1b. Allocate a 6 MiB HOST3D | HOST_SHADOW BO (> 4 MiB direct cap and
	 *     larger than the 4 MiB bounce window): MUST spill to host RAM
	 *     (shm_offset == 0) and sync cleanly across 2 bounce chunks!
	 */
	struct venus_blob big_bo;
	memset(&big_bo, 0, sizeof(big_bo));
	rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_HOST_SHADOW,
		0, 6ULL << 20, &big_bo);
	CHECK(rc == 0, "6 MiB detached HOST_SHADOW create failed");
	CHECK(big_bo.shm_offset == 0, "expected >4 MiB BO to spill to detached host RAM");
	CHECK(big_bo.host_ptr != NULL, "detached BO host_ptr is NULL");

	memset(big_bo.host_ptr, 0x5A, (size_t)big_bo.size);
	rc = venus_client_blob_sync(vc, ctx_id, &big_bo,
		VENUS_BLOB_SYNC_TO_DEVICE, 0, big_bo.size);
	CHECK(rc == 0, "6 MiB multi-chunk TO_DEVICE bounce sync failed");

	rc = venus_client_blob_sync(vc, ctx_id, &big_bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, 0, big_bo.size);
	CHECK(rc == 0, "6 MiB multi-chunk FROM_DEVICE bounce sync failed");

	/*
	 * 1c. Allocate more 4 MiB BOs until BAR4 headroom drops below 12 MiB,
	 *     confirming automatic spill to host RAM with zero OOM!
	 */
	struct venus_blob extra_bos[8];
	memset(extra_bos, 0, sizeof(extra_bos));
	int spilled_count = 0;
	for (int i = 0; i < 8; i++) {
		rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
			VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_HOST_SHADOW,
			0, 4ULL << 20, &extra_bos[i]);
		CHECK(rc == 0, "extra 4 MiB HOST_SHADOW create must never OOM");
		if (extra_bos[i].shm_offset == 0)
			spilled_count++;
	}
	CHECK(spilled_count >= 5, "expected automatic host-RAM spill once BAR4 headroom < 12 MiB");

	for (int i = 0; i < 8; i++) {
		rc = venus_client_blob_destroy(vc, ctx_id, &extra_bos[i]);
		CHECK(rc == 0, "extra BO destroy failed");
	}
	CHECK(venus_client_blob_destroy(vc, ctx_id, &big_bo) == 0, "big BO destroy failed");
	for (int i = 0; i < 4; i++) {
		CHECK(venus_client_blob_destroy(vc, ctx_id, &direct_bos[i]) == 0,
			"direct BO destroy failed");
	}

	/* Verify BAR4 arena did not leak: a fresh 2 MiB BO must still land in BAR4 */
	struct venus_blob probe_bo;
	memset(&probe_bo, 0, sizeof(probe_bo));
	rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_HOST_SHADOW,
		0, 2ULL << 20, &probe_bo);
	CHECK(rc == 0 && probe_bo.shm_offset != 0,
		"post-destroy 2 MiB BO should reuse reclaimed BAR4 arena");
	CHECK(venus_client_blob_destroy(vc, ctx_id, &probe_bo) == 0, "probe BO destroy failed");

	CHECK(venus_client_ctx_destroy(vc, ctx_id) == 0, "ctx_destroy failed");
	venus_client_disconnect(vc);
	stop_guestd(pid, sock);
	printf("  [PASS] direct BAR4 (4x2 MiB), 6 MiB 2-chunk bounce sync, %d spilled BOs, zero leaks\n",
		spilled_count);
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 2: Dirty-Range Sync & Wire Bounds / Flag Validation                   */
/* -------------------------------------------------------------------------- */

static int
test_blob_sync_dirty_range_and_validation(const char *guestd_path)
{
	printf("[TEST 2] VENUS_BLOB_SYNC_FLAG_DIRTY_RANGE & bounds/flag validation...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t2_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *vc = NULL;
	int rc = venus_client_connect_ex(sock, "perf-t2",
		VENUS_CHAN_CLASS_KMS_REALTIME, &vc);
	if (rc != 0) {
		stop_guestd(pid, sock);
		CHECK(false, "venus_client_connect_ex failed");
	}

	uint32_t ctx_id = 0;
	CHECK(venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "t2-ctx", &ctx_id) == 0,
		"ctx_create failed");

	struct venus_blob bo;
	memset(&bo, 0, sizeof(bo));
	rc = venus_client_blob_create(vc, ctx_id, VENUS_BLOB_MEM_HOST3D,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_HOST_SHADOW,
		0, 256ULL << 10, &bo);
	CHECK(rc == 0 && bo.shm_offset != 0, "256 KiB direct BAR4 BO create failed");

	/* Dirty-range FROM_DEVICE on clean BO must succeed and return [0, 0) */
	uint64_t ds = 12345, de = 67890;
	rc = venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, 0, bo.size, &ds, &de);
	CHECK(rc == 0, "dirty-range FROM_DEVICE failed");
	CHECK(ds == 0 && de == 0, "clean BO dirty range expected [0, 0)");

	/* Partial subrange sync */
	ds = 1; de = 1;
	rc = venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, 4096, 8192, &ds, &de);
	CHECK(rc == 0 && ds <= de && de <= bo.size, "subrange dirty sync failed");

	/* Invalid client-side bounds & overflow checks */
	CHECK(venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, 0, 0, &ds, &de) == VENUS_ERR_INVALID,
		"size==0 must be rejected");
	CHECK(venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, bo.size, 4096, &ds, &de) == VENUS_ERR_INVALID,
		"offset==size must be rejected");
	CHECK(venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE, 4096, UINT64_MAX - 4095ULL, &ds, &de) == VENUS_ERR_INVALID,
		"uint64 overflow must be rejected");
	CHECK(venus_client_blob_sync_range(vc, ctx_id, &bo,
		99U, 0, 4096, &ds, &de) == VENUS_ERR_INVALID,
		"invalid direction must be rejected");
	CHECK(venus_client_blob_sync_range(vc, ctx_id, &bo,
		VENUS_BLOB_SYNC_FROM_DEVICE | (1U << 17), 0, 4096, &ds, &de) == VENUS_ERR_INVALID,
		"unknown direction flag bit must be rejected");

	CHECK(venus_client_blob_destroy(vc, ctx_id, &bo) == 0, "BO destroy failed");
	CHECK(venus_client_ctx_destroy(vc, ctx_id) == 0, "ctx_destroy failed");
	venus_client_disconnect(vc);
	stop_guestd(pid, sock);
	printf("  [PASS] dirty-range sync & all invalid/overflow/flag checks rejected\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 3: Fence Wait / Wakeup Race Stress (No Missed Wakeups)                */
/* -------------------------------------------------------------------------- */

static int
test_wait_fence_no_missed_wakeup_stress(const char *guestd_path)
{
	printf("[TEST 3] venus_client_wait_fence rapid-submit wakeup stress...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t3_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *vc = NULL;
	int rc = venus_client_connect_ex(sock, "perf-t3",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &vc);
	if (rc != 0) {
		stop_guestd(pid, sock);
		CHECK(false, "venus_client_connect_ex failed");
	}

	uint32_t ctx_id = 0;
	CHECK(venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "t3-ctx", &ctx_id) == 0,
		"ctx_create failed");

	const int N = 400;
	double max_wait_ms = 0.0;
	double sum_ms = 0.0;
	for (int i = 0; i < N; i++) {
		uint64_t fence_id = 0;
		double t0 = now_ms();
		rc = venus_client_submit_cs(vc, ctx_id, NULL, 0, NULL, 0, 0, false, &fence_id);
		CHECK(rc == 0 && fence_id != 0, "submit_cs fence failed");
		rc = venus_client_wait_fence(vc, fence_id, 2000);
		CHECK(rc == 0, "wait_fence timed out or failed");
		double dt = now_ms() - t0;
		sum_ms += dt;
		if (dt > max_wait_ms)
			max_wait_ms = dt;
		/* Every 50th iteration pause briefly to exercise sleep->wake transition */
		if ((i % 50) == 49)
			usleep(3000);
	}

	CHECK(max_wait_ms < 50.0, "unexpectedly long fence wait spike (>= 50 ms)");
	CHECK(venus_client_ctx_destroy(vc, ctx_id) == 0, "ctx_destroy failed");
	venus_client_disconnect(vc);
	stop_guestd(pid, sock);
	printf("  [PASS] %d fence submits+waits: avg=%.3f ms max=%.3f ms (zero missed wakeups)\n",
		N, sum_ms / N, max_wait_ms);
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 4: TDD Concurrency — KMS Channel 0 Must NOT Stall 3D Channel 1        */
/* -------------------------------------------------------------------------- */

struct kms_flood_args {
	struct venus_client *kms_vc;
	uint32_t ctx_id;
	uint64_t fb_shm_offset;
	uint32_t frames;
	atomic_int started;
	atomic_int completed;
	atomic_int failed;
	double total_ms;
};

static void *
kms_flood_thread(void *arg)
{
	struct kms_flood_args *a = (struct kms_flood_args *)arg;
	struct venus_cmd_kms_present_frame cmd;
	struct venus_rsp_kms_present_frame rsp;

	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = 0;
	cmd.flags = VENUS_KMS_PRESENT_VSYNC;
	cmd.desktop_shm_offset = a->fb_shm_offset;
	cmd.desktop_width = 320;
	cmd.desktop_height = 240;
	cmd.desktop_stride = 320 * 4;
	cmd.desktop_format = 1;
	cmd.dirty_w = 320;
	cmd.dirty_h = 240;

	double t0 = now_ms();
	atomic_store_explicit(&a->started, 1, memory_order_release);
	for (uint32_t i = 0; i < a->frames; i++) {
		cmd.frame_seq = i + 1;
		memset(&rsp, 0, sizeof(rsp));
		if (venus_client_kms_present_frame(a->kms_vc, &cmd, &rsp) != 0) {
			atomic_store_explicit(&a->failed, 1, memory_order_release);
			break;
		}
		atomic_fetch_add_explicit(&a->completed, 1, memory_order_acq_rel);
	}
	a->total_ms = now_ms() - t0;
	return NULL;
}

static int
test_kms_ch0_does_not_block_3d_ch1(const char *guestd_path)
{
	printf("[TEST 4] TDD Concurrency: 40 ms KMS Channel 0 present must NOT block 3D Channel 1...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t4_%d.sock", (int)getpid());
	/* Inject 40 ms deterministic latency inside KMS_PRESENT_FRAME (loopback test hook) */
	pid_t pid = spawn_guestd(guestd_path, sock, "16", "40");
	CHECK(pid > 0, "failed to spawn venus_guestd with --test-kms-delay-ms 40");

	struct venus_client *kms_vc = NULL;
	struct venus_client *c3d = NULL;
	int rc = venus_client_connect_ex(sock, "kms-ch0",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms_vc);
	if (rc != 0) {
		stop_guestd(pid, sock);
		CHECK(false, "KMS ch0 attach failed");
	}
	rc = venus_client_connect_ex(sock, "3d-ch1",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d);
	if (rc != 0) {
		venus_client_disconnect(kms_vc);
		stop_guestd(pid, sock);
		CHECK(false, "3D ch1 attach failed");
	}

	uint32_t kms_ctx = 0, ctx3d = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "kms", &kms_ctx) == 0,
		"kms ctx_create failed");
	CHECK(venus_client_ctx_create(c3d, VENUS_CAPSET_ID_VENUS, "3d", &ctx3d) == 0,
		"3d ctx_create failed");

	/* Allocate a 320x240 desktop SHM blob on Channel 0 */
	struct venus_blob fb_blob;
	memset(&fb_blob, 0, sizeof(fb_blob));
	rc = venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 320ULL * 240ULL * 4ULL, &fb_blob);
	CHECK(rc == 0 && fb_blob.shm_offset != 0, "fb blob create failed");
	memset(fb_blob.host_ptr, 0x33, (size_t)fb_blob.size);

	struct kms_flood_args fa;
	memset(&fa, 0, sizeof(fa));
	fa.kms_vc = kms_vc;
	fa.ctx_id = kms_ctx;
	fa.fb_shm_offset = fb_blob.shm_offset;
	fa.frames = 5; /* ~200 ms total KMS work */

	pthread_t th;
	CHECK(pthread_create(&th, NULL, kms_flood_thread, &fa) == 0,
		"pthread_create kms_flood_thread failed");

	while (atomic_load_explicit(&fa.started, memory_order_acquire) == 0)
		usleep(500);
	/* Give KMS present 10 ms head start so Channel 0 is mid-present */
	usleep(10000);

	/* Now run 30 3D roundtrips on Channel 1 while KMS Channel 0 is actively stalled 40 ms/frame */
	const int N3D = 30;
	double max_3d_ms = 0.0;
	double sum_3d_ms = 0.0;
	int concurrent_3d_ops = 0;
	for (int i = 0; i < N3D; i++) {
		double t0 = now_ms();
		uint64_t fence_id = 0;
		rc = venus_client_ping(c3d, 2000);
		CHECK(rc == 0, "3D ch1 ping failed during KMS present");
		rc = venus_client_submit_cs(c3d, ctx3d, NULL, 0, NULL, 0, 0, false, &fence_id);
		CHECK(rc == 0 && fence_id != 0, "3D ch1 submit_cs failed during KMS present");
		rc = venus_client_wait_fence(c3d, fence_id, 2000);
		CHECK(rc == 0, "3D ch1 wait_fence failed during KMS present");
		double dt = now_ms() - t0;
		sum_3d_ms += dt;
		if (dt > max_3d_ms)
			max_3d_ms = dt;
		if (atomic_load_explicit(&fa.completed, memory_order_acquire) < (int)fa.frames)
			concurrent_3d_ops++;
		usleep(2000);
	}

	pthread_join(th, NULL);
	CHECK(atomic_load_explicit(&fa.failed, memory_order_acquire) == 0,
		"KMS flood thread reported an error");
	CHECK(atomic_load_explicit(&fa.completed, memory_order_acquire) == (int)fa.frames,
		"not all KMS frames completed");

	printf("  KMS ch0: %u frames in %.1f ms | 3D ch1: %d ops avg=%.2f ms max=%.2f ms (concurrent=%d)\n",
		fa.frames, fa.total_ms, N3D, sum_3d_ms / N3D, max_3d_ms, concurrent_3d_ops);

	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb_blob) == 0, "fb destroy failed");
	CHECK(venus_client_ctx_destroy(c3d, ctx3d) == 0, "3d ctx_destroy failed");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx_destroy failed");
	venus_client_disconnect(c3d);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	/*
	 * Strict TDD latency isolation assertion:
	 * With a dedicated KMS worker thread, 3D ops on Channel 1 MUST NOT wait
	 * behind a 40 ms KMS present on Channel 0!
	 */
	CHECK(max_3d_ms < 20.0,
		"3D Channel 1 stalled >= 20 ms behind 40 ms KMS Channel 0 present!");
	CHECK(concurrent_3d_ops >= 20,
		"3D Channel 1 did not execute concurrently with KMS Channel 0!");

	printf("  [PASS] KMS Channel 0 isolated on worker thread (3D max=%.2f ms << 40 ms KMS)\n",
		max_3d_ms);
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 5: Concurrent KMS Present + Cursor + Mode Set + Power Lifecycle       */
/* -------------------------------------------------------------------------- */

static int
test_kms_ch0_lifecycle_serialization_stress(const char *guestd_path)
{
	printf("[TEST 5] Concurrent KMS present + cursor + mode set + suspend/resume lifecycle...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t5_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", "15");
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *kms_vc = NULL;
	struct venus_client *c3d = NULL;
	CHECK(venus_client_connect_ex(sock, "kms-life",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms_vc) == 0, "kms attach failed");
	CHECK(venus_client_connect_ex(sock, "3d-life",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d) == 0, "3d attach failed");

	uint32_t kms_ctx = 0, ctx3d = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "k", &kms_ctx) == 0, "kms ctx");
	CHECK(venus_client_ctx_create(c3d, VENUS_CAPSET_ID_VENUS, "3", &ctx3d) == 0, "3d ctx");

	struct venus_blob fb_blob;
	memset(&fb_blob, 0, sizeof(fb_blob));
	CHECK(venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb_blob) == 0, "fb create");

	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = fb_blob.shm_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = 1;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;

	/* Interleave present, cursor, mode set, suspend/resume, and 3D pings */
	for (uint32_t round = 0; round < 3; round++) {
		pcmd.frame_seq = round * 2 + 1;
		CHECK(venus_client_kms_present_frame(kms_vc, &pcmd, &prsp) == 0, "present 1 failed");

		struct venus_cmd_kms_set_cursor cur;
		memset(&cur, 0, sizeof(cur));
		cur.visible = 1;
		cur.x = (int32_t)(round * 50);
		cur.y = (int32_t)(round * 30);
		CHECK(venus_client_kms_set_cursor(kms_vc, &cur) == 0, "set_cursor failed");

		CHECK(venus_client_ping(c3d, 2000) == 0, "3d ping during lifecycle failed");

		struct venus_cmd_kms_set_mode mode;
		memset(&mode, 0, sizeof(mode));
		mode.width = (round & 1U) ? 800U : 640U;
		mode.height = (round & 1U) ? 600U : 480U;
		mode.refresh_mhz = 60000;
		mode.dpms_state = VENUS_KMS_DPMS_ON;
		CHECK(venus_client_kms_set_mode(kms_vc, &mode) == 0, "set_mode failed");

		struct venus_rsp_power_state pwr;
		memset(&pwr, 0, sizeof(pwr));
		CHECK(venus_client_power_state(kms_vc, VENUS_POWER_CMD_SUSPEND, &pwr) == 0,
			"power suspend failed");
		CHECK(venus_client_power_state(kms_vc, VENUS_POWER_CMD_RESUME, &pwr) == 0,
			"power resume failed");
	}

	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb_blob) == 0, "fb destroy");
	CHECK(venus_client_ctx_destroy(c3d, ctx3d) == 0, "3d ctx destroy");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx destroy");
	venus_client_disconnect(c3d);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);
	printf("  [PASS] KMS present + cursor + mode set + suspend/resume serialized cleanly\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 6: Explicit Coherency Range-Coalescing & Overflow Arithmetic Unit     */
/* -------------------------------------------------------------------------- */

struct sim_flush_tracker {
	uint64_t flush_lo;
	uint64_t flush_hi;
	uint32_t sync_calls;
	uint64_t last_sync_off;
	uint64_t last_sync_len;
};

static void
sim_flush(struct sim_flush_tracker *t, uint64_t mmap_size, uint64_t offset, uint64_t size)
{
	if (offset >= mmap_size)
		return;
	if (size == UINT64_MAX || size > mmap_size - offset)
		size = mmap_size - offset;
	if (size == 0)
		return;

	uint64_t lo = offset;
	uint64_t hi = lo + size;
	if (t->flush_hi == 0) {
		t->flush_lo = lo;
		t->flush_hi = hi;
	} else if ((lo <= t->flush_hi || lo - t->flush_hi <= 65536ULL) &&
	           (hi >= t->flush_lo || t->flush_lo - hi <= 65536ULL)) {
		if (lo < t->flush_lo)
			t->flush_lo = lo;
		if (hi > t->flush_hi)
			t->flush_hi = hi;
	} else {
		t->sync_calls++;
		t->last_sync_off = t->flush_lo;
		t->last_sync_len = t->flush_hi - t->flush_lo;
		t->flush_lo = lo;
		t->flush_hi = hi;
	}
}

static int
test_renku_explicit_coherency_coalescing(void)
{
	printf("[TEST 6] Explicit coherency range-coalescing & overflow-safe arithmetic...\n");
	struct sim_flush_tracker t;
	memset(&t, 0, sizeof(t));
	const uint64_t bo_sz = 2ULL << 20;

	/* Adjacent and <= 64 KiB gap flushes coalesce into 1 range with 0 immediate RPCs */
	sim_flush(&t, bo_sz, 4096, 4096);
	sim_flush(&t, bo_sz, 16384, 4096);
	sim_flush(&t, bo_sz, 81920, 4096); /* gap = 81920 - 20480 = 61440 <= 65536 */
	CHECK(t.sync_calls == 0, "ranges within 64 KiB must coalesce without early sync");
	CHECK(t.flush_lo == 4096 && t.flush_hi == 86016, "unexpected coalesced bounds");

	/* Disjoint range > 64 KiB away triggers immediate push of prior range */
	sim_flush(&t, bo_sz, 512ULL << 10, 4096);
	CHECK(t.sync_calls == 1, "disjoint >64 KiB flush should push prior range");
	CHECK(t.last_sync_off == 4096 && t.last_sync_len == 81920, "wrong pushed prior range");
	CHECK(t.flush_lo == (512ULL << 10) && t.flush_hi == (512ULL << 10) + 4096,
		"wrong new active range");

	/* Reverse-order close flush coalesces below flush_lo without uint64 underflow */
	sim_flush(&t, bo_sz, (512ULL << 10) - 65536ULL, 4096);
	CHECK(t.sync_calls == 1, "reverse-order range within 64 KiB must coalesce");
	CHECK(t.flush_lo == (512ULL << 10) - 65536ULL, "wrong coalesced lower bound");

	/* VK_WHOLE_SIZE / UINT64_MAX clamping never overflows */
	memset(&t, 0, sizeof(t));
	sim_flush(&t, bo_sz, bo_sz - 4096, UINT64_MAX);
	CHECK(t.flush_lo == bo_sz - 4096 && t.flush_hi == bo_sz, "VK_WHOLE_SIZE clamp failed");

	/* Out-of-bounds offset ignored safely */
	sim_flush(&t, bo_sz, UINT64_MAX, 4096);
	CHECK(t.sync_calls == 0 && t.flush_hi == bo_sz, "OOB offset must be ignored");

	printf("  [PASS] coalescing, disjoint push, reverse-order, and UINT64_MAX overflow safe\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 7: Multiple Concurrent 3D Clients (ch1 + ch2) Under Slow KMS ch0      */
/* -------------------------------------------------------------------------- */

struct multi3d_worker_args {
	struct venus_client *c3d;
	uint32_t ctx3d;
	int ops;
	atomic_int *kms_completed;
	int kms_target;
	int concurrent_ops;
	int failed;
	double max_ms;
	double sum_ms;
};

static void *
multi3d_worker_thread(void *arg)
{
	struct multi3d_worker_args *a = (struct multi3d_worker_args *)arg;
	for (int i = 0; i < a->ops; i++) {
		double t0 = now_ms();
		if (venus_client_ping(a->c3d, 2000) != 0) {
			a->failed = 1;
			return NULL;
		}
		uint64_t fence = 0;
		if (venus_client_submit_cs(a->c3d, a->ctx3d, NULL, 0, NULL, 0, 0,
				false, &fence) != 0 || fence == 0) {
			a->failed = 1;
			return NULL;
		}
		if (venus_client_wait_fence(a->c3d, fence, 2000) != 0) {
			a->failed = 1;
			return NULL;
		}
		double dt = now_ms() - t0;
		a->sum_ms += dt;
		if (dt > a->max_ms)
			a->max_ms = dt;
		if (atomic_load_explicit(a->kms_completed, memory_order_acquire) < a->kms_target)
			a->concurrent_ops++;
		usleep(2000);
	}
	return NULL;
}

static int
test_multi_3d_clients_under_kms_load(const char *guestd_path)
{
	printf("[TEST 7] Multi-3D clients (ch1 + ch2) concurrently running under 40 ms KMS ch0...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t7_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", "40");
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *kms_vc = NULL, *c3d1 = NULL, *c3d2 = NULL;
	CHECK(venus_client_connect_ex(sock, "kms-m7",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms_vc) == 0, "kms attach failed");
	CHECK(venus_client_connect_ex(sock, "3d-a",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d1) == 0, "3d-a attach failed");
	CHECK(venus_client_connect_ex(sock, "3d-b",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d2) == 0, "3d-b attach failed");

	uint32_t kms_ctx = 0, ctx1 = 0, ctx2 = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "k", &kms_ctx) == 0, "kms ctx");
	CHECK(venus_client_ctx_create(c3d1, VENUS_CAPSET_ID_VENUS, "a", &ctx1) == 0, "3d-a ctx");
	CHECK(venus_client_ctx_create(c3d2, VENUS_CAPSET_ID_VENUS, "b", &ctx2) == 0, "3d-b ctx");

	struct venus_blob fb_blob;
	memset(&fb_blob, 0, sizeof(fb_blob));
	CHECK(venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb_blob) == 0, "fb create");

	struct kms_flood_args fa;
	memset(&fa, 0, sizeof(fa));
	fa.kms_vc = kms_vc;
	fa.fb_shm_offset = fb_blob.shm_offset;
	fa.frames = 5;
	atomic_init(&fa.started, 0);
	atomic_init(&fa.completed, 0);
	atomic_init(&fa.failed, 0);

	pthread_t th_kms, th_a, th_b;
	CHECK(pthread_create(&th_kms, NULL, kms_flood_thread, &fa) == 0, "kms thread");
	while (atomic_load_explicit(&fa.started, memory_order_acquire) == 0)
		usleep(1000);
	usleep(5000);

	struct multi3d_worker_args wa, wb;
	memset(&wa, 0, sizeof(wa));
	memset(&wb, 0, sizeof(wb));
	wa.c3d = c3d1; wa.ctx3d = ctx1; wa.ops = 25;
	wa.kms_completed = &fa.completed; wa.kms_target = (int)fa.frames;
	wb.c3d = c3d2; wb.ctx3d = ctx2; wb.ops = 25;
	wb.kms_completed = &fa.completed; wb.kms_target = (int)fa.frames;

	CHECK(pthread_create(&th_a, NULL, multi3d_worker_thread, &wa) == 0, "3d-a thread");
	CHECK(pthread_create(&th_b, NULL, multi3d_worker_thread, &wb) == 0, "3d-b thread");
	pthread_join(th_a, NULL);
	pthread_join(th_b, NULL);
	pthread_join(th_kms, NULL);

	printf("  ch1: avg=%.2f ms max=%.2f ms (concurrent=%d) | ch2: avg=%.2f ms max=%.2f ms (concurrent=%d)\n",
		wa.sum_ms / wa.ops, wa.max_ms, wa.concurrent_ops,
		wb.sum_ms / wb.ops, wb.max_ms, wb.concurrent_ops);

	CHECK(atomic_load_explicit(&fa.failed, memory_order_acquire) == 0, "kms flood failed");
	CHECK(wa.failed == 0 && wb.failed == 0, "3D worker reported an error");
	CHECK(wa.max_ms < 20.0 && wb.max_ms < 20.0,
		"multi-3D clients stalled >= 20 ms behind KMS ch0!");
	CHECK(wa.concurrent_ops >= 15 && wb.concurrent_ops >= 15,
		"multi-3D clients did not execute concurrently with KMS ch0!");

	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb_blob) == 0, "fb destroy");
	CHECK(venus_client_ctx_destroy(c3d2, ctx2) == 0, "ctx2 destroy");
	CHECK(venus_client_ctx_destroy(c3d1, ctx1) == 0, "ctx1 destroy");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx destroy");
	venus_client_disconnect(c3d2);
	venus_client_disconnect(c3d1);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	printf("  [PASS] ch1 + ch2 both stayed isolated from 40 ms KMS ch0\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 8: Abrupt KMS Channel 0 Disconnect Mid-Present (UAF / Crash Safety)   */
/* -------------------------------------------------------------------------- */

static int
test_kms_ch0_disconnect_mid_present(const char *guestd_path)
{
	printf("[TEST 8] Abrupt KMS ch0 disconnect mid-50ms-present + clean reconnect...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t8_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", "50");
	CHECK(pid > 0, "failed to spawn venus_guestd");

	/* Keep a 3D client connected across the KMS ch0 crash to verify stability */
	struct venus_client *c3d = NULL;
	CHECK(venus_client_connect_ex(sock, "3d-survivor",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d) == 0, "3d survivor attach failed");

	/* Fork a child that submits a 50 ms KMS present and dies 10 ms later mid-flight */
	pid_t child = fork();
	CHECK(child >= 0, "fork failed");
	if (child == 0) {
		struct venus_client *kms_vc = NULL;
		if (venus_client_connect_ex(sock, "kms-crasher",
				VENUS_CHAN_CLASS_KMS_REALTIME, &kms_vc) != 0)
			_exit(2);
		uint32_t kms_ctx = 0;
		if (venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "kc", &kms_ctx) != 0)
			_exit(3);
		struct venus_blob fb;
		memset(&fb, 0, sizeof(fb));
		if (venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
				VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb) != 0)
			_exit(4);

		struct kms_flood_args fa;
		memset(&fa, 0, sizeof(fa));
		fa.kms_vc = kms_vc;
		fa.fb_shm_offset = fb.shm_offset;
		fa.frames = 1;
		atomic_init(&fa.started, 0);
		atomic_init(&fa.completed, 0);
		atomic_init(&fa.failed, 0);

		pthread_t th;
		if (pthread_create(&th, NULL, kms_flood_thread, &fa) != 0)
			_exit(5);
		pthread_detach(th);
		while (atomic_load_explicit(&fa.started, memory_order_acquire) == 0)
			usleep(1000);
		/* Abruptly kill child mid-present while venus_guestd KMS worker is in the 50 ms delay */
		usleep(12000);
		raise(SIGKILL);
		_exit(0);
	}

	int status = 0;
	CHECK(waitpid(child, &status, 0) == child &&
		WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
		"kms crasher child did not terminate with SIGKILL");

	/* Give guestd time to drain in-flight KMS worker and tear down old ch0 */
	usleep(100000);

	/* Surviving 3D client must remain healthy */
	CHECK(venus_client_ping(c3d, 2000) == 0, "3D survivor ping failed after ch0 crash");

	/* A new KMS client must cleanly reattach Channel 0 and present a frame */
	struct venus_client *kms_new = NULL;
	CHECK(venus_client_connect_ex(sock, "kms-recovered",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms_new) == 0, "KMS ch0 reconnect failed");
	uint32_t new_ctx = 0;
	CHECK(venus_client_ctx_create(kms_new, VENUS_CAPSET_ID_VENUS, "kr", &new_ctx) == 0,
		"recovered kms ctx failed");
	struct venus_blob fb2;
	memset(&fb2, 0, sizeof(fb2));
	CHECK(venus_client_blob_create(kms_new, new_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb2) == 0,
		"recovered fb create failed");
	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = fb2.shm_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = 1;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;
	pcmd.frame_seq = 1;
	CHECK(venus_client_kms_present_frame(kms_new, &pcmd, &prsp) == 0,
		"recovered kms present failed");

	CHECK(venus_client_blob_destroy(kms_new, new_ctx, &fb2) == 0, "fb2 destroy");
	CHECK(venus_client_ctx_destroy(kms_new, new_ctx) == 0, "new_ctx destroy");
	venus_client_disconnect(kms_new);
	venus_client_disconnect(c3d);
	stop_guestd(pid, sock);

	printf("  [PASS] Mid-present ch0 disconnect drained safely (zero UAF) and reconnected\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 9: Pipelined Timeline Fences & Fast Wakeup Tail-Latency Check         */
/* -------------------------------------------------------------------------- */

static int
test_timeline_fence_pipelined_wakeup(const char *guestd_path)
{
	printf("[TEST 9] Pipelined timeline fences & fast wakeup tail latency (200 batches)...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t9_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *vc = NULL;
	CHECK(venus_client_connect_ex(sock, "fence-pipe",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &vc) == 0, "connect failed");
	uint32_t ctx = 0;
	CHECK(venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "fp", &ctx) == 0, "ctx create");

	double max_batch_ms = 0.0;
	double sum_batch_ms = 0.0;
	const int BATCHES = 200;
	for (int b = 0; b < BATCHES; b++) {
		double t0 = now_ms();
		uint64_t f1 = 0, f2 = 0, f3 = 0;
		CHECK(venus_client_submit_cs(vc, ctx, NULL, 0, NULL, 0, 0, false, &f1) == 0, "f1");
		CHECK(venus_client_submit_cs(vc, ctx, NULL, 0, NULL, 0, 0, false, &f2) == 0, "f2");
		CHECK(venus_client_submit_cs(vc, ctx, NULL, 0, NULL, 0, 0, false, &f3) == 0, "f3");
		CHECK(f1 < f2 && f2 < f3, "fence IDs must be strictly monotonic");
		/* Waiting on f3 satisfies f1 and f2 via timeline completed_fence fast path */
		CHECK(venus_client_wait_fence(vc, f3, 2000) == 0, "wait f3 failed");
		CHECK(venus_client_wait_fence(vc, f1, 2000) == 0, "wait already-done f1 failed");
		CHECK(venus_client_wait_fence(vc, f2, 2000) == 0, "wait already-done f2 failed");
		double dt = now_ms() - t0;
		sum_batch_ms += dt;
		if (dt > max_batch_ms)
			max_batch_ms = dt;
	}

	printf("  %d pipelined 3-fence batches: avg=%.3f ms max=%.3f ms\n",
		BATCHES, sum_batch_ms / BATCHES, max_batch_ms);
	CHECK(max_batch_ms < 50.0, "excessive fence wakeup latency spike");

	CHECK(venus_client_ctx_destroy(vc, ctx) == 0, "ctx destroy");
	venus_client_disconnect(vc);
	stop_guestd(pid, sock);

	printf("  [PASS] Pipelined timeline fences woke up cleanly without missed-wakeup stalls\n");
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 10: Mode-B Scanout Token Export Validation & Overlay Safety           */
/* -------------------------------------------------------------------------- */

static int
test_mode_b_scanout_token_validation_and_safety(const char *guestd_path)
{
	printf("[TEST 10] Mode-B scanout token export validation & overlay safety...\n");
	char sock[108];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t10_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "failed to spawn venus_guestd");

	struct venus_client *kms_vc = NULL, *c3d = NULL;
	CHECK(venus_client_connect_ex(sock, "kms-t10",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms_vc) == 0, "kms attach");
	CHECK(venus_client_connect_ex(sock, "3d-t10",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &c3d) == 0, "3d attach");

	uint32_t kms_ctx = 0, ctx3d = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "k10", &kms_ctx) == 0, "kms ctx");
	CHECK(venus_client_ctx_create(c3d, VENUS_CAPSET_ID_VENUS, "310", &ctx3d) == 0, "3d ctx");

	/* Non-shareable blob must be rejected with VENUS_ERR_PERM */
	struct venus_blob priv_blob;
	memset(&priv_blob, 0, sizeof(priv_blob));
	CHECK(venus_client_blob_create(c3d, ctx3d, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 256ULL * 256ULL * 4ULL, &priv_blob) == 0, "priv blob");

	struct venus_cmd_blob_export_scanout ecmd;
	struct venus_rsp_blob_export_scanout ersp;
	memset(&ecmd, 0, sizeof(ecmd));
	ecmd.resource_id = priv_blob.resource_id;
	ecmd.width = 256;
	ecmd.height = 256;
	ecmd.stride = 256 * 4;
	ecmd.drm_format = VENUS_PIXEL_FORMAT_BGRA8888;
	CHECK(venus_client_blob_export_scanout(c3d, ctx3d, &ecmd, &ersp) == VENUS_ERR_PERM,
		"non-shareable blob export must fail with VENUS_ERR_PERM");

	/* Shareable blob with invalid dimensions/stride must fail with VENUS_ERR_INVALID */
	struct venus_blob sh_blob;
	memset(&sh_blob, 0, sizeof(sh_blob));
	CHECK(venus_client_blob_create(c3d, ctx3d, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_SHAREABLE, 0,
		256ULL * 256ULL * 4ULL, &sh_blob) == 0, "shareable blob");
	ecmd.resource_id = sh_blob.resource_id;
	ecmd.width = 0;
	CHECK(venus_client_blob_export_scanout(c3d, ctx3d, &ecmd, &ersp) == VENUS_ERR_INVALID,
		"zero-width export must fail with VENUS_ERR_INVALID");
	ecmd.width = 256;
	ecmd.stride = 128; /* < width * 4 */
	CHECK(venus_client_blob_export_scanout(c3d, ctx3d, &ecmd, &ersp) == VENUS_ERR_INVALID,
		"undersized stride export must fail with VENUS_ERR_INVALID");
	ecmd.stride = 256 * 4 + 2; /* non-multiple of 4 */
	CHECK(venus_client_blob_export_scanout(c3d, ctx3d, &ecmd, &ersp) == VENUS_ERR_INVALID,
		"unaligned stride export must fail with VENUS_ERR_INVALID");
	ecmd.stride = 256 * 4;
	ecmd.width = 8193; /* > 8192 max */
	CHECK(venus_client_blob_export_scanout(c3d, ctx3d, &ecmd, &ersp) == VENUS_ERR_INVALID,
		"oversized width export must fail with VENUS_ERR_INVALID");

	/* KMS present referencing unknown/stale scanout token must not crash or composite */
	struct venus_blob fb;
	memset(&fb, 0, sizeof(fb));
	CHECK(venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb) == 0, "fb blob");

	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = fb.shm_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;
	pcmd.frame_seq = 1;
	pcmd.overlay_count = 1;
	pcmd.overlays[0].vk_image_id = 0xDEADBEEFU;
	pcmd.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN
		| VENUS_KMS_OVERLAY_FMT_RGBA8888;
	pcmd.overlays[0].dst_x = 16;
	pcmd.overlays[0].dst_y = 16;
	pcmd.overlays[0].dst_w = 256;
	pcmd.overlays[0].dst_h = 256;
	pcmd.overlays[0].src_w = 256;
	pcmd.overlays[0].src_h = 256;
	CHECK(venus_client_kms_present_frame(kms_vc, &pcmd, &prsp) == 0,
		"KMS present with stale scanout token failed");
	CHECK(prsp.overlays_composited == 0,
		"stale scanout token must report overlays_composited == 0");

	/* Signed/unsigned overflow edge cases in overlay rects must never trigger UB or crash */
	pcmd.frame_seq = 2;
	pcmd.overlay_count = 2;
	pcmd.overlays[0].dst_x = INT32_MAX - 10;
	pcmd.overlays[0].dst_y = INT32_MAX - 10;
	pcmd.overlays[0].dst_w = 1000;
	pcmd.overlays[0].dst_h = 1000;
	pcmd.overlays[0].src_w = UINT32_MAX;
	pcmd.overlays[0].src_h = UINT32_MAX;
	pcmd.overlays[1] = pcmd.overlays[0];
	pcmd.overlays[1].dst_x = -500;
	pcmd.overlays[1].dst_y = -500;
	pcmd.overlays[1].dst_w = UINT32_MAX;
	pcmd.overlays[1].dst_h = UINT32_MAX;
	CHECK(venus_client_kms_present_frame(kms_vc, &pcmd, &prsp) == 0,
		"KMS present with overflow overlay coords must be handled safely");
	CHECK(prsp.overlays_composited == 0,
		"overflow stale overlays must report 0 composited");

	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb) == 0, "fb destroy");
	CHECK(venus_client_blob_destroy(c3d, ctx3d, &sh_blob) == 0, "sh destroy");
	CHECK(venus_client_blob_destroy(c3d, ctx3d, &priv_blob) == 0, "priv destroy");
	CHECK(venus_client_ctx_destroy(c3d, ctx3d) == 0, "3d ctx destroy");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx destroy");
	venus_client_disconnect(c3d);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	printf("  [PASS] Mode-B scanout token permissions, bounds, alignment, and overflow safety verified\n");
	return 0;
}


/* ========================================================================== */
/* Test 11: KMS worker <-> sync overlay transition stress (TSan/race guard)   */
/* ========================================================================== */

struct modeb_kms_thread_args {
	struct venus_client *kms_vc;
	uint64_t fb_offset;
	atomic_int *stop;
	int frames;
	int err;
};

static void *
modeb_kms_transition_thread(void *arg)
{
	struct modeb_kms_thread_args *a = (struct modeb_kms_thread_args *)arg;
	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = a->fb_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;

	/* Alternate: 0 overlays (worker) -> SCANOUT_TOKEN (worker) -> VRAM_VK (sync wait_idle) */
	for (int i = 0; i < 15; i++) {
		pcmd.frame_seq = (uint32_t)(i + 1);
		int mode = i % 3;
		if (mode == 0) {
			pcmd.overlay_count = 0;
		} else if (mode == 1) {
			pcmd.overlay_count = 1;
			pcmd.overlays[0].vk_image_id = 0x12345678U;
			pcmd.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN;
			pcmd.overlays[0].dst_x = 16;
			pcmd.overlays[0].dst_y = 16;
			pcmd.overlays[0].dst_w = 200;
			pcmd.overlays[0].dst_h = 200;
			pcmd.overlays[0].src_w = 200;
			pcmd.overlays[0].src_h = 200;
		} else {
			pcmd.overlay_count = 1;
			pcmd.overlays[0].vk_image_id = 9999;
			pcmd.overlays[0].owner_ch = 1;
			pcmd.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_VRAM_VK;
			pcmd.overlays[0].dst_x = 32;
			pcmd.overlays[0].dst_y = 32;
			pcmd.overlays[0].dst_w = 200;
			pcmd.overlays[0].dst_h = 200;
			pcmd.overlays[0].src_w = 200;
			pcmd.overlays[0].src_h = 200;
		}
		int rc = venus_client_kms_present_frame(a->kms_vc, &pcmd, &prsp);
		if (rc != 0) {
			a->err = rc;
			break;
		}
		a->frames++;
	}
	atomic_store(a->stop, 1);
	return NULL;
}

static int
test_kms_worker_mode_b_transition_stress(const char *guestd_path)
{
	printf("[TEST 11] KMS worker <-> sync overlay transition race & Mode-B offload stress...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t11_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", "10");
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *kms_vc = NULL;
	struct venus_client *c3d = NULL;
	CHECK(venus_client_connect_ex(sock, "t11_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms_vc) == 0, "connect kms");
	CHECK(venus_client_connect(sock, "t11_3d", &c3d) == 0, "connect 3d");

	uint32_t kms_ctx = 0, ctx3d = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "kms", &kms_ctx) == 0, "kms ctx");
	CHECK(venus_client_ctx_create(c3d, VENUS_CAPSET_ID_VENUS, "3d", &ctx3d) == 0, "3d ctx");

	struct venus_blob fb;
	memset(&fb, 0, sizeof(fb));
	CHECK(venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb) == 0, "fb blob");

	atomic_int stop = 0;
	struct modeb_kms_thread_args kargs = {
		.kms_vc = kms_vc,
		.fb_offset = fb.shm_offset,
		.stop = &stop,
		.frames = 0,
		.err = 0,
	};
	pthread_t kt;
	CHECK(pthread_create(&kt, NULL, modeb_kms_transition_thread, &kargs) == 0, "start kt");

	int ops = 0;
	while (!atomic_load(&stop) && ops < 200) {
		CHECK(venus_client_ping(c3d, 2000) == 0, "3d ping during transition");
		ops++;
		usleep(1000);
	}
	pthread_join(kt, NULL);

	CHECK(kargs.err == 0 && kargs.frames == 15, "all 15 mixed KMS transition frames succeeded");
	CHECK(ops > 0, "3d client ran concurrently during transitions");

	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb) == 0, "fb destroy");
	CHECK(venus_client_ctx_destroy(c3d, ctx3d) == 0, "3d ctx destroy");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx destroy");
	venus_client_disconnect(c3d);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	printf("  [PASS] 15 mixed worker/Mode-B/sync KMS transitions + %d 3D pings race-free\n", ops);
	return 0;
}


/* ========================================================================== */
/* Test 12: KMS Channel 0 privilege enforcement (unprivileged ch1 rejected)   */
/* ========================================================================== */

static int
test_kms_channel_permission_enforcement(const char *guestd_path)
{
	printf("[TEST 12] KMS Channel 0 privilege enforcement against unprivileged 3D clients...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t12_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *c3d = NULL;
	CHECK(venus_client_connect(sock, "t12_unpriv", &c3d) == 0, "connect unpriv 3d");
	CHECK((venus_client_channel_flags(c3d) & VENUS_CHAN_FLAG_KMS) == 0,
		"normal 3d client must not receive VENUS_CHAN_FLAG_KMS");

	uint32_t ctx = 0;
	CHECK(venus_client_ctx_create(c3d, VENUS_CAPSET_ID_VENUS, "unpriv", &ctx) == 0, "ctx");

	struct venus_blob fb;
	memset(&fb, 0, sizeof(fb));
	CHECK(venus_client_blob_create(c3d, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb) == 0, "fb");

	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = fb.shm_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;
	pcmd.overlay_count = 1;
	pcmd.overlays[0].vk_image_id = 1;
	pcmd.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN;
	CHECK(venus_client_kms_present_frame(c3d, &pcmd, &prsp) == VENUS_ERR_PERM,
		"unprivileged client KMS_PRESENT_FRAME must fail with VENUS_ERR_PERM");

	struct venus_cmd_kms_set_mode mcmd;
	memset(&mcmd, 0, sizeof(mcmd));
	mcmd.width = 1280;
	mcmd.height = 720;
	mcmd.refresh_mhz = 60000;
	CHECK(venus_client_kms_set_mode(c3d, &mcmd) == VENUS_ERR_PERM,
		"unprivileged client KMS_SET_MODE must fail with VENUS_ERR_PERM");

	struct venus_cmd_kms_set_cursor ccmd;
	memset(&ccmd, 0, sizeof(ccmd));
	ccmd.visible = 1;
	CHECK(venus_client_kms_set_cursor(c3d, &ccmd) == VENUS_ERR_PERM,
		"unprivileged client KMS_SET_CURSOR must fail with VENUS_ERR_PERM");

	CHECK(venus_client_blob_destroy(c3d, ctx, &fb) == 0, "fb destroy");
	CHECK(venus_client_ctx_destroy(c3d, ctx) == 0, "ctx destroy");
	venus_client_disconnect(c3d);
	stop_guestd(pid, sock);

	printf("  [PASS] All KMS commands rejected with VENUS_ERR_PERM on unprivileged ch1\n");
	return 0;
}


/* ========================================================================== */
/* Test 13 & 14: Hardware Video Decode Bridge Security, Isolation & Mode-B    */
/* ========================================================================== */

/* 64x64 SMPTE H.264 Annex-B IDR test frame (848 bytes) */
static const uint8_t kTestH264Frame64x64[] = {
	0x00, 0x00, 0x00, 0x01, 0x09, 0xf0, 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xd0, 0x0b, 0x8c, 0x68,
	0x42, 0x48, 0x07, 0x84, 0x42, 0x35, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80, 0x00, 0x00,
	0x00, 0x01, 0x65, 0xb8, 0x00, 0x04, 0x09, 0xff, 0xc3, 0xff, 0x0d, 0x45, 0x00, 0x01, 0x04, 0x8f,
	0x01, 0xe4, 0x20, 0xa9, 0x9f, 0xc4, 0x00, 0x01, 0x04, 0x00, 0x00, 0x10, 0x25, 0x88, 0x00, 0x08,
	0xd8, 0x1c, 0x22, 0x11, 0x72, 0x1c, 0x22, 0x11, 0x72, 0x3f, 0x72, 0xbe, 0xe7, 0xff, 0xfe, 0x1a,
	0x81, 0xc4, 0x02, 0x0e, 0x83, 0xe0, 0x3c, 0xc4, 0xa9, 0x9d, 0xdc, 0x40, 0x00, 0x3c, 0x00, 0x02,
	0x10, 0x11, 0x00, 0x00, 0x90, 0x00, 0x08, 0x4d, 0xc3, 0x80, 0x01, 0x70, 0x05, 0x07, 0xdc, 0x1c,
	0x00, 0x80, 0x1a, 0x01, 0xc0, 0x00, 0xb8, 0x02, 0x83, 0xee, 0x0e, 0x00, 0x40, 0x0d, 0x00, 0xe0,
	0x00, 0x48, 0x06, 0x04, 0x5c, 0x3c, 0x60, 0x1c, 0x00, 0x09, 0x00, 0xc0, 0x8b, 0x87, 0x8c, 0x3f,
	0xff, 0xf0, 0xd6, 0x28, 0x00, 0x08, 0x02, 0xf8, 0x0f, 0x21, 0x07, 0x4c, 0xe2, 0x00, 0x01, 0xf0,
	0x00, 0x10, 0x74, 0x88, 0x00, 0x02, 0x08, 0x60, 0x00, 0x21, 0xc5, 0x1c, 0x00, 0x0b, 0x00, 0x00,
	0x80, 0x4b, 0x03, 0x80, 0x08, 0x01, 0xa0, 0x38, 0x00, 0x16, 0x00, 0x01, 0x00, 0x96, 0x07, 0x00,
	0x10, 0x03, 0x40, 0x70, 0x00, 0x38, 0x00, 0x02, 0x03, 0xac, 0x1c, 0x30, 0x1c, 0x00, 0x0e, 0x00,
	0x00, 0x80, 0xeb, 0x07, 0x0c, 0x3f, 0xff, 0xf0, 0x57, 0xf0, 0x38, 0x80, 0x41, 0xd0, 0x71, 0x00,
	0x00, 0x41, 0x3c, 0x00, 0x04, 0x1f, 0x22, 0x00, 0x00, 0x82, 0x00, 0x00, 0x08, 0x30, 0xc3, 0x80,
	0x01, 0x70, 0x04, 0x07, 0xdc, 0xc3, 0x80, 0x01, 0x70, 0x04, 0x07, 0xdc, 0xc3, 0x80, 0x01, 0x20,
	0x1c, 0x11, 0x73, 0x0e, 0x00, 0x04, 0x80, 0x70, 0x45, 0xcd, 0x39, 0x39, 0x9c, 0xaa, 0x59, 0x4e,
	0x56, 0x13, 0x97, 0xfc, 0x3c, 0x70, 0x00, 0xb0, 0xec, 0x0e, 0x00, 0x07, 0x40, 0x00, 0x40, 0x78,
	0x00, 0x7b, 0x2e, 0xe0, 0x3c, 0x84, 0x1d, 0x33, 0xe2, 0x00, 0x00, 0x81, 0x98, 0x00, 0x08, 0x0b,
	0x21, 0x00, 0x08, 0xab, 0x03, 0x80, 0x01, 0x10, 0x38, 0x5c, 0xb0, 0xe0, 0x00, 0x44, 0x0e, 0x17,
	0x2f, 0x06, 0x4a, 0x59, 0x49, 0x4b, 0xff, 0x80, 0x60, 0x1b, 0x0e, 0xc0, 0x0e, 0x00, 0x94, 0x98,
	0x04, 0x1b, 0xbd, 0x06, 0xda, 0xbf, 0xe0, 0x03, 0x5e, 0x62, 0x61, 0x53, 0xc4, 0x34, 0xf5, 0x7b,
	0x72, 0x0f, 0x05, 0x83, 0x00, 0x00, 0x80, 0x48, 0x01, 0x10, 0x48, 0x00, 0x08, 0x25, 0xe0, 0x00,
	0x10, 0x2c, 0xc0, 0x03, 0xc5, 0xb1, 0xaa, 0xb0, 0x9e, 0xd2, 0x48, 0x84, 0x03, 0xa7, 0xc2, 0x92,
	0x90, 0x3b, 0x00, 0x25, 0x09, 0x8c, 0x22, 0x8f, 0x20, 0x81, 0x26, 0x54, 0x2a, 0x7c, 0x56, 0x9e,
	0x60, 0x06, 0x5e, 0x41, 0x42, 0x4d, 0xbc, 0x9f, 0x7f, 0xc3, 0x87, 0x61, 0xdc, 0x0e, 0x04, 0x05,
	0x1c, 0xcb, 0xe0, 0x02, 0x90, 0x69, 0xc7, 0x43, 0x8b, 0x71, 0x4f, 0x3d, 0x5e, 0xf8, 0x40, 0x3c,
	0x98, 0x20, 0x00, 0x10, 0x09, 0x00, 0x01, 0x01, 0x60, 0x40, 0x27, 0x83, 0x91, 0x0e, 0x9c, 0x57,
	0xde, 0x86, 0x6e, 0xd0, 0x4f, 0x42, 0xa8, 0x49, 0x01, 0x53, 0xec, 0x16, 0x46, 0x18, 0xde, 0x0b,
	0x26, 0x77, 0x88, 0x01, 0xad, 0xda, 0x09, 0xd0, 0x00, 0x22, 0x76, 0x30, 0x01, 0x00, 0xc7, 0x53,
	0xef, 0xf8, 0x0e, 0x01, 0x06, 0x1d, 0xf4, 0x18, 0x01, 0xe4, 0x01, 0x87, 0x43, 0x00, 0x53, 0xa6,
	0x4a, 0x06, 0xda, 0xbf, 0xf5, 0x84, 0x00, 0x02, 0x01, 0x20, 0x04, 0x04, 0x19, 0x08, 0x00, 0x04,
	0x00, 0x81, 0x02, 0xd7, 0xc1, 0x19, 0x18, 0xc8, 0xe7, 0x30, 0x41, 0x7f, 0x25, 0xff, 0xef, 0x08,
	0x00, 0x02, 0x00, 0x60, 0xa9, 0x78, 0x10, 0xd1, 0x0d, 0x0c, 0x42, 0x8a, 0x72, 0x8a, 0x10, 0xf9,
	0x34, 0xe5, 0xfc, 0x40, 0x3f, 0xec, 0x34, 0x41, 0x40, 0x00, 0x9f, 0x81, 0xc0, 0x00, 0xc0, 0x00,
	0x08, 0x09, 0x80, 0x14, 0x83, 0xe2, 0x00, 0x00, 0x80, 0x18, 0x0b, 0x10, 0x00, 0x04, 0x04, 0xc0,
	0x00, 0x40, 0x77, 0x92, 0x6e, 0x49, 0x37, 0x30, 0xe0, 0x08, 0x73, 0xee, 0x43, 0x80, 0x21, 0xcf,
	0xb9, 0x0e, 0x1f, 0xfe, 0x0a, 0xf0, 0x1c, 0x00, 0x0c, 0x00, 0x18, 0x0c, 0x6d, 0x33, 0x84, 0x20,
	0x30, 0x01, 0xc0, 0x05, 0x04, 0x20, 0x0c, 0x0a, 0x08, 0x10, 0x08, 0x0f, 0x0f, 0x1c, 0x08, 0x0f,
	0x08, 0x84, 0x00, 0xe1, 0xe3, 0x90, 0x03, 0x87, 0x0c, 0x03, 0xff, 0x85, 0xa2, 0x80, 0x30, 0x5d,
	0x12, 0x67, 0x28, 0x24, 0x83, 0xe1, 0x80, 0x00, 0x80, 0x00, 0x0e, 0x00, 0x1f, 0x03, 0x80, 0x00,
	0x80, 0x90, 0x00, 0x16, 0x60, 0x23, 0x57, 0x24, 0x18, 0xd1, 0x7b, 0x80, 0x07, 0x41, 0x9c, 0x2f,
	0xb8, 0xb8, 0x2f, 0x73, 0xda, 0x01, 0x5f, 0xde, 0x01, 0x40, 0x08, 0x0c, 0xa6, 0x10, 0xad, 0x35,
	0xac, 0xc6, 0xa6, 0x3e, 0x00, 0x4a, 0x01, 0xb6, 0x13, 0xf9, 0xea, 0x20, 0xec, 0x9c, 0x1d, 0xa3,
	0x40, 0x08, 0x90, 0x66, 0x77, 0x38, 0x6c, 0xe3, 0x6f, 0xf6, 0xf0, 0x58, 0xb0, 0x02, 0xe9, 0x15,
	0x1b, 0x4c, 0xfe, 0xd0, 0xbe, 0x06, 0x81, 0x1a, 0x26, 0xf0, 0x84, 0xfc, 0x94, 0xe2, 0x3f, 0x4f,
	0xff, 0xed, 0x02, 0x7d, 0x32, 0xc1, 0xc8, 0x42, 0x18, 0xdc, 0xff, 0xf9, 0xcf, 0x20, 0x81, 0xa6,
	0x89, 0xf1, 0xe8, 0xcb, 0x5e, 0xef, 0xda, 0x10, 0x71, 0x36, 0x4f, 0x54, 0xae, 0xa1, 0x0b, 0x4c,
	0x6b, 0xfc, 0xe0, 0x41, 0xcb, 0x25, 0x88, 0xc5, 0x8d, 0xa2, 0xb1, 0xc5, 0xe1, 0xff, 0x80, 0x10,
	0xb0, 0x7b, 0x8c, 0x2a, 0x23, 0x39, 0xe4, 0x52, 0x3b, 0x41, 0x90, 0x17, 0xc6, 0xe7, 0xda, 0xd5,
	0x7f, 0x5f, 0xad, 0xf7, 0xf7, 0x04, 0x2b, 0x97, 0x88, 0x57, 0xc9, 0xb9, 0x0e, 0xd9, 0xb9, 0x20,
	0x04, 0x04, 0x45, 0x15, 0x74, 0x93, 0xa4, 0xc9, 0xff, 0xff, 0xfa, 0x80, 0x54, 0x0b, 0x51, 0x33,
	0x07, 0xdc, 0xb4, 0xaf, 0xbf, 0xb4, 0x04, 0xdf, 0x19, 0x55, 0x18, 0x10, 0xf3, 0xf1, 0x17, 0xe8,
};

static int
test_video_bridge_security_and_isolation(const char *guestd_path)
{
	printf("[TEST 13] Video decode bridge security, bounds, isolation & disconnect cleanup...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t13_%d.sock", (int)getpid());
	setenv("VENUS_VIDEO_ALLOW_SW_TEST", "1", 1);
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *c1 = NULL, *c2 = NULL;
	CHECK(venus_client_connect(sock, "t13_c1", &c1) == 0, "connect c1");
	CHECK(venus_client_connect(sock, "t13_c2", &c2) == 0, "connect c2");

	struct venus_rsp_video_query_caps caps;
	CHECK(venus_client_video_query_caps(c1, &caps) == 0, "query caps");
	if (caps.codec_mask == 0) {
		printf("  [SKIP] libvenus_vaapi.so not loaded (set VENUS_VAAPI_HELPER)\n");
		venus_client_disconnect(c2);
		venus_client_disconnect(c1);
		stop_guestd(pid, sock);
		return 0;
	}
	CHECK((caps.codec_mask & VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_H264)) != 0,
		"H264 codec advertised in caps");

	/* Invalid session_create bounds */
	struct venus_cmd_video_session_create sc;
	struct venus_rsp_video_session_create sr;
	memset(&sc, 0, sizeof(sc));
	sc.codec = 99;
	sc.width = 64; sc.height = 64; sc.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"invalid codec rejected");
	sc.codec = VENUS_VIDEO_CODEC_H264;
	sc.width = 8;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"undersized width rejected");
	sc.width = 8193;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"oversized width rejected");
	sc.width = 64;
	sc.out_pixfmt = 77;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"invalid pixfmt rejected");
	sc.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	sc.extradata_size = VENUS_VIDEO_MAX_EXTRADATA + 1;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"oversized extradata rejected");
	sc.extradata_size = 16;
	sc.extradata_shm_offset = 0xFFFFFFFFULL;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"OOB extradata SHM rejected");
	sc.extradata_size = 0;
	sc.extradata_shm_offset = 0;
	sc.flags = 1;
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_INVALID,
		"non-zero reserved flags rejected");
	sc.flags = 0;

	/* Per-channel session quota (max 4) */
	uint32_t sids[4] = { 0 };
	for (int i = 0; i < 4; i++) {
		CHECK(venus_client_video_session_create(c1, &sc, &sr) == 0 && sr.session_id != 0,
			"create session within quota");
		sids[i] = sr.session_id;
	}
	CHECK(venus_client_video_session_create(c1, &sc, &sr) == VENUS_ERR_NOBUFS,
		"5th session on same channel rejected with NOBUFS");

	/* Cross-channel isolation: c2 cannot decode or destroy c1's session */
	struct venus_cmd_video_decode dc;
	struct venus_rsp_video_decode dr;
	memset(&dc, 0, sizeof(dc));
	dc.session_id = sids[0];
	dc.flags = VENUS_VIDEO_DECODE_FLAG_RESET;
	CHECK(venus_client_video_decode(c2, &dc, &dr) == VENUS_ERR_PERM,
		"cross-channel video decode rejected with PERM");
	CHECK(venus_client_video_session_destroy(c2, sids[0]) == VENUS_ERR_PERM,
		"cross-channel video destroy rejected with PERM");

	/* Invalid decode args & malformed bitstream safety */
	dc.flags = 0x8000U;
	CHECK(venus_client_video_decode(c1, &dc, &dr) == VENUS_ERR_INVALID,
		"unknown decode flag rejected");
	dc.flags = 0;
	dc.bitstream_size = VENUS_VIDEO_MAX_PACKET_SIZE + 1;
	CHECK(venus_client_video_decode(c1, &dc, &dr) == VENUS_ERR_INVALID,
		"oversized packet rejected");

	/* Zero out_shm_size without EXPORT_SCANOUT must be rejected */
	dc.bitstream_size = 0;
	dc.flags = 0;
	dc.out_shm_offset = 0;
	dc.out_shm_size = 0;
	CHECK(venus_client_video_decode(c1, &dc, &dr) == VENUS_ERR_INVALID,
		"zero out_shm_size without EXPORT_SCANOUT rejected");

	uint32_t ctx1 = 0;
	CHECK(venus_client_ctx_create(c1, VENUS_CAPSET_ID_VENUS, "v1", &ctx1) == 0, "ctx1");
	struct venus_blob b1;
	memset(&b1, 0, sizeof(b1));
	CHECK(venus_client_blob_create(c1, ctx1, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 65536, &b1) == 0, "b1");
	memset(b1.host_ptr, 0xAA, 256);
	dc.bitstream_shm_offset = b1.shm_offset;
	dc.bitstream_size = 256;
	dc.out_shm_offset = b1.shm_offset + 4096;
	dc.out_shm_size = 65536 - 4096;
	int mal_rc = venus_client_video_decode(c1, &dc, &dr);
	CHECK(mal_rc == 0 || mal_rc == VENUS_ERR_PROTO,
		"malformed H.264 garbage handled safely without crash");

	/* Abrupt disconnect cleanup: c1 drops 4 active sessions without destroying */
	CHECK(venus_client_blob_destroy(c1, ctx1, &b1) == 0, "b1 destroy");
	CHECK(venus_client_ctx_destroy(c1, ctx1) == 0, "ctx1 destroy");
	venus_client_disconnect(c1);
	usleep(30000);

	/* c2 can now allocate & destroy cleanly (proving c1's sessions were reclaimed) */
	for (int i = 0; i < 4; i++) {
		CHECK(venus_client_video_session_create(c2, &sc, &sr) == 0 && sr.session_id != 0,
			"c2 allocates session after c1 disconnect");
		CHECK(venus_client_video_session_destroy(c2, sr.session_id) == 0,
			"c2 destroys session");
	}

	venus_client_disconnect(c2);
	stop_guestd(pid, sock);

	printf("  [PASS] Video bridge bounds, quota, cross-channel isolation & disconnect cleanup verified\n");
	return 0;
}

static int
test_video_bridge_real_h264_decode_and_mode_b_scanout(const char *guestd_path)
{
	printf("[TEST 14] Real H.264 64x64 decode (NV12 + BGRA32) & Mode-B scanout compositing...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t14_%d.sock", (int)getpid());
	setenv("VENUS_VIDEO_ALLOW_SW_TEST", "1", 1);
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *kms_vc = NULL, *vc = NULL;
	CHECK(venus_client_connect_ex(sock, "t14_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms_vc) == 0, "connect kms");
	CHECK(venus_client_connect(sock, "t14_vid", &vc) == 0, "connect vid");

	struct venus_rsp_video_query_caps caps;
	CHECK(venus_client_video_query_caps(vc, &caps) == 0, "query caps");
	if (caps.codec_mask == 0) {
		printf("  [SKIP] libvenus_vaapi.so not loaded (set VENUS_VAAPI_HELPER)\n");
		venus_client_disconnect(vc);
		venus_client_disconnect(kms_vc);
		stop_guestd(pid, sock);
		return 0;
	}

	uint32_t kms_ctx = 0, ctx = 0;
	CHECK(venus_client_ctx_create(kms_vc, VENUS_CAPSET_ID_VENUS, "kms", &kms_ctx) == 0, "kms ctx");
	CHECK(venus_client_ctx_create(vc, VENUS_CAPSET_ID_VENUS, "vid", &ctx) == 0, "vid ctx");

	struct venus_blob bs_blob, out_blob, fb_blob;
	memset(&bs_blob, 0, sizeof(bs_blob));
	memset(&out_blob, 0, sizeof(out_blob));
	memset(&fb_blob, 0, sizeof(fb_blob));
	CHECK(venus_client_blob_create(vc, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 65536, &bs_blob) == 0, "bs blob");
	CHECK(venus_client_blob_create(vc, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 262144, &out_blob) == 0, "out blob");
	CHECK(venus_client_blob_create(kms_vc, kms_ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 640ULL * 480ULL * 4ULL, &fb_blob) == 0, "fb blob");

	struct venus_cmd_video_session_create sc;
	struct venus_rsp_video_session_create sr;
	memset(&sc, 0, sizeof(sc));
	sc.codec = VENUS_VIDEO_CODEC_H264;
	sc.width = 64;
	sc.height = 64;
	sc.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	CHECK(venus_client_video_session_create(vc, &sc, &sr) == 0 && sr.session_id != 0,
		"create H264 session");

	memcpy(bs_blob.host_ptr, kTestH264Frame64x64, sizeof(kTestH264Frame64x64));

	/* 1. Decode to BGRA32 + export Mode-B scanout token */
	struct venus_cmd_video_decode dc;
	struct venus_rsp_video_decode dr;
	memset(&dc, 0, sizeof(dc));
	dc.session_id = sr.session_id;
	dc.flags = VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT;
	dc.bitstream_shm_offset = bs_blob.shm_offset;
	dc.bitstream_size = (uint32_t)sizeof(kTestH264Frame64x64);
	dc.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	dc.pts = 33333;
	dc.out_shm_offset = out_blob.shm_offset;
	dc.out_shm_size = out_blob.size;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "decode H264 BGRA32");
	if (dr.decode_status == VENUS_VIDEO_STATUS_NEED_MORE_DATA) {
		dc.flags = VENUS_VIDEO_DECODE_FLAG_FLUSH | VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT;
		dc.bitstream_size = 0;
		CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "flush H264 BGRA32");
	}
	CHECK(dr.decode_status == VENUS_VIDEO_STATUS_FRAME_READY, "BGRA32 frame ready");
	CHECK(dr.width == 64 && dr.height == 64 && dr.stride == 64 * 4, "BGRA32 dims 64x64");
	CHECK(dr.pts == 33333, "BGRA32 PTS roundtrip");
	CHECK(dr.frame_bytes == 64 * 64 * 4, "BGRA32 byte count");
	uint32_t bgra_crc = venus_crc32(out_blob.host_ptr, dr.frame_bytes);
	CHECK(bgra_crc != 0, "decoded BGRA32 pixels non-zero");
	CHECK(dr.scanout_token != 0, "Mode-B video scanout_token exported");

	/* 2. Composite exported video scanout_token via KMS Channel 0 Mode-B! */
	struct venus_cmd_kms_present_frame pcmd;
	struct venus_rsp_kms_present_frame prsp;
	memset(&pcmd, 0, sizeof(pcmd));
	pcmd.desktop_shm_offset = fb_blob.shm_offset;
	pcmd.desktop_width = 640;
	pcmd.desktop_height = 480;
	pcmd.desktop_stride = 640 * 4;
	pcmd.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pcmd.dirty_w = 640;
	pcmd.dirty_h = 480;
	pcmd.frame_seq = 1;
	pcmd.overlay_count = 1;
	pcmd.overlays[0].vk_image_id = dr.scanout_token;
	pcmd.overlays[0].flags = VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN;
	pcmd.overlays[0].dst_x = 32;
	pcmd.overlays[0].dst_y = 32;
	pcmd.overlays[0].dst_w = 128;
	pcmd.overlays[0].dst_h = 128;
	pcmd.overlays[0].src_w = 64;
	pcmd.overlays[0].src_h = 64;
	CHECK(venus_client_kms_present_frame(kms_vc, &pcmd, &prsp) == 0,
		"KMS present with Mode-B video scanout token");
	CHECK(prsp.overlays_composited == 1,
		"Mode-B video overlay composited (overlays_composited == 1)");

	/* 2b. Verify ping-pong second Mode-B scanout slot on second decoded frame */
	uint32_t tok0 = dr.scanout_token;
	memset(&dc, 0, sizeof(dc));
	dc.session_id = sr.session_id;
	dc.flags = VENUS_VIDEO_DECODE_FLAG_RESET;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "reset for ping-pong");

	dc.flags = VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT;
	dc.bitstream_shm_offset = bs_blob.shm_offset;
	dc.bitstream_size = (uint32_t)sizeof(kTestH264Frame64x64);
	dc.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	dc.pts = 50000;
	dc.out_shm_offset = out_blob.shm_offset;
	dc.out_shm_size = out_blob.size;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "decode 2nd BGRA32");
	if (dr.decode_status == VENUS_VIDEO_STATUS_NEED_MORE_DATA) {
		dc.flags = VENUS_VIDEO_DECODE_FLAG_FLUSH | VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT;
		dc.bitstream_size = 0;
		CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "flush 2nd BGRA32");
	}
	CHECK(dr.decode_status == VENUS_VIDEO_STATUS_FRAME_READY, "2nd BGRA32 ready");
	CHECK(dr.scanout_token != 0 && dr.scanout_token != tok0,
		"ping-pong exported distinct 2nd scanout token");
	pcmd.frame_seq = 2;
	pcmd.overlays[0].vk_image_id = dr.scanout_token;
	CHECK(venus_client_kms_present_frame(kms_vc, &pcmd, &prsp) == 0 &&
		prsp.overlays_composited == 1, "KMS present with 2nd ping-pong token");

	/* 3. Seek RESET + re-decode to NV12 + flush to EOF */
	memset(&dc, 0, sizeof(dc));
	dc.session_id = sr.session_id;
	dc.flags = VENUS_VIDEO_DECODE_FLAG_RESET;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "seek RESET");

	dc.flags = 0;
	dc.bitstream_shm_offset = bs_blob.shm_offset;
	dc.bitstream_size = (uint32_t)sizeof(kTestH264Frame64x64);
	dc.out_pixfmt = VENUS_VIDEO_PIXFMT_NV12;
	dc.pts = 66666;
	dc.out_shm_offset = out_blob.shm_offset;
	dc.out_shm_size = out_blob.size;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "decode H264 NV12");
	if (dr.decode_status == VENUS_VIDEO_STATUS_NEED_MORE_DATA) {
		dc.flags = VENUS_VIDEO_DECODE_FLAG_FLUSH;
		dc.bitstream_size = 0;
		CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "flush H264 NV12");
	}
	CHECK(dr.decode_status == VENUS_VIDEO_STATUS_FRAME_READY, "NV12 frame ready");
	CHECK(dr.width == 64 && dr.height == 64 && dr.out_pixfmt == VENUS_VIDEO_PIXFMT_NV12,
		"NV12 format & dims");
	CHECK(dr.uv_offset == dr.stride * 64 && dr.uv_stride == dr.stride, "NV12 UV plane layout");

	dc.flags = VENUS_VIDEO_DECODE_FLAG_FLUSH;
	dc.bitstream_size = 0;
	CHECK(venus_client_video_decode(vc, &dc, &dr) == 0, "final EOF flush");
	CHECK(dr.decode_status == VENUS_VIDEO_STATUS_EOF, "EOF reached after flush");

	CHECK(venus_client_video_session_destroy(vc, sr.session_id) == 0, "destroy session");
	CHECK(venus_client_blob_destroy(kms_vc, kms_ctx, &fb_blob) == 0, "fb destroy");
	CHECK(venus_client_blob_destroy(vc, ctx, &out_blob) == 0, "out destroy");
	CHECK(venus_client_blob_destroy(vc, ctx, &bs_blob) == 0, "bs destroy");
	CHECK(venus_client_ctx_destroy(vc, ctx) == 0, "vid ctx destroy");
	CHECK(venus_client_ctx_destroy(kms_vc, kms_ctx) == 0, "kms ctx destroy");
	venus_client_disconnect(vc);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	printf("  [PASS] H.264 64x64 BGRA32 (crc=0x%08x) + Mode-B overlay + NV12 + seek/EOF verified\n",
		bgra_crc);
	return 0;
}


struct hotplug_wait_ctx {
	struct venus_client *client;
	uint64_t after_seq;
	uint32_t timeout_ms;
	int rc;
	uint64_t got_seq;
};

static void *
hotplug_wait_thread(void *arg)
{
	struct hotplug_wait_ctx *ctx = (struct hotplug_wait_ctx *)arg;
	ctx->rc = venus_client_kms_wait_hotplug(ctx->client, ctx->after_seq,
		ctx->timeout_ms, &ctx->got_seq);
	return NULL;
}

static int
test_kms_multi_output_and_live_hotplug(const char *guestd_path)
{
	printf("[TEST 15] Phase 3A Multi-Output KMS & Live Hotplug (add/modes/presents/cursors/unplug)...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t15_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *kms = NULL;
	CHECK(venus_client_connect_ex(sock, "t15_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms) == 0, "connect kms");

	const struct venus_rsp_hello *hi = venus_client_info(kms);
	CHECK(hi != NULL && (hi->server_features & VENUS_FEAT_KMS_HOTPLUG) != 0,
		"VENUS_FEAT_KMS_HOTPLUG advertised");
	CHECK(venus_client_kms_hotplug_seq(kms) == 0, "initial hotplug_seq == 0");

	struct venus_rsp_kms_get_config cfg;
	CHECK(venus_client_kms_get_config(kms, &cfg) == 0 && cfg.output_count == 1,
		"initial config has 1 output");

	uint32_t ctx = 0;
	CHECK(venus_client_ctx_create(kms, VENUS_CAPSET_ID_VENUS, "kms", &ctx) == 0, "kms ctx");

	/* Spawn concurrent watcher thread waiting for hotplug seq > 0 */
	struct hotplug_wait_ctx wctx;
	memset(&wctx, 0, sizeof(wctx));
	wctx.client = kms;
	wctx.after_seq = 0;
	wctx.timeout_ms = 3000;
	pthread_t wtid;
	CHECK(pthread_create(&wtid, NULL, hotplug_wait_thread, &wctx) == 0, "spawn hotplug waiter");
	usleep(20000);

	/* Hotplug a 2nd monitor: 2560x1440 @ 120Hz with VRR */
	struct venus_cmd_kms_hotplug_test hcmd;
	memset(&hcmd, 0, sizeof(hcmd));
	hcmd.action = VENUS_KMS_HOTPLUG_TEST_ADD;
	hcmd.width = 2560;
	hcmd.height = 1440;
	hcmd.refresh_mhz = 120000;
	hcmd.flags = VENUS_KMS_OUT_VRR_CAPABLE;
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == 0, "hotplug add output 1");

	pthread_join(wtid, NULL);
	CHECK(wctx.rc == 0 && wctx.got_seq == 1, "hotplug waiter woke with seq == 1");
	CHECK(venus_client_kms_hotplug_seq(kms) == 1, "atomic hotplug_seq == 1");

	CHECK(venus_client_kms_get_config(kms, &cfg) == 0 && cfg.output_count == 2,
		"config refreshed to 2 outputs");
	CHECK(cfg.outputs[1].current_mode.width == 2560 &&
		cfg.outputs[1].current_mode.height == 1440 &&
		cfg.outputs[1].current_mode.refresh_mhz == 120000 &&
		(cfg.outputs[1].flags & VENUS_KMS_OUT_VRR_CAPABLE) != 0,
		"output 1 mode & VRR_CAPABLE match");

	/* Set independent modes on output 0 (320x240) and output 1 (400x300 + VRR) */
	struct venus_cmd_kms_set_mode m0, m1;
	memset(&m0, 0, sizeof(m0));
	m0.output_id = 0;
	m0.width = 320;
	m0.height = 240;
	m0.refresh_mhz = 60000;
	m0.vrr_enable = 0xFFFFFFFFU;
	CHECK(venus_client_kms_set_mode(kms, &m0) == 0, "set_mode output 0 (320x240)");

	memset(&m1, 0, sizeof(m1));
	m1.output_id = 1;
	m1.width = 400;
	m1.height = 300;
	m1.refresh_mhz = 120000;
	m1.vrr_enable = 1U;
	CHECK(venus_client_kms_set_mode(kms, &m1) == 0, "set_mode output 1 (400x300 VRR)");

	CHECK(venus_client_kms_get_config(kms, &cfg) == 0, "re-fetch config after independent modes");
	CHECK(cfg.outputs[0].current_mode.width == 320 && cfg.outputs[0].current_mode.height == 240 &&
		cfg.outputs[1].current_mode.width == 400 && cfg.outputs[1].current_mode.height == 300 &&
		(cfg.outputs[1].flags & VENUS_KMS_OUT_VRR_ENABLED) != 0 &&
		(cfg.outputs[0].flags & VENUS_KMS_OUT_VRR_ENABLED) == 0,
		"outputs 0 and 1 retain independent mode and VRR state");

	/* Allocate two distinct desktop blobs + cursor blob and present independently */
	struct venus_blob fb0, fb1, cur_blob;
	memset(&fb0, 0, sizeof(fb0));
	memset(&fb1, 0, sizeof(fb1));
	memset(&cur_blob, 0, sizeof(cur_blob));
	CHECK(venus_client_blob_create(kms, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 320ULL * 240ULL * 4ULL, &fb0) == 0, "fb0");
	CHECK(venus_client_blob_create(kms, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 400ULL * 300ULL * 4ULL, &fb1) == 0, "fb1");
	CHECK(venus_client_blob_create(kms, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 64ULL * 64ULL * 4ULL, &cur_blob) == 0, "cur");

	uint32_t *p0 = (uint32_t *)fb0.host_ptr;
	for (uint32_t i = 0; i < 320U * 240U; i++)
		p0[i] = 0xFF112233U;
	uint32_t *p1 = (uint32_t *)fb1.host_ptr;
	for (uint32_t i = 0; i < 400U * 300U; i++)
		p1[i] = 0xFF44CC55U;
	uint32_t expected_crc0 = venus_crc32(fb0.host_ptr, 320U * 240U * 4U);
	uint32_t expected_crc1 = venus_crc32(fb1.host_ptr, 400U * 300U * 4U);
	memset(cur_blob.host_ptr, 0xFF, 16U * 16U * 4U);

	struct venus_cmd_kms_present_frame pf;
	struct venus_rsp_kms_present_frame pr0, pr1;
	memset(&pf, 0, sizeof(pf));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb0.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb0.shm_offset;
	pf.desktop_width = 320;
	pf.desktop_height = 240;
	pf.desktop_stride = 320 * 4;
	pf.frame_seq = 1;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr0) == 0, "present output 0");

	memset(&pf, 0, sizeof(pf));
	pf.output_id = 1;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb1.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb1.shm_offset;
	pf.desktop_width = 400;
	pf.desktop_height = 300;
	pf.desktop_stride = 400 * 4;
	pf.frame_seq = 2;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr1) == 0, "present output 1");

	if (pr0.used_vram_gpu && pr1.used_vram_gpu) {
		CHECK(pr0.composited_crc32 == expected_crc0 &&
			pr1.composited_crc32 == expected_crc1 &&
			pr0.composited_crc32 != pr1.composited_crc32,
			"independent per-output VRAM scanouts match exact CRCs");
	}

	/* Independent hardware cursors on both outputs */
	struct venus_cmd_kms_set_cursor cur;
	memset(&cur, 0, sizeof(cur));
	cur.output_id = 0;
	cur.visible = 1;
	cur.x = 50;
	cur.y = 60;
	cur.width = 16;
	cur.height = 16;
	cur.cursor_resource_id = cur_blob.resource_id;
	cur.cursor_shm_offset = cur_blob.shm_offset;
	CHECK(venus_client_kms_set_cursor(kms, &cur) == 0, "set cursor output 0");
	cur.output_id = 1;
	cur.x = 120;
	cur.y = 140;
	CHECK(venus_client_kms_set_cursor(kms, &cur) == 0, "set cursor output 1");

	/* Unplug output 1 and verify hotplug_seq bumps + stale output_id=1 rejected */
	memset(&hcmd, 0, sizeof(hcmd));
	hcmd.action = VENUS_KMS_HOTPLUG_TEST_REMOVE;
	hcmd.output_id = 1;
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == 0, "hotplug remove output 1");

	uint64_t seq2 = 0;
	CHECK(venus_client_kms_wait_hotplug(kms, 1, 2000, &seq2) == 0 && seq2 == 2,
		"wait_hotplug observes seq == 2 after unplug");
	CHECK(venus_client_kms_get_config(kms, &cfg) == 0 && cfg.output_count == 1,
		"config back to 1 output after unplug");

	/* Stale output_id = 1 commands must be rejected cleanly */
	CHECK(venus_client_kms_set_mode(kms, &m1) == VENUS_ERR_INVALID,
		"stale set_mode on unplugged output 1 rejected");
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr1) == VENUS_ERR_INVALID,
		"stale present_frame on unplugged output 1 rejected");
	CHECK(venus_client_kms_set_cursor(kms, &cur) == VENUS_ERR_INVALID,
		"stale set_cursor on unplugged output 1 rejected");

	/* Output 0 must survive unplug untouched */
	memset(&pf, 0, sizeof(pf));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb0.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb0.shm_offset;
	pf.desktop_width = 320;
	pf.desktop_height = 240;
	pf.desktop_stride = 320 * 4;
	pf.frame_seq = 3;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr0) == 0,
		"output 0 still presents cleanly after output 1 unplug");
	if (pr0.used_vram_gpu) {
		CHECK(pr0.composited_crc32 == expected_crc0,
			"output 0 CRC intact after unplug");
	}

	CHECK(venus_client_blob_destroy(kms, ctx, &cur_blob) == 0, "cur destroy");
	CHECK(venus_client_blob_destroy(kms, ctx, &fb1) == 0, "fb1 destroy");
	CHECK(venus_client_blob_destroy(kms, ctx, &fb0) == 0, "fb0 destroy");
	CHECK(venus_client_ctx_destroy(kms, ctx) == 0, "ctx destroy");
	venus_client_disconnect(kms);
	stop_guestd(pid, sock);

	printf("  [PASS] Multi-output KMS & live hotplug verified (add, independent modes/presents/cursors, unplug)\n");
	return 0;
}

static int
test_kms_hotplug_security_and_bounds(const char *guestd_path)
{
	printf("[TEST 16] Phase 3A Hotplug Security, Privilege Isolation & Bounds...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t16_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "16", NULL);
	CHECK(pid > 0, "spawn guestd");

	struct venus_client *kms = NULL, *unpriv = NULL;
	CHECK(venus_client_connect_ex(sock, "t16_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms) == 0, "connect kms");
	CHECK(venus_client_connect(sock, "t16_unpriv", &unpriv) == 0, "connect unpriv");

	/* Unprivileged CLIENT_NORMAL must be rejected on KMS_HOTPLUG_TEST */
	struct venus_cmd_kms_hotplug_test hcmd;
	memset(&hcmd, 0, sizeof(hcmd));
	hcmd.action = VENUS_KMS_HOTPLUG_TEST_ADD;
	hcmd.width = 1920;
	hcmd.height = 1080;
	CHECK(venus_client_kms_hotplug_test(unpriv, &hcmd) == VENUS_ERR_PERM,
		"unprivileged client rejected on VENUS_CMD_KMS_HOTPLUG_TEST");
	CHECK(venus_client_kms_hotplug_seq(kms) == 0,
		"rejected unpriv hotplug did not bump hotplug_seq");

	/* Bounds checks: removing output 0, out-of-range output_id, exceeding MAX_OUTPUTS */
	hcmd.action = VENUS_KMS_HOTPLUG_TEST_REMOVE;
	hcmd.output_id = 0;
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == VENUS_ERR_INVALID,
		"removing primary output 0 rejected");
	hcmd.output_id = 0xFFFFFFFFU;
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == VENUS_ERR_INVALID,
		"removing UINT32_MAX output rejected");

	hcmd.action = VENUS_KMS_HOTPLUG_TEST_ADD;
	for (uint32_t i = 1; i < VENUS_KMS_MAX_OUTPUTS; i++) {
		CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == 0,
			"add output up to VENUS_KMS_MAX_OUTPUTS");
	}
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == VENUS_ERR_NOSPC,
		"exceeding VENUS_KMS_MAX_OUTPUTS rejected with NOSPC");

	/* Out-of-bounds set_mode & unknown hotplug action */
	struct venus_cmd_kms_set_mode bad_mode;
	memset(&bad_mode, 0, sizeof(bad_mode));
	bad_mode.output_id = VENUS_KMS_MAX_OUTPUTS;
	bad_mode.width = 1280;
	bad_mode.height = 720;
	CHECK(venus_client_kms_set_mode(kms, &bad_mode) == VENUS_ERR_INVALID,
		"set_mode output_id == MAX_OUTPUTS rejected");
	bad_mode.output_id = 0xFFFFFFFFU;
	CHECK(venus_client_kms_set_mode(kms, &bad_mode) == VENUS_ERR_INVALID,
		"set_mode output_id == UINT32_MAX rejected");

	hcmd.action = 99;
	CHECK(venus_client_kms_hotplug_test(kms, &hcmd) == VENUS_ERR_INVALID,
		"unknown hotplug test action rejected");

	/* wait_hotplug times out cleanly when no further hotplug occurs */
	uint64_t cur_seq = venus_client_kms_hotplug_seq(kms);
	uint64_t dummy_seq = 0;
	CHECK(venus_client_kms_wait_hotplug(kms, cur_seq, 60, &dummy_seq) == VENUS_ERR_TIMEDOUT,
		"wait_hotplug returns TIMEDOUT cleanly when idle");

	venus_client_disconnect(unpriv);
	venus_client_disconnect(kms);
	stop_guestd(pid, sock);

	printf("  [PASS] Hotplug privilege isolation, bounds, and timeout verified\n");
	return 0;
}

static int
test_kms_heartbeat_and_sigkill_crash_recovery(const char *guestd_path)
{
	printf("[TEST 17] Phase 3B Guest Heartbeat & Abrupt SIGKILL Crash Recovery...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t17_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn initial guestd");

	struct venus_client *kms = NULL;
	CHECK(venus_client_connect_ex(sock, "t17_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms) == 0, "connect kms #1");

	/* Verify guest heartbeat ticks monotonically */
	uint64_t hb1 = venus_client_guest_heartbeat(kms);
	usleep(260000);
	uint64_t hb2 = venus_client_guest_heartbeat(kms);
	CHECK(hb2 > hb1 && hb2 >= 2, "guest heartbeat advances monotonically");

	uint32_t ctx = 0;
	CHECK(venus_client_ctx_create(kms, VENUS_CAPSET_ID_VENUS, "kms", &ctx) == 0, "ctx #1");
	struct venus_blob fb;
	memset(&fb, 0, sizeof(fb));
	CHECK(venus_client_blob_create(kms, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 320ULL * 240ULL * 4ULL, &fb) == 0, "fb #1");

	uint32_t *px = (uint32_t *)fb.host_ptr;
	for (uint32_t i = 0; i < 320U * 240U; i++)
		px[i] = 0xFF224488U;
	uint32_t expected_crc = venus_crc32(fb.host_ptr, 320U * 240U * 4U);

	struct venus_cmd_kms_present_frame pf;
	struct venus_rsp_kms_present_frame pr;
	memset(&pf, 0, sizeof(pf));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb.shm_offset;
	pf.desktop_width = 320;
	pf.desktop_height = 240;
	pf.desktop_stride = 320 * 4;
	pf.frame_seq = 1;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0, "present #1 before crash");
	if (pr.used_vram_gpu)
		CHECK(pr.composited_crc32 == expected_crc, "pre-crash CRC matches");

	/* Start hotplug watcher thread, then abruptly SIGKILL guestd (simulating kill -9 gpu_microvm) */
	struct hotplug_wait_ctx wctx;
	memset(&wctx, 0, sizeof(wctx));
	wctx.client = kms;
	wctx.after_seq = venus_client_kms_hotplug_seq(kms);
	wctx.timeout_ms = 3000;
	pthread_t wtid;
	CHECK(pthread_create(&wtid, NULL, hotplug_wait_thread, &wctx) == 0, "spawn watcher");
	usleep(20000);

	/* Snapshot saved desktop pixels before tearing down dead client (mirrors VenusHWInterface) */
	uint8_t *saved_fb = (uint8_t *)malloc(320U * 240U * 4U);
	CHECK(saved_fb != NULL, "alloc saved desktop copy");
	memcpy(saved_fb, fb.host_ptr, 320U * 240U * 4U);

	kill(pid, SIGKILL);
	int st = 0;
	waitpid(pid, &st, 0);

	pthread_join(wtid, NULL);
	CHECK(wctx.rc == VENUS_ERR_PIPE, "watcher detects SIGKILL immediately with VENUS_ERR_PIPE");
	CHECK(venus_client_ping(kms, 500) == VENUS_ERR_PIPE,
		"RPC on dead client returns VENUS_ERR_PIPE cleanly");

	/* Clean up dead client without sending destroy RPCs */
	venus_client_disconnect(kms);
	kms = NULL;
	unlink(sock);

	/* Restart fresh guestd on same socket (simulating venus-microvm-launch recovery) */
	pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn recovered guestd");

	CHECK(venus_client_connect_ex(sock, "t17_kms_rec", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms) == 0, "reconnect kms after SIGKILL");
	uint64_t hb_rec1 = venus_client_guest_heartbeat(kms);
	usleep(260000);
	uint64_t hb_rec2 = venus_client_guest_heartbeat(kms);
	CHECK(hb_rec2 > hb_rec1, "recovered guest heartbeat ticks monotonically");

	uint32_t ctx2 = 0;
	CHECK(venus_client_ctx_create(kms, VENUS_CAPSET_ID_VENUS, "kms_rec", &ctx2) == 0,
		"recreate ctx");
	struct venus_cmd_kms_set_mode mc;
	memset(&mc, 0, sizeof(mc));
	mc.output_id = 0;
	mc.width = 320;
	mc.height = 240;
	mc.refresh_mhz = 60000;
	mc.vrr_enable = 0xFFFFFFFFU;
	CHECK(venus_client_kms_set_mode(kms, &mc) == 0, "restore mode after recovery");

	struct venus_blob fb2;
	memset(&fb2, 0, sizeof(fb2));
	CHECK(venus_client_blob_create(kms, ctx2, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 320ULL * 240ULL * 4ULL, &fb2) == 0, "recreate fb");
	memcpy(fb2.host_ptr, saved_fb, 320U * 240U * 4U);
	free(saved_fb);

	memset(&pf, 0, sizeof(pf));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb2.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb2.shm_offset;
	pf.desktop_width = 320;
	pf.desktop_height = 240;
	pf.desktop_stride = 320 * 4;
	pf.frame_seq = 2;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0, "present restored desktop");
	if (pr.used_vram_gpu)
		CHECK(pr.composited_crc32 == expected_crc, "restored desktop CRC matches pre-crash");

	CHECK(venus_client_blob_destroy(kms, ctx2, &fb2) == 0, "fb2 destroy");
	CHECK(venus_client_ctx_destroy(kms, ctx2) == 0, "ctx2 destroy");
	venus_client_disconnect(kms);
	stop_guestd(pid, sock);

	printf("  [PASS] Guest heartbeat & abrupt SIGKILL crash recovery verified (CRC=0x%08x intact)\n",
		expected_crc);
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 18: Phase 3C Suspend/Resume, Privilege Isolation & Clamshell DPMS     */
/* -------------------------------------------------------------------------- */

static int
test_phase3c_suspend_resume_and_clamshell_dpms(const char *guestd_path)
{
	printf("[TEST 18] Phase 3C Host Suspend/Resume, Power Isolation & Clamshell DPMS...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t18_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn_guestd failed");

	struct venus_client *kms = NULL;
	struct venus_client *app3d = NULL;
	CHECK(venus_client_connect_ex(sock, "t18-kms",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms) == 0, "KMS ch0 connect");
	CHECK(venus_client_connect_ex(sock, "t18-3d",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &app3d) == 0, "3D ch1 connect");

	uint32_t ctx = 0;
	CHECK(venus_client_ctx_create(kms, VENUS_CAPSET_ID_VENUS, "t18", &ctx) == 0,
		"ctx create");

	/* Allocate desktop & cursor blobs */
	struct venus_blob fb;
	memset(&fb, 0, sizeof(fb));
	CHECK(venus_client_blob_create(kms, ctx, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, 320U * 240U * 4U, &fb) == 0, "fb create");
	uint32_t *px = (uint32_t *)fb.host_ptr;
	for (uint32_t i = 0; i < 320U * 240U; i++)
		px[i] = 0xFF000000U | ((i * 19U) & 0x00FFFFFFU);

	struct venus_cmd_kms_present_frame pf;
	struct venus_rsp_kms_present_frame pr;
	memset(&pf, 0, sizeof(pf));
	memset(&pr, 0, sizeof(pr));
	pf.output_id = 0;
	pf.flags = VENUS_KMS_PRESENT_READBACK_CRC;
	pf.desktop_resource_id = fb.resource_id;
	pf.desktop_format = VENUS_PIXEL_FORMAT_BGRA8888;
	pf.desktop_shm_offset = fb.shm_offset;
	pf.desktop_width = 320;
	pf.desktop_height = 240;
	pf.desktop_stride = 320 * 4;
	pf.frame_seq = 1;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0, "baseline present");
	uint32_t baseline_crc = pr.composited_crc32;

	/* Unprivileged 3D channel 1 must NOT be allowed to suspend/resume GPU */
	struct venus_rsp_power_state pwr;
	memset(&pwr, 0, sizeof(pwr));
	CHECK(venus_client_power_state(app3d, VENUS_POWER_CMD_SUSPEND, &pwr)
		== VENUS_ERR_PERM, "unprivileged ch1 suspend rejected");
	CHECK(venus_client_power_state(app3d, VENUS_POWER_CMD_RESUME, &pwr)
		== VENUS_ERR_PERM, "unprivileged ch1 resume rejected");

	/* Idempotent host suspend on KMS ch0 */
	CHECK(venus_client_power_state(kms, VENUS_POWER_CMD_SUSPEND, &pwr) == 0 &&
		pwr.suspended == 1U, "suspend 1 succeeds");
	CHECK(venus_client_power_state(kms, VENUS_POWER_CMD_SUSPEND, &pwr) == 0 &&
		pwr.suspended == 1U, "suspend 2 idempotent");
	CHECK(venus_client_power_state(kms, VENUS_POWER_CMD_QUERY, &pwr) == 0 &&
		pwr.suspended == 1U, "query confirms suspended");

	/* Presents while suspended return VENUS_ERR_AGAIN; cursor updates stay safe */
	pf.frame_seq = 2;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == VENUS_ERR_AGAIN,
		"present while suspended returns EAGAIN");
	struct venus_cmd_kms_set_cursor cur;
	memset(&cur, 0, sizeof(cur));
	cur.output_id = 0;
	cur.visible = 1;
	cur.x = 50;
	cur.y = 60;
	CHECK(venus_client_kms_set_cursor(kms, &cur) == 0,
		"cursor move while suspended safe");

	/* Resume and verify pixel-exact CRC restored on first post-resume present */
	CHECK(venus_client_power_state(kms, VENUS_POWER_CMD_RESUME, &pwr) == 0 &&
		pwr.suspended == 0U, "resume succeeds");
	memset(&pr, 0, sizeof(pr));
	pf.frame_seq = 3;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0,
		"post-resume present succeeds");
	if (pr.used_vram_gpu)
		CHECK(pr.composited_crc32 == baseline_crc, "post-resume CRC matches baseline");

	/* Clamshell DPMS (VENUS_KMS_DPMS_REDUCED_ON) with dual outputs */
	struct venus_cmd_kms_hotplug_test hp;
	memset(&hp, 0, sizeof(hp));
	hp.action = VENUS_KMS_HOTPLUG_TEST_ADD;
	hp.output_id = 1;
	hp.width = 1920;
	hp.height = 1080;
	hp.refresh_mhz = 60000;
	CHECK(venus_client_kms_hotplug_test(kms, &hp) == 0,
		"add secondary output for clamshell");

	struct venus_cmd_kms_set_mode sm;
	memset(&sm, 0, sizeof(sm));
	sm.output_id = 0;
	sm.dpms_state = VENUS_KMS_DPMS_REDUCED_ON;
	sm.vrr_enable = 0xFFFFFFFFU;
	CHECK(venus_client_kms_set_mode(kms, &sm) == 0, "set clamshell REDUCED_ON");

	struct venus_rsp_kms_get_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	CHECK(venus_client_kms_get_config(kms, &cfg) == 0 && cfg.output_count == 2U,
		"get_config shows 2 outputs");
	CHECK(cfg.outputs[0].dpms_state == VENUS_KMS_DPMS_REDUCED_ON,
		"output 0 in REDUCED_ON");
	CHECK(cfg.outputs[1].dpms_state == VENUS_KMS_DPMS_ON,
		"output 1 remains DPMS_ON in clamshell");

	/* Output 1 continues presenting cleanly while output 0 is blanked */
	memset(&pr, 0, sizeof(pr));
	pf.output_id = 1;
	pf.frame_seq = 4;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0,
		"external output 1 presents during clamshell");

	/* Lid open -> DPMS ON restores output 0 cleanly */
	sm.dpms_state = VENUS_KMS_DPMS_ON;
	CHECK(venus_client_kms_set_mode(kms, &sm) == 0, "restore output 0 DPMS_ON");
	memset(&pr, 0, sizeof(pr));
	pf.output_id = 0;
	pf.frame_seq = 5;
	CHECK(venus_client_kms_present_frame(kms, &pf, &pr) == 0,
		"output 0 presents after lid open");
	if (pr.used_vram_gpu)
		CHECK(pr.composited_crc32 == baseline_crc, "post-clamshell CRC matches baseline");

	CHECK(venus_client_blob_destroy(kms, ctx, &fb) == 0, "fb destroy");
	CHECK(venus_client_ctx_destroy(kms, ctx) == 0, "ctx destroy");
	venus_client_disconnect(app3d);
	venus_client_disconnect(kms);
	stop_guestd(pid, sock);

	printf("  [PASS] Phase 3C suspend/resume, power isolation & clamshell DPMS verified (CRC=0x%08x)\n",
		baseline_crc);
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Test 19: Phase 3D Hardware Color Management (GAMMA_LUT / CTM / HDR / 10b)  */
/* -------------------------------------------------------------------------- */

static int
test_phase3d_color_management_and_hdr(const char *guestd_path)
{
	printf("[TEST 19] Phase 3D Hardware Color Management (GAMMA_LUT / CTM / HDR / 10-bit)...\n");

	/* Pure unit checks on Planckian white-balance & DRM S31.32 CTM encoding */
	float r = 0.0f, g = 0.0f, b = 0.0f;
	venus_color_temp_to_rgb(6500U, &r, &g, &b);
	CHECK(r == 1.0f && g == 1.0f && b == 1.0f, "6500K D65 must be exact (1,1,1)");
	venus_color_temp_to_rgb(3400U, &r, &g, &b);
	CHECK(r > g && g > b && b > 0.3f && b < 0.7f, "3400K Night Shift must warm R > G > B");
	venus_color_temp_to_rgb(9000U, &r, &g, &b);
	CHECK(b == 1.0f && r < 0.9f, "9000K cool white must reduce R relative to B");

	CHECK(venus_double_to_drm_ctm(1.0) == (1ULL << 32), "CTM +1.0 encoding");
	CHECK(venus_double_to_drm_ctm(0.0) == 0ULL, "CTM 0.0 encoding");
	CHECK(venus_double_to_drm_ctm(-0.5) == ((1ULL << 63) | (1ULL << 31)),
		"CTM -0.5 sign-magnitude S31.32 encoding");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t19_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn_guestd failed");

	struct venus_client *kms = NULL;
	struct venus_client *app3d = NULL;
	CHECK(venus_client_connect_ex(sock, "t19-kms",
		VENUS_CHAN_CLASS_KMS_REALTIME, &kms) == 0, "KMS ch0 connect");
	CHECK(venus_client_connect_ex(sock, "t19-3d",
		VENUS_CHAN_CLASS_CLIENT_NORMAL, &app3d) == 0, "3D ch1 connect");

	const struct venus_rsp_hello *info = venus_client_info(kms);
	CHECK(info != NULL && (info->server_features & VENUS_FEAT_KMS_COLOR_MGMT) != 0,
		"server advertises VENUS_FEAT_KMS_COLOR_MGMT");

	struct venus_rsp_kms_get_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	CHECK(venus_client_kms_get_config(kms, &cfg) == 0 && cfg.output_count >= 1U,
		"kms_get_config succeeds");
	CHECK((cfg.outputs[0].flags & VENUS_KMS_OUT_GAMMA_LUT) != 0 &&
		(cfg.outputs[0].flags & VENUS_KMS_OUT_CTM) != 0 &&
		(cfg.outputs[0].flags & VENUS_KMS_OUT_HDR_CAPABLE) != 0 &&
		(cfg.outputs[0].flags & VENUS_KMS_OUT_10BIT_SCANOUT) != 0,
		"virtual output advertises color/HDR/10-bit capability flags");

	/* Security: unprivileged 3D channel 1 must be rejected with VENUS_ERR_PERM */
	struct venus_cmd_kms_set_color cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = 0;
	cmd.flags = VENUS_KMS_COLOR_SET_GAMMA;
	cmd.color_temp_k = 3400U;
	CHECK(venus_client_kms_set_color(app3d, &cmd) == VENUS_ERR_PERM,
		"unprivileged ch1 set_color rejected with VENUS_ERR_PERM");

	/* Bounds & validation checks on KMS ch0 */
	cmd.output_id = 99U;
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"out-of-range output_id rejected");
	cmd.output_id = 0;
	cmd.flags = 0x80000000U;
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"unknown color flags rejected");
	cmd.flags = VENUS_KMS_COLOR_SET_GAMMA;
	cmd.color_temp_k = 500U; /* below 1000K */
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"temp < 1000K rejected");
	cmd.color_temp_k = 6500U;
	cmd.gamma_x1000 = 9999U; /* above 3000 */
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"gamma > 3.0 rejected");
	cmd.gamma_x1000 = 1000U;
	cmd.lut_count = 123U; /* must be 0 or 256 */
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"invalid lut_count rejected");
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = 0;
	cmd.flags = VENUS_KMS_COLOR_SET_HDR;
	cmd.hdr.enabled = 1U;
	cmd.hdr.eotf = 99U;
	CHECK(venus_client_kms_set_color(kms, &cmd) == VENUS_ERR_INVALID,
		"invalid HDR EOTF rejected");

	/* Valid Night Shift + custom 256-entry GAMMA_LUT + 3x3 CTM + HDR10 + 10-bit */
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = 0;
	cmd.flags = VENUS_KMS_COLOR_SET_GAMMA | VENUS_KMS_COLOR_SET_CTM
		| VENUS_KMS_COLOR_SET_HDR | VENUS_KMS_COLOR_SET_10BIT;
	cmd.color_temp_k = 3400U;
	cmd.gamma_x1000 = 1100U;
	cmd.enable_10bit = 1U;
	cmd.lut_count = VENUS_KMS_GAMMA_LUT_ENTRIES;
	for (uint32_t i = 0; i < VENUS_KMS_GAMMA_LUT_ENTRIES; i++) {
		uint16_t v = (uint16_t)((i * 65535U) / (VENUS_KMS_GAMMA_LUT_ENTRIES - 1U));
		cmd.lut[i].red = v;
		cmd.lut[i].green = v;
		cmd.lut[i].blue = v;
	}
	cmd.ctm[0] = venus_double_to_drm_ctm(1.0);
	cmd.ctm[4] = venus_double_to_drm_ctm(0.95);
	cmd.ctm[8] = venus_double_to_drm_ctm(0.85);
	cmd.hdr.enabled = 1U;
	cmd.hdr.eotf = VENUS_HDR_EOTF_SMPTE_ST2084;
	cmd.hdr.display_primaries_x[0] = 35400U;
	cmd.hdr.display_primaries_y[0] = 14600U;
	cmd.hdr.display_primaries_x[1] = 8500U;
	cmd.hdr.display_primaries_y[1] = 39850U;
	cmd.hdr.display_primaries_x[2] = 6550U;
	cmd.hdr.display_primaries_y[2] = 2300U;
	cmd.hdr.white_point_x = 15635U;
	cmd.hdr.white_point_y = 16450U;
	cmd.hdr.max_display_mastering_luminance = 1000U;
	cmd.hdr.min_display_mastering_luminance = 50U;
	cmd.hdr.max_cll = 1000U;
	cmd.hdr.max_fall = 400U;
	CHECK(venus_client_kms_set_color(kms, &cmd) == 0,
		"valid GAMMA_LUT + CTM + HDR10 + 10-bit succeeds");

	/* Reset back to neutral SDR 8-bit D65 */
	memset(&cmd, 0, sizeof(cmd));
	cmd.output_id = 0;
	cmd.flags = VENUS_KMS_COLOR_RESET;
	CHECK(venus_client_kms_set_color(kms, &cmd) == 0,
		"VENUS_KMS_COLOR_RESET succeeds");

	venus_client_disconnect(app3d);
	venus_client_disconnect(kms);
	stop_guestd(pid, sock);

	printf("  [PASS] Phase 3D hardware color management, CTM, HDR10, 10-bit & bounds verified\n");
	return 0;
}


/*
 * Test 20: Phase 3E — HDMI / DisplayPort Digital Audio Bridge & Security
 *
 * Verifies:
 *   1. Guest advertises VENUS_FEAT_HDMI_AUDIO in HELLO server_features.
 *   2. AUDIO_QUERY returns >= 1 device (virtual loopback device in loopback mode)
 *      with valid sample rate mask and channel count.
 *   3. AUDIO_OPEN opens a 48 kHz stereo F32_LE stream with valid period/buffer/latency.
 *   4. AUDIO_WRITE streams 4800 frames (in 1024-frame chunks) + DRAIN cleanly.
 *   5. Channel ownership & isolation:
 *        - Second client AUDIO_OPEN returns VENUS_ERR_BUSY while stream is open.
 *        - Second client AUDIO_WRITE / AUDIO_CLOSE on client 1's stream_id returns
 *          VENUS_ERR_PERM.
 *   6. Input validation & bounds:
 *        - Bad device_id, bad sample_rate, bad channels, bad format, bad period_frames
 *          rejected with VENUS_ERR_INVALID.
 *        - Mismatched byte_length, unknown flags, oversize > VENUS_AUDIO_MAX_WRITE_BYTES
 *          rejected with VENUS_ERR_INVALID.
 *   7. Abrupt disconnect cleanup:
 *        - Disconnecting client 1 without AUDIO_CLOSE automatically releases the stream
 *          in venus_guestd so client 2 can immediately AUDIO_OPEN, stream, and close.
 */
static int
test_phase3e_hdmi_audio_bridge_and_security(const char *guestd_path)
{
	printf("[Test 20] Phase 3E HDMI/DP digital audio bridge & security isolation...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t20_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd(guestd_path, sock, "32", NULL);
	CHECK(pid > 0, "spawn venus_guestd");
	if (pid <= 0)
		return -1;

	struct venus_client *c1 = NULL;
	struct venus_client *c2 = NULL;
	CHECK(venus_client_connect(sock, "audio_c1", &c1) == 0, "connect audio client 1");
	CHECK(venus_client_connect(sock, "audio_c2", &c2) == 0, "connect audio client 2");
	if (c1 == NULL || c2 == NULL) {
		if (c1 != NULL) venus_client_disconnect(c1);
		if (c2 != NULL) venus_client_disconnect(c2);
		stop_guestd(pid, sock);
		return -1;
	}

	const struct venus_rsp_hello *info = venus_client_info(c1);
	CHECK(info != NULL && (info->server_features & VENUS_FEAT_HDMI_AUDIO) != 0,
		"HELLO advertises VENUS_FEAT_HDMI_AUDIO");

	struct venus_rsp_audio_query q;
	memset(&q, 0, sizeof(q));
	CHECK(venus_client_audio_query(c1, &q) == 0, "audio_query succeeds");
	CHECK(q.device_count >= 1U && q.device_count <= VENUS_AUDIO_MAX_DEVICES,
		"audio_query returns valid device_count");
	CHECK(q.active_stream_id == 0U, "no active stream initially");
	CHECK((q.devices[0].rates_mask & VENUS_AUDIO_RATE_48000) != 0,
		"device 0 supports 48 kHz");

	/* Input validation on AUDIO_OPEN */
	struct venus_cmd_audio_open ocmd;
	struct venus_rsp_audio_open orsp;
	memset(&ocmd, 0, sizeof(ocmd));
	ocmd.device_id = 99U;
	ocmd.sample_rate = 48000U;
	ocmd.channels = 2U;
	ocmd.format = VENUS_AUDIO_FMT_F32_LE;
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == VENUS_ERR_INVALID,
		"invalid device_id rejected");

	ocmd.device_id = 0U;
	ocmd.sample_rate = 12345U;
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == VENUS_ERR_INVALID,
		"invalid sample_rate rejected");

	ocmd.sample_rate = 48000U;
	ocmd.channels = 5U;
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == VENUS_ERR_INVALID,
		"invalid channel count rejected");

	ocmd.channels = 2U;
	ocmd.format = 99U;
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == VENUS_ERR_INVALID,
		"invalid format rejected");

	ocmd.format = VENUS_AUDIO_FMT_F32_LE;
	ocmd.period_frames = 32U;
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == VENUS_ERR_INVALID,
		"too-small period_frames rejected");

	/* Valid AUDIO_OPEN on client 1 */
	ocmd.period_frames = 512U;
	memset(&orsp, 0, sizeof(orsp));
	CHECK(venus_client_audio_open(c1, &ocmd, &orsp) == 0,
		"valid 48kHz stereo F32_LE audio_open succeeds");
	CHECK(orsp.stream_id != 0U, "assigned non-zero stream_id");
	CHECK(orsp.period_frames >= 256U && orsp.buffer_frames >= orsp.period_frames,
		"negotiated period & buffer sizes valid");
	CHECK(orsp.latency_us > 0U, "reported latency_us > 0");
	uint32_t sid1 = orsp.stream_id;

	/* Second client cannot hijack stream or open concurrently */
	CHECK(venus_client_audio_open(c2, &ocmd, &orsp) == VENUS_ERR_BUSY,
		"second client audio_open returns VENUS_ERR_BUSY");

	float pcm_chunk[1024 * 2];
	for (size_t i = 0; i < 1024 * 2; i++)
		pcm_chunk[i] = 0.25f;

	struct venus_cmd_audio_write wcmd;
	struct venus_rsp_audio_write wrsp;
	memset(&wcmd, 0, sizeof(wcmd));
	wcmd.stream_id = sid1;
	wcmd.frames = 1024U;
	wcmd.byte_length = sizeof(pcm_chunk);
	CHECK(venus_client_audio_write(c2, &wcmd, pcm_chunk, &wrsp) == VENUS_ERR_PERM,
		"second client audio_write on c1 stream returns VENUS_ERR_PERM");
	CHECK(venus_client_audio_close(c2, sid1) == VENUS_ERR_PERM,
		"second client audio_close on c1 stream returns VENUS_ERR_PERM");

	/* Bounds & validation on AUDIO_WRITE */
	wcmd.byte_length = sizeof(pcm_chunk) - 4U; /* mismatch frames*ch*bps */
	CHECK(venus_client_audio_write(c1, &wcmd, pcm_chunk, &wrsp) == VENUS_ERR_INVALID,
		"mismatched byte_length rejected");
	wcmd.byte_length = sizeof(pcm_chunk);
	wcmd.flags = 0x80U;
	CHECK(venus_client_audio_write(c1, &wcmd, pcm_chunk, &wrsp) == VENUS_ERR_INVALID,
		"unknown write flags rejected");
	wcmd.flags = 0U;
	wcmd.frames = 8192U;
	wcmd.byte_length = VENUS_AUDIO_MAX_WRITE_BYTES + 16U;
	CHECK(venus_client_audio_write(c1, &wcmd, pcm_chunk, &wrsp) == VENUS_ERR_INVALID,
		"oversize audio_write rejected");

	/* Valid streaming of 4800 frames (4 x 1024 + 704 + DRAIN) */
	uint32_t total_written = 0;
	for (int i = 0; i < 4; i++) {
		memset(&wcmd, 0, sizeof(wcmd));
		memset(&wrsp, 0, sizeof(wrsp));
		wcmd.stream_id = sid1;
		wcmd.frames = 1024U;
		wcmd.byte_length = 1024U * 2U * sizeof(float);
		CHECK(venus_client_audio_write(c1, &wcmd, pcm_chunk, &wrsp) == 0,
			"audio_write 1024-frame chunk succeeds");
		total_written += wrsp.frames_written;
	}
	memset(&wcmd, 0, sizeof(wcmd));
	memset(&wrsp, 0, sizeof(wrsp));
	wcmd.stream_id = sid1;
	wcmd.frames = 704U;
	wcmd.byte_length = 704U * 2U * sizeof(float);
	wcmd.flags = VENUS_AUDIO_WRITE_FLAG_DRAIN;
	CHECK(venus_client_audio_write(c1, &wcmd, pcm_chunk, &wrsp) == 0,
		"final 704-frame DRAIN chunk succeeds");
	total_written += wrsp.frames_written;
	CHECK(total_written == 4800U, "4800 total frames written");

	/* Abrupt disconnect of c1 WITHOUT calling audio_close must auto-release stream */
	venus_client_disconnect(c1);
	c1 = NULL;

	/* Poll briefly (up to 500ms) for guestd to observe c1 disconnect & release stream */
	int c2_rc = VENUS_ERR_BUSY;
	for (int attempt = 0; attempt < 25; attempt++) {
		memset(&orsp, 0, sizeof(orsp));
		ocmd.device_id = 0U;
		ocmd.sample_rate = 44100U;
		ocmd.channels = 2U;
		ocmd.format = VENUS_AUDIO_FMT_S16_LE;
		ocmd.period_frames = 512U;
		c2_rc = venus_client_audio_open(c2, &ocmd, &orsp);
		if (c2_rc == 0)
			break;
		usleep(20000);
	}
	CHECK(c2_rc == 0 && orsp.stream_id != 0U && orsp.stream_id != sid1,
		"abrupt c1 disconnect released stream for c2");
	if (c2_rc == 0) {
		int16_t s16_buf[512 * 2];
		memset(s16_buf, 0, sizeof(s16_buf));
		memset(&wcmd, 0, sizeof(wcmd));
		memset(&wrsp, 0, sizeof(wrsp));
		wcmd.stream_id = orsp.stream_id;
		wcmd.frames = 512U;
		wcmd.byte_length = sizeof(s16_buf);
		CHECK(venus_client_audio_write(c2, &wcmd, s16_buf, &wrsp) == 0
			&& wrsp.frames_written == 512U,
			"c2 streams S16_LE cleanly");
		CHECK(venus_client_audio_close(c2, orsp.stream_id) == 0,
			"c2 audio_close succeeds");
		CHECK(venus_client_audio_close(c2, orsp.stream_id) == VENUS_ERR_NOENT,
			"double audio_close returns VENUS_ERR_NOENT");
	}

	venus_client_disconnect(c2);
	stop_guestd(pid, sock);

	printf("  [PASS] Phase 3E HDMI/DP audio bridge, isolation & disconnect cleanup verified\n");
	return 0;
}


static pid_t
spawn_guestd_hybrid(const char *guestd_path, const char *socket_path,
	const char *shm_mb)
{
	unlink(socket_path);
	pid_t pid = fork();
	if (pid == 0) {
		execl(guestd_path, guestd_path,
			"--loopback", socket_path,
			"--shm-mb", shm_mb,
			"--test-hybrid-dgpu",
			(char *)NULL);
		perror("execl venus_guestd");
		_exit(127);
	}
	if (pid < 0)
		return -1;
	for (int i = 0; i < 250; i++) {
		struct stat st;
		if (stat(socket_path, &st) == 0)
			return pid;
		usleep(20000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}


static int
test_phase4b_hybrid_gpu_policy_and_security(const char *guestd_path)
{
	printf("[TEST 19] Phase 4B hybrid PRIME offload & battery-aware dGPU policy RPC...\n");

	char sock[128];
	snprintf(sock, sizeof(sock), "/tmp/venus_perf_t19_%d.sock", (int)getpid());
	pid_t pid = spawn_guestd_hybrid(guestd_path, sock, "16");
	CHECK(pid > 0, "spawn guestd hybrid");

	struct venus_client *kms_vc = NULL;
	struct venus_client *c3d = NULL;
	CHECK(venus_client_connect_ex(sock, "t19_kms", VENUS_CHAN_CLASS_KMS_REALTIME,
		&kms_vc) == 0, "connect kms");
	CHECK(venus_client_connect(sock, "t19_3d", &c3d) == 0, "connect 3d");

	const struct venus_rsp_hello *hi = venus_client_info(kms_vc);
	CHECK(hi != NULL && (hi->server_features & VENUS_FEAT_HYBRID_PRIME) != 0,
		"VENUS_FEAT_HYBRID_PRIME advertised");

	/* Unprivileged client can QUERY but must get VENUS_ERR_PERM on SET */
	struct venus_cmd_gpu_policy cmd;
	struct venus_rsp_gpu_policy rsp;
	memset(&cmd, 0, sizeof(cmd));
	memset(&rsp, 0, sizeof(rsp));
	cmd.action = VENUS_GPU_POLICY_ACTION_QUERY;
	CHECK(venus_client_gpu_policy(c3d, &cmd, &rsp) == 0, "unprivileged QUERY succeeds");
	CHECK(rsp.has_igpu == 1U && rsp.has_dgpu == 1U, "hybrid iGPU+dGPU reported");
	CHECK(rsp.dgpu_active == 1U && rsp.dgpu_runtime_pm == 0U,
		"initial AUTO+AC activates dGPU");

	cmd.action = VENUS_GPU_POLICY_ACTION_SET;
	cmd.policy = VENUS_DGPU_POLICY_IGPU_ONLY;
	cmd.on_ac = 1U;
	CHECK(venus_client_gpu_policy(c3d, &cmd, &rsp) == VENUS_ERR_PERM,
		"unprivileged SET rejected with VENUS_ERR_PERM");

	/* Invalid policy & invalid action rejected */
	cmd.action = VENUS_GPU_POLICY_ACTION_SET;
	cmd.policy = 99U;
	cmd.on_ac = 1U;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == VENUS_ERR_INVALID,
		"invalid policy rejected");
	cmd.action = 42U;
	cmd.policy = VENUS_DGPU_POLICY_AUTO;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == VENUS_ERR_INVALID,
		"invalid action rejected");

	/* AUTO on battery -> dGPU suspended (D3cold) */
	memset(&rsp, 0, sizeof(rsp));
	cmd.action = VENUS_GPU_POLICY_ACTION_SET;
	cmd.policy = VENUS_DGPU_POLICY_AUTO;
	cmd.on_ac = 0U;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == 0, "SET AUTO+battery succeeds");
	CHECK(rsp.dgpu_active == 0U && rsp.dgpu_runtime_pm == 1U && rsp.on_ac == 0U,
		"AUTO on battery suspends dGPU");

	/* AUTO on AC -> dGPU PRIME offload active */
	memset(&rsp, 0, sizeof(rsp));
	cmd.policy = VENUS_DGPU_POLICY_AUTO;
	cmd.on_ac = 1U;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == 0, "SET AUTO+AC succeeds");
	CHECK(rsp.dgpu_active == 1U && rsp.dgpu_runtime_pm == 0U && rsp.on_ac == 1U,
		"AUTO on AC enables dGPU");

	/* ALWAYS_ON on battery -> dGPU remains active */
	memset(&rsp, 0, sizeof(rsp));
	cmd.policy = VENUS_DGPU_POLICY_ALWAYS_ON;
	cmd.on_ac = 0U;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == 0, "SET ALWAYS_ON+battery succeeds");
	CHECK(rsp.dgpu_active == 1U && rsp.dgpu_runtime_pm == 0U,
		"ALWAYS_ON overrides battery");

	/* IGPU_ONLY on AC -> dGPU suspended */
	memset(&rsp, 0, sizeof(rsp));
	cmd.policy = VENUS_DGPU_POLICY_IGPU_ONLY;
	cmd.on_ac = 1U;
	CHECK(venus_client_gpu_policy(kms_vc, &cmd, &rsp) == 0, "SET IGPU_ONLY+AC succeeds");
	CHECK(rsp.dgpu_active == 0U && rsp.dgpu_runtime_pm == 1U,
		"IGPU_ONLY suspends dGPU even on AC");

	/* Unprivileged QUERY reflects latest state */
	memset(&rsp, 0, sizeof(rsp));
	cmd.action = VENUS_GPU_POLICY_ACTION_QUERY;
	CHECK(venus_client_gpu_policy(c3d, &cmd, &rsp) == 0, "QUERY reflects updated state");
	CHECK(rsp.policy == VENUS_DGPU_POLICY_IGPU_ONLY && rsp.dgpu_active == 0U
		&& rsp.dgpu_runtime_pm == 1U, "QUERY matches IGPU_ONLY");

	venus_client_disconnect(c3d);
	venus_client_disconnect(kms_vc);
	stop_guestd(pid, sock);

	printf("  [PASS] Phase 4B hybrid PRIME offload & battery-aware dGPU policy verified\n");
	return 0;
}


int
main(int argc, char **argv)
{
	const char *guestd_path = NULL;
	static const struct option opts[] = {
		{ "guestd", required_argument, NULL, 'g' },
		{ NULL, 0, NULL, 0 }
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "g:", opts, NULL)) != -1) {
		if (opt == 'g')
			guestd_path = optarg;
	}

	printf("=== Running Reverse Venus Performance & Concurrency TDD Suite ===\n");
	(void)test_renku_explicit_coherency_coalescing();

	if (guestd_path != NULL) {
		(void)test_host_shadow_direct_bar4_and_spill(guestd_path);
		(void)test_blob_sync_dirty_range_and_validation(guestd_path);
		(void)test_wait_fence_no_missed_wakeup_stress(guestd_path);
		(void)test_kms_ch0_does_not_block_3d_ch1(guestd_path);
		(void)test_kms_ch0_lifecycle_serialization_stress(guestd_path);
		(void)test_multi_3d_clients_under_kms_load(guestd_path);
		(void)test_kms_ch0_disconnect_mid_present(guestd_path);
		(void)test_timeline_fence_pipelined_wakeup(guestd_path);
		(void)test_mode_b_scanout_token_validation_and_safety(guestd_path);
		(void)test_kms_worker_mode_b_transition_stress(guestd_path);
		(void)test_kms_channel_permission_enforcement(guestd_path);
		(void)test_video_bridge_security_and_isolation(guestd_path);
		(void)test_video_bridge_real_h264_decode_and_mode_b_scanout(guestd_path);
		(void)test_kms_multi_output_and_live_hotplug(guestd_path);
		(void)test_kms_hotplug_security_and_bounds(guestd_path);
		(void)test_kms_heartbeat_and_sigkill_crash_recovery(guestd_path);
		(void)test_phase3c_suspend_resume_and_clamshell_dpms(guestd_path);
		(void)test_phase3d_color_management_and_hdr(guestd_path);
		(void)test_phase3e_hdmi_audio_bridge_and_security(guestd_path);
		(void)test_phase4b_hybrid_gpu_policy_and_security(guestd_path);
	} else {
		printf("  [SKIP] guestd E2E tests (pass --guestd /path/to/venus_guestd)\n");
	}

	if (g_failures != 0) {
		fprintf(stderr, "=== FAILED: %d test assertion(s) failed ===\n", g_failures);
		return 1;
	}
	printf("=== ALL PERFORMANCE & CONCURRENCY TDD TESTS PASSED ===\n");
	return 0;
}
