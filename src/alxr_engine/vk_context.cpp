#include "vk_context.h"
#include "common.h"

#include <cassert>
#include <cstring>

namespace ALXR::Vk {
namespace {
template <typename Tp>
inline void CopyVkStruct(Tp & dst, const Tp & src) {
    constexpr const std::size_t size = sizeof(VkBaseOutStructure);
    static_assert(size == sizeof(VkBaseInStructure));
    static_assert(size < sizeof(Tp));
    std::memcpy(&dst + size, &src + size, sizeof(Tp) - size);
}

template <typename Tp, typename Tq>
inline void VkChainUnlink(Tp& root, Tq& toUnlink) {
    auto rootB = reinterpret_cast<VkBaseOutStructure*>(&root);
    auto toUnlinkB = reinterpret_cast<VkBaseOutStructure*>(&toUnlink);
    while (rootB != nullptr) {
        if (rootB->pNext == toUnlinkB) {
            rootB->pNext = toUnlinkB->pNext;
            toUnlinkB->pNext = nullptr;
            return;
        }
        rootB = rootB->pNext;
    }
}

inline bool IsInVkChain(const void* const root, const void* const node) {
    for (auto it = reinterpret_cast<const VkBaseInStructure*>(root); it != nullptr; it = it->pNext) {
        if (it == node)
            return true;
    }
    return false;
}
}

void VkContext::InitExtFunctions() {
    //if (instance != VK_NULL_HANDLE) {
    //}
    if (device != VK_NULL_HANDLE) {
#ifdef VK_KHR_synchronization2
        if (IsDeviceExtEnabled(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            vkCmdPipelineBarrier2KHR = GetDeviceProcAddr<PFN_vkCmdPipelineBarrier2KHR>("vkCmdPipelineBarrier2KHR");
        }
#endif
    }
}

bool VkContext::GetSupportedDeviceFeatures(DeviceFeatures& features) const {
#if 1
    const auto fpGetPhysicalDeviceFeatures2
        = (PFN_vkGetPhysicalDeviceFeatures2KHR)vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2KHR");
    if (fpGetPhysicalDeviceFeatures2 == nullptr)
        return false;
#else
    constexpr const auto fpGetPhysicalDeviceFeatures2 = vkGetPhysicalDeviceFeatures2KHR;
#endif
    fpGetPhysicalDeviceFeatures2(physicalDevice, &features.features2);

#if (defined(VK_VERSION_1_3) || defined(VK_VERSION_1_2))
    const VkPhysicalDeviceVulkan11Features& featuresV11 = features.featuresV11;
    assert(features.multiview.pNext == nullptr);
    features.multiview = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES_KHR,
        .pNext = nullptr,
        .multiview = featuresV11.multiview,
        .multiviewGeometryShader = featuresV11.multiviewGeometryShader,
        .multiviewTessellationShader = featuresV11.multiviewTessellationShader,
    };
    const VkPhysicalDeviceVulkan12Features& featuresV12 = features.featuresV12;
    assert(features.timeline.pNext == nullptr);
    features.timeline.timelineSemaphore = featuresV12.timelineSemaphore;
#endif
#if defined(VK_VERSION_1_3) && defined(VK_EXT_pipeline_creation_cache_control)
    const VkPhysicalDeviceVulkan13Features& featuresV13 = features.featuresV13;
    assert(features.pipelineCreationCacheControl.pNext == nullptr);
    features.pipelineCreationCacheControl.pipelineCreationCacheControl = featuresV13.pipelineCreationCacheControl;
#endif
    return true;
}

bool VkContext::GetRequiredDeviceFeatures(ALXR::Vk::DeviceFeatures& requiredFeatures) const {
    ALXR::Vk::DeviceFeatures supportedFeatures{};
    if (!GetSupportedDeviceFeatures(supportedFeatures)) {
        Log::Write(Log::Level::Error, "Failed to get device features");
        return false;
    }

    auto& dstFeature = requiredFeatures.features2.features;
    const auto& srcFeature = supportedFeatures.features2.features;

    // shaderStorageImageMultisample used by meta-link runtime, not enabling this causes vk validation errors...
    dstFeature.shaderStorageImageMultisample = srcFeature.shaderStorageImageMultisample;
    dstFeature.shaderImageGatherExtended = srcFeature.shaderImageGatherExtended;    
    dstFeature.shaderStorageImageReadWithoutFormat = srcFeature.shaderStorageImageReadWithoutFormat;
    dstFeature.shaderStorageImageWriteWithoutFormat = srcFeature.shaderStorageImageWriteWithoutFormat;
    dstFeature.fragmentStoresAndAtomics = srcFeature.fragmentStoresAndAtomics;
    dstFeature.vertexPipelineStoresAndAtomics = srcFeature.vertexPipelineStoresAndAtomics;
    dstFeature.shaderInt64 = srcFeature.shaderInt64;
    dstFeature.shaderInt16 = srcFeature.shaderInt16;
    dstFeature.shaderFloat64 = srcFeature.shaderFloat64;

#ifdef VK_VERSION_1_2
    auto& dstFeatureV11 = requiredFeatures.featuresV11;
    const auto& srcFeatureV11 = supportedFeatures.featuresV11;

    if (srcFeatureV11.samplerYcbcrConversion == VK_FALSE) {
        Log::Write(Log::Level::Error, "device feature samplerYcbcrConversion is not supported, this is required to run!");
        return false;
    }
    dstFeatureV11.samplerYcbcrConversion = srcFeatureV11.samplerYcbcrConversion;
    dstFeatureV11.multiview = srcFeatureV11.multiview;
    dstFeatureV11.storagePushConstant16 = srcFeatureV11.storagePushConstant16;
    dstFeatureV11.storageBuffer16BitAccess = srcFeatureV11.storageBuffer16BitAccess;
    dstFeatureV11.uniformAndStorageBuffer16BitAccess = srcFeatureV11.uniformAndStorageBuffer16BitAccess;

    auto& dstFeatureV12 = requiredFeatures.featuresV12;
    const auto& srcFeatureV12 = supportedFeatures.featuresV12;

    if (srcFeatureV12.timelineSemaphore == VK_FALSE) {
        Log::Write(Log::Level::Error, "device feature timelineSemaphore is not supported, this is required to run!");
        return false;
    }
    dstFeatureV12.timelineSemaphore = srcFeatureV12.timelineSemaphore;
    dstFeatureV12.scalarBlockLayout = srcFeatureV12.scalarBlockLayout;
    dstFeatureV12.bufferDeviceAddress = srcFeatureV12.bufferDeviceAddress;
    dstFeatureV12.hostQueryReset = srcFeatureV12.hostQueryReset;
    dstFeatureV12.storagePushConstant8 = srcFeatureV12.storagePushConstant8;
    dstFeatureV12.shaderInt8 = srcFeatureV12.shaderInt8;
    dstFeatureV12.storageBuffer8BitAccess = srcFeatureV12.storageBuffer8BitAccess;
    dstFeatureV12.uniformAndStorageBuffer8BitAccess = srcFeatureV12.uniformAndStorageBuffer8BitAccess;
    dstFeatureV12.shaderFloat16 = srcFeatureV12.shaderFloat16;
    dstFeatureV12.shaderBufferInt64Atomics = srcFeatureV12.shaderBufferInt64Atomics;
    dstFeatureV12.shaderSharedInt64Atomics = srcFeatureV12.shaderSharedInt64Atomics;
    dstFeatureV12.vulkanMemoryModel = srcFeatureV12.vulkanMemoryModel;
    dstFeatureV12.vulkanMemoryModelDeviceScope = srcFeatureV12.vulkanMemoryModelDeviceScope;
    dstFeatureV12.uniformBufferStandardLayout = srcFeatureV12.uniformBufferStandardLayout;
    dstFeatureV12.hostQueryReset = srcFeatureV12.hostQueryReset;
    dstFeatureV12.vulkanMemoryModelAvailabilityVisibilityChains = srcFeatureV12.vulkanMemoryModelAvailabilityVisibilityChains;
    dstFeatureV12.runtimeDescriptorArray = srcFeatureV12.runtimeDescriptorArray;
    dstFeatureV12.shaderSubgroupExtendedTypes = srcFeatureV12.shaderSubgroupExtendedTypes;
    dstFeatureV12.shaderUniformBufferArrayNonUniformIndexing = srcFeatureV12.shaderUniformBufferArrayNonUniformIndexing;
    dstFeatureV12.shaderSampledImageArrayNonUniformIndexing = srcFeatureV12.shaderSampledImageArrayNonUniformIndexing;
    dstFeatureV12.shaderStorageBufferArrayNonUniformIndexing = srcFeatureV12.shaderStorageBufferArrayNonUniformIndexing;
    dstFeatureV12.shaderStorageImageArrayNonUniformIndexing = srcFeatureV12.shaderStorageImageArrayNonUniformIndexing;
#endif

#ifdef VK_VERSION_1_3
    auto& dstFeatureV13 = requiredFeatures.featuresV13;
    const auto& srcFeatureV13 = supportedFeatures.featuresV13;

    dstFeatureV13.dynamicRendering = srcFeatureV13.dynamicRendering;
    dstFeatureV13.maintenance4 = srcFeatureV13.maintenance4;
    dstFeatureV13.synchronization2 = srcFeatureV13.synchronization2;
    dstFeatureV13.computeFullSubgroups = srcFeatureV13.computeFullSubgroups;
    dstFeatureV13.subgroupSizeControl = srcFeatureV13.subgroupSizeControl;
    dstFeatureV13.shaderZeroInitializeWorkgroupMemory = srcFeatureV13.shaderZeroInitializeWorkgroupMemory;
    dstFeatureV13.pipelineCreationCacheControl = srcFeatureV13.pipelineCreationCacheControl;
#endif

//#ifdef VK_KHR_multiview
    if (IsDeviceExtEnabled(VK_KHR_MULTIVIEW_EXTENSION_NAME)) {
        auto& dstMultiview = requiredFeatures.multiview;
        const auto& srcMultiview = supportedFeatures.multiview;
        dstMultiview.multiview = srcMultiview.multiview;
        //dstMultiview.multiviewGeometryShader = srcMultiview.multiviewGeometryShader;
        //dstMultiview.multiviewTessellationShader = srcMultiview.multiviewTessellationShader;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.multiview);
    }
//#endif

#ifdef VK_EXT_pipeline_creation_cache_control
    if (IsDeviceExtEnabled(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME)) {
        auto& dstPipelineCreationCacheControl = requiredFeatures.pipelineCreationCacheControl;
        const auto& srcPipelineCreationCacheControl = supportedFeatures.pipelineCreationCacheControl;
        dstPipelineCreationCacheControl.pipelineCreationCacheControl = srcPipelineCreationCacheControl.pipelineCreationCacheControl;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.pipelineCreationCacheControl);
    }
#endif

