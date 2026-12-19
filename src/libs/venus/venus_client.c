/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef __HAIKU__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef __HAIKU__
#include <OS.h>
#endif

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_ring.h>

#define VENUS_DEFAULT_TIMEOUT_MS	5000U
#define VENUS_PAUSE_ITERS		8000U
#define VENUS_YIELD_ITERS		16U
#define VENUS_SPIN_ITERS		200U
#define VENUS_MAX_CLIENT_SLOTS		4U
#define VENUS_BAR4_DIRECT_MAX_BO	(4ULL << 20)
#define VENUS_BAR4_HEADROOM_MIN		(12ULL << 20)

struct venus_client {
	int ctrl_fd;
	void *shm_base;
	uint64_t shm_size;
	uint64_t shm_gpa;
#ifdef __HAIKU__
	area_id cloned_area;
#endif
	struct venus_shm_header *hdr;
	struct venus_ring_view h2g;
	struct venus_ring_view g2h;
	struct venus_shm_arena arena;
	struct venus_rsp_hello server_info;

	pthread_mutex_t lock;
	uint32_t channel_id;
	uint32_t channel_flags;
	uint64_t next_request_id;
	uint64_t next_fence_id;
	uint32_t next_ctx_id;
	uint32_t next_resource_id;
	uint64_t highest_fence;
	VENUS_ATOMIC(uint64_t) last_hotplug_seq;
	uint64_t bounce_offset;
	uint64_t bounce_size;
};


static void
venus_client_lock(struct venus_client *c)
{
	pthread_mutex_lock(&c->lock);
}


static void
venus_client_unlock(struct venus_client *c)
{
	pthread_mutex_unlock(&c->lock);
}


static uint64_t
venus_alloc_request_id(struct venus_client *c)
{
	return ++c->next_request_id;
}


static uint32_t
venus_alloc_ctx_id(struct venus_client *c)
{
	return ++c->next_ctx_id;
}


static uint32_t
venus_alloc_resource_id(struct venus_client *c)
{
	return ++c->next_resource_id;
}


static uint64_t
venus_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}


static int
venus_ctrl_send_all(int fd, const struct venus_ctrl_msg *msg)
{
	const uint8_t *p = (const uint8_t *)msg;
	size_t remain = sizeof(*msg);

	while (remain > 0) {
		ssize_t n = send(fd, p, remain, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return venus_from_errno(errno);
		}
		if (n == 0)
			return VENUS_ERR_PIPE;
		p += (size_t)n;
		remain -= (size_t)n;
	}
	return 0;
}


static int
venus_ctrl_recv_attach(int fd, struct venus_ctrl_msg *msg_out, int *fd_out)
{
	struct iovec iov;
	struct msghdr msgh;
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cmsg_buf;
	ssize_t n;

	memset(&msgh, 0, sizeof(msgh));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	iov.iov_base = msg_out;
	iov.iov_len = sizeof(*msg_out);
	msgh.msg_iov = &iov;
	msgh.msg_iovlen = 1;
	msgh.msg_control = cmsg_buf.buf;
	msgh.msg_controllen = sizeof(cmsg_buf.buf);

	*fd_out = -1;

	do {
		n = recvmsg(fd, &msgh, MSG_WAITALL);
	} while (n < 0 && errno == EINTR);

	if (n < 0)
		return venus_from_errno(errno);
	if ((size_t)n != sizeof(*msg_out))
		return VENUS_ERR_PROTO;

	struct cmsghdr *cmsg;
	for (cmsg = CMSG_FIRSTHDR(&msgh); cmsg != NULL;
	     cmsg = CMSG_NXTHDR(&msgh, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET &&
		    cmsg->cmsg_type == SCM_RIGHTS &&
		    cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
			int received_fd = -1;
			memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
			*fd_out = received_fd;
			break;
		}
	}

	return 0;
}


static int
venus_kick_guest(struct venus_client *c)
{
	struct venus_ctrl_msg kick;
	memset(&kick, 0, sizeof(kick));
	kick.magic = VENUS_CTRL_MAGIC;
	kick.type = VENUS_CTRL_KICK_GUEST;
	kick.channel_id = c->channel_id;
	int rc = venus_ctrl_send_all(c->ctrl_fd, &kick);
	if (rc < 0)
		return VENUS_ERR_PIPE;
	venus_atomic_store_rel(&c->hdr->h2g_doorbells,
		venus_atomic_load_rlx(&c->hdr->h2g_doorbells) + 1);
	return VENUS_OK;
}


static int
venus_drain_ctrl_events(struct venus_client *c)
{
	struct venus_ctrl_msg ev;
	for (;;) {
		ssize_t n = recv(c->ctrl_fd, &ev, sizeof(ev), MSG_DONTWAIT);
		if (n == 0)
			return VENUS_ERR_PIPE;
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				return 0;
			return VENUS_ERR_PIPE;
		}
	}
}


static int
venus_wait_guest_activity(struct venus_client *c, uint64_t deadline_ms,
	uint64_t target_fence)
{
	struct pollfd pfd;

	/* Short user-space spin before blocking in poll() for fast GPU frames */
	for (unsigned int i = 0; i < 2000; i++) {
		if (venus_ring_used(&c->g2h) > 0)
			return 0;
		if (target_fence != 0 &&
		    venus_atomic_load_acq(&c->hdr->completed_fence) >= target_fence)
			return 0;
#if defined(__x86_64__) || defined(__i386__)
		__builtin_ia32_pause();
#endif
	}

	uint64_t now = venus_monotonic_ms();
	if (now >= deadline_ms)
		return VENUS_ERR_TIMEDOUT;

	uint64_t remain = deadline_ms - now;
	int wait_ms = (remain > 4ULL) ? 4 : (int)remain;
	if (wait_ms < 1)
		wait_ms = 1;

	venus_atomic_store_seq(&c->hdr->host_waiting, 1);
	venus_atomic_fence_seq();

	if (venus_ring_used(&c->g2h) > 0 ||
	    (target_fence != 0 &&
	     venus_atomic_load_acq(&c->hdr->completed_fence) >= target_fence)) {
		venus_atomic_store_rel(&c->hdr->host_waiting, 0);
		return 0;
	}

	pfd.fd = c->ctrl_fd;
	pfd.events = POLLIN;
	pfd.revents = 0;

	int rc = poll(&pfd, 1, wait_ms);
	venus_atomic_store_rel(&c->hdr->host_waiting, 0);

	if (rc > 0) {
		if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 &&
		    (pfd.revents & POLLIN) == 0)
			return VENUS_ERR_PIPE;
		if (venus_drain_ctrl_events(c) < 0)
			return VENUS_ERR_PIPE;
	}
	return 0;
}


