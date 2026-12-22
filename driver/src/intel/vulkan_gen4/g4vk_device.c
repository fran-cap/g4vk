/* Copyright © 2026 g4vk contributors
 * Copyright © 2015 Intel Corporation
 * SPDX-License-Identifier: MIT
 * Derived in part from Mesa: hasvk anv_device.c.
 *
 * Instance, physical device and device objects for the Gen4.5 driver.
 *
 * Structure follows src/intel/vulkan_hasvk/anv_device.c (Intel/i915 parts)
 * and the common Vulkan runtime (vk_instance / vk_physical_device /
 * vk_device / vk_queue).  The values reported here are the M1 claims listed
 * in driver/STATUS.md; the numbers come from
 * docs/research/02-hardware-vs-vulkan-1.1-gap.md. */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef MAJOR_IN_MKDEV
#include <sys/mkdev.h>
#endif
#ifdef MAJOR_IN_SYSMACROS
#include <sys/sysmacros.h>
#endif

#include <xf86drm.h>

#include "g4vk_private.h"

#include "common/intel_gem.h"
#include "common/intel_uuid.h"
#include "drm-uapi/i915_drm.h"
#include "git_sha1.h"
#include "util/build_id.h"
#include "util/log.h"
#include "util/macros.h"
#include "util/mesa-blake3.h"
#include "util/os_misc.h"
#include "util/u_debug.h"
#include "vk_alloc.h"
#include "vk_cmd_enqueue_entrypoints.h"
#include "vk_common_entrypoints.h"
#include "vk_drm_syncobj.h"
#include "vk_util.h"

#if defined(VK_USE_PLATFORM_XCB_KHR) || defined(VK_USE_PLATFORM_XLIB_KHR)
#define G4VK_USE_WSI_PLATFORM
#endif

#define G4VK_DRIVER_NAME "Intel open-source Mesa driver (Gen4, unofficial)"

/* ------------------------------------------------------------------------
 * Instance
 * ------------------------------------------------------------------------ */

static const struct vk_instance_extension_table instance_extensions = {
   .KHR_device_group_creation           = true,
   .KHR_external_fence_capabilities     = true,
   .KHR_external_memory_capabilities    = true,
   .KHR_external_semaphore_capabilities = true,
   .KHR_get_physical_device_properties2 = true,
   .EXT_debug_report                    = true,
   .EXT_debug_utils                     = true,
#ifdef G4VK_USE_WSI_PLATFORM
   .KHR_get_surface_capabilities2       = true,
   .KHR_surface                         = true,
#endif
#ifdef VK_USE_PLATFORM_XCB_KHR
   .KHR_xcb_surface                     = true,
#endif
#ifdef VK_USE_PLATFORM_XLIB_KHR
   .KHR_xlib_surface                    = true,
#endif
   .EXT_headless_surface                = true,
};

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_EnumerateInstanceVersion(uint32_t *pApiVersion)
{
   *pApiVersion = G4VK_API_VERSION;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_EnumerateInstanceExtensionProperties(const char *pLayerName,
                                          uint32_t *pPropertyCount,
                                          VkExtensionProperties *pProperties)
{
   if (pLayerName)
      return vk_error(NULL, VK_ERROR_LAYER_NOT_PRESENT);

   return vk_enumerate_instance_extension_properties(&instance_extensions,
                                                     pPropertyCount,
                                                     pProperties);
}

static VkResult g4vk_physical_device_try_create(struct vk_instance *vk_instance,
                                                struct _drmDevice *drm_device,
                                                struct vk_physical_device **out);
static void g4vk_physical_device_destroy(struct vk_physical_device *vk_pdevice);

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkInstance *pInstance)
{
   struct g4vk_instance *instance;
   VkResult result;

   if (pAllocator == NULL)
      pAllocator = vk_default_allocator();

   instance = vk_zalloc(pAllocator, sizeof(*instance), 8,
                        VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!instance)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_instance_dispatch_table dispatch_table;
   vk_instance_dispatch_table_from_entrypoints(&dispatch_table,
                                               &g4vk_instance_entrypoints,
                                               true);
   vk_instance_dispatch_table_from_entrypoints(&dispatch_table,
                                               &wsi_instance_entrypoints,
                                               false);

   result = vk_instance_init(&instance->vk, &instance_extensions,
                             &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free(pAllocator, instance);
      return vk_error(NULL, result);
   }

   instance->vk.physical_devices.try_create_for_drm =
      g4vk_physical_device_try_create;
   instance->vk.physical_devices.destroy = g4vk_physical_device_destroy;

   *pInstance = g4vk_instance_to_handle(instance);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyInstance(VkInstance _instance,
                     const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_instance, instance, _instance);

   if (!instance)
      return;

   vk_instance_finish(&instance->vk);
   vk_free(&instance->vk.alloc, instance);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
g4vk_GetInstanceProcAddr(VkInstance _instance, const char *pName)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);
   return vk_instance_get_proc_addr(instance, &g4vk_instance_entrypoints,
                                    pName);
}

/* The loader looks this symbol up directly (loader interface version >= 1). */
PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
   return g4vk_GetInstanceProcAddr(instance, pName);
}

/* ------------------------------------------------------------------------
 * Physical device: extensions, features, properties
 * ------------------------------------------------------------------------ */

