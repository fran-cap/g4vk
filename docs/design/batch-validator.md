# g4vk host-side command-stream validator: design

Status: design only. Nothing was built or run for this document. No driver code, laptop or
container was touched.

Claim tags used throughout:

- **[S]** read in source in this session (file and line given where it matters).
- **[P]** read in the PRM text extraction under `artifacts/reference-text/intel-prm-g45/`
  (`V1a` = `Vol_1a_G45_core_updated.txt`, `V1b` = `Vol_1b_G45_core.txt`, `V2` =
  `Vol_2_G45_3dmedia.txt`, `V4` = `Vol_4_G45_subsystem.txt`; `L` is the line in the `.txt`,
  `p` the `=== PDF PAGE n ===` marker). The rules were located by a search pass over the
  extraction; eight of them were re-read directly for this document (marked **[P*]**). The
  rest should be re-read by the implementer of each rule before the quote goes into code.
- **[C]** read in crocus / isl / the decoder in `third_party/mesa` (`cs` =
  `src/gallium/drivers/crocus/crocus_state.c`).
- **[H]** a hardware finding of this project recorded in `driver/STATUS.md` or
  `docs/research/07`.
- **[R]** recalled, not checked here. **[I]** inferred.

Paths are relative to the repository root unless they start with `src/` (then relative to
`third_party/mesa`).

---

## 0. Summary of decisions

1. **One validator library, three front ends.** `libg4val` works on a self-contained
   *capture* (one execbuf: objects, final GTT addresses, contents, relocation lists, flags,
   optional annotations). Front ends: (a) a new drm-shim, `libg4vk_sim_drm_shim.so`, which
   builds captures at `EXECBUFFER2` on the host and validates them in-process; (b) an offline
   tool, `g4vk-batchcheck`, which reads capture and record files (check, print, diff); (c) in
   a later package, a driver-side dumper (`G4VK_DEBUG=capture`) that writes the same capture
   format on the laptop in front of the real kernel.
2. **The shim is the primary capture point**, because it sees exactly what the kernel would
   see (the ABI) and does not share the driver's bookkeeping. It replaces the no-op
   `EXECBUFFER2` with a model of the i915 relocation contract: it assigns GTT addresses,
   applies relocations as the kernel would (including the `NO_RELOC` skip), writes the
   placements back, and can move objects between execbufs. Without this the driver's
   `NO_RELOC` path is never taken on the host and every pointer aliases (section 1.2).
3. **The walker is new code on top of Mesa's `intel_spec` genxml tables.**
   `intel_print_batch` is reused only for the human-readable dump attached to a finding. It
   cannot be the walker: it prints, it does not track state, and Gen4 genxml has no
   `MI_NOOP`, `MI_BATCH_BUFFER_START` or `MI_BATCH_BUFFER_END`.
4. **Rules are table entries**: id, severity, source, hook, check function, and a unit test
   that builds a batch with the generated `gen45_pack.h`. One hardware finding becomes one
   rule plus one test. 62 initial rules are listed in section 3.
5. **Differential mode** compares a canonical, address-free per-draw record of the
   *resolved* state between a normal run and a run with
   `G4VK_DEBUG=nostatecache,forcereloc`. It needs no hardware rule
   and is the main defence against missed invalidations.
6. **A small in-process annotation channel** from the driver to the shim (found with
   `dlsym`, off by default) gives the emitting source line per packet, the exact extent of
   each state allocation, and BO roles. The validator works without it; with it, findings
   name driver source lines and several checks become exact.
7. **Entry point**: `.\toolchain\run.ps1 -Action validate`, running `toolchain/validate.sh`
   in the existing build container against the Mesa tarball that would be deployed, with
   g4bench and fixed dEQP-VK case lists. No `deqp-runner` dependency.

---

## 1. Capture point

### 1.1 What exists today

- The host pre-check uses `libintel_noop_drm_shim.so` with `INTEL_STUB_GPU_PLATFORM=g4x`
  (`driver/STATUS.md` "Verification at M1/M2") [S]. It is built by `-Dtools=intel,drm-shim`
  in `toolchain/build-mesa.sh:179` [S] and installed with `install : true`
  (`src/intel/tools/meson.build:189-196`) [S]. No script in the repository runs it; the
  "gate B" runs recorded in STATUS (`artifacts/m5b/gate-b-*`, CSVs only) were started by
  hand [I].
- What the no-op shim does (`src/intel/tools/intel_noop_drm_shim.c`) [S]:

  | ioctl | Behaviour | Consequence for g4vk |
  |---|---|---|
  | `GEM_EXECBUFFER2` | `i915_ioctl_noop` (line 546) | `exec_object.offset` is never written back, so `bo->presumed_offset` stays 0 for every BO. `execbuf_add_cmd_buffer` sets `unbound` for any target with `presumed_offset == 0` (`g4vk_queue.c:280`), so **`I915_EXEC_NO_RELOC` is never set under this shim** and `exec_moved` is never counted. Every relocated dword holds only its delta, so pointers into different BOs alias (STATUS line 84 says the same about `INTEL_DEBUG=bat`). |
  | `GEM_CREATE` | allocates from a 4 GiB memfd (`src/drm-shim/device.c`) without clearing | A new BO can hold a freed BO's bytes (`g4vk_bo.c:455` notes it). Read-backs differ between runs. |
  | `GEM_MMAP`, `GEM_MMAP_GTT`/`MMAP_OFFSET` | real `mmap` of the memfd, `MAP_SHARED` | **The shim can read everything the driver wrote**, at execbuf time, through `bo->map` or its own mapping of `mem_fd` at `bo->mem_addr`. |
  | `GEM_SET_TILING` / `GET_TILING` | stores and returns mode and stride, no validation | The driver's X-tiling probe passes whatever it asks for. |
  | `GEM_WAIT`, `GEM_BUSY`, `GEM_MADVISE`, `SET_DOMAIN`, context ioctls | no-op, return 0 | A BO is never busy; the BO cache's `GEM_BUSY` skip path is never taken. |
  | `GETPARAM` | table at lines 226-305; `HAS_EXEC_NO_RELOC`, `HANDLE_LUT`-era params true; `HAS_ALIASING_PPGTT` = none for ver < 6 | Sufficient for g4vk device creation (STATUS M1). |
  | `GET_APERTURE`, `CONTEXT_GETPARAM(GTT_SIZE)` | 2 GiB | matches the hardware. |
  | PRIME | not implemented in `device.c` although the cap reports 1 | No DRI3 swapchain under the shim (also `src/drm-shim/README.md`: no fd passing over X11). |
  | syncobj | stubs in `device.c` (create returns handle 1) | Fences never really signal (STATUS M2). |

- `intel_dump_gpu` (`src/intel/tools/intel_dump_gpu.c`) is an `LD_PRELOAD` ioctl wrapper that
  already captures execbufs, applies relocations with its own addresses and writes AUB with a
  legacy-ring path for ver < 8, and can fake a device with `--platform` [C]. It ignores
  presumed offsets and `NO_RELOC`, and `aubinator` cannot follow a Gen4 ring into the batch
  because genxml lacks `MI_BATCH_BUFFER_START` [C, I]. It is a model for the capture code,
  not a component to reuse.
- The driver's own `INTEL_DEBUG=bat` hook (`g4vk_queue.c:330-445`) prints after the execbuf
  with `decode_get_bo` searching by `presumed_offset`, one batch BO at a time because of the
  missing MI commands [S].

### 1.2 Options weighed