static int
venus_push_h2g_blocking(struct venus_client *c,
	const struct venus_msg_header *msg,
	const void *payload, uint32_t payload_len,
	const void *extra, uint32_t extra_len,
	uint32_t timeout_ms)
{
	uint64_t deadline = venus_monotonic_ms() + timeout_ms;
	bool need_notify = false;
	unsigned int spins = 0;

	for (;;) {
		int rc = venus_ring_push_iov(&c->h2g, msg, payload, payload_len,
			extra, extra_len, &need_notify);
		if (rc == 0) {
			venus_atomic_store_rel(&c->hdr->h2g_messages,
				venus_atomic_load_rlx(&c->hdr->h2g_messages) + 1);
			if (need_notify) {
				int krc = venus_kick_guest(c);
				if (krc < 0)
					return krc;
			}
			return 0;
		}
		if (rc != VENUS_ERR_AGAIN)
			return rc;

		/* Ring full: nudge guest and wait briefly. */
		if (venus_kick_guest(c) < 0)
			return VENUS_ERR_PIPE;
		if (spins++ < VENUS_SPIN_ITERS) {
			sched_yield();
			continue;
		}
		if (venus_monotonic_ms() >= deadline)
			return VENUS_ERR_TIMEDOUT;
		usleep(500);
	}
}


static int
venus_wait_reply_locked(struct venus_client *c, uint64_t request_id,
	uint32_t expected_opcode, void *rsp_buf, uint32_t rsp_cap,
	uint32_t *rsp_len_out, uint32_t timeout_ms)
{
	uint64_t deadline = venus_monotonic_ms() + timeout_ms;
	uint8_t scratch[VENUS_MAX_MSG_PAYLOAD];
	unsigned int pauses = 0;
	unsigned int yields = 0;

	for (;;) {
		struct venus_msg_header hdr;
		int rc = venus_ring_pop(&c->g2h, &hdr, scratch, sizeof(scratch));
		if (rc == 0) {
			pauses = 0;
			yields = 0;
			if (hdr.opcode == VENUS_EVT_FENCE_SIGNAL &&
			    hdr.payload_size >= sizeof(struct venus_evt_fence_signal)) {
				struct venus_evt_fence_signal evt;
				memcpy(&evt, scratch, sizeof(evt));
				if (evt.fence_id > c->highest_fence)
					c->highest_fence = evt.fence_id;
				continue;
			}
			if (hdr.opcode == VENUS_EVT_KMS_HOTPLUG &&
			    hdr.payload_size >= sizeof(struct venus_evt_kms_hotplug)) {
				struct venus_evt_kms_hotplug evt;
				memcpy(&evt, scratch, sizeof(evt));
				uint64_t prev = venus_atomic_load_acq(&c->last_hotplug_seq);
				if (evt.hotplug_seq > prev)
					venus_atomic_store_rel(&c->last_hotplug_seq, evt.hotplug_seq);
				continue;
			}
			if (hdr.opcode == VENUS_EVT_GUEST_SHUTDOWN)
				return VENUS_ERR_PIPE;

			if (hdr.request_id == request_id) {
				if (hdr.status < 0)
					return hdr.status;
				if (expected_opcode != 0 &&
				    hdr.opcode != expected_opcode)
					return VENUS_ERR_PROTO;
				if (hdr.payload_size > rsp_cap)
					return VENUS_ERR_NOBUFS;
				if (hdr.payload_size > 0 && rsp_buf != NULL)
					memcpy(rsp_buf, scratch, hdr.payload_size);
				if (rsp_len_out != NULL)
					*rsp_len_out = hdr.payload_size;
				return VENUS_OK;
			}
			/* Ignore stale replies from timed-out requests. */
			continue;
		}
		if (rc != VENUS_ERR_AGAIN)
			return rc;

		if (pauses < VENUS_PAUSE_ITERS) {
			pauses++;
#if defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#endif
			continue;
		}
		if (yields < VENUS_YIELD_ITERS) {
			yields++;
			sched_yield();
			continue;
		}
		rc = venus_wait_guest_activity(c, deadline, 0);
		if (rc < 0)
			return rc;
	}
}


static int
venus_send_hello_locked(struct venus_client *c, const char *client_name)
{
	struct venus_msg_header hdr;
	struct venus_cmd_hello cmd;
	uint32_t rsp_len = 0;
	int rc;

	memset(&hdr, 0, sizeof(hdr));
	memset(&cmd, 0, sizeof(cmd));

	hdr.opcode = VENUS_CMD_HELLO;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = 0;

	cmd.protocol_version = VENUS_PROTOCOL_VERSION;
	cmd.client_features = VENUS_FEAT_VIRGL_VENUS | VENUS_FEAT_VULKAN_DIRECT
		| VENUS_FEAT_BLOB_ZERO_COPY | VENUS_FEAT_TIMELINE_FENCE
		| VENUS_FEAT_PRESENT_BLIT;
	if (client_name != NULL) {
		snprintf(cmd.client_name, sizeof(cmd.client_name), "%s",
			client_name);
	} else {
		snprintf(cmd.client_name, sizeof(cmd.client_name),
			"renku-venus-client");
	}

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc < 0)
		return rc;

	/* Always kick on initial handshake in case guest is waiting. */
	venus_kick_guest(c);

	rc = venus_wait_reply_locked(c, hdr.request_id, VENUS_RSP_HELLO,
		&c->server_info, sizeof(c->server_info), &rsp_len,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc < 0)
		return rc;
	if (rsp_len < sizeof(c->server_info))
		return VENUS_ERR_PROTO;
	if (c->server_info.protocol_version != VENUS_PROTOCOL_VERSION)
		return VENUS_ERR_PROTONOSUPPORT;
	c->server_info.device_name[sizeof(c->server_info.device_name) - 1] = '\0';
	c->server_info.backend_name[sizeof(c->server_info.backend_name) - 1] = '\0';

	return VENUS_OK;
}


