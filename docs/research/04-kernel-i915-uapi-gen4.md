# 04 - Kernel side: i915 uAPI on Gen4.5 (GM45 / GMA 4500MHD) and what it means for a Vulkan driver

Research pass, 2026-11-22. No hardware access (laptop off). Kernel evidence is Linux **v6.8** source fetched
from `raw.githubusercontent.com/torvalds/linux/v6.8/...` (the target runs 6.8.12; stable point releases may
shift line numbers by a few lines, and no 6.8.y-specific diff was reviewed). Mesa evidence is the local
checkout `third_party/mesa` (27.0.0-devel). Kernel paths below are relative to `drivers/gpu/drm/i915/`
unless written out in full. Anything not confirmed from source is marked **UNVERIFIED**.

## Bottom line

1. **Everything Mesa's common Vulkan runtime needs from the kernel is present on GM45 in 6.8.** i915 advertises
   `DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE` unconditionally, and every execbuf feature flag hasvk hard-requires
   (`HAS_EXEC_FENCE_ARRAY`, `HAS_EXEC_ASYNC`, `HAS_EXEC_CAPTURE`, `HAS_EXEC_TIMELINE_FENCES`, `HAS_EXEC_SOFTPIN`,
   `NO_RELOC`, `HANDLE_LUT`, `BATCH_FIRST`) is hard-coded to 1 for all platforms. The kernel is **not** the
   blocker for Vulkan 1.1 on gen4; the hardware/compiler is. (Verification pass, precision only: hasvk checks
   `HAS_EXEC_SOFTPIN` only when it is *not* using relocations, `anv_device.c:1692-1697`; and it never reads
   `NO_RELOC`/`HANDLE_LUT`/`BATCH_FIRST` params, it just uses the flags. The conclusion is unchanged.)
2. **Address space: one global GTT shared by every process and the display. No PPGTT of any kind.**
   `I915_PARAM_HAS_ALIASING_PPGTT` returns 0. Addresses are 32-bit (`has_64bit_reloc` unset). There is no
   memory isolation between GPU clients, and no kernel command parser on gen4.
3. **Relocations are the only sane placement model.** The kernel *accepts* `EXEC_OBJECT_PINNED` on gen4 (no gen
   check), but the address space is shared with X/glamor/crocus clients that let the kernel place buffers, so a
   softpin allocator would collide and evict constantly, and fail with `-ENOSPC` against pinned objects
   (scanout, rings). Both crocus and hasvk use relocations for everything below gen8. Plan for relocations +
   `I915_EXEC_NO_RELOC` + `HANDLE_LUT` with presumed offsets, exactly like crocus.
4. **Correction to the working assumption "no hardware contexts before gen6":** in 6.8,
   `DRM_IOCTL_I915_GEM_CONTEXT_CREATE` **succeeds on gen4/gen5**, and the kernel emits `MI_SET_CONTEXT`
   save/restore on the render ring using a context image sized from the `CXT_SIZE` register. crocus creates and
   requires a context id on all gens. **Corrected (verification pass):** crocus re-emits `STATE_BASE_ADDRESS`
   and everything that points into its per-batch state buffer at each batch reset, but it does **not** re-emit
   everything: `PIPELINE_SELECT`, `STATE_SIP`, AA-line parameters and the poly-stipple offset are emitted once
   per GEM context, and drawing rectangle / stipple patterns / constant colour are only re-emitted when the
   gallium state changes. For that state crocus *does* rely on the kernel's per-context save/restore (section
   2). A Vulkan driver can and should go further than crocus (re-emit all state, including the invariant
   packets, at the top of every batch), and then the context is only a handle for ban/reset accounting.
5. **No scheduler.** Legacy ring submission has no `schedule` callback, so `I915_PARAM_HAS_SCHEDULER` = 0:
   FIFO per engine, no priorities, no preemption, no per-engine reset (full GPU reset only, via `g4x_do_reset`).
   Engines: RCS0 + VCS0 only (no BLT ring).
6. **CPU access is the expensive part.** No LLC; GM45 has `has_snoop`. WC mmaps (`MMAP_OFFSET_WC`, needs x86 PAT)
   for linear buffers, fenced GTT mmaps for tiled ones (16 fence registers, mappable aperture only), CPU mmaps
   need `SET_DOMAIN`-driven clflush. crocus keeps a malloc'ed shadow batch and memcpy's it at submit on non-LLC.
7. **WSI is feasible via X11 DRI3 + Present** if the X server exposes DRI3 (modesetting + glamor on crocus, or
   xf86-video-intel SNA). dma-buf export/import (PRIME) and dma-buf sync-file ioctls are generic. Only linear
   and `I915_FORMAT_MOD_X_TILED` are scanout-capable; Y-tiling is display ver 9+ only.
8. **Gen4 is still in mainline i915** (`gm45_info` present in v6.8 and in master as fetched today); the `xe`
   driver starts at Tiger Lake and is irrelevant. Known hazards: GM45 hang regression in 5.18 (fixed), a
   reported GM45 DisplayPort regression from 6.7 on (unresolved report), VT-d is auto-disabled for GM45 graphics.

---

## 1. Address space model

### 1.1 Global GTT only

- `GEN4_FEATURES` sets no `ppgtt_type`, no `has_llc`, no `has_64bit_reloc`; it sets `.has_snoop = true`,
  `.has_coherent_ggtt = true`, `.dma_mask_size = 36`, `.platform_engine_mask = BIT(RCS0)`.
  `gm45_info` adds `BIT(VCS0)`, `.is_mobile`, and `.gpu_reset_clobbers_display = false`.
  (`i915_pci.c:200-211`, `:235-241`)
- `I915_PARAM_HAS_ALIASING_PPGTT` returns `INTEL_PPGTT(i915)` = `ppgtt_type` = 0 (`INTEL_PPGTT_NONE`) on GM45.
  (`i915_getparam.c:65-67`, `i915_drv.h:693`)
- `I915_GEM_VM_CREATE` and the context `VM` param return `-ENODEV` without full PPGTT
  (`gem/i915_gem_context.c:375-376`, `:1804-1805`). There is no per-context or per-process address space.
- Consequence, security: any client can emit a batch that reads or writes any GTT-bound page of any other
  client (and the scanout). This is a property of the platform; the driver cannot fix it. It matters for
  conformance only in that robustness features cannot promise isolation.

### 1.2 GTT size, mappable aperture

- The GGTT is probed through the legacy AGP layer: `intel_ggtt_gmch_probe()` calls
  `intel_gmch_gtt_get(&ggtt->vm.total, &gmadr_base, &ggtt->mappable_end)` (`gt/intel_ggtt_gmch.c:77-91`).
- Total size comes from the page-table size the BIOS programmed: `i965_gtt_total_entries()` reads
  `GMCH_CTRL` / `PGETBL_CTL`; on G4x the table is 1 MB, 1.5 MB or 2 MB
  (`drivers/char/agp/intel-gtt.c:450-496`). With 4-byte PTEs and 4 KiB pages that is 1 GiB / 1.5 GiB / 2 GiB of
  GTT. **Which one the X200 BIOS selects is UNVERIFIED (needs hardware).**
  Caveat added by the verification pass: the G4x `GMCH_CTRL` switch (`:459-473`) has no default case; for a
  `GMCH_CTRL` size field outside the five listed encodings the kernel leaves `PGETBL_CTL` as the BIOS set it
  and the generic decode (`:477-501`) can then also yield 128/256/512 KB (128-512 MiB of GTT). "1-2 GiB" is
  the expected range, not a guarantee from the code. GM45 (`PCI_DEVICE_ID_INTEL_GM45_IG`) is bound to
  `g4x_gtt_driver` with `.gen = 5` in this file's own numbering (`:1242-1243`, `:1323-1324`), which is why the
  `INTEL_GTT_GEN == 5` branch applies.
- The mappable part is the GMADR BAR size (`mappable_end`); typically 256 MB on GM45, **UNVERIFIED for X200**.
- Userspace reads the total via `DRM_IOCTL_I915_GEM_GET_APERTURE` (`aper_size = ggtt->vm.total`,
  `i915_gem.c:92-115`) or `I915_CONTEXT_PARAM_GTT_SIZE` (`gem/i915_gem_context.c:2442-2446`). crocus uses the
  former (`src/gallium/drivers/crocus/crocus_screen.c:130-136`); Mesa devinfo reads both
  (`src/intel/dev/i915/intel_device_info.c:521-522`).
- Everything bound by every process, plus framebuffers, cursor, ring buffers, context images and the hardware
  status page, must fit in that one 1-2 GiB space. With 3.7 GB RAM the GTT, not RAM, is the scarce resource:
  heap sizes should be derived from the aperture (hasvk does `MIN2(available_ram, gtt_size * 3 / 4)`,
  `src/intel/vulkan_hasvk/anv_device.c:1289`), and crocus tracks `batch->aperture_space` per batch.

### 1.3 Relocations vs softpin

