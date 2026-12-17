# Reverse Venus GPU MicroVM Stack (Milestone 1)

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