    if (IsDeviceExtEnabled(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
        auto& dstTimeline = requiredFeatures.timeline;
        const auto& srcTimeline = supportedFeatures.timeline;
        dstTimeline.timelineSemaphore = srcTimeline.timelineSemaphore;
        //dstMultiview.multiviewGeometryShader = srcMultiview.multiviewGeometryShader;
        //dstMultiview.multiviewTessellationShader = srcMultiview.multiviewTessellationShader;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.timeline);
    }

#ifdef VK_KHR_video_maintenance1
    if (IsDeviceExtEnabled(VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME)) {
        auto& dstVideoMaintenance1 = requiredFeatures.videoMaintenance1;
        const auto& srcVideoMaintenance1 = supportedFeatures.videoMaintenance1;
        dstVideoMaintenance1.videoMaintenance1 = srcVideoMaintenance1.videoMaintenance1;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.videoMaintenance1);
    }
#endif

#ifdef VK_KHR_video_maintenance2
    if (IsDeviceExtEnabled(VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME)) {
        auto& dstVideoMaintenance2 = requiredFeatures.videoMaintenance2;
        const auto& srcVideoMaintenance2 = supportedFeatures.videoMaintenance2;
        dstVideoMaintenance2.videoMaintenance2 = srcVideoMaintenance2.videoMaintenance2;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.videoMaintenance2);
    }