- `I915_PARAM_HAS_EXEC_SOFTPIN`, `HAS_EXEC_NO_RELOC`, `HAS_EXEC_HANDLE_LUT` are all in the "always 1" group
  (`i915_getparam.c:127-157`).
- Execbuf has no generation check on `EXEC_OBJECT_PINNED`: it becomes `PIN_OFFSET_FIXED`
  (`gem/i915_gem_execbuffer.c:431-432`); the offset must be page-aligned and canonical (`:524-526`).
  Relocations are only rejected for gen12+ non-TGL (`:509-511`), so they remain fully supported on gen4.
- Why softpin is still the wrong choice on gen4: the fixed-offset pin goes through
  `i915_gem_gtt_reserve()` -> `i915_gem_evict_for_node()`, which returns `-ENOSPC` if the range overlaps a
  pinned VMA and otherwise evicts whatever is there (`i915_gem_gtt.c:117-123`, `i915_gem_evict.c:400-411`;
  the `PIN_OFFSET_FIXED` -> `i915_gem_gtt_reserve()` call is at `i915_vma.c:821-835`, added by the
  verification pass).
  In a GGTT shared with other processes the "whatever is there" is other clients' buffers. A userspace VMA
  allocator cannot know which ranges are free. (Inference from the code paths; behaviour under load is
  UNVERIFIED on hardware.)
- Mesa precedent: hasvk sets `use_relocations = ver < 8 || CHV` and `use_softpin = !use_relocations`
  (`src/intel/vulkan_hasvk/anv_device.c:1689-1690`, `:1756`); crocus is relocation-only and asserts no BO is
  `EXEC_OBJECT_PINNED` (`src/gallium/drivers/crocus/crocus_batch.c:906`).
- crocus' submit flags: `I915_EXEC_RENDER | I915_EXEC_NO_RELOC | I915_EXEC_BATCH_FIRST | I915_EXEC_HANDLE_LUT`,
  context id in `rsvd1`, plus `I915_EXEC_FENCE_ARRAY` when syncobjs are attached
  (`crocus_batch.c:871-889`). After execbuf it reads back `validation_list[i].offset` into `bo->gtt_offset`
  as the next presumed offset (`:894-909`). The NO_RELOC contract is restated in the kernel at
  `gem/i915_gem_execbuffer.c:154-164`.
- Kernel relocation writes on non-LLC go through a GGTT iomap of the target page unless the object is
  cache-dirty or not `I915_CACHE_NONE` (`use_cpu_reloc`, `gem/i915_gem_execbuffer.c:634-655`). This is the path
  that regressed on GM45 in 5.18 (section 7). Avoiding kernel-side relocation processing (correct presumed
  offsets + NO_RELOC) is both the fast path and the least-exercised-bug path.
- `EXEC_OBJECT_NEEDS_FENCE` is ignored on gen4+ (`reloc_cache.has_fence = graphics_ver < 4`,
  `gem/i915_gem_execbuffer.c:1129`, `:542-543`): GPU access to tiled surfaces is described in surface state, not
  by fence registers. `EXEC_OBJECT_NEEDS_GTT` is meaningless (everything is in the GGTT); crocus only sets it
  for gen6 (`crocus_batch.c:214-216`).
- `batch_start_offset` and `batch_len` must both be 8-byte aligned (`gem/i915_gem_execbuffer.c:2224-2225`);
  `batch_start_offset` is otherwise supported.

### 1.4 32-bit limits

- No `has_64bit_reloc` -> relocation entries are written as 32-bit values (`gem/i915_gem_execbuffer.c:1128`,
  `:1400`). Objects without `EXEC_OBJECT_SUPPORTS_48B_ADDRESS` are confined to the low 4 GiB (`:425-426`), which
  is moot with a <= 2 GiB GTT.
- `dma_mask_size = 36`: backing pages must be below 64 GiB physical; irrelevant with 3.7 GB RAM.
- hasvk's 48-bit / A64 / bufferDeviceAddress paths are gen8+-with-softpin only
  (`anv_device.c:1745-1779`). `VK_KHR_buffer_device_address` is not part of the 1.1 core requirement.

### 1.5 Fences and tiling

- 16 fence registers on gen4+ (`gt/intel_ggtt_fencing.c:855-858`); exposed as `I915_PARAM_NUM_FENCES_AVAIL`
  (`i915_getparam.c:37-39`).
- `SET_TILING`/`GET_TILING` are available whenever fences exist (`gem/i915_gem_tiling.c:351-352`, `:434-435`).
  Gen4 rules: stride a multiple of 512 bytes for both X and Y unless the platform has 128-byte Y tiles, and
  `stride / 128 <= I965_FENCE_MAX_PITCH_VAL`; no power-of-two requirement (that is gen2/3)
  (`gem/i915_gem_tiling.c:132-158`). ~~Whether GM45 counts as `HAS_128_BYTE_Y_TILING` was not checked:
  **UNVERIFIED**.~~ **Resolved (verification pass):** `HAS_128_BYTE_Y_TILING(i915)` is
  `GRAPHICS_VER != 2 && !(IS_I915G || IS_I915GM)` (`i915_drv.h:717-718`), so it is true on GM45. The kernel
  therefore requires an X-tiled stride to be a multiple of 512 bytes and a Y-tiled stride to be a multiple of
  128 bytes on GM45. (This is the kernel's `SET_TILING` validation only; what the render engine accepts is a
  PRM question.)
- Fences only matter for *CPU access through a GTT mmap* of a tiled object (the fence makes the aperture view
  linear). Such mappings must live in the mappable aperture and compete for the 16 fences.

### 1.6 mmap flavours, cache domains

- Ioctls registered for all platforms: `GEM_MMAP`, `GEM_MMAP_OFFSET` (shares the `MMAP_GTT` number),
  `GEM_SET_DOMAIN`, `GEM_SW_FINISH`, `GEM_PREAD`, `GEM_PWRITE`, `GEM_SET/GET_CACHING`, `GEM_MADVISE`,
  `GEM_BUSY`, `GEM_WAIT`, `GEM_USERPTR` (`i915_driver.c:1750-1790`).
- `MMAP_OFFSET` types: `GTT` (requires an aperture), `WC` and `UC` (require `pat_enabled()`), `WB`
  (`gem/i915_gem_mman.c:835-862`). Legacy `GEM_MMAP` with `I915_MMAP_WC` also requires PAT (`:79-80`).
  PAT is normally enabled on Penryn but can be disabled by `nopat`: check at runtime, as hasvk does via
  `I915_PARAM_MMAP_VERSION >= 1` for non-LLC (`anv_device.c:1682-1687`).
  **Corrected (verification pass):** that hasvk check does not detect a missing PAT.
  `I915_PARAM_MMAP_VERSION` is in the hard-coded "always 1" group (`i915_getparam.c:127-157`), independent of
  `pat_enabled()`. The only runtime signal is the WC mmap itself failing with `-ENODEV`
  (`gem/i915_gem_mman.c:79-80`, `:841-843`), so a gen4 driver must handle that error (or probe one WC mmap at
  init) rather than trust the getparam.
- Mesa decides `has_mmap_offset` from `I915_PARAM_MMAP_GTT_VERSION >= 4`
  (`src/intel/dev/i915/intel_device_info.c:532`); 6.8 satisfies this (~~value not read from source,
  UNVERIFIED~~ **confirmed by the verification pass:** `i915_gem_mmap_gtt_version()` returns 4 in v6.8,
  `gem/i915_gem_mman.c:192-195`; crocus falls back to legacy mmap otherwise, `crocus_bufmgr.c:841-849`).
- Added by the verification pass: the same kernel comment block states that "snoopable objects cannot be
  accessed via the GTT ... An attempt to service a GTT page fault from a snoopable object will generate a
  SIGBUS" (`gem/i915_gem_mman.c:167-171`). A `SET_CACHING(cached)` BO on GM45 therefore cannot also be
  GTT-mmapped; this constrains the optional snooped memory type discussed below.
- `PREAD`/`PWRITE` are only disabled for gen12+ (`i915_gem.c:466-471`, `:748-753`); usable on gen4.
  `SET_DOMAIN` is only refused on discrete (`gem/i915_gem_domain.c:557-558`).
- No LLC: a CPU (WB) mmap is not coherent with GPU access. The kernel moves objects between CPU and GTT/GPU
  domains and clflushes on transitions; userspace must call `SET_DOMAIN` before CPU access. crocus:
  - sets `bo->cache_coherent = has_llc` (`crocus_bufmgr.c:431`) and waits/invalidates before reusing CPU maps
    on non-LLC (`:887-900`);
  - refuses CPU maps for persistent/coherent/async/raw mappings on non-LLC and uses WC instead; tiled BOs go
    through a GTT map (`crocus_bufmgr.c` map selection around `:1024-1075`);
  - builds the batch and state buffers in malloc'ed shadow memory and memcpy's them into the BO at submit when
    `!has_llc` (`crocus_batch.c:222`, `:828-835`).