int
venus_client_connect_ex(const char *socket_path, const char *client_name,
	uint32_t channel_class, struct venus_client **out_client)
{
	struct venus_client *c;
	struct sockaddr_un addr;
	struct venus_ctrl_msg req, rsp;
	int shm_fd = -1;
	int rc;

	if (out_client == NULL)
		return VENUS_ERR_INVALID;
	*out_client = NULL;

	if (socket_path == NULL || socket_path[0] == '\0')
		socket_path = VENUS_CTRL_DEFAULT_SOCKET;

	c = (struct venus_client *)calloc(1, sizeof(*c));
	if (c == NULL)
		return VENUS_ERR_NOMEM;

	c->ctrl_fd = -1;
#ifdef __HAIKU__
	c->cloned_area = -1;
#endif
	pthread_mutex_init(&c->lock, NULL);

	c->ctrl_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (c->ctrl_fd < 0) {
		rc = venus_from_errno(errno);
		goto fail;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(socket_path) >= sizeof(addr.sun_path)) {
		rc = VENUS_ERR_NAMETOOLONG;
		goto fail;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

	if (connect(c->ctrl_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		rc = venus_from_errno(errno);
		goto fail;
	}

	memset(&req, 0, sizeof(req));
	req.magic = VENUS_CTRL_MAGIC;
	req.type = VENUS_CTRL_ATTACH_REQ;
	req.channel_class = channel_class;
	rc = venus_ctrl_send_all(c->ctrl_fd, &req);
	if (rc < 0)
		goto fail;

	rc = venus_ctrl_recv_attach(c->ctrl_fd, &rsp, &shm_fd);
	if (rc < 0)
		goto fail;
	if (rsp.magic != VENUS_CTRL_MAGIC || rsp.type != VENUS_CTRL_ATTACH_RSP) {
		rc = VENUS_ERR_PROTO;
		goto fail;
	}
	if (rsp.status < 0) {
		rc = rsp.status;
		goto fail;
	}
	if (rsp.shm_size < VENUS_SHM_HEADER_SIZE
	    || rsp.shm_size > (512ULL * 1024ULL * 1024ULL)
	    || rsp.shm_size > (uint64_t)SIZE_MAX) {
		rc = VENUS_ERR_INVALID;
		goto fail;
	}

	c->shm_size = rsp.shm_size;
	c->shm_gpa = rsp.shm_gpa;
	c->channel_id = rsp.channel_id;
	c->channel_flags = rsp.channel_class;

#ifdef __HAIKU__
	if (rsp.area_id >= 0) {
		void *addr_ptr = NULL;
		area_id cloned = clone_area("venus_shm_client", &addr_ptr,
			B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA,
			(area_id)rsp.area_id);
		if (cloned < 0) {
			rc = VENUS_ERR_ACCES;
			goto fail;
		}
		c->cloned_area = cloned;
		c->shm_base = addr_ptr;
	} else
#endif
	if (shm_fd >= 0) {
		void *mapped = mmap(NULL, (size_t)c->shm_size,
			PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
		close(shm_fd);
		shm_fd = -1;
		if (mapped == MAP_FAILED) {
			rc = venus_from_errno(errno);
			goto fail;
		}
		c->shm_base = mapped;
	} else {
		rc = VENUS_ERR_INVALID;
		goto fail;
	}

	c->hdr = (struct venus_shm_header *)c->shm_base;
	struct venus_shm_layout layout;
	rc = venus_shm_validate_layout(c->hdr, c->shm_size, &layout);
	if (rc < 0)
		goto fail;

	venus_ring_bind_h2g_layout(c->hdr, &layout, true, &c->h2g);
	venus_ring_bind_g2h_layout(c->hdr, &layout, true, &c->g2h);

	/* Each channel owns its entire isolated private SHM data arena. */
	rc = venus_arena_init(&c->arena, layout.arena_offset, layout.arena_size);
	if (rc < 0)
		goto fail;

	venus_client_lock(c);
	rc = venus_send_hello_locked(c, client_name);
	venus_client_unlock(c);
	if (rc < 0)
		goto fail;

	*out_client = c;
	return 0;

fail:
	if (shm_fd >= 0)
		close(shm_fd);
	venus_client_disconnect(c);
	return rc;
}


int
venus_client_connect(const char *socket_path, const char *client_name,
	struct venus_client **out_client)
{
	return venus_client_connect_ex(socket_path, client_name,
		VENUS_CHAN_CLASS_CLIENT_NORMAL, out_client);
}


uint32_t
venus_client_channel_id(const struct venus_client *c)
{
	return (c != NULL) ? c->channel_id : 0U;
}


uint32_t
venus_client_channel_flags(const struct venus_client *c)
{
	return (c != NULL) ? c->channel_flags : 0U;
}


void
venus_client_disconnect(struct venus_client *c)
{
	if (c == NULL)
		return;

#ifdef __HAIKU__
	if (c->cloned_area >= 0) {
		delete_area(c->cloned_area);
		c->cloned_area = -1;
		c->shm_base = NULL;
	}
#endif
	if (c->shm_base != NULL) {
		munmap(c->shm_base, (size_t)c->shm_size);
		c->shm_base = NULL;
	}
	if (c->ctrl_fd >= 0) {
		close(c->ctrl_fd);
		c->ctrl_fd = -1;
	}
	pthread_mutex_destroy(&c->lock);
	free(c);
}


const struct venus_rsp_hello *
venus_client_info(const struct venus_client *c)
{
	if (c == NULL)
		return NULL;
	return &c->server_info;
}


int
venus_client_ping(struct venus_client *c, uint32_t timeout_ms)
{
	struct venus_msg_header hdr;
	uint64_t nonce = 0x52454E4B55475055ULL;
	uint64_t echoed = 0;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL)
		return VENUS_ERR_INVALID;
	if (timeout_ms == 0)
		timeout_ms = VENUS_DEFAULT_TIMEOUT_MS;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_PING;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	nonce ^= hdr.request_id;

	rc = venus_push_h2g_blocking(c, &hdr, &nonce, sizeof(nonce), NULL, 0,
		timeout_ms);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id, VENUS_RSP_PONG,
			&echoed, sizeof(echoed), &rsp_len, timeout_ms);
		if (rc == 0 && (rsp_len != sizeof(echoed) || echoed != nonce))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_get_capset(struct venus_client *c, uint32_t capset_id,
	uint32_t capset_version, struct venus_rsp_get_capset *out_capset)
{
	struct venus_msg_header hdr;
	struct venus_cmd_get_capset cmd;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || out_capset == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_GET_CAPSET;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	cmd.capset_id = capset_id;
	cmd.capset_version = capset_version;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GET_CAPSET, out_capset, sizeof(*out_capset),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < offsetof(struct venus_rsp_get_capset, data))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_ctx_create_ex(struct venus_client *c, uint32_t capset_id,
	uint32_t flags, const char *name, uint32_t *out_ctx_id)
{
	struct venus_msg_header hdr;
	struct venus_cmd_ctx_create cmd;
	uint32_t ctx_id;
	int rc;

	if (c == NULL || out_ctx_id == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	ctx_id = venus_alloc_ctx_id(c);

	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_CTX_CREATE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	memset(&cmd, 0, sizeof(cmd));
	cmd.ctx_id = ctx_id;
	cmd.capset_id = capset_id;
	cmd.flags = flags;
	if (name != NULL) {
		snprintf(cmd.name, sizeof(cmd.name), "%s", name);
		cmd.name_len = (uint32_t)strlen(cmd.name);
	}

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	if (rc == 0)
		*out_ctx_id = ctx_id;
	venus_client_unlock(c);
	return rc;
}


int
venus_client_ctx_create(struct venus_client *c, uint32_t capset_id,
	const char *name, uint32_t *out_ctx_id)
{
	return venus_client_ctx_create_ex(c, capset_id, 0U, name, out_ctx_id);
}


int
venus_client_ctx_destroy(struct venus_client *c, uint32_t ctx_id)
{
	struct venus_msg_header hdr;
	struct venus_cmd_ctx_destroy cmd;
	int rc;

	if (c == NULL || ctx_id == 0)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_CTX_DESTROY;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	cmd.ctx_id = ctx_id;
	cmd.reserved = 0;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_blob_create(struct venus_client *c, uint32_t ctx_id,
	uint32_t blob_mem, uint32_t blob_flags, uint64_t blob_id, uint64_t size,
	struct venus_blob *out_blob)
{
	struct venus_msg_header hdr;
	struct venus_cmd_blob_create cmd;
	uint64_t shm_offset = 0;
	uint64_t aligned_size;
	uint32_t res_id;
	int rc;

	if (c == NULL || out_blob == NULL || size == 0)
		return VENUS_ERR_INVALID;

	aligned_size = venus_align_page(size);
	if (aligned_size < size)
		return VENUS_ERR_OVERFLOW;

	venus_client_lock(c);

	/*
	 * HOST3D blobs are backed by guest/GPU memory and synced explicitly via
	 * VENUS_CMD_BLOB_SYNC. Keep their CPU shadow in normal host RAM
	 * (shm_offset == 0) and stream through a reusable BAR4 bounce window so
	 * large textures/staging buffers and window resizes never exhaust the
	 * per-client BAR4 SHM arena.
	 */
	bool want_host_shadow = (blob_mem == VENUS_BLOB_MEM_HOST3D &&
		(blob_flags & VENUS_BLOB_FLAG_HOST_SHADOW) != 0);
	uint32_t wire_flags = blob_flags & ~VENUS_BLOB_FLAG_HOST_SHADOW;
	/*
	 * Prefer direct BAR4 WB placement for active <= 4 MiB HOST3D BOs while
	 * keeping >= 12 MiB BAR4 headroom for rings, shmems, and the bounce
	 * window; spill larger or overflow BOs cleanly into host RAM.
	 */
	bool prefer_direct_bar4 = (want_host_shadow &&
		aligned_size <= VENUS_BAR4_DIRECT_MAX_BO &&
		venus_arena_free_bytes(&c->arena) >= aligned_size + VENUS_BAR4_HEADROOM_MIN);
	if (want_host_shadow && !prefer_direct_bar4 && aligned_size <= (1ULL << 30)) {
		void *host_buf = calloc(1, (size_t)aligned_size);
		if (host_buf != NULL) {
			res_id = venus_alloc_resource_id(c);

			memset(&hdr, 0, sizeof(hdr));
			hdr.opcode = VENUS_CMD_BLOB_CREATE;
			hdr.flags = VENUS_MSG_FLAG_SYNC;
			hdr.request_id = venus_alloc_request_id(c);
			hdr.ctx_id = ctx_id;

			memset(&cmd, 0, sizeof(cmd));
			cmd.resource_id = res_id;
			cmd.blob_mem = blob_mem;
			cmd.blob_flags = wire_flags;
			cmd.blob_id = blob_id;
			cmd.shm_offset = 0;
			cmd.size = aligned_size;

			rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd),
				NULL, 0, VENUS_DEFAULT_TIMEOUT_MS);
			if (rc == 0) {
				rc = venus_wait_reply_locked(c, hdr.request_id,
					VENUS_RSP_GENERIC, NULL, 0, NULL,
					VENUS_DEFAULT_TIMEOUT_MS);
			}
			if (rc == 0) {
				out_blob->resource_id = res_id;
				out_blob->shm_offset = 0;
				out_blob->size = aligned_size;
				out_blob->host_ptr = host_buf;
				venus_client_unlock(c);
				return 0;
			}
			free(host_buf);
			if (rc != VENUS_ERR_INVALID) {
				venus_client_unlock(c);
				return rc;
			}
			/* Legacy guest rejected shm_offset==0: fall back to BAR4 arena. */
		}
	}

	rc = venus_arena_alloc(&c->arena, aligned_size, &shm_offset);
	if (rc < 0) {
		venus_client_unlock(c);
		return rc;
	}

	res_id = venus_alloc_resource_id(c);
	memset((uint8_t *)c->shm_base + shm_offset, 0, (size_t)aligned_size);

	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_BLOB_CREATE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	memset(&cmd, 0, sizeof(cmd));
	cmd.resource_id = res_id;
	cmd.blob_mem = blob_mem;
	cmd.blob_flags = wire_flags;
	cmd.blob_id = blob_id;
	cmd.shm_offset = shm_offset;
	cmd.size = aligned_size;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	if (rc < 0) {
		(void)venus_arena_free(&c->arena, shm_offset, aligned_size);
		venus_client_unlock(c);
		return rc;
	}

	out_blob->resource_id = res_id;
	out_blob->shm_offset = shm_offset;
	out_blob->size = aligned_size;
	out_blob->host_ptr = (uint8_t *)c->shm_base + shm_offset;

	venus_client_unlock(c);
	return 0;
}


int
venus_client_blob_destroy(struct venus_client *c, uint32_t ctx_id,
	struct venus_blob *blob)
{
	struct venus_msg_header hdr;
	struct venus_cmd_blob_op cmd;
	int rc;

	if (c == NULL || blob == NULL || blob->resource_id == 0)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_BLOB_DESTROY;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	cmd.resource_id = blob->resource_id;
	cmd.reserved = 0;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}

	if (blob->shm_offset == 0)
		free(blob->host_ptr);
	else
		(void)venus_arena_free(&c->arena, blob->shm_offset, blob->size);
	memset(blob, 0, sizeof(*blob));
	venus_client_unlock(c);
	return rc;
}


int
venus_client_blob_sync_range(struct venus_client *c, uint32_t ctx_id,
	const struct venus_blob *blob, uint32_t direction,
	uint64_t offset, uint64_t size,
	uint64_t *dirty_start_out, uint64_t *dirty_end_out)
{
	struct venus_msg_header hdr;
	struct venus_cmd_blob_sync cmd;
	int rc;

	if (c == NULL || blob == NULL || blob->resource_id == 0 || size == 0)
		return VENUS_ERR_INVALID;
	if (direction != VENUS_BLOB_SYNC_TO_DEVICE &&
	    direction != VENUS_BLOB_SYNC_FROM_DEVICE)
		return VENUS_ERR_INVALID;
	if (offset > blob->size || size > blob->size - offset)
		return VENUS_ERR_INVALID;

	if (dirty_start_out != NULL)
		*dirty_start_out = offset;
	if (dirty_end_out != NULL)
		*dirty_end_out = offset + size;

	venus_client_lock(c);
	if (blob->shm_offset == 0) {
		if (blob->host_ptr == NULL) {
			venus_client_unlock(c);
			return VENUS_ERR_INVALID;
		}
		if (c->bounce_size == 0) {
			static const uint64_t kBounceSizes[] = {
				4ULL * 1024ULL * 1024ULL,
				1ULL * 1024ULL * 1024ULL,
				256ULL * 1024ULL,
				64ULL * 1024ULL
			};
			for (size_t i = 0; i < sizeof(kBounceSizes) / sizeof(kBounceSizes[0]); i++) {
				uint64_t boff = 0;
				if (venus_arena_alloc(&c->arena, kBounceSizes[i], &boff) == 0) {
					c->bounce_offset = boff;
					c->bounce_size = kBounceSizes[i];
					break;
				}
			}
			if (c->bounce_size == 0) {
				venus_client_unlock(c);
				return VENUS_ERR_NOMEM;
			}
		}

		uint8_t *bounce_ptr = (uint8_t *)c->shm_base + c->bounce_offset;
		uint64_t done = 0;
		rc = 0;
		while (done < size) {
			uint64_t chunk = size - done;
			if (chunk > c->bounce_size)
				chunk = c->bounce_size;

			if (direction == VENUS_BLOB_SYNC_TO_DEVICE) {
				memcpy(bounce_ptr,
					(const uint8_t *)blob->host_ptr + offset + done,
					(size_t)chunk);
			}

			memset(&hdr, 0, sizeof(hdr));
			hdr.opcode = VENUS_CMD_BLOB_SYNC;
			hdr.flags = VENUS_MSG_FLAG_SYNC;
			hdr.request_id = venus_alloc_request_id(c);
			hdr.ctx_id = ctx_id;

			memset(&cmd, 0, sizeof(cmd));
			cmd.resource_id = blob->resource_id;
			cmd.direction = direction;
			cmd.offset = offset + done;
			cmd.size = chunk;

			uint64_t bounce_off = c->bounce_offset;
			rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd),
				&bounce_off, (uint32_t)sizeof(bounce_off),
				VENUS_DEFAULT_TIMEOUT_MS);
			if (rc == 0) {
				rc = venus_wait_reply_locked(c, hdr.request_id,
					VENUS_RSP_GENERIC, NULL, 0, NULL,
					VENUS_DEFAULT_TIMEOUT_MS);
			}
			if (rc < 0)
				break;

			if (direction == VENUS_BLOB_SYNC_FROM_DEVICE) {
				memcpy((uint8_t *)blob->host_ptr + offset + done,
					bounce_ptr, (size_t)chunk);
			}
			done += chunk;
		}
		venus_client_unlock(c);
		return rc;
	}

	bool want_dirty = (direction == VENUS_BLOB_SYNC_FROM_DEVICE &&
		dirty_start_out != NULL && dirty_end_out != NULL);

	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_BLOB_SYNC;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	memset(&cmd, 0, sizeof(cmd));
	cmd.resource_id = blob->resource_id;
	cmd.direction = direction | (want_dirty ? VENUS_BLOB_SYNC_FLAG_DIRTY_RANGE : 0U);
	cmd.offset = offset;
	cmd.size = size;

	uint64_t dirty_rsp[2] = { offset, offset + size };
	uint32_t rsp_len = 0;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, want_dirty ? dirty_rsp : NULL,
			want_dirty ? (uint32_t)sizeof(dirty_rsp) : 0U,
			want_dirty ? &rsp_len : NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	if (rc == 0 && want_dirty && rsp_len >= sizeof(dirty_rsp)) {
		uint64_t ds = dirty_rsp[0];
		uint64_t de = dirty_rsp[1];
		if (ds <= de && de <= blob->size) {
			*dirty_start_out = ds;
			*dirty_end_out = de;
		}
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_blob_sync(struct venus_client *c, uint32_t ctx_id,
	const struct venus_blob *blob, uint32_t direction,
	uint64_t offset, uint64_t size)
{
	return venus_client_blob_sync_range(c, ctx_id, blob, direction,
		offset, size, NULL, NULL);
}


int
venus_client_blob_get_map_info(struct venus_client *c, uint32_t ctx_id,
	uint32_t resource_id, struct venus_rsp_blob_map_info *out_info)
{
	struct venus_msg_header hdr;
	struct venus_cmd_blob_op cmd;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || resource_id == 0 || out_info == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_BLOB_GET_MAP_INFO;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	cmd.resource_id = resource_id;
	cmd.reserved = 0;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_BLOB_GET_MAP_INFO, out_info, sizeof(*out_info),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_info))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_blob_export_scanout(struct venus_client *c, uint32_t ctx_id,
	const struct venus_cmd_blob_export_scanout *cmd,
	struct venus_rsp_blob_export_scanout *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || cmd->resource_id == 0 || out_rsp == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_BLOB_EXPORT_SCANOUT;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_BLOB_EXPORT_SCANOUT, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_submit_cs(struct venus_client *c, uint32_t ctx_id,
	const struct venus_blob *cs_blob, uint64_t cs_offset,
	const void *inline_data, uint32_t cs_size, uint32_t ring_idx,
	bool wait_reply, uint64_t *out_fence_id)
{
	struct venus_msg_header hdr;
	struct venus_cmd_submit_cs cmd;
	uint64_t fence_id = 0;
	const void *extra = NULL;
	uint32_t extra_len = 0;
	int rc;

	if (c == NULL || (cs_size == 0 && out_fence_id == NULL))
		return VENUS_ERR_INVALID;

	if (cs_size > 0) {
		if (cs_blob != NULL) {
			if (cs_offset + cs_size < cs_offset ||
			    cs_offset + cs_size > cs_blob->size)
				return VENUS_ERR_INVALID;
		} else {
			if (inline_data == NULL ||
			    cs_size + sizeof(cmd) > VENUS_MAX_MSG_PAYLOAD)
				return VENUS_ERR_MSGSIZE;
			extra = inline_data;
			extra_len = cs_size;
		}
	}

	venus_client_lock(c);
	if (out_fence_id != NULL)
		fence_id = ++c->next_fence_id;

	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_SUBMIT_CS;
	hdr.flags = (wait_reply ? VENUS_MSG_FLAG_SYNC : 0U)
		| (fence_id != 0 ? VENUS_MSG_FLAG_FENCE : 0U);
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	memset(&cmd, 0, sizeof(cmd));
	cmd.ring_idx = ring_idx;
	cmd.cs_size = cs_size;
	cmd.fence_id = fence_id;
	if (cs_blob != NULL) {
		cmd.cs_resource_id = cs_blob->resource_id;
		cmd.cs_shm_offset = cs_blob->shm_offset + cs_offset;
		cmd.inline_size = 0;
	} else {
		cmd.inline_size = cs_size;
	}

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd),
		extra, extra_len, VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0 && wait_reply) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	if (rc == 0 && out_fence_id != NULL)
		*out_fence_id = fence_id;
	venus_client_unlock(c);
	return rc;
}