#endif

#ifdef VK_EXT_descriptor_buffer
    if (IsDeviceExtEnabled(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME)) {
        auto& dstDescriptorBuffer = requiredFeatures.descriptorBuffer;
        const auto& srcDescriptorBuffer = supportedFeatures.descriptorBuffer;
        dstDescriptorBuffer.descriptorBuffer = srcDescriptorBuffer.descriptorBuffer;
        dstDescriptorBuffer.descriptorBufferPushDescriptors = srcDescriptorBuffer.descriptorBufferPushDescriptors;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.descriptorBuffer);
    }
#endif

#ifdef VK_EXT_shader_atomic_float
    if (IsDeviceExtEnabled(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME)) {
        auto& dstAtomicFloat = requiredFeatures.atomicFloat;
        const auto& srcAtomicFloat = supportedFeatures.atomicFloat;
        dstAtomicFloat.shaderBufferFloat32Atomics = srcAtomicFloat.shaderBufferFloat32Atomics;
        dstAtomicFloat.shaderBufferFloat32AtomicAdd = srcAtomicFloat.shaderBufferFloat32AtomicAdd;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.atomicFloat);
    }
#endif

#ifdef VK_KHR_cooperative_matrix
    if (IsDeviceExtEnabled(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
        auto& dstCoopMatrix = requiredFeatures.coopMatrix;
        const auto& srcCoopMatrix = supportedFeatures.coopMatrix;
        dstCoopMatrix.cooperativeMatrix = srcCoopMatrix.cooperativeMatrix;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.coopMatrix);
    }
