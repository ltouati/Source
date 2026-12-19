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
- **DMA isolation**: `nvmm_pt_pci_attach()` requires an IOMMU domain and
  claims exclusive PCI ownership via `reserve_device()`. It validates the
  requester and prepares IOMMU resources before touching device registers.
  On a reversible quiesce failure it restores the original PCI command and
  Intel display-plane state before binding the requester. Supported FLR runs
  only after a successful bind. Only explicitly pinned VM RAM is DMA-mapped.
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

---

## Milestone 3: Hardware 3D (Dual-GPU / Headless Render), Vulkan ICD & Mesa Zink

Milestone 3 turns the Milestone 1/2 transport + VT-d PCIe passthrough stack
into a real Vulkan 1.0/1.3 Graphics & Compute driver on RenkuOS capable of
targeting physical GPUs (`ANV` / `RADV` / `NVK`) as well as `lavapipe`:

| Component | Path | Role |
|---|---|---|
| Reverse-Venus Vulkan Wire (`RVKS`) | `headers/private/graphics/venus/venus_vk_wire.h` | Compact binary command stream for Vulkan resources, SPIR-V pipelines, batched `vkCmd*` command buffers, and Mode-A swapchain present |
| Guest Hardware GPU Daemon | `src/tools/venus_guestd/venus_guestd.c`, `venus_guestd_vk_exec.h` | `--gpu auto\|discrete\|integrated\|cpu\|<name>` physical device ranking, `VK_EXT_external_memory_host` detection, `virgl_renderer_get_cap_set`, full Vulkan Graphics & Compute execution engine |
| RenkuOS Vulkan Venus ICD | `src/libs/venus_vk/` (`libvulkan_renku_venus.so`, `renku_venus_icd.json`) | Khronos ICD loader exports (`vk_icdNegotiateLoaderICDInterfaceVersion`, `vk_icdGetInstanceProcAddr`), Vulkan 1.0/1.3 entry points, zero-IPC local command recording, Mode-A `VK_KHR_swapchain` + `vkGetRenkuSwapchainFrameEXT` |
| Standard Vulkan Benchmark | `src/bin/venus_vkbench/` | Verifies SPIR-V 1.0 Compute (`1024` uint32 SSBO) + renders a rotating 3D octahedron crystal via SPIR-V Graphics pipeline with FPS and p50/p95/p99 latency stats (headless or native RenkuOS `BWindow`) |
| Mesa Venus / Zink Winsys Bridge | `headers/private/graphics/venus/venus_mesa_winsys.h` | Inline adapter mapping `libvenus_transport.so` onto Mesa's `vn_renderer` shmem, BO, capset, submit, and fence operations for upstream Mesa `venus` + `zink` (OpenGL 4.6) |
| Hardware Initramfs Builder | `src/tools/venus_guestd/build-guest-initramfs.sh` | `--hw-drivers` bundles host Mesa `libvulkan_{intel,radeon,nouveau,lvp}.so` ICDs + `modprobe` hooks for `amdgpu`/`xe`/`i915`/`nouveau` |
| ICD E2E Verification Suite | `src/tests/libs/venus/venus_vk_icd_test.c` | ASan/UBSan test covering ICD loader negotiation, physical device queries, SPIR-V Compute, SPIR-V Graphics + swapchain present, and malformed wire-input rejection |

### Hardware GPU Auto-Selection (`venus_guestd`)

`venus_guestd --gpu auto` (the default) ranks enumerated Vulkan physical devices
by preference:

1. `VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU` (dGPU passed via VT-d, e.g. AMD RADV / NVIDIA NVK / Intel Arc ANV)
2. `VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU` (iGPU passed via VT-d)
3. `VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU`
4. `VK_PHYSICAL_DEVICE_TYPE_CPU` (`lavapipe` software fallback)

When a non-CPU physical device is active, `venus_guestd` advertises
`VENUS_FEAT_HW_GPU` in `HELLO`, and advertises `VENUS_FEAT_EXT_MEM_HOST` when
the driver supports `VK_EXT_external_memory_host`.

### Dual-GPU / Headless Render Bring-Up (Mode A)

1. Build a hardware-driver guest initramfs on a Linux host with Mesa installed:

```sh
src/tools/venus_guestd/build-guest-initramfs.sh --hw-drivers --gpu auto \
    /tmp/venus-guest-hw-initramfs.cpio.gz
```

2. On RenkuOS (host keeps iGPU / UEFI framebuffer for `app_server`), launch
   `gpu_microvm` passing through the discrete GPU and its companion audio function:

```sh
gpu_microvm --kernel /boot/home/bzImage \
            --initrd /boot/home/venus-guest-hw-initramfs.cpio.gz \
            --mem 1024 --shm 128 \
            --passthrough 01:00.0 --passthrough 01:00.1
```

3. Run the standard Vulkan 3D Graphics + Compute benchmark on RenkuOS:

```sh
# Headless verification + PPM frame dump:
venus_vkbench --headless --frames 60 --dump-ppm /tmp/crystal.ppm

# Live native RenkuOS window (Mode-A swapchain -> BBitmap):
venus_vkbench --width 800 --height 600 --frames 300
```

4. Using with Khronos Vulkan Loader / Mesa Zink (OpenGL 4.6):

```sh
export VK_ICD_FILENAMES=/boot/system/data/vulkan/icd.d/renku_venus_icd.json
export MESA_LOADER_DRIVER_OVERRIDE=zink
```

## Milestone 4 — Mode-B Single-GPU Zero-Readback KMS Compositor, `app_server`, and AMD-Vi

Milestone 4 completes the single-GPU end-state architecture:

1. **Mode-B KMS Display & Zero-Readback VRAM Wire Protocol**
   - `headers/private/graphics/venus/venus_kms_wire.h` defines static-asserted
     multi-monitor KMS enumeration (`VENUS_CMD_KMS_GET_CONFIG`), mode/DPMS/VRR
     control (`VENUS_CMD_KMS_SET_MODE`), hardware cursor (`VENUS_CMD_KMS_SET_CURSOR`),
     Mode-B zero-readback frame present with up to 8 VRAM-resident 3D Vulkan
     overlays (`VENUS_CMD_KMS_PRESENT_FRAME`), and host suspend/resume quiescing
     (`VENUS_CMD_POWER_STATE`).
   - `headers/private/graphics/venus/venus_ring.h` Cacheline 6 adds cross-process
     multi-client coordination (`host_ring_lock`, `client_slot_mask`, atomic
     `next_ctx_id`/`next_resource_id`/`next_request_id`) so `app_server` and
     multiple 3D Vulkan/Zink apps share BAR2 SHM concurrently without ID or
     arena collisions.
2. **Guest Mode-B KMS & GPU VRAM Compositor** (`src/tools/venus_guestd/venus_guestd_kms.h`)
   - Dynamically probes Linux DRM/KMS (`libdrm.so.2`) with automatic `Virtual-0`
     fallback for headless/test verification.
   - Maintains a persistent VRAM `VkImage` scanout surface + persistent
     `HOST_CACHED` staging buffer. On each present, uploads only the dirty 2D
     desktop rectangle (`vkCmdCopyBufferToImage`) and composites 3D Vulkan
     swapchains directly in GPU VRAM (`vkCmdBlitImage`) with **zero PCIe readback**.
   - Handles `VENUS_CMD_POWER_STATE` suspend (`vkDeviceWaitIdle` + quiescing new
     presents with `VENUS_ERR_AGAIN`) and resume.
3. **`app_server` Mode-B `VenusHWInterface`, RenkuOS `Compositor`, & Safe-Mode Fallback**
   - `src/servers/app/drawing/interface/venus/` (`VenusBuffer`, `VenusHWInterface`)
     exposes the zero-copy BAR2 SHM surface as a double-buffered CPU back buffer
     (`IsDoubleBuffered() == true`, `BackBuffer() == &fFrontBuffer`) while the
     physical scanout front buffer resides in GPU VRAM inside the microVM. This
     activates RenkuOS's native `Compositor` (shadows, rounded corners, glass
     blur, wobbly windows, genie minimize) automatically with tear-free
     `PresentRegion()`, refresh-rate-paced `WaitForRetrace()`, fast-path KMS
     hardware cursor moves, and non-destructive software drag-bitmap blending.
   - `src/servers/app/Compositor.cpp`, `Window.h`, and `HWInterface.h` add
     generic `HardwareOverlay3D` plane sync (`SupportsHardware3DOverlays()` /
     `SyncHardware3DOverlays()`): `Compositor::_SyncHardware3DOverlays()` walks
     visible windows front-to-back and promotes completely unobstructed, opaque,
     non-wobbling, non-glass 3D VRAM windows into direct GPU overlay planes on
     `VenusHWInterface`, automatically demoting them back to 2D compositing
     whenever occluded, wobbling, translucent, minimized, or when a direct-screen
     app takes over (`ScreenTaken()`).
   - `src/servers/app/ScreenManager.cpp` probes `VenusHWInterface` first on
     `x86_64` and falls back seamlessly to `AccelerantHWInterface` when the
     microVM socket is absent or when disabled via `B_SAFEMODE_FAIL_SAFE_VIDEO_MODE`,
     `disable_gpu_microvm` safe-mode option, `RENKU_DISABLE_GPU_MICROVM=1`, or
     `/boot/system/settings/kernel/drivers/venus`.