int
venus_client_wait_fence(struct venus_client *c, uint64_t fence_id,
	uint32_t timeout_ms)
{
	uint64_t deadline;
	uint8_t scratch[VENUS_MAX_MSG_PAYLOAD];
	unsigned int pauses = 0;
	unsigned int yields = 0;

	if (c == NULL)
		return VENUS_ERR_INVALID;
	if (fence_id == 0)
		return VENUS_OK;
	if (timeout_ms == 0)
		timeout_ms = VENUS_DEFAULT_TIMEOUT_MS;

	deadline = venus_monotonic_ms() + timeout_ms;

	/* Fast lock-free check against shared timeline counter first. */
	if (venus_atomic_load_acq(&c->hdr->completed_fence) >= fence_id)
		return VENUS_OK;

	venus_client_lock(c);
	for (;;) {
		uint64_t shared_done = venus_atomic_load_acq(&c->hdr->completed_fence);
		if (shared_done > c->highest_fence)
			c->highest_fence = shared_done;
		if (c->highest_fence >= fence_id) {
			venus_client_unlock(c);
			return VENUS_OK;
		}

		struct venus_msg_header hdr;
		int rc = venus_ring_pop(&c->g2h, &hdr, scratch, sizeof(scratch));
		if (rc == 0) {
			pauses = 0;
			yields = 0;
			if (hdr.opcode == VENUS_EVT_FENCE_SIGNAL &&
			    hdr.payload_size >= sizeof(struct venus_evt_fence_signal)) {
				struct venus_evt_fence_signal evt;
				memcpy(&evt, scratch, sizeof(evt));
				if (evt.fence_id > c->highest_fence)
					c->highest_fence = evt.fence_id;
			} else if (hdr.opcode == VENUS_EVT_KMS_HOTPLUG &&
			    hdr.payload_size >= sizeof(struct venus_evt_kms_hotplug)) {
				struct venus_evt_kms_hotplug evt;
				memcpy(&evt, scratch, sizeof(evt));
				uint64_t prev = venus_atomic_load_acq(&c->last_hotplug_seq);
				if (evt.hotplug_seq > prev)
					venus_atomic_store_rel(&c->last_hotplug_seq, evt.hotplug_seq);
			} else if (hdr.opcode == VENUS_EVT_GUEST_SHUTDOWN) {
				venus_client_unlock(c);
				return VENUS_ERR_PIPE;
			}
			continue;
		}
		if (rc != VENUS_ERR_AGAIN) {
			venus_client_unlock(c);
			return rc;
		}

		if (pauses < VENUS_PAUSE_ITERS) {
			pauses++;
#if defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#endif
			continue;
		}
		if (yields < VENUS_YIELD_ITERS) {
			yields++;
			sched_yield();
			continue;
		}
		rc = venus_wait_guest_activity(c, deadline, fence_id);
		if (rc < 0) {
			venus_client_unlock(c);
			return rc;
		}
	}
}