- `SET_CACHING` to cached is allowed when `HAS_LLC || HAS_SNOOP` (`gem/i915_gem_domain.c:365-366`); GM45 has
  snoop, so snooped (CPU-cache-coherent, slower for the GPU) objects are possible. crocus has a code path for
  this at `crocus_bufmgr.c:431-445`.

---

## 2. Hardware contexts

- `i915_gem_context_create_ioctl()` only fails with `-ENODEV` if `!DRIVER_CAPS(i915)->has_logical_contexts`
  (`gem/i915_gem_context.c:2274-2275`). That cap is set when any engine has a non-zero `context_size`
  (`gt/intel_engine_cs.c:553-557`).
- For the render class, gen4 and gen5 return `round_up((CXT_SIZE + 1) * 64, PAGE_SIZE)`; only gen2/3 return 0
  (`gt/intel_engine_cs.c:306-327`). Non-render classes return 0 below gen8 (`:337-338`).
- Ring submission allocates a context image when `engine->context_size` is set
  (`gt/intel_ring_submission.c:569-590`) and `switch_context()` emits
  `MI_SET_CONTEXT` with `MI_SAVE_EXT_STATE_EN | MI_MM_SPACE_GTT` and either restore or `MI_RESTORE_INHIBIT`
  for a not-yet-valid context (`:913-955`, `mi_set_context` at `:688-770`; gen4 takes the plain 4-dword path).
- So on GM45 with 6.8: **context create works, and the render ring does get per-context state save/restore.**
  VCS has no context image. All contexts still share the single ring buffer and the single GGTT
  ("One ringbuffer to rule them all", `:573-576`).
- What state the gen4 context image actually covers (pipeline/state pointers, `STATE_BASE_ADDRESS`, CURBE,
  URB fence...) is a hardware question: **UNVERIFIED, needs the G45 PRM "MI_SET_CONTEXT / logical context
  data" section and a hardware test.** The kernel itself notes a discrepancy between `CXT_SIZE` and the
  documented layout (`gt/intel_engine_cs.c:308-317`). There is no golden render state for gen4
  (`render_state_get_rodata` covers gen6-9 only, `gt/intel_renderstate.c:15-32`).
  `I915_PARAM_HAS_CONTEXT_ISOLATION` (`i915_getparam.c:158-160`) should be read on the laptop.
  Added by the verification pass, from source: the param is a bitmask of uabi engine classes whose engine
  has a recorded `default_state` (`gt/intel_engine_user.c:315-326`). `__engines_record_defaults()` records
  one for every engine whose context has a state object (`gt/intel_gt.c:527-617`, skip at `:607-608`), and
  ring submission primes each new context image from it and marks it valid, so the first switch restores
  the default image instead of using `MI_RESTORE_INHIBIT` (`gt/intel_ring_submission.c:467-499`). So v6.8
  source predicts the render-class bit (value 1) on GM45 if driver init succeeded. Also, because the gen4/5
  size is `round_up((CXT_SIZE + 1) * 64, PAGE_SIZE)`, `context_size` can never be 0 there, so
  `has_logical_contexts` is unconditionally true on gen4/5. Reading the value on hardware is still wanted.
- How crocus handles it:
  - creates a context per batch and asserts it is non-zero (`crocus_batch.c:209-210`), sets
    `I915_CONTEXT_PARAM_RECOVERABLE = false` (`crocus_bufmgr.c:1552-1578`) and tries to set priority
    (fails harmlessly without a scheduler);
  - **Corrected (verification pass): crocus depends on inherited state only partly.**
    `crocus_batch_reset()` clears `state_base_address_emitted` and calls `batch_reset_dirty`
    (`crocus_batch.c:514-525`). `crocus_batch_reset_dirty` (`crocus_state.c:9087-9141`) does not set
    `dirty = ~0`; it sets a specific list: depth buffer, colour-calc, vertex elements/buffers, all binding
    tables, sampler states, constants, VS/GS/CS, CC and SF/CL viewports, and on gen4/5 RASTER, CURBE, CLIP, WM
    (`:9129-9134`). Its own comment gives the reason: state "that points to anything in the state batch" must
    be re-emitted because "the old state batch won't still be available" (`:9093-9095`). Re-emitting SBA also
    forces pipelined pointers, `URB_FENCE`, `CS_URB_STATE` and binding-table pointers on gen4/5
    (`crocus_state.c:5633-5638`, `:7574-7586`).
    What is **not** re-emitted per batch, and therefore relies on the GEM context image (or on no other
    context having run in between): the invariant packets from `crocus_init_render_context`
    (`PIPELINE_SELECT`, `STATE_SIP`, `3DSTATE_AA_LINE_PARAMETERS` on G4X, `3DSTATE_POLY_STIPPLE_OFFSET`;
    `crocus_state.c:1364-1410`), which are emitted only at context creation (`crocus_context.c:300`) and
    after a lost context (`crocus_context.c:81-102`; that function and context initialisation,
    `crocus_state.c:9308`, are the only places that set `dirty = ~0ull`);
    and `3DSTATE_DRAWING_RECTANGLE`, `3DSTATE_POLY_STIPPLE_PATTERN`, `3DSTATE_LINE_STIPPLE` and the gen4
    constant colour, whose dirty bits are only raised by gallium state changes (`crocus_state.c:3456`,
    `:3232`, `:2167`, `:1458`) and are absent from `crocus_batch_reset_dirty`. The comment in
    `crocus_create_hw_context` says the same thing in words: "our render batches assume the previous GPU
    state is preserved ... we inherit the STATE_BASE_ADDRESS and PIPELINE_SELECT settings"
    (`crocus_bufmgr.c:1561-1575`; the SBA half of that comment is stale for crocus, the PIPELINE_SELECT half
    is not);
  - on `-EIO` from execbuf or a reported reset it replaces the context and re-inits
    (`crocus_batch.c:770-787`, `:1005-1013`).
- Design consequence: emit complete state at the start of every batch (cheap on gen4: a handful of pointer
  packets), never assume the context image restored anything, and use one GEM context per `VkDevice`/queue
  purely for reset accounting. Note (verification pass): this is stricter than what crocus does, so "complete"
  must include the packets crocus treats as per-context invariants (`PIPELINE_SELECT`, `STATE_SIP`,
  AA-line parameters, poly-stipple offset, drawing rectangle, stipple patterns, constant colour). The fact
  that crocus works on GM45 without re-emitting them is indirect evidence that the kernel's `MI_SET_CONTEXT`
  save/restore covers at least that state when X/glamor and GL clients interleave; it is not proof, and the
  coverage of the gen4 context image stays UNVERIFIED as stated above.

---

## 3. Execbuffer2 features and scheduling

| Feature | Gen4 on 6.8 | Evidence |
|---|---|---|
| `EXECBUFFER2` / `EXECBUFFER2_WR` | yes | `i915_driver.c:1751`; legacy `EXECBUFFER` is `drm_invalid_op` (`:1750`) |
| `I915_EXEC_NO_RELOC`, `HANDLE_LUT`, `BATCH_FIRST` | yes | `i915_getparam.c:139-146` |
| `batch_start_offset` | yes, 8-byte aligned | `gem/i915_gem_execbuffer.c:2224` |
| `I915_EXEC_FENCE_IN` / `FENCE_OUT` (sync_file) | yes | `i915_getparam.c:144`; `gem/i915_gem_execbuffer.c:3431-3444` |
| `I915_EXEC_FENCE_ARRAY` (binary syncobj) | yes | `i915_getparam.c:147`; `gem/i915_gem_execbuffer.c:2950-3004` |
| Timeline syncobj via `I915_EXEC_USE_EXTENSIONS` + `EXT_TIMELINE_FENCES` | yes | `i915_getparam.c:149`; `gem/i915_gem_execbuffer.c:3158` |
| `I915_EXEC_FENCE_SUBMIT` | reported 1; pointless without scheduler | `i915_getparam.c:148` |
| `EXEC_OBJECT_ASYNC` (`HAS_EXEC_ASYNC`) | yes | `i915_getparam.c:143` |
| `EXEC_OBJECT_CAPTURE` (`HAS_EXEC_CAPTURE`) | yes (only refused on DG/ver>12.0) | `i915_getparam.c:145`; `gem/i915_gem_execbuffer.c:2015-2019` |
| `EXEC_OBJECT_PINNED` | accepted, not advisable (1.3) | `gem/i915_gem_execbuffer.c:431-432` |
| `I915_EXEC_SECURE` | master + `CAP_SYS_ADMIN` only | `gem/i915_gem_execbuffer.c:3407-3418` |
| `I915_EXEC_GEN7_SOL_RESET` | `-EINVAL` (gen7 RCS only) | `gem/i915_gem_execbuffer.c:2235-2238` |
| `I915_PARAM_HAS_SCHEDULER` | **0** | see below |
| Engines | `I915_EXEC_RENDER` -> RCS0, `I915_EXEC_BSD` -> VCS0; no BLT/VEBOX | `i915_pci.c:239`; `gem/i915_gem_execbuffer.c:2481-2485` |

