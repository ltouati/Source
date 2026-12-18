// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * RenkuOS Reverse-Venus PCI BAR2 Write-Back (WB) Shared Memory Linux driver.
 *
 * Inside the RenkuOS NVMM GPU microVM, BAR2 of the virtual Renku Venus PCI
 * device (1B36:5645) is backed by regular host RAM mapped WB in EPT/NPT.
 * Linux sysfs resource2 / resource2_wc forces UC- / WC PAT attributes for
 * PCI MMIO ranges, making guest ring reads uncached and 720p+ pixel writes
 * ~100 MB/s under nested NPT. This driver exposes /dev/renku_venus_shm with
 * explicit WB (pgprot_writeback) mappings so both host and guest access the
 * shared ring and pixel arena at full hardware-coherent cached RAM speed.
 */

#include <linux/anon_inodes.h>
#include <linux/atomic.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pgtable.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define RENKU_VENUS_VENDOR_ID	0x1B36U
#define RENKU_VENUS_DEVICE_ID	0x5645U
#define RENKU_VENUS_MAX_SHM	(512ULL << 20)

#define RENKU_VENUS_IOC_MAGIC	'V'

struct renku_venus_export_slice {
	__u64 offset;	/* byte offset in /dev/renku_venus_shm (BAR2 or BAR2+BAR4) */
	__u64 size;	/* page-aligned byte length (> 0) */
	__u32 flags;	/* reserved, must be 0 */
	__s32 fd;	/* out: anon_inode O_RDWR|O_CLOEXEC fd */
};

#define RENKU_VENUS_IOC_EXPORT_SLICE \
	_IOWR(RENKU_VENUS_IOC_MAGIC, 1, struct renku_venus_export_slice)

struct renku_venus_dev {
	struct kref refcount;
	struct pci_dev *pdev;
	phys_addr_t bar2_phys;
	resource_size_t bar2_size;
	phys_addr_t bar4_phys;
	resource_size_t bar4_size;
	struct miscdevice misc;
	wait_queue_head_t wq;
	atomic_t irq_seq;
	atomic_t removed;
	int irq;
	bool irq_enabled;
};

struct renku_venus_file {
	struct renku_venus_dev *vdev;
	atomic_t last_seq;
};

static DEFINE_MUTEX(g_venus_lock);
static struct renku_venus_dev *g_venus_dev;

static void
renku_venus_dev_release(struct kref *kref)
{
	struct renku_venus_dev *vdev = container_of(kref,
		struct renku_venus_dev, refcount);

	kfree(vdev);
}

static irqreturn_t
renku_venus_isr(int irq, void *opaque)
{
	struct renku_venus_dev *vdev = opaque;

	(void)irq;
	atomic_inc(&vdev->irq_seq);
	wake_up_interruptible(&vdev->wq);
	return IRQ_HANDLED;
}

static int
renku_venus_shm_open(struct inode *inode, struct file *filp)
{
	struct renku_venus_dev *vdev;
	struct renku_venus_file *vf;

	(void)inode;
	mutex_lock(&g_venus_lock);
	vdev = g_venus_dev;
	if (vdev == NULL || atomic_read(&vdev->removed) != 0) {
		mutex_unlock(&g_venus_lock);
		return -ENODEV;
	}
	kref_get(&vdev->refcount);
	mutex_unlock(&g_venus_lock);

	vf = kzalloc(sizeof(*vf), GFP_KERNEL);
	if (vf == NULL) {
		kref_put(&vdev->refcount, renku_venus_dev_release);
		return -ENOMEM;
	}
	vf->vdev = vdev;
	atomic_set(&vf->last_seq, atomic_read(&vdev->irq_seq));
	filp->private_data = vf;
	return 0;
}

static int
renku_venus_shm_release(struct inode *inode, struct file *filp)
{
	struct renku_venus_file *vf = filp->private_data;

	(void)inode;
	if (vf != NULL) {
		kref_put(&vf->vdev->refcount, renku_venus_dev_release);
		kfree(vf);
		filp->private_data = NULL;
	}
	return 0;
}