static void
get_device_extensions(const struct g4vk_physical_device *pdevice,
                      struct vk_device_extension_table *ext)
{
   *ext = (struct vk_device_extension_table) {
      /* Promoted to Vulkan 1.1.  All of them are API-level only; the
       * entrypoints they name are core 1.1 entrypoints the driver has to
       * provide anyway.
       */
      .KHR_bind_memory2                  = true,
      .KHR_dedicated_allocation          = true,
      .KHR_descriptor_update_template    = true,
      .KHR_device_group                  = true,
      .KHR_external_fence                = true,
      .KHR_external_memory               = true,
      .KHR_external_semaphore            = true,
      .KHR_get_memory_requirements2      = true,
      .KHR_maintenance1                  = true,
      .KHR_maintenance2                  = true,
      .KHR_maintenance3                  = true,
      .KHR_multiview                     = true,
      .KHR_relaxed_block_layout          = true,
      .KHR_storage_buffer_storage_class  = true,

      /* vkCreateRenderPass2 / vkCmd*RenderPass2: the common vk_render_pass
       * code on top of the driver's dynamic rendering (as the 1.0 render
       * passes).  No depth/stencil resolves (VK_KHR_depth_stencil_resolve
       * is not exposed).
       */
      .KHR_create_renderpass2            = true,
      /* VkImageFormatListCreateInfo: informational only. */
      .KHR_image_format_list             = true,
      /* VkRenderPassAttachmentBeginInfo: resolved by the common
       * vk_common_CmdBeginRenderPass2.
       */
      .KHR_imageless_framebuffer         = true,
      /* Layouts are not tracked (no compression, no HiZ). */
      .KHR_separate_depth_stencil_layouts = true,
      /* The *2 copy, blit and resolve entrypoints are the driver's own. */
      .KHR_copy_commands2                = true,
      /* INDEX_BYTE (3DSTATE_INDEX_BUFFER), cut index 0xff. */
      .KHR_index_type_uint8              = true,
      .EXT_index_type_uint8              = true,
      /* TCM_MIRROR_ONCE (genX_draw.c), lowered for the CPU paths. */
      .KHR_sampler_mirror_clamp_to_edge  = true,
      /* SPIR-V only: OpTerminateInvocation is a discard, non-semantic
       * instructions are dropped by spirv_to_nir.
       */
      .KHR_shader_terminate_invocation   = true,
      .KHR_shader_non_semantic_info      = true,
      /* Emulated over binary syncobjs by the common runtime
       * (vk_sync_timeline, see g4vk_physical_device_try_create).
       */
      .KHR_timeline_semaphore            = true,
      /* vk_common_GetPhysicalDeviceToolProperties (no tools). */
      .EXT_tooling_info                  = true,
      /* FAIL_ON_PIPELINE_COMPILE_REQUIRED / EARLY_RETURN and externally
       * synchronized caches: handled by the common vk_pipeline and
       * vk_pipeline_cache code, which build every pipeline here.  Also
       * enabled unconditionally by the CTS's custom devices on 1.1
       * (dEQP-VK.api.object_management.alloc_callback_fail.* and
       * multithreaded_per_thread_device.*, vktApiObjectManagementTests.cpp
       * Device::create).
       */
      .EXT_pipeline_creation_cache_control = true,

      /* Properties only: driverID / driverName / conformanceVersion. */
      .KHR_driver_properties             = true,
      /* VkFormatProperties3 (g4vk_GetPhysicalDeviceFormatProperties2). */
      .KHR_format_feature_flags2         = true,

      /* Indirect draws are read on the CPU at submit time, the count too. */
      .KHR_draw_indirect_count           = true,
      /* BaseVertex/BaseInstance/DrawIndex through the SGVS elements. */
      .KHR_shader_draw_parameters        = true,
      /* vkResetQueryPool: a CPU write to the mapped pool (g4vk_query.c).
       * Offered because dEQP-VK.query_pool.occlusion_query.get_reset_*
       * calls it without checking for it (OcclusionQueryTestInstance has no
       * checkSupport for RESULTS_MODE_GET_RESET; a NULL call otherwise).
       */
      .EXT_host_query_reset              = true,

      /* Hard project requirements. */
#ifdef G4VK_USE_WSI_PLATFORM
      .KHR_swapchain                     = true,
#endif
      .KHR_vulkan_memory_model           = true,
   };
}

static void
get_features(const struct g4vk_physical_device *pdevice,
             struct vk_features *f)
{
   *f = (struct vk_features) {
      /* Vulkan 1.0: mandatory */
      .robustBufferAccess = true,

      /* Vulkan 1.0: optional, NATIVE per doc 02 */
      .fullDrawIndexUint32 = true,  /* INDEX_DWORD, gen40.xml 3DSTATE_INDEX_BUFFER */
      .samplerAnisotropy = true,    /* 16:1, gen45.xml SAMPLER_STATE */
      /* BC1-BC5 sampled natively, BC6H/BC7 decoded on the CPU after every
       * write of the blocks (g4vk_image.c).
       */
      .textureCompressionBC = true,
      .depthBiasClamp = true,       /* 3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP */
      /* Indirect draws are read on the CPU at submit time (host
       * operations, g4vk_queue.c), so every field is available.
       */
      .multiDrawIndirect = true,
      .drawIndirectFirstInstance = true,
      /* No logicOp: the G45 PRM (Vol. 2, 9.1.11) allows logic ops only on
       * *_UNORM render targets ("otherwise Logic Ops must be DISABLED"),
       * and Vulkan applies them to UINT/SINT attachments too.  Measured:
       * R16/R32 UINT give wrong results and R32G32B32A32_UINT hangs the GPU.
       */
      /* G45 has the dual-source render-target write (crocus: one dual
       * source target on verx10 >= 45).  No independentBlend: blend
       * factors and functions are global in COLOR_CALC_STATE; only the
       * enable and the write mask are per render target (SURFACE_STATE).
       */
      .dualSrcBlend = true,
      .shaderClipDistance = true,
      /* Polygon modes LINE/POINT through the CLIP kernel (genX_draw.c). */
      .fillModeNonSolid = true,
      /* Occlusion queries count PS_DEPTH_COUNT exactly (g4vk_query.c). */
      .occlusionQueryPrecise = true,
      /* VK_EXT_host_query_reset */
      .hostQueryReset = true,
      /* 4x is supersampling on a 2W x 2H surface: the FS runs once per
       * sample anyway, so sample shading only moves gl_FragCoord and the
       * interpolation functions are extrapolations (g4vk_nir_msaa.c).
       */
      .sampleRateShading = true,
      /* textureGather is four ld messages with the offsets added in the
       * shader (g4vk_nir_tex.c), so any offset works.
       */
      .shaderImageGatherExtended = true,

      /* Vulkan 1.1: mandatory */
      .multiview = true,
      .shaderDrawParameters = true,
      .multiviewGeometryShader = false,
      .multiviewTessellationShader = false,

      /* VK_KHR_vulkan_memory_model (hard project requirement) */
      .vulkanMemoryModel = true,
      /* Required whenever vulkanMemoryModel is: spirv_to_nir rejects any
       * Device-scope instruction (GLSL atomics, memoryBarrier()) when the
       * memory model is supported without device scope
       * (vtn_translate_scope).  Compute runs on the CPU; VS/FS have no
       * stores.
       */
      .vulkanMemoryModelDeviceScope = true,
      .vulkanMemoryModelAvailabilityVisibilityChains = true,

      /* Extensions above Vulkan 1.1 (g4vk_get_device_extensions). */
      .imagelessFramebuffer = true,
      .separateDepthStencilLayouts = true,
      .indexTypeUint8 = true,
      .shaderTerminateInvocation = true,
      .pipelineCreationCacheControl = true,
      .timelineSemaphore = true,
   };
}

