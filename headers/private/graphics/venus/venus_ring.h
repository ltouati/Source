/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _RENKU_VENUS_RING_H_
#define _RENKU_VENUS_RING_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
#include <atomic>
#define VENUS_ATOMIC(T) std::atomic<T>
#define venus_atomic_load_acq(p) \
	(p)->load(std::memory_order_acquire)
#define venus_atomic_load_rlx(p) \
	(p)->load(std::memory_order_relaxed)
#define venus_atomic_store_rel(p, v) \
	(p)->store((v), std::memory_order_release)
#define venus_atomic_store_rlx(p, v) \
	(p)->store((v), std::memory_order_relaxed)
#define venus_atomic_store_seq(p, v) \
	(p)->store((v), std::memory_order_seq_cst)
#define venus_atomic_fetch_add_rlx(p, v) \
	(p)->fetch_add((v), std::memory_order_relaxed)
#define venus_atomic_fetch_or_acq_rel(p, v) \
	(p)->fetch_or((v), std::memory_order_acq_rel)
#define venus_atomic_exchange_acq_rel(p, v) \
	(p)->exchange((v), std::memory_order_acq_rel)
#define venus_atomic_cas_acq(p, exp_ptr, des) \
	(p)->compare_exchange_weak(*(exp_ptr), (des), \
		std::memory_order_acquire, std::memory_order_relaxed)
#define venus_atomic_fence_seq() \
	std::atomic_thread_fence(std::memory_order_seq_cst)
#else
#include <stdatomic.h>
#define VENUS_ATOMIC(T) _Atomic T
#define venus_atomic_load_acq(p) \
	atomic_load_explicit((p), memory_order_acquire)
#define venus_atomic_load_rlx(p) \
	atomic_load_explicit((p), memory_order_relaxed)
#define venus_atomic_store_rel(p, v) \
	atomic_store_explicit((p), (v), memory_order_release)
#define venus_atomic_store_rlx(p, v) \
	atomic_store_explicit((p), (v), memory_order_relaxed)
#define venus_atomic_store_seq(p, v) \
	atomic_store_explicit((p), (v), memory_order_seq_cst)
#define venus_atomic_fetch_add_rlx(p, v) \
	atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#define venus_atomic_fetch_or_acq_rel(p, v) \
	atomic_fetch_or_explicit((p), (v), memory_order_acq_rel)
#define venus_atomic_exchange_acq_rel(p, v) \
	atomic_exchange_explicit((p), (v), memory_order_acq_rel)
#define venus_atomic_cas_acq(p, exp_ptr, des) \
	atomic_compare_exchange_weak_explicit((p), (exp_ptr), (des), \
		memory_order_acquire, memory_order_relaxed)
#define venus_atomic_fence_seq() \
	atomic_thread_fence(memory_order_seq_cst)
#endif

#include "venus_kdl_scanout.h"
#include "venus_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_CACHELINE_SIZE	64U
#define VENUS_PAGE_SIZE		4096U

/* -------------------------------------------------------------------------- */
/* Multi-Client Channel Directory (embedded in Channel 0 / BAR2 header page)  */
/* -------------------------------------------------------------------------- */

struct venus_channel_slot {
	VENUS_ATOMIC(uint32_t) host_state;	/* VENUS_CHAN_STATE_* (broker writes) */
	VENUS_ATOMIC(uint32_t) guest_state;	/* VENUS_CHAN_GUEST_* (guestd writes) */
	VENUS_ATOMIC(uint32_t) generation;	/* Incremented on each attach */
	VENUS_ATOMIC(uint32_t) guest_gen;	/* Generation observed/detached by guest */
	uint32_t channel_id;			/* 0..VENUS_MAX_CHANNELS-1 */
	uint32_t flags;				/* VENUS_CHAN_FLAG_* (broker only) */
	uint64_t bar4_offset;			/* Byte offset inside BAR4 (0 for ch 0) */
	uint64_t shm_size;			/* Channel private SHM size */
	uint64_t shm_gpa;			/* Guest physical address */
	uint32_t peer_pid;			/* Authenticated host PID */
	uint32_t peer_uid;			/* Authenticated host UID */
	uint8_t _pad[8];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_channel_slot) == VENUS_CACHELINE_SIZE,
	"venus_channel_slot must be 64 bytes");

struct venus_channel_dir {
	/* 64-byte directory header */
	uint32_t magic;				/* VENUS_CHAN_DIR_MAGIC */
	uint32_t version;			/* 1 */
	uint32_t max_channels;			/* VENUS_MAX_CHANNELS */
	VENUS_ATOMIC(uint32_t) active_mask;	/* Bitmask of host-active channels */
	VENUS_ATOMIC(uint32_t) g2h_notify_mask;	/* Bitmask of channels with G2H wakeups */
	uint8_t _pad[VENUS_CACHELINE_SIZE - 20];

	/* 16 * 64 = 1024 bytes of per-channel descriptors */
	struct venus_channel_slot slots[VENUS_MAX_CHANNELS];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_channel_dir)
	== VENUS_CACHELINE_SIZE + (VENUS_MAX_CHANNELS * VENUS_CACHELINE_SIZE),
	"venus_channel_dir size mismatch");

