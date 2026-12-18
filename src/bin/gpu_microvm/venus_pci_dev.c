/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "venus_pci_dev.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
venus_notify_host_client_locked(struct venus_pci_dev *dev)
{
	if (dev->client_fd < 0)
		return;

	struct venus_ctrl_msg ev;
	memset(&ev, 0, sizeof(ev));
	ev.magic = VENUS_CTRL_MAGIC;
	ev.type = VENUS_CTRL_GUEST_EVENT;
	(void)send(dev->client_fd, &ev, sizeof(ev), MSG_DONTWAIT | MSG_NOSIGNAL);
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
	dev->msi_cb = msi_cb;
	dev->intx_cb = intx_cb;
	dev->opaque = opaque;
	dev->listen_fd = -1;
	dev->client_fd = -1;
	dev->wake_pipe[0] = -1;
	dev->wake_pipe[1] = -1;
	dev->status = VENUS_STATUS_HOST_READY;
	dev->features = VENUS_FEAT_VIRGL_VENUS | VENUS_FEAT_VULKAN_DIRECT
		| VENUS_FEAT_BLOB_ZERO_COPY | VENUS_FEAT_TIMELINE_FENCE
		| VENUS_FEAT_PRESENT_BLIT | VENUS_FEAT_MSI;
	dev->irq_mask = VENUS_IRQ_H2G_RING;
	pthread_mutex_init(&dev->lock, NULL);

	rc = venus_shm_init(shm_hva, shm_size, VENUS_DEFAULT_RING_SIZE);
	if (rc < 0)
		return rc;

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

	pci_device_enable_msi_cap(dev->pci_dev);
	return 0;
}


void
venus_pci_dev_destroy(struct venus_pci_dev *dev)
{
	if (dev == NULL)
		return;
	venus_pci_dev_stop_ctrl_server(dev);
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
				venus_update_intx_locked(dev);
			} else {
				dev->status = (dev->status & VENUS_STATUS_HOST_READY)
					| (val & (VENUS_STATUS_GUEST_READY | VENUS_STATUS_ERROR));
			}
			break;

		case VENUS_REG_DOORBELL_G2H:
			dev->g2h_doorbell_count++;
			venus_notify_host_client_locked(dev);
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

	if (shm_fd >= 0) {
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
		n = sendmsg(fd, &msgh, MSG_NOSIGNAL);
	} while (n < 0 && errno == EINTR);
	return (n == (ssize_t)sizeof(*rsp)) ? VENUS_OK : venus_from_errno(errno);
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
		struct pollfd pfds[3];
		nfds_t nfds = 0;
		int wake_idx = -1;
		int listen_idx = -1;
		int client_idx = -1;

		pthread_mutex_lock(&dev->lock);
		bool running = dev->ctrl_running;
		int wfd = dev->wake_pipe[0];
		int lfd = dev->listen_fd;
		int cfd = dev->client_fd;
		pthread_mutex_unlock(&dev->lock);

		if (!running)
			break;

		if (wfd >= 0) {
			wake_idx = (int)nfds;
			pfds[nfds].fd = wfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		if (lfd >= 0) {
			listen_idx = (int)nfds;
			pfds[nfds].fd = lfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		if (cfd >= 0) {
			client_idx = (int)nfds;
			pfds[nfds].fd = cfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		int rc = poll(pfds, nfds, (wfd >= 0) ? -1 : 50);
		if (rc <= 0)
			continue;

		if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN) != 0) {
			char drain[16];
			ssize_t dn = read(wfd, drain, sizeof(drain));
			(void)dn;
			continue;
		}

		if (listen_idx >= 0 && (pfds[listen_idx].revents & POLLIN) != 0) {
			int nfd = accept(lfd, NULL, NULL);
			if (nfd >= 0) {
				struct timeval tv;
				tv.tv_sec = 1;
				tv.tv_usec = 0;
				(void)setsockopt(nfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
				pthread_mutex_lock(&dev->lock);
				if (!dev->ctrl_running) {
					pthread_mutex_unlock(&dev->lock);
					close(nfd);
					break;
				}
				if (dev->client_fd >= 0)
					close(dev->client_fd);
				dev->client_fd = nfd;
				pthread_mutex_unlock(&dev->lock);
			}
			/* Skip stale client_idx since old cfd may have just been closed. */
			continue;
		}

		if (client_idx >= 0 && pfds[client_idx].revents != 0) {
			struct venus_ctrl_msg msg;
			ssize_t n = recv(cfd, &msg, sizeof(msg), MSG_WAITALL);
			if (n != (ssize_t)sizeof(msg)) {
				pthread_mutex_lock(&dev->lock);
				if (dev->client_fd == cfd) {
					close(dev->client_fd);
					dev->client_fd = -1;
				}
				pthread_mutex_unlock(&dev->lock);
				continue;
			}
			if (msg.magic != VENUS_CTRL_MAGIC)
				continue;

			if (msg.type == VENUS_CTRL_ATTACH_REQ) {
				struct venus_ctrl_msg rsp;
				memset(&rsp, 0, sizeof(rsp));
				rsp.magic = VENUS_CTRL_MAGIC;
				rsp.type = VENUS_CTRL_ATTACH_RSP;
				rsp.status = 0;
				rsp.area_id = dev->shm_area_id;
				rsp.shm_size = dev->shm_size;
				rsp.shm_gpa = pci_device_get_bar_base(dev->pci_dev, 2);
				(void)venus_send_attach_rsp(cfd, &rsp, dev->shm_fd);
			} else if (msg.type == VENUS_CTRL_KICK_GUEST) {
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
	if (listen(dev->listen_fd, 4) < 0) {
		int err = venus_from_errno(errno);
		close(dev->listen_fd);
		dev->listen_fd = -1;
		unlink(socket_path);
		return err;
	}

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
		 * Immediately signal EOF to host clients and unblock poll/recv.
		 * Perform shutdown() under dev->lock so ctrl_thread cannot close
		 * and recycle client_fd concurrently.
		 */
		if (dev->client_fd >= 0)
			(void)shutdown(dev->client_fd, SHUT_RDWR);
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
	if (dev->client_fd >= 0) {
		close(dev->client_fd);
		dev->client_fd = -1;
	}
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
		unlink(dev->socket_path);
		dev->socket_path[0] = '\0';
	}
}
