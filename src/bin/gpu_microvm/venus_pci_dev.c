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

#include "venus_pci_dev.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <graphics/venus/venus_ring.h>


static void
venus_update_intx_locked(struct venus_pci_dev *dev)
{
	bool want = (dev->irq_status & dev->irq_mask) != 0;
	if (want != dev->intx_asserted) {
		dev->intx_asserted = want;
		if (dev->intx_cb != NULL)
			dev->intx_cb(dev->opaque, VENUS_PCI_IRQ_LINE, want);
	}
}


static void
venus_wake_ctrl_locked(struct venus_pci_dev *dev)
{
	if (dev->wake_pipe[1] >= 0) {
		char b = 1;
		ssize_t wn = write(dev->wake_pipe[1], &b, 1);
		(void)wn;
	}
}


static void
venus_notify_host_clients_locked(struct venus_pci_dev *dev, uint32_t ch_mask)
{
	struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
	if (hdr != NULL && hdr->channel_dir.magic == VENUS_CHAN_DIR_MAGIC) {
		uint32_t dir_mask = venus_atomic_exchange_acq_rel(
			&hdr->channel_dir.g2h_notify_mask, 0U);
		ch_mask |= dir_mask;
	}
	if (ch_mask == 0U)
		ch_mask = 1U; /* Legacy guest doorbell defaults to Channel 0 */

	for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++) {
		struct venus_broker_client *c = &dev->clients[i];
		if (c->fd < 0 || !c->attached)
			continue;
		if (c->channel_id >= VENUS_MAX_CHANNELS)
			continue;
		if ((ch_mask & (1U << c->channel_id)) == 0)
			continue;

		struct venus_ctrl_msg ev;
		memset(&ev, 0, sizeof(ev));
		ev.magic = VENUS_CTRL_MAGIC;
		ev.type = VENUS_CTRL_GUEST_EVENT;
		ev.channel_id = c->channel_id;
		(void)send(c->fd, &ev, sizeof(ev), MSG_DONTWAIT | MSG_NOSIGNAL);
	}

	if (dev->closing_slot_count > 0)
		venus_wake_ctrl_locked(dev);
}


static int
venus_posix_slot_alloc(void *opaque, uint32_t ch_id, uint64_t slot_gpa,
	uint64_t slot_size, void **hva_out, int32_t *area_id_out, int *shm_fd_out,
	bool *iommu_mapped_out)
{
	(void)opaque;
	(void)ch_id;
	(void)slot_gpa;

	char tmpl[] = "/tmp/renku-venus-ch-XXXXXX";
	int fd = mkstemp(tmpl);
	if (fd < 0)
		return venus_from_errno(errno);
	(void)unlink(tmpl);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);

	if (ftruncate(fd, (off_t)slot_size) < 0) {
		int err = venus_from_errno(errno);
		close(fd);
		return err;
	}
	void *hva = mmap(NULL, (size_t)slot_size, PROT_READ | PROT_WRITE,
		MAP_SHARED, fd, 0);
	if (hva == MAP_FAILED) {
		int err = venus_from_errno(errno);
		close(fd);
		return err;
	}

	*hva_out = hva;
	*area_id_out = -1;
	*shm_fd_out = fd;
	*iommu_mapped_out = false;
	return VENUS_OK;
}


static void
venus_posix_slot_free(void *opaque, uint32_t ch_id, uint64_t slot_gpa,
	uint64_t slot_size, void *hva, int32_t area_id, int shm_fd,
	bool iommu_mapped)
{
	(void)opaque;
	(void)ch_id;
	(void)slot_gpa;
	(void)area_id;
	(void)iommu_mapped;

	if (hva != NULL && slot_size > 0)
		munmap(hva, (size_t)slot_size);
	if (shm_fd >= 0)
		close(shm_fd);
}


static void
venus_init_channel_dir(struct venus_pci_dev *dev)
{
	struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
	struct venus_channel_dir *dir = &hdr->channel_dir;

	memset(dir, 0, sizeof(*dir));
	dir->magic = VENUS_CHAN_DIR_MAGIC;
	dir->version = 1U;
	dir->max_channels = VENUS_MAX_CHANNELS;
	venus_atomic_store_rel(&dir->active_mask, 1U);
	venus_atomic_store_rel(&dir->g2h_notify_mask, 0U);

	for (uint32_t i = 0; i < VENUS_MAX_CHANNELS; i++) {
		dir->slots[i].channel_id = i;
		venus_atomic_store_rel(&dir->slots[i].host_state, VENUS_CHAN_STATE_FREE);
		venus_atomic_store_rel(&dir->slots[i].guest_state,
			VENUS_CHAN_GUEST_DETACHED);
		venus_atomic_store_rel(&dir->slots[i].generation, 0U);
		venus_atomic_store_rel(&dir->slots[i].guest_gen, 0U);
	}

	/* Channel 0 is permanently backed by BAR2 (KMS_REALTIME). */
	dir->slots[0].flags = VENUS_CHAN_FLAG_KMS | VENUS_CHAN_FLAG_PRIVILEGED;
	dir->slots[0].bar4_offset = 0;
	dir->slots[0].shm_size = dev->shm_size;
	dir->slots[0].shm_gpa = dev->shm_gpa;
	venus_atomic_store_rel(&dir->slots[0].generation, 1U);
	venus_atomic_store_rel(&dir->slots[0].guest_gen, 1U);
	venus_atomic_store_rel(&dir->slots[0].guest_state,
		VENUS_CHAN_GUEST_ATTACHED);
	venus_atomic_store_rel(&dir->slots[0].host_state, VENUS_CHAN_STATE_ACTIVE);
}