/* Cacheline 25 (64 bytes): Live linear scanout aperture for On-Screen KDL */
struct venus_kdl_scanout_info {
	VENUS_ATOMIC(uint32_t) seq;	/* Seqlock: odd = updating, even = stable */
	VENUS_ATOMIC(uint32_t) valid;	/* 1 = active linear scanout, 0 = none */
	VENUS_ATOMIC(uint32_t) bar_index; /* Primary GPU PCI BAR index (0..5) */
	VENUS_ATOMIC(uint32_t) width;	/* Scanout width in pixels */
	VENUS_ATOMIC(uint32_t) height;	/* Scanout height in pixels */
	VENUS_ATOMIC(uint32_t) stride;	/* Row stride in bytes */
	VENUS_ATOMIC(uint32_t) depth;	/* 16, 24, 30, or 32 */
	VENUS_ATOMIC(uint32_t) flags;	/* Reserved (0) */
	VENUS_ATOMIC(uint64_t) bar_offset; /* Page-aligned byte offset in PCI BAR */
	uint8_t _pad[24];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kdl_scanout_info) == VENUS_CACHELINE_SIZE,
	"venus_kdl_scanout_info must be exactly one cacheline (64 bytes)");

/* -------------------------------------------------------------------------- */
/* Shared-Memory Control Page (4096 bytes at BAR2 / slot offset 0)            */
/* -------------------------------------------------------------------------- */

struct venus_shm_header {
	/* Cacheline 0: static layout metadata */
	uint32_t magic;			/* VENUS_SHM_MAGIC */
	uint32_t version;		/* VENUS_PROTOCOL_VERSION */
	uint64_t shm_size;		/* Total BAR2 shared memory size */
	uint32_t h2g_offset;		/* Byte offset of H2G ring buffer */
	uint32_t h2g_size;		/* Power-of-two capacity in bytes */
	uint32_t g2h_offset;		/* Byte offset of G2H ring buffer */
	uint32_t g2h_size;		/* Power-of-two capacity in bytes */
	uint64_t arena_offset;		/* Page-aligned data arena offset */
	uint64_t arena_size;		/* Data arena byte length */
	uint32_t features;		/* VENUS_FEAT_* */
	uint32_t epoch;			/* Incremented on reset */
	uint8_t _pad0[8];

	/* Cacheline 1: H2G producer state (written by host) */
	VENUS_ATOMIC(uint32_t) h2g_head;
	VENUS_ATOMIC(uint32_t) host_status;
	uint8_t _pad1[VENUS_CACHELINE_SIZE - 8];

	/* Cacheline 2: H2G consumer state (written by guest) */
	VENUS_ATOMIC(uint32_t) h2g_tail;
	VENUS_ATOMIC(uint32_t) guest_waiting;
	VENUS_ATOMIC(uint32_t) guest_status;
	uint8_t _pad2[VENUS_CACHELINE_SIZE - 12];

	/* Cacheline 3: G2H producer state (written by guest) */
	VENUS_ATOMIC(uint32_t) g2h_head;
	uint8_t _pad3[VENUS_CACHELINE_SIZE - 4];

	/* Cacheline 4: G2H consumer state (written by host) */
	VENUS_ATOMIC(uint32_t) g2h_tail;
	VENUS_ATOMIC(uint32_t) host_waiting;
	uint8_t _pad4[VENUS_CACHELINE_SIZE - 8];

	/* Cacheline 5: fast-path fence & telemetry counters */
	VENUS_ATOMIC(uint64_t) completed_fence;
	VENUS_ATOMIC(uint64_t) h2g_doorbells;
	VENUS_ATOMIC(uint64_t) g2h_doorbells;
	VENUS_ATOMIC(uint64_t) h2g_messages;
	VENUS_ATOMIC(uint64_t) g2h_messages;
	uint8_t _pad5[VENUS_CACHELINE_SIZE - 40];

	/* Cacheline 6: multi-client host coordination (legacy fallback + IDs) */
	VENUS_ATOMIC(uint32_t) host_ring_lock;
	VENUS_ATOMIC(uint32_t) client_slot_mask;
	VENUS_ATOMIC(uint32_t) next_ctx_id;
	VENUS_ATOMIC(uint32_t) next_resource_id;
	VENUS_ATOMIC(uint64_t) next_request_id;
	uint8_t _pad6[VENUS_CACHELINE_SIZE - 24];

	/* Cachelines 7..23 (1088 bytes): Multi-Client Channel Directory (BAR2 only) */
	struct venus_channel_dir channel_dir;

	/* Cacheline 24: KMS hotplug generation & guest watchdog heartbeat (ch0) */
	VENUS_ATOMIC(uint64_t) kms_hotplug_seq;
	VENUS_ATOMIC(uint64_t) guest_heartbeat;
	uint8_t _pad_kms[VENUS_CACHELINE_SIZE - 16];

	/* Cacheline 25: Live linear scanout aperture for On-Screen KDL (ch0) */
	struct venus_kdl_scanout_info kdl_scanout;

	uint8_t _reserved[VENUS_SHM_HEADER_SIZE - (9 * VENUS_CACHELINE_SIZE)
		- sizeof(struct venus_channel_dir)];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_shm_header) == VENUS_SHM_HEADER_SIZE,
	"venus_shm_header must be exactly 4096 bytes");