static void
get_properties(const struct g4vk_physical_device *pdevice,
               struct vk_properties *p)
{
   const struct intel_device_info *devinfo = &pdevice->info;

   uint64_t page_size;
   if (!os_get_page_size(&page_size))
      page_size = 4096;

   /* Per-stage descriptor limits.  Values above what Gen4 does natively
    * are the Vulkan 1.1 minimums the finished driver intends to honour
    * (claimed, not implemented: see STATUS.md).
    */
   const uint32_t max_samplers = 16;        /* 4-bit sampler index */
   const uint32_t max_sampled_images = 16;
   const uint32_t max_ubos = 12;            /* crocus exposes 1 on Gen4 */
   const uint32_t max_ssbos = 4;            /* read-only on GPU, CPU otherwise */
   const uint32_t max_storage_images = 4;   /* no typed writes before Gen7 */
   const uint32_t max_input_attachments = 4;
   const uint32_t max_rts = 8;
   /* Stages the driver will expose: vertex, fragment, compute (CPU). */
   const uint32_t num_stages = 3;

   /* Gen4 has no MSAA: 4x is rendered on a surface of twice the width
    * and height (docs/design/m5b-cpu-compute-storage-msaa.md section 3,
    * g4vk_nir_msaa.c).
    */
   const VkSampleCountFlags sample_counts = VK_SAMPLE_COUNT_1_BIT |
                                            VK_SAMPLE_COUNT_4_BIT;

