# Reverse Venus GPU MicroVM Stack

## Overview

RenkuOS uses an inverted GPU virtualization model ("Reverse Venus") to run
modern Vulkan/OpenGL stacks on top of the NVMM hypervisor without re-implementing
Intel, AMD, and NVIDIA kernel DRM drivers in RenkuOS:

```text
RenkuOS Host App (venus_preview / Mesa Venus ICD + Zink)
        │  clone_area() zero-copy BAR2 SHM + Unix control socket
        ▼
gpu_microvm (minimal NVMM VMM on RenkuOS)
        │  NVMM EPT/RVI + PCI 00:01.0 (BAR0 doorbell, BAR2 SHM) + vLAPIC MSI
        ▼
Lightweight Linux Guest (venus_guestd)
        │  virglrenderer (VIRGL_RENDERER_VENUS) / Vulkan 1.3 (lavapipe -> hw GPU)
        ▼
Rendered Frames / Command Stream Replies (zero-copy BAR2 SHM)
```

## Components

| Component | Path | Role |
|---|---|---|
| Wire Protocol & SPSC Ring | `headers/private/graphics/venus/` | Lock-free cacheline-aligned H2G/G2H rings, BAR0 register map, coalescing page arena |
| Host Client Library | `src/libs/venus/` (`libvenus_transport.so`) | Clones BAR2 `B_CLONEABLE_AREA` zero-copy, manages blobs, submits CS/fences/presents |
| Minimal NVMM VMM | `src/bin/gpu_microvm/` | Direct 64-bit Linux `bzImage` boot, ACPI MADT, UART 16550, PCI Type-1 + MSI, `renku-venus` PCI device |
| Linux Guest Daemon | `src/tools/venus_guestd/` | Attaches to PCI `1b36:5645` (or `--loopback`), runs `virglrenderer` Venus + Vulkan 1.3 (`lavapipe`) |
| Host Preview / Smoke Test | `src/bin/venus_preview/` | Displays guest-rendered frames in a RenkuOS `BWindow`/`BBitmap` or verifies CRC32 in `--headless` mode |
| Unit & E2E Tests | `src/tests/libs/venus/` | Ring stress, arena, UART, PCI/MSI, Linux boot/ACPI, and end-to-end `lavapipe` integration tests |

## Zero-Copy Memory Sharing (No Kernel Changes Required)

`gpu_microvm` maps PCI BAR2 (`0xD0000000`, default 64 MiB) with a dedicated
`nvmm_hva_map()` + `nvmm_gpa_map()` pair and calls
`set_area_protection(area_for(shm_hva), B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA)`.
RenkuOS host clients receive `area_id` over `/tmp/renku-venus.sock` and call
`clone_area()` to map the exact same `VMCache` physical pages directly into
their own address space.

## Bring-Up & Testing

### 1. Host Loopback & ASan/UBSan Verification (Linux Dev Host)

```sh
make -C src/tools/venus_guestd
gcc -O1 -g -fsanitize=address,undefined -Wall -Wextra -std=c11 \
    -Iheaders/private -Isrc/bin/gpu_microvm \
    src/tests/libs/venus/venus_transport_test.c \
    src/libs/venus/venus_client.c \
    src/bin/gpu_microvm/linux_boot.c \
    src/bin/gpu_microvm/pci_bus.c \
    src/bin/gpu_microvm/uart16550.c \
    src/bin/gpu_microvm/venus_pci_dev.c \
    -lpthread -o /tmp/venus_transport_test
/tmp/venus_transport_test --guestd src/tools/venus_guestd/venus_guestd
```

### 2. Building the Linux MicroVM Initramfs

```sh
src/tools/venus_guestd/build-guest-initramfs.sh /tmp/venus-guest-initramfs.cpio.gz
```

### 3. Running Inside RenkuOS (QEMU Nested Virtualization or Bare Metal)

Boot RenkuOS with nested virtualization enabled (e.g. QEMU `-cpu host,+vmx` or
`-cpu host,+svm` with `-enable-kvm`), then inside RenkuOS:

```sh
# Terminal 1: Launch the Linux GPU microVM
gpu_microvm --kernel /boot/home/bzImage \
            --initrd /boot/home/venus-guest-initramfs.cpio.gz \
            --mem 512 --shm 64

# Terminal 2: Verify end-to-end rendering
venus_preview --headless --frames 10
# Or open a native RenkuOS window:
venus_preview --width 640 --height 480
```

---

## Milestone 2: Intel VT-d (`DMAR`) & VFIO-Lite PCIe Passthrough

To pass a real physical PCIe GPU (or validation PCIe device) into the Linux
microVM safely, `nvmm` includes an Intel VT-d DMA remapping driver and a
VFIO-lite PCI passthrough layer:

| Component | Path | Role |
|---|---|---|
| Pure VT-d Spec & Validation Engine | `src/add-ons/kernel/drivers/nvmm/nvmm_vtd_logic.h` | ACPI `DMAR` parser (multi-DRHD, PCI endpoint scopes, `INCLUDE_PCI_ALL`, `RMRR`), CAP/ECAP/FRCD decoding, Root/Context entry encoding, 3-/4-level `SLPT`, BAR ownership & config-write sanitizers |
| Kernel Intel VT-d Driver | `src/add-ons/kernel/drivers/nvmm/nvmm_vtd.cpp` | Maps DRHD registers, pre-populates Pass-Through (`TT=10`, `DID=1`) context entries for all host buses before enabling `GCMD.TE`, performs `clflush`/`WBF`/`CCMD`/`IOTLB` flushes, logs DMA faults |
| VFIO-Lite Passthrough & Fast MSI | `src/add-ons/kernel/drivers/nvmm/nvmm_vfio.cpp` | Reserves PCI devices via `pci->reserve_device()`, performs PCIe FLR reset, pins guest RAM via `lock_memory_etc()` into VT-d SLPT, validates BAR ownership, forwards host MSI/MSI-X directly to `nvmm_vlapic_msi_inject()` in ISR context |
| Direct EPT/RVI MMIO (`UC`/`WC`) | `src/add-ons/kernel/drivers/nvmm/nvmm_haiku.cpp` | `os_vmspace_map_mmio()` / `os_vmspace_unmap_mmio()` using `VMCacheFactory::CreateDeviceCache` with `B_WRITE_COMBINING_MEMORY` (VRAM BARs) or `B_UNCACHED_MEMORY` (MMIO registers) |
| Userspace ABI (`libnvmm`) | `headers/libs/nvmm/nvmm.h`, `src/libs/nvmm/libnvmm.c` | `nvmm_iommu_info()`, `nvmm_pci_{attach,detach,config,reset,msi_map,msi_unmap}()`, `nvmm_gpa_{map,unmap}_mmio()`, `nvmm_iommu_{map,unmap}()` |
| VMM Integration | `src/bin/gpu_microvm/` | Repeatable `-p / --passthrough BB:DD.F` (up to 4 devices), 32-bit (`0xE0000000+`) and 64-bit high-MMIO (`0x200000000+`, ReBAR-ready) BAR placement, MSI config-write forwarding |
| Unit Tests | `src/tests/add-ons/kernel/drivers/nvmm/h_vtd_pt_test.c` | Host ASan/UBSan tests for DMAR parsing, CAP/ECAP/FRCD decoding, 3-/4-level SLPT, BAR validation, and config write filtering |

### Safety Guarantees

- **Host DMA safety**: `nvmm_vtd.cpp` refuses to enable `GCMD.TE` on any DRHD
  unit lacking `ECAP.PT` (Pass-Through) support, and pre-populates Pass-Through
  (`TT=10`, `DID=1`) context entries for all 256 buses before setting `TE=1`,
  ensuring host boot disks, USB, and NICs continue operating without DMA faults.
- **DMA isolation**: `nvmm_pt_pci_attach()` requires an active VT-d domain,
  claims exclusive PCI ownership via `reserve_device()`, runs PCIe FLR before
  attaching, and maps only explicitly pinned VM RAM ranges into the VM's SLPT.
- **Physical address containment**: `nvmm_pt_gpa_map_mmio()` only permits
  mapping physical ranges contained within an attached device's own PCI BARs,
  only permits `NVMM_MMIO_WC` on prefetchable BARs, and rejects GPA overlaps
  with guest RAM or existing MMIO regions.
- **Teardown ordering**: `nvmm_do_machine_destroy()` calls
  `nvmm_pt_machine_destroy()` first so hardware MSI/MSI-X ISRs are disabled,
  devices are quiesced via FLR, and VT-d mappings are torn down before vCPU or
  VM address-space destruction.

### Running Milestone 2 Unit Tests

```sh
gcc -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror \
    -Isrc/add-ons/kernel/drivers/nvmm \
    src/tests/add-ons/kernel/drivers/nvmm/h_vtd_pt_test.c \
    -o /tmp/h_vtd_pt_test
/tmp/h_vtd_pt_test
```

### QEMU `intel-iommu` & Bare-Metal Passthrough Bring-Up

When testing inside QEMU (Q35 machine with emulated Intel VT-d):

```sh
qemu-system-x86_64 -machine q35,accel=kvm,kernel-irqchip=split \
    -cpu host,+vmx \
    -device intel-iommu,intremap=off,caching-mode=on,aw-bits=48 \
    ...
```

Inside RenkuOS, pass one or more PCI functions (e.g. a GPU and its companion
HDMI audio function in the same IOMMU group):

```sh
gpu_microvm --kernel /boot/home/bzImage \
            --initrd /boot/home/venus-guest-initramfs.cpio.gz \
            --mem 1024 --shm 64 \
            --passthrough 01:00.0 --passthrough 01:00.1
```