/* Seqlock publish (guest writer) for live linear KDL scanout descriptor */
static inline void
venus_kdl_scanout_publish(struct venus_kdl_scanout_info *info,
	const struct venus_kdl_scanout_snapshot *snap)
{
	if (info == NULL || snap == NULL)
		return;
	uint32_t s = venus_atomic_load_rlx(&info->seq);
	if ((s & 1U) != 0)
		s++;
	venus_atomic_store_rel(&info->seq, s + 1U);
	venus_atomic_fence_seq();
	venus_atomic_store_rlx(&info->valid, snap->valid);
	venus_atomic_store_rlx(&info->bar_index, snap->bar_index);
	venus_atomic_store_rlx(&info->width, snap->width);
	venus_atomic_store_rlx(&info->height, snap->height);
	venus_atomic_store_rlx(&info->stride, snap->stride);
	venus_atomic_store_rlx(&info->depth, snap->depth);
	venus_atomic_store_rlx(&info->flags, 0U);
	venus_atomic_store_rlx(&info->bar_offset, snap->bar_offset);
	venus_atomic_store_rel(&info->seq, s + 2U);
}


/* Seqlock read (host reader) for live linear KDL scanout descriptor */
static inline bool
venus_kdl_scanout_read(const struct venus_kdl_scanout_info *info,
	struct venus_kdl_scanout_snapshot *out, uint32_t *out_seq)
{
	if (info == NULL || out == NULL)
		return false;
	for (uint32_t attempt = 0; attempt < 16U; attempt++) {
		uint32_t s1 = venus_atomic_load_acq(&info->seq);
		if ((s1 & 1U) != 0) {
#if defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#endif
			continue;
		}
		struct venus_kdl_scanout_snapshot tmp;
		tmp.valid = venus_atomic_load_rlx(&info->valid);
		tmp.bar_index = venus_atomic_load_rlx(&info->bar_index);
		tmp.width = venus_atomic_load_rlx(&info->width);
		tmp.height = venus_atomic_load_rlx(&info->height);
		tmp.stride = venus_atomic_load_rlx(&info->stride);
		tmp.depth = venus_atomic_load_rlx(&info->depth);
		tmp.bar_offset = venus_atomic_load_rlx(&info->bar_offset);
		venus_atomic_fence_seq();
		uint32_t s2 = venus_atomic_load_acq(&info->seq);
		if (s1 == s2) {
			*out = tmp;
			if (out_seq != NULL)
				*out_seq = s1;
			return true;
		}
	}
	return false;
}

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static inline bool
venus_is_power_of_two(uint32_t x)
{
	return x != 0 && (x & (x - 1U)) == 0;
}

static inline uint32_t
venus_align8(uint32_t n)
{
	return (n + 7U) & ~7U;
}

static inline uint64_t
venus_align_page(uint64_t n)
{
	return (n + (VENUS_PAGE_SIZE - 1ULL)) & ~((uint64_t)VENUS_PAGE_SIZE - 1ULL);
}

static inline int
venus_from_errno(int err)
{
	if (err == 0)
		return VENUS_OK;
	if (err == ENOMEM)
		return VENUS_ERR_NOMEM;
	if (err == EINVAL)
		return VENUS_ERR_INVALID;
	if (err == EAGAIN)
		return VENUS_ERR_AGAIN;
	if (err == EACCES)
		return VENUS_ERR_ACCES;
	if (err == EPERM)
		return VENUS_ERR_PERM;
	if (err == ENOENT)
		return VENUS_ERR_NOENT;
	if (err == EBUSY)
		return VENUS_ERR_BUSY;
	if (err == EPIPE)
		return VENUS_ERR_PIPE;
	if (err == ENOSPC)
		return VENUS_ERR_NOSPC;
	if (err == ETIMEDOUT)
		return VENUS_ERR_TIMEDOUT;
	if (err == ENAMETOOLONG)
		return VENUS_ERR_NAMETOOLONG;
	if (err == ENOSYS)
		return VENUS_ERR_NOSYS;
	return VENUS_ERR_IO;
}