#endif

#ifdef VK_NV_optical_flow
    if (IsDeviceExtEnabled(VK_NV_OPTICAL_FLOW_EXTENSION_NAME)) {
        auto& dstOpticalFlow = requiredFeatures.opticalFlow;
        const auto& srcOpticalFlow = supportedFeatures.opticalFlow;
        dstOpticalFlow.opticalFlow = srcOpticalFlow.opticalFlow;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.opticalFlow);
    }
#endif

#ifdef VK_EXT_shader_object
    if (IsDeviceExtEnabled(VK_EXT_SHADER_OBJECT_EXTENSION_NAME)) {
        auto& dstShaderObject = requiredFeatures.shaderObject;
        const auto& srcShaderObject = supportedFeatures.shaderObject;
        dstShaderObject.shaderObject = srcShaderObject.shaderObject;
    } else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.shaderObject);
    }
#endif

#ifdef VK_KHR_shader_subgroup_rotate
    if (IsDeviceExtEnabled(VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME)) {
        auto& dstSubgroupRotate = requiredFeatures.subgroupRotate;
        const auto& srcSubgroupRotate = supportedFeatures.subgroupRotate;
        dstSubgroupRotate.shaderSubgroupRotate = srcSubgroupRotate.shaderSubgroupRotate;
        dstSubgroupRotate.shaderSubgroupRotateClustered = srcSubgroupRotate.shaderSubgroupRotateClustered;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.subgroupRotate);
    }
#endif

#ifdef VK_EXT_host_image_copy
    if (IsDeviceExtEnabled(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME)) {
        auto& dstHostCopy = requiredFeatures.hostCopy;
        const auto& srcHostCopy = supportedFeatures.hostCopy;
        dstHostCopy.hostImageCopy = srcHostCopy.hostImageCopy;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.hostCopy);
    }
#endif

#ifdef VK_KHR_shader_expect_assume
    if (IsDeviceExtEnabled(VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME)) {
        auto& dstExpectAssume = requiredFeatures.expectAssume;
        const auto& srcExpectAssume = supportedFeatures.expectAssume;
        dstExpectAssume.shaderExpectAssume = srcExpectAssume.shaderExpectAssume;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.expectAssume);
    }
#endif

#ifdef VK_KHR_shader_maximal_reconvergence
    if (IsDeviceExtEnabled(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME)) {
        auto& dstMaximalReconvergence = requiredFeatures.maximalReconvergence;
        const auto& srcMaximalReconvergence = supportedFeatures.maximalReconvergence;
        dstMaximalReconvergence.shaderMaximalReconvergence = srcMaximalReconvergence.shaderMaximalReconvergence;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.maximalReconvergence);
    }