int
venus_client_present_blit(struct venus_client *c, uint32_t ctx_id,
	uint32_t src_resource_id, const struct venus_blob *dst_blob,
	uint32_t width, uint32_t height, uint32_t stride, uint32_t format,
	uint32_t frame_index, struct venus_rsp_present_blit *out_rsp)
{
	struct venus_msg_header hdr;
	struct venus_cmd_present_blit cmd;
	struct venus_rsp_present_blit rsp;
	uint32_t rsp_len = 0;
	uint64_t needed;
	int rc;

	if (c == NULL || dst_blob == NULL || width == 0 || height == 0)
		return VENUS_ERR_INVALID;
	if (stride < width * 4U)
		return VENUS_ERR_INVALID;
	needed = (uint64_t)stride * (uint64_t)height;
	if (needed > dst_blob->size)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_PRESENT_BLIT;
	hdr.flags = VENUS_MSG_FLAG_SYNC | VENUS_MSG_FLAG_FENCE;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	memset(&cmd, 0, sizeof(cmd));
	cmd.src_resource_id = src_resource_id;
	cmd.dst_resource_id = dst_blob->resource_id;
	cmd.dst_shm_offset = dst_blob->shm_offset;
	cmd.width = width;
	cmd.height = height;
	cmd.stride = stride;
	cmd.format = format;
	cmd.frame_index = frame_index;
	cmd.fence_id = ++c->next_fence_id;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_PRESENT_BLIT, &rsp, sizeof(rsp), &rsp_len,
			VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(rsp))
			rc = VENUS_ERR_PROTO;
	}
	if (rc == 0 && out_rsp != NULL)
		*out_rsp = rsp;
	venus_client_unlock(c);
	return rc;
}