- Scheduler: `set_scheduler_caps()` enables `I915_SCHEDULER_CAP_ENABLED | PRIORITY` only if
  `engine->sched_engine->schedule` is set, and zeroes the whole cap word otherwise
  (`gt/intel_engine_user.c:94-135`). `gt/intel_ring_submission.c` never assigns a `schedule` callback (grep of
  the v6.8 file), so the value is 0: no priorities (`I915_CONTEXT_PARAM_PRIORITY` -> `-ENODEV`,
  `gem/i915_gem_context.c:180-181`), no preemption, no timeslicing, no semaphores. Requests execute in
  submission order on one global timeline per engine.
- hasvk's physical-device probe would pass on GM45 as far as the kernel is concerned: it requires
  `HAS_WAIT_TIMEOUT`, `HAS_EXECBUF2`, WC mmap on non-LLC, `HAS_EXEC_FENCE_ARRAY`, `HAS_EXEC_ASYNC`,
  `HAS_EXEC_CAPTURE`, `HAS_EXEC_TIMELINE_FENCES`, and dma-buf sync-file import/export
  (`src/intel/vulkan_hasvk/anv_device.c:1669-1726`). It tolerates missing context priority (`:1728-1738`).
- What `vk_sync` / `vk_drm_syncobj` need (`src/vulkan/runtime/vk_drm_syncobj.c:660-700`): DRM syncobj
  (binary), `DRM_IOCTL_SYNCOBJ_WAIT` for `VK_SYNC_FEATURE_CPU_WAIT`, and timeline syncobj support for
  `VK_SYNC_FEATURE_TIMELINE`. These are DRM-core features gated on `DRIVER_SYNCOBJ` /
  `DRIVER_SYNCOBJ_TIMELINE`, which i915 sets unconditionally (`i915_driver.c:1812-1815`). hasvk asserts both
  CPU_WAIT and TIMELINE (`anv_device.c:1758-1760`). A gen4 driver can therefore use `vk_drm_syncobj` as its
  only sync type and the common `vk_queue` submit path, with no emulated timelines.
- crocus already drives syncobjs on gen4 through `I915_EXEC_FENCE_ARRAY`
  (`crocus_batch.c:883-888`, `crocus_fence.c:45-57`, `:206`, `:446-487`).

---

## 4. Other uAPI

- **Userptr**: allowed when `HAS_LLC || HAS_SNOOP` (`gem/i915_gem_userptr.c:502-506`); GM45 has snoop, so the
  ioctl works. `I915_USERPTR_UNSYNCHRONIZED` is always `-ENODEV` (`:526-527`); read-only userptr needs
  `vm->has_read_only`, absent on GGTT (`:529-535`); requires `CONFIG_MMU_NOTIFIER` (`:548`, `:582`).
  crocus only advertises user-memory resources with LLC (`crocus_screen.c:410`); hasvk gates
  `VK_EXT_external_memory_host` on `has_userptr_uapi` (`anv_device.c:269`). Optional for 1.1.
- **dma-buf / PRIME**: `gem_prime_import = i915_gem_prime_import` and an export path exist for all platforms
  (`i915_driver.c:1822`, `gem/i915_gem_dmabuf.c:217`, `:282`). `DMA_BUF_IOCTL_EXPORT/IMPORT_SYNC_FILE` are
  dma-buf core ioctls; Mesa probes them with `i915_gem_supports_dma_buf_sync_file()`
  (`src/intel/common/i915/intel_gem.c:328`). Sufficient for DRI3 WSI and
  `VK_KHR_external_memory_fd` / `VK_EXT_external_memory_dma_buf`.
- **MADVISE, BUSY, WAIT, THROTTLE**: registered for all platforms (`i915_driver.c:1754-1777`). crocus uses
  BUSY/MADVISE/WAIT (`crocus_bufmgr.c:264`, `:281`, `:1144`).
- **Reset**: GM45 uses `g4x_do_reset()` - media then render domain reset through the `GDRST` PCI config byte
  (`gt/intel_reset.c:197-232`, selection at `:689-690`). No `has_reset_engine` in `GEN4_FEATURES`, so
  `I915_PARAM_HAS_GPU_RESET` returns 1, not 2 (`i915_getparam.c:87-92`). `gpu_reset_clobbers_display` is false
  for G45/GM45 (true for original 965), so a GPU reset should not blank the panel (`i915_pci.c:232`, `:240`).
- **GET_RESET_STATS**: registered (`i915_driver.c:1781`); crocus maps `batch_active` / `batch_pending` to
  guilty/innocent reset and replaces the context (`crocus_batch.c:789-820`). This is the hook for
  `VK_ERROR_DEVICE_LOST`.
- **Error state**: `i915_gpu_error.c` has gen4 register capture paths (`:1262-1265` and others), and
  `EXEC_OBJECT_CAPTURE` works. `/sys/class/drm/card0/error` exists only with
  `CONFIG_DRM_I915_CAPTURE_ERROR=y`: **check the custom kernel's config (needs hardware).**
- **GETPARAM**: `CHIPSET_ID` = PCI device id (0x2a42), `REVISION` = PCI revision (`i915_getparam.c:31-36`);
  `HAS_BSD` = 1, `HAS_BLT`/`HAS_VEBOX` = 0, `HAS_LLC` = 0, `HAS_SECURE_BATCHES` = 1 only for a
  `CAP_SYS_ADMIN` caller (`:43-73`); `CMD_PARSER_VERSION` = 0 (section 5).
- **DRM_I915_QUERY**: the ioctl is present for all platforms (`i915_driver.c:1788`,
  `i915_query.c:554-604`). Engine info should enumerate rcs0/vcs0; topology info is expected to return
  `-ENODEV` on old gens (one `-ENODEV` at `i915_query.c:45`; ~~exact condition not read~~ the condition is
  `sseu->max_slices == 0`, `i915_query.c:44-45`, read by the verification pass; whether the sseu info is
  left zeroed on gen4 was not traced into `intel_sseu_info_init`, so the gen4 outcome stays **UNVERIFIED**).
- **perf / OA**: `i915_perf_init()` only installs ops for Haswell or logical-ring-context platforms
  (`i915_perf.c:5093-5103`); no OA on gen4. `I915_PERF_OPEN` exists as an ioctl but is unusable.
- **REG_READ**: the whitelist has a single entry, `RING_TIMESTAMP(RENDER_RING_BASE)`, valid for graphics
  ver 4-12, 8 bytes (`i915_ioctl.c:30-38`). So the CPU can read the render timestamp on GM45 (Mesa:
  `intel_gem_read_render_timestamp`, used at `anv_device.c:1788-1790`). Tick rate on G4X: the upper 32 bits
  increment every 1024 ns (`gt/intel_gt_clock_utils.c:131-140`, selected at `:167-168`); exposed as
  `I915_PARAM_CS_TIMESTAMP_FREQUENCY` (`i915_getparam.c:180-182`).

---

## 5. Command parser, privilege, registers from batches

- The command parser only initialises for graphics ver 7 (and gen9 BCS) (`i915_cmd_parser.c:961-963`);
  `I915_PARAM_CMD_PARSER_VERSION` is 0 on gen4. Userspace batches are **not scanned or copied**.
- Batches are started with `MI_BATCH_BUFFER_START | MI_BATCH_GTT | MI_BATCH_NON_SECURE_I965` unless
  `I915_DISPATCH_SECURE` is set (`gt/gen2_engine_cs.c:271-291`; bit 8, `gt/intel_gpu_commands.h:183`).
  `I915_EXEC_SECURE` requires DRM master **and** `CAP_SYS_ADMIN` (`gem/i915_gem_execbuffer.c:3407-3418`;
  `HAS_SECURE_BATCHES` = ver < 6, `i915_drv.h:681`). A Vulkan driver runs unprivileged, so all its batches are
  non-secure; what the hardware forbids in non-secure batches is defined by the PRM, not by the kernel.
- Because the GTT is global and unparsed, a driver bug that writes through a stale address corrupts other
  processes or the framebuffer rather than faulting. See the "[gm45] Stray GPU writes" Mesa issue (title only,
  page not readable from here) in Sources. Budget for an aggressive debug mode (`INTEL_DEBUG=bat`-style decode,
  `EXEC_OBJECT_CAPTURE`).