#endif

#ifdef VK_KHR_maintenance9
    if (IsDeviceExtEnabled(VK_KHR_MAINTENANCE_9_EXTENSION_NAME)) {
        auto& dstMaintenance9 = requiredFeatures.maintenance9;
        const auto& srcMaintenance9 = supportedFeatures.maintenance9;
        dstMaintenance9.maintenance9 = srcMaintenance9.maintenance9;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.maintenance9);
    }
#endif

#ifdef VK_KHR_maintenance11
    if (IsDeviceExtEnabled(VK_KHR_MAINTENANCE_11_EXTENSION_NAME)) {
        auto& dstMaintenance11 = requiredFeatures.maintenance11;
        const auto& srcMaintenance11 = supportedFeatures.maintenance11;
        dstMaintenance11.maintenance11 = srcMaintenance11.maintenance11;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.maintenance11);
    }
#endif

#ifdef VK_KHR_unified_image_layouts
    if (IsDeviceExtEnabled(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME)) {
        auto& dstUnifiedImageLayouts = requiredFeatures.unifiedImageLayouts;
        const auto& srcUnifiedImageLayouts = supportedFeatures.unifiedImageLayouts;
        dstUnifiedImageLayouts.unifiedImageLayouts = srcUnifiedImageLayouts.unifiedImageLayouts;
        dstUnifiedImageLayouts.unifiedImageLayoutsVideo = srcUnifiedImageLayouts.unifiedImageLayoutsVideo;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.unifiedImageLayouts);
    }
#endif

#ifdef VK_KHR_workgroup_memory_explicit_layout
    if (IsDeviceExtEnabled(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME)) {
        auto& dstExplicitMemLayout = requiredFeatures.explicitMemLayout;
        const auto& srcExplicitMemLayout = supportedFeatures.explicitMemLayout;
        dstExplicitMemLayout.workgroupMemoryExplicitLayout = srcExplicitMemLayout.workgroupMemoryExplicitLayout;
        dstExplicitMemLayout.workgroupMemoryExplicitLayoutScalarBlockLayout = srcExplicitMemLayout.workgroupMemoryExplicitLayoutScalarBlockLayout;
        dstExplicitMemLayout.workgroupMemoryExplicitLayout8BitAccess = srcExplicitMemLayout.workgroupMemoryExplicitLayout8BitAccess;
        dstExplicitMemLayout.workgroupMemoryExplicitLayout16BitAccess = srcExplicitMemLayout.workgroupMemoryExplicitLayout16BitAccess;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.explicitMemLayout);
    }
#endif

#ifdef VK_EXT_shader_replicated_composites
    if (IsDeviceExtEnabled(VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME)) {
        auto& dstReplicatedComposites = requiredFeatures.replicatedComposites;
        const auto& srcReplicatedComposites = supportedFeatures.replicatedComposites;
        dstReplicatedComposites.shaderReplicatedComposites = srcReplicatedComposites.shaderReplicatedComposites;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.replicatedComposites);
    }
#endif

#ifdef VK_EXT_shader_long_vector
    if (IsDeviceExtEnabled(VK_EXT_SHADER_LONG_VECTOR_EXTENSION_NAME)) {
        auto& dstLongVector = requiredFeatures.longVector;
        const auto& srcLongVector = supportedFeatures.longVector;
        dstLongVector.longVector = srcLongVector.longVector;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.longVector);
    }
#endif

#ifdef VK_EXT_zero_initialize_device_memory
    if (IsDeviceExtEnabled(VK_EXT_ZERO_INITIALIZE_DEVICE_MEMORY_EXTENSION_NAME)) {
        auto& dstZeroInitDeviceMemory = requiredFeatures.zeroInitDeviceMemory;
        const auto& srcZeroInitDeviceMemory = supportedFeatures.zeroInitDeviceMemory;
        dstZeroInitDeviceMemory.zeroInitializeDeviceMemory = srcZeroInitDeviceMemory.zeroInitializeDeviceMemory;
    }
    else {
        VkChainUnlink(requiredFeatures.features2, requiredFeatures.zeroInitDeviceMemory);
    }
#endif
    return true;
}