int
venus_pci_dev_init(struct venus_pci_dev *dev, struct pci_bus *bus,
	uint64_t bar0_gpa, uint64_t shm_gpa, uint64_t shm_size,
	void *shm_hva, int32_t shm_area_id, int shm_fd,
	venus_msi_cb_t msi_cb, venus_intx_cb_t intx_cb, void *opaque)
{
	int rc;

	if (dev == NULL || bus == NULL || shm_hva == NULL)
		return VENUS_ERR_INVALID;

	memset(dev, 0, sizeof(*dev));
	dev->bar0_gpa = bar0_gpa;
	dev->shm_gpa = shm_gpa;
	dev->shm_size = shm_size;
	dev->shm_hva = shm_hva;
	dev->shm_area_id = shm_area_id;
	dev->shm_fd = shm_fd;
	dev->bar4_gpa = VENUS_DEFAULT_BAR4_GPA;
	dev->bar4_size = VENUS_BAR4_APERTURE_SIZE;
	dev->client_slot_size = VENUS_CLIENT_SLOT_SIZE;
	dev->msi_cb = msi_cb;
	dev->intx_cb = intx_cb;
	dev->opaque = opaque;
	dev->listen_fd = -1;
	dev->wake_pipe[0] = -1;
	dev->wake_pipe[1] = -1;
	dev->kms_owner_idx = -1;
	dev->status = VENUS_STATUS_HOST_READY;
	dev->features = VENUS_FEAT_VIRGL_VENUS | VENUS_FEAT_VULKAN_DIRECT
		| VENUS_FEAT_BLOB_ZERO_COPY | VENUS_FEAT_TIMELINE_FENCE
		| VENUS_FEAT_PRESENT_BLIT | VENUS_FEAT_MSI
		| VENUS_FEAT_MULTI_CLIENT;
	dev->irq_mask = VENUS_IRQ_H2G_RING;
	pthread_mutex_init(&dev->lock, NULL);

	for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++)
		dev->clients[i].fd = -1;
	for (uint32_t i = 0; i < VENUS_MAX_CHANNELS; i++) {
		dev->slots[i].state = VENUS_SLOT_FREE;
		dev->slots[i].area_id = -1;
		dev->slots[i].shm_fd = -1;
	}
	dev->slots[0].state = VENUS_SLOT_ACTIVE;
	dev->slots[0].generation = 1U;
	dev->slots[0].flags = VENUS_CHAN_FLAG_KMS | VENUS_CHAN_FLAG_PRIVILEGED;
	dev->slots[0].hva = shm_hva;
	dev->slots[0].gpa = shm_gpa;
	dev->slots[0].size = shm_size;
	dev->slots[0].area_id = shm_area_id;
	dev->slots[0].shm_fd = shm_fd;

	rc = venus_shm_init(shm_hva, shm_size, VENUS_DEFAULT_RING_SIZE);
	if (rc < 0)
		return rc;
	venus_init_channel_dir(dev);

	dev->pci_dev = pci_bus_add_device(bus, VENUS_PCI_SLOT, 0,
		RENKU_VENUS_PCI_VENDOR_ID, RENKU_VENUS_PCI_DEVICE_ID,
		RENKU_VENUS_PCI_CLASS_CODE, RENKU_VENUS_PCI_REVISION,
		RENKU_VENUS_PCI_SUBSYS_VID, RENKU_VENUS_PCI_SUBSYS_ID,
		VENUS_PCI_IRQ_LINE, VENUS_PCI_IRQ_PIN);
	if (dev->pci_dev == NULL)
		return VENUS_ERR_NOMEM;

	rc = pci_device_set_bar(dev->pci_dev, 0, bar0_gpa, VENUS_BAR0_SIZE,
		false, false);
	if (rc < 0)
		return rc;

	rc = pci_device_set_bar(dev->pci_dev, 2, shm_gpa, shm_size,
		true, true);
	if (rc < 0)
		return rc;

	rc = pci_device_set_bar(dev->pci_dev, 4, dev->bar4_gpa, dev->bar4_size,
		true, true);
	if (rc < 0)
		return rc;

	pci_device_enable_msi_cap(dev->pci_dev);
	return 0;
}


void
venus_pci_dev_set_slot_allocator(struct venus_pci_dev *dev,
	venus_slot_alloc_cb_t alloc_cb, venus_slot_free_cb_t free_cb,
	uint64_t client_slot_size)
{
	if (dev == NULL)
		return;
	pthread_mutex_lock(&dev->lock);
	dev->slot_alloc_cb = alloc_cb;
	dev->slot_free_cb = free_cb;
	if (client_slot_size >= (256ULL * 1024ULL) &&
	    (client_slot_size & (VENUS_PAGE_SIZE - 1ULL)) == 0 &&
	    client_slot_size * VENUS_MAX_CLIENT_CHANNELS <= dev->bar4_size) {
		dev->client_slot_size = client_slot_size;
	}
	pthread_mutex_unlock(&dev->lock);
}