- Register access from batches:
  - genxml for gen4 defines `MI_LOAD_REGISTER_IMM`, `MI_STORE_DATA_IMM`, `MI_STORE_REGISTER_MEM`
    (`src/intel/genxml/gen40.xml:816-838`; `gen45.xml` imports `gen40.xml`, `gen45.xml:2-3`). The encodings
    exist; **whether SRM/LRI execute from a non-secure batch on GM45, and for which registers, is UNVERIFIED**
    (PRM Vol 1 MI command descriptions + hardware test).
  - crocus does not use them below gen6: `crocus_store_register_mem32/64` are compiled for `GFX_VER >= 6`
    only (`crocus_state.c:490-515`), LRI helpers for gen7+ (`:517-527`).
  - Occlusion on gen4/5 in crocus: `PIPE_CONTROL` with post-sync "Write PS Depth Count" + depth stall
    (`crocus_query.c:205-214`), plus a statistics enable in WM state (`stats_wm`, `crocus_query.c:564-570`,
    `:607-613`). The gen4.5 `PIPE_CONTROL` post-sync ops are No Write / Write Immediate / Write PS Depth Count
    / Write Timestamp (`src/intel/genxml/gen45.xml:471-476`), with a GGTT/PGTT destination-type bit (`:481-483`).
  - Timestamps via `PIPE_CONTROL` Write Timestamp are in the same code path (`crocus_query.c:215-221`), but
    crocus only advertises `query_time_elapsed` for ver >= 5 (`crocus_screen.c:301`), so the gen4.5 path is
    presumably untested or known-bad: **UNVERIFIED on GM45**.
  - Pipeline statistics: crocus reads the counters with SRM, gen6+ only (`crocus_query.c:223-263`).
    `pipelineStatisticsQuery` is an optional Vulkan feature; plan to leave it off unless SRM is proven to work
    non-secure on GM45.

---

## 6. Display and WSI

### 6.1 KMS limits on GM45 (from v6.8 display code)

- Two pipes (A, B), no pipe C; ports B/C/D (SDVO/HDMI/DP) plus LVDS/TV; FBC instance A
  (`display/intel_display_device.c:286-296`, `:320-326`).
- Planes: one primary per pipe, **one sprite per pipe on G4X** (`display/intel_display_device.c:1004-1006`),
  cursor (256x256 is the default branch, `display/intel_display_driver.c:147-157`; ~~exact branch for GM45 not
  read, medium confidence~~ confirmed by the verification pass: the two non-default branches are
  I845G/I865G and I830/I85X/I915G/I915GM only, `:148-158`, so GM45 gets 256x256).
- Primary formats on gen4+: C8, RGB565, XRGB8888, XBGR8888, XRGB2101010, XBGR2101010, XBGR16161616F
  (`display/i9xx_plane.c:42-50`). No alpha formats on the primary.
- Framebuffer limit 8192x8192 for display ver 4-6 (`display/intel_display_driver.c:137-139`); X-tiled primary
  stride is capped at 4096 pixels (`min(4096 * cpp, 16K)`), 32K bytes for linear
  (`display/i9xx_plane.c:723-736`).
- Modifiers: `I915_FORMAT_MOD_X_TILED` and linear for all display versions; `I915_FORMAT_MOD_Y_TILED` only for
  display ver 9-13 (`display/intel_fb.c:255-265`). A Y-tiled render target can never be scanned out on GM45.
- Atomic modesetting stays enabled on G4X (`DRIVER_ATOMIC` is only stripped for
  `DISPLAY_VER < 5 && !IS_G4X`, `display/intel_display_device.c:1115-1118`).
- FBC is off by default on GM45 (`intel_sanitize_fbc_option` returns 1 only for BDW / display ver 9+,
  `display/intel_fbc.c:1791-1803`).

### 6.2 X11

- Mesa's X11 WSI (`src/vulkan/wsi/wsi_common_x11.c`): detects DRI3 and Present (`:335-365`); modifier support
  needs DRI3 >= 1.2 and Present >= 1.2 and is optional (`:381`); explicit sync needs 1.4/1.4, optional (`:382`).
  Without DRI3 the hardware path is unavailable; the software path (`wsi->sw`) presents through MIT-SHM or
  `PutImage` (`:389-393`, `:2070`, `:2629-2640`, `:2782`). So a non-modifier, implicit-sync, X-tiled or linear
  DRI3 swapchain is the baseline that must work.
  **Corrected (verification pass):** MIT-SHM is *not* available without DRI3. `has_mit_shm` is only set when
  `has_dri3 && has_present && wants_shm` (`:389-393`), and `wants_shm` additionally needs `wsi_dev->sw` and
  `has_import_memory_host` (`:272-273`). With MIT-SHM the swapchain still goes through the DRI3/Present
  presentation function (`x11_present_to_x11_dri3`, `:2070-2074`) using shm pixmaps. With no DRI3 the only
  path is `x11_present_to_x11_sw`, which uses core `xcb_put_image` (`:1921-1944`). Also, `wsi->sw` is not
  chosen per connection: it is `device_options->sw_device || MESA_VK_WSI_DEBUG=sw`
  (`src/vulkan/wsi/wsi_common.c:90`), and a hardware driver that does not set it reports "no presentation
  support" on a server without DRI3 (`wsi_common_x11.c:441-451`, `:677-680`, `:752-757`). The non-modifier
  hardware path (`xcb_dri3_pixmap_from_buffer`, one plane) is still present in this Mesa (`:2694-2711`).
- Which DDX the target uses decides whether DRI3 exists:
  - Debian/Ubuntu carry `06_use-intel-only-on-pre-gen4.diff`, which makes the X server pick xf86-video-intel
    only for a list of gen2/gen3 device IDs (0x3577 ... 0xa011) and fall back to **modesetting** otherwise
    (patch text read from the AlmaLinux mirror; presence in jammy's xorg-server 21.1 is ~~**UNVERIFIED**~~
    **confirmed by the verification pass**: `debian/patches/series` on Launchpad branch
    `ubuntu/jammy-updates` (package 2:21.1.4-2ubuntu1.7~22.04.16) lists
    `06_use-intel-only-on-pre-gen4.diff`, and the patch text there has the same 16 IDs).
    0x2a42 is not in the list, so the X200 should be on modesetting unless an xorg.conf forces `intel`.
  - modesetting provides DRI3 only with glamor, i.e. only if GL acceleration (crocus on GM45) initialises.
    Source check (verification pass): in xserver tag `xorg-server-21.1.4`, `dri3_screen_init()` is called
    from `glamor/glamor_egl.c:886-894`; the modesetting `driver.c` of Ubuntu's jammy-updates xorg-server
    source (Launchpad git) contains no occurrence of "dri3" at all, and even its DRI2 init is inside
    `if (ms->drmmode.glamor)` (`driver.c:1945-1947`). glamor skips a desktop GL context below 2.1 and falls
    back to GLES (`glamor_egl.c:1013-1018`) and refuses llvmpipe unless used for PRIME (`:1062-1068`).
    **UNVERIFIED on the target**: check `Xorg.0.log` for glamor and `xdpyinfo -ext DRI3`.
  - xf86-video-intel (SNA) offers DRI2 and DRI3 with its own acceleration; from memory, **UNVERIFIED** here.
- A Vulkan client's presented image crosses to the X server as a dma-buf; the server's GL driver (crocus)
  imports it. So tiling/format choices must be something crocus on gen4 can import: linear or X-tiled
  XRGB8888/ARGB8888 is the safe set.

### 6.3 Direct display

- `VK_KHR_display` needs DRM master on the card node plus KMS page flips. The kernel side (atomic or legacy
  flips, X-tiled/linear XRGB8888 scanout, vblank events) is present on GM45. Mesa's `wsi_common_display` was
  not read in this pass: **feasible in principle, UNVERIFIED**. It is not required for 1.1.

---

## 7. Known quirks, bugs, maintenance status

- **VT-d**: `quirk_iommu_igfx` is registered for host-bridge IDs 0x2a40 (Mobile 4 Series, i.e. GM45) and the
  G4x desktop IDs with the comment "G4x/GM45 integrated gfx dmar support is totally busted"; it sets
  `dmar_map_gfx = 0`, which turns on identity mapping for graphics (`drivers/iommu/intel/iommu.c:4890-4906`,
  `:2716-2720`). A second quirk forces the RWBF workaround on the same chipsets (`:4934-4953`). So on 6.8 the
  equivalent of `intel_iommu=igfx_off` is applied automatically; passing it explicitly is harmless. The X200
  host bridge ID should be confirmed with `lspci -n` (expected 8086:2a40).
- **5.18 GM45 regression** (drm/i915 issue 5806, "GPU hangs and display artifacts on 5.18-rc3 on Intel GM45"):
  fixed by "drm/i915: Use i915_gem_object_ggtt_pin_ww for reloc_iomap" (Maarten Lankhorst, May 2022, tagged as
  fixing "Remove short-term pins from execbuf, v6"), merged through `drm-intel-fixes-2022-05-20`. Source:
  search-result summaries of the lore/patchwork threads; the GitLab issue page itself was not readable
  (bot wall). Long fixed by 6.8. Lesson: the GGTT relocation path gets little upstream testing on gen4.
  Verification pass: the fix commit was read directly as
  `https://github.com/torvalds/linux/commit/451374eef622fca6f00eeeda89aaccb45a30a149.patch` (author Maarten
  Lankhorst, dated 2022-05-11, `Fixes: b5cfe6f7a6e1 ("drm/i915: Remove short-term pins from execbuf, v6.")`,
  `Closes: https://gitlab.freedesktop.org/drm/intel/-/issues/5806`; cherry-picked to fixes as
  `7b1d6924f27ba24b9e47abb9bd53d0bbc430a835`). The commit message does not mention GM45; the issue title and
  the GM45 attribution still come from search-result titles only, and the tag name
  `drm-intel-fixes-2022-05-20` likewise.