| | A. extended drm-shim | B. hook inside the driver at submit | C. offline tool on a dump |
|---|---|---|---|
| Sees | the kernel ABI: object list, flags, relocation entries, the bytes | the driver's structures (`g4vk_batch_bo`, `g4vk_reloc`, segments) | whatever A or B wrote |
| Independent of driver bookkeeping | yes | no: a relocation the driver forgot to record is invisible, `used` is the driver's claim | as its producer |
| Exercises `NO_RELOC`, moved objects, stale presumed offsets | yes, by construction | only what the real kernel happens to do | no |
| Works on the laptop | no | yes | yes (reads the laptop's dump) |
| Cost in the driver | none | code on the submit path, a library linked into the ICD | none |
| Per-test attribution | in-process: can abort at the offending execbuf | same | needs an index |
| Differential mode | writes record files | writes record files | compares them |

Decision: **A for capture on the host, C for everything that compares or re-reads, and a thin
B later for the laptop**, all three on one library. Reasons:

- The bug class named in the task (a required packet skipped by a cache) is visible in the
  byte stream. The second class the performance work opened, `NO_RELOC` and BO reuse, is only
  visible if the capture point plays the kernel's role. Only A does.
- B's unique value is the laptop: a capture taken there, in front of the real kernel, of the
  execbuf that hung. That needs only a *dumper* in the driver (write the capture file before
  the ioctl, patch final offsets after it), not the validator. The validator then runs
  offline on the host. This keeps the ICD free of validator code and of its failure modes.
- Validating in-process in the shim (not only offline) gives attribution for free: with
  `G4VAL_ABORT=1` the process aborts at the first `error` finding, so the test that is
  running is the one that submitted the bad batch.

### 1.3 The new shim: `libg4vk_sim_drm_shim.so`

Built from one new file in the driver overlay. It must not copy or patch
`intel_noop_drm_shim.c` (third_party is pristine). It reuses it by inclusion:

```c
/* g4sim_shim.c */
#define drm_shim_driver_init g4sim_noop_driver_init
#include "tools/intel_noop_drm_shim.c"      /* static handlers and driver_ioctls[] in this TU */
#undef drm_shim_driver_init

void drm_shim_driver_init(void)
{
   g4sim_noop_driver_init();                 /* device id, devinfo, PCI setup, table */
   driver_ioctls[DRM_I915_GEM_EXECBUFFER2] = g4sim_execbuffer2;
   driver_ioctls[DRM_I915_GEM_CREATE]      = g4sim_gem_create;     /* zero-fill, GTT node */
   driver_ioctls[DRM_I915_GEM_CREATE_EXT]  = g4sim_gem_create;
   driver_ioctls[DRM_I915_GEM_SET_TILING]  = g4sim_set_tiling;     /* kernel's stride checks */
   driver_ioctls[DRM_I915_GEM_BUSY]        = g4sim_gem_busy;
   driver_ioctls[DRM_I915_GEM_WAIT]        = g4sim_gem_wait;
   shim_device.driver_bo_free              = g4sim_bo_free;        /* release the GTT node */
}
```

`driver_ioctls[]` is a non-const static array (line 531) and `shim_device.driver_bo_free`
exists (`src/drm-shim/drm_shim.h:66`) [S]. Per-BO shim state (GTT node, tiling, role, busy
tick, creation ordinal) lives in a side hash table keyed by `struct shim_bo *`, because
`struct i915_bo` cannot be extended from outside. If the include trick breaks on a future
Mesa pin, the fallback is a copy of the ~600-line file in the overlay with its licence
header; the design does not depend on which.

**GTT model.**

- Address space `[0x00100000, 0x80000000)`, a `util_vma_heap`, 4 KiB alignment, one guard
  page after every object. Address 0 is never handed out: the driver treats
  `presumed_offset == 0` as "never placed" (`g4vk_queue.c:232-235`) [S], and on the real GGTT
  low addresses are occupied by the kernel [R].
- An object gets a node the first time an execbuf names it and keeps it until it is evicted
  or closed. Freed ranges go to a quarantine list and are reused last, so a stale pointer
  lands in a hole, not inside a new object.
- Placement is deterministic (first fit on a deterministic heap, PRNG seeded from
  `G4SIM_SEED`, default 1).

**`EXECBUFFER2` model** (the contract, as stated in `i915_drm.h` and relied on by the driver,
`g4vk_queue.c:459-472` [S]; kernel-internal details are [R] and were confirmed on kernel 6.8
only as far as `driver/tools/k1test` goes [H]):

1. Check the ABI the way the kernel would reject it: flags are a subset of
   `RENDER | HANDLE_LUT | BATCH_FIRST | NO_RELOC | FENCE_ARRAY`; `cliprects_ptr == 0` unless
   `FENCE_ARRAY` (the EINVAL that lost the device before M6 [H]); handles valid and unique;
   `batch_len` a multiple of 8 and inside the batch object; every relocation's
   `target_handle` a valid index (`HANDLE_LUT`), `offset + 4 <= size` of its object,
   `offset % 4 == 0`. A violation returns the kernel's errno **and** raises a finding
   (class `abi`).
2. Bind every object that has no node. Compare `exec_object.offset` with the node address
   for every object; `moved = any differs`.
3. Relocations: if `NO_RELOC` is set and `!moved`, skip all lists. Otherwise, for each
   entry, if `presumed_offset != target address`, write `target address + delta` to the
   dword and update the entry's `presumed_offset`. This is the skip the driver's comment at
   `g4vk_queue.c:38-45` describes [S].
4. Write the node addresses to `exec_object.offset`.
5. Build the capture (section 2.1) from the objects as they now are, call
   `g4val_check_execbuf()`, optionally write the record and the capture file.
6. Mark objects busy (below), handle the fence array as the no-op shim does, return 0.

The validator **never trusts step 3**: rule `K-RELOC-VALUE` re-checks every relocation entry
against the final bytes. So a wrong `NO_RELOC` decision by the driver (a dword that does not
hold what its `presumed` field claims) leaves a stale dword, exactly as on hardware, and is
reported.

**Movement modes** (`G4SIM_MOVE`), to exercise stale presumed offsets, the fallback path and
the BO cache:

| Mode | Behaviour | What it exercises |
|---|---|---|
| `none` (default for the differential run) | nodes are stable | steady state: `NO_RELOC` on every execbuf after warm-up, as measured on the laptop (`exec_no_reloc`, STATUS perf section) |
| `evict:N` (default for the rule-check run, N = 7) | after every N-th execbuf, unbind every object not named by it; they get new addresses when next used | another client evicting from the shared GGTT; cached BOs coming back with a stale `presumed_offset`; `NO_RELOC` set by the driver while objects moved; `cmd_buffer_update_presumed` on resubmission |
| `all` | every execbuf rebinds every object at a new address | worst case; every pointer dword must be covered by a relocation entry |
| `random:P` | each object is unbound after an execbuf with probability P/100 | mixed |

Movement is what makes a **missing relocation entry** visible: without it the stale dword
happens to be right. With it the dword points into the quarantine hole and
`K-PTR-RESOLVES` fires. Objects are only moved between execbufs, never while one is being
processed, which is what the kernel guarantees [R].

**Other ioctls.**

- `GEM_CREATE`: zero-fill the new object (the kernel does; needed for deterministic
  read-backs in differential mode).
- `GEM_SET_TILING`: accept X with a stride that is a multiple of 512 and at most the object
  size, Y with a multiple of 128, return the mode and stride set; reject others with EINVAL.
  This is what `driver/tools/tiling_probe` measured on the laptop [H].
- `GEM_BUSY` / `GEM_WAIT`: with `G4SIM_BUSY=n`, an object named by an execbuf reports busy
  for the next n `GEM_BUSY` calls on it or until a `GEM_WAIT` on it; default 0 (never busy).
  n = 1 takes the BO cache's skip-busy path.
- PRIME handle/fd: not in the first packages (section 5.3).

**What the shim deliberately does not do**: execute anything. Render targets, query results
and BLT destinations keep their CPU-written contents. Section 7 lists what follows.

### 1.4 Annotation channel (driver to shim, optional)

The shim and the driver are in one process. Under `G4VK_DEBUG=annotate` the driver looks up
one symbol once at device creation:

```c
/* exported by libg4vk_sim_drm_shim.so; NULL when the shim is not loaded */
void g4vk_capture_annotate(const struct g4val_annotation *a);
p = dlsym(RTLD_DEFAULT, "g4vk_capture_annotate");
```

and calls it immediately before each `EXECBUFFER2` ioctl. The shim keeps the pointer-free copy
and attaches it to the next execbuf on that thread.

```c
struct g4val_site { const char *file; const char *func; uint32_t line; };

struct g4val_annotation {
   uint64_t cmd_buffer_id;        /* serial, not a pointer */
   uint32_t segment, segment_count;
   uint32_t flags;                /* G4VAL_ANN_TRIVIAL_BATCH, ... */
   uint32_t bo_count;             /* roles of exec objects, by handle */
   const struct { uint32_t handle; uint8_t role; uint32_t used; } *bos;
        /* role: BATCH, STATE, TEMP, KERNEL, SCRATCH, APP; used: written bytes */
   uint32_t packet_count;         /* every g4vk_emit / emit_dwords in the passed batch BOs */
   const struct { uint32_t handle, offset, dwords; const struct g4val_site *site; } *packets;
   uint32_t alloc_count;          /* every state_alloc / state_commit in the passed state BOs */
   const struct { uint32_t handle, offset, size, align; const struct g4val_site *site; } *allocs;
   uint32_t hostop_count;         /* dword ranges patched at submit */
   const struct { uint32_t handle, offset, dwords; uint8_t kind; } *hostops;
   uint32_t kernel_count;         /* kernels uploaded, by BO and extent */
   const struct { uint32_t handle, offset, size; uint8_t stage; } *kernels;
   const char *label;             /* optional: test or frame label from G4VK_VALIDATE_LABEL */
};
```

Driver side (package P6): `g4vk_emit`, `g4vk_state`, `g4vk_cmd_buffer_emit_dwords`,
`state_alloc` and `state_commit` gain a `static const struct g4val_site` argument built from
`__FILE__`, `__func__`, `__LINE__`; when `g4vk_debug & G4VK_DEBUG_ANNOTATE` they append to
two dynarrays in `struct g4vk_batch_bo`. Off: one branch on a global per hook, the driver's
existing convention for `G4VK_PERF` (STATUS line 86) [S].

The validator treats annotations as claims to verify, not as truth: `used` must cover every
byte the stream reaches, packet annotations must tile the walked batch exactly
(`K-ANN-TILES`), host-op ranges must contain either `MI_NOOP`s or one well-formed
`3DPRIMITIVE`.

---

## 2. Capture model, walker, state tracker, resolver

### 2.1 Capture (`g4val_capture.h`)

```c
struct g4val_bo {
   uint32_t handle;  uint64_t gtt;  uint32_t size;
   uint32_t exec_flags;                 /* EXEC_OBJECT_* as passed */
   uint8_t  tiling;  uint32_t stride;   /* kernel tiling (SET_TILING) */
   uint8_t  role;    uint32_t used;     /* from annotation, else UNKNOWN / size */
   const uint8_t *map;                  /* contents after relocation; NULL = not captured */
   uint32_t reloc_count;
   const struct g4val_reloc { uint32_t offset, delta, target_index;
                              uint64_t presumed_in;   /* as passed by the driver */
                              bool applied; } *relocs;
   uint64_t create_ordinal;             /* shim GEM_CREATE counter, diagnostics only */
};
struct g4val_capture {
   uint32_t pci_id;  uint64_t stream;   /* fd open ordinal */  uint64_t seq;  /* execbuf ordinal on stream */
   uint64_t exec_flags;  uint32_t batch_start, batch_len;
   bool moved;  bool relocs_skipped;
   uint32_t bo_count;  struct g4val_bo *bos;     /* index 0 is the batch (BATCH_FIRST) */
   const struct g4val_annotation *ann;           /* may be NULL */
};
```

File format `.g4cap` (written by the shim with `G4VAL_CAPTURE=<dir>` for selected execbufs,
by the laptop dumper, and by tests): a chunked binary file, little endian, `"G4CAP1\0\0"`,
then per execbuf a header, the object table, relocation tables, contents (zstd per object)
and the annotation with sites as an interned string table. Contents are stored for the
batch, every object that carries relocations, and every object the resolver dereferenced
(kernels, border colours); other objects are metadata only. `g4val_capture_read/write` are
the only code that knows the layout.

### 2.2 Spec access (`g4val_spec.[ch]`)

- `intel_spec_load(devinfo)` for PCI 0x2a42 gives gen45.xml merged over gen40.xml [C].
- Packet length: `intel_spec_find_instruction` + `intel_group_get_length`
  (`src/intel/decoder/intel_decoder.c:1047-1117`) for everything the XML knows, including the
  variable-length `3DSTATE_VERTEX_BUFFERS` / `VERTEX_ELEMENTS` (DWord Length + bias) and the
  BLT commands, which gen40.xml lists with `engine="render"` [C].
- Hand-coded, as in `genX_cmd_buffer.c:19-25` [S]: `MI_NOOP` (header 0, or MI opcode 0 with
  an identification number), `MI_BATCH_BUFFER_END` (`0x0A << 23`, 1 dword),
  `MI_BATCH_BUFFER_START` (`0x31 << 23`, 2 dwords, bit 7 GTT, bit 8 non-secure, DW1 31:6
  address).
- Field access by cached handle, resolved once at start:

  ```c
  struct g4val_field { uint16_t dword; uint8_t lo, hi; uint8_t type; };
  #define F(group, name) g4val_spec_field(spec, group, name)   /* aborts with the name if missing */
  uint32_t g4val_get(const uint32_t *dw, const struct g4val_field *f);
  ```

  A start-up self-test resolves every handle the rules use; a Mesa pin bump that renames a
  field fails there, not in a rule. Field names checked for this design in
  gen40.xml/gen45.xml [S]: `Kernel Start Pointer` (VS/GS/CLIP/SF), `Kernel Start Pointer 0`
  (WM), `Binding Table Entry Count`, `Sampler Count`, `Sampler State Pointer`,
  `Scratch Space Base Pointer`, `Per-Thread Scratch Space`, `Setup Viewport State Offset`,
  `CC Viewport State Pointer`, `Border Color Pointer`, `Surface Base Address`, `GS Enable`,
  `Clip Enable`, `Global Depth Offset Enable`, `Buffer Starting Address`, `Max Index`,
  `Buffer Ending Address`.
- Address-typed fields give the list of pointer dwords per struct, used by the resolver and
  by the canonicaliser (section 4) to mask pointer bits.
- Unit tests and the driver pack with `genxml/genX_pack.h` (`GFX_VERx10=45`); the validator
  unpacks through the XML tables. The two paths are independent implementations of the same
  layout, which is deliberate.

### 2.3 Walker (`g4val_walk.c`)

```
walk(capture):
  addr = bos[0].gtt + batch_start; level = 0; visited = {}
  loop:
    bo = resolve(addr)            -> K-PTR-RESOLVES if none; role must be BATCH if annotated
    hdr = read32(addr)
    if MI_NOOP: emit event NOOP; addr += 4; continue
    if MI_BATCH_BUFFER_END: emit END; check padding/len rules; break
    if MI_BATCH_BUFFER_START: check bits, target 64-byte aligned, reloc present, target is
        offset 0 of an object in this execbuf, not visited (loop guard); addr = target; continue
    g = find_instruction(hdr)     -> C-UNKNOWN-CMD if none or not in the g4vk whitelist
    n = length(g, hdr)            -> C-LENGTH if != fixed length or runs past bo.used / bo.size
    emit event PACKET(g, addr, dw[0..n))  -> state tracker, then rules with hook ON_PACKET
    addr += 4*n
```

The first-level batch ends at `MI_BATCH_BUFFER_END`; g4vk chains without return (second
level is never used) [S `genX_cmd_buffer.c:63-92`]. Whitelist (everything `g4vk_emit`
produces today, from the sources read): `MI_FLUSH`, `PIPELINE_SELECT`, `PIPE_CONTROL`,
`STATE_SIP`, `STATE_BASE_ADDRESS`, `URB_FENCE`, `CS_URB_STATE`, `CONSTANT_BUFFER`,
`3DSTATE_AA_LINE_PARAMETERS`, `3DSTATE_POLY_STIPPLE_OFFSET`, `3DSTATE_VF_STATISTICS`,
`3DSTATE_PIPELINED_POINTERS`, `3DSTATE_BINDING_TABLE_POINTERS`, `3DSTATE_CONSTANT_COLOR`,
`3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP`, `3DSTATE_DEPTH_BUFFER`, `3DSTATE_DRAWING_RECTANGLE`,
`3DSTATE_VERTEX_ELEMENTS`, `3DSTATE_VERTEX_BUFFERS`, `3DSTATE_INDEX_BUFFER`, `3DPRIMITIVE`,
`XY_SRC_COPY_BLT`, `XY_COLOR_BLT`. P2 confirms the list with a grep over `g4vk_emit(` and
`emit_dwords(` and adds whatever is missing; a new command in the driver then needs one
whitelist line, which is the point.

### 2.4 State tracker (`struct g4val_state`)

One instance per execbuf, reset at its start. **Nothing is inherited**: there are no
hardware contexts on Gen4, other clients' batches run in between, and the kernel disables
CONSTANT_BUFFER save/restore (`docs/research/07` E3) [S]. Every field has
`{value, valid, seq}` where `seq` is the packet ordinal of the last emission, and `site`
from the annotation.

| Group | Fields | Invalidated by |
|---|---|---|
| pipeline | `select` (3D/media), `flushed_since_3d` (an MI_FLUSH with no 3D packet after it) | execbuf start |
| bases | general, surface, indirect base; upper bounds; `sba_seq` | execbuf start |
| pointers | `pp` (6 pointers, GS/CLIP enable), `btp` (5 offsets) | `STATE_BASE_ADDRESS` (rule O-03) |
| URB | 5 fences, `fence_seq`; `cs_urb` (entries, size) | execbuf start; marked *stale* when the unit states reached through a newer `pp` carry other entry counts or sizes than those in force at `fence_seq` (rule O-05) |
| CURBE | `valid`, address, length | `URB_FENCE` (rule O-04), execbuf start |
| framebuffer | `depth_buffer` (6 dw), `drawing_rect` | execbuf start |
| vertex | `ve` (dwords), `vb[17]`, `ib`, `vb_defined` mask | execbuf start |
| misc non-pipelined | `sip`, `aa_line`, `poly_stipple_offset`, `vf_statistics`, `constant_color`, `depth_offset_clamp`, `line_stipple`, `poly_stipple_pattern` | execbuf start |
| caches | `render_dirty` (a 3DPRIMITIVE or BLT since the last render-cache flush), written-range list per target BO, `tex_invalidate_seq`, `isc_invalidate_seq` | flush packets |
| engine | last engine used (`3D` / `BLT`), `flush_since_engine_switch` | |
| events | ordinals of draws, BLTs, post-sync PIPE_CONTROLs | |

### 2.5 Resolver (`g4val_resolve.c`)

At every `3DPRIMITIVE` (and at host-op placeholder ranges, see below) the resolver follows
the pointers of the current state through the final addresses and produces
`struct g4val_draw`:

```
pp.VS -> VS_STATE (7 dw) -> kernel, sampler table (Sampler Count), scratch
pp.GS -> GS_STATE (if GS Enable)
pp.CLIP -> CLIP_STATE (if Clip Enable) -> kernel, CLIP_VIEWPORT
pp.SF -> SF_STATE -> kernel, SF_VIEWPORT (with scissor)
pp.WM -> WM_STATE -> kernel (KSP0; single kernel on Gen4), sampler table -> border colours
pp.CC -> COLOR_CALC_STATE -> CC_VIEWPORT
surface base + btp.VS / btp.PS -> binding table (Binding Table Entry Count entries)
     -> SURFACE_STATE each (surface base + entry) -> surface BO, offset, tiling, format...
CONSTANT_BUFFER -> CURBE bytes ((len+1)*64)
ve + vb[] + ib, depth buffer -> BO, drawing rectangle, fences, cs_urb, misc
```

Addressing on Gen4 as g4vk programs it [S `genX_draw_emit.c` emit_state_base_address]: General State Base is 0,
so unit states, kernels, viewports, samplers, scratch and CURBE are absolute GTT addresses
written through relocations; binding tables and SURFACE_STATEs are offsets from Surface
State Base, which is the current state BO. `intel_batch_decoder.c:1515-1531` makes the same
assumption for PIPELINED_POINTERS [C].

Every dereference goes through `g4val_deref(addr, size, align, what)`, which is where the
invariant rules of class K hook: the address must fall in an object of this execbuf
(`K-PTR-RESOLVES`), the whole extent must be inside it (`K-PTR-EXTENT`), inside its written
bytes and, with annotations, inside one allocation and starting at its start
(`K-STATE-WRITTEN`), and the dword that held the pointer must be covered by a relocation
entry whose target is that object (`K-PTR-HAS-RELOC`; exempt: absolute constants such as
the SBA bounds, and surface-base-relative offsets).

Sizes: fixed struct lengths from genxml; binding table = entry count x 4 bytes; sampler
table = 16 bytes per entry, entry count from the annotation's allocation extent, else
`Sampler Count * 4` (the field counts groups of four [P V2 L6259-6551, "[0,4]"; encoding
[R]]); kernel extent from the annotation's kernel table, else to the end of the object.

Resolution is memoised per `(pointer value, epoch)`, where the epoch advances at
PIPELINED_POINTERS, BINDING_TABLE_POINTERS, SBA and CONSTANT_BUFFER; consecutive draws
with unchanged pointers cost a few compares.

**Host-patched dwords.** The capture is taken at the execbuf, after `run_host_ops`
(`g4vk_queue.c:716-721`) [S], so a patched `3DPRIMITIVE` is an ordinary packet and an
unpatched or skipped one is six `MI_NOOP`s. With annotations the walker knows which ranges
were placeholders and resolves a draw record for them even when they are NOOPs (flagged
`skipped`), so that the state emitted for an indirect draw is checked whatever the indirect
buffer held under the shim.

---

## 3. Rule set

### 3.1 Form of a rule

```c
enum g4val_sev  { G4VAL_HANG, G4VAL_UNDEFINED, G4VAL_RENDER, G4VAL_ABI, G4VAL_WARN };
enum g4val_hook { ON_EXEC_BEGIN, ON_PACKET, ON_DRAW, ON_SURFACE, ON_SAMPLER, ON_BLT,
                  ON_DEREF, ON_EXEC_END };

struct g4val_rule {
   const char *id;            /* stable, e.g. "O-04" */
   const char *name;          /* "CONSTANT_BUFFER after URB_FENCE" */
   enum g4val_sev sev;
   const char *source;        /* "PRM-G45 V1a 3.4.1 p33; research/07 A3" */
   enum g4val_hook hook;
   void (*check)(struct g4val_ctx *ctx, const struct g4val_event *ev);
};
#define G4VAL_RULE(id, name, sev, source, hook, fn) ...   /* one line in g4val_rules.def */
```

- `HANG`: measured on this hardware, or PRM text that names a hang. `UNDEFINED`: PRM "must"
  / "UNDEFINED". `RENDER`: wrong output expected. `ABI`: the kernel would reject or
  mis-relocate. `WARN`: PRM "should", crocus practice without a documented rule, or a rule
  whose applicability to GM45 is unverified. The gate fails on everything but `WARN`.
- A finding is `{rule, capture stream/seq, packet address, draw ordinal, site of the
  offending packet, site of the packet that set the conflicting state, message}`. Findings
  are de-duplicated on `(rule, site, conflicting site)` with a count.
- Waivers: `driver/ci/g4val-waivers.txt`, lines `rule-id  site-glob  reason`. A waived
  finding is counted and listed, never silent. A waiver is how a ruling by the owner that
  "this PRM sentence does not apply" is recorded.
- **Adding a rule for a hardware finding**: (1) one check function in the `g4val_rules_*.c`
  file of its class; (2) one `G4VAL_RULE` line with the STATUS section as source; (3) one
  test in `tests/rules/` that takes the golden draw from the builder, applies the one
  mutation that reproduces the construct and expects exactly this rule id; (4) if a
  capture of the hang was dumped on the laptop, add it under `tests/captures/` with the
  expected finding. `g4vk-batchcheck rules --list` prints the table for STATUS.

### 3.2 Rules

Sev: H hang, U undefined, R render, A abi, W warn. "Tracks" names what the check needs.

**O: ordering and re-emission (per execbuf)**

| Id | Rule | Sev | Source | Tracks |
|---|---|---|---|---|
| O-01 | A 3D-pipeline command (anything of type 3 other than PIPELINE_SELECT, and PIPE_CONTROL) appears only after a `PIPELINE_SELECT(3D)` in the same execbuf | U | [P] V1a s.3.3 L1616 "Issuing 3D-pipeline-specific commands when the Media pipeline is selected ... is UNDEFINED"; project: no hardware contexts, the previous client's selection is unknown (`genX_cmd_buffer.c:123-127`) [S] | `select` |
| O-02 | `PIPELINE_SELECT` is immediately preceded by `MI_FLUSH` (only MI_NOOP between) | U | [P] V1a s.3.3 L1629, s.3.10.1 L2832; `research/07` A5; [C] `cs:1265-1273` | previous packet |
| O-03 | After `STATE_BASE_ADDRESS`, both `3DSTATE_PIPELINED_POINTERS` and `3DSTATE_BINDING_TABLE_POINTERS` are re-sent before the next `3DPRIMITIVE` | U | [P] V1a s.3.6.1 L2343-2368; `research/07` A2; [C] `cs:5612-5634` | `sba_seq` vs `pp.seq`, `btp.seq` |
| O-04 | After `URB_FENCE`, `CONSTANT_BUFFER` is re-sent before the next `3DPRIMITIVE` (when any unit reads CURBE) | U | [P*] V1a s.3.4.1 L1782-1784 "Modifying the CS URB allocation via URB_FENCE invalidates any previous CURBE entries"; `research/07` A3 | `fence_seq` vs `curbe.seq` |
| O-05 | After a `PIPELINED_POINTERS` that changes any unit's Number of URB Entries, URB Entry Allocation Size, or GS/CLIP Maximum Number of Threads, a `URB_FENCE` follows before the next `3DPRIMITIVE` or `CONSTANT_BUFFER` | U | [P] V1a L1723-1732, s.3.10.7 L2937-2944 | URB fields of the units at `fence_seq` vs now |
| O-06 | `CONSTANT_BUFFER` only after `CS_URB_STATE` and `URB_FENCE` in this execbuf | U | [P*] V1a s.3.10.8 L2957-2960 | seq compare |
| O-07 | Every execbuf that draws sends a valid `CONSTANT_BUFFER` before its first `3DPRIMITIVE` | H | kernel `ECO_CONSTANT_BUFFER_SR_DISABLE`, `research/07` E3 ("stored address may no longer be valid, leading to a GPU hang") | `curbe.valid` at draw |
| O-08 | Before each `3DPRIMITIVE`, all of: SBA, PIPELINED_POINTERS, BINDING_TABLE_POINTERS, URB_FENCE, CS_URB_STATE, DRAWING_RECTANGLE, DEPTH_BUFFER, VERTEX_ELEMENTS, at least the VBs the elements use, and (RANDOM access) INDEX_BUFFER have been sent in this execbuf | U | [P] V1a s.3.10.9 L2967, list s.3.10.5 L2880-2893; project: nothing survives an execbuf (`g4vk_cmd_buffer.c:430-432`) [S] | valid bits |
| O-09 | Before each `3DPRIMITIVE`, the once-per-context state crocus relies on has been sent in this execbuf: STATE_SIP, AA_LINE_PARAMETERS, POLY_STIPPLE_OFFSET, VF_STATISTICS; CONSTANT_COLOR if a blend factor uses it; GLOBAL_DEPTH_OFFSET_CLAMP if WM enables global depth offset | R | [C] `cs:1365-1410`; project (same reason as O-08) | valid bits, unit fields |
| O-10 | `URB_FENCE` (3 dwords) does not cross a 64-byte boundary of its GTT address | H | [P*] V1a s.3.4.1 note 5 L1733-1735 "To workaround a silicon issue ..."; `research/07` A1 | packet address |
| O-11 | An `MI_FLUSH` with State/Instruction Cache Invalidate precedes each `STATE_BASE_ADDRESS` (no draw between) | W | [P*] V1a L2372-2373 "should always be programmed prior to". crocus does not on gen < 6 [C]; g4vk does at segment start only (`emit_render_context`), not at a state-BO switch inside a segment [S]. Expected first finding, needs a ruling | `isc_invalidate_seq`, draws since |
| O-12 | Every execbuf that reuses the GTT range of an object seen with other contents starts its 3D work with `MI_FLUSH(State/Instruction Cache Invalidate)` before the first draw | R | [P] V1b s.5.3.10.2 L5940 "The instruction/state cache must be invalidated prior to reallocation of physical state/instruction memory"; `artifacts/perf/design.md` s.1.1 hazard 2 | first flush of the execbuf |
| O-13 | `3DSTATE_DEPTH_BUFFER` and `3DSTATE_DRAWING_RECTANGLE` are followed by a full pointer re-emit before the next draw (the PRM asks for nothing here: non-pipelined commands flush implicitly, [P] V2 L13941) | W | driver convention (`genX_draw_emit.c` emit_framebuffer, "Conservative, not a documented rule") [S]; kept as a tripwire for the cache | seqs |
| O-14 | Batch chain: each batch object ends in `MI_BATCH_BUFFER_END` or `MI_BATCH_BUFFER_START`; `batch_len` and every chained object's used length are multiples of 8, padded with `MI_NOOP`; BBS target is 64-byte aligned, bits 7 (GTT) and 8 (non-secure) set | U | [P] V1a s.6.10 L6809; V1b s.1.5 L661-875 | walker |
| O-15 | Every execbuf that rendered or blitted ends with `MI_FLUSH` (render cache not inhibited) after the last draw/BLT | R | project: host operations and CPU jobs read results through WC maps (`g4vk_queue.c:30-34`, STATUS "Indirect draws") [S] | `render_dirty` at END |

**C: command contents**

| Id | Rule | Sev | Source | Tracks |
|---|---|---|---|---|
| C-01 | Only whitelisted opcodes; length field equals the genxml length (or a legal variable length) | U | walker; [P] "All reserved fields must be programmed to 0s" V1b L9005-9024 | spec |
| C-02 | `URB_FENCE`: VS <= GS <= CLIP <= SF <= CS <= 384, VS fence > 0, all six reallocation bits consistent with changed regions | U | [P] V1a L1712-1714, L1881-1982, L1918, L1788-1803 | packet |
| C-03 | Each enabled stage's fence span >= Number of URB Entries x (Allocation Size + 1) from its unit state; CS span >= `cs_urb` entries x size | H | [P] V2 s.2.7.6 L3139-3145; a short URB starves the stage (GS minimum text V2 L3223-3265 names a hang) | fences x units |
| C-04 | `CS_URB_STATE`: entries 0..4, size 0..31. `CONSTANT_BUFFER`: Valid only with CS entries > 0 and a non-empty CS region; Buffer Length <= CS allocation size; address 64-byte aligned; if not Valid, every unit's Constant URB Entry Read Length is 0 | U | [P] V1a s.3.5.3 L2090-2117, s.3.5.4 L2138, L2181-2183, L2200-2228 | packet x units |
| C-05 | `STATE_BASE_ADDRESS`: bases 4 KiB aligned; a non-zero upper bound is above its base; General State Base is 0 (project invariant: all general-state pointers are absolute) | U | [P] V1a L2398-2544; [S] `genX_draw_emit.c` emit_state_base_address | packet |
| C-06 | `PIPELINED_POINTERS`: unit pointers 32-byte aligned, CC 64-byte aligned; GS enabled implies CLIP enabled | U | [P] V2 s.2.5.2 L2175-2289, L2223 | packet |
| C-07 | `BINDING_TABLE_POINTERS`: offsets 32-byte aligned, below 64 KiB, non-zero for VS and PS when the unit's Binding Table Entry Count > 0, inside the Surface State Base object | U | [P] V2 s.2.5.3 L2343-2420, V4 s.4.7.1 L5733-5755; [C] `crocus_batch.h` "U16 offset"; [S] offset 0 is never handed out (`g4vk_cmd_buffer.c:315-318`) | packet x bases |
| C-08 | `VERTEX_BUFFERS`: 1..17 whole entries, each index 0..16 once per packet, pitch <= 2047 | U | [P] V2 s.3.4.1 L4939-4965, s.3.4.2 L5010-5043 | packet |
| C-09 | `VERTEX_ELEMENTS`: 1..18 elements, no partial element, increasing Destination Element Offset `i*4`, component 0 not NOSTORE and no STORE after NOSTORE, every referenced VB index defined, source offset <= 2047 | U | [P] V2 s.3.5.1 L5185-5204, s.3.5.2 L5245-5339; [C] `cs:3880-3882` | packet x `vb_defined` |
| C-10 | VB and IB objects are linear (kernel tiling NONE); IB start aligned to the index size, end on an index boundary, start <= end, both in one object | U | [P] V2 L5059-5088, s.3.3.1 L4730-4853 | packet x BO |
| C-11 | `3DPRIMITIVE`: Instance Count >= 1; topology not reserved (00h, 15h, 17h-1Fh); no ADJ / LINELOOP / QUAD topologies while GS is disabled (driver lowers them); RANDOM needs a valid IB; RECTLIST only with CLIP disabled or non-NORMAL clip mode and viewport transform off | U | [P*] V2 L5529-5531 "A value of 0 is UNDEFINED"; L5588-5611; Table 2-1 L1590-1721 | packet x state |
| C-12 | `DRAWING_RECTANGLE`: min <= max, max <= 8191, inside every bound render target and the depth buffer | U | [P] V2 s.7.3.5.1 L11385-11480, s.8.3.1 L13582 | packet x surfaces |
| C-13 | `PIPE_CONTROL`: post-sync op != 0 needs a QWord-aligned address with a write relocation and `EXEC_OBJECT_WRITE`; Depth Stall only with Write PS Depth Count and never together with a render-cache flush; bits 9/10 only as G4X defines them | U | [P] V2 s.2.8.4 L4157-4453; [C] `cs:8554-8588`, `cs:8908-8921` | packet x reloc |
| C-14 | `MI_FLUSH`: Global Snapshot Count Reset never set | W | [P] V1b s.1.7 L1406-1465 | packet |
| C-15 | `3DSTATE_DEPTH_BUFFER`: 6 dwords; SURFTYPE_NULL or {tiled, Y-major walk}; format in {D32_FLOAT_S8X24, D32_FLOAT, D24_UNORM_S8_UINT, D16_UNORM}; pitch a multiple of 128 and >= width x cpp; base 4 KiB aligned; Depth Coordinate Offset X/Y low 3 bits zero and only with a non-array 2D LOD 0 surface | H | [P*] V2 L14773 "The Depth Buffer, if tiled, must use Y-Major tiling"; L14888-14895 (D24_UNORM_X8_UINT is "Reserved"); L14903-14934; L15131-15182; `research/07` D4, D5 ("Fixes GPU hangs"), D6; [C] `isl_gfx4.c:49-65` | packet x BO |
| C-16 | Depth buffer versus render targets: same surface type (unless NULL), same width, height and LOD except for non-array 2D at LOD 0, same depth / view extent | U | [P] V2 L14729, L14949-15064; V4 s.4.7.2.1 L5799-5818. Expected to need rulings for the cube-face and mip paths in `emit_framebuffer` [S] | depth x RT surfaces |

**U: unit states (checked per draw on the resolved state)**

| Id | Rule | Sev | Source |
|---|---|---|---|
| U-01 | Kernel pointers 64-byte aligned, resolve into an object of this execbuf through a relocation, extent inside the object | H | [P] V2 L6259 ff., L13114 ff.; [C] `cs:4883-4884` (absolute relocated KSP on Gen4) |
| U-02 | Vertex URB Entry Read Length >= 1 in VS, GS (if enabled), CLIP, SF; Setup URB Entry Read Length >= 1 in WM | U | [P] V2 L6259-6551 "It is UNDEFINED to set this field to 0", L7014-7147, L8865-9182, L12211 ff., L13114 ff. |
| U-03 | Maximum Number of Threads within range: VS <= 31 (32 threads), GS <= 1, CLIP <= 1, SF <= 23, WM <= 49; with 2 GS/CLIP threads the stage's URB entry count is even | U | [P] V2 L6259-6551, L7014, L8865, L12211, L13114-13346; V1a s.3.2.5.1 L1552-1554 (10 EUs x 5); [C] `intel_device_info.c:150-152`, `cs:6685` |
| U-04 | Number of URB Entries: VS in {8,12,16,32,64}; GS/CLIP 1..32 when enabled; CLIP >= 5 (>= 10 and even for two threads); SF 1..64; allocation sizes within crocus's limits table (VS/GS/CLIP <= 5, SF <= 12, CS <= 32) | H | [P] V2 L6480-6551, L3223-3265 ("the system would hang ..."); [C] `cs:678-684`, `cs:6685-6692` |
| U-05 | Constant URB Entry Read Offset/Length of VS, CLIP and WM lie inside the CURBE (`CONSTANT_BUFFER` length), and the VS reads at least one unit | H | [P] V1a L2200-2228; [C] `cs:857-862` "The pre-gen6 VS requires that some push constants get loaded no matter what, or the GPU would hang" |
| U-06 | Dispatch GRF Start Register <= 15; GRF Register Count in range; Thread Priority 0 | U | [P] V2 L6259-6551, L13114-13346 |
| U-07 | Scratch: if Per-Thread Scratch Space != 0 the base pointer is 1 KiB aligned, relocated with write, and the object holds per-thread size x max threads | H | [P] V2 L6259-6551; [C] `cs:4900-4918` |
| U-08 | WM: at least one dispatch enable set when Thread Dispatch Enable is set, and only combinations valid on CTG | U | [P] V2 s.8.5.1 L13500-13537, L15245-15356 (table garbled in the extraction: re-read the PDF before coding) |
| U-09 | WM Kill Pixel is set when CC alpha test is enabled; WM Computed Depth is clear when the depth buffer is SURFTYPE_NULL; Thread Dispatch Enable is set when any bound render target has a channel write enabled or the kernel writes depth | U | [P] V2 L13406-13448, s.8.4.3.1 L14238-14248 |
| U-10 | WM Statistics Enable equals CC Statistics Enable | R | [P*] V2 L13328 ("UNPREDICTABLE value for PS_DEPTH_COUNT") |
| U-11 | CC: logic op enabled only if every bound render target with writes is a non-sRGB UNORM format; blend and logic op never both | H | [P*] V2 L16834-16838; [H] STATUS line 387 and M5a hang table: `logic_op.r32g32b32a32_uint` hangs the GPU |
| U-12 | CC: depth write only with a non-NULL depth buffer; stencil test or write only with D24_UNORM_S8 or D32_FLOAT_S8X24; alpha test only with UNORM/FLOAT targets and (crocus) at most one target | U | [P] V2 L16913-16971, L17145-17217; [C] `cs:6250-6253` |
| U-13 | Viewport pointers (SF, CLIP, CC) 32-byte aligned and resolved; scissor max <= 8191; SF anti-aliasing off with integer render targets; AA Line Distance Mode set (G4X) | U | [P] V2 L12211-12592, L9178, L17261; [C] `cs:7098-7100` |
| U-14 | CLIP: Negative W Clip Test enabled (G4X), guard-band and viewport-XY tests as crocus sets them, user-clip mask within 8 bits | W | [C] `cs:6665-6723`; `research/07` B1 |
| U-15 | Dual-source blending active implies Color Buffer Blend Enable on target 0 | R | [C] `cs:1564-1580` "Gen4/GM45/ILK can't handle ..."; `research/07` B4 |
| U-16 | [H] A WM with Pixel Shader Computed Depth and a depth buffer at Minimum Array Element != 0 or LOD != 0 | H | [H] STATUS open item 16 and M6: GPU HANG ecode 4:1:fdfffffd, the 3DPRIMITIVE never retires; cause unknown, so the rule is the measured construct |

**S: surfaces (per binding-table entry reachable from a draw)**

| Id | Rule | Sev | Source |
|---|---|---|---|
| S-01 | Binding table and SURFACE_STATE 32-byte aligned; each entry is 0 or a SURFACE_STATE inside the state object (and one allocation, annotated) | U | [P] V4 s.4.7.1 L5733-5755 |
| S-02 | Surface base address resolves through a relocation in the SURFACE_STATE's object; a render target's relocation and exec object carry WRITE | A | [S] `g4vk_queue.c:465` "every object the batch writes carries EXEC_OBJECT_WRITE"; `artifacts/perf/design.md` s.1.3 |
| S-03 | Tiled surface: base 4 KiB aligned; pitch a multiple of 512 (X) or 128 (Y); width <= pitch; SURFTYPE_BUFFER never tiled | U | [P] V4 L6195-6219, L6327-6481; V1b s.4.5.4.3 L4870 |
| S-04 | Render target: not Y-major with a 128-bpp format; g4vk policy: linear or X only | U | [P] V4 L5892, V1b s.4.5.5 L4976-5006; `research/07` D7; [C] `crocus_resource.c:178-188` |
| S-05 | Width/height <= 8192 (2D), 2048 (3D); cube: width == height and Depth 0 (no cube arrays) | U | [P] V4 L6238-6444 |
| S-06 | X/Y Offset (G4X): X a multiple of 4, Y of 2, both zero for linear surfaces and for array index != 0, within the tile | U | [P] V4 L6610-6686; [C] `isl_surface_state.c:681-717` |
| S-07 | All bound render targets agree in size, LOD and type (see C-16) | U | [P] V4 L5799-5818, L6238-6318 |
| S-08 | Render target format is render-capable for G4X; blend enable only on blendable formats; integer formats never blend | R | [P] V2 L17490-17510; isl format table for this devinfo (link `isl_format_supports_rendering`) [C] |
| S-09 | Cube sampled with TEXCOORDMODE_CLAMP needs Cube Face Enables = 111111b | U | [P] V4 L6155-6174 |
| S-10 | [H] A draw never samples a surface that is also bound as a written render target or as the depth buffer of the same draw without the driver's feedback handling (identity: same object and overlapping extent) | W | project; render-to-texture needs explicit flushes [P] V1b s.5.3.8 L5862 |
| S-11 | [H] A null render target (SURFTYPE_NULL) together with a depth buffer at a non-zero layer | H | team-lead brief names this hang; **no STATUS entry was found for it in this session**: the rule's author must locate the finding (or it is U-16) before coding |

**M: samplers (per sampler entry x the surface it is used with, when known)**

| Id | Rule | Sev | Source |
|---|---|---|---|
| M-01 | Sampler table 32-byte aligned, entries inside one allocation; Border Color Pointer 32-byte aligned, relocated, resolves | U | [P] V4 s.4.7.3.1 L7369-7371, L7823-7831 |
| M-02 | [H] Shadow function active (`sample_c`) with a cube or array surface | H | [H] M5a hang table: `texture.shadow.2d_array.*`, `texture.shadow.cube.*`. The sampler/surface pairing is a shader fact: needs the annotation (per-draw sampler-to-surface map) or stays a shader-checker rule. Cross-reference |
| M-03 | [H] Cube surface: address modes only CUBE or CLAMP, identical on all three axes | H | [P] V4 L7765-7774; [H] M5a: REPEAT on a cube sampler hung (`texture.mipmap.cubemap.projected.*`) |
| M-04 | 3D surface: min/mag only NEAREST or LINEAR | U | [P] V4 L7529-7551 |
| M-05 | Reserved encodings unused: mip filter 2, map filter 3-5 and 7, address mode 6-7 | U | [P] V4 L7486-7774 |
| M-06 | Linear or anisotropic filtering only on formats the isl table marks filterable (except with shadow compare) | R | [P] V4 L7486-7551; `research/07` D9 |
| M-07 | 1D surface: wrap mode of the unused axes as crocus forces it | W | [C] `cs:2633-2639` |

**B: blitter**

| Id | Rule | Sev | Source |
|---|---|---|---|
| B-01 | No Y-tiled source or destination: the object's kernel tiling is not Y and the tiling bits are consistent with the pitch unit (dwords when tiled, bytes when linear) | H | [P] V1b s.4.5.5 L4976 "Blt: Linear and X-Major only"; [C] `crocus_blt.c:250-252`; `research/07` D10 |
| B-02 | Pitch < 32768 in the field's unit, dword-aligned for linear; tiled base 4 KiB aligned; cpp <= 4; rectangle inside the destination object | U | [P] V1b s.8.9.15 L10479-10541; [C] `crocus_blt.c:194-210, 308-311` |
| B-03 | Destination relocation has WRITE; source and destination resolve | A | as S-02 |
| B-04 | Overlapping linear source and destination in one object only with equal pitches that are multiples of 64 bytes | U | [P] V1b s.8.7.1 L9005-9024 |
| B-05 | Between a 3DPRIMITIVE and a following BLT, and between a BLT and a following 3DPRIMITIVE, there is an `MI_FLUSH` | R | [P] V1b s.5.3.10.1 L5916 (render cache flushed on a change of engines; whether implicit is ambiguous in the extraction), s.8.6 L8991; [C] `crocus_blt.c:229`; `genX_emit.h:102-105` [S] |
| B-06 | A surface written by a BLT or a draw is sampled only after a render-cache flush and a texture-cache invalidate (`PIPE_CONTROL` Texture Cache Flush on G4X) | R | [P] V1b s.8.6 L8991, V1a s.6.12 L6822; [H] STATUS line 78 (MI_FLUSH does not invalidate the sampler cache on G45); `genX_blt.c:754-817` [S] |

**K: kernel ABI and driver invariants**

| Id | Rule | Sev | Source |
|---|---|---|---|
| K-01 `K-RELOC-VALUE` | For every relocation entry, the dword at `offset` equals `target.gtt + delta` after the shim's kernel model ran | A | i915 relocation contract; `g4vk_queue.c:38-45` [S] |
| K-02 `K-NORELOC` | If `NO_RELOC` is set: every entry's `presumed_offset` equalled the address the driver passed in `exec_object.offset` for its target, and no target was passed with offset 0 | A | [C] `crocus_batch.c:841-852`; `g4vk_queue.c:228-235` [S] |
| K-03 `K-PTR-RESOLVES` | Every pointer the walker or resolver follows lands in an object of this execbuf | H | `artifacts/perf/design.md` s.1.3; a pointer to an unlisted object is unpinned memory |
| K-04 `K-PTR-HAS-RELOC` | Every followed pointer dword is covered by a relocation entry targeting the object it resolves into | A | same; visible only with movement (section 1.3) |
| K-05 `K-PTR-EXTENT` / `K-STATE-WRITTEN` | The pointed-at object extent is inside the BO, inside `used`, and (annotated) is exactly one state allocation | R | task item 3(d); `g4vk_cmd_buffer.c:66-69` (stale contents beyond `used`) [S] |
| K-06 `K-ONE-STATE-BO` | Between two SBAs, every surface-base-relative offset and every unit/viewport/sampler/CURBE pointer resolves into the object the current Surface State Base names (kernels, scratch and app buffers excepted) | R | `g4vk_queue.c:171-174` "No command of a segment points at a state BO outside this range" [S]; this is the stale-pointer-after-switch detector |
| K-07 `K-NO-REWRITE` | No state allocation referenced by an earlier draw of the execbuf differs in content hash at a later draw | H | `artifacts/perf/design.md` s.1.1 "Never rewrite a unit state in place"; needs per-draw hashes, so it runs in the shim (not on a `.g4cap`, which holds final bytes only) with a first-seen hash table per execbuf |
| K-08 `K-WRITE-FLAG` | Every object the stream writes (render targets, depth, BLT destination, PIPE_CONTROL post-sync, scratch) has `EXEC_OBJECT_WRITE`; objects only read do not need it | A | `g4vk_queue.c:465` [S] |
| K-09 `K-OBJ-LIST` | Index 0 is the batch; no duplicate handles; every relocation target is listed; listed objects with relocations pass their complete list (annotated: entry count equals the driver's) | A | `g4vk_queue.c:219-227` [S] |
| K-10 `K-EXEC-FLAGS` | Flag set, `cliprects_ptr`, `batch_len` as in section 1.3 step 1 | A | [H] the pre-M6 EINVAL (STATUS line 79) |
| K-11 `K-ANN-TILES` | Annotated packets tile the walked batch; host-op ranges hold NOOPs or one 3DPRIMITIVE | W | this design |
| K-12 `K-APERTURE` | Sum of object sizes per execbuf under a threshold (default 256 MiB, configurable) | W | shared 2 GiB GGTT, CLAUDE.md |

**X: cross-references, not checked here** (they belong to a shader checker; listed so that
nobody looks for them in this tool): EU mask-stack depth 16 IF / 8 loops (STATUS item 17);
`discard` in a loop (M6); `ld`/`sample_c` message restrictions (`research/07` D3); render
target write rules (V4 s.5.10.6); SIMD16 register alignment; integer divide, `pow`, pull
constants and MRF hazards in elk.

Count: 15 O + 16 C + 16 U + 11 S + 7 M + 6 B + 12 K = 83 entries, of which O-13, K-11, K-12
are tripwires. The first implementation target is the 45 with severity H, U or A that need
no annotation: O-01..O-10, O-14, C-01..C-15, U-01..U-07, U-11, U-12, S-01..S-05, B-01..B-03,
K-01..K-06, K-08..K-10.

Rules likely to fire on the current driver and to need a ruling (waive, lower to W, or fix)
[I]: O-11 (no ISC flush before a mid-segment SBA), C-16 / S-07 (depth versus render-target
geometry on cube faces and mips), U-08 (dispatch combinations, once the table is re-read),
B-05 where a BLT follows a BLT-only prologue. The acceptance criterion "runs clean" in
section 6 means: zero unwaived findings of severity other than W after those rulings.

---

## 4. Differential mode (resolved state per draw)

### 4.1 Principle

Run the same workload twice under the shim with the same seed:

- run A: the driver as shipped;
- run B: `G4VK_DEBUG=nostatecache,forcereloc`.

In both runs the validator writes, for every draw, a **canonical record** of the state the
hardware would use for that draw: what the tracker and resolver hold at the `3DPRIMITIVE`,
with every address replaced by something that does not depend on placement. If the caches
are correct the two record streams are equal. A skipped re-emission shows up as a draw whose
effective state in A is the stale one. No hardware rule is involved.

Run B is also checked against the rules, and run A against the rules with `G4SIM_MOVE=evict`
in a third, rules-only pass (movement changes nothing in the records but is kept out of the
differential pair to keep the two as alike as possible).

### 4.2 Canonical draw record

```
draw_record:
  key           { stream, exec_seq, draw_ordinal }            -- match key (4.4)
  site          annotation site of the 3DPRIMITIVE            -- not compared
  prim          6 dwords of 3DPRIMITIVE (after host patching), or SKIPPED
  select, sip, aa_line, poly_stipple_offset, vf_statistics
  urb           5 fences; cs_urb {entries, size}
  curbe         INVALID | { length, H(bytes) }
  units[6]      per VS, GS, CLIP, SF, WM, CC: DISABLED | H(masked dwords ++ child hashes)
                  children: kernel H(bytes of extent); sampler table = list of
                  H(masked SAMPLER_STATE ++ H(border colour 12 dw));
                  viewports H(SF_VIEWPORT incl. scissor), H(CLIP_VIEWPORT), H(CC_VIEWPORT);
                  scratch = ref(BO)
  bt[VS], bt[PS]  list per entry: NULL | H(masked SURFACE_STATE) ++ ref(surface BO, offset)
  constant_color  4 floats                    (relevant if a blend factor uses it)
  depth_clamp     1 dword                     (relevant if WM Global Depth Offset Enable)
  depth_buffer    masked 6 dw ++ ref(BO, offset)
  drawing_rect    3 dw
  ve              dwords
  vb[i]           for each i referenced by ve: pitch, access type, max index ++ ref(BO, offset)
  ib              (relevant if RANDOM) format, cut index, ref(BO, start), length
```

- **Masked dwords**: the struct's dwords with the bits of every genxml `address` field
  zeroed. For surface-base-relative pointers (binding-table entries) the whole dword is
  replaced by the child hash.
- **`ref(BO, offset)`** is how a pointer to a data object is made placement-free:
  - if the object is a *stream object* (role STATE or TEMP by annotation; without
    annotation: it carries relocations, or SBA / PIPELINED_POINTERS / CONSTANT_BUFFER point
    into it): `H(bytes of the referenced extent)`. The extent is the annotated allocation;
    for a VB without annotation `(max index + 1) x pitch` clipped to the object. This covers
    the vertices of internal draws, draw-parameter VBs (after host patching) and
    `vkCmdUpdateBuffer` data, whose offsets differ between A and B because B consumes more
    state space.
  - otherwise (application memory, images, kernels' scratch): `{ name, offset }` where
    `name` is assigned by **first appearance in the record stream of this process** (alpha
    renaming), and the object's size, tiling and stride are folded into the name's
    definition. GTT addresses, handles and creation ordinals never enter a record: the two
    runs allocate different numbers of internal BOs. A draw that binds the wrong texture is
    a different name sequence from that draw on.
- **Relevance**: components that the hardware would not read for this draw are left out
  (GS unit when GS is disabled, VBs no element references, the index buffer of a SEQUENTIAL
  draw, the depth clamp without depth bias, the constant colour without a constant blend
  factor). This matters because "last emitted value" of unused state may legitimately
  differ: e.g. VB 16 of an earlier draw pointing into a state BO that run A has since left.
  The relevance predicates are a table next to the record definition; a false mismatch is
  fixed by adding a predicate there, with a comment saying why the hardware does not read
  the component.
- Hash: XXH64 (`util/xxhash.h`) [R: present in Mesa's util]; 64 bits are enough for a
  non-adversarial compare, and the blobs are kept so a mismatch is always shown by content.

Besides draws the record stream holds **BLT events** (opcode, raster op, colour, rectangle,
pitches, tiling bits, `ref` of source and destination) and **post-sync PIPE_CONTROL events**
(operation, immediate, `ref` of the destination), in order with the draws. Flushes are
reduced to three booleans per gap between events (render cache flushed, texture cache
invalidated, state/instruction cache invalidated) and compared as *information only*: run B
switches state BOs at other points and so has other SBA + invalidate sequences.

### 4.3 Record file (`.g4rec`)

One file per process (`G4VAL_RECORD=<path>`; `%p` expands to the pid). Content-addressed:

```
header   magic "G4REC1", pci id, G4VK_DEBUG string, seed
blobs    { hash -> kind, length, bytes }     each distinct unit/surface/sampler/viewport/
                                             CURBE/kernel blob once (zstd stream)
names    { name -> size, tiling, stride }
events   per execbuf: { stream, seq, flags, n }, then n events of
         { type DRAW|BLT|POSTSYNC|FLUSHGAP, component hashes / refs, site index,
           age[component] }      -- age: draw ordinal at which this run last emitted it
sites    interned strings
```

State repeats heavily, so the blob table stays small; the events are a few hundred bytes per
draw. Kernels are stored once by hash.

### 4.4 Matching draws

Key `(stream, exec_seq, draw_ordinal)`:

- `stream` is the ordinal of the DRM fd open in the process; `exec_seq` the ordinal of the
  execbuf on that fd; `draw_ordinal` the ordinal of the 3DPRIMITIVE (or annotated
  placeholder) in the walk.
- The execbuf structure is the same in A and B by construction: one execbuf per segment,
  segments are cut by host operations and nothing else (`g4vk_cmd_buffer_split`) [S], and
  none of the four debug switches changes splitting. Batch chaining and state-BO switches do
  differ and are invisible in the key.
- The two runs use the same case-list chunk per process (section 5.2), so files pair by
  name.

If the event *structure* differs (number of execbufs, or the sequence of event types within
one), the tool reports `STRUCTURE` for that execbuf with both sequences and resynchronises
at the next execbuf; if the execbuf counts differ it resynchronises on the next pair of
execbufs with equal event-type sequences and equal `prim` dwords. A structure difference is
either a real bug (a draw dropped) or workload nondeterminism; the runner re-runs that chunk
once in the same mode to tell them apart (A versus A').

### 4.5 Keeping the runs deterministic

| Source | Handling |
|---|---|
| GTT placement, handles, BO cache hits | never enter a record (4.2) |
| Uninitialised object contents | shim zero-fills at `GEM_CREATE` |
| GPU results (nothing executes) | identical garbage (zeros) in both runs; tests that branch on results take the same branch |
| Unwritten bytes inside hashed extents | extents are exact with annotations; without them trailing sampler slots are excluded. A remaining mismatch on unwritten bytes is a finding in itself (K-05) |
| Thread scheduling in multi-threaded tests | case lists for the differential mode exclude the multi-threaded groups (`synchronization.*`, `api.object_management.multithreaded*`, `*.multi_thread*`); `STRUCTURE` reports are retried (4.4) |
| Time and randomness in workloads | dEQP derives seeds from case names [R]; g4bench is deterministic by construction (fixed frame count, `G4B_*`) [S] |
| Program compile order, shader cache | `MESA_SHADER_CACHE_DISABLE=true` and a fresh `XDG_CACHE_HOME` per run; kernels compare by content |
| `G4VK_PERF`, `INTEL_DEBUG` | unset in both runs |
| llvmpipe compute threads | compute dispatches produce no batches; `LP_NUM_THREADS=1` anyway |

### 4.6 Output on mismatch

`g4vk-batchcheck diff A.g4rec B.g4rec`:

```
DIFF chunk-017  stream 0  execbuf 41  draw 7   (genX_draw_emit.c:1862 emit_primitive)
  component  WM_STATE -> sampler[1]
  cached     blob 5f1c...  last emitted at draw 3 (genX_draw_bindings.c:612)
  uncached   blob a07e...  emitted at draw 7 (genX_draw_bindings.c:612)
  fields     Min Mode Filter        NEAREST | LINEAR
             Mip Mode Filter        NONE    | NEAREST
  between draw 3 and draw 7 the cached run emitted: BINDING_TABLE_POINTERS (draw 5),
      STATE_BASE_ADDRESS (draw 6)      <- candidate invalidation event
  first of 212 draws with this difference (same component, same sites)
  reproduce: G4VAL_ONLY=chunk-017:0:41 G4VAL_CAPTURE=out/ validate.sh --rerun chunk-017
```

- Field-level decode of the two blobs through `intel_spec` field iteration; for kernels the
  elk disassembly of both (`intel_disassemble`), for CURBE a hex diff.
- The `age` line and the list of packets the cached run emitted between "last emitted" and
  the draw are the lead to the missed invalidation.
- Grouping by `(component, cached site, uncached site)`; exit status 1 on any DIFF or
  unexplained STRUCTURE.
- A machine-readable `diff.jsonl` with the same content for the summary script.

---

## 5. Integration

### 5.1 Where the code lives

Everything is in the driver overlay, so `toolchain/build-mesa.sh` copies it without changes
(`cp -r "$DRIVER/$OVERLAY_DIR"`, line 114) [S]:

```
driver/src/intel/vulkan_gen4/validate/
  meson.build
  g4val.h                 public API (check, record, report)
  g4val_capture.[ch]      capture model, .g4cap read/write
  g4val_spec.[ch]         intel_spec wrappers, field handles, hand-coded MI commands
  g4val_walk.c            walker, state tracker
  g4val_resolve.c         indirect state resolution, deref checks
  g4val_rules.def         the rule table
  g4val_rules_order.c     O-*          g4val_rules_cmd.c      C-*
  g4val_rules_unit.c      U-*          g4val_rules_surf.c     S-*, M-*
  g4val_rules_blt.c       B-*          g4val_rules_abi.c      K-*
  g4val_record.[ch]       canonical record, .g4rec read/write
  g4val_diff.c            diff engine and report
  g4val_report.c          findings, de-duplication, waivers, decoded context dump
  g4val_annotation.h      struct g4val_annotation (also included by the driver)
  shim/g4sim_shim.c       libg4vk_sim_drm_shim.so
  tool/g4vk_batchcheck.c  check | diff | print | rules | selftest
  tests/                  g4t_builder.[ch], rules/*.c, shim/*.c, captures/*.g4cap
```

Meson (in `validate/meson.build`, entered with `subdir('validate')` from the driver's
`meson.build`; no change to `mesa-wiring.patch` if the subdir is unconditional inside the
driver directory):

- `libg4val` static: `idep_intel_decoder_elk`, `idep_intel_dev`, `idep_genxml`,
  `idep_mesautil`, `idep_isl` (format predicates for S-08, M-06), `idep_intel_compiler_elk`
  (kernel disassembly in reports). All of these are already dependencies of the driver [S
  `meson.build` deps list].
- `g4vk_sim_drm_shim` shared, only `if with_tools.contains('drm-shim')`:
  `dep_drm_shim`, `idep_parson`, `intel_dev_serialize_src` as the no-op shim
  (`src/intel/tools/meson.build:189-196`), plus `libg4val`. `install : true` so that it is in
  the tarball next to `libintel_noop_drm_shim.so`.
- `g4vk-batchcheck` executable, installed to `bin/`.
- Tests under `if with_tests`, suite `g4val`, run by `build-mesa.sh --tests`.
- The validator is **not** linked into `libvulkan_intel_gen4.so`. The driver only gains the
  annotation recorder and, later, the capture dumper (plain file writes).

Zero warnings in `vulkan_gen4`, as for the driver.

### 5.2 Running workloads on the host

What is available in the container [S unless tagged]:

- The image has the Vulkan loader (`libvulkan-dev` in `toolchain/setup-jammy.sh:74`).
- `deqp-vk` is not in the image; it is built by `-Action cts` into the `x200-work` volume
  and packed to `artifacts/x200-deqp-vk-1.4.7.1-core2.tar.zst`, which exists and is visible
  in the container at `/out`. `validate.sh` unpacks it once to `/work/validate/cts`.
- `deqp-runner` is not installed by the image scripts (no occurrence in `toolchain/`). The
  validation runner therefore does not use it.
- `g4bench` builds with the system gcc against the loader (`driver/tools/g4bench/build.sh`)
  and renders off-screen, with `G4B_DUMP` and the `G4B_*` knobs.
- The Mesa under test is the newest `x200-mesa-*-g4vk-*.tar.zst` in `/out`, unpacked to
  `/work/validate/mesa/<sha>`: the validator checks the binary that would be deployed.

Environment per workload process:

```
LD_PRELOAD=$MESA/lib/libg4vk_sim_drm_shim.so
INTEL_STUB_GPU_PLATFORM=g4x
VK_DRIVER_FILES=$MESA/share/vulkan/icd.d/intel_gen4_icd.x86_64.json   (name as installed)
G4VK_DEBUG=annotate[,nostatecache,forcereloc][,stress knobs]
G4SIM_MOVE=...  G4SIM_SEED=1
G4VAL_FINDINGS=$OUT/findings-%p.jsonl  G4VAL_RECORD=$OUT/<mode>/<chunk>.g4rec
G4VAL_WAIVERS=/driver/ci/g4val-waivers.txt  [G4VAL_ABORT=1]
MESA_SHADER_CACHE_DISABLE=true  XDG_CACHE_HOME=$OUT/cache-<mode>
```

Runner (`toolchain/validate/run_caselist.py`, Python is in the image for meson): splits a
case list into fixed chunks of 200 cases (chunk files are the same for every mode), runs
`deqp-vk --deqp-caselist-file=chunk --deqp-log-images=disable --deqp-log-filename=...` with
`-P jobs` processes, and on a crash or timeout (120 s per chunk without progress) restarts
the chunk after the case that was running, recording that case as `Crash`. Test results are
**not** judged (nothing executes, image compares fail); only crashes not in
`driver/ci/g4val-shim-crashes.txt`, findings, and diffs count.

Workloads:

| Tier | Content | Passes |
|---|---|---|
| `quick` (routine, before every deploy) | g4bench all modes (`draws same/ubo/tex/all`, `G4B_SETS=2,4,16`, `G4B_RESUBMIT=0,1,2`, 10 and 1000 draws, few frames); `driver/ci/validate/quick.txt`: about 3000 dEQP cases chosen as fixed fractions of the groups the performance design names for the caches (`dynamic_state.*`, `draw.*` incl. indirect, `pipeline.monolithic.{blend,depth,stencil,push_constant,vertex_input,input_assembly}.*`, `renderpasses.*`, `api.image_clearing.*`, `api.copy_and_blit.*`, `binding_model.*`, `multiview.*`, `rasterization.*`, `fragment_operations.*`, `api.command_buffers.*`, `texture.*`) | rules (move=evict), record A, record B, diff |
| `full` (per milestone, or after a change to emission or submission) | the same groups at larger fractions, about 40000 cases, plus `stress` (below) | same |
| `stress` | the quick list with `G4VK_DEBUG=smallstate,smallbatch` and `G4SIM_MOVE=all`, `G4SIM_BUSY=1` | rules; record A/B/diff with the stress knobs in both |

Excluded from all lists: cases that wait for GPU results that never arrive under a shim
(`query_pool.occlusion_query.*`, fence waits; STATUS M5b/M6 list the classes), the
multi-threaded groups for the differential passes, `wsi.*`, and `compute.*` (CPU jobs, no
batches of interest).

**Stress knobs in the driver** (package P6, debug-only, off by default): `smallstate` (state
BOs of 16 KiB instead of 256 KiB) and `smallbatch` (first batch BO 4 KiB, no doubling). The
performance design observes that with the compare-based cache a missed invalidation can only
come from a batch-level event (state-BO switch, split, SBA, framebuffer, chain); CTS records
few draws per command buffer and hits those events rarely. The knobs make every few draws
hit one.

**Runtime budget.** No shim throughput figure was found in the repository and none was
measured for this design, so these are targets to calibrate in package P7, not estimates
with a basis: `quick` at most 10 minutes wall time with 4 jobs (four passes over ~3000
cases plus g4bench), `full` at most 60 minutes. P7's first task is to time 1000 cases under
the no-op shim and under the new shim with validation and to size the lists to the budget.
The validator's own cost is linear in batch bytes with memoised resolution; the dominant
cost is expected to be shader compilation in elk, which is the same in every pass [I].
Constraints from CLAUDE.md: one container at a time, capped (`--memory 6g`), low `-j`; the
validate action must refuse to start while a build container is running.

**Entry point.** `toolchain/run.ps1` gains `validate` in the `ValidateSet` and runs
`/toolchain/validate.sh` in the container with the existing mounts (`/driver` read-only,
`/out`, the `x200-work` volume):

```powershell
.\toolchain\run.ps1 -Action validate                         # quick tier, newest tarball
.\toolchain\run.ps1 -Action validate -ScriptArgs '--tier','full'
.\toolchain\run.ps1 -Action validate -ScriptArgs '--mesa','/out/x200-mesa-...tar.zst','--only','rules'
.\toolchain\run.ps1 -Action validate -ScriptArgs '--rerun','chunk-017','--capture'
```

Exit status 0 only if: no unwaived finding above W, no DIFF, no unexplained STRUCTURE, no
new crash. Output directory `/out/validate/<mesa-sha>/<timestamp>/` (git-ignored
`artifacts/`):

- `summary.txt`: counts per rule and severity, waived findings with their reasons, diff
  groups, crashes, wall time per pass. Short enough to paste into STATUS.
- `findings.jsonl`, `diff.jsonl`: one object per de-duplicated finding or diff group.
- `findings/<rule>-<n>.txt`: the finding with a decoded dump of the surrounding packets and
  the resolved state (`intel_print_batch` per batch object with a `get_bo` over the capture,
  as `decode_execbuf` does [S]), and the matching `.g4cap`.
- `records/`: kept only for chunks with a DIFF.

### 5.3 Other workloads

- **vkcube off-screen**: vkcube has no off-screen mode [R], and the shim has neither PRIME
  nor fd passing over X11 (`src/drm-shim/README.md`) [C], so the DRI3 swapchain path cannot
  run. Options, to be tried in P7 in this order: (1) `Xvfb` plus the common WSI's
  software/buffer present path (`MESA_VK_WSI_DEBUG=sw` or `buffer`; STATUS line 83 says the
  buffer-blit path exists in g4vk) [I: not verified that it initialises without DRI3];
  (2) the headless surface g4vk advertises (STATUS line 55) with a 40-line render loop added
  to g4bench (`G4B_SWAPCHAIN=headless`); (3) leave WSI to the laptop. Swapchain images are
  ordinary X-tiled render targets for the command stream, so (2) covers what the validator
  can check.
- **Captures from the laptop** (`G4VK_DEBUG=capture`, package P8): the driver writes a
  `.g4cap` per execbuf to `G4VK_CAPTURE_DIR` before the ioctl (objects with relocations in
  full, others metadata), and appends the kernel's offsets after it. With
  `G4VK_CAPTURE_RING=n` only the last n are kept, so after a hang the last file is the batch
  that hung. `g4vk-batchcheck check` on the host then runs every rule on it, and the file
  becomes a regression test once a rule exists for the cause.

### 5.4 Mapping failures back to driver source

- With `G4VK_DEBUG=annotate`, every packet and every state allocation carries
  `file:line function`. A finding prints the site of the offending packet and of the packet
  that set the state it conflicts with; a diff prints the sites of the stale and the fresh
  emission.
- Without annotations a finding still has the batch offset and the decoded neighbourhood,
  and `INTEL_DEBUG=bat` output under the new shim becomes meaningful (addresses are real),
  which fixes the limitation noted in STATUS line 84.
- `G4VAL_ABORT=1` turns the first finding into `abort()` inside the execbuf ioctl: the core
  file or gdb backtrace shows the application call and the submit path, and the runner
  attributes the finding to the running dEQP case.
- `G4VK_VALIDATE_LABEL` (read by the driver at annotate time, optional) lets a hand test or
  g4bench name the frame or phase.

---

## 6. Work breakdown

Interfaces are fixed by this document: `g4val_capture.h` (2.1), `g4val_annotation.h` (1.4),
the rule macro (3.1), the record layout (4.2, 4.3). P0 lands the headers first; the others
branch from it. Sizes are lines of new C unless noted and are rough.

| Pkg | Content | Owns (new files unless noted) | Size | Depends on |
|---|---|---|---|---|
| P0 foundation | headers, capture read/write, spec wrappers and field handles with self-test, findings/report skeleton, test builder (`g4t_builder`: golden valid execbuf built with `genX_pack.h`, mutation helpers), meson, tool skeleton (`print`, `selftest`) | `validate/meson.build`, `g4val.h`, `g4val_capture.*`, `g4val_spec.*`, `g4val_report.c`, `g4val_annotation.h`, `tool/`, `tests/g4t_builder.*`; one `subdir()` line in the driver `meson.build` | 1800 | - |
| P1 shim | include-wrapper shim, GTT model, execbuf/relocation model, movement and busy modes, tiling checks, zero-fill, annotation receiver, capture construction, env handling | `validate/shim/*`, `tests/shim/*` | 1200 | P0 |
| P2 walker + resolver | walker, state tracker, resolver, deref checks, event dispatch to rules, K-03/K-05/K-06 | `g4val_walk.c`, `g4val_resolve.c` | 1500 | P0 |
| P3 rules O, C, K | ordering, command and ABI rules with tests | `g4val_rules_order.c`, `g4val_rules_cmd.c`, `g4val_rules_abi.c`, `tests/rules/{o,c,k}_*.c`; the O/C/K lines of `g4val_rules.def` | 1800 | P0, P2 interface |
| P4 rules U, S, M, B | unit, surface, sampler, BLT rules with tests; re-read U-08 and the format tables in the PDFs | `g4val_rules_unit.c`, `g4val_rules_surf.c`, `g4val_rules_blt.c`, `tests/rules/{u,s,m,b}_*.c`; their lines of `g4val_rules.def` | 1800 | P0, P2 interface |
| P5 records + diff | canonicaliser, relevance table, `.g4rec`, diff engine and report | `g4val_record.*`, `g4val_diff.c`, `tests/diff/*` | 1500 | P0, P2 |
| P6 driver hooks | `G4VK_DEBUG=annotate` (sites on `g4vk_emit`/`g4vk_state`/`emit_dwords`/`state_alloc`/`state_commit`, per-BO arrays, call before execbuf, roles, host-op ranges, kernel extents), `smallstate`, `smallbatch`, fault injection `fault=<name>` (below), STATUS rows for the new switches | driver: `g4vk_stats.[ch]`, `genX_emit.h`, `g4vk_cmd_buffer.c`, `g4vk_queue.c`, `g4vk_private.h`, `g4vk_shader.c` (kernel extents), `driver/STATUS.md` | 500 in existing files | P0 header only. **Touches files other agents commit to: schedule when the tree is quiet** |
| P7 runner + integration | `validate.sh`, `run_caselist.py`, `run.ps1` action, case lists, waiver and crash baselines, timing calibration, `docs/toolchain.md` section, WSI attempt (5.3) | `toolchain/validate.sh`, `toolchain/validate/*`, `toolchain/run.ps1` (edit), `driver/ci/validate/*`, `driver/ci/g4val-*.txt`, `docs/toolchain.md` (edit) | 600 shell/Python | P1 for real runs; can start against the no-op shim |
| P8 laptop dumper (later) | `G4VK_DEBUG=capture`, ring of files, deploy note | driver `g4vk_queue.c`, new `g4vk_capture.c` | 400 | P0, after P6 |

`g4val_rules.def` is the one shared file between P3 and P4: each package appends lines only
in its own block (blocks marked by comments), which merges cleanly.

Fault injection (P6, debug-only, for acceptance and as permanent self-tests of the tool):

- `G4VK_DEBUG=fault_cb`: `emit_pointers` skips `emit_constant_buffer` in the `need_psp`
  group for every draw after the first of an execbuf (a skipped CONSTANT_BUFFER after
  URB_FENCE).
- `G4VK_DEBUG=fault_btp`: the state-BO switch in `g4vk_cmd_buffer_state_reserve` keeps
  `G4VK_EMIT_BTP` and the remembered `vs_bt`/`fs_bt` (a stale binding-table pointer after a
  state-BO switch). Used with `smallstate` so that switches happen.
- `G4VK_DEBUG=fault_reloc`: one relocation per execbuf is recorded with a wrong `presumed`
  (exercises K-01/K-02 with `forcereloc` off).

Acceptance per package:

| Pkg | Acceptance |
|---|---|
| P0 | `meson test --suite g4val` builds and passes: capture round-trip (write, read, compare); spec self-test resolves every field handle on gen45; the golden execbuf from the builder prints with `g4vk-batchcheck print`. Zero warnings |
| P1 | Unit tests drive the ioctl handlers directly: relocation written when presumed differs, skipped under `NO_RELOC` with nothing moved, processed under `NO_RELOC` after an eviction, offsets written back, EINVAL cases. `vulkaninfo` and `dEQP-VK.api.smoke.*` run under the new shim; with `G4VK_PERF=1`, `exec_no_reloc` is non-zero in g4bench `draws same` under `G4SIM_MOVE=none` and `exec_moved` is non-zero under `evict:7` (the paths the no-op shim never reached) |
| P2 | The golden execbuf resolves to the expected record; mutation tests: pointer outside every object (K-03), into a second state BO (K-06), past `used` (K-05), chain loop, truncated batch. A capture of `api.smoke.triangle` from P1 walks with no unknown command |
| P3, P4 | For every rule: the golden execbuf does not fire it; its mutation fires it and no other rule of severity above W. `rules --list` matches section 3 |
| P5 | Two records of the golden stream built at different addresses and with different state offsets compare equal; one mutated unit field, one swapped texture BO, one dropped draw give DIFF, DIFF and STRUCTURE with the right component |
| P6 | Builds with zero warnings; with all new switches off, g4bench images and counters are unchanged from the previous build on the laptop (one run of `run-perf.sh` and `run-toggle.sh`, as for the performance packages); with `annotate` under the shim K-11 holds on the quick tier |
| P7 | `run.ps1 -Action validate` produces `summary.txt` and the right exit status for a clean run and for each injected fault |

**First overall acceptance** (the criterion in the task):

1. `fault_cb`: the rules pass reports O-04 (and O-07 for the first affected draw of an
   execbuf where applicable) with the site in `emit_pointers`; the diff reports the CURBE
   component as `INVALID` versus a hash.
2. `fault_btp` with `smallstate`: the rules pass reports O-03 and, through the resolver,
   C-07 or S-01/K-05 (the offset no longer names a binding table in the new state BO); the
   diff reports `bt[PS]` or `bt[VS]`.
3. The current driver, quick tier plus g4bench all modes: zero unwaived findings above W,
   with every waiver carrying a ruling; diff reports no DIFF and no unexplained STRUCTURE.
4. `fault_reloc`: K-01 fires.

A finding under item 3 that is real is a driver bug found before the laptop; it goes to
whoever owns that code and the validator is not held back by it.

---

## 7. Limits and cost

**What it cannot catch.**

- Hardware behaviour nobody has written down as a rule. The first occurrence of a new hang
  still happens on the laptop. The tool's contribution is that the second cannot: capture,
  rule, test.
- Anything about *results*: nothing is executed. Wrong pixels from correct-looking state
  (elk miscompiles, wrong constants in the CURBE that are the same in both runs, a wrong
  format choice made identically with and without the caches) pass both the rules and the
  diff. The diff proves "cached equals uncached", not "uncached is right"; the uncached
  path's correctness rests on the CTS runs on hardware.
- Shader-level rules (section 3, class X): EU mask-stack depth, message restrictions,
  `sample_c` pairing unless the driver annotates sampler-to-surface use. They need a kernel
  checker working on the elk output; the capture format gives such a tool the kernels and
  the unit state, but it is a separate design.
- Timing and concurrency: races between threads, WC-buffer draining (`sfence`), ordering
  against other GGTT clients, the VUE-reuse hazard SNA worked around
  (`research/07` section 7), anything that depends on how long the GPU takes.
- Kernel behaviour beyond the modelled contract: real eviction policy, fence registers,
  `EXEC_OBJECT` flags the model ignores, error returns under memory pressure, hangcheck and
  reset, syncobj semantics. The shim's relocation model is the documented contract plus what
  `k1test` measured on 6.8; a kernel that deviates is not modelled.
- Paths the workloads do not take under a shim: code after a failed result check in a test,
  occlusion-query availability loops, the DRI3 swapchain, real indirect-draw parameters
  written by the GPU (placeholders are checked through annotations, the patched values are
  whatever the CPU-visible buffer holds).
- Cache coherency is checked only as flush *presence and order* (B-05, B-06, O-12, O-15),
  not as sufficiency. The texture-cache invalidate after SBA
  (`genX_draw_emit.c` emit_state_base_address) was found by measurement; a rule can now pin it,
  but a validator would not have predicted it.
- PRM text itself is unreliable in places: extraction damage (dispatch table, cut-index
  table, depth-buffer length, the format capability table), rules tagged for other steppings,
  and rules Mesa has never followed. Hence severity W and waivers; a rule that fires is a
  question for a ruling, not automatically a bug.

**Risks in the design.**

- The annotation channel adds a recorder to the emit macros. It is one predictable branch
  when off, but it is in the hottest macro of the driver; P6 must show unchanged g4bench
  numbers on the laptop.
- Alpha-renamed BO names assume both runs touch data objects in the same order. A relevance
  predicate that differs between runs would desynchronise the names from that draw on; the
  diff then reports the first deviation correctly and everything after it as noise. The
  report therefore shows the first difference per execbuf prominently and groups the rest.
- The include-wrapper around `intel_noop_drm_shim.c` depends on that file's static names.
  Fallback: a copy in the overlay.
- A wrong rule blocks deploys. Mitigation: new rules enter at W for one validation cycle
  unless they come from a measured hang.

**Maintenance cost.**

- Per Mesa pin bump: the spec self-test catches renamed genxml fields; the shim wrapper may
  need its table indices checked; the decoder API has been stable but is internal. Expect an
  hour, more if `intel_noop_drm_shim.c` is restructured.
- Per new command or state the driver emits: one whitelist line, tracker fields if it
  carries state, record fields if it affects drawing, relevance predicate if conditional.
  If this is forgotten the walker reports C-01, so it cannot be skipped silently.
- Per new cache or invalidation rule in the driver: nothing, if the differential mode's
  uncached baseline covers it; otherwise a new `G4VK_DEBUG=no...` switch added to run B.
- Per hardware finding: one rule, one test, one STATUS reference; about fifty lines.
- Case lists and the two baselines (`g4val-waivers.txt`, `g4val-shim-crashes.txt`) need the
  same care as `g4vk-gm45-fails.txt`: updated in the change that alters behaviour.
- Total new code about 10 000 lines of C plus 600 of scripts, none of it in the ICD except
  the P6 hooks. The quick tier adds a target of ten minutes to each deploy cycle; a laptop
  round trip that finds a state bug costs more than that, and a hang costs a reboot of the
  only test machine.

## 8. Corrections (P0)

Changes to the text above made while P0 was implemented. Where this section and the text
above disagree, this section applies.

### 8.1 Names (collisions with the EU simulator g4sim)

g4sim reserved `G4VK_DEBUG=capture` (bit 9), `noidivlower` (10), `nofpowlower` (11) and the
`.g4c` extension. The validator therefore uses:

| Above | Now |
|---|---|
| shim `libg4vk_sim_drm_shim.so` | `libg4vk_val_drm_shim.so`, source `validate/shim/g4val_shim.c` |
| `G4SIM_MOVE`, `G4SIM_SEED`, `G4SIM_BUSY` | `G4VAL_MOVE`, `G4VAL_SEED`, `G4VAL_BUSY` |
| annotation symbol `g4vk_capture_annotate` | `g4val_annotate` (`G4VAL_ANNOTATE_SYMBOL`) |
| capture files `.g4cap` | `.g4x` (records stay `.g4rec`) |
| P8 `G4VK_DEBUG=capture`, `g4vk_capture.c`, `G4VK_CAPTURE_DIR` / `_RING` | `G4VK_DEBUG=dumpexec`, `g4vk_execdump.c`, `G4VK_DUMPEXEC_DIR` / `_RING` |

`G4VK_DEBUG` bits 0-3 and 8 are used by the driver, 9-11 by g4sim. The validator reserves,
in documentation only (P0 does not edit `g4vk_stats.[ch]`; P6 and P8 add them):

| Bit | Switch | Package |
|---|---|---|
| 12 | `annotate` | P6 |
| 13 | `dumpexec` | P8 |
| 14 | `smallstate` | P6 |
| 15 | `smallbatch` | P6 |
| 16 | `fault_cb` | P6 |
| 17 | `fault_btp` | P6 |
| 18 | `fault_reloc` | P6 |

### 8.2 S-11

The source is the driver, not a STATUS entry: `genX_draw_bindings.c`, `emit_rt_surfaces`,
comment "A null render target at array element 0 with depth at a later layer hangs G45 in
a depth-only draw (measured; artifacts/m5a/hangs)". `driver/STATUS.md` has no entry for it and
no directory under `artifacts/m5a/hangs` matches (the five there are the STATUS M5a hangs).
The rule is distinct from U-16 and reads: a SURFTYPE_NULL render target in a draw with a
depth buffer has the depth buffer's Width, Height, LOD and Minimum Array Element.

### 8.3 Checked against gen45.xml / gen40.xml

- WM dispatch combinations (U-08): gen45 `WM_STATE` has five enables (8, 16, 32,
  Contiguous 32, Contiguous 64) in dword 5 bits 0-4, one kernel pointer. Which combinations
  are valid is not in genxml; still open (section 9).
- Cut index: `3DSTATE_INDEX_BUFFER` has Cut Index Enable (bit 10) and Index Format
  BYTE/WORD/DWORD; the cut-value table is not in genxml.
- Depth buffer: `3DSTATE_DEPTH_BUFFER` is 6 dwords on G45 (5 in gen40.xml). genxml lists
  D24_UNORM_X8_UINT = 3, which the design calls reserved in the PRM (open, section 9);
  D32_FLOAT_S8X24_UINT = 0, D32_FLOAT = 1, D24_UNORM_S8_UINT = 2, D16_UNORM = 5.
- Format capability table (S rules): not in genxml (isl); unchanged.
- Confirmed: 3DPRIM values skip 0, 0x15 and 0x17 up (C-11); MIPFILTER 0, 1, 3 and
  MAPFILTER 0, 1, 2, 6 (M-05); `RENDER_SURFACE_STATE` is 6 dwords.
- `URB_FENCE` also has a VFE fence and VFE reallocation bit; C-02 now names VFE.

### 8.4 Interfaces

- `struct g4val_field`: `hi` may exceed 31 (fields spanning dwords, 64-bit addresses are not
  used on Gen4); `g4val_get()` returns `uint64_t`.
- Field handles are listed in `g4val_fields.def` and resolved at load; the self-test resolves
  every one on gen45.
- Files added to the list in 5.1: `g4val_priv.h` (internal contract between packages),
  `g4val_rules.c` (rule table and dispatch), `g4val_print.c` (printer), `g4val_fields.def`,
  `shim/g4val_shim.h`, `tests/rules/rule_tests.def`, `tests/rules/g4t_rules.h`.
- Rules carry a STUB/ACTIVE status and a hook bitmask in `g4val_rules.def`; a rule is
  dispatched only when ACTIVE, and becomes ACTIVE together with a mutation test.
- The annotation is stored as one `ANN_` chunk of the capture.
- `g4vk-batchcheck` exit status: 0 pass, 1 findings above WARN or differences, 2 usage or
  I/O error, 3 not implemented yet.

### 8.5 Build

- `validate/` is built whenever the driver is (static library, tool installed); its tests
  only with `-Dbuild-tests=true`, suite `g4val`. Nothing in it is linked into
  `libvulkan_intel_gen4.so`.
- `DRIVER_SHA` in `build-mesa.sh` hashes all of `driver/`, so a validator-only change
  renames the tarball although the driver is unchanged (open, section 9).

### 8.6 Walker, tracker and resolver (P2)

- Event order per command: PACKET with `ctx->state` the state before and `ctx->next` the
  state after the command; then DRAW (+ SURFACE, SAMPLER) or BLT, still before the commit;
  then the commit, then the record calls. The earlier text had BLT after the state update.
- Structural findings come from the walker, whatever the rule's STUB/ACTIVE status: C-01
  for an undecodable header (walk stops), a non-whitelisted genxml command or a DWord
  Length other than the fixed genxml length (walk continues with the header's length);
  O-14 for a chain loop (a jump into bytes already walked), a batch that runs off its
  object, a chained object without contents, a runaway walk. An unresolved
  MI_BATCH_BUFFER_START target is K-03 through DEREF. P3's C-01/O-14 do not repeat these.
- The walked extent of each batch object is dereferenced (kind BATCH) when the object is
  left through BBE or BBS, so K-05 reports commands beyond `used`; a truncated walk reports
  O-14 only.
- Annotated 3DPRIMITIVE placeholders that are still MI_NOOP give a DRAW with `skipped`, a
  `prim` of cmd MI_NOOP and seq G4VAL_NONE, and count in `draws`.
- Sampler-table extent without annotation: (Sampler Count - 1) x 4 + 1 entries (the lower
  bound), not Sampler Count x 4, so that trailing slots of the last group are not decoded.
- Kernel extent without annotation: up to the first SEND with End Of Thread.
- Real g4vk execbufs before P1: `tests/g4t_execdump.c` (`libg4val_execdump.so`, built with
  `--tests`, not installed) interposes `ioctl` in front of the no-op drm-shim
  (`LD_PRELOAD=libg4val_execdump.so:libintel_noop_drm_shim.so`,
  `G4T_EXECDUMP_DIR=<dir>`, optional `G4T_EXECDUMP_MAX=<n>`, default 64) and writes each
  execbuf as `.g4x`: object sizes from GEM_CREATE, contents through the shim's GEM_MMAP,
  fixed addresses from 0x00100000, every relocation applied to the copy, no annotation.
  `g4vk-batchcheck check <dir>/*.g4x` then walks them. Not a kernel model (that is P1).
- `g4val_priv.h` additions: `ctx->next`, `ctx->walk_end`, the session observer, the
  annotation and relocation lookups, `g4val_resolve_blt`, `g4val_emit_event`, the URB
  snapshot in `struct g4val_state`.

### 8.7 Rules O, C, K (P3)

Every P3 rule was checked against its source again; `g4val_rules.def` carries the corrected
name and source. Where section 3.2 differs, this list holds.

- O-01: PIPE_CONTROL is legal on both pipes (V2 L4163) and is excluded; only the
  GFXPIPE_3D subtype (type 3, bits 28:27 = 3) needs PIPELINE_SELECT(3D).
- O-03: a "change" is the first SBA of the execbuf or an SBA with a different base.
- O-04: only a URB_FENCE that modifies the CS allocation (first fence, CS reallocation
  bit, CS region changed) counts, and only for a draw that reads the CURBE. A missing
  CONSTANT_BUFFER altogether is O-07.
- O-05: compared fields are URB entries and allocation size of VS, GS, CLIP and SF, and the
  thread counts of GS and CLIP; the finding is at the next CONSTANT_BUFFER or draw.
- O-07: any CONSTANT_BUFFER before the first draw satisfies it; Valid = 0 while a unit reads
  the CURBE is C-04.
- O-09: the constant blend factors are 7, 8, 17h, 18h (genxml); the alpha factors count
  only with independent alpha blending.
- O-11: additionally no other SBA between the flush and the SBA. Severity WARN: the source
  says "should", and g4vk switches the state object inside a segment without a flush (see
  the findings of P3).
- O-12: per dereference: a draw that reads unit state, kernels, sampler tables, border
  colours, viewports, binding tables or surface states from a GTT range seen in an earlier
  execbuf with other contents (hash of the whole object) needs a State/Instruction Cache
  Invalidate earlier in its execbuf. CURBE (read through the URB) is excluded.
- O-14: bit 8 of MI_BATCH_BUFFER_START is reserved on GM45 ("need not be validated") and
  is not checked. Checked: bits 22:11 and 6 zero, arbitration value 2 reserved, bit 7
  (GTT) set, DW1 bits 5:0 zero, and a BBE/BBS that ends off a QWord is followed by
  MI_NOOP. `batch_len % 8` is K-10.
- O-15: open ruling. g4vk ends a split segment with a barrier (g4vk_cmd_buffer.c:436),
  but the last batch of a command buffer only with MI_BATCH_BUFFER_END
  (g4vk_EndCommandBuffer), so the comment at g4vk_queue.c:30-34 holds for split segments
  only. On real captures (dEQP-VK draw.renderpass.indexed_draw, pipeline depth) O-15
  fires on such execbufs. i915 flushes the render cache in the request breadcrumb after
  every batch (research/04, gt/gen2_engine_cs.c), so on hardware this is probably benign;
  the rule is kept as written until the owner rules between "rule too strict" and "driver
  ends every execbuf with MI_FLUSH".
  **Ruling (P7): rule too strict.** O-15 is WARN (informational; the framework has no lower
  level): Linux 6.8 `gt/intel_ring_submission.c` `setup_common()` sets
  `emit_fini_breadcrumb = gen3_emit_breadcrumb` (replaced only for version 5 there and 6+
  in `setup_rcs()`), and `gt/gen2_engine_cs.c` `__gen2_emit_breadcrumb()` writes `MI_FLUSH`
  before the seqno, so every Gen4 request ends with a render-cache flush. The mutation test
  stays; the comment at `g4vk_queue.c:30-34` now says that only split segments end with
  `MI_FLUSH`.
- O-11 did not fire on any real capture of P3 (no workload switched the state object
  inside a segment); the mid-segment switch remains the predicted case.
- C-01: one generic check: bits that no genxml field of the command (or of a
  VERTEX_BUFFER_STATE / VERTEX_ELEMENT_STATE entry) defines are zero, plus the fields
  genxml marks MBZ. This covers the pointer alignment parts of C-05, C-06, C-07 and C-13
  (PIPE_CONTROL DW1 bits 1:0), which are dropped there.
- C-05: alignment dropped (C-01).
- C-06: GS enabled implies CLIP enabled, unconditionally (the PRM's condition on the
  GS output topology is not visible in the stream).
- C-07: the 64 KiB limit and "inside the Surface State Base object" are dropped (K-03,
  K-05, K-06); checked at DRAW, for VS/PS binding tables with entries.
- C-08: Buffer Pitch <= 2047 dropped (the field cannot hold more).
- C-09: Source Element Offset <= 2047 dropped (field width); only elements with a
  STORE_SRC component need their VB.
- C-10: "start and end in one object" dropped (K-05).
- C-12: the depth-buffer part is dropped (s.8.3.1 names only the colour buffer); the render
  target bound check runs on annotated draws only.
- C-13: "destination relocated with WRITE" belongs to K-04/K-08 (g4vk relocations carry no
  write domain); "Depth Stall without PS_DEPTH_COUNT" is a "should" and is dropped; DAT
  GGTT follows crocus practice; Depth Stall together with Write Cache Flush (V2 L4196) is
  added.
- C-15: a linear depth buffer is refused (isl_gfx4.c, g4vk never creates one).
- C-16: LOD must match always; the depth view extent equals its Depth on 1D/2D.
- K-07: checkable offline from the AHSH hashes (10.3); PARAMS host-op ranges are exempt;
  overlapping annotated allocations in one execbuf are also K-07.
- K-09: the annotation has no per-object relocation count, so the "relocation count"
  part is not implementable. Checked instead: BATCH_FIRST, object 0 annotated as BATCH,
  no duplicate handle, every relocation target listed and every entry dword-aligned
  inside its object, every annotated object present.
- K-10: `cliprects_ptr` must be 0 without FENCE_ARRAY (num_cliprects is not checked).
- Hooks changed from the P0 table: O-03, O-04 PACKET|DRAW; O-12 EXEC_BEGIN|DEREF|EXEC_END;
  O-14 PACKET; C-07 DRAW; K-07 EXEC_BEGIN|DEREF; K-11 EXEC_BEGIN|PACKET|EXEC_END.
- Tests: `g4t_sync_relocs()` and `g4t_expect_rules_seq()` (builder), `raw_relocs` and
  `before` in `struct g4t_mutation`; `g4val-rules-p3-clean` requires valid variants
  (hashed, relaid out, chained, moved, repeated) to give no finding at all.

## 9. Open points (after P0)

- U-08: the valid WM dispatch combinations on CTG (PRM table damaged in the extraction).
- D24_UNORM_X8_UINT: genxml lists it, the design calls it reserved.
- O-11: which construct in the golden sequence is expected to fire it, if any.
- `DRIVER_SHA` excluding `validate/` (toolchain owner).
- Whether the validator builds by default or behind an option.
- K-07 mechanism: per-draw content hashes need the shim (P1) and a hook into P3. Settled in
  10.3: the hash comes from the driver, not the shim.
- `G4VK_DEBUG` bit allocation from 12 as in 8.1.
- Who edits the test lists in `validate/meson.build` (proposal: each package its own block).

## 10. P1: the modelling drm-shim

Where this section and the text above disagree, this section applies.

### 10.1 What exists

`validate/shim/g4val_shim.c` builds `libg4vk_val_drm_shim.so` (installed next to
`libintel_noop_drm_shim.so`, only with `-Dtools=drm-shim`). It includes
`tools/intel_noop_drm_shim.c` with `drm_shim_driver_init` renamed, calls it, and replaces
the table entries of EXECBUFFER2, GEM_CREATE(_EXT), USERPTR, MMAP, MMAP_OFFSET,
SET/GET_TILING, BUSY, WAIT, SET/GET_CACHING, SET_DOMAIN, MADVISE, CONTEXT_CREATE and
GETPARAM; every other driver ioctl goes through a wrapper that drops a pending annotation.
Per-BO model state is not in a side table: the shim's GEM_CREATE allocates a larger
structure whose first member is the no-op shim's `struct i915_bo`, which drm-shim frees
through. The environment is documented in `shim/g4val_shim.h`.

Changes to sections 1.3 and 5.2:

- **No validation in the shim.** The shim links only the capture writer
  (`g4val_capture.c`), not the walker or the rules. Per execbuf it writes
  `<G4VAL_CAPTURE>/exec-<pid>-<stream>-<seq>.g4x` after relocation, so the file holds the
  final addresses and bytes. `G4VAL_CHECK=<g4vk-batchcheck>` runs `check FILE` on each
  file out of process (synchronously, `LD_PRELOAD` removed from its environment); a file
  whose check passes is removed unless `G4VAL_CAPTURE_ALL=1`; with `G4VAL_ABORT=1` a
  check with findings (exit 1) aborts the process inside the execbuf ioctl, which keeps
  the attribution of 5.4. `G4VAL_FINDINGS`, `G4VAL_RECORD` and `G4VAL_WAIVERS` are
  therefore options of the checker run, not of the shim.
- **Contents policy.** Contents are stored for the batch object, for every object that
  carries relocations and for every other object up to `G4VAL_CAPTURE_MAXBO` KiB (default
  1024; 0 = all); larger objects (render targets, textures) are metadata only.
  `G4VAL_CAPTURE_MAX` caps the number of files, `G4VAL_ONLY=stream:seq[-seq]` selects.
- **Rejected execbufs** produce a `g4val-shim: execbuf rejected (<errno>): <reason>` line
  on stderr and the kernel's errno, but no capture: the format has no status field, and
  the ABI rules (K-10) get their input from the accepted execbufs.
- **Streams** are DRM file descriptions (dup'ed fds share one), numbered from 0 in the
  order of their first execbuf; `seq` counts execbufs on the stream that passed the
  argument and handle checks.
- **SET_TILING** follows `i915_tiling_ok()` for Gen4 with 128-byte Y tiles: X stride a
  non-zero multiple of 512, Y of 128, stride/128 at most 1024 (fence pitch limit). There is
  no object-size check on i965+ (the design's "at most the object size" is not kernel
  behaviour). NONE writes back stride 0.
- **Busy model.** `G4VAL_BUSY=n`: every object an execbuf names reports busy to the next n
  GEM_BUSY queries (render engine reading, plus writing when the execbuf wrote it), a
  GEM_WAIT with timeout 0 counts as a query and fails with ETIME, a GEM_WAIT with a
  timeout ends the busy period.
- **GETPARAM** differs from the no-op shim where `i915_getparam.c` gives other values on a
  GM45: HAS_BLT 0, HAS_CONTEXT_ISOLATION 0, HAS_SCHEDULER 0, HAS_EXEC_HANDLE_LUT 1,
  HAS_PINNED_BATCHES 1, HAS_RELAXED_DELTA 1, NUM_FENCES_AVAIL 16.
- `G4VAL_VERBOSE=1` prints one summary line at exit (execbufs, NO_RELOC, relocation
  passes skipped, moved objects, binds/unbinds, relocations applied, busy replies,
  annotated execbufs, captures).

### 10.2 GTT and EXECBUFFER2 model

Address space `[1 MiB, 2 GiB)`, first fit from the bottom, 4 KiB alignment (or the
object's power-of-two `alignment`), one guard page per object. An unbound object's range
goes to a quarantine list and is only reused when the free space runs out; then objects
not named by the current execbuf are evicted. EXECBUFFER2, in the kernel's order:
argument checks (`i915_gem_check_execbuffer`, flags, ring, context), handle lookup
(ENOENT), per-object checks (unknown flags, alignment, pad_to_size; WRITE on the batch,
batch range), placement, then relocation processing unless `NO_RELOC` is set and no
object's `offset` differs from its placement. Per entry: target lookup (index with
HANDLE_LUT, else handle; ENOENT), write-domain checks (EINVAL), skip if `presumed_offset`
equals the target's placement (before the bounds check, as the kernel does), bounds and
alignment (EINVAL), then the dword is written and the entry's `presumed_offset` updated.
On success the objects' `offset`s are written back; after a relocation error they are not
(the kernel clears `__EXEC_HAS_RELOC`), already rewritten dwords stay. Movement
(`G4VAL_MOVE`) happens after an execbuf, never inside one.

### 10.3 K-07: where the content hashes come from (open point 6)

The shim sees an allocation's bytes once, at the execbuf, after every draw of the
command buffer was recorded. An allocation rewritten in place between two draws holds
its final bytes for both, so no per-draw hash can be computed in the shim, in-process or
not. The only point where the bytes a draw referenced are known is the driver at record
time. Decision:

- The driver (P6, with `G4VK_DEBUG=annotate`) hashes each state allocation when it
  commits it: `g4val_ann_alloc::hash`, XXH64 with seed 0 over `size` bytes, 0 = not
  hashed. `G4VAL_ANNOTATION_VERSION` is 2.
- The shim copies it unchanged into the capture (`g4val_cap_ann_alloc::hash`). The file
  carries it in a new optional chunk `AHSH` after `ANN_`: `u32 count` (equal to the
  annotation's allocation count) and `count` x `u64`. It is written only when some hash is
  non-zero; readers that do not know the tag skip it, so `G4VAL_CAPTURE_VERSION` stays 1.
- K-07 then runs offline on the capture like every other rule: for each hashed allocation
  referenced by a draw, XXH64 of the same bytes in the capture must equal the
  record-time hash, except inside host-op ranges (`G4VAL_HOSTOP_PARAMS`, patched at
  submit on purpose). A mismatch is a rewrite after commit. Two allocations with
  overlapping extents in one annotation are the other form of an in-place rewrite and
  are reported by the same rule.

This is the smallest addition: one `u64` per allocation in the annotation ABI, one
optional chunk in the file. No per-object hash is stored: the capture already holds the
bytes, and a cross-execbuf comparison of whole objects would flag every BO-cache reuse.

### 10.4 Known deviations from Linux 6.8

- An object listed twice is refused with EINVAL; the kernel has no explicit check (the
  second entry aliases the first through the handle LUT).
- `EXEC_OBJECT_PINNED` (softpin), the BSD ring, `FENCE_IN`/`FENCE_OUT`/`FENCE_SUBMIT`,
  `USE_EXTENSIONS` and GEM_CREATE_EXT extensions are refused with EINVAL as not modelled;
  the kernel accepts them on a GM45. g4vk uses none of them.
- Placement and eviction are synthetic: no mappable-aperture (256 MiB) constraint for
  objects that need a fence or a GTT mmap, no fence registers, no batch bias, eviction
  only on exhaustion or by `G4VAL_MOVE`. Exhaustion of the 2 GiB after evicting
  everything else is ENOSPC; a GEM_CREATE over 2 GiB is E2BIG (the kernel fails later,
  at bind).
- Bit-6 swizzle is reported as NONE (the no-op shim's value); the GM45's real swizzle
  depends on its memory configuration.
- The busy model is synthetic (10.1); GEM_WAIT does not decrement `timeout_ns`.
- Fence-array entries are checked for unknown flags only; syncobj handles are drm-shim
  stubs and are not validated. Only context ids 0 and 1 (the no-op shim's id) are valid.
- `EXEC_OBJECT_WRITE` is not added to objects that are targets of write-domain
  relocations in the capture (the kernel does so internally; it is not visible in the
  ABI either). The busy model treats them as written.
- USERPTR objects do not share the user's pages (as in the no-op shim).
- MMAP_OFFSET with WC assumes PAT (true on the X200s); FIXED is ENODEV.
- A stream is keyed by the drm-shim file description; a description freed and
  reallocated at the same address would keep the old stream number.

### 10.5 Contract changes made in P1

- `g4val_annotation.h`: `struct g4val_ann_alloc` gains `uint64_t hash`;
  `G4VAL_ANNOTATION_VERSION` 1 -> 2 (no producer existed yet).
- `g4val_capture.h`: `struct g4val_cap_ann_alloc` gains `uint64_t hash`; the format comment
  documents the `AHSH` chunk.
- `g4val_capture.c`: `g4val_capture_set_annotation` copies the hash; the writer emits
  `AHSH`, the reader parses it (clone and compare cover the field already).
- `shim/g4val_shim.h` (owned by P1): the configuration gains `capture_maxbo`,
  `capture_max`, `only*`, `check_path`, `abort_on_finding`, `verbose`; new
  `g4val_shim_parse_move()` and the test controls `g4val_shim_set_move()`,
  `g4val_shim_evict_all()`, `g4val_shim_set_busy()` (exported, found with `dlsym`).
- `validate/meson.build`: the P1 test block (`g4val-shim`, run with the shim in
  `LD_PRELOAD`).

## 11. P4: unit, surface, sampler and BLT rules

The rules of 3.2 U, S, M and B as implemented (`g4val_rules_unit.c`,
`g4val_rules_surf.c`, `g4val_rules_blt.c`, helpers in `g4val_rules_p4.h`). Every rule was
re-read at its source; PRM references below are PDF pages of the G45 PRMs under
`reference/` (the line numbers of 3.2 point into the text extraction, which garbles
tables).

### 11.1 Draw facts: render targets, sampler pairs, dual source

Several rules need to know which binding-table entries a draw writes as render targets,
which surface each sampler is used with, and by which message. With an annotation they
come from `rt_count` and the draw's pairs (a pair flagged SHADOW is a compare message,
LD an `ld`). Without one (every shim capture until P6) they are decoded from the
kernels: every SEND of the VS kernel (when VS Enable is set) and of the WM kernel (when
Thread Dispatch Enable is set), up to the first SEND with End Of Thread, i.e. the extent
the resolver found. On Gen4 the descriptor is an immediate in DWord 3 (`elk_inst.h`):
SFID 27:24, message length 23:20, binding-table index 7:0; sampler messages carry the
sampler index in 11:8 and the G45 message type in 15:12; data-port writes the message
type in 14:12 (4 = render target write) and the control in 10:8 (2, 3 = SIMD8 dual
source). The kind of a sampler message follows the G45 message table (V4 p.160: type,
message length and SIMD mode; SIMD8 `sample_b_c`/`sample_l_c` have 6 registers, SIMD16
`sample_c` 9, the VS always sends a header). A kernel without End Of Thread in its
extent, or with a SEND whose descriptor is a register, makes the facts unknown, and a
rule that needs them says nothing. In an annotated capture an unannotated draw is
unknown. The facts are computed once per draw (`p4_facts()`).

### 11.2 The four open tables

- **(a) WM dispatch combinations (U-08).** V2 s.8.5.1 Table 8-1, p.283 (notes p.282,
  p.284), read from the rendered page. Rows as (C64, C32, 32, 16, 8): 00001, 00010,
  00011, 00110, 00111 are valid on all products ("A"); 00100, 01000, 01100, 01110,
  10000, 10100, 10110, 11000, 11100, 11110 are marked "B", a letter the PDF does not
  define; every other combination is "not available on any product". U-08 accepts A and
  B and flags the rest; with more than one mode p.284 requires a jump table at the
  kernel start (checked: first instruction JMPI). Gen4 has a single kernel pointer and
  elk keeps one SIMD width on Gen4, so g4vk always enables exactly one mode.
- **(b) Surface format capabilities (S-08, M-06, U-11..U-13).** V4 s.4.7.2.1.1,
  pp.130-135, extracted from the PDF and compared with `isl_format.c` evaluated at
  verx10 45. They agree except: the PDF does not mark R16G16B16A16_UNORM (080h),
  R16G16_UNORM (0CCh) and R16_UNORM (10Ah) as alpha-blendable (isl: from G45); the PDF
  has empty rows (no capability) for L8A8_UNORM_SRGB (118h), P8_UNORM_PALETTE0 (14Bh),
  L8_UNORM_SRGB (14Ch), P8_UNORM_PALETTE1, P4A4/A4P4_UNORM_PALETTE1 (14Dh-14Fh),
  DXT1_RGB_SRGB (180h), P2_UNORM_PALETTE0/1 (184h, 185h) where isl has sampling and
  filtering; chroma key on 140h differs (unused); R32G32_FLOAT_LD (097h) exists only in
  isl. The rules use isl at 45 with the PDF's empty rows applied (`p4_format()`).
  Ruling (P7): for the three R16 UNORM formats isl applies, not the PDF: the M6 and
  M7 hardware sweeps ran 431 `pipeline.monolithic.blend` cases on them on a GM45, all
  Pass, without a hang, so hardware results decide. The S-08 mutation test uses
  R8G8B8A8_UINT, which neither source allows to blend.
- **(c) D24_UNORM_X8_UINT.** V2 p.276, 3DSTATE_DEPTH_BUFFER Surface Format value 3:
  Project "Reserved" on G45 (rendered page). isl asserts it for GFX_VER >= 5 only,
  crocus maps Z24X8 to D24_UNORM_S8_UINT on Gen4, g4vk does the same
  (`g4vk_image.c`). The design is right; the rule is C-15 (P3).
- **(d) Cut index.** V2 pp.85-86 (3DSTATE_INDEX_BUFFER, rendered): Cut Index Enable is
  allowed (Y) for POINTLIST, LINELIST, LINESTRIP, TRILIST, TRISTRIP, the four _ADJ
  topologies, TRISTRIP_REVERSE, POINTLIST_BF, LINESTRIP_CONT, LINESTRIP_BF,
  LINESTRIP_CONT_BF; not allowed (N) for TRIFAN, QUADLIST, QUADSTRIP, POLYGON, RECTLIST,
  LINELOOP, TRIFAN_NOSTIPPLE. The text extraction is shifted by one row (it shows
  TRIFAN as Y). Not a P4 rule; for whoever owns the index-buffer check (C rules).

### 11.3 Rule corrections

- **U-01** keeps only what no K rule covers: an annotated kernel at a unit's pointer has
  that unit's stage. Alignment is the field encoding (KernelStartPointer[31:6]);
  resolution, relocation and extent are K-03, K-04, K-05. A check for End Of Thread in
  unannotated kernels was not added: the resolver already bounds the extent at the first
  EOT, and the golden execbuf's kernels are byte patterns.
- **U-02** sources now name the WM's own note (V2 p.248). Expected to fire on real g4vk
  output for pixel shaders without inputs (`SetupURBEntryReadLength =
  num_varying_inputs * 2`, as crocus); see 11.6.
- **U-04**: the "allocation sizes within crocus's limits" part is dropped: the PRM
  allows the whole 5-bit field (V2 p.119 VS, p.168 CLIP, p.228 SF), g4vk deliberately
  goes past crocus's SF limit of 12 (`genX_draw_emit.c` urb_limits, max_varyings tests). The
  CLIP/GS minimum is the PRM's (V2 s.2.7.7.2, pp.55-56): threads x handles of the worst
  object of the topology (3 line strips, triangle lists and rectangles; 4 fans, polygons
  and quads; 5 triangle strips; not stated for adjacency, not checked).
- **U-06**: GRF start (4 bits) and GRF count (3 bits) cannot leave their ranges; the
  rule checks Thread Priority only.
- **U-07** checks the range of Per-Thread Scratch Space (0..11); base, relocation,
  extent and the write flag are K-03, K-04, K-05 (the resolver derefs scratch with size
  x threads) and K-08.
- **U-09**: "Thread Dispatch Enable when a bound render target writes" needs the
  colour write masks of the shader, which the stream does not show; replaced by
  "Computed Depth needs Thread Dispatch Enable".
- **U-12**: crocus's "alpha test with at most one colour buffer" is crocus practice, not
  a PRM rule, and is not checked.
- **U-13**: viewport-pointer alignment is the field encoding and resolution is K-03;
  the rule keeps scissor <= 8191, AA with integer targets and AA Line Distance Mode
  (V2 SF_STATE: Manhattan is "available only for debug purposes").
- **S-02** and **B-03** stay STUB: they are K-04 plus K-08 (and K-03). g4vk sets no
  relocation write domain, only `EXEC_OBJECT_WRITE` (`g4vk_queue.c`), so "a render
  target's relocation carries WRITE" does not hold for any correct g4vk output. K-08 can
  use `p4_facts()` for the render-target set of unannotated draws.
- **S-04**: the g4vk policy "linear or X" is not a hardware rule and is dropped; the
  rule is the PRM's (V4 p.115, V1b s.4.5.5 p.87: 128-bpe render targets TileX or
  linear).
- **S-05** adds 1D height 1 and the 512-element array limits (V4 pp.122-125); the 8192
  limit of 2D is the 13-bit field.
- **S-06**: X/Y Offset are stored as PixelOffset[8:2] and RowOffset[4:1], so the
  "multiple of 4 / of 2" parts are the encoding; the rule checks the zero cases and the
  in-tile ranges of V4 pp.128-129.
- **S-09** runs on SAMPLER, not SURFACE: the clamp mode is a sampler property.
- **S-11** also names the PRM: V4 p.113 requires all render targets including null ones
  to match the depth buffer in Width, Height, Depth, LOD and view extent; Minimum Array
  Element is not in that list and stays the project finding of 8.2. When the render
  target set is unknown, entry 0 is taken as the render target if it is NULL (g4vk binds
  render targets first).
- **M-01** stays STUB: both pointers are 32-byte granular fields; resolution,
  relocation and allocation are K-03, K-04, K-05.
- **M-02** works on unannotated captures too (11.1).
- **M-06**: `sample_c` is the PRM exception (V4 pp.140-141); `ld` and `resinfo` do not
  use the filters and are ignored.
- **B-01**: "tiling bits consistent with the pitch unit" is the encoding (the resolver
  reads the pitch from the bit). The checkable part is the kernel's view: no operand in
  an object fenced Y, and an object fenced X blitted with the tiling enable (V1b
  s.4.5.4: fence walk and surface walk agree). Objects without kernel tiling are not
  checked: g4vk X-tiles images without SET_TILING.
- **B-02**: "cpp <= 4" is the Color Depth encoding and "rectangle inside the
  destination" is K-05; X-tiled pitch must be a multiple of 512 (V1b p.197).
- **B-05** is WARN, not RENDER: V1b s.5.3.10.1 (p.107, rendered) lists "a change of
  rendering engines (2D to 3D, 3D to 2D)" among the conditions under which the render
  cache is guaranteed to be flushed. The explicit MI_FLUSH is crocus and g4vk practice.
- **B-06** source: V1b s.5.3.8 (p.106, "3D color destination buffer used as texture:
  requires explicit render cache flush") and s.8.6 (p.169, both caches before a BLT
  destination is reused as a texture). A draw's depth buffer counts as written when CC
  Depth Buffer Write Enable is set.
- **S-10** and **B-06** compare a texture with a render target of the same object by
  what each covers (`p4_coverage()`), not only by byte range: X-tiled single-image
  surfaces by tile row, and views of one layout (same base, element size, LOD-0 size,
  pitch and tiling) by their levels (LOD, Surface Min LOD) and layers (Minimum Array
  Element). Views without a common level or layer are clean; views of different layouts
  stay compared by byte range. The depth buffer is compared by byte range only.
- Hooks: S-09 SAMPLER; B-05 BLT|DRAW; B-06 BLT|SURFACE.

### 11.4 Hardware findings as rules

- U-11 (logic op on non-UNORM, M5a hang table), M-02 (compare on cube/array), M-03
  (REPEAT on a cube), U-16 (STATUS open item 16) are the measured constructs, without
  widening. U-16 fires on the internal depth upload as well when it writes a layer != 0
  (the driver exempts it because the copy tests ran it; the stream cannot tell the two
  shaders apart): see 11.6.
- The STATUS note that G45 applies Texture LOD Bias to an explicit LOD (lines
  1543-1551) matches Vulkan's definition of `textureLod` with `mipLodBias`, so it is not
  a defect and there is no rule. The only consequence is shader-side (an emulated
  compare path that computes its own LOD must not add the bias twice), which the
  command stream does not show.

### 11.5 Contract changes made in P4

- `g4val_rules.def`: the P4 block (status, severity of B-05, hooks of S-09/B-05/B-06,
  names and sources).
- `tests/rules/rule_tests.def`: the P4 block.
- `validate/meson.build`: `g4val_rules_p4.h` in the P4 list.
- New private header `g4val_rules_p4.h` (`p4_facts()`, `p4_format()`); no change to
  `g4val_priv.h`, `g4val_fields.def` or other shared headers.

### 11.6 Real g4vk output

346 execbufs captured with `libg4vk_val_drm_shim.so` (no-op GPU, unannotated) from
dEQP-VK subsets (api.smoke, texture.filtering 2d/2d_array/3d/cube, texture.shadow
2d/cube/2d_array, api.copy_and_blit image/buffer copies, pipeline render_to_image
cube/2d_array/mipmap, pipeline depth formats, api.image_clearing depth/stencil,
multisample 4x, blend dual_source, renderpass2 low_resolution_z) and g4bench draws/fill/
toggle: 65172 packets, 5219 draws. Every draw with Thread Dispatch Enable had its WM
kernel decoded (render targets and sampler messages known: 4074 draws; 1145 depth-only
draws without a dispatched WM); compare messages were seen on 2D surfaces only and
dual-source writes in the dual_source tests (16 draws). The g4bench captures (first 20
execbufs per run) hold uploads and copies only.

Cause (P7): the P4 collection kept only the first 20 captures per process (a capture
limit such as `G4VAL_CAPTURE_MAX=20`; the exact command was not recorded), and
g4bench submits 31 execbufs during setup (uploads, layout transitions, the pipeline
and descriptor set-up, each followed by a wait) before its first frame: `draws 64 same
2` with `G4B_WARMUP=0` is 33 execbufs, of which the last 2 hold the 130 draws (the
default 5 warm-up frames add 5 more). `validate.sh` captures every execbuf (no
`G4VAL_CAPTURE_MAX`), runs g4bench with `G4B_WARMUP=0`, and reports a g4bench workload
that captured no draw as a setup error; in the quick tier every `draws` variant and
every toggle class captures its draws (e.g. `toggle all`: 86 execbufs, 250 draws).

Only U-16 fires: 255 occurrences (21 distinct sites), all on the internal depth upload
(`genX_meta.c` ds_write, the exception the driver makes in `emit_wm_unit`):
api.image_clearing clear_depth_stencil_image writes Minimum Array Element 1..15 with a
depth-computing pixel shader, texture.shadow uploads depth mip levels 1..6 the same
way. The rule is the measured construct of STATUS open item 16; the driver comment says
the copy tests ran the upload at layers without a hang, but the stream does not tell the
upload shader from an application shader. Ruling needed: confirm on hardware that the
upload is safe at LOD != 0 as well as at layers (only layers are recorded), then either
narrow the rule to what distinguishes the two (if anything does) or waive it for the
upload's sites once P6 annotates them.

**Ruling (P7).** The rule stays as it is. The exact dEQP cases that take the internal
path at layers 1-15 and at LOD 1-6 run in every hardware sweep without a hang, so the
internal path counts as hardware-checked. Waiver selectors (`g4val_waivers_load`):
besides a site glob, `draw:internal` (a draw annotated `G4VAL_ANN_DRAW_INTERNAL`, from
P6 on) and `case:GLOB` (the workload name: `--workload` / `G4VAL_WORKLOAD`, the capture
label, and in `validate.sh` the dEQP case each execbuf is attributed to). Internal and
application draws are kept apart in de-duplication, so that one waiver cannot cover
both. `driver/ci/g4val-waivers.txt` waives U-16 for `draw:internal` and, until P6, for
the `clear_depth_stencil_image` and `texture.shadow` cases. STATUS open item 16 states
what was measured to hang and what not, and that the difference is an open question.