static void
venus_free_slot_mem(struct venus_pci_dev *dev, uint32_t ch_id,
	const struct venus_broker_slot *copy)
{
	venus_slot_free_cb_t free_cb = (dev->slot_free_cb != NULL)
		? dev->slot_free_cb : venus_posix_slot_free;
	free_cb(dev->opaque, ch_id, copy->gpa, copy->size,
		copy->hva, copy->area_id, copy->shm_fd, copy->iommu_mapped);
}


void
venus_pci_dev_destroy(struct venus_pci_dev *dev)
{
	if (dev == NULL)
		return;
	venus_pci_dev_stop_ctrl_server(dev);

	/* Reclaim any remaining BAR4 per-client slots (vCPU/ctrl stopped). */
	for (uint32_t ch = 1; ch < VENUS_MAX_CHANNELS; ch++) {
		if (dev->slots[ch].state != VENUS_SLOT_FREE &&
		    dev->slots[ch].hva != NULL) {
			struct venus_broker_slot copy = dev->slots[ch];
			dev->slots[ch].state = VENUS_SLOT_FREE;
			dev->slots[ch].hva = NULL;
			dev->slots[ch].area_id = -1;
			dev->slots[ch].shm_fd = -1;
			venus_free_slot_mem(dev, ch, &copy);
		}
	}
	dev->closing_slot_count = 0;
	pthread_mutex_destroy(&dev->lock);
}


void
venus_pci_dev_kick_guest(struct venus_pci_dev *dev)
{
	uint64_t msi_addr = 0;
	uint32_t msi_data = 0;
	bool use_msi = false;

	pthread_mutex_lock(&dev->lock);
	dev->irq_status |= VENUS_IRQ_H2G_RING;
	dev->h2g_irq_count++;

	if ((dev->irq_mask & VENUS_IRQ_H2G_RING) != 0) {
		use_msi = pci_device_get_msi(dev->pci_dev, &msi_addr, &msi_data);
		if (!use_msi)
			venus_update_intx_locked(dev);
	}
	pthread_mutex_unlock(&dev->lock);

	if (use_msi && dev->msi_cb != NULL)
		dev->msi_cb(dev->opaque, msi_addr, msi_data);
}


bool
venus_pci_dev_match_bar0(const struct venus_pci_dev *dev, uint64_t gpa,
	uint32_t *offset_out)
{
	if (dev == NULL || dev->pci_dev == NULL)
		return false;
	if (!pci_device_mem_enabled(dev->pci_dev))
		return false;
	uint64_t base = pci_device_get_bar_base(dev->pci_dev, 0);
	if (base == 0 || gpa < base || gpa >= base + VENUS_BAR0_SIZE)
		return false;
	if (offset_out != NULL)
		*offset_out = (uint32_t)(gpa - base);
	return true;
}