- **6.7+ GM45 display report**: a linux-libre list post describes a GM45 laptop where an external DisplayPort
  monitor works on 6.5.8/6.6.14, has no signal and a freezing WM on 6.7.4, and only 1024x768 on 6.9.3.
  Unconfirmed single report, no root cause; relevant only if an external DP monitor is used on the X200 dock.
- **crocus on gen4.5 hangs**: Mesa issue 5134 "Crocus on gen4.5: Non-stop GPU Hangs in multiple games" exists
  (title from search results; page not readable). Treat GPU hangs on this hardware as an expected development
  hazard and make reset handling (`GET_RESET_STATS`, context replacement) work early.
- **Flush/relocation timing**: the gen4 render flush emits a padded delay after `MI_FLUSH | MI_EXE_FLUSH`
  (with `MI_INVALIDATE_ISP` on G4X) because "the GPU relocation path fails as the CS does not see the updated
  contents" without it (`gt/gen2_engine_cs.c:76-103`). The kernel unconditionally emits an invalidate flush
  before every request (`gt/intel_ring_submission.c:992-995`).
- **Maintenance status**: gen4 is in-tree and compiled in v6.8 and in `torvalds/linux` master as fetched
  2026-11-22 (`gm45_info` at `i915_pci.c:231` in master). No removal plan was found. Day-to-day upstream
  attention to gen4 GEM paths is low (see the 5.18 regression); who currently maintains them is not
  established here.
- **xe**: the kernel's Xe document states it "supports both integrated and discrete platforms starting with
  Tiger Lake" and that "i915 will continue to support all the current platforms". Irrelevant for GM45.
- vblank/irq quirks specific to GM45 were not investigated in this pass (**open**).

---

## Design implications for a gen4 Vulkan driver

### Buffer manager

- Model on `crocus_bufmgr.c`, not on hasvk's softpin allocator: kernel-placed BOs, remembered presumed
  `gtt_offset` per BO, bucketed BO cache with `MADVISE`.
- Budget by aperture: report `VkMemoryHeap` size from `GET_APERTURE` (minus a reserve for the display server
  and other clients), and track per-batch aperture use so one execbuf can never exceed what fits; split
  batches when it would (crocus `aperture_space`).
- `vkMapMemory` strategy for non-LLC: memory is always linear at the BO level, so map with
  `MMAP_OFFSET_WC` (coherent, no clflush, slow reads). Offer a second, snooped/cached memory type via
  `SET_CACHING` only if measurements justify it. (Verification pass: snooped BOs cannot be GTT-mmapped,
  section 1.6, and WC availability cannot be probed by getparam, only by attempting the mmap.) Never hand out plain WB CPU maps of GPU-visible memory
  without `SET_DOMAIN` discipline; Vulkan's persistent-mapping semantics make that discipline impractical.
- Batches and dynamic state: build in malloc'ed shadow memory and copy to the BO at submit, as crocus does.
- Tiling is a per-image property set with `SET_TILING` on a dedicated BO (needed for scanout/sharing with
  crocus). Images that live inside a `VkDeviceMemory` suballocation cannot use kernel tiling metadata; since
  gen4+ needs no fence for GPU access (1.5), tiling can be expressed purely in surface state for non-shared
  images. WSI and exported images need a dedicated allocation with `SET_TILING`.

### Batch building and submission

- Every address in a batch or state buffer is a relocation entry (32-bit). Keep one relocation list per
  batch BO and per state BO (crocus: `command.relocs`, `state.relocs`), write presumed addresses, submit with
  `NO_RELOC | HANDLE_LUT | BATCH_FIRST`, read back offsets.
- Chaining (`MI_BATCH_BUFFER_START` to a continuation BO) works within relocations: the jump target is a
  relocation like any other; crocus grows batches this way. hasvk's relocation mode shows the Vulkan-shaped
  version, including the restriction that secondary command buffers cannot be called by address and are
  copied or chained with relocation fix-ups (`use_call_secondary` requires softpin,
  `anv_device.c:1771-1773`; relocation bookkeeping in `anv_batch_chain.c`).
- Vulkan command buffers can be submitted multiple times and concurrently on different queues; with
  relocations the kernel may rewrite addresses inside the batch BO at execbuf time. hasvk's gen7 path is the
  reference for coping with that (relocation lists kept per command buffer, `has_relocs` deciding NO_RELOC,
  `anv_batch_chain.c:1917`, `:1990-1991`).
- Re-emit all pipeline state at the top of every batch; do not rely on `MI_SET_CONTEXT` (section 2).
  (Verification pass: crocus is only a partial precedent for this; it relies on the context for
  `PIPELINE_SELECT`, `STATE_SIP`, drawing rectangle and a few other packets. See the corrected section 2.)
- One queue, one engine (RCS). No priorities (`VK_KHR_global_priority`-style features are impossible).
- Blits must run on the render ring: there is no BLT engine. crocus carries `crocus_blt.c` for this
  (not read in this pass).
- Device loss: mark the context non-recoverable, treat `-EIO` and `GET_RESET_STATS` as
  `VK_ERROR_DEVICE_LOST`.

### Synchronisation

- Use `vk_drm_syncobj` as the sole `vk_sync` type with `I915_EXEC_FENCE_ARRAY` (binary) and the
  timeline-fences extension; both are available. `vk_queue` threaded/deferred submit modes work unchanged.
- Implicit sync for WSI goes through dma-buf sync-file import/export (available in 6.8), same as hasvk.
- `vkWaitForFences` / `vkQueueWaitIdle` map to `DRM_IOCTL_SYNCOBJ_WAIT`; `GEM_WAIT`/`GEM_BUSY` remain
  available for BO-level waits before CPU access.

### Queries and timestamps

- Occlusion: `PIPE_CONTROL` Write PS Depth Count into a query BO (crocus path).
- Timestamp queries / `VK_EXT_calibrated_timestamps`: `PIPE_CONTROL` Write Timestamp on the GPU side and
  `DRM_IOCTL_I915_REG_READ` of `RING_TIMESTAMP` on the CPU side; `timestampPeriod` from
  `I915_PARAM_CS_TIMESTAMP_FREQUENCY`. Needs hardware validation (crocus disables time-elapsed on gen4).
- Pipeline statistics: off unless non-secure `MI_STORE_REGISTER_MEM` is proven on GM45.

### WSI

- Target `wsi_common_x11` DRI3 without modifiers first: X-tiled or linear XRGB8888/ARGB8888 images in
  dedicated BOs, exported as dma-buf, implicit sync.
- Advertise only `DRM_FORMAT_MOD_LINEAR` and `I915_FORMAT_MOD_X_TILED` if modifiers are exposed at all.
- ~~Keep the MIT-SHM software path in mind as a bring-up fallback if the target X server turns out to have no
  DRI3 (glamor not active).~~ **Corrected (verification pass):** the MIT-SHM path itself requires DRI3 and
  Present (section 6.2). On a server with no DRI3 the only fallback is the `wsi->sw` + core `PutImage` path
  (`x11_present_to_x11_sw`), which needs the driver to initialise WSI as a software device (or
  `MESA_VK_WSI_DEBUG=sw`) and to hand WSI CPU-readable images. That is a bring-up aid only; how a hardware
  driver would wire it up was not investigated (**UNVERIFIED**).
- `VK_KHR_display` is optional and later.

---

## Open questions / needs hardware

1. Actual GTT total and mappable sizes on the X200s (`GET_APERTURE`, `i915_gem_gtt` debugfs, dmesg).
2. `I915_PARAM_HAS_CONTEXT_ISOLATION` value on GM45, and what state the gen4 logical context image really
   saves/restores (PRM + test: two contexts with different `STATE_BASE_ADDRESS`).
3. ~~`I915_PARAM_MMAP_GTT_VERSION` and~~ `pat_enabled()` on the target (i.e. does `MMAP_OFFSET_WC` work).
   (`MMAP_GTT_VERSION` is 4 in v6.8 source; only PAT needs the hardware, and no getparam reports it.)
4. Is `CONFIG_DRM_I915_CAPTURE_ERROR` enabled in the custom 6.8.12 kernel (`/sys/class/drm/card0/error`)?
   Is `CONFIG_MMU_NOTIFIER` enabled (userptr)?
5. Do `MI_STORE_REGISTER_MEM` / `MI_LOAD_REGISTER_IMM` execute from a non-secure batch on GM45, and for which
   registers (pipeline statistics counters, `PS_DEPTH_COUNT`, timestamp)?
6. Does `PIPE_CONTROL` Write Timestamp work on GM45 (crocus enables time-elapsed queries only from gen5)?
7. Which DDX runs on the Lubuntu 22.04 install, is glamor active, and does the server expose DRI3 (which
   version) and Present? ~~Is the Debian "intel only on pre-gen4" patch in jammy's xorg-server?~~ (Yes, per
   the jammy-updates patch series read by the verification pass; section 6.2.)
8. Does softpin against the shared GGTT behave as predicted (eviction / `-ENOSPC`)? Only worth testing to
   close the question; the plan does not depend on it.