   *p = (struct vk_properties) {
      .apiVersion = G4VK_API_VERSION,
      .driverVersion = vk_get_driver_version(),
      .vendorID = 0x8086,
      .deviceID = devinfo->pci_device_id,
      .deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,

      /* Image limits: 13-bit width/height (gen45.xml RENDER_SURFACE_STATE),
       * 3D [0,2047], array [0,511].  2D is 4096: an optimal 2D image of an
       * attachment format can have 4 samples (stored at 2W x 2H), and
       * maxExtent, which has no sample count, must cover it while the CTS
       * requires maxExtent >= maxImageDimension2D for those combinations
       * (api.info.image_format_properties).
       */
      .maxImageDimension1D = 8192,
      .maxImageDimension2D = 4096,
      .maxImageDimension3D = 2048,
      .maxImageDimensionCube = 8192,
      .maxImageArrayLayers = 512,
      .maxTexelBufferElements = 65536,
      .maxUniformBufferRange = 65536,
      .maxStorageBufferRange = 1u << 27,    /* isl max_buffer_size below Gen7 */
      .maxPushConstantsSize = 128,
      .maxMemoryAllocationCount = 4096,
      .maxSamplerAllocationCount = 4000,
      .bufferImageGranularity = 1,
      .sparseAddressSpaceSize = 0,
      .maxBoundDescriptorSets = 4,
      .maxPerStageDescriptorSamplers = max_samplers,
      .maxPerStageDescriptorUniformBuffers = max_ubos,
      .maxPerStageDescriptorStorageBuffers = max_ssbos,
      .maxPerStageDescriptorSampledImages = max_sampled_images,
      .maxPerStageDescriptorStorageImages = max_storage_images,
      .maxPerStageDescriptorInputAttachments = max_input_attachments,
      .maxPerStageResources = max_ubos + max_ssbos + max_sampled_images +
                              max_storage_images + max_input_attachments +
                              max_rts,
      .maxDescriptorSetSamplers = num_stages * max_samplers,
      .maxDescriptorSetUniformBuffers = num_stages * max_ubos,
      .maxDescriptorSetUniformBuffersDynamic = 8,
      .maxDescriptorSetStorageBuffers = num_stages * max_ssbos,
      .maxDescriptorSetStorageBuffersDynamic = 4,
      .maxDescriptorSetSampledImages = num_stages * max_sampled_images,
      .maxDescriptorSetStorageImages = num_stages * max_storage_images,
      .maxDescriptorSetInputAttachments = max_input_attachments,

      /* Vertex input: 5-bit buffer index, 11-bit offset.  Buffer Pitch is
       * [0,2047] (PRM V2 s.3.4.2); a stride of exactly 2048 needs a driver
       * fallback (claimed, not implemented).
       */
      .maxVertexInputAttributes = 16,
      .maxVertexInputBindings = 16,
      .maxVertexInputAttributeOffset = 2047,
      .maxVertexInputBindingStride = 2048,
      .maxVertexOutputComponents = 64,    /* 16 vec4 varyings */

      /* No tessellation, no geometry shaders. */
      .maxTessellationGenerationLevel = 0,
      .maxTessellationPatchSize = 0,
      .maxTessellationControlPerVertexInputComponents = 0,
      .maxTessellationControlPerVertexOutputComponents = 0,
      .maxTessellationControlPerPatchOutputComponents = 0,
      .maxTessellationControlTotalOutputComponents = 0,
      .maxTessellationEvaluationInputComponents = 0,
      .maxTessellationEvaluationOutputComponents = 0,
      .maxGeometryShaderInvocations = 0,
      .maxGeometryInputComponents = 0,
      .maxGeometryOutputComponents = 0,
      .maxGeometryOutputVertices = 0,
      .maxGeometryTotalOutputComponents = 0,

      .maxFragmentInputComponents = 64,
      .maxFragmentOutputAttachments = max_rts,
      .maxFragmentDualSrcAttachments = 1,
      .maxFragmentCombinedOutputResources = max_rts + max_ssbos +
                                            max_storage_images,

      /* Compute runs on the CPU in this design: Vulkan minimums, claimed,
       * not implemented.
       */
      .maxComputeSharedMemorySize = 16384,
      .maxComputeWorkGroupCount = { 65535, 65535, 65535 },
      .maxComputeWorkGroupInvocations = 128,
      .maxComputeWorkGroupSize = { 128, 128, 64 },

      /* SF_STATE allows 4 or 8 sub-pixel bits (PRM V2 s.7.3.8); the driver
       * leaves Vertex Sub Pixel Precision Select at 0, i.e. 8 bits, and the
       * CTS reference rasterizer snaps to the reported value (measured:
       * with 4 reported, renderpasses.*.late_fragment_tests differ at
       * triangle edges).  Sub-texel and mipmap precision are unverified,
       * so they report the minimums; the texel filters of the shader
       * (g4vk_nir_tex.c lower_npot_wrap) round their weights to them.
       */
      .subPixelPrecisionBits = 8,
      .subTexelPrecisionBits = G4VK_TEX_EMU_WEIGHT_BITS,
      .mipmapPrecisionBits = G4VK_TEX_EMU_WEIGHT_BITS,

      .maxDrawIndexedIndexValue = UINT32_MAX,
      .maxDrawIndirectCount = UINT16_MAX,   /* the multiDrawIndirect minimum */
      .maxSamplerLodBias = 15.0f,      /* s4.6 LOD bias field */
      .maxSamplerAnisotropy = 16.0f,

      /* One viewport.  Screen-space X/Y are clamped to [-8K,8K) after the
       * viewport transform (PRM V2 s.7.3.8), so the viewport bounds range is
       * (-8192, 8191), which in turn caps maxViewportDimensions at 4096.
       * maxViewportDimensions must cover every image usable as an
       * attachment, so attachments (and framebuffers) are limited to 4096,
       * which is also the ceiling of the planned 2x2 supersampled MSAA.
       */
      .maxViewports = 1,
      .maxViewportDimensions = { 4096, 4096 },
      .viewportBoundsRange = { -8192.0f, 8191.0f },
      .viewportSubPixelBits = 0,

      .minMemoryMapAlignment = page_size,
      .minTexelBufferOffsetAlignment = 16,
      .minUniformBufferOffsetAlignment = 64,
      .minStorageBufferOffsetAlignment = 64,
      .minTexelOffset = -8,              /* S3 message-header offsets */
      .maxTexelOffset = 7,
      .minTexelGatherOffset = -32,       /* emulated (g4vk_nir_tex.c) */
      .maxTexelGatherOffset = 31,
      /* interpolateAtOffset: extrapolated in the FS (g4vk_nir_msaa.c). */
      .minInterpolationOffset = -0.5f,
      .maxInterpolationOffset = 0.4375f,
      .subPixelInterpolationOffsetBits = 4,

      .maxFramebufferWidth = 4096,
      .maxFramebufferHeight = 4096,
      .maxFramebufferLayers = 256,
      .framebufferColorSampleCounts = sample_counts,
      .framebufferDepthSampleCounts = sample_counts,
      .framebufferStencilSampleCounts = sample_counts,
      .framebufferNoAttachmentsSampleCounts = sample_counts,
      .maxColorAttachments = max_rts,
      .sampledImageColorSampleCounts = sample_counts,
      .sampledImageIntegerSampleCounts = sample_counts,
      .sampledImageDepthSampleCounts = sample_counts,
      .sampledImageStencilSampleCounts = sample_counts,
      .storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxSampleMaskWords = 1,

      /* Timestamp queries (g4vk_query.c): the G4X TIMESTAMP register
       * shifted right by 20 counts quarter nanoseconds (PRM G45 Vol. 1a
       * 8.16.11; devinfo's 12.5 MHz is the Gen5+ rate).  The one queue
       * family is graphics and compute, with 44 valid bits (>= 36).
       */
      .timestampComputeAndGraphics = true,
      .timestampPeriod = 0.25f,

      /* VS gl_ClipDistance through the Gen4 CLIP kernel (genX_draw.c). */
      .maxClipDistances = 8,
      .maxCullDistances = 0,
      .maxCombinedClipAndCullDistances = 8,
      .discreteQueuePriorities = 2,

      /* largePoints / wideLines are not claimed. */
      .pointSizeRange = { 1.0f, 1.0f },
      .lineWidthRange = { 1.0f, 1.0f },
      .pointSizeGranularity = 0.0f,
      .lineWidthGranularity = 0.0f,
      .strictLines = false,
      /* 4x samples on an ordered grid (0.25/0.75), not the standard
       * rotated one.
       */
      .standardSampleLocations = false,
      .optimalBufferCopyOffsetAlignment = 128,
      .optimalBufferCopyRowPitchAlignment = 128,
      .nonCoherentAtomSize = 64,

      /* No sparse support. */
      .sparseResidencyStandard2DBlockShape = false,
      .sparseResidencyStandard2DMultisampleBlockShape = false,
      .sparseResidencyStandard3DBlockShape = false,
      .sparseResidencyAlignedMipSize = false,
      .sparseResidencyNonResidentStrict = false,

      /* Vulkan 1.1 */
      .deviceNodeMask = 0,
      .deviceLUIDValid = false,
      /* Subgroups: minimum required set; compute (CPU) only.  The size is
       * llvmpipe's SIMD width (4 with SSE).
       */
      .subgroupSize = g4vk_cpu_subgroup_size(),
      .subgroupSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT,
      .subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT,
      .subgroupQuadOperationsInAllStages = false,
      .pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_USER_CLIP_PLANES_ONLY,
      .maxMultiviewViewCount = 6,
      .maxMultiviewInstanceIndex = (1u << 27) - 1,
      .protectedNoFault = false,
      .maxPerSetDescriptors = 1024,
      .maxMemoryAllocationSize = 1ull << 30,

      /* VK_KHR_timeline_semaphore (emulated, vk_sync_timeline). */
      .maxTimelineSemaphoreValueDifference = UINT64_MAX,

      /* VK_KHR_driver_properties.  This driver is not conformant and must
       * never claim to be.
       */
      .driverID = VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
      .conformanceVersion = { 0, 0, 0, 0 },

      /* Filled for WSI's device matching (wsi_device_init chains these
       * structs unconditionally); the extensions are not advertised.
       */
      .pciDomain = devinfo->pci_domain,
      .pciBus = devinfo->pci_bus,
      .pciDevice = devinfo->pci_dev,
      .pciFunction = devinfo->pci_func,
      .drmHasPrimary = pdevice->has_master,
      .drmPrimaryMajor = pdevice->master_major,
      .drmPrimaryMinor = pdevice->master_minor,
      .drmHasRender = pdevice->has_local,
      .drmRenderMajor = pdevice->local_major,
      .drmRenderMinor = pdevice->local_minor,
   };