int
venus_client_vk_exec(struct venus_client *c, uint32_t ctx_id,
	const void *req_data, uint32_t req_size,
	void *rsp_buf, uint32_t rsp_cap, uint32_t *out_rsp_size)
{
	struct venus_msg_header hdr;
	int rc;

	if (c == NULL || req_data == NULL || req_size == 0 ||
	    req_size > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_VK_EXEC;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	hdr.ctx_id = ctx_id;

	rc = venus_push_h2g_blocking(c, &hdr, req_data, req_size, NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_VK_EXEC, rsp_buf, rsp_cap, out_rsp_size,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_kms_get_config(struct venus_client *c,
	struct venus_rsp_kms_get_config *out_cfg)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || out_cfg == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_KMS_GET_CONFIG;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, NULL, 0, NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		memset(out_cfg, 0, sizeof(*out_cfg));
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_KMS_GET_CONFIG, out_cfg, sizeof(*out_cfg),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_cfg))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_kms_set_mode(struct venus_client *c,
	const struct venus_cmd_kms_set_mode *cmd)
{
	struct venus_msg_header hdr;
	int rc;

	if (c == NULL || cmd == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_KMS_SET_MODE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_kms_present_frame(struct venus_client *c,
	const struct venus_cmd_kms_present_frame *cmd,
	struct venus_rsp_kms_present_frame *out_rsp)
{
	struct venus_msg_header hdr;
	struct venus_rsp_kms_present_frame rsp;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || cmd->overlay_count > VENUS_KMS_MAX_OVERLAYS)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	memset(&rsp, 0, sizeof(rsp));
	hdr.opcode = VENUS_CMD_KMS_PRESENT_FRAME;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_KMS_PRESENT_FRAME, &rsp, sizeof(rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(rsp))
			rc = VENUS_ERR_PROTO;
	}
	if (rc == 0 && out_rsp != NULL)
		*out_rsp = rsp;
	venus_client_unlock(c);
	return rc;
}


int
venus_client_kms_set_cursor(struct venus_client *c,
	const struct venus_cmd_kms_set_cursor *cmd)
{
	struct venus_msg_header hdr;
	int rc;

	if (c == NULL || cmd == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_KMS_SET_CURSOR;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_power_state(struct venus_client *c, uint32_t command,
	struct venus_rsp_power_state *out_rsp)
{
	struct venus_msg_header hdr;
	struct venus_cmd_power_state cmd;
	struct venus_rsp_power_state rsp;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	memset(&cmd, 0, sizeof(cmd));
	memset(&rsp, 0, sizeof(rsp));
	hdr.opcode = VENUS_CMD_POWER_STATE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	cmd.command = command;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_POWER_STATE, &rsp, sizeof(rsp), &rsp_len,
			VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(rsp))
			rc = VENUS_ERR_PROTO;
	}
	if (rc == 0 && out_rsp != NULL)
		*out_rsp = rsp;
	venus_client_unlock(c);
	return rc;
}


int
venus_client_gpu_policy(struct venus_client *c,
	const struct venus_cmd_gpu_policy *cmd,
	struct venus_rsp_gpu_policy *out_rsp)
{
	struct venus_msg_header hdr;
	struct venus_rsp_gpu_policy rsp;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	memset(&rsp, 0, sizeof(rsp));
	hdr.opcode = VENUS_CMD_GPU_POLICY;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GPU_POLICY, &rsp, sizeof(rsp), &rsp_len,
			VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(rsp))
			rc = VENUS_ERR_PROTO;
	}
	if (rc == 0 && out_rsp != NULL) {
		rsp.igpu_name[sizeof(rsp.igpu_name) - 1] = '\0';
		rsp.dgpu_name[sizeof(rsp.dgpu_name) - 1] = '\0';
		*out_rsp = rsp;
	}
	venus_client_unlock(c);
	return rc;
}