static inline uint32_t
venus_crc32(const void *data, size_t len)
{
	static const uint32_t kCrcTable[256] = {
		0x00000000U, 0x77073096U, 0xEE0E612CU, 0x990951BAU,
		0x076DC419U, 0x706AF48FU, 0xE963A535U, 0x9E6495A3U,
		0x0EDB8832U, 0x79DCB8A4U, 0xE0D5E91EU, 0x97D2D988U,
		0x09B64C2BU, 0x7EB17CBDU, 0xE7B82D07U, 0x90BF1D91U,
		0x1DB71064U, 0x6AB020F2U, 0xF3B97148U, 0x84BE41DEU,
		0x1ADAD47DU, 0x6DDDE4EBU, 0xF4D4B551U, 0x83D385C7U,
		0x136C9856U, 0x646BA8C0U, 0xFD62F97AU, 0x8A65C9ECU,
		0x14015C4FU, 0x63066CD9U, 0xFA0F3D63U, 0x8D080DF5U,
		0x3B6E20C8U, 0x4C69105EU, 0xD56041E4U, 0xA2677172U,
		0x3C03E4D1U, 0x4B04D447U, 0xD20D85FDU, 0xA50AB56BU,
		0x35B5A8FAU, 0x42B2986CU, 0xDBBBC9D6U, 0xACBCF940U,
		0x32D86CE3U, 0x45DF5C75U, 0xDCD60DCFU, 0xABD13D59U,
		0x26D930ACU, 0x51DE003AU, 0xC8D75180U, 0xBFD06116U,
		0x21B4F4B5U, 0x56B3C423U, 0xCFBA9599U, 0xB8BDA50FU,
		0x2802B89EU, 0x5F058808U, 0xC60CD9B2U, 0xB10BE924U,
		0x2F6F7C87U, 0x58684C11U, 0xC1611DABU, 0xB6662D3DU,
		0x76DC4190U, 0x01DB7106U, 0x98D220BCU, 0xEFD5102AU,
		0x71B18589U, 0x06B6B51FU, 0x9FBFE4A5U, 0xE8B8D433U,
		0x7807C9A2U, 0x0F00F934U, 0x9609A88EU, 0xE10E9818U,
		0x7F6A0DBBU, 0x086D3D2DU, 0x91646C97U, 0xE6635C01U,
		0x6B6B51F4U, 0x1C6C6162U, 0x856530D8U, 0xF262004EU,
		0x6C0695EDU, 0x1B01A57BU, 0x8208F4C1U, 0xF50FC457U,
		0x65B0D9C6U, 0x12B7E950U, 0x8BBEB8EAU, 0xFCB9887CU,
		0x62DD1DDFU, 0x15DA2D49U, 0x8CD37CF3U, 0xFBD44C65U,
		0x4DB26158U, 0x3AB551CEU, 0xA3BC0074U, 0xD4BB30E2U,
		0x4ADFA541U, 0x3DD895D7U, 0xA4D1C46DU, 0xD3D6F4FBU,
		0x4369E96AU, 0x346ED9FCU, 0xAD678846U, 0xDA60B8D0U,
		0x44042D73U, 0x33031DE5U, 0xAA0A4C5FU, 0xDD0D7CC9U,
		0x5005713CU, 0x270241AAU, 0xBE0B1010U, 0xC90C2086U,
		0x5768B525U, 0x206F85B3U, 0xB966D409U, 0xCE61E49FU,
		0x5EDEF90EU, 0x29D9C998U, 0xB0D09822U, 0xC7D7A8B4U,
		0x59B33D17U, 0x2EB40D81U, 0xB7BD5C3BU, 0xC0BA6CADU,
		0xEDB88320U, 0x9ABFB3B6U, 0x03B6E20CU, 0x74B1D29AU,
		0xEAD54739U, 0x9DD277AFU, 0x04DB2615U, 0x73DC1683U,
		0xE3630B12U, 0x94643B84U, 0x0D6D6A3EU, 0x7A6A5AA8U,
		0xE40ECF0BU, 0x9309FF9DU, 0x0A00AE27U, 0x7D079EB1U,
		0xF00F9344U, 0x8708A3D2U, 0x1E01F268U, 0x6906C2FEU,
		0xF762575DU, 0x806567CBU, 0x196C3671U, 0x6E6B06E7U,
		0xFED41B76U, 0x89D32BE0U, 0x10DA7A5AU, 0x67DD4ACCU,
		0xF9B9DF6FU, 0x8EBEEFF9U, 0x17B7BE43U, 0x60B08ED5U,
		0xD6D6A3E8U, 0xA1D1937EU, 0x38D8C2C4U, 0x4FDFF252U,
		0xD1BB67F1U, 0xA6BC5767U, 0x3FB506DDU, 0x48B2364BU,
		0xD80D2BDAU, 0xAF0A1B4CU, 0x36034AF6U, 0x41047A60U,
		0xDF60EFC3U, 0xA867DF55U, 0x316E8EEFU, 0x4669BE79U,
		0xCB61B38CU, 0xBC66831AU, 0x256FD2A0U, 0x5268E236U,
		0xCC0C7795U, 0xBB0B4703U, 0x220216B9U, 0x5505262FU,
		0xC5BA3BBEU, 0xB2BD0B28U, 0x2BB45A92U, 0x5CB36A04U,
		0xC2D7FFA7U, 0xB5D0CF31U, 0x2CD99E8BU, 0x5BDEAE1DU,
		0x9B64C2B0U, 0xEC63F226U, 0x756AA39CU, 0x026D930AU,
		0x9C0906A9U, 0xEB0E363FU, 0x72076785U, 0x05005713U,
		0x95BF4A82U, 0xE2B87A14U, 0x7BB12BAEU, 0x0CB61B38U,
		0x92D28E9BU, 0xE5D5BE0DU, 0x7CDCEFB7U, 0x0BDBDF21U,
		0x86D3D2D4U, 0xF1D4E242U, 0x68DDB3F8U, 0x1FDA836EU,
		0x81BE16CDU, 0xF6B9265BU, 0x6FB077E1U, 0x18B74777U,
		0x88085AE6U, 0xFF0F6A70U, 0x66063BCAU, 0x11010B5CU,
		0x8F659EFFU, 0xF862AE69U, 0x616BFFD3U, 0x166CCF45U,
		0xA00AE278U, 0xD70DD2EEU, 0x4E048354U, 0x3903B3C2U,
		0xA7672661U, 0xD06016F7U, 0x4969474DU, 0x3E6E77DBU,
		0xAED16A4AU, 0xD9D65ADCU, 0x40DF0B66U, 0x37D83BF0U,
		0xA9BCAE53U, 0xDEBB9EC5U, 0x47B2CF7FU, 0x30B5FFE9U,
		0xBDBDF21CU, 0xCABAC28AU, 0x53B39330U, 0x24B4A3A6U,
		0xBAD03605U, 0xCDD70693U, 0x54DE5729U, 0x23D967BFU,
		0xB3667A2EU, 0xC4614AB8U, 0x5D681B02U, 0x2A6F2B94U,
		0xB40BBE37U, 0xC30C8EA1U, 0x5A05DF1BU, 0x2D02EF8DU
	};
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;
	size_t i;

	for (i = 0; i < len; i++)
		crc = (crc >> 8) ^ kCrcTable[(crc ^ p[i]) & 0xFFU];
	return ~crc;
}