   snprintf(p->deviceName, sizeof(p->deviceName), "%s", devinfo->name);
   memcpy(p->pipelineCacheUUID, pdevice->pipeline_cache_uuid, VK_UUID_SIZE);
   memcpy(p->driverUUID, pdevice->driver_uuid, VK_UUID_SIZE);
   memcpy(p->deviceUUID, pdevice->device_uuid, VK_UUID_SIZE);
   memset(p->deviceLUID, 0, VK_LUID_SIZE);

   snprintf(p->driverName, sizeof(p->driverName), "%s", G4VK_DRIVER_NAME);
   snprintf(p->driverInfo, sizeof(p->driverInfo),
            "Mesa " PACKAGE_VERSION MESA_GIT_SHA1 " (not conformant)");
}

/* ------------------------------------------------------------------------
 * Physical device: memory, UUIDs, queues
 * ------------------------------------------------------------------------ */

static void
g4vk_physical_device_init_memory(struct g4vk_physical_device *pdevice)
{
   const struct intel_device_info *devinfo = &pdevice->info;

   /* One global GTT, no PPGTT: everything every client binds shares it.
    * Leave a quarter of it for the display server and other clients, as
    * hasvk does for its non-softpin gens (anv_compute_sys_heap_size()).
    */
   uint64_t ram = devinfo->mem.sram.mappable.size;
   if (ram == 0 && !os_get_total_physical_memory(&ram))
      ram = 0;

   uint64_t heap_size = pdevice->gtt_size * 3 / 4;
   if (ram != 0)
      heap_size = MIN2(heap_size, ram * 3 / 4);

   pdevice->memory.heap_count = 1;
   pdevice->memory.heaps[0] = (VkMemoryHeap) {
      .size = heap_size,
      .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT,
   };

   /* No LLC, snoop-capable.  Type 0: GPU-only memory.  Type 1: CPU-visible
    * through write-combined mappings, which are coherent with the GPU
    * without clflush.  A snooped HOST_CACHED type (I915_CACHING_CACHED) is
    * possible on this platform but is not offered until measured
    * (docs/research/04, "Buffer manager").
    */
   pdevice->memory.type_count = 2;
   pdevice->memory.types[0] = (struct g4vk_memory_type) {
      .property_flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      .heap_index = 0,
   };
   pdevice->memory.types[1] = (struct g4vk_memory_type) {
      .property_flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
      .heap_index = 0,
   };
}

static VkResult
g4vk_physical_device_init_uuids(struct g4vk_physical_device *pdevice)
{
   const struct build_id_note *note =
      build_id_find_nhdr_for_addr(g4vk_physical_device_init_uuids);
   if (!note) {
      return vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                       "Failed to find build-id");
   }

   unsigned build_id_len = build_id_length(note);
   if (build_id_len < BUILD_ID_EXPECTED_HASH_LENGTH) {
      return vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                       "build-id too short.  It needs to be a SHA");
   }

   /* The pipeline cache UUID depends on everything that shapes the NIR and the
    * kernels a cached shader holds besides its key: the driver build (elk
    * and the structure layouts are part of it), the PCI ID, the lowering
    * and compile switches of G4VK_DEBUG, and the elk options of INTEL_DEBUG
    * and INTEL_PRECISE_TRIG (elk_get_compiler_config_value).
    */
   blake3_hasher ctx;
   uint8_t blake3[BLAKE3_KEY_LEN];
   STATIC_ASSERT(VK_UUID_SIZE <= sizeof(blake3));

   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, build_id_data(note), build_id_len);
   _mesa_blake3_update(&ctx, &pdevice->info.pci_device_id,
                       sizeof(pdevice->info.pci_device_id));
   const uint64_t options[] = {
      g4vk_debug & G4VK_DEBUG_LOWERING_BITS,
      g4vk_forced_flatten,
      elk_get_compiler_config_value(pdevice->compiler),
   };
   _mesa_blake3_update(&ctx, options, sizeof(options));
   _mesa_blake3_final(&ctx, blake3);
   memcpy(pdevice->pipeline_cache_uuid, blake3, VK_UUID_SIZE);

   intel_uuid_compute_driver_id(pdevice->driver_uuid, &pdevice->info,
                                VK_UUID_SIZE);
   intel_uuid_compute_device_id(pdevice->device_uuid, &pdevice->info,
                                VK_UUID_SIZE);

   return VK_SUCCESS;
}

static void
g4vk_physical_device_get_node_info(struct g4vk_physical_device *pdevice,
                                   const char *primary_path,
                                   const char *render_path)
{
   struct stat st;

   if (primary_path && stat(primary_path, &st) == 0) {
      pdevice->has_master = true;
      pdevice->master_major = major(st.st_rdev);
      pdevice->master_minor = minor(st.st_rdev);
   }

   if (stat(render_path, &st) == 0) {
      pdevice->has_local = true;
      pdevice->local_major = major(st.st_rdev);
      pdevice->local_minor = minor(st.st_rdev);
   }
}

static VkResult
g4vk_physical_device_try_create(struct vk_instance *vk_instance,
                                struct _drmDevice *drm_device,
                                struct vk_physical_device **out)
{
   struct g4vk_instance *instance =
      container_of(vk_instance, struct g4vk_instance, vk);
   VkResult result;