4. **AMD-Vi (`IVRS`) Kernel IOMMU Driver**
   - `src/add-ons/kernel/drivers/nvmm/nvmm_amdvi_logic.h` (pure testable spec
     engine: ACPI `IVRS` parser with `IVHD` `0x40 > 0x11 > 0x10` deduplication
     and `IVMD` exclusion checks, 256-bit Pass-Through & Translated DTEs,
     4-level 48-bit `IOPT` with table reclamation, 128-bit Command Buffer and
     Event Log helpers).
   - `src/add-ons/kernel/drivers/nvmm/nvmm_amdvi.cpp` unified behind
     `nvmm_vtd.cpp` so `nvmm_vfio.cpp` transparently supports both Intel VT-d
     (`DMAR`) and AMD-Vi (`IVRS`) hosts (`NVMM_IOMMU_INTEL_VTD=1`,
     `NVMM_IOMMU_AMD_VI=2`).
5. **`gpu_microvm` ACPI `VFCT` Forwarding & Power Signals**
   - `--acpi-table <path>` and `--vfct-bdf <BB:DD.F>` forward host ACPI tables
     (such as AMD Ryzen iGPU `VFCT` VBIOS) into guest `XSDT`, auto-patching
     Entry 0's PCI BDF to match the guest passthrough slot and recomputing ACPI
     checksums.
   - `SIGUSR1` quiesces the guest GPU for host suspend (`VENUS_POWER_CMD_SUSPEND`)
     and `SIGUSR2` resumes it (`VENUS_POWER_CMD_RESUME`) on a non-blocking helper
     thread so the VCPU loop never deadlocks.

### Mode-B Single-GPU Launch Example (AMD Ryzen iGPU + VFCT)

```sh
gpu_microvm --kernel /boot/home/bzImage \
            --initrd /boot/home/venus-guest-hw-initramfs.cpio.gz \
            --mem 1024 --shm 128 \
            --passthrough 11:00.0 \
            --acpi-table /boot/home/raphael_vfct.bin
```

### Single-GPU Boot Probe

Run `gpu_microvm --probe` to report the PCI GPU and whether NVMM has an
IOMMU available. The probe does not create a VM, reserve devices, change
scanout, or consume pending IOMMU faults. On kernels without the capability
query it reports IOMMU availability as unknown. For Intel IGD it also reports the detected host and
LPC bridge IDs. Multiple display controllers are deliberately not
selected until hybrid GPU routing is supported.

The guest package builder writes a vendor marker to `data/venus/profile`
alongside the existing kernel and initramfs paths. The probe reports a
label match only if both nonempty image files and the exact marker are
present; it does not validate the image contents. Older packages without
the marker and custom vendor labels still work with manual configuration.

`--probe` returns 0 for a single recognized GPU and a reported IOMMU, even
if no guest marker matches. It returns 2 if recovery policy disables Venus,
PCI enumeration fails, no GPU is recognized, or IOMMU status is not available.
Invalid command-line arguments return 1. No probe result authorizes takeover.

The probe is informational only. `gpu_microvm` still requires an explicit
boot configuration to take over a PCI GPU. It checks all configured BDFs
before attaching the first device; the kernel rechecks each requester while
holding its IOMMU lock. The supervisor stops on reported passthrough startup
failure rather than repeatedly resetting a device that may be quiesced.

A successful revocation must confirm the required IOMMU invalidations before
releasing the device or unpinning its backing. On an unconfirmed transition,
NVMM masks DMA and removes guest MMIO/IRQ forwarding on a best-effort basis,
then retains the PCI reservation, VM slot, domain ID, tables, and wired pages
even when the VMM exits. This quarantine does not release resources on a late
completion or retry; new passthrough and DMA-map work is refused until reset.
Active unit-global tables keep a kernel-owned driver reference until reset,
even after a successful VM teardown releases its per-VM resources.

The supervisor stops retries when the VMM reports unconfirmed DMA cleanup.
Reboot with Venus disabled if recovery is needed; this state does not attempt
a live native display restore after an uncertain remap or after a guest has
reprogrammed the GPU. Legacy endpoints without PCIe or AF Transactions Pending
status still lack a verified requester drain. Automatic takeover remains off.


### Safe-Mode Recovery

If Mode-B KMS handoff fails, reboot and select **Disable GPU microVM**
in the x86_64 boot loader’s **Safe Mode Options**. The general **Safe
mode** and **Fail-safe video mode** options also disable Venus. To opt out
persistently, set `disable_gpu_microvm true` in
`/boot/system/settings/kernel/drivers/venus`. Both `gpu_microvm` and
`app_server` honor these settings and leave the display to native drivers.
Use a regular settings file: unreadable or malformed recovery settings, or
an unrecognized value for `disable_gpu_microvm`, leave Venus disabled.

For an existing boot job, update its command to
`/boot/system/bin/venus-microvm-launch`. The packaged supervisor uses the
packaged VMM by default and checks its `--check-boot` policy before each
launch, including when `VMM_BIN` explicitly selects an older binary. Replace
any separately installed supervisor; old scripts do not run this check.
Installing these binaries does not enable a boot job.