9. ~~Does GM45 use 128-byte or 512-byte Y tiles (`HAS_128_BYTE_Y_TILING`)~~ (answered from source by the
   verification pass: the kernel treats GM45 as 128-byte Y tiles, section 1.5). Still open: what are the
   render-target tiling restrictions (PRM; depth buffers on gen4 are commonly Y-tiled)?
10. Differences between v6.8 and the installed 6.8.12 in the files cited (none expected in uAPI).
11. Host bridge PCI ID on the X200 (expected 8086:2a40) to confirm the VT-d quirk applies.
12. vblank/irq quirks on GM45 and any LVDS-specific issues: not researched.
13. Windows 7 side (WDDM 1.1 / XPDM kernel interfaces): out of scope for this document.

---

## Sources

### Linux kernel v6.8 (fetched from `https://raw.githubusercontent.com/torvalds/linux/v6.8/<path>`)

- `drivers/gpu/drm/i915/i915_pci.c`, `i915_getparam.c`, `i915_driver.c`, `i915_drv.h`, `i915_gem.c`,
  `i915_gem_gtt.c`, `i915_gem_evict.c`, `i915_ioctl.c`, `i915_query.c`, `i915_perf.c`, `i915_cmd_parser.c`,
  `i915_gpu_error.c`
- `drivers/gpu/drm/i915/gem/i915_gem_execbuffer.c`, `i915_gem_context.c`, `i915_gem_mman.c`,
  `i915_gem_tiling.c`, `i915_gem_domain.c`, `i915_gem_userptr.c`, `i915_gem_dmabuf.c`
- `drivers/gpu/drm/i915/gt/intel_engine_cs.c`, `intel_ring_submission.c`, `gen2_engine_cs.c`,
  `intel_engine_user.c`, `intel_ggtt_gmch.c`, `intel_ggtt_fencing.c`, `intel_reset.c`, `intel_gt.c`,
  `intel_renderstate.c`, `intel_gt_clock_utils.c`, `intel_gpu_commands.h`
- `drivers/gpu/drm/i915/display/intel_display_device.c`, `intel_display_driver.c`, `i9xx_plane.c`,
  `intel_fb.c`, `intel_fbc.c`, `intel_sprite.c`
- `drivers/char/agp/intel-gtt.c`, `drivers/iommu/intel/iommu.c`
- `https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/i915/i915_pci.c` (gen4 still present)
- Downloaded but not cited: `include/uapi/drm/i915_drm.h`, `intel_uncore.c`, `gt/intel_ggtt.c`,
  `gt/intel_gtt.c`, `gem/i915_gem_busy.c`, `gem/i915_gem_wait.c`, and several other i915 files.

### Mesa (local, `C:\code\GIT\Yes_We_Vul-can_x200\third_party\mesa`)

- `src/gallium/drivers/crocus/crocus_batch.c`, `crocus_bufmgr.c`, `crocus_fence.c`, `crocus_screen.c`,
  `crocus_query.c`, `crocus_state.c`, `crocus_context.c`
- `src/intel/vulkan_hasvk/anv_device.c`, `anv_batch_chain.c`, `anv_gem.c`
- `src/intel/dev/i915/intel_device_info.c`, `src/intel/common/i915/intel_gem.c`
- `src/intel/genxml/gen40.xml`, `gen45.xml`
- `src/vulkan/runtime/vk_drm_syncobj.c`, `src/vulkan/wsi/wsi_common_x11.c`

### Web

- https://docs.kernel.org/6.8/gpu/rfc/xe.html (Xe platform scope; fetched)
- https://git.almalinux.org/rpms/xorg-x11-server/raw/branch/c8s/06_use-intel-only-on-pre-gen4.diff (fetched)
- https://www.fsfla.org/pipermail/linux-libre/2024-June/003543.html (GM45 DP report; fetched)
- https://gitlab.freedesktop.org/drm/i915/kernel/-/issues/5806 (fetch blocked; title and fix known from
  search summaries only)
- https://lore.kernel.org/dri-devel/3dbe7c30-dfef-0cde-b9cb-2ffdcb460113@intel.com/ and
  https://lists.freedesktop.org/archives/intel-gfx/2022-May/298247.html (search-result summaries only; the
  latter returned 403 on fetch)
- https://gitlab.freedesktop.org/mesa/mesa/-/issues/5134 and https://gitlab.freedesktop.org/mesa/mesa/issues/1721
  (fetch blocked; titles only)
- https://lists.debian.org/debian-x/2016/07/msg00116.html and
  https://bugs.launchpad.net/ubuntu/+source/xorg-server/+bug/1604819/comments/3 (search-result summaries only)

### Added by the verification pass (all fetched 2026-11-22)

- `https://raw.githubusercontent.com/torvalds/linux/v6.8/<path>` re-downloaded for every kernel file cited
  above, plus `drivers/gpu/drm/i915/i915_vma.c`, `i915_scheduler.c`, `drivers/gpu/drm/drm_ioctl.c`,
  `include/uapi/linux/dma-buf.h`, `include/uapi/drm/i915_drm.h`, `Makefile` (VERSION 6, PATCHLEVEL 8,
  SUBLEVEL 0)
- `https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/i915/i915_pci.c` and
  `.../master/Makefile` (master identified itself as 7.4.0-rc4)
- https://github.com/torvalds/linux/commit/451374eef622fca6f00eeeda89aaccb45a30a149.patch and
  https://github.com/torvalds/linux/commit/7b1d6924f27ba24b9e47abb9bd53d0bbc430a835.patch (reloc_iomap fix)
- `https://git.launchpad.net/ubuntu/+source/xorg-server/plain/debian/patches/series?h=ubuntu/jammy-updates`,
  `.../debian/patches/06_use-intel-only-on-pre-gen4.diff?h=ubuntu/jammy-updates`,
  `.../debian/changelog?h=ubuntu/jammy-updates`,
  `.../hw/xfree86/drivers/modesetting/driver.c?h=ubuntu/jammy-updates`
- `https://gitlab.freedesktop.org/xorg/xserver/-/raw/xorg-server-21.1.4/glamor/glamor_egl.c`
- Mesa files read in addition to the list above: `src/gallium/drivers/crocus/crocus_context.h`,
  `crocus_blt.c`, `crocus_genx_macros.h`, `src/util/u_sync_provider.c`, `src/vulkan/wsi/wsi_common.c`,
  `src/vulkan/registry/vk.xml`

---

## Verification log (independent pass)

Independent adversarial pass, 2026-11-22. Method: every v6.8 kernel file cited above was downloaded again from
`raw.githubusercontent.com/torvalds/linux/v6.8/` and the cited line ranges were printed and read; Mesa
citations were read in `third_party/mesa`; web sources were re-fetched where the server allowed it. No
hardware was touched, so everything below is "what the source says", not observed behaviour. Line numbers
in the body were found accurate to within a few lines unless noted.

### Outcome per key claim