   if (!(drm_device->available_nodes & (1 << DRM_NODE_RENDER)) ||
       drm_device->bustype != DRM_BUS_PCI ||
       drm_device->deviceinfo.pci->vendor_id != 0x8086)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   const char *primary_path =
      (drm_device->available_nodes & (1 << DRM_NODE_PRIMARY)) ?
      drm_device->nodes[DRM_NODE_PRIMARY] : NULL;
   const char *path = drm_device->nodes[DRM_NODE_RENDER];

   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      if (errno == ENOMEM) {
         return vk_errorf(instance, VK_ERROR_OUT_OF_HOST_MEMORY,
                          "Unable to open device %s: out of memory", path);
      }
      return vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                       "Unable to open device %s: %m", path);
   }

   /* Gen4 only, and of Gen4 only G4X (verx10 == 45) for now.  Everything
    * else is silently left to other drivers: never grab a newer Intel GPU.
    */
   struct intel_device_info devinfo;
   if (!intel_get_device_info_from_fd(fd, &devinfo, 4, 4) ||
       devinfo.platform != INTEL_PLATFORM_G4X ||
       devinfo.verx10 != 45) {
      close(fd);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   if (!debug_get_bool_option("MESA_VK_IGNORE_CONFORMANCE_WARNING", false))
      mesa_logw("g4vk: Gen4.5 Vulkan support is incomplete and not conformant");

   struct g4vk_physical_device *pdevice =
      vk_zalloc(&instance->vk.alloc, sizeof(*pdevice), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (pdevice == NULL) {
      result = vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto fail_fd;
   }

   struct vk_physical_device_dispatch_table dispatch_table;
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch_table, &g4vk_physical_device_entrypoints, true);
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch_table, &wsi_physical_device_entrypoints, false);

   /* Extensions, features and properties are filled in below, once the
    * device information they depend on is known.
    */
   result = vk_physical_device_init(&pdevice->vk, &instance->vk,
                                    NULL, NULL, NULL, &dispatch_table);
   if (result != VK_SUCCESS) {
      vk_error(instance, result);
      goto fail_alloc;
   }

   pdevice->instance = instance;
   g4vk_cpu_physical_device_init(pdevice);
   pdevice->info = devinfo;
   isl_device_init(&pdevice->isl_dev, &pdevice->info);
   pdevice->local_fd = fd;

   /* The lowering switches of G4VK_DEBUG shape the compiler options and the
    * pipeline cache UUID: parsed (and latched) before either.
    */
   g4vk_stats_parse_env();
   result = g4vk_physical_device_init_compiler(pdevice);
   if (result != VK_SUCCESS)
      goto fail_base;
   snprintf(pdevice->path, sizeof(pdevice->path), "%s", path);

   pdevice->gtt_size = devinfo.gtt_size ? devinfo.gtt_size :
                                          devinfo.aperture_bytes;
   if (pdevice->gtt_size == 0) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "kernel reported neither GTT nor aperture size");
      goto fail_base;
   }

   /* HOST_VISIBLE memory is write-combined mmap through GEM_MMAP_OFFSET
    * (MMAP_GTT_VERSION >= 4, docs/research/04 section 1.6).  Missing PAT
    * only shows up when the mapping is attempted, so try one now and refuse
    * the device rather than expose a memory type that cannot be mapped.
    */
   if (!devinfo.has_mmap_offset) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "kernel lacks GEM_MMAP_OFFSET (MMAP_GTT_VERSION < 4)");
      goto fail_base;
   }
   result = g4vk_probe_wc_mmap(fd, pdevice);
   if (result != VK_SUCCESS)
      goto fail_base;
   if (debug_get_bool_option("G4VK_DEBUG_WC_PROBE", false))
      mesa_logi("g4vk: write-combined mmap probe passed on %s", path);

   /* X-tiled swapchain images need the kernel tiling set on their BO for
    * the X server (g4vk_bo_set_tiling).  The kernel turns SET_TILING into
    * NONE when it cannot handle the bit-6 swizzle, so the returned mode is
    * checked once here; without it swapchain images stay linear.
    */
   pdevice->scanout_x_tiled = devinfo.has_tiling_uapi &&
                              g4vk_probe_set_tiling(fd);

   g4vk_physical_device_init_memory(pdevice);

   result = g4vk_physical_device_init_uuids(pdevice);
   if (result != VK_SUCCESS)
      goto fail_base;

   g4vk_physical_device_get_node_info(pdevice, primary_path, path);

   /* DRM syncobj is the only sync type (docs/research/04, Synchronisation).
    * VkFence / VkSemaphore come from the common runtime on top of it.
    */
   pdevice->sync_syncobj_type = vk_drm_syncobj_get_type(fd);
   if (!(pdevice->sync_syncobj_type.features & VK_SYNC_FEATURE_CPU_WAIT)) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "kernel lacks DRM syncobj CPU wait");
      goto fail_base;
   }
   /* Binary syncobjs for the kernel: I915_EXEC_FENCE_ARRAY carries no
    * timeline points.  Timeline semaphores (VK_KHR_timeline_semaphore,
    * not a Vulkan 1.1 requirement; mpv/libplacebo needs it) are the
    * common runtime's emulation over binary syncobj points
    * (vk_sync_timeline): the device then submits in DEFERRED mode, and
    * g4vk_queue_submit still only ever sees binary waits and signals.
    */
   pdevice->sync_syncobj_type.features &= ~VK_SYNC_FEATURE_TIMELINE;
   /* perf-frame3: g4vk_queue.c "Binary syncobjs". */
   g4vk_syncobj_type_init(pdevice);
   pdevice->sync_timeline_type =
      vk_sync_timeline_get_type(&pdevice->sync_syncobj_type);
   pdevice->sync_types[0] = &pdevice->sync_syncobj_type;
   pdevice->sync_types[1] = &pdevice->sync_timeline_type.sync;
   pdevice->sync_types[2] = NULL;
   pdevice->vk.supported_sync_types = pdevice->sync_types;

   get_device_extensions(pdevice, &pdevice->vk.supported_extensions);
   get_features(pdevice, &pdevice->vk.supported_features);
   get_properties(pdevice, &pdevice->vk.properties);

   result = g4vk_init_wsi(pdevice);
   if (result != VK_SUCCESS)
      goto fail_base;

   *out = &pdevice->vk;
   return VK_SUCCESS;

fail_base:
   g4vk_physical_device_finish_compiler(pdevice);
   g4vk_cpu_physical_device_finish(pdevice);
   vk_physical_device_finish(&pdevice->vk);
fail_alloc:
   vk_free(&instance->vk.alloc, pdevice);
fail_fd:
   close(fd);
   return result;
}

static void
g4vk_physical_device_destroy(struct vk_physical_device *vk_pdevice)
{
   struct g4vk_physical_device *pdevice =
      container_of(vk_pdevice, struct g4vk_physical_device, vk);

   g4vk_finish_wsi(pdevice);
   g4vk_physical_device_finish_compiler(pdevice);
   g4vk_cpu_physical_device_finish(pdevice);
   close(pdevice->local_fd);
   vk_physical_device_finish(&pdevice->vk);
   vk_free(&pdevice->instance->vk.alloc, pdevice);
}