static ssize_t
renku_venus_shm_read(struct file *filp, char __user *buf, size_t len,
	loff_t *ppos)
{
	struct renku_venus_file *vf = filp->private_data;
	struct renku_venus_dev *vdev;
	u32 last_seq;
	u32 cur_seq;

	(void)ppos;
	if (len < sizeof(u32))
		return -EINVAL;
	if (vf == NULL || vf->vdev == NULL)
		return -ENODEV;

	vdev = vf->vdev;
	if (atomic_read(&vdev->removed) != 0)
		return -ENODEV;

	last_seq = (u32)atomic_read(&vf->last_seq);
	cur_seq = (u32)atomic_read(&vdev->irq_seq);
	if (cur_seq == last_seq) {
		if ((filp->f_flags & O_NONBLOCK) != 0)
			return -EAGAIN;
		if (wait_event_interruptible(vdev->wq,
		    atomic_read(&vdev->removed) != 0 ||
		    (u32)atomic_read(&vdev->irq_seq) != last_seq) != 0)
			return -ERESTARTSYS;
		if (atomic_read(&vdev->removed) != 0)
			return -ENODEV;
		cur_seq = (u32)atomic_read(&vdev->irq_seq);
	}

	atomic_set(&vf->last_seq, (int)cur_seq);
	if (copy_to_user(buf, &cur_seq, sizeof(cur_seq)) != 0)
		return -EFAULT;
	return sizeof(cur_seq);
}

static __poll_t
renku_venus_shm_poll(struct file *filp, poll_table *wait)
{
	struct renku_venus_file *vf = filp->private_data;
	struct renku_venus_dev *vdev;
	u32 last_seq;

	if (vf == NULL || vf->vdev == NULL)
		return EPOLLERR | EPOLLHUP;

	vdev = vf->vdev;
	if (atomic_read(&vdev->removed) != 0)
		return EPOLLERR | EPOLLHUP;

	poll_wait(filp, &vdev->wq, wait);
	if (atomic_read(&vdev->removed) != 0)
		return EPOLLERR | EPOLLHUP;

	last_seq = (u32)atomic_read(&vf->last_seq);
	if ((u32)atomic_read(&vdev->irq_seq) != last_seq)
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static int
renku_venus_shm_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct renku_venus_file *vf = filp->private_data;
	struct renku_venus_dev *vdev;
	unsigned long req_size;
	unsigned long pgoff_bytes;
	unsigned long pfn;
	int rc;

	if (vf == NULL || vf->vdev == NULL)
		return -ENODEV;
	if (vma->vm_end <= vma->vm_start)
		return -EINVAL;
	if ((vma->vm_flags & (VM_WRITE | VM_SHARED)) == VM_WRITE)
		return -EINVAL;
	req_size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
		return -EINVAL;
	pgoff_bytes = vma->vm_pgoff << PAGE_SHIFT;

	mutex_lock(&g_venus_lock);
	vdev = vf->vdev;
	if (atomic_read(&vdev->removed) != 0 || vdev->bar2_size == 0) {
		mutex_unlock(&g_venus_lock);
		return -ENODEV;
	}
	if (pgoff_bytes < vdev->bar2_size) {
		if (req_size > vdev->bar2_size - pgoff_bytes) {
			mutex_unlock(&g_venus_lock);
			return -EINVAL;
		}
		pfn = (vdev->bar2_phys + pgoff_bytes) >> PAGE_SHIFT;
	} else if (vdev->bar4_size > 0) {
		unsigned long bar4_off = pgoff_bytes - (unsigned long)vdev->bar2_size;
		if (bar4_off >= vdev->bar4_size ||
		    req_size > vdev->bar4_size - bar4_off) {
			mutex_unlock(&g_venus_lock);
			return -EINVAL;
		}
		pfn = (vdev->bar4_phys + bar4_off) >> PAGE_SHIFT;
	} else {
		mutex_unlock(&g_venus_lock);
		return -EINVAL;
	}

	/*
	 * Map BAR2 with hardware-coherent Write-Back (WB) caching.
	 * Standard mmap vma->vm_page_prot already uses _PAGE_CACHE_MODE_WB;
	 * explicitly clear x86 cache-mode bits where available so WB is
	 * guaranteed, and avoid ioremap() on BAR2 so x86 PAT reserves WB.
	 */
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
#ifdef _PAGE_CACHE_MASK
	vma->vm_page_prot = __pgprot(
		(pgprot_val(vma->vm_page_prot) & ~_PAGE_CACHE_MASK)
		| cachemode2protval(_PAGE_CACHE_MODE_WB));
#endif

	rc = remap_pfn_range(vma, vma->vm_start, pfn, req_size,
		vma->vm_page_prot);
	mutex_unlock(&g_venus_lock);
	return rc;
}

