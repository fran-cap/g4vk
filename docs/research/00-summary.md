# Research pass summary (2026-11-22)

Scope: hardware Vulkan 1.1 for the ThinkPad X200s (Intel GM45 / GMA 4500MHD, PCI 8086:2a42, "Gen4.5"),
including `VK_KHR_swapchain` and `VK_KHR_vulkan_memory_model`. CPU or hybrid CPU/GPU emulation is
acceptable where the hardware falls short.

Each numbered document below was written by one researcher and then corrected in place by an
independent verifier; every document ends with a verification log. Items still marked UNVERIFIED
in them have not been checked against a primary source or the hardware.

| Doc | Topic |
|---|---|
| [01-prior-art.md](01-prior-art.md) | What others have done; weak-GPU Vulkan precedents; Windows verdict |
| [02-hardware-vs-vulkan-1.1-gap.md](02-hardware-vs-vulkan-1.1-gap.md) | Requirement-by-requirement gap table |
| [03-mesa-architecture-map.md](03-mesa-architecture-map.md) | What Mesa already has for Gen4; where a driver would live |
| [04-kernel-i915-uapi-gen4.md](04-kernel-i915-uapi-gen4.md) | i915 on Gen4: memory model, execbuf, sync, WSI |
| [05-shader-compiler-and-3d-pipeline.md](05-shader-compiler-and-3d-pipeline.md) | elk on Gen4, unit-state pipeline, data-port capabilities |
| [06-testing-conformance-devloop.md](06-testing-conformance-devloop.md) | CTS, test ladder, milestones M0-M9, dev loop |
| [../reference-manifest.md](../reference-manifest.md) | 39 reference files (PRMs, datasheets, specs) with URLs and SHA256 |
| [../toolchain.md](../toolchain.md) | Build and deploy toolchain |
| [../hardware/](../hardware/) | Inventory captured from the laptop |

## Conclusions

1. **Nobody has done this.** No Vulkan driver, fork or patch series for Intel Gen4/5/6 was found.
   Upstream Mesa Vulkan starts at Gen7 (hasvk). The search could not reach gitlab.freedesktop.org,
   so this is a medium-confidence negative.
2. **Nothing is strictly impossible, but a GPU-only driver cannot meet the spec.** The mandatory
   *feature* list is tiny (robustBufferAccess, multiview). The blockers are requirements that are
   not optional features:
   - compute pipelines (no GPGPU pipeline on Gen4) -> CPU execution;
   - 4x MSAA for colour, depth and stencil (hardware has none) -> supersampling on the GPU;
   - storage buffers and storage images (writes mandatory only in compute) -> CPU, with read-only
     access from vertex/fragment shaders possibly on the GPU via data-port messages;
   - multiview with 6 views -> per-view draw replication;
   - indirect draws (only the vertex count can be read from memory) -> CPU readback;
   - 12 uniform buffers per stage, against the one that crocus exposes -> unresolved;
   - integer texture sampling (only `ld` works on integer formats) -> shader lowering;
   - BC6H/BC7 if the BC family is claimed -> CPU decode.
3. **Realistic target:** "reports 1.1, mostly works, passes a large CTS subset", described as
   non-conformant. Formal conformance needs the Khronos adopter process.
4. **Route:** a new driver directory in a Mesa fork (for example `src/intel/vulkan_gen4`), built on
   the common Vulkan runtime, the elk compiler, isl and genxml, with crocus as the reference for
   Gen4 state emission and hasvk as the reference for relocation-based i915 plumbing. Extending
   hasvk downward is not realistic; an out-of-tree driver is not viable because the needed
   libraries are internal to Mesa. Mesa's contribution policy restricts AI-authored upstream
   submissions, so treat this as a fork.
5. **The kernel is not the blocker.** Linux 6.8 i915 provides syncobj, timeline syncobj and every
   execbuf capability the Mesa runtime needs on Gen4. The model is one shared global GTT with
   relocations, no scheduler, and full-GPU reset only.
6. **No emulator exists for this GPU.** Everything that produces pixels must be tested on the
   laptop. The desktop can cover compilation, batch decoding and Mesa's no-op DRM shim
   (`INTEL_STUB_GPU_PLATFORM=g4x`).

## The two required extensions

- **`VK_KHR_swapchain`**: provided by Mesa's shared WSI code over X11 DRI3 + Present. The laptop's
  X server (modesetting + glamor) exposes both (see hardware inventory). Scanout must be linear or
  X-tiled. Expected to be straightforward.
- **`VK_KHR_vulkan_memory_model`**: a SPIR-V front-end feature. Mesa's shared `spirv_to_nir`
  already implements it (`src/compiler/spirv/spirv_to_nir.c:216-217`, memory-semantics handling
  around :2617-2780), and v3dv, another low-end driver, exposes it
  (`src/broadcom/vulkan/v3dv_device.c:244, 454-456`). In `vk.xml` it depends on Vulkan 1.1 and is
  promoted to core in 1.2, so exposing it on a 1.1 driver is valid. Its practical weight falls on
  atomics and barriers in compute shaders, which run on the CPU path in this design. Not yet
  checked: which CTS groups exercise it and what the CPU compute path must guarantee.

## Measured on the laptop (resolves open questions in 01 and 04)

- GTT: 2 GiB total, 256 MiB mappable, 32 MiB stolen (`dmesg`).
- `ppgtt-type: 0`, no logical ring contexts, no LLC, `has_snoop: yes`, no engine reset
  (`i915_capabilities`); engines rcs0 and vcs0 only.
- Xorg: modesetting driver with glamor; DRI3, Present and MIT-SHM extensions present.
- GL today: 2.1 / GLES 2.0 on Mesa 23.2.1 (crocus). Vulkan today: lavapipe only.
- IOMMU disabled; no GPU error state recorded.
- Still to read on hardware: `I915_PARAM_HAS_CONTEXT_ISOLATION`, non-privileged
  `MI_STORE_REGISTER_MEM` behaviour, lavapipe frame rate as the CPU-path baseline.

## Toolchain state

Written and statically checked; **no Linux build has run yet** because the Windows hypervisor was
off during this pass. See [../toolchain.md](../toolchain.md) for what was executed versus untested.