uint32_t
venus_pci_dev_mmio_read(struct venus_pci_dev *dev, uint32_t offset)
{
	uint32_t val = 0;
	uint64_t shm_gpa = pci_device_get_bar_base(dev->pci_dev, 2);
	uint64_t bar4_gpa = pci_device_get_bar_base(dev->pci_dev, 4);

	pthread_mutex_lock(&dev->lock);
	switch (offset & ~3U) {
		case VENUS_REG_MAGIC:
			val = VENUS_SHM_MAGIC;
			break;
		case VENUS_REG_VERSION:
			val = VENUS_PROTOCOL_VERSION;
			break;
		case VENUS_REG_STATUS:
			val = dev->status;
			break;
		case VENUS_REG_FEATURES:
			val = dev->features;
			break;
		case VENUS_REG_SHM_GPA_LO:
			val = (uint32_t)(shm_gpa & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_SHM_GPA_HI:
			val = (uint32_t)((shm_gpa >> 32) & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_SHM_SIZE_LO:
			val = (uint32_t)(dev->shm_size & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_SHM_SIZE_HI:
			val = (uint32_t)((dev->shm_size >> 32) & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_IRQ_STATUS:
			val = dev->irq_status;
			break;
		case VENUS_REG_IRQ_MASK:
			val = dev->irq_mask;
			break;
		case VENUS_REG_BAR4_GPA_LO:
			val = (uint32_t)(bar4_gpa & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_BAR4_GPA_HI:
			val = (uint32_t)((bar4_gpa >> 32) & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_BAR4_SIZE_LO:
			val = (uint32_t)(dev->bar4_size & 0xFFFFFFFFULL);
			break;
		case VENUS_REG_BAR4_SIZE_HI:
			val = (uint32_t)((dev->bar4_size >> 32) & 0xFFFFFFFFULL);
			break;
		default:
			val = 0;
			break;
	}
	pthread_mutex_unlock(&dev->lock);
	return val;
}


void
venus_pci_dev_mmio_write(struct venus_pci_dev *dev, uint32_t offset,
	uint32_t val)
{
	pthread_mutex_lock(&dev->lock);
	switch (offset & ~3U) {
		case VENUS_REG_STATUS:
			if ((val & VENUS_STATUS_RESET) != 0) {
				dev->irq_status = 0;
				dev->status = VENUS_STATUS_HOST_READY;
				dev->guest_seen_ready = false;
				venus_update_intx_locked(dev);
			} else {
				dev->status = (dev->status & VENUS_STATUS_HOST_READY)
					| (val & (VENUS_STATUS_GUEST_READY | VENUS_STATUS_ERROR));
				if ((val & VENUS_STATUS_GUEST_READY) != 0)
					dev->guest_seen_ready = true;
			}
			break;

		case VENUS_REG_DOORBELL_G2H:
			dev->g2h_doorbell_count++;
			venus_notify_host_clients_locked(dev, val);
			break;

		case VENUS_REG_DOORBELL_H2G_ACK:
			dev->irq_status &= ~val;
			venus_update_intx_locked(dev);
			break;

		case VENUS_REG_IRQ_MASK:
			dev->irq_mask = val & VENUS_IRQ_H2G_RING;
			venus_update_intx_locked(dev);
			break;

		default:
			break;
	}
	pthread_mutex_unlock(&dev->lock);
}


static int
venus_send_attach_rsp(int fd, const struct venus_ctrl_msg *rsp, int shm_fd)
{
	struct iovec iov;
	struct msghdr msgh;
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cmsg_buf;

	memset(&msgh, 0, sizeof(msgh));
	iov.iov_base = (void *)rsp;
	iov.iov_len = sizeof(*rsp);
	msgh.msg_iov = &iov;
	msgh.msg_iovlen = 1;

	if (shm_fd >= 0 && rsp->status == VENUS_OK) {
		memset(&cmsg_buf, 0, sizeof(cmsg_buf));
		msgh.msg_control = cmsg_buf.buf;
		msgh.msg_controllen = sizeof(cmsg_buf.buf);
		struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msgh);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg), &shm_fd, sizeof(int));
	}

	ssize_t n;
	do {
		n = sendmsg(fd, &msgh, MSG_NOSIGNAL | MSG_DONTWAIT);
	} while (n < 0 && errno == EINTR);
	return (n == (ssize_t)sizeof(*rsp)) ? VENUS_OK : venus_from_errno(errno);
}


static bool
venus_get_peer_cred(int fd, uint32_t *pid_out, uint32_t *uid_out)
{
	struct ucred cred;
	socklen_t len = sizeof(cred);
	memset(&cred, 0, sizeof(cred));
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
	    len != sizeof(cred))
		return false;
	*pid_out = (uint32_t)cred.pid;
	*uid_out = (uint32_t)cred.uid;
	return true;
}


static void
venus_reap_closing_slots(struct venus_pci_dev *dev)
{
	struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
	struct venus_channel_dir *dir = (hdr != NULL) ? &hdr->channel_dir : NULL;

	for (uint32_t ch = 1; ch < VENUS_MAX_CHANNELS; ch++) {
		struct venus_broker_slot to_free;
		bool ready_to_free = false;

		pthread_mutex_lock(&dev->lock);
		if (dev->slots[ch].state == VENUS_SLOT_CLOSING) {
			bool guest_done = !dev->guest_seen_ready;
			if (!guest_done && dir != NULL) {
				uint32_t gs = venus_atomic_load_acq(
					&dir->slots[ch].guest_state);
				uint32_t gg = venus_atomic_load_acq(
					&dir->slots[ch].guest_gen);
				if (gs == VENUS_CHAN_GUEST_DETACHED &&
				    gg == dev->slots[ch].generation) {
					guest_done = true;
				}
			}
			if (guest_done) {
				to_free = dev->slots[ch];
				dev->slots[ch].hva = NULL;
				dev->slots[ch].area_id = -1;
				dev->slots[ch].shm_fd = -1;
				dev->slots[ch].iommu_mapped = false;
				dev->slots[ch].state = VENUS_SLOT_ALLOCATING;
				if (dev->closing_slot_count > 0)
					dev->closing_slot_count--;
				ready_to_free = true;
			}
		}
		pthread_mutex_unlock(&dev->lock);

		if (ready_to_free) {
			venus_free_slot_mem(dev, ch, &to_free);
			pthread_mutex_lock(&dev->lock);
			if (dir != NULL) {
				dir->slots[ch].flags = 0;
				dir->slots[ch].bar4_offset = 0;
				dir->slots[ch].shm_size = 0;
				dir->slots[ch].shm_gpa = 0;
				dir->slots[ch].peer_pid = 0;
				dir->slots[ch].peer_uid = 0;
				venus_atomic_store_rel(&dir->slots[ch].host_state,
					VENUS_CHAN_STATE_FREE);
			}
			dev->slots[ch].state = VENUS_SLOT_FREE;
			pthread_mutex_unlock(&dev->lock);
		}
	}
}


static void
venus_disconnect_client_idx(struct venus_pci_dev *dev, int idx)
{
	int fd_to_close = -1;
	bool need_kick = false;
	struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
	struct venus_channel_dir *dir = (hdr != NULL) ? &hdr->channel_dir : NULL;

	pthread_mutex_lock(&dev->lock);
	struct venus_broker_client *c = &dev->clients[idx];
	fd_to_close = c->fd;
	c->fd = -1;
	bool was_attached = c->attached;
	uint32_t ch = c->channel_id;
	uint32_t gen = c->generation;
	c->attached = false;
	c->channel_id = 0;
	c->generation = 0;
	c->granted_flags = 0;

	if (was_attached) {
		if (ch == 0) {
			if (dev->kms_owner_idx == idx)
				dev->kms_owner_idx = -1;
		} else if (ch < VENUS_MAX_CHANNELS &&
		           dev->slots[ch].state == VENUS_SLOT_ACTIVE &&
		           dev->slots[ch].generation == gen) {
			dev->slots[ch].state = VENUS_SLOT_CLOSING;
			dev->closing_slot_count++;
			if (dir != NULL) {
				venus_atomic_store_rel(&dir->slots[ch].host_state,
					VENUS_CHAN_STATE_CLOSING);
				/* Clear bit in active_mask */
				for (;;) {
					uint32_t m = venus_atomic_load_acq(&dir->active_mask);
					uint32_t exp = m;
					if (venus_atomic_cas_acq(&dir->active_mask, &exp,
					    m & ~(1U << ch)))
						break;
				}
			}
			need_kick = true;
		}
	}
	pthread_mutex_unlock(&dev->lock);

	if (fd_to_close >= 0)
		close(fd_to_close);
	if (need_kick) {
		venus_pci_dev_kick_guest(dev);
		venus_reap_closing_slots(dev);
	}
}


static void
venus_handle_attach_req(struct venus_pci_dev *dev, int idx, int cfd,
	const struct venus_ctrl_msg *req)
{
	struct venus_ctrl_msg rsp;
	memset(&rsp, 0, sizeof(rsp));
	rsp.magic = VENUS_CTRL_MAGIC;
	rsp.type = VENUS_CTRL_ATTACH_RSP;
	rsp.area_id = -1;

	/* Reap any detached BAR4 slots before allocating. */
	venus_reap_closing_slots(dev);

	pthread_mutex_lock(&dev->lock);
	struct venus_broker_client *c = &dev->clients[idx];
	if (c->fd != cfd || c->attached) {
		pthread_mutex_unlock(&dev->lock);
		rsp.status = VENUS_ERR_INVALID;
		(void)venus_send_attach_rsp(cfd, &rsp, -1);
		venus_disconnect_client_idx(dev, idx);
		return;
	}
	uint32_t peer_pid = c->peer_pid;
	uint32_t peer_uid = c->peer_uid;

	if (req->channel_class != VENUS_CHAN_CLASS_CLIENT_NORMAL &&
	    req->channel_class != VENUS_CHAN_CLASS_KMS_REALTIME) {
		pthread_mutex_unlock(&dev->lock);
		rsp.status = VENUS_ERR_INVALID;
		(void)venus_send_attach_rsp(cfd, &rsp, -1);
		venus_disconnect_client_idx(dev, idx);
		return;
	}

	uint32_t granted_flags = 0;
	bool want_ch0 = false;
	bool is_internal_power = false;
	if (req->channel_class == VENUS_CHAN_CLASS_KMS_REALTIME) {
		uint32_t my_uid = (uint32_t)geteuid();
		if (peer_uid != 0U && peer_uid != my_uid) {
			pthread_mutex_unlock(&dev->lock);
			rsp.status = VENUS_ERR_PERM;
			(void)venus_send_attach_rsp(cfd, &rsp, -1);
			venus_disconnect_client_idx(dev, idx);
			return;
		}
		if (peer_pid == (uint32_t)getpid()) {
			/*
			 * Internal gpu_microvm power/policy thread always uses an isolated
			 * privileged BAR4 slot so it never races with app_server for ch0.
			 */
			want_ch0 = false;
			is_internal_power = true;
			granted_flags = VENUS_CHAN_FLAG_PRIVILEGED;
		} else if (dev->kms_owner_idx < 0) {
			want_ch0 = true;
			granted_flags = VENUS_CHAN_FLAG_KMS | VENUS_CHAN_FLAG_PRIVILEGED;
		} else {
			pthread_mutex_unlock(&dev->lock);
			rsp.status = VENUS_ERR_PERM;
			(void)venus_send_attach_rsp(cfd, &rsp, -1);
			venus_disconnect_client_idx(dev, idx);
			return;
		}
	}

	if (want_ch0) {
		uint64_t bar2_gpa = pci_device_get_bar_base(dev->pci_dev, 2);
		dev->kms_owner_idx = idx;
		c->attached = true;
		c->channel_id = 0;
		c->generation = dev->slots[0].generation;
		c->granted_flags = granted_flags;
		struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
		if (hdr != NULL) {
			hdr->channel_dir.slots[0].peer_pid = peer_pid;
			hdr->channel_dir.slots[0].peer_uid = peer_uid;
		}
		rsp.status = VENUS_OK;
		rsp.area_id = dev->shm_area_id;
		rsp.shm_size = dev->shm_size;
		rsp.shm_gpa = bar2_gpa;
		rsp.channel_id = 0;
		rsp.channel_class = granted_flags;
		int sfd = dev->shm_fd;
		pthread_mutex_unlock(&dev->lock);
		if (venus_send_attach_rsp(cfd, &rsp, sfd) != VENUS_OK)
			venus_disconnect_client_idx(dev, idx);
		return;
	}

	/*
	 * Reserve the last BAR4 slot (VENUS_MAX_CHANNELS - 1) exclusively for the
	 * internal gpu_microvm power/policy thread so normal clients cannot starve
	 * host suspend/resume or dGPU policy updates.
	 */
	uint32_t ch = 0;
	uint32_t power_slot = VENUS_MAX_CHANNELS - 1U;
	if (is_internal_power && dev->slots[power_slot].state == VENUS_SLOT_FREE) {
		ch = power_slot;
		dev->slots[power_slot].state = VENUS_SLOT_ALLOCATING;
	} else {
		uint32_t limit = is_internal_power ? VENUS_MAX_CHANNELS : power_slot;
		for (uint32_t i = 1; i < limit; i++) {
			if (dev->slots[i].state == VENUS_SLOT_FREE) {
				ch = i;
				dev->slots[i].state = VENUS_SLOT_ALLOCATING;
				break;
			}
		}
	}
	if (ch == 0) {
		pthread_mutex_unlock(&dev->lock);
		rsp.status = VENUS_ERR_NOSPC;
		(void)venus_send_attach_rsp(cfd, &rsp, -1);
		return;
	}

	uint64_t slot_size = dev->client_slot_size;
	uint64_t bar4_base = pci_device_get_bar_base(dev->pci_dev, 4);
	if (bar4_base == 0)
		bar4_base = dev->bar4_gpa;
	uint64_t bar4_offset = (uint64_t)(ch - 1U) * slot_size;
	uint64_t slot_gpa = bar4_base + bar4_offset;
	venus_slot_alloc_cb_t alloc_cb = (dev->slot_alloc_cb != NULL)
		? dev->slot_alloc_cb : venus_posix_slot_alloc;
	pthread_mutex_unlock(&dev->lock);

	/* Allocate isolated per-client SHM outside dev->lock! */
	void *slot_hva = NULL;
	int32_t slot_area = -1;
	int slot_fd = -1;
	bool slot_iommu = false;
	int arc = alloc_cb(dev->opaque, ch, slot_gpa, slot_size,
		&slot_hva, &slot_area, &slot_fd, &slot_iommu);
	if (arc == VENUS_OK) {
		arc = venus_shm_init(slot_hva, slot_size, VENUS_CLIENT_RING_SIZE);
		if (arc != VENUS_OK) {
			struct venus_broker_slot tmp;
			memset(&tmp, 0, sizeof(tmp));
			tmp.hva = slot_hva;
			tmp.gpa = slot_gpa;
			tmp.size = slot_size;
			tmp.area_id = slot_area;
			tmp.shm_fd = slot_fd;
			tmp.iommu_mapped = slot_iommu;
			venus_free_slot_mem(dev, ch, &tmp);
		}
	}

	if (arc != VENUS_OK) {
		pthread_mutex_lock(&dev->lock);
		dev->slots[ch].state = VENUS_SLOT_FREE;
		pthread_mutex_unlock(&dev->lock);
		rsp.status = arc;
		(void)venus_send_attach_rsp(cfd, &rsp, -1);
		return;
	}

	/* Publish active channel into BAR2 Channel Directory. */
	pthread_mutex_lock(&dev->lock);
	if (!dev->ctrl_running || dev->clients[idx].fd != cfd) {
		struct venus_broker_slot tmp;
		memset(&tmp, 0, sizeof(tmp));
		tmp.hva = slot_hva;
		tmp.gpa = slot_gpa;
		tmp.size = slot_size;
		tmp.area_id = slot_area;
		tmp.shm_fd = slot_fd;
		tmp.iommu_mapped = slot_iommu;
		dev->slots[ch].state = VENUS_SLOT_FREE;
		pthread_mutex_unlock(&dev->lock);
		venus_free_slot_mem(dev, ch, &tmp);
		return;
	}

	uint32_t gen = dev->slots[ch].generation + 1U;
	if (gen == 0U)
		gen = 1U;
	dev->slots[ch].state = VENUS_SLOT_ACTIVE;
	dev->slots[ch].generation = gen;
	dev->slots[ch].flags = granted_flags;
	dev->slots[ch].peer_pid = peer_pid;
	dev->slots[ch].peer_uid = peer_uid;
	dev->slots[ch].hva = slot_hva;
	dev->slots[ch].gpa = slot_gpa;
	dev->slots[ch].size = slot_size;
	dev->slots[ch].area_id = slot_area;
	dev->slots[ch].shm_fd = slot_fd;
	dev->slots[ch].iommu_mapped = slot_iommu;

	struct venus_shm_header *hdr = (struct venus_shm_header *)dev->shm_hva;
	if (hdr != NULL) {
		struct venus_channel_slot *ds = &hdr->channel_dir.slots[ch];
		ds->channel_id = ch;
		ds->flags = granted_flags;
		ds->bar4_offset = bar4_offset;
		ds->shm_size = slot_size;
		ds->shm_gpa = slot_gpa;
		ds->peer_pid = peer_pid;
		ds->peer_uid = peer_uid;
		venus_atomic_store_rel(&ds->generation, gen);
		venus_atomic_store_rel(&ds->host_state, VENUS_CHAN_STATE_ACTIVE);
		venus_atomic_fetch_or_acq_rel(&hdr->channel_dir.active_mask,
			(1U << ch));
	}

	dev->clients[idx].attached = true;
	dev->clients[idx].channel_id = ch;
	dev->clients[idx].generation = gen;
	dev->clients[idx].granted_flags = granted_flags;

	rsp.status = VENUS_OK;
	rsp.area_id = slot_area;
	rsp.shm_size = slot_size;
	rsp.shm_gpa = slot_gpa;
	rsp.channel_id = ch;
	rsp.channel_class = granted_flags;
	pthread_mutex_unlock(&dev->lock);

	venus_pci_dev_kick_guest(dev);
	if (venus_send_attach_rsp(cfd, &rsp, slot_fd) != VENUS_OK)
		venus_disconnect_client_idx(dev, idx);
}


static void *
venus_ctrl_server_thread(void *arg)
{
	struct venus_pci_dev *dev = (struct venus_pci_dev *)arg;

	/* Route SIGINT/SIGTERM to the main vCPU thread so shutdown is immediate */
	sigset_t sigmask;
	sigemptyset(&sigmask);
	sigaddset(&sigmask, SIGINT);
	sigaddset(&sigmask, SIGTERM);
	(void)pthread_sigmask(SIG_BLOCK, &sigmask, NULL);

	for (;;) {
		struct pollfd pfds[2 + VENUS_MAX_BROKER_CONNS];
		int client_map[2 + VENUS_MAX_BROKER_CONNS];
		nfds_t nfds = 0;
		int wake_idx = -1;
		int listen_idx = -1;
		uint32_t closing_cnt = 0;

		pthread_mutex_lock(&dev->lock);
		bool running = dev->ctrl_running;
		int wfd = dev->wake_pipe[0];
		int lfd = dev->listen_fd;
		closing_cnt = dev->closing_slot_count;

		if (!running) {
			pthread_mutex_unlock(&dev->lock);
			break;
		}

		if (wfd >= 0) {
			wake_idx = (int)nfds;
			pfds[nfds].fd = wfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			client_map[nfds] = -1;
			nfds++;
		}
		if (lfd >= 0) {
			listen_idx = (int)nfds;
			pfds[nfds].fd = lfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			client_map[nfds] = -1;
			nfds++;
		}
		for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++) {
			if (dev->clients[i].fd >= 0) {
				pfds[nfds].fd = dev->clients[i].fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				client_map[nfds] = (int)i;
				nfds++;
			}
		}
		pthread_mutex_unlock(&dev->lock);

		int poll_ms = (closing_cnt > 0) ? 20 : ((wfd >= 0) ? -1 : 50);
		int rc = poll(pfds, nfds, poll_ms);
		if (closing_cnt > 0)
			venus_reap_closing_slots(dev);
		if (rc <= 0)
			continue;

		if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN) != 0) {
			char drain[32];
			ssize_t dn = read(wfd, drain, sizeof(drain));
			(void)dn;
			venus_reap_closing_slots(dev);
		}

		if (listen_idx >= 0 && (pfds[listen_idx].revents & POLLIN) != 0) {
			int nfd = accept(lfd, NULL, NULL);
			if (nfd >= 0) {
				uint32_t pid = 0, uid = 0;
				if (!venus_get_peer_cred(nfd, &pid, &uid)) {
					close(nfd);
				} else {
					struct timeval tv;
					tv.tv_sec = 1;
					tv.tv_usec = 0;
					(void)setsockopt(nfd, SOL_SOCKET, SO_RCVTIMEO,
						&tv, sizeof(tv));
					(void)setsockopt(nfd, SOL_SOCKET, SO_SNDTIMEO,
						&tv, sizeof(tv));
					(void)fcntl(nfd, F_SETFD, FD_CLOEXEC);

					pthread_mutex_lock(&dev->lock);
					int free_idx = -1;
					if (dev->ctrl_running) {
						for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++) {
							if (dev->clients[i].fd < 0) {
								free_idx = (int)i;
								break;
							}
						}
					}
					if (free_idx >= 0) {
						struct venus_broker_client *nc = &dev->clients[free_idx];
						memset(nc, 0, sizeof(*nc));
						nc->fd = nfd;
						nc->peer_pid = pid;
						nc->peer_uid = uid;
					}
					pthread_mutex_unlock(&dev->lock);
					if (free_idx < 0)
						close(nfd);
				}
			}
		}

		for (nfds_t p = 0; p < nfds; p++) {
			int idx = client_map[p];
			if (idx < 0 || pfds[p].revents == 0)
				continue;

			int cfd = pfds[p].fd;
			if ((pfds[p].revents & (POLLERR | POLLNVAL)) != 0 ||
			    ((pfds[p].revents & POLLHUP) != 0 &&
			     (pfds[p].revents & POLLIN) == 0)) {
				venus_disconnect_client_idx(dev, idx);
				continue;
			}

			/* Non-blocking incremental frame read prevents slowloris DoS */
			struct venus_broker_client *bc = &dev->clients[idx];
			size_t want = sizeof(struct venus_ctrl_msg) - bc->rx_len;
			ssize_t n = recv(cfd, bc->rx_buf + bc->rx_len, want, MSG_DONTWAIT);
			if (n == 0) {
				venus_disconnect_client_idx(dev, idx);
				continue;
			}
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
					continue;
				venus_disconnect_client_idx(dev, idx);
				continue;
			}
			bc->rx_len += (size_t)n;
			if (bc->rx_len < sizeof(struct venus_ctrl_msg))
				continue;

			struct venus_ctrl_msg msg;
			memcpy(&msg, bc->rx_buf, sizeof(msg));
			bc->rx_len = 0;
			if (msg.magic != VENUS_CTRL_MAGIC) {
				venus_disconnect_client_idx(dev, idx);
				continue;
			}

			if (msg.type == VENUS_CTRL_ATTACH_REQ) {
				venus_handle_attach_req(dev, idx, cfd, &msg);
			} else if (msg.type == VENUS_CTRL_KICK_GUEST) {
				pthread_mutex_lock(&dev->lock);
				bool is_attached = (dev->clients[idx].fd == cfd &&
					dev->clients[idx].attached);
				pthread_mutex_unlock(&dev->lock);
				if (is_attached)
					venus_pci_dev_kick_guest(dev);
			}
		}
	}

	return NULL;
}