struct renku_venus_slice {
	struct renku_venus_dev *vdev;
	phys_addr_t phys_base;
	size_t size;
};

static int
renku_venus_slice_release(struct inode *inode, struct file *filp)
{
	struct renku_venus_slice *slice = filp->private_data;

	(void)inode;
	if (slice != NULL) {
		kref_put(&slice->vdev->refcount, renku_venus_dev_release);
		kfree(slice);
		filp->private_data = NULL;
	}
	return 0;
}

static loff_t
renku_venus_slice_llseek(struct file *filp, loff_t offset, int whence)
{
	struct renku_venus_slice *slice = filp->private_data;

	if (slice == NULL)
		return -ENODEV;
	return fixed_size_llseek(filp, offset, whence, (loff_t)slice->size);
}

static int
renku_venus_slice_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct renku_venus_slice *slice = filp->private_data;
	struct renku_venus_dev *vdev;
	unsigned long req_size;
	unsigned long pgoff_bytes;
	unsigned long pfn;
	int rc;

	if (slice == NULL || slice->vdev == NULL)
		return -ENODEV;
	if (vma->vm_end <= vma->vm_start)
		return -EINVAL;
	if ((vma->vm_flags & (VM_WRITE | VM_SHARED)) == VM_WRITE)
		return -EINVAL;
	req_size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
		return -EINVAL;
	pgoff_bytes = vma->vm_pgoff << PAGE_SHIFT;
	if (pgoff_bytes >= slice->size || req_size > slice->size - pgoff_bytes)
		return -EINVAL;

	mutex_lock(&g_venus_lock);
	vdev = slice->vdev;
	if (atomic_read(&vdev->removed) != 0) {
		mutex_unlock(&g_venus_lock);
		return -ENODEV;
	}
	pfn = (slice->phys_base + pgoff_bytes) >> PAGE_SHIFT;
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
#ifdef _PAGE_CACHE_MASK
	vma->vm_page_prot = __pgprot(
		(pgprot_val(vma->vm_page_prot) & ~_PAGE_CACHE_MASK)
		| cachemode2protval(_PAGE_CACHE_MODE_WB));
#endif
	rc = remap_pfn_range(vma, vma->vm_start, pfn, req_size,
		vma->vm_page_prot);
	mutex_unlock(&g_venus_lock);
	return rc;
}

static const struct file_operations renku_venus_slice_fops = {
	.owner = THIS_MODULE,
	.release = renku_venus_slice_release,
	.llseek = renku_venus_slice_llseek,
	.mmap = renku_venus_slice_mmap,
};