#ifndef DF_SET_NEXT_PTR
#define DF_SET_NEXT_PTR(ft)                                     \
        ft.pNext = nullptr;                                     \
        if (src == nullptr || IsInVkChain(srcRoot, &src->ft)) { \
            ft.pNext = nextptr;                                 \
            nextptr = &ft;                                      \
        }
#endif

void DeviceProperties::InitNextPtrs(const DeviceProperties* src /*= nullptr*/) {
    const void* const srcRoot = src ? &src->properties : nullptr;
    void* nextptr = &multiview;
    DF_SET_NEXT_PTR(properties);
}

void DeviceFeatures::InitNextPtrs(const DeviceFeatures* const src /*= nullptr*/) {

    const void* const srcRoot = src ? &src->features2 : nullptr;

#if (defined(VK_VERSION_1_3) || defined(VK_VERSION_1_2))
    void* nextptr = nullptr;
#else
    void* nextptr = &multiview;
#endif

#if !defined(VK_VERSION_1_3) && defined(VK_EXT_pipeline_creation_cache_control)
    DF_SET_NEXT_PTR(pipelineCreationCacheControl);
#endif

#if !defined(XR_USE_PLATFORM_ANDROID) && !defined(XR_DISABLE_DECODER_THREAD)

#if !(defined(VK_VERSION_1_3) || defined(VK_VERSION_1_2)) && defined(VK_KHR_timeline_semaphore)
    DF_SET_NEXT_PTR(timeline);
#endif

#ifdef VK_KHR_video_maintenance1
    DF_SET_NEXT_PTR(videoMaintenance1);
#endif
#ifdef VK_KHR_video_maintenance2
    DF_SET_NEXT_PTR(videoMaintenance2);
#endif
#ifdef VK_EXT_shader_object
    DF_SET_NEXT_PTR(shaderObject);
#endif
#ifdef VK_NV_optical_flow
    DF_SET_NEXT_PTR(opticalFlow);
#endif
#ifdef VK_KHR_cooperative_matrix
    DF_SET_NEXT_PTR(coopMatrix);
#endif
#ifdef VK_EXT_shader_atomic_float
    DF_SET_NEXT_PTR(atomicFloat);
#endif
#ifdef VK_EXT_descriptor_buffer
    DF_SET_NEXT_PTR(descriptorBuffer);
#endif
#ifdef VK_KHR_shader_subgroup_rotate
    DF_SET_NEXT_PTR(subgroupRotate);
#endif
#ifdef VK_EXT_host_image_copy
    DF_SET_NEXT_PTR(hostCopy);
#endif
#ifdef VK_KHR_shader_expect_assume
    DF_SET_NEXT_PTR(expectAssume);
#endif
#ifdef VK_KHR_shader_maximal_reconvergence
    DF_SET_NEXT_PTR(maximalReconvergence);
#endif
#ifdef VK_KHR_maintenance9
    DF_SET_NEXT_PTR(maintenance9);
#endif
#ifdef VK_KHR_maintenance11
    DF_SET_NEXT_PTR(maintenance11);
#endif
#ifdef VK_KHR_unified_image_layouts
    DF_SET_NEXT_PTR(unifiedImageLayouts);
#endif
#ifdef VK_KHR_workgroup_memory_explicit_layout
    DF_SET_NEXT_PTR(explicitMemLayout);
#endif
#ifdef VK_EXT_shader_replicated_composites
    DF_SET_NEXT_PTR(replicatedComposites);
#endif
#ifdef VK_EXT_shader_long_vector
    DF_SET_NEXT_PTR(longVector);
#endif
#ifdef VK_EXT_zero_initialize_device_memory
    DF_SET_NEXT_PTR(zeroInitDeviceMemory);
#endif
#ifdef VK_VERSION_1_3
    DF_SET_NEXT_PTR(featuresV13);
#endif
#ifdef VK_VERSION_1_2
    DF_SET_NEXT_PTR(featuresV12);
#endif
#endif
#ifdef VK_VERSION_1_2
    DF_SET_NEXT_PTR(featuresV11);
#endif
    DF_SET_NEXT_PTR(features2);
}
#undef DF_SET_NEXT_PTR

}