/* ------------------------------------------------------------------------
 * Physical device queries the runtime does not provide
 * ------------------------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL
g4vk_GetPhysicalDeviceQueueFamilyProperties2(
   VkPhysicalDevice physicalDevice,
   uint32_t *pQueueFamilyPropertyCount,
   VkQueueFamilyProperties2 *pQueueFamilyProperties)
{
   VK_OUTARRAY_MAKE_TYPED(VkQueueFamilyProperties2, out,
                          pQueueFamilyProperties, pQueueFamilyPropertyCount);

   /* One render ring.  Vulkan requires a graphics+compute family; compute
    * runs on the CPU.  Timestamps: bits 63:20 of the TIMESTAMP register.
    */
   vk_outarray_append_typed(VkQueueFamilyProperties2, &out, p) {
      p->queueFamilyProperties = (VkQueueFamilyProperties) {
         .queueFlags = VK_QUEUE_GRAPHICS_BIT |
                       VK_QUEUE_COMPUTE_BIT |
                       VK_QUEUE_TRANSFER_BIT,
         .queueCount = 1,
         .timestampValidBits = 44,
         .minImageTransferGranularity = { 1, 1, 1 },
      };

      vk_foreach_struct(sType, ext, p->pNext)
         vk_debug_ignored_stype(sType);
   }
}

VKAPI_ATTR void VKAPI_CALL
g4vk_GetPhysicalDeviceMemoryProperties2(
   VkPhysicalDevice physicalDevice,
   VkPhysicalDeviceMemoryProperties2 *pMemoryProperties)
{
   VK_FROM_HANDLE(g4vk_physical_device, pdevice, physicalDevice);
   VkPhysicalDeviceMemoryProperties *props =
      &pMemoryProperties->memoryProperties;

   props->memoryTypeCount = pdevice->memory.type_count;
   for (uint32_t i = 0; i < pdevice->memory.type_count; i++) {
      props->memoryTypes[i] = (VkMemoryType) {
         .propertyFlags = pdevice->memory.types[i].property_flags,
         .heapIndex = pdevice->memory.types[i].heap_index,
      };
   }

   props->memoryHeapCount = pdevice->memory.heap_count;
   for (uint32_t i = 0; i < pdevice->memory.heap_count; i++)
      props->memoryHeaps[i] = pdevice->memory.heaps[i];

   vk_foreach_struct(sType, ext, pMemoryProperties->pNext)
      vk_debug_ignored_stype(sType);
}