uint64_t
venus_client_kms_hotplug_seq(const struct venus_client *c)
{
	if (c == NULL || c->hdr == NULL)
		return 0;
	uint64_t shm_seq = venus_atomic_load_acq(&c->hdr->kms_hotplug_seq);
	uint64_t evt_seq = venus_atomic_load_acq(&c->last_hotplug_seq);
	return (shm_seq > evt_seq) ? shm_seq : evt_seq;
}


uint64_t
venus_client_guest_heartbeat(const struct venus_client *c)
{
	if (c == NULL || c->hdr == NULL)
		return 0;
	return venus_atomic_load_acq(&c->hdr->guest_heartbeat);
}


int
venus_client_kms_wait_hotplug(struct venus_client *c, uint64_t after_seq,
	uint32_t timeout_ms, uint64_t *out_seq)
{
	if (c == NULL || c->hdr == NULL || c->ctrl_fd < 0)
		return VENUS_ERR_INVALID;

	uint64_t seq = venus_client_kms_hotplug_seq(c);
	if (seq > after_seq) {
		if (out_seq != NULL)
			*out_seq = seq;
		return VENUS_OK;
	}

	uint64_t deadline = venus_monotonic_ms() + timeout_ms;
	for (;;) {
		uint32_t gstat = venus_atomic_load_acq(&c->hdr->guest_status);
		if ((gstat & (VENUS_STATUS_GUEST_BLANKED | VENUS_STATUS_ERROR)) != 0)
			return VENUS_ERR_PIPE;

		seq = venus_client_kms_hotplug_seq(c);
		if (seq > after_seq) {
			if (out_seq != NULL)
				*out_seq = seq;
			return VENUS_OK;
		}

		uint64_t now = venus_monotonic_ms();
		if (now >= deadline)
			return VENUS_ERR_TIMEDOUT;
		uint64_t rem = deadline - now;
		int wait_ms = (rem > 25ULL) ? 25 : (int)rem;

		struct pollfd pfd;
		pfd.fd = c->ctrl_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		int prc = poll(&pfd, 1, wait_ms);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			return venus_from_errno(errno);
		}
		if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
			return VENUS_ERR_PIPE;

		/*
		 * If the channel is idle (trylock succeeds), drain any pending
		 * async events on G2H so the ring cannot fill up when the host
		 * is otherwise idle.
		 */
		if (prc > 0 && (pfd.revents & POLLIN) != 0 &&
		    pthread_mutex_trylock(&c->lock) == 0) {
			if (venus_drain_ctrl_events(c) == VENUS_ERR_PIPE) {
				pthread_mutex_unlock(&c->lock);
				return VENUS_ERR_PIPE;
			}
			uint8_t scratch[64];
			for (int i = 0; i < 8; i++) {
				struct venus_msg_header hdr;
				int rc = venus_ring_pop(&c->g2h, &hdr, scratch,
					sizeof(scratch));
				if (rc != 0)
					break;
				if (hdr.opcode == VENUS_EVT_KMS_HOTPLUG &&
				    hdr.payload_size >= sizeof(struct venus_evt_kms_hotplug)) {
					struct venus_evt_kms_hotplug evt;
					memcpy(&evt, scratch, sizeof(evt));
					uint64_t prev = venus_atomic_load_acq(
						&c->last_hotplug_seq);
					if (evt.hotplug_seq > prev) {
						venus_atomic_store_rel(
							&c->last_hotplug_seq,
							evt.hotplug_seq);
					}
				} else if (hdr.opcode == VENUS_EVT_FENCE_SIGNAL &&
				    hdr.payload_size >= sizeof(struct venus_evt_fence_signal)) {
					struct venus_evt_fence_signal evt;
					memcpy(&evt, scratch, sizeof(evt));
					if (evt.fence_id > c->highest_fence)
						c->highest_fence = evt.fence_id;
				} else if (hdr.opcode == VENUS_EVT_GUEST_SHUTDOWN) {
					venus_client_unlock(c);
					return VENUS_ERR_PIPE;
				}
			}
			venus_client_unlock(c);
		}
	}
}