/* -------------------------------------------------------------------------- */
/* Shared-Memory Header Initialization & Validation                           */
/* -------------------------------------------------------------------------- */

static inline int
venus_shm_init(void *shm_base, uint64_t shm_size, uint32_t ring_size)
{
	struct venus_shm_header *hdr;
	uint64_t h2g_off, g2h_off, arena_off;

	if (shm_base == NULL)
		return VENUS_ERR_INVALID;
	if (ring_size == 0)
		ring_size = VENUS_DEFAULT_RING_SIZE;
	if (!venus_is_power_of_two(ring_size) || ring_size < VENUS_PAGE_SIZE)
		return VENUS_ERR_INVALID;

	h2g_off = VENUS_SHM_HEADER_SIZE;
	g2h_off = h2g_off + ring_size;
	arena_off = venus_align_page(g2h_off + ring_size);
	if (shm_size < arena_off + VENUS_PAGE_SIZE)
		return VENUS_ERR_NOSPC;

	memset(shm_base, 0, (size_t)arena_off);
	hdr = (struct venus_shm_header *)shm_base;
	hdr->magic = VENUS_SHM_MAGIC;
	hdr->version = VENUS_PROTOCOL_VERSION;
	hdr->shm_size = shm_size;
	hdr->h2g_offset = (uint32_t)h2g_off;
	hdr->h2g_size = ring_size;
	hdr->g2h_offset = (uint32_t)g2h_off;
	hdr->g2h_size = ring_size;
	hdr->arena_offset = arena_off;
	hdr->arena_size = shm_size - arena_off;
	hdr->features = VENUS_FEAT_BLOB_ZERO_COPY | VENUS_FEAT_TIMELINE_FENCE
		| VENUS_FEAT_PRESENT_BLIT;
	hdr->epoch = 1;

	venus_atomic_store_rel(&hdr->h2g_head, 0);
	venus_atomic_store_rel(&hdr->h2g_tail, 0);
	venus_atomic_store_rel(&hdr->g2h_head, 0);
	venus_atomic_store_rel(&hdr->g2h_tail, 0);
	venus_atomic_store_rel(&hdr->host_waiting, 0);
	venus_atomic_store_rel(&hdr->guest_waiting, 0);
	venus_atomic_store_rel(&hdr->completed_fence, 0);
	venus_atomic_store_rel(&hdr->host_status, VENUS_STATUS_HOST_READY);
	venus_atomic_store_rel(&hdr->guest_status, 0);

	return 0;
}

struct venus_shm_layout {
	uint64_t shm_size;
	uint32_t h2g_offset;
	uint32_t h2g_size;
	uint32_t g2h_offset;
	uint32_t g2h_size;
	uint64_t arena_offset;
	uint64_t arena_size;
};

/*
 * Validate shared-memory header from a single stack snapshot (prevents TOCTOU
 * against concurrent peer mutations) and optionally return the frozen layout.
 */