/* ------------------------------------------------------------------------
 * Device and queue
 * ------------------------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
g4vk_CreateDevice(VkPhysicalDevice physicalDevice,
                  const VkDeviceCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator,
                  VkDevice *pDevice)
{
   VK_FROM_HANDLE(g4vk_physical_device, pdevice, physicalDevice);
   VkResult result;

   /* One family with one queue; anything else is invalid usage, but reject
    * it cleanly rather than index out of bounds.
    */
   for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      const VkDeviceQueueCreateInfo *qci = &pCreateInfo->pQueueCreateInfos[i];
      if (qci->queueFamilyIndex != 0 || qci->queueCount > 1 ||
          pCreateInfo->queueCreateInfoCount > 1)
         return vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                          "only one queue in family 0 is supported");
      if (qci->flags != 0)
         return vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                          "queue create flags are not supported");
   }

   g4vk_stats_parse_env();

   struct g4vk_device *device =
      vk_zalloc2(&pdevice->instance->vk.alloc, pAllocator, sizeof(*device),
                 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device)
      return vk_error(pdevice, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* Driver first, then WSI, then the common runtime, then the generated
    * fail-cleanly stubs (g4vk_stubs_gen.py) for everything still missing.
    * Common entrypoints that cannot work here are either overridden by
    * driver versions (vkCmdExecuteCommands: the common one replays a
    * vk_cmd_queue; buffer binds and copies: the common ones turn buffers
    * into device addresses) or, for the address-based ones the driver
    * does not implement, replaced by the stubs in
    * g4vk_denied_common_entrypoints, installed before the common table.
    * Graphics pipelines come from the common vk_pipeline code on top of
    * g4vk_device_shader_ops.
    */
   /*
    * Secondary command buffers are recorded into a vk_cmd_queue and
    * replayed into the primary by vk_common_CmdExecuteCommands (they can
    * only be emitted once the primary's attachments are known: the
    * inherited framebuffer may be VK_NULL_HANDLE).  So every vkCmd* of the
    * device table is vk_cmd_enqueue_unless_primary_*, which calls the
    * command table (device->cmd_dispatch) for primaries.
    */
   vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                             &g4vk_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                             &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                             &g4vk_denied_common_entrypoints,
                                             false);
   vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                             &vk_common_device_entrypoints,
                                             false);
   vk_device_dispatch_table_from_entrypoints(&device->cmd_dispatch,
                                             &g4vk_stub_device_entrypoints,
                                             false);

   struct vk_device_dispatch_table dispatch_table;
   vk_device_dispatch_table_from_entrypoints(
      &dispatch_table, &vk_cmd_enqueue_unless_primary_device_entrypoints,
      true);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &g4vk_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &g4vk_denied_common_entrypoints,
                                             false);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &vk_common_device_entrypoints,
                                             false);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &g4vk_stub_device_entrypoints,
                                             false);

   result = vk_device_init(&device->vk, &pdevice->vk, &dispatch_table,
                           pCreateInfo, pAllocator);
   if (result != VK_SUCCESS)
      goto fail_alloc;
   device->vk.command_dispatch_table = &device->cmd_dispatch;

   /* The emulated timeline type (vk_sync_timeline) puts the runtime in
    * DEFERRED submit mode: every vkQueueSubmit allocates a vk_queue_submit,
    * queues it under the submit mutex and flushes the queue (perf-frame:
    * about 1300 instructions per submission on the host).  Timeline
    * semaphores can only exist when the timelineSemaphore feature is
    * enabled (VUID-VkSemaphoreTypeCreateInfo-timelineSemaphore-03252), so
    * a device without it has binary syncobjs only and submits each
    * submission directly, as before timeline semaphores were added
    * (vk_device_init picks IMMEDIATE for a device without an emulated
    * timeline type).  This runs before any queue exists, so every queue
    * takes the mode at vk_queue_init.  G4VK_DEBUG=nosubmitimm keeps the
    * runtime's choice.
    */
   if (device->vk.timeline_mode == VK_DEVICE_TIMELINE_MODE_EMULATED &&
       !device->vk.enabled_features.timelineSemaphore &&
       !(g4vk_debug & G4VK_DEBUG_NOSUBMITIMM)) {
      device->vk.timeline_mode = VK_DEVICE_TIMELINE_MODE_NONE;
      device->vk.submit_mode = VK_QUEUE_SUBMIT_MODE_IMMEDIATE;
   }

   /* perf-frame3: the WSI's per-present submission has no command buffers
    * (it waits on the present's wait semaphores and signals the image's
    * fence, wsi_queue_submit2_unordered); with copy_sync_payloads it
    * copies the wait semaphores' fences into those syncobjs
    * (g4vk_copy_sync_payloads: DRM_IOCTL_SYNCOBJ_TRANSFER) instead of an
    * execbuf of the trivial batch through the queue, as hasvk, anv and the
    * other syncobj drivers do: no ring request, batch flush and interrupt
    * per present.  The trivial batch also ordered the signal after every
    * earlier execbuf of the queue; the WSI does not rely on that (its
    * helper is unordered by design: only the present's wait semaphores
    * order it, as the specification has it).  G4VK_DEBUG=nowsicopy
    * submits it through the queue as before.
    */
   if (!(g4vk_debug & G4VK_DEBUG_NOWSICOPY))
      device->vk.copy_sync_payloads = g4vk_copy_sync_payloads;

   device->physical = pdevice;
   g4vk_stats_device_init(device);
   g4vk_bo_cache_init(device);
   simple_mtx_init(&device->lazy_reset_lock, mtx_plain);
   simple_mtx_init(&device->exec_lock, mtx_plain);
   g4vk_wait_init(device);
   g4vk_cpu_device_init(device);
   device->vk.command_buffer_ops = &g4vk_cmd_buffer_ops;
   device->vk.shader_ops = &g4vk_device_shader_ops;

   /* Each VkDevice gets its own fd and GEM context (crocus creates a
    * context on every gen; i915 on Gen4 supports them, docs/research/03
    * section 2.5).
    */
   device->fd = open(pdevice->path, O_RDWR | O_CLOEXEC);
   if (device->fd < 0) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "Unable to open device %s: %m", pdevice->path);
      goto fail_device;
   }
   vk_device_set_drm_fd(&device->vk, device->fd);

   if (!intel_gem_create_context(device->fd, &device->context_id)) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "Unable to create GEM context: %m");
      goto fail_fd;
   }

   /* After a GPU hang the kernel bans the context instead of replaying our
    * batches against lost state; execbuf then fails with -EIO and the
    * device is reported lost (as crocus does, crocus_bufmgr.c).
    */
   if (!intel_gem_set_context_param(device->fd, device->context_id,
                                    I915_CONTEXT_PARAM_RECOVERABLE, false)) {
      result = vk_errorf(pdevice, VK_ERROR_INITIALIZATION_FAILED,
                         "Unable to make the GEM context non-recoverable: %m");
      goto fail_context;
   }

   result = g4vk_bo_create(device, 4096, &device->trivial_batch_bo);
   if (result != VK_SUCCESS)
      goto fail_context;
   result = g4vk_bo_map(device, device->trivial_batch_bo);
   if (result != VK_SUCCESS)
      goto fail_trivial_batch;
   gfx45_emit_trivial_batch(device->trivial_batch_bo->map);

   result = g4vk_device_init_batch_decoder(device);
   if (result != VK_SUCCESS)
      goto fail_trivial_batch;

   result = g4vk_device_init_shaders(device);
   if (result != VK_SUCCESS)
      goto fail_decoder;

   for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      const VkDeviceQueueCreateInfo *qci = &pCreateInfo->pQueueCreateInfos[i];
      if (qci->queueCount == 0)
         continue;

      result = vk_queue_init(&device->queue.vk, &device->vk, qci, 0);
      if (result != VK_SUCCESS)
         goto fail_shaders;

      device->queue.vk.driver_submit = g4vk_queue_submit;
   }

   *pDevice = g4vk_device_to_handle(device);
   return VK_SUCCESS;

fail_shaders:
   g4vk_device_finish_shaders(device);
fail_decoder:
   g4vk_device_finish_batch_decoder(device);
fail_trivial_batch:
   g4vk_bo_unref(device, device->trivial_batch_bo);
fail_context:
   intel_gem_destroy_context(device->fd, device->context_id);
fail_fd:
   close(device->fd);
fail_device:
   vk_device_finish(&device->vk);
   g4vk_cpu_device_finish(device);
   /* Empty here: nothing has put a BO yet. */
   g4vk_bo_cache_finish(device);
   simple_mtx_destroy(&device->stats.lock);
fail_alloc:
   vk_free(&device->vk.alloc, device);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
g4vk_DestroyDevice(VkDevice _device, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(g4vk_device, device, _device);

   if (!device)
      return;

   /* vk_queue_init links the queue into vk_device::queues; finish whatever
    * was initialised.
    */
   if (device->queue.vk.base.device != NULL)
      vk_queue_finish(&device->queue.vk);
   /* The execbuf storage the queue kept between submissions. */
   g4vk_queue_finish_exec(&device->queue);
   g4vk_stats_device_finish(device);

   g4vk_device_finish_shaders(device);
   g4vk_device_finish_batch_decoder(device);
   g4vk_bo_unref(device, device->trivial_batch_bo);
   intel_gem_destroy_context(device->fd, device->context_id);
   /* After vk_device_finish: it destroys the pipeline cache, whose compute
    * shaders delete their llvmpipe state through the context.
    */
   vk_device_finish(&device->vk);
   g4vk_cpu_device_finish(device);
   /* The application has freed its command buffers (their BOs are cached
    * now); close the cached BOs while the fd is still open.
    */
   g4vk_bo_cache_finish(device);
   close(device->fd);
   vk_free(&device->vk.alloc, device);
}