| # | Claim | Outcome | How checked |
|---|---|---|---|
| 1 | No PPGTT, no LLC, 32-bit relocs, one shared GGTT | confirmed | `i915_pci.c:200-241` (no `ppgtt_type`/`has_llc`/`has_64bit_reloc`), `i915_getparam.c:65-67`, `i915_drv.h:693`, `gt/intel_gt.c:520-525` (kernel VM is the GGTT unless PPGTT > aliasing) |
| 2 | Execbuf feature params hard-coded to 1 | confirmed | `i915_getparam.c:127-157`, all eleven named params are in the group |
| 3 | SYNCOBJ + SYNCOBJ_TIMELINE unconditional; vk_drm_syncobj gets CPU_WAIT + TIMELINE | confirmed | `i915_driver.c:1812-1815`; `drm_ioctl.c:249-254` maps the caps to the driver features; Mesa `u_sync_provider.c:141-146` sets `timeline_wait` from `DRM_CAP_SYNCOBJ_TIMELINE`; `vk_drm_syncobj.c:687-699`; `anv_device.c:1758-1760` |
| 4 | Context create works on gen4/5; MI_SET_CONTEXT emitted on RCS | confirmed | `gem/i915_gem_context.c:2274-2275`, `gt/intel_engine_cs.c:306-322`, `:553-557`, `gt/intel_ring_submission.c:569-590`, `:688-770`, `:913-955`, `:997`. Stronger than stated: the gen4/5 size can never be 0 |
| 5 | crocus does not rely on saved state, re-dirties all state per batch | **corrected** | `crocus_state.c:9087-9141` is a specific list, not everything; invariant packets and several non-pointer packets are not re-emitted (section 2 rewritten) |
| 6 | No gen check on `EXEC_OBJECT_PINNED`; relocations allowed below gen12; softpin impractical in shared GGTT | confirmed for the code facts; impracticality remains inference | `gem/i915_gem_execbuffer.c:431-432`, `:509-511`, `:524-526`, `i915_vma.c:821-835`, `i915_gem_gtt.c:116-125`, `i915_gem_evict.c:372-413`. Not tested on hardware |
| 7 | Mesa uses relocations pre-gen8; crocus exec flags | confirmed | `anv_device.c:1689-1690`, `:1755-1756`; `crocus_batch.c:870-909` |
| 8 | No scheduler; RCS0 + VCS0 only | confirmed | `gt/intel_engine_user.c:94-135`; grep of `gt/intel_ring_submission.c` and `i915_scheduler.c` shows no `->schedule =` assignment outside execlists/GuC files (those two were not downloaded; the absence in the ring backend is what matters); `i915_pci.c:239`; `gem/i915_gem_context.c:180-181` |
| 9 | No cmd parser on gen4; non-secure batches unless SECURE (master + CAP_SYS_ADMIN) | confirmed | `i915_cmd_parser.c:961-963`, `:1589-1602`; `gt/gen2_engine_cs.c:271-291`; `gt/intel_ring_submission.c:1156`; `gem/i915_gem_execbuffer.c:3407-3418`; `i915_drv.h:681` |
| 10 | GTT size from BIOS page-table size, mappable = GMADR BAR, 16 fences | confirmed with a caveat | `intel-gtt.c:450-516`, `:518-549`, `:1431-1437`; `gt/intel_ggtt_gmch.c:77-91`; `gt/intel_ggtt_fencing.c:850-860`. Caveat added in 1.2 (no default case in the G4x switch). X200 values still need hardware |
| 11 | mmap flavours, PREAD/PWRITE/SET_DOMAIN, crocus shadow batches | confirmed | `gem/i915_gem_mman.c:79-80`, `:834-863`; `i915_gem.c:466-470`, `:748-752`; `gem/i915_gem_domain.c:557-558`; `crocus_batch.c:222`, `:830-836`; `crocus_bufmgr.c:431`, `:887-902` |
| 12 | Userptr and SET_CACHING(cached) allowed via `has_snoop` | confirmed | `gem/i915_gem_userptr.c:502-507`, `gem/i915_gem_domain.c:365-366`, `i915_pci.c:205` (and gm45_info does not override it, unlike i965g/i965gm) |
| 13 | Reset is full-GPU `g4x_do_reset`; no engine reset; display not clobbered; RESET_STATS used by crocus | confirmed | `gt/intel_reset.c:197-232`, `:689-690`, `:806-812`; `i915_pci.c:232`, `:240`; `i915_getparam.c:87-92`; `crocus_batch.c:789-821` |
| 14 | REG_READ whitelist is RCS TIMESTAMP for ver 4-12; G4X upper dword ticks every 1024 ns | confirmed | `i915_ioctl.c:30-38`; `gt/intel_gt_clock_utils.c:132-141`, `:167-168` (body cites `:131-140`, off by one) |
| 15 | Scanout: linear + X-tiled only; 2 pipes; 1 sprite/pipe; 8192x8192; X stride 4096 px; atomic on G4X; FBC off | confirmed | `display/intel_fb.c:255-266`; `display/intel_display_device.c:286-296`, `:320-326`, `:1004-1006`, `:1115-1118`; `display/intel_display_driver.c:137-139`; `display/i9xx_plane.c:723-736`, `:849-851`; `display/intel_fbc.c:1791-1803` |
| 16 | VT-d disabled for G4x/GM45 graphics by quirk | confirmed | `drivers/iommu/intel/iommu.c:4890-4906`, `:2719-2720`, `:193-195` (`igfx_off` sets the same variable). The quirk is skipped if `risky_device()` is true; host-bridge ID on the X200 still needs `lspci` |
| 17 | crocus occlusion via PIPE_CONTROL; no SRM/LRI below gen6; non-secure SRM/LRI behaviour unverified | confirmed | `crocus_query.c:206-221`, `:564-570`, `:607-613`; preprocessor nesting of every `MI_STORE_REGISTER_MEM` / `MI_LOAD_REGISTER_IMM` / `MI_LOAD_REGISTER_MEM` / `crocus_emit_reg` use in `crocus_state.c` checked by script: all are under `GFX_VER >= 6`, `>= 7`, `== 8` or `70/80`; `gen40.xml:816-842`; `gen45.xml:471-476`. The PRM question stays UNVERIFIED |
| 18 | X11 WSI needs DRI3 + Present for hardware; modifiers and explicit sync optional; software path uses MIT-SHM | **corrected** | first two parts confirmed (`wsi_common_x11.c:335-382`, `:441-451`, `:677-680`, `:2694-2711`); MIT-SHM itself requires DRI3 + Present + `sw` + host-memory import, without DRI3 only `PutImage` remains (section 6.2 and WSI design bullet rewritten) |
| 19 | Gen4 still in mainline; Xe starts at Tiger Lake | confirmed | `gm45_info` at line 231 of master `i915_pci.c` (master Makefile: 7.4.0-rc4), `INTEL_GM45_IDS` still in the PCI table (`:808`); `docs.kernel.org/6.8/gpu/rfc/xe.html` re-fetched, quotes match |

### Other statements checked

- `HAS_128_BYTE_Y_TILING` on GM45: was UNVERIFIED, now resolved from `i915_drv.h:717-718` (true). Section 1.5
  and open question 9 updated.
- `I915_PARAM_MMAP_GTT_VERSION`: was UNVERIFIED, now confirmed as 4 (`gem/i915_gem_mman.c:192-195`).
- "PAT can be checked the way hasvk does": wrong, `I915_PARAM_MMAP_VERSION` is constant 1. Section 1.6
  corrected.
- `I915_PARAM_HAS_CONTEXT_ISOLATION`: source-level prediction added to section 2 (render-class bit set).
- Cursor size on GM45: confirmed 256x256.
- Topology query `-ENODEV` condition: read (`max_slices == 0`); gen4 outcome still UNVERIFIED.
- Jammy carries `06_use-intel-only-on-pre-gen4.diff`: confirmed from the Launchpad packaging branch.
- "modesetting provides DRI3 only with glamor": confirmed from xserver source (was stated without a source).
- 5.18 regression: fix commit, author, date, `Fixes:` and `Closes: ...issues/5806` confirmed from the commit
  itself. Issue title, "GM45" attribution and the fixes tag name are still search-result level only (GitLab
  and lore/lists pages returned bot walls or 403 again).
- Mesa issues 5134 and 1721: titles match search results; pages still not readable, status unknown.
- linux-libre GM45 DisplayPort post: re-fetched; kernel versions and symptoms match the body text.
- AlmaLinux copy of the Debian patch: re-fetched; 16 device IDs match, 0x2a42 absent.
- Table row "EXECBUFFER2 / EXECBUFFER2_WR": only `I915_GEM_EXECBUFFER2_WR` appears in the ioctl table
  (`i915_driver.c:1751`); that covers both because `DRM_I915_GEM_EXECBUFFER2_WR` is defined as
  `DRM_I915_GEM_EXECBUFFER2` (`include/uapi/drm/i915_drm.h:467-468`). Correct as written.
- "No BLT engine, blits go on the render ring via `crocus_blt.c`" (marked "not read" in the body): confirmed.
  The BLT code is compiled only for `GFX_VER <= 5` (`crocus_blt.c:32`, `:413-415`), crocus has a single
  batch below gen7 (`crocus_context.c:293`) and submits it with `I915_EXEC_RENDER` (`crocus_batch.c:876`).
- `PIPE_CONTROL` post-sync writes in crocus use the GGTT destination type below gen7
  (`crocus_state.c:8919-8921`), consistent with the gen4.5 genxml field and with the kernel's own gen4
  flush, which emits `GFX_OP_PIPE_CONTROL(4) | PIPE_CONTROL_QW_WRITE` with `PIPE_CONTROL_GLOBAL_GTT`
  (`gt/gen2_engine_cs.c:103-109`).
- Vulkan-scope statements: `VK_KHR_buffer_device_address` is `promotedto="VK_VERSION_1_2"` in
  `src/vulkan/registry/vk.xml:25943`, so "not part of 1.1 core" holds. The statements that
  `pipelineStatisticsQuery`, `VK_KHR_display` and `VK_EXT_external_memory_host` are optional for 1.1 were
  not checked against the Vulkan 1.1 specification text in this pass: **UNVERIFIED here** (they are
  uncontroversial, but no spec section was opened).
- DMA-buf sync-file ioctls exist in v6.8 (`include/uapi/linux/dma-buf.h:179-180`).

### Not checked / still open

- Anything that needs the laptop (GTT size, PAT, DDX, DRI3, host bridge ID, kernel config, 6.8.12 deltas).
- What the gen4 logical context image contains (PRM not opened in this pass).
- Non-secure `MI_STORE_REGISTER_MEM` / `MI_LOAD_REGISTER_IMM` behaviour on GM45 (PRM not opened).
- `xf86-video-intel` SNA DRI3 behaviour (still from memory in the body).
- `wsi_common_display` / `VK_KHR_display` (not read).
- Line citations inside `crocus_fence.c:446-487` and `i915_perf.c`, `i915_gpu_error.c` beyond the first cited
  line were spot-checked only.