int
venus_client_kms_hotplug_test(struct venus_client *c,
	const struct venus_cmd_kms_hotplug_test *cmd)
{
	struct venus_msg_header hdr;
	int rc;

	if (c == NULL || cmd == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_KMS_HOTPLUG_TEST;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


void
venus_color_temp_to_rgb(uint32_t kelvin, float *out_r, float *out_g,
	float *out_b)
{
	if (kelvin < 1000U)
		kelvin = 1000U;
	if (kelvin > 10000U)
		kelvin = 10000U;

	double r = 1.0, g = 1.0, b = 1.0;
	if (kelvin != 6500U) {
		double t = (double)kelvin / 100.0;
		if (t <= 66.0) {
			r = 255.0;
			g = 99.4708025861 * log(t) - 161.1195681661;
			if (t <= 19.0)
				b = 0.0;
			else
				b = 138.5177312231 * log(t - 10.0) - 305.0447927307;
		} else {
			r = 329.698727446 * pow(t - 60.0, -0.1332047592);
			g = 288.1221695283 * pow(t - 60.0, -0.0755148492);
			b = 255.0;
		}
		if (r < 0.0) r = 0.0;
		if (r > 255.0) r = 255.0;
		if (g < 0.0) g = 0.0;
		if (g > 255.0) g = 255.0;
		if (b < 0.0) b = 0.0;
		if (b > 255.0) b = 255.0;
		r /= 255.0;
		g /= 255.0;
		b /= 255.0;
	}

	if (out_r != NULL)
		*out_r = (float)r;
	if (out_g != NULL)
		*out_g = (float)g;
	if (out_b != NULL)
		*out_b = (float)b;
}


uint64_t
venus_double_to_drm_ctm(double val)
{
	/* Linux DRM S31.32 sign-magnitude format: bit 63 = sign, bits 62..0 = |val| * 2^32 */
	bool neg = (val < 0.0);
	double mag = neg ? -val : val;
	if (mag > 2147483647.0)
		mag = 2147483647.0;
	uint64_t fixed = (uint64_t)(mag * 4294967296.0 + 0.5);
	fixed &= ~(1ULL << 63);
	if (neg && fixed != 0)
		fixed |= (1ULL << 63);
	return fixed;
}


int
venus_client_kms_set_color(struct venus_client *c,
	const struct venus_cmd_kms_set_color *cmd)
{
	struct venus_msg_header hdr;
	int rc;

	if (c == NULL || cmd == NULL)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_KMS_SET_COLOR;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_video_query_caps(struct venus_client *c,
	struct venus_rsp_video_query_caps *out_caps)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || out_caps == NULL)
		return VENUS_ERR_INVALID;

	memset(out_caps, 0, sizeof(*out_caps));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_VIDEO_QUERY_CAPS;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, NULL, 0, NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_VIDEO_QUERY_CAPS, out_caps, sizeof(*out_caps),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_caps))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_video_session_create(struct venus_client *c,
	const struct venus_cmd_video_session_create *cmd,
	struct venus_rsp_video_session_create *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || out_rsp == NULL)
		return VENUS_ERR_INVALID;

	memset(out_rsp, 0, sizeof(*out_rsp));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_VIDEO_SESSION_CREATE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_VIDEO_SESSION_CREATE, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_video_decode(struct venus_client *c,
	const struct venus_cmd_video_decode *cmd,
	struct venus_rsp_video_decode *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || cmd->session_id == 0 || out_rsp == NULL)
		return VENUS_ERR_INVALID;

	memset(out_rsp, 0, sizeof(*out_rsp));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_VIDEO_DECODE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_VIDEO_DECODE, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_video_session_destroy(struct venus_client *c, uint32_t session_id)
{
	struct venus_msg_header hdr;
	struct venus_cmd_video_session_destroy cmd;
	int rc;

	if (c == NULL || session_id == 0)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	memset(&cmd, 0, sizeof(cmd));
	hdr.opcode = VENUS_CMD_VIDEO_SESSION_DESTROY;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	cmd.session_id = session_id;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_audio_query(struct venus_client *c,
	struct venus_rsp_audio_query *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || out_rsp == NULL)
		return VENUS_ERR_INVALID;

	memset(out_rsp, 0, sizeof(*out_rsp));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_AUDIO_QUERY;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, NULL, 0, NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_AUDIO_QUERY, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_audio_open(struct venus_client *c,
	const struct venus_cmd_audio_open *cmd,
	struct venus_rsp_audio_open *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || out_rsp == NULL)
		return VENUS_ERR_INVALID;

	memset(out_rsp, 0, sizeof(*out_rsp));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_AUDIO_OPEN;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_AUDIO_OPEN, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_audio_write(struct venus_client *c,
	const struct venus_cmd_audio_write *cmd,
	const void *pcm_data,
	struct venus_rsp_audio_write *out_rsp)
{
	struct venus_msg_header hdr;
	uint32_t rsp_len = 0;
	int rc;

	if (c == NULL || cmd == NULL || out_rsp == NULL)
		return VENUS_ERR_INVALID;
	if (cmd->byte_length > VENUS_AUDIO_MAX_WRITE_BYTES)
		return VENUS_ERR_INVALID;
	if (cmd->byte_length > 0 && pcm_data == NULL)
		return VENUS_ERR_INVALID;

	memset(out_rsp, 0, sizeof(*out_rsp));
	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	hdr.opcode = VENUS_CMD_AUDIO_WRITE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);

	rc = venus_push_h2g_blocking(c, &hdr, cmd, sizeof(*cmd),
		pcm_data, cmd->byte_length, VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_AUDIO_WRITE, out_rsp, sizeof(*out_rsp),
			&rsp_len, VENUS_DEFAULT_TIMEOUT_MS);
		if (rc == 0 && rsp_len < sizeof(*out_rsp))
			rc = VENUS_ERR_PROTO;
	}
	venus_client_unlock(c);
	return rc;
}


int
venus_client_audio_close(struct venus_client *c, uint32_t stream_id)
{
	struct venus_msg_header hdr;
	struct venus_cmd_audio_close cmd;
	int rc;

	if (c == NULL || stream_id == 0)
		return VENUS_ERR_INVALID;

	venus_client_lock(c);
	memset(&hdr, 0, sizeof(hdr));
	memset(&cmd, 0, sizeof(cmd));
	hdr.opcode = VENUS_CMD_AUDIO_CLOSE;
	hdr.flags = VENUS_MSG_FLAG_SYNC;
	hdr.request_id = venus_alloc_request_id(c);
	cmd.stream_id = stream_id;

	rc = venus_push_h2g_blocking(c, &hdr, &cmd, sizeof(cmd), NULL, 0,
		VENUS_DEFAULT_TIMEOUT_MS);
	if (rc == 0) {
		rc = venus_wait_reply_locked(c, hdr.request_id,
			VENUS_RSP_GENERIC, NULL, 0, NULL,
			VENUS_DEFAULT_TIMEOUT_MS);
	}
	venus_client_unlock(c);
	return rc;
}
