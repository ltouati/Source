<!-- SPDX-License-Identifier: MIT -->
# RenkuOS Mesa Venus + Zink Winsys Adapter

This directory holds the RenkuOS-specific winsys backend (`vn_renderer_renku.c`)
that connects upstream Mesa's `virtio` (**Venus**) Vulkan ICD (`libvulkan_virtio.so`)
to RenkuOS's `libvenus_transport.so` BAR4 isolated shared-memory transport.

## Architecture (Zero GPL on RenkuOS Host)

```text
OpenGL 4.6 / BGLView apps (GLTeapot, SDL2, Blender, WebKit)
  -> libGL.so.1 / libEGL.so.1 (libglvnd 1.7.0, MIT)
  -> libEGL_mesa.so.0 (Mesa 26.3.1 Zink + softpipe fallback, MIT)
  -> libvulkan.so.1 (Khronos Vulkan-Loader 1.4.367, Apache-2.0)
  -> libvulkan_virtio.so (Mesa 26.3.1 Venus + vn_renderer_renku.c, MIT)
  -> libvenus_transport.so (RenkuOS BAR4 isolated SHM, MIT)
  -> gpu_microvm (NVMM + VT-d/AMD-Vi, MIT/BSD)
  -> External Linux guest .hpkg (renku_venus.ko + venus_guestd + virglrenderer 1.2.0)
```

## Runtime Controls

- `RENKU_VENUS_GL=0` or `LIBGL_ALWAYS_SOFTWARE=1`: bypass Zink and fall back
  to Mesa `softpipe` software rendering inside `libEGL_mesa.so.0`.
- `GALLIUM_DRIVER=zink|softpipe`: explicitly force a Gallium driver.
- `VN_DEBUG=init`: log Venus renderer initialization and negotiated capset.
- `VK_ICD_FILENAMES`: override the Khronos Vulkan Loader ICD manifest path
  (defaults to `/boot/system/non-packaged/add-ons/vulkan/icd.d` and
  `/boot/system/add-ons/vulkan/icd.d`).

## Upstream Provenance

- `Vulkan-Headers` / `Vulkan-Loader` 1.4.367: Apache-2.0 (packaged externally via HaikuPorts/ports)
- `libglvnd` 1.7.0: MIT (packaged externally via HaikuPorts/ports)
- `Mesa` 26.3.1 (`vulkan-drivers=virtio`, `gallium-drivers=zink,softpipe`, `platforms=haiku`, `llvm=disabled`): MIT (packaged externally via HaikuPorts/ports)
- `vn_renderer_renku.c`: MIT (RenkuOS Contributors)