static inline int
venus_shm_validate_layout(const struct venus_shm_header *hdr,
	uint64_t mapped_size, struct venus_shm_layout *out_layout)
{
	struct {
		uint32_t magic;
		uint32_t version;
		uint64_t shm_size;
		uint32_t h2g_offset;
		uint32_t h2g_size;
		uint32_t g2h_offset;
		uint32_t g2h_size;
		uint64_t arena_offset;
		uint64_t arena_size;
	} snap;
	uint64_t h2g_end, g2h_end, arena_end;

	if (hdr == NULL || mapped_size < VENUS_SHM_HEADER_SIZE)
		return VENUS_ERR_INVALID;

	memcpy(&snap, (const void *)hdr, sizeof(snap));

	if (snap.magic != VENUS_SHM_MAGIC)
		return VENUS_ERR_PROTO;
	if (snap.version != VENUS_PROTOCOL_VERSION)
		return VENUS_ERR_PROTONOSUPPORT;
	if (snap.shm_size < VENUS_SHM_HEADER_SIZE || snap.shm_size > mapped_size)
		return VENUS_ERR_INVALID;
	if (!venus_is_power_of_two(snap.h2g_size) ||
	    !venus_is_power_of_two(snap.g2h_size))
		return VENUS_ERR_INVALID;
	if (snap.h2g_size < sizeof(struct venus_msg_header) * 4 ||
	    snap.g2h_size < sizeof(struct venus_msg_header) * 4 ||
	    snap.h2g_size > (1U << 30) || snap.g2h_size > (1U << 30))
		return VENUS_ERR_INVALID;
	if ((snap.h2g_offset & 7U) != 0 || (snap.g2h_offset & 7U) != 0)
		return VENUS_ERR_INVALID;
	if ((snap.arena_offset % VENUS_PAGE_SIZE) != 0 ||
	    (snap.arena_size % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	h2g_end = (uint64_t)snap.h2g_offset + snap.h2g_size;
	g2h_end = (uint64_t)snap.g2h_offset + snap.g2h_size;
	arena_end = snap.arena_offset + snap.arena_size;

	if (snap.h2g_offset < VENUS_SHM_HEADER_SIZE || h2g_end > snap.shm_size)
		return VENUS_ERR_INVALID;
	if (snap.g2h_offset < h2g_end || g2h_end > snap.shm_size)
		return VENUS_ERR_INVALID;
	if (snap.arena_offset < g2h_end || arena_end < snap.arena_offset ||
	    arena_end > snap.shm_size)
		return VENUS_ERR_INVALID;

	if (out_layout != NULL) {
		out_layout->shm_size = snap.shm_size;
		out_layout->h2g_offset = snap.h2g_offset;
		out_layout->h2g_size = snap.h2g_size;
		out_layout->g2h_offset = snap.g2h_offset;
		out_layout->g2h_size = snap.g2h_size;
		out_layout->arena_offset = snap.arena_offset;
		out_layout->arena_size = snap.arena_size;
	}
	return VENUS_OK;
}

static inline int
venus_shm_validate(const struct venus_shm_header *hdr, uint64_t mapped_size)
{
	return venus_shm_validate_layout(hdr, mapped_size, NULL);
}

/* -------------------------------------------------------------------------- */
/* Lock-Free SPSC Ring Buffer Operations                                      */
/* -------------------------------------------------------------------------- */

struct venus_ring_view {
	uint8_t *buf;
	uint32_t capacity;	/* Power of two */
	VENUS_ATOMIC(uint32_t) *head;
	VENUS_ATOMIC(uint32_t) *tail;
	VENUS_ATOMIC(uint32_t) *peer_waiting;
	VENUS_ATOMIC(uint32_t) *self_waiting;
};

static inline void
venus_ring_bind_h2g_layout(struct venus_shm_header *hdr,
	const struct venus_shm_layout *layout, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + layout->h2g_offset;
	ring->capacity = layout->h2g_size;
	ring->head = &hdr->h2g_head;
	ring->tail = &hdr->h2g_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_g2h_layout(struct venus_shm_header *hdr,
	const struct venus_shm_layout *layout, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + layout->g2h_offset;
	ring->capacity = layout->g2h_size;
	ring->head = &hdr->g2h_head;
	ring->tail = &hdr->g2h_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_h2g(struct venus_shm_header *hdr, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + hdr->h2g_offset;
	ring->capacity = hdr->h2g_size;
	ring->head = &hdr->h2g_head;
	ring->tail = &hdr->h2g_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_g2h(struct venus_shm_header *hdr, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + hdr->g2h_offset;
	ring->capacity = hdr->g2h_size;
	ring->head = &hdr->g2h_head;
	ring->tail = &hdr->g2h_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_copy_in(uint8_t *buf, uint32_t cap, uint32_t pos,
	const void *src, uint32_t len)
{
	uint32_t mask = cap - 1U;
	uint32_t off = pos & mask;
	uint32_t first = cap - off;

	if (first >= len) {
		memcpy(buf + off, src, len);
	} else {
		memcpy(buf + off, src, first);
		memcpy(buf, (const uint8_t *)src + first, len - first);
	}
}

static inline void
venus_ring_copy_out(const uint8_t *buf, uint32_t cap, uint32_t pos,
	void *dst, uint32_t len)
{
	uint32_t mask = cap - 1U;
	uint32_t off = pos & mask;
	uint32_t first = cap - off;

	if (first >= len) {
		memcpy(dst, buf + off, len);
	} else {
		memcpy(dst, buf + off, first);
		memcpy((uint8_t *)dst + first, buf, len - first);
	}
}

static inline uint32_t
venus_ring_used(const struct venus_ring_view *ring)
{
	uint32_t head = venus_atomic_load_acq(ring->head);
	uint32_t tail = venus_atomic_load_acq(ring->tail);
	return head - tail;
}

static inline uint32_t
venus_ring_free(const struct venus_ring_view *ring)
{
	uint32_t used = venus_ring_used(ring);
	if (used >= ring->capacity)
		return 0;
	return ring->capacity - used;
}

/*
 * Push one framed message (header + optional payload + optional trailing data).
 * Sets *need_notify = true if peer is sleeping and needs a doorbell kick.
 * Returns 0 on success, -EAGAIN if ring is full, -EMSGSIZE if too large.
 */
static inline int
venus_ring_push_iov(struct venus_ring_view *ring,
	const struct venus_msg_header *msg,
	const void *payload, uint32_t payload_len,
	const void *extra, uint32_t extra_len,
	bool *need_notify)
{
	uint32_t total_payload = payload_len + extra_len;
	uint32_t raw_size;
	uint32_t framed_size;
	uint32_t head, tail, used;
	struct venus_msg_header hdr;

	if (total_payload < payload_len || total_payload > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_MSGSIZE;

	raw_size = (uint32_t)sizeof(struct venus_msg_header) + total_payload;
	framed_size = venus_align8(raw_size);
	if (framed_size > ring->capacity)
		return VENUS_ERR_MSGSIZE;

	head = venus_atomic_load_rlx(ring->head);
	tail = venus_atomic_load_acq(ring->tail);
	used = head - tail;
	if (used > ring->capacity || (ring->capacity - used) < framed_size)
		return VENUS_ERR_AGAIN;

	hdr = *msg;
	hdr.magic = VENUS_MSG_MAGIC;
	hdr.payload_size = total_payload;

	venus_ring_copy_in(ring->buf, ring->capacity, head,
		&hdr, (uint32_t)sizeof(hdr));
	if (payload_len > 0 && payload != NULL) {
		venus_ring_copy_in(ring->buf, ring->capacity,
			head + (uint32_t)sizeof(hdr), payload, payload_len);
	}
	if (extra_len > 0 && extra != NULL) {
		venus_ring_copy_in(ring->buf, ring->capacity,
			head + (uint32_t)sizeof(hdr) + payload_len,
			extra, extra_len);
	}

	/* Publish new head, then fence before checking peer_waiting. */
	venus_atomic_store_rel(ring->head, head + framed_size);
	venus_atomic_fence_seq();

	if (need_notify != NULL)
		*need_notify = (venus_atomic_load_acq(ring->peer_waiting) != 0);

	return 0;
}

static inline int
venus_ring_push(struct venus_ring_view *ring,
	const struct venus_msg_header *msg,
	const void *payload, uint32_t payload_len,
	bool *need_notify)
{
	return venus_ring_push_iov(ring, msg, payload, payload_len, NULL, 0,
		need_notify);
}

/*
 * Peek the header of the next framed message without consuming it.
 * Returns 0 on success, VENUS_ERR_AGAIN if empty, VENUS_ERR_PROTO if corrupted.
 */
static inline int
venus_ring_peek_header(const struct venus_ring_view *ring,
	struct venus_msg_header *msg_out)
{
	uint32_t head, tail, avail;
	uint32_t raw_size, framed_size;
	struct venus_msg_header hdr;

	if (ring == NULL || msg_out == NULL || !venus_is_power_of_two(ring->capacity))
		return VENUS_ERR_INVALID;

	tail = venus_atomic_load_rlx(ring->tail);
	head = venus_atomic_load_acq(ring->head);
	avail = head - tail;

	if (avail == 0)
		return VENUS_ERR_AGAIN;
	if (avail > ring->capacity || avail < sizeof(struct venus_msg_header))
		return VENUS_ERR_PROTO;

	venus_ring_copy_out(ring->buf, ring->capacity, tail,
		&hdr, (uint32_t)sizeof(hdr));
	if (hdr.magic != VENUS_MSG_MAGIC || hdr.payload_size > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_PROTO;

	raw_size = (uint32_t)sizeof(struct venus_msg_header) + hdr.payload_size;
	framed_size = venus_align8(raw_size);
	if (framed_size > avail || framed_size > ring->capacity)
		return VENUS_ERR_PROTO;

	*msg_out = hdr;
	return 0;
}

/*
 * Pop one framed message from the ring.
 * Returns 0 on success, -EAGAIN if empty, -EPROTO if corrupted,
 * -ENOBUFS if payload exceeds dst_cap (does not consume the message).
 */
static inline int
venus_ring_pop(struct venus_ring_view *ring,
	struct venus_msg_header *msg_out,
	void *payload_dst, uint32_t dst_cap)
{
	uint32_t head, tail, avail;
	uint32_t raw_size, framed_size;
	struct venus_msg_header hdr;

	if (ring == NULL || msg_out == NULL || !venus_is_power_of_two(ring->capacity))
		return VENUS_ERR_INVALID;

	tail = venus_atomic_load_rlx(ring->tail);
	head = venus_atomic_load_acq(ring->head);
	avail = head - tail;

	if (avail == 0)
		return VENUS_ERR_AGAIN;
	if (avail > ring->capacity || avail < sizeof(struct venus_msg_header))
		return VENUS_ERR_PROTO;

	venus_ring_copy_out(ring->buf, ring->capacity, tail,
		&hdr, (uint32_t)sizeof(hdr));
	if (hdr.magic != VENUS_MSG_MAGIC)
		return VENUS_ERR_PROTO;
	if (hdr.payload_size > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_PROTO;

	raw_size = (uint32_t)sizeof(struct venus_msg_header) + hdr.payload_size;
	framed_size = venus_align8(raw_size);
	if (framed_size > avail || framed_size > ring->capacity)
		return VENUS_ERR_PROTO;

	if (hdr.payload_size > dst_cap)
		return VENUS_ERR_NOBUFS;
	if (hdr.payload_size > 0 && payload_dst == NULL)
		return VENUS_ERR_INVALID;

	if (hdr.payload_size > 0 && payload_dst != NULL) {
		venus_ring_copy_out(ring->buf, ring->capacity,
			tail + (uint32_t)sizeof(hdr),
			payload_dst, hdr.payload_size);
	}

	*msg_out = hdr;
	venus_atomic_store_rel(ring->tail, tail + framed_size);
	return 0;
}

/* -------------------------------------------------------------------------- */
/* Shared-Memory Page-Aligned Arena Allocator (Coalescing Free List)          */
/* -------------------------------------------------------------------------- */

#define VENUS_ARENA_MAX_EXTENTS		256U

struct venus_arena_extent {
	uint64_t offset;
	uint64_t size;
};

struct venus_shm_arena {
	uint64_t base_offset;
	uint64_t total_size;
	uint32_t free_count;
	struct venus_arena_extent free_list[VENUS_ARENA_MAX_EXTENTS];
};

static inline int
venus_arena_init(struct venus_shm_arena *arena, uint64_t base_offset,
	uint64_t total_size)
{
	if (arena == NULL || total_size < VENUS_PAGE_SIZE)
		return VENUS_ERR_INVALID;
	if ((base_offset % VENUS_PAGE_SIZE) != 0 ||
	    (total_size % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	memset(arena, 0, sizeof(*arena));
	arena->base_offset = base_offset;
	arena->total_size = total_size;
	arena->free_count = 1;
	arena->free_list[0].offset = base_offset;
	arena->free_list[0].size = total_size;
	return 0;
}

static inline int
venus_arena_alloc(struct venus_shm_arena *arena, uint64_t size,
	uint64_t *offset_out)
{
	uint64_t aligned;
	uint32_t i;

	if (arena == NULL || offset_out == NULL || size == 0)
		return VENUS_ERR_INVALID;

	aligned = venus_align_page(size);
	if (aligned < size)
		return VENUS_ERR_OVERFLOW;

	for (i = 0; i < arena->free_count; i++) {
		if (arena->free_list[i].size >= aligned) {
			uint64_t off = arena->free_list[i].offset;
			if (arena->free_list[i].size == aligned) {
				memmove(&arena->free_list[i],
					&arena->free_list[i + 1],
					(arena->free_count - i - 1)
						* sizeof(arena->free_list[0]));
				arena->free_count--;
			} else {
				arena->free_list[i].offset += aligned;
				arena->free_list[i].size -= aligned;
			}
			*offset_out = off;
			return VENUS_OK;
		}
	}

	return VENUS_ERR_NOMEM;
}

static inline int
venus_arena_free(struct venus_shm_arena *arena, uint64_t offset, uint64_t size)
{
	uint64_t aligned;
	uint64_t end;
	uint32_t i;

	if (arena == NULL || size == 0 || (offset % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	aligned = venus_align_page(size);
	if (aligned < size)
		return VENUS_ERR_OVERFLOW;
	end = offset + aligned;
	if (end < offset || offset < arena->base_offset ||
	    end > arena->base_offset + arena->total_size)
		return VENUS_ERR_INVALID;

	/* Find sorted insertion position and reject overlaps / double frees. */
	for (i = 0; i < arena->free_count; i++) {
		uint64_t e_start = arena->free_list[i].offset;
		uint64_t e_end = e_start + arena->free_list[i].size;
		if (end <= e_start)
			break;
		if (offset < e_end)
			return VENUS_ERR_INVALID;	/* overlap / double free */
	}

	/* Try coalescing with previous extent. */
	bool merged_prev = false;
	if (i > 0) {
		struct venus_arena_extent *prev = &arena->free_list[i - 1];
		if (prev->offset + prev->size == offset) {
			prev->size += aligned;
			merged_prev = true;
		}
	}

	/* Try coalescing with next extent. */
	if (i < arena->free_count) {
		struct venus_arena_extent *next = &arena->free_list[i];
		if (merged_prev) {
			struct venus_arena_extent *prev = &arena->free_list[i - 1];
			if (prev->offset + prev->size == next->offset) {
				prev->size += next->size;
				memmove(&arena->free_list[i],
					&arena->free_list[i + 1],
					(arena->free_count - i - 1)
						* sizeof(arena->free_list[0]));
				arena->free_count--;
			}
			return VENUS_OK;
		}
		if (end == next->offset) {
			next->offset = offset;
			next->size += aligned;
			return VENUS_OK;
		}
	}

	if (merged_prev)
		return VENUS_OK;

	if (arena->free_count >= VENUS_ARENA_MAX_EXTENTS)
		return VENUS_ERR_NOSPC;

	memmove(&arena->free_list[i + 1], &arena->free_list[i],
		(arena->free_count - i) * sizeof(arena->free_list[0]));
	arena->free_list[i].offset = offset;
	arena->free_list[i].size = aligned;
	arena->free_count++;
	return 0;
}

static inline uint64_t
venus_arena_free_bytes(const struct venus_shm_arena *arena)
{
	uint64_t sum = 0;
	uint32_t i;

	if (arena == NULL)
		return 0;
	for (i = 0; i < arena->free_count; i++)
		sum += arena->free_list[i].size;
	return sum;
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_RING_H_ */
