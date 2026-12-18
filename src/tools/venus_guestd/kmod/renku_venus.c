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

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pgtable.h>
#include <linux/types.h>

#define RENKU_VENUS_VENDOR_ID	0x1B36U
#define RENKU_VENUS_DEVICE_ID	0x5645U
#define RENKU_VENUS_MAX_SHM	(512ULL << 20)

struct renku_venus_dev {
	struct pci_dev *pdev;
	phys_addr_t bar2_phys;
	resource_size_t bar2_size;
	struct miscdevice misc;
};

static DEFINE_MUTEX(g_venus_lock);
static struct renku_venus_dev *g_venus_dev;

static int
renku_venus_shm_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct renku_venus_dev *vdev;
	unsigned long req_size;
	unsigned long pgoff_bytes;
	unsigned long pfn;
	int rc;

	(void)filp;

	if (vma->vm_end <= vma->vm_start)
		return -EINVAL;
	req_size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
		return -EINVAL;
	pgoff_bytes = vma->vm_pgoff << PAGE_SHIFT;

	mutex_lock(&g_venus_lock);
	vdev = g_venus_dev;
	if (vdev == NULL || vdev->bar2_size == 0) {
		mutex_unlock(&g_venus_lock);
		return -ENODEV;
	}
	if (pgoff_bytes >= vdev->bar2_size ||
	    req_size > vdev->bar2_size - pgoff_bytes) {
		mutex_unlock(&g_venus_lock);
		return -EINVAL;
	}

	pfn = (vdev->bar2_phys + pgoff_bytes) >> PAGE_SHIFT;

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

static const struct file_operations renku_venus_shm_fops = {
	.owner = THIS_MODULE,
	.mmap = renku_venus_shm_mmap,
};

static int
renku_venus_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct renku_venus_dev *vdev;
	phys_addr_t bar2_phys;
	resource_size_t bar2_size;
	unsigned long bar2_flags;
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

	vdev = kzalloc(sizeof(*vdev), GFP_KERNEL);
	if (vdev == NULL) {
		pci_disable_device(pdev);
		return -ENOMEM;
	}

	vdev->pdev = pdev;
	vdev->bar2_phys = bar2_phys;
	vdev->bar2_size = bar2_size;
	vdev->misc.minor = MISC_DYNAMIC_MINOR;
	vdev->misc.name = "renku_venus_shm";
	vdev->misc.fops = &renku_venus_shm_fops;
	vdev->misc.mode = 0660;

	mutex_lock(&g_venus_lock);
	if (g_venus_dev != NULL) {
		mutex_unlock(&g_venus_lock);
		kfree(vdev);
		pci_disable_device(pdev);
		return -EBUSY;
	}
	rc = misc_register(&vdev->misc);
	if (rc != 0) {
		mutex_unlock(&g_venus_lock);
		kfree(vdev);
		pci_disable_device(pdev);
		return rc;
	}
	g_venus_dev = vdev;
	mutex_unlock(&g_venus_lock);

	pci_set_drvdata(pdev, vdev);
	dev_info(&pdev->dev,
		"BAR2 SHM %llu MiB at %pa exposed via /dev/renku_venus_shm (WB)\n",
		(unsigned long long)(bar2_size >> 20), &bar2_phys);
	return 0;
}

static void
renku_venus_remove(struct pci_dev *pdev)
{
	struct renku_venus_dev *vdev = pci_get_drvdata(pdev);

	if (vdev != NULL) {
		mutex_lock(&g_venus_lock);
		if (g_venus_dev == vdev)
			g_venus_dev = NULL;
		misc_deregister(&vdev->misc);
		mutex_unlock(&g_venus_lock);
		kfree(vdev);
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