int
venus_pci_dev_start_ctrl_server(struct venus_pci_dev *dev,
	const char *socket_path)
{
	struct sockaddr_un addr;

	if (dev == NULL)
		return VENUS_ERR_INVALID;
	if (socket_path == NULL || socket_path[0] == '\0')
		socket_path = VENUS_CTRL_DEFAULT_SOCKET;
	if (strlen(socket_path) >= sizeof(addr.sun_path))
		return VENUS_ERR_NAMETOOLONG;

	unlink(socket_path);
	dev->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (dev->listen_fd < 0)
		return venus_from_errno(errno);

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

	mode_t prev_umask = umask(0177);
	int bind_rc = bind(dev->listen_fd, (struct sockaddr *)&addr, sizeof(addr));
	int bind_err = errno;
	umask(prev_umask);
	if (bind_rc < 0) {
		int err = venus_from_errno(bind_err);
		close(dev->listen_fd);
		dev->listen_fd = -1;
		return err;
	}
	(void)chmod(socket_path, 0600);
	if (listen(dev->listen_fd, 16) < 0) {
		int err = venus_from_errno(errno);
		close(dev->listen_fd);
		dev->listen_fd = -1;
		unlink(socket_path);
		return err;
	}
	(void)fcntl(dev->listen_fd, F_SETFD, FD_CLOEXEC);

	if (pipe(dev->wake_pipe) == 0) {
		for (int i = 0; i < 2; i++) {
			int fl = fcntl(dev->wake_pipe[i], F_GETFL, 0);
			if (fl >= 0)
				(void)fcntl(dev->wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
			(void)fcntl(dev->wake_pipe[i], F_SETFD, FD_CLOEXEC);
		}
	} else {
		dev->wake_pipe[0] = -1;
		dev->wake_pipe[1] = -1;
	}

	snprintf(dev->socket_path, sizeof(dev->socket_path), "%s", socket_path);
	pthread_mutex_lock(&dev->lock);
	dev->ctrl_running = true;
	pthread_mutex_unlock(&dev->lock);
	if (pthread_create(&dev->ctrl_thread, NULL, venus_ctrl_server_thread,
		dev) != 0) {
		pthread_mutex_lock(&dev->lock);
		dev->ctrl_running = false;
		pthread_mutex_unlock(&dev->lock);
		if (dev->wake_pipe[0] >= 0) {
			close(dev->wake_pipe[0]);
			dev->wake_pipe[0] = -1;
		}
		if (dev->wake_pipe[1] >= 0) {
			close(dev->wake_pipe[1]);
			dev->wake_pipe[1] = -1;
		}
		close(dev->listen_fd);
		dev->listen_fd = -1;
		unlink(socket_path);
		return VENUS_ERR_AGAIN;
	}
	dev->ctrl_started = true;
	return VENUS_OK;
}


void
venus_pci_dev_stop_ctrl_server(struct venus_pci_dev *dev)
{
	if (dev == NULL)
		return;
	if (dev->ctrl_started) {
		pthread_mutex_lock(&dev->lock);
		dev->ctrl_running = false;
		/*
		 * Immediately signal EOF to all host clients and unblock poll/recv.
		 * Perform shutdown() under dev->lock so ctrl_thread cannot close
		 * and recycle client fds concurrently.
		 */
		for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++) {
			if (dev->clients[i].fd >= 0)
				(void)shutdown(dev->clients[i].fd, SHUT_RDWR);
		}
		if (dev->listen_fd >= 0)
			(void)shutdown(dev->listen_fd, SHUT_RDWR);
		int wfd = dev->wake_pipe[1];
		pthread_mutex_unlock(&dev->lock);

		if (wfd >= 0) {
			char b = 1;
			ssize_t wn = write(wfd, &b, 1);
			(void)wn;
		}
		pthread_join(dev->ctrl_thread, NULL);
		dev->ctrl_started = false;
	}
	pthread_mutex_lock(&dev->lock);
	for (uint32_t i = 0; i < VENUS_MAX_BROKER_CONNS; i++) {
		if (dev->clients[i].fd >= 0) {
			close(dev->clients[i].fd);
			dev->clients[i].fd = -1;
		}
		dev->clients[i].attached = false;
	}
	dev->kms_owner_idx = -1;
	if (dev->listen_fd >= 0) {
		close(dev->listen_fd);
		dev->listen_fd = -1;
	}
	if (dev->wake_pipe[0] >= 0) {
		close(dev->wake_pipe[0]);
		dev->wake_pipe[0] = -1;
	}
	if (dev->wake_pipe[1] >= 0) {
		close(dev->wake_pipe[1]);
		dev->wake_pipe[1] = -1;
	}
	pthread_mutex_unlock(&dev->lock);
	if (dev->socket_path[0] != '\0') {
		struct stat sst;
		if (lstat(dev->socket_path, &sst) == 0 && S_ISSOCK(sst.st_mode)
		    && sst.st_uid == geteuid()) {
			unlink(dev->socket_path);
		}
		dev->socket_path[0] = '\0';
	}
}