static long
renku_venus_shm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct renku_venus_file *vf = filp->private_data;
	struct renku_venus_dev *vdev;
	struct renku_venus_export_slice req;
	struct renku_venus_slice *slice;
	phys_addr_t phys_base;
	int fd;

	if (cmd != RENKU_VENUS_IOC_EXPORT_SLICE)
		return -ENOTTY;
	if (vf == NULL || vf->vdev == NULL)
		return -ENODEV;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)) != 0)
		return -EFAULT;
	if (req.flags != 0 || req.size == 0 ||
	    (req.offset & (PAGE_SIZE - 1)) != 0 ||
	    (req.size & (PAGE_SIZE - 1)) != 0 ||
	    req.size > RENKU_VENUS_MAX_SHM)
		return -EINVAL;

	mutex_lock(&g_venus_lock);
	vdev = vf->vdev;
	if (atomic_read(&vdev->removed) != 0 || vdev->bar2_size == 0) {
		mutex_unlock(&g_venus_lock);
		return -ENODEV;
	}
	if (req.offset < vdev->bar2_size) {
		if (req.size > vdev->bar2_size - req.offset) {
			mutex_unlock(&g_venus_lock);
			return -EINVAL;
		}
		phys_base = vdev->bar2_phys + (phys_addr_t)req.offset;
	} else if (vdev->bar4_size > 0) {
		u64 bar4_off = req.offset - (u64)vdev->bar2_size;
		if (bar4_off >= vdev->bar4_size ||
		    req.size > vdev->bar4_size - bar4_off) {
			mutex_unlock(&g_venus_lock);
			return -EINVAL;
		}
		phys_base = vdev->bar4_phys + (phys_addr_t)bar4_off;
	} else {
		mutex_unlock(&g_venus_lock);
		return -EINVAL;
	}
	kref_get(&vdev->refcount);
	mutex_unlock(&g_venus_lock);

	slice = kzalloc(sizeof(*slice), GFP_KERNEL);
	if (slice == NULL) {
		kref_put(&vdev->refcount, renku_venus_dev_release);
		return -ENOMEM;
	}
	slice->vdev = vdev;
	slice->phys_base = phys_base;
	slice->size = (size_t)req.size;

	struct file *file;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		kref_put(&vdev->refcount, renku_venus_dev_release);
		kfree(slice);
		return fd;
	}

	file = anon_inode_getfile("renku_venus_slice", &renku_venus_slice_fops,
		slice, O_RDWR | O_CLOEXEC);
	if (IS_ERR(file)) {
		put_unused_fd(fd);
		kref_put(&vdev->refcount, renku_venus_dev_release);
		kfree(slice);
		return PTR_ERR(file);
	}

	req.fd = fd;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)) != 0) {
		put_unused_fd(fd);
		fput(file);
		return -EFAULT;
	}

	fd_install(fd, file);
	return 0;
}

static const struct file_operations renku_venus_shm_fops = {
	.owner = THIS_MODULE,
	.open = renku_venus_shm_open,
	.release = renku_venus_shm_release,
	.read = renku_venus_shm_read,
	.poll = renku_venus_shm_poll,
	.mmap = renku_venus_shm_mmap,
	.unlocked_ioctl = renku_venus_shm_ioctl,
};

static int
renku_venus_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct renku_venus_dev *vdev;
	phys_addr_t bar2_phys;
	resource_size_t bar2_size;
	unsigned long bar2_flags;
	phys_addr_t bar4_phys = 0;
	resource_size_t bar4_size = 0;
	unsigned long bar4_flags;
	int rc;

	(void)id;

	rc = pci_enable_device(pdev);
	if (rc != 0)
		return rc;

	bar2_flags = pci_resource_flags(pdev, 2);
	bar2_phys = pci_resource_start(pdev, 2);
	bar2_size = pci_resource_len(pdev, 2);
	if ((bar2_flags & IORESOURCE_MEM) == 0 || bar2_phys == 0 ||
	    (bar2_phys & (PAGE_SIZE - 1)) != 0 ||
	    bar2_size < PAGE_SIZE || bar2_size > RENKU_VENUS_MAX_SHM) {
		dev_err(&pdev->dev, "invalid BAR2 resource (phys=%pa size=%pa)\n",
			&bar2_phys, &bar2_size);
		pci_disable_device(pdev);
		return -EINVAL;
	}

	bar4_flags = pci_resource_flags(pdev, 4);
	bar4_phys = pci_resource_start(pdev, 4);
	bar4_size = pci_resource_len(pdev, 4);
	if ((bar4_flags & IORESOURCE_MEM) == 0 || bar4_phys == 0 ||
	    (bar4_phys & (PAGE_SIZE - 1)) != 0 ||
	    bar4_size < PAGE_SIZE || bar4_size > RENKU_VENUS_MAX_SHM) {
		bar4_phys = 0;
		bar4_size = 0;
	}

	vdev = kzalloc(sizeof(*vdev), GFP_KERNEL);
	if (vdev == NULL) {
		pci_disable_device(pdev);
		return -ENOMEM;
	}

	kref_init(&vdev->refcount);
	vdev->pdev = pdev;
	vdev->bar2_phys = bar2_phys;
	vdev->bar2_size = bar2_size;
	vdev->bar4_phys = bar4_phys;
	vdev->bar4_size = bar4_size;
	vdev->irq = -1;
	init_waitqueue_head(&vdev->wq);
	atomic_set(&vdev->irq_seq, 0);
	atomic_set(&vdev->removed, 0);
	vdev->misc.minor = MISC_DYNAMIC_MINOR;
	vdev->misc.name = "renku_venus_shm";
	vdev->misc.fops = &renku_venus_shm_fops;
	vdev->misc.mode = 0600;

	pci_set_master(pdev);
	if (pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI) == 1) {
		int irq = pci_irq_vector(pdev, 0);
		if (request_irq(irq, renku_venus_isr, 0, "renku_venus", vdev) == 0) {
			vdev->irq = irq;
			vdev->irq_enabled = true;
		} else {
			pci_free_irq_vectors(pdev);
		}
	}

	mutex_lock(&g_venus_lock);
	if (g_venus_dev != NULL) {
		mutex_unlock(&g_venus_lock);
		if (vdev->irq_enabled) {
			free_irq(vdev->irq, vdev);
			pci_free_irq_vectors(pdev);
		}
		kref_put(&vdev->refcount, renku_venus_dev_release);
		pci_disable_device(pdev);
		return -EBUSY;
	}
	g_venus_dev = vdev;
	mutex_unlock(&g_venus_lock);

	rc = misc_register(&vdev->misc);
	if (rc != 0) {
		mutex_lock(&g_venus_lock);
		if (g_venus_dev == vdev)
			g_venus_dev = NULL;
		atomic_set(&vdev->removed, 1);
		mutex_unlock(&g_venus_lock);
		if (vdev->irq_enabled) {
			free_irq(vdev->irq, vdev);
			pci_free_irq_vectors(pdev);
		}
		kref_put(&vdev->refcount, renku_venus_dev_release);
		pci_disable_device(pdev);
		return rc;
	}

	pci_set_drvdata(pdev, vdev);
	dev_info(&pdev->dev,
		"BAR2 SHM %llu MiB at %pa, BAR4 %llu MiB at %pa via /dev/renku_venus_shm (WB, msi_irq=%d)\n",
		(unsigned long long)(bar2_size >> 20), &bar2_phys,
		(unsigned long long)(bar4_size >> 20), &bar4_phys, vdev->irq);
	return 0;
}

static void
renku_venus_remove(struct pci_dev *pdev)
{
	struct renku_venus_dev *vdev = pci_get_drvdata(pdev);

	if (vdev != NULL) {
		mutex_lock(&g_venus_lock);
		atomic_set(&vdev->removed, 1);
		if (g_venus_dev == vdev)
			g_venus_dev = NULL;
		mutex_unlock(&g_venus_lock);

		wake_up_interruptible_all(&vdev->wq);
		misc_deregister(&vdev->misc);
		if (vdev->irq_enabled) {
			free_irq(vdev->irq, vdev);
			pci_free_irq_vectors(pdev);
		}
		kref_put(&vdev->refcount, renku_venus_dev_release);
	}
	pci_disable_device(pdev);
}

static const struct pci_device_id renku_venus_ids[] = {
	{ PCI_DEVICE(RENKU_VENUS_VENDOR_ID, RENKU_VENUS_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, renku_venus_ids);

static struct pci_driver renku_venus_driver = {
	.name = "renku_venus",
	.id_table = renku_venus_ids,
	.probe = renku_venus_probe,
	.remove = renku_venus_remove,
};

module_pci_driver(renku_venus_driver);

MODULE_AUTHOR("RenkuOS Contributors");
MODULE_DESCRIPTION("RenkuOS Reverse-Venus PCI BAR2 Write-Back SHM driver");
MODULE_LICENSE("Dual MIT/GPL");
