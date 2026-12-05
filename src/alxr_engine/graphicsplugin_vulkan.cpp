// Copyright (c) 2017-2022, The Khronos Group Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "logger.h"
#include "pch.h"
#include "common.h"
#include "geometry.h"
#include "options.h"
#include "graphicsplugin.h"

#ifdef XR_USE_GRAPHICS_API_VULKAN

#if !defined(NDEBUG)
    #define XR_ENABLE_VULKAN_VALIDATION_LAYER
#endif

#include "xr_eigen.h"
#include "vk_context.h"
#include <cstring>
#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <bit>
#include <mutex>

#ifdef USE_ONLINE_VULKAN_SHADERC
#include <shaderc/shaderc.hpp>
#endif

#ifdef XR_USE_PLATFORM_ANDROID
#include <media/NdkImage.h>
#endif

#include "cuda/WindowsSecurityAttributes.h"
#ifdef XR_ENABLE_CUDA_INTEROP
#include "cuda/vulkancuda_interop.h"
#endif

// glslangValidator doesn't wrap its output in brackets if you don't have it define the whole array.
#if defined(USE_GLSLANGVALIDATOR)
#define SPV_PREFIX {
#define SPV_SUFFIX }
#else
#define SPV_PREFIX
#define SPV_SUFFIX
#endif

#if defined(XR_USE_GRAPHICS_API_D3D11)
#include "d3d_common.h"
#endif

#include <readerwritercircularbuffer.h>
#include "concurrent_queue.h"
#include "timing.h"
#include "foveation.h"
#include "xr_colorspaces.h"

#if !defined(XR_USE_PLATFORM_ANDROID) && !defined(XR_DISABLE_DECODER_THREAD)
    #define XR_USE_DECODER_FFMPEG 1
#else
    #define XR_USE_DECODER_FFMPEG 0
#endif

#if XR_USE_DECODER_FFMPEG
extern "C" {
#include <libavutil/hwcontext_vulkan.h>
}
#endif

namespace {

inline std::string vkResultString(VkResult res) {
    switch (res) {
        case VK_SUCCESS:
            return "SUCCESS";
        case VK_NOT_READY:
            return "NOT_READY";
        case VK_TIMEOUT:
            return "TIMEOUT";
        case VK_EVENT_SET:
            return "EVENT_SET";
        case VK_EVENT_RESET:
            return "EVENT_RESET";
        case VK_INCOMPLETE:
            return "INCOMPLETE";
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return "ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return "ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:
            return "ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST:
            return "ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED:
            return "ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_LAYER_NOT_PRESENT:
            return "ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT:
            return "ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:
            return "ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER:
            return "ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_TOO_MANY_OBJECTS:
            return "ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
            return "ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_SURFACE_LOST_KHR:
            return "ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
            return "ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case VK_SUBOPTIMAL_KHR:
            return "SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR:
            return "ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR:
            return "ERROR_INCOMPATIBLE_DISPLAY_KHR";
        case VK_ERROR_VALIDATION_FAILED_EXT:
            return "ERROR_VALIDATION_FAILED_EXT";
        case VK_ERROR_INVALID_SHADER_NV:
            return "ERROR_INVALID_SHADER_NV";
        default:
            return std::to_string(res);
    }
}

[[noreturn]] inline void ThrowVkResult(VkResult res, const char* originator = nullptr, const char* sourceLocation = nullptr) {
    Throw(Fmt("VkResult failure [%s]", vkResultString(res).c_str()), originator, sourceLocation);
}

inline VkResult CheckVkResult(VkResult res, const char* originator = nullptr, const char* sourceLocation = nullptr) {
    if ((res) < VK_SUCCESS) {
        ThrowVkResult(res, originator, sourceLocation);
    }

    return res;
}

// XXX These really shouldn't have trailing ';'s
#define THROW_VK(res, cmd) ThrowVkResult(res, #cmd, FILE_AND_LINE);
#define CHECK_VKCMD(cmd) CheckVkResult(cmd, #cmd, FILE_AND_LINE);
#define CHECK_VKRESULT(res, cmdStr) CheckVkResult(res, cmdStr, FILE_AND_LINE);

struct MemoryAllocator {
    void Init(const ALXR::Vk::VkContext& vkCtx) {
        m_vkCtx = &vkCtx;
        vkGetPhysicalDeviceMemoryProperties(m_vkCtx->physicalDevice, &m_memProps);
    }

    static constexpr const VkFlags defaultFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    void Allocate(VkMemoryRequirements const& memReqs, VkDeviceMemory* mem, VkFlags flags = defaultFlags,
                  const void* pNext = nullptr) const {
        // Search memtypes to find first index with those properties
        for (uint32_t i = 0; i < m_memProps.memoryTypeCount; ++i) {
            if ((memReqs.memoryTypeBits & (1 << i)) != 0u) {
                // Type is available, does it match user properties?
                if ((m_memProps.memoryTypes[i].propertyFlags & flags) == flags) {
                    const VkMemoryAllocateInfo memAlloc {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .pNext = pNext,
                        .allocationSize = memReqs.size,
                        .memoryTypeIndex = i,
                    };
                    CHECK_VKCMD(vkAllocateMemory(m_vkCtx->device, &memAlloc, nullptr, mem));
                    return;
                }
            }
        }
        THROW("Memory format not supported");
    }

    std::uint32_t FindMemoryType
    (
        const std::uint32_t typeFilter,
        VkMemoryPropertyFlags properties
    ) const
    {
        VkPhysicalDeviceMemoryProperties memProperties;
        vkGetPhysicalDeviceMemoryProperties(m_vkCtx->physicalDevice, &memProperties);

        for (std::uint32_t i = 0; i < memProperties.memoryTypeCount; ++i) {
            if ((typeFilter & (1 << i)) &&
                (memProperties.memoryTypes[i].propertyFlags & properties) ==
                properties) {
                return i;
            }
        }
        throw std::runtime_error("failed to find suitable memory type!");
    }

   private:
    const ALXR::Vk::VkContext* m_vkCtx{ nullptr };
    VkPhysicalDeviceMemoryProperties m_memProps{};
};

struct SemaphoreTimeline {
    VkDevice                   device{ VK_NULL_HANDLE };
    VkSemaphore                fence{ VK_NULL_HANDLE };
    std::atomic<std::uint64_t> fenceValue{ 0 };
    //HANDLE                     fenceEvent = INVALID_HANDLE_VALUE;

    inline SemaphoreTimeline() noexcept = default;
    inline SemaphoreTimeline(SemaphoreTimeline&&) noexcept = delete;
    inline SemaphoreTimeline& operator=(SemaphoreTimeline&&) noexcept = delete;

    inline SemaphoreTimeline(const SemaphoreTimeline&) noexcept = delete;
    inline SemaphoreTimeline& operator=(const SemaphoreTimeline&) noexcept = delete;

    inline ~SemaphoreTimeline() {
        if (device != VK_NULL_HANDLE && fence != VK_NULL_HANDLE)
            vkDestroySemaphore(device, fence, nullptr);
    }

    static constexpr inline VkExternalSemaphoreHandleTypeFlagBits GetDefaultHandleType() {
#ifdef _WIN64
        return true//IsWindows8OrGreater()
            ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT
            : VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
#else
        return VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif /* _WIN64 */
    }

    void Create(VkDevice vkdevice, const bool makeExternal = false)
    {
        device = vkdevice;
        assert(device != VK_NULL_HANDLE);
        const VkSemaphoreTypeCreateInfo timelineCreateInfo {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .pNext = nullptr,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = fenceValue.load()
        };
        VkSemaphoreCreateInfo createInfo {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &timelineCreateInfo,
            .flags = 0
        };
        if (makeExternal)
        {
#ifdef _WIN64
            const WindowsSecurityAttributes winSecurityAttributes{};
            const VkExportSemaphoreWin32HandleInfoKHR vulkanExportSemaphoreWin32HandleInfoKHR {
                .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
                .pNext = nullptr,
                .pAttributes = &winSecurityAttributes,
                .dwAccess = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                .name = (LPCWSTR)nullptr
            };
#endif
            const VkExportSemaphoreCreateInfoKHR vulkanExportSemaphoreCreateInfo {
                .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO_KHR,
#ifdef _WIN64
                .pNext = /*IsWindows8OrGreater()*/true ? &vulkanExportSemaphoreWin32HandleInfoKHR : nullptr,
                .handleTypes = /*IsWindows8OrGreater()*/ true ?
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT :
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT
#else
                .pNext = nullptr,
                .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
#endif
            };
            createInfo.pNext = &vulkanExportSemaphoreCreateInfo;
            CHECK_VKCMD(vkCreateSemaphore(device, &createInfo, nullptr, &fence));
        }
        else
            CHECK_VKCMD(vkCreateSemaphore(device, &createInfo, nullptr, &fence));
    }

    void SignalExec(VkQueue queue, VkSubmitInfo& submitInfo, VkFence execFence = VK_NULL_HANDLE)
    {
        const std::uint64_t fenceVal = fenceValue.load() + 1;
        fenceValue.store(fenceVal);
        const VkTimelineSemaphoreSubmitInfo timelineInfo1 {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .pNext = nullptr,
            .waitSemaphoreValueCount = 0,
            .pWaitSemaphoreValues = nullptr,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &fenceVal
        };
        submitInfo.pNext = &timelineInfo1;
        submitInfo.waitSemaphoreCount = 0;
        submitInfo.pWaitSemaphores = nullptr;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &fence;

        CHECK_VKCMD(vkQueueSubmit(queue, 1, &submitInfo, execFence));
    }

    template < const std::size_t Size >
    using SemaArray = std::array<SemaphoreTimeline*, Size>;

    template < const std::size_t Size >
    using WaiterPipelineFlags = std::array<VkPipelineStageFlags, Size>;

    template < const std::size_t SignalCount, const std::size_t WaiterCount >
    struct SubmitInfo
    {
        template < typename Tp >
        using WaiterArray = std::array<Tp, WaiterCount>;
        template < typename Tp >
        using SignalerArray = std::array<Tp, SignalCount>;

        SignalerArray<std::uint64_t>    signalValues;
        WaiterArray<std::uint64_t>      waiterValues;
        SignalerArray<VkSemaphore>      signalers;
        WaiterArray<VkSemaphore>        waiters;
        VkTimelineSemaphoreSubmitInfo   timelineInfo{};
        VkSubmitInfo                    submitInfo {};

        constexpr inline SubmitInfo(const SubmitInfo&) = default;
        constexpr inline SubmitInfo& operator=(const SubmitInfo&) = default;

        inline SubmitInfo
        (
            const SemaArray<SignalCount>& signalersp,
            const SemaArray<WaiterCount>& waitersp,
            const WaiterPipelineFlags<WaiterCount>& waiterPipelineFlags
        )
        {
            for (std::size_t index = 0; index < waitersp.size(); ++index)
            {
                SemaphoreTimeline& waiter = *waitersp[index];
                waiterValues[index] = waiter.fenceValue.load();
                this->waiters[index] = waiter.fence;
            }

            for (std::size_t index = 0; index < signalersp.size(); ++index)
            {
                auto& signaler = *signalersp[index];
                const std::uint64_t fenceVal = signaler.fenceValue.load() + 1;
                signaler.fenceValue.store(fenceVal);
                signalValues[index] = fenceVal;
                this->signalers[index] = signaler.fence;
            }

            timelineInfo = {
                .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                .pNext = nullptr,
                .waitSemaphoreValueCount = static_cast<std::uint32_t>(waiterValues.size()),
                .pWaitSemaphoreValues = waiterValues.data(),
                .signalSemaphoreValueCount = static_cast<std::uint32_t>(signalValues.size()),
                .pSignalSemaphoreValues = signalValues.data()
            };

            submitInfo = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .pNext = &timelineInfo,
                .waitSemaphoreCount = static_cast<std::uint32_t>(waiters.size()),
                .pWaitSemaphores = waiters.data(),
                .pWaitDstStageMask = waiterPipelineFlags.data(),
                .signalSemaphoreCount = static_cast<std::uint32_t>(signalers.size()),
                .pSignalSemaphores = signalers.data()
            };
        }
    };

    template < const std::size_t SignalCount, const std::size_t WaiterCount >
    static inline SubmitInfo<SignalCount, WaiterCount> make_submit_info
    (
        const SemaArray<SignalCount>& signalers,
        const SemaArray<WaiterCount>& waiters,
        const WaiterPipelineFlags<WaiterCount>& waiterPipelineFlags
    )
    {
        return { signalers, waiters, waiterPipelineFlags };
    }
};

// CmdBuffer - manage VkCommandBuffer state
struct CmdBuffer {
#define LIST_CMDBUFFER_STATES(_) \
    _(Undefined)                 \
    _(Initialized)               \
    _(Recording)                 \
    _(Executable)                \
    _(Executing)
    enum class CmdBufferState {
#define MK_ENUM(name) name,
        LIST_CMDBUFFER_STATES(MK_ENUM)
#undef MK_ENUM
    };
    CmdBufferState state{CmdBufferState::Undefined};
    VkCommandPool pool{VK_NULL_HANDLE};
    VkCommandBuffer buf{VK_NULL_HANDLE};
    VkFence execFence{VK_NULL_HANDLE};

    CmdBuffer() = default;

    CmdBuffer(const CmdBuffer&) = delete;
    CmdBuffer& operator=(const CmdBuffer&) = delete;
    CmdBuffer(CmdBuffer&&) = delete;
    CmdBuffer& operator=(CmdBuffer&&) = delete;

    ~CmdBuffer() {
        SetState(CmdBufferState::Undefined);
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (buf != VK_NULL_HANDLE) {
                vkFreeCommandBuffers(m_vkDevice, pool, 1, &buf);
            }
            if (pool != VK_NULL_HANDLE) {
                vkDestroyCommandPool(m_vkDevice, pool, nullptr);
            }
            if (execFence != VK_NULL_HANDLE) {
                vkDestroyFence(m_vkDevice, execFence, nullptr);
            }
        }
        buf = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        execFence = VK_NULL_HANDLE;
        m_vkDevice = nullptr;
    }

    std::string StateString(CmdBufferState s) {
        switch (s) {
#define MK_CASE(name)          \
    case CmdBufferState::name: \
        return #name;
            LIST_CMDBUFFER_STATES(MK_CASE)
#undef MK_CASE
        }
        return "(Unknown)";
    }

#define CHECK_CBSTATE(s)                                                                                           \
    do                                                                                                             \
        if (state != (s)) {                                                                                        \
            Log::Write(Log::Level::Error,                                                                          \
                       std::string("Expecting state " #s " from ") + __FUNCTION__ + ", in " + StateString(state)); \
            return false;                                                                                          \
        }                                                                                                          \
    while (0)

    bool Init(VkDevice device, uint32_t queueFamilyIndex) {
        CHECK_CBSTATE(CmdBufferState::Undefined);

        m_vkDevice = device;
        assert(m_vkDevice != VK_NULL_HANDLE);
        // Create a command pool to allocate our command buffer from
        const VkCommandPoolCreateInfo cmdPoolInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = queueFamilyIndex
        };
        CHECK_VKCMD(vkCreateCommandPool(m_vkDevice, &cmdPoolInfo, nullptr, &pool));

        // Create the command buffer from the command pool
        const VkCommandBufferAllocateInfo cmd {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .pNext = nullptr,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1
        };
        CHECK_VKCMD(vkAllocateCommandBuffers(m_vkDevice, &cmd, &buf));

        constexpr const VkFenceCreateInfo fenceInfo {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0
        };
        CHECK_VKCMD(vkCreateFence(m_vkDevice, &fenceInfo, nullptr, &execFence));

        SetState(CmdBufferState::Initialized);
        return true;
    }

    bool Begin() {
        CHECK_CBSTATE(CmdBufferState::Initialized);
        constexpr const VkCommandBufferBeginInfo cmdBeginInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        CHECK_VKCMD(vkBeginCommandBuffer(buf, &cmdBeginInfo));
        SetState(CmdBufferState::Recording);
        return true;
    }

    bool End() {
        CHECK_CBSTATE(CmdBufferState::Recording);
        CHECK_VKCMD(vkEndCommandBuffer(buf));
        SetState(CmdBufferState::Executable);
        return true;
    }

    bool Exec(VkQueue queue, VkSubmitInfo& submitInfo)
    {
        CHECK_CBSTATE(CmdBufferState::Executable);

        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &buf;
        CHECK_VKCMD(vkQueueSubmit(queue, 1, &submitInfo, execFence));

        SetState(CmdBufferState::Executing);
        return true;
    }

    bool Exec(VkQueue queue)
    {
        CHECK_CBSTATE(CmdBufferState::Executable);

        const VkSubmitInfo submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = nullptr,
            .commandBufferCount = 1,
            .pCommandBuffers = &buf
        };
        CHECK_VKCMD(vkQueueSubmit(queue, 1, &submitInfo, execFence));

        SetState(CmdBufferState::Executing);
        return true;
    }

    template < const std::size_t Size >
    using SemaArray = std::array<SemaphoreTimeline*, Size>;

    template < const std::size_t Size >
    using WaiterPipelineFlags = std::array<VkPipelineStageFlags, Size>;

    template < const std::size_t SignalCount, const std::size_t WaiterCount >
    bool Exec
    (
        VkQueue queue,
        const SemaArray<SignalCount>& signalers,
        const SemaArray<WaiterCount>& waiters,
        const WaiterPipelineFlags<WaiterCount>& waiterPipelineFlags
    )
    {
        CHECK_CBSTATE(CmdBufferState::Executable);

        auto submitInfo = SemaphoreTimeline::make_submit_info(signalers, waiters, waiterPipelineFlags);
        submitInfo.submitInfo.commandBufferCount = 1;
        submitInfo.submitInfo.pCommandBuffers = &buf;

        CHECK_VKCMD(vkQueueSubmit(queue, 1, &submitInfo.submitInfo, execFence));

        SetState(CmdBufferState::Executing);
        return true;
    }

    template < const std::size_t WaiterCount >
    bool ExecWaiters
    (
        VkQueue queue,
        const SemaArray<WaiterCount>& waiters,
        const WaiterPipelineFlags<WaiterCount>& waiterPipelineFlags
    )
    {
        return Exec<0, WaiterCount>(queue, {}, waiters, waiterPipelineFlags);
    }

    template < const std::size_t SignalerCount >
    bool ExecSignalers
    (
        VkQueue queue,
        const SemaArray<SignalerCount>& signalers
    )
    {
        return Exec<SignalerCount, 0>(queue, signalers, {}, {});
    }

    bool Wait() {
        // Waiting on a not-in-flight command buffer is a no-op
        if (state == CmdBufferState::Initialized) {
            return true;
        }

        CHECK_CBSTATE(CmdBufferState::Executing);

        const uint32_t timeoutNs = 1 * 1000 * 1000 * 1000;
        for (int i = 0; i < 5; ++i) {
            auto res = vkWaitForFences(m_vkDevice, 1, &execFence, VK_TRUE, timeoutNs);
            if (res == VK_SUCCESS) {
                // Buffer can be executed multiple times...
                SetState(CmdBufferState::Executable);
                return true;
            }
            Log::Write(Log::Level::Info, "Waiting for CmdBuffer fence timed out, retrying...");
        }

        return false;
    }

    bool Reset() {
        if (state != CmdBufferState::Initialized) {
            CHECK_CBSTATE(CmdBufferState::Executable);

            CHECK_VKCMD(vkResetFences(m_vkDevice, 1, &execFence));
            CHECK_VKCMD(vkResetCommandBuffer(buf, 0));

            SetState(CmdBufferState::Initialized);
        }

        return true;
    }

   private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};

    void SetState(CmdBufferState newState) { state = newState; }

#undef CHECK_CBSTATE
#undef LIST_CMDBUFFER_STATES
};

// ShaderProgram to hold a pair of vertex & fragment shaders
struct ShaderProgram {
    std::array<VkPipelineShaderStageCreateInfo, 2> shaderInfo{{
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .module = VK_NULL_HANDLE,
            .pSpecializationInfo = nullptr
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .module = VK_NULL_HANDLE,
            .pSpecializationInfo = nullptr
        }
    }};

    ShaderProgram() = default;
    ~ShaderProgram() {
        if (m_vkDevice != nullptr) {
            for (auto& si : shaderInfo) {
                if (si.module != VK_NULL_HANDLE) {
                    vkDestroyShaderModule(m_vkDevice, si.module, nullptr);
                }
                si.module = VK_NULL_HANDLE;
            }
        }
        shaderInfo = {};
        m_vkDevice = nullptr;
    }

    ShaderProgram(const ShaderProgram&) = delete;
    ShaderProgram& operator=(const ShaderProgram&) = delete;
    ShaderProgram(ShaderProgram&&) = delete;
    ShaderProgram& operator=(ShaderProgram&&) = delete;


    constexpr static const char* const EntryPoint = "main";
    using CodeBuffer = std::vector<std::uint32_t>;

    void LoadVertexShader(const CodeBuffer& code,   const char* const mainName=EntryPoint) { Load(0, code, mainName); }
    void LoadFragmentShader(const CodeBuffer& code, const char* const mainName=EntryPoint) { Load(1, code, mainName); }
    
    void Init(VkDevice device) { m_vkDevice = device; }

    bool AllLoaded() const {
        for (const auto& si : shaderInfo) {
            if (si.module == VK_NULL_HANDLE) {
                return false;
            }
        }
        return true;
    }

   private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};

    void Load(uint32_t index, const CodeBuffer& code, const char* const mainName) {

        auto& si = shaderInfo[index];
        si.pName = mainName;
        std::string name;
        switch (index) {
            case 0:
                si.stage = VK_SHADER_STAGE_VERTEX_BIT;
                name = "vertex";
                break;
            case 1:
                si.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                name = "fragment";
                break;
            default:
                THROW(Fmt("Unknown code index %d", index));
        }

        const VkShaderModuleCreateInfo modInfo{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = code.size() * sizeof(code[0]),
            .pCode = &code[0],
        };
        CHECK_MSG((modInfo.codeSize > 0) && modInfo.pCode, Fmt("Invalid %s shader ", name.c_str()));

        CHECK_VKCMD(vkCreateShaderModule(m_vkDevice, &modInfo, nullptr, &si.module));

        Log::Write(Log::Level::Verbose, Fmt("Loaded %s shader", name.c_str()));
    }
};

using VertexInputAttributeDescriptionSet = std::vector<VkVertexInputAttributeDescription>;
// VertexBuffer base class
struct VertexBufferBase {
    VkBuffer idxBuf{VK_NULL_HANDLE};
    VkDeviceMemory idxMem{VK_NULL_HANDLE};
    VkBuffer vtxBuf{VK_NULL_HANDLE};
    VkDeviceMemory vtxMem{VK_NULL_HANDLE};
    VkVertexInputBindingDescription bindDesc{};
    VertexInputAttributeDescriptionSet attrDesc{};
    struct {
        uint32_t idx;
        uint32_t vtx;
    } count = {0, 0};

    VertexBufferBase() = default;

    void Clear() {
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (idxBuf != VK_NULL_HANDLE) {
                vkDestroyBuffer(m_vkDevice, idxBuf, nullptr);
            }
            if (idxMem != VK_NULL_HANDLE) {
                vkFreeMemory(m_vkDevice, idxMem, nullptr);
            }
            if (vtxBuf != VK_NULL_HANDLE) {
                vkDestroyBuffer(m_vkDevice, vtxBuf, nullptr);
            }
            if (vtxMem != VK_NULL_HANDLE) {
                vkFreeMemory(m_vkDevice, vtxMem, nullptr);
            }
        }
        idxBuf = VK_NULL_HANDLE;
        idxMem = VK_NULL_HANDLE;
        vtxBuf = VK_NULL_HANDLE;
        vtxMem = VK_NULL_HANDLE;
        bindDesc = {};
        attrDesc.clear();
        count = {0, 0};
        m_vkDevice = VK_NULL_HANDLE;
    }
    ~VertexBufferBase() { Clear(); }

    VertexBufferBase(const VertexBufferBase&) = delete;
    VertexBufferBase& operator=(const VertexBufferBase&) = delete;
    VertexBufferBase(VertexBufferBase&&) = delete;
    VertexBufferBase& operator=(VertexBufferBase&&) = delete;
    void Init(VkDevice device, const MemoryAllocator* memAllocator, const std::vector<VkVertexInputAttributeDescription>& attr) {
        m_vkDevice = device;
        m_memAllocator = memAllocator;
        attrDesc = attr;
    }

   protected:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
    void AllocateBufferMemory(VkBuffer buf, VkDeviceMemory* mem) const {
        VkMemoryRequirements memReq = {};
        vkGetBufferMemoryRequirements(m_vkDevice, buf, &memReq);
        m_memAllocator->Allocate(memReq, mem);
    }

   private:
    const MemoryAllocator* m_memAllocator{nullptr};
};

// VertexBuffer template to wrap the indices and vertices
template <typename T>
struct VertexBuffer final : public VertexBufferBase {
    bool Create(uint32_t idxCount, uint32_t vtxCount) {
        VkBufferCreateInfo bufInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .size = sizeof(uint16_t) * idxCount,
            .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT            
        };
        CHECK_VKCMD(vkCreateBuffer(m_vkDevice, &bufInfo, nullptr, &idxBuf));
        AllocateBufferMemory(idxBuf, &idxMem);
        CHECK_VKCMD(vkBindBufferMemory(m_vkDevice, idxBuf, idxMem, 0));

        bufInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        bufInfo.size = sizeof(T) * vtxCount;
        CHECK_VKCMD(vkCreateBuffer(m_vkDevice, &bufInfo, nullptr, &vtxBuf));
        AllocateBufferMemory(vtxBuf, &vtxMem);
        CHECK_VKCMD(vkBindBufferMemory(m_vkDevice, vtxBuf, vtxMem, 0));

        bindDesc = {
            .binding = 0,
            .stride = sizeof(T),
            .inputRate = VK_VERTEX_INPUT_RATE_VERTEX
        };

        count = {idxCount, vtxCount};

        return true;
    }

    inline void UpdateIndices(const std::uint16_t* data, const std::uint32_t size, const std::uint32_t offset = 0) {
        std::uint16_t* map = nullptr;
        CHECK_VKCMD(vkMapMemory(m_vkDevice, idxMem, sizeof(map[0]) * offset, sizeof(map[0]) * size, 0, (void**)&map));
        std::copy_n(data, size, map);
        vkUnmapMemory(m_vkDevice, idxMem);
    }

    inline void UpdateIndices(const std::uint32_t* data, const std::uint32_t size, const std::uint32_t offset = 0) {
        std::uint16_t* map = nullptr;
        CHECK_VKCMD(vkMapMemory(m_vkDevice, idxMem, sizeof(map[0]) * offset, sizeof(map[0]) * size, 0, (void**)&map));
        for (std::uint32_t idx = 0; idx < size; ++idx) {
            map[idx] = static_cast<std::uint16_t>(data[idx]);
        }
        vkUnmapMemory(m_vkDevice, idxMem);
    }

    inline void UpdateVertices(const T* data, const std::uint32_t size, const std::uint32_t offset = 0) {
        T* map = nullptr;
        CHECK_VKCMD(vkMapMemory(m_vkDevice, vtxMem, sizeof(map[0]) * offset, sizeof(map[0]) * size, 0, (void**)&map));
        std::copy_n(data, size, map);
        vkUnmapMemory(m_vkDevice, vtxMem);
    }
};

struct Texture {
    std::vector<std::size_t> totalImageMemSizes{};
    std::vector<VkDeviceMemory> texMemory{};// { VK_NULL_HANDLE };
    VkImage texImage{ VK_NULL_HANDLE };
    const ALXR::Vk::VkContext* m_vkCtx{nullptr};
    VkImageLayout m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool isOwner{true};

    inline bool IsValid() const { return texImage != VK_NULL_HANDLE && totalImageMemSizes.size() > 0; }

    inline Texture() noexcept = default;

    void Clear()
    {
        if (isOwner && m_vkCtx && m_vkCtx->device != VK_NULL_HANDLE)
        {
            if (texImage != VK_NULL_HANDLE) {
                vkDestroyImage(m_vkCtx->device, texImage, nullptr);
            }
            for (auto tm : texMemory) {
                if (tm != VK_NULL_HANDLE)
                    vkFreeMemory(m_vkCtx->device, tm, nullptr);
            }
        }
        totalImageMemSizes.clear();
        texMemory.clear();        
        texImage = VK_NULL_HANDLE;
        m_vkCtx = nullptr;
        m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    inline ~Texture() {
        Clear();
    }

    inline Texture(const Texture& other) noexcept = delete;
    inline Texture& operator=(const Texture& other) noexcept = delete;

    inline Texture(Texture&& other) noexcept
    : Texture()
    {
        using std::swap;
        totalImageMemSizes = std::move(other.totalImageMemSizes);
        texMemory = std::move(other.texMemory);
        swap(texImage, other.texImage);
        swap(m_vkCtx, other.m_vkCtx);
        swap(m_vkLayout, other.m_vkLayout);
        swap(isOwner, other.isOwner);
    }

    Texture& operator=(Texture&& other) noexcept {
        if (&other == this) {
            return *this;
        }
        Clear();
        using std::swap;
        totalImageMemSizes = std::move(other.totalImageMemSizes);
        texMemory = std::move(other.texMemory);
        swap(texImage, other.texImage);
        swap(m_vkCtx, other.m_vkCtx);
        swap(m_vkLayout, other.m_vkLayout);
        swap(isOwner, other.isOwner);
        return *this;
    }

    void Create
    (
        const ALXR::Vk::VkContext& vkCtx, MemoryAllocator* memAllocator,
        const std::uint32_t width, const std::uint32_t height, const VkFormat format,
        const VkImageTiling imageTiling = VK_IMAGE_TILING_OPTIMAL,
        const VkImageCreateFlags flags = 0
    )
    {
        m_vkCtx = &vkCtx;

        const VkExtent2D size = { width, height };
        const VkImageCreateInfo imageInfo { 
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = flags,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = {
                .width = size.width,
                .height = size.height,
                .depth = 1
            },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,//(VkSampleCountFlagBits)swapchainCreateInfo.sampleCount,
            .tiling = imageTiling,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED
        };
        CHECK_VKCMD(vkCreateImage(m_vkCtx->device, &imageInfo, nullptr, &texImage));

        VkMemoryRequirements memRequirements{};
        vkGetImageMemoryRequirements(m_vkCtx->device, texImage, &memRequirements);
        totalImageMemSizes.push_back(memRequirements.size);
        VkDeviceMemory tm = VK_NULL_HANDLE;
        memAllocator->Allocate(memRequirements, &tm, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        texMemory.push_back(tm);
        CHECK_VKCMD(vkBindImageMemory(m_vkCtx->device, texImage, tm, 0));
    }

    void CreateExported
    (
        const ALXR::Vk::VkContext& vkCtx, MemoryAllocator* memAllocator,
        const std::uint32_t width, const std::uint32_t height, const VkFormat format,
        const VkImageTiling imageTiling = VK_IMAGE_TILING_OPTIMAL,
        const VkImageCreateFlags flags = 0,
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        const VkMemoryPropertyFlags properties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
    )
    {
        m_vkCtx = &vkCtx;
        assert(m_vkCtx != nullptr);

        constexpr const VkExternalMemoryImageCreateInfo vkExternalMemImageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = nullptr,
#ifdef _WIN64
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
#else
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR
#endif
        };
        const VkExtent2D size = { width, height };
        const VkImageCreateInfo imageInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &vkExternalMemImageCreateInfo,
            .flags = flags,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent {
                .width = size.width,
                .height = size.height,
                .depth = 1,
            },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,//(VkSampleCountFlagBits)swapchainCreateInfo.sampleCount,
            .tiling = imageTiling,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        CHECK_VKCMD(vkCreateImage(m_vkCtx->device, &imageInfo, nullptr, &texImage));

        const bool disjointed = (flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0;
        if (!disjointed)
        {
            VkMemoryRequirements memRequirements{};
            vkGetImageMemoryRequirements(m_vkCtx->device, texImage, &memRequirements);

#ifdef _WIN64
            const WindowsSecurityAttributes winSecurityAttributes{};
            const VkExportMemoryWin32HandleInfoKHR vulkanExportMemoryWin32HandleInfoKHR {
                .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                .pNext = nullptr,
                .pAttributes = &winSecurityAttributes,
                .dwAccess = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                .name = (LPCWSTR)nullptr,
            };
#endif
            const VkExportMemoryAllocateInfoKHR vulkanExportMemoryAllocateInfoKHR {
                .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_KHR,
#ifdef _WIN64
                .pNext = /*IsWindows8OrGreater()*/ true ? &vulkanExportMemoryWin32HandleInfoKHR : nullptr,
                .handleTypes = /*IsWindows8OrGreater()*/ true
                    ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
                    : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
#else
                .pNext = nullptr,
                .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
#endif
            };
            VkMemoryRequirements vkMemoryRequirements = {};
            vkGetImageMemoryRequirements(m_vkCtx->device, texImage, &vkMemoryRequirements);
            totalImageMemSizes.push_back(vkMemoryRequirements.size);

            VkDeviceMemory tm = VK_NULL_HANDLE;
            memAllocator->Allocate(memRequirements, &tm, properties, &vulkanExportMemoryAllocateInfoKHR);
            CHECK_VKCMD(vkBindImageMemory(m_vkCtx->device, texImage, tm, 0));

            texMemory.push_back(tm);
        }
        else
        {
            const auto AllocateDisjointed = [&](const VkImageAspectFlagBits aspectPlane, std::size_t& totalImageMemSize) -> VkDeviceMemory
            {
                VkImagePlaneMemoryRequirementsInfo imagePlaneMemoryRequirementsInfo {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO,
                    .pNext = nullptr,
                    .planeAspect = aspectPlane
                };
                const VkImageMemoryRequirementsInfo2 imageMemoryRequirementsInfo2 {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                    .pNext = &imagePlaneMemoryRequirementsInfo,
                    .image = texImage,
                };
                // Get memory requirement for each plane
                VkMemoryRequirements2 memoryRequirements2 {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
                    .pNext = nullptr,
                };
                vkGetImageMemoryRequirements2(m_vkCtx->device, &imageMemoryRequirementsInfo2, &memoryRequirements2);

#ifdef _WIN64
                const WindowsSecurityAttributes winSecurityAttributes{};
                const VkExportMemoryWin32HandleInfoKHR vulkanExportMemoryWin32HandleInfoKHR {
                    .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                    .pNext = nullptr,
                    .pAttributes = &winSecurityAttributes,
                    .dwAccess = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    .name = (LPCWSTR)nullptr,
                };
#endif
                const VkExportMemoryAllocateInfoKHR vulkanExportMemoryAllocateInfoKHR {
                    .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_KHR,
#ifdef _WIN64
                    .pNext = /*IsWindows8OrGreater()*/ true ? &vulkanExportMemoryWin32HandleInfoKHR : nullptr,
                    .handleTypes = /*IsWindows8OrGreater()*/ true
                        ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
                        : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
#else
                    .pNext = nullptr,
                    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
#endif
                };
                totalImageMemSize = memoryRequirements2.memoryRequirements.size;

                VkDeviceMemory disjointMemoryPlane = VK_NULL_HANDLE;
                memAllocator->Allocate(memoryRequirements2.memoryRequirements, &disjointMemoryPlane, properties, &vulkanExportMemoryAllocateInfoKHR);

                return disjointMemoryPlane;
            };

            std::size_t totalImageMemSize = 0;
            auto disjointMemoryPlane = AllocateDisjointed(VK_IMAGE_ASPECT_PLANE_0_BIT, totalImageMemSize);
            CHECK(disjointMemoryPlane);
            texMemory.push_back(disjointMemoryPlane);
            totalImageMemSizes.push_back(totalImageMemSize);

            totalImageMemSize = 0;
            disjointMemoryPlane = AllocateDisjointed(VK_IMAGE_ASPECT_PLANE_1_BIT, totalImageMemSize);
            CHECK(disjointMemoryPlane);
            texMemory.push_back(disjointMemoryPlane);
            totalImageMemSizes.push_back(totalImageMemSize);

            constexpr const std::array<const VkBindImagePlaneMemoryInfo,2> bindImagePlaneMemoryInfo{
                VkBindImagePlaneMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO,
                    .pNext = nullptr,
                    .planeAspect = VK_IMAGE_ASPECT_PLANE_0_BIT
                },
                VkBindImagePlaneMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO,
                    .pNext = nullptr,
                    .planeAspect = VK_IMAGE_ASPECT_PLANE_1_BIT
                },
            };
            const std::array<const VkBindImageMemoryInfo, 2> bindImageMemoryInfo {
                VkBindImageMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
                    .pNext = &bindImagePlaneMemoryInfo[0],
                    .image = texImage,
                    .memory = texMemory[0],
                    .memoryOffset = 0
                },
                VkBindImageMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
                    .pNext = &bindImagePlaneMemoryInfo[1],
                    .image = texImage,
                    .memory = texMemory[1],
                    .memoryOffset = 0
                },
            };
            CHECK_VKCMD(vkBindImageMemory2(m_vkCtx->device, (std::uint32_t)bindImageMemoryInfo.size(), bindImageMemoryInfo.data()));
        }
    }

#ifdef XR_USE_PLATFORM_ANDROID
    using AHBufferFormatProperties = VkAndroidHardwareBufferFormatPropertiesANDROID;
    void CreateAHardwareBufferImported
    (
        const ALXR::Vk::VkContext& vkCtx,
        MemoryAllocator* memAllocator,
        AHardwareBuffer* buffer,
        const std::uint32_t width,
        const std::uint32_t height,
        //const bool useExternalFormat = false
        AHBufferFormatProperties& formatInfo
    )
    {
        m_vkCtx = &vkCtx;

        formatInfo = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
            .pNext = nullptr,
            .format = VK_FORMAT_UNDEFINED,
            .formatFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
        };
        VkAndroidHardwareBufferPropertiesANDROID properties {
            .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
            .pNext = &formatInfo
        };        
        const auto vkGetAndroidHardwareBufferPropertiesANDROID =
            m_vkCtx->GetInstanceProcAddr<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>("vkGetAndroidHardwareBufferPropertiesANDROID");

        CHECK(vkGetAndroidHardwareBufferPropertiesANDROID != nullptr);
        vkGetAndroidHardwareBufferPropertiesANDROID(vkDevice, buffer, &properties);

        const VkExternalFormatANDROID externalFormat {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
            .pNext = nullptr,
            .externalFormat = formatInfo.externalFormat
        };
        const VkExternalMemoryImageCreateInfo externalCreateInfo {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = formatInfo.format != VK_FORMAT_UNDEFINED ?
                        nullptr : &externalFormat,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
        };
        const VkImageCreateInfo imageInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &externalCreateInfo,
            .flags = 0u,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = formatInfo.format,
            .extent { width, height, 1u },
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        CHECK_VKCMD(vkCreateImage(m_vkCtx->device, &imageInfo, nullptr, &texImage));

        const VkImportAndroidHardwareBufferInfoANDROID androidHardwareBufferInfo {
            .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
            .pNext = nullptr,
            .buffer = buffer
        };
        const VkMemoryDedicatedAllocateInfo memoryAllocateInfo {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .pNext = &androidHardwareBufferInfo,
            .image = texImage,
            .buffer = VK_NULL_HANDLE            
        };
        const VkMemoryRequirements memRequirements {
            .size = properties.allocationSize,
            .alignment = 0,
            .memoryTypeBits = properties.memoryTypeBits            
        };
        totalImageMemSizes.push_back(memRequirements.size);
        VkDeviceMemory tm = VK_NULL_HANDLE;
        memAllocator->Allocate(memRequirements, &tm, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &memoryAllocateInfo);
        texMemory.push_back(tm);

        const VkBindImageMemoryInfo bindImageInfo {
            .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
            .pNext = nullptr,
            .image = texImage,
            .memory = tm,
            .memoryOffset = 0,
        };
        CHECK_VKCMD(vkBindImageMemory2(m_vkCtx->device, 1, &bindImageInfo));
    }
#else
    struct AHBufferFormatProperties;
    void CreateAHardwareBufferImported
    (
        const ALXR::Vk::VkContext& /*vkCtx*/,
        MemoryAllocator* /*memAllocator*/,
        struct AHardwareBuffer* /*buffer*/,
        const std::uint32_t /*width*/,
        const std::uint32_t /*height*/,
        struct AHBufferFormatProperties&
    )
    {}
#endif

#ifdef XR_USE_PLATFORM_WIN32
    void CreateImportedD3D11Texture
    (
        const ALXR::Vk::VkContext& vkCtx, MemoryAllocator* memAllocator,
        const HANDLE d3d11Tex, const std::uint32_t width, const std::uint32_t height, const VkFormat format,
        const VkImageTiling imageTiling = VK_IMAGE_TILING_OPTIMAL,
        const VkImageCreateFlags flags = 0,
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        const VkMemoryPropertyFlags properties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
    )
    {
        m_vkCtx = &vkCtx;

        constexpr const VkPhysicalDeviceExternalImageFormatInfo physicalDeviceExternalImageFormatInfo {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .pNext = nullptr,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT
        };
         VkPhysicalDeviceImageFormatInfo2 physicalDeviceImageFormatInfo2 {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &physicalDeviceExternalImageFormatInfo,
            .format = format,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = imageTiling,
            .usage = usage,
            .flags = flags
        };
        VkExternalImageFormatProperties externalImageFormatProperties {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
            .pNext = nullptr
        };
        VkImageFormatProperties2 imageFormatProperties2 {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext = &externalImageFormatProperties
        };
        CHECK_VKCMD(vkGetPhysicalDeviceImageFormatProperties2(m_vkCtx->physicalDevice, &physicalDeviceImageFormatInfo2, &imageFormatProperties2));
        assert(externalImageFormatProperties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
        assert(externalImageFormatProperties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
        assert(externalImageFormatProperties.externalMemoryProperties.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT);
        
        constexpr const VkExternalMemoryImageCreateInfo ExternalMemoryImageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT
        };
        const VkExtent3D Extent = { width, height, 1 };
        const VkImageCreateInfo ImageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &ExternalMemoryImageCreateInfo,
            .flags = flags,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = Extent,
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = imageTiling,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        CHECK_VKCMD(vkCreateImage(m_vkCtx->device, &ImageCreateInfo, nullptr, &texImage));

        const bool disjointed = (flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0;

        if (!disjointed)
        {
            VkMemoryDedicatedRequirements MemoryDedicatedRequirements {
                .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
                .pNext = nullptr
            };
            VkMemoryRequirements2 MemoryRequirements2 {
                .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
                .pNext = &MemoryDedicatedRequirements
            };
            const VkImageMemoryRequirementsInfo2 ImageMemoryRequirementsInfo2 {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                .pNext = nullptr,
                .image = texImage
            };
            // WARN: Memory access violation unless validation instance layer is enabled, otherwise success but...
            vkGetImageMemoryRequirements2(m_vkCtx->device, &ImageMemoryRequirementsInfo2, &MemoryRequirements2);
            //       ... if we happen to be here, MemoryRequirements2 is empty
            VkMemoryRequirements& MemoryRequirements = MemoryRequirements2.memoryRequirements;

            const VkMemoryDedicatedAllocateInfo MemoryDedicatedAllocateInfo {
                .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                .pNext = nullptr,
                .image = texImage,
                .buffer = VK_NULL_HANDLE
            };
            const VkImportMemoryWin32HandleInfoKHR ImportMemoryWin32HandleInfo {
                .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                .pNext = &MemoryDedicatedAllocateInfo,
                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                .handle = d3d11Tex,
                .name = nullptr
            };
            VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
            memAllocator->Allocate(MemoryRequirements, &ImageMemory, properties, &ImportMemoryWin32HandleInfo);
            CHECK(ImageMemory != VK_NULL_HANDLE);

            const VkBindImageMemoryInfo bindImageMemoryInfo{
                .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
                .pNext = nullptr,
                .image = texImage,
                .memory = ImageMemory,
                .memoryOffset = 0
            };
            CHECK_VKCMD(vkBindImageMemory2(m_vkCtx->device, 1, &bindImageMemoryInfo));

            texMemory.push_back(ImageMemory);
            totalImageMemSizes.push_back(MemoryRequirements.size);
        }
        else
        {
            const auto AllocateDisjointed = [&](const VkImageAspectFlagBits aspectPlane, std::size_t& totalImageMemSize) -> VkDeviceMemory
            {
                const VkImagePlaneMemoryRequirementsInfo imagePlaneMemoryRequirementsInfo{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO,
                    .pNext = nullptr,
                    .planeAspect = aspectPlane
                };
                const VkImageMemoryRequirementsInfo2 ImageMemoryRequirementsInfo2{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                    .pNext = &imagePlaneMemoryRequirementsInfo,
                    .image = texImage,
                };
                VkMemoryDedicatedRequirements MemoryDedicatedRequirements{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
                    .pNext = nullptr
                };
                VkMemoryRequirements2 MemoryRequirements2{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
                    .pNext = &MemoryDedicatedRequirements
                };
                vkGetImageMemoryRequirements2(m_vkCtx->device, &ImageMemoryRequirementsInfo2, &MemoryRequirements2);
                VkMemoryRequirements& MemoryRequirements = MemoryRequirements2.memoryRequirements;
                totalImageMemSize = MemoryRequirements.size;

                const VkMemoryDedicatedAllocateInfo MemoryDedicatedAllocateInfo{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                    .pNext = nullptr,
                    .image = VK_NULL_HANDLE,//texImage,
                    .buffer = VK_NULL_HANDLE
                };
                const VkImportMemoryWin32HandleInfoKHR ImportMemoryWin32HandleInfo{
                    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                    .pNext = &MemoryDedicatedAllocateInfo,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
                    .handle = d3d11Tex,
                    .name = nullptr
                };
                VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
                memAllocator->Allocate(MemoryRequirements, &ImageMemory, properties, &ImportMemoryWin32HandleInfo);
                CHECK(ImageMemory != VK_NULL_HANDLE);

                return ImageMemory;
            };

            std::size_t totalImageMemSize = 0;
            auto disjointMemoryPlane = AllocateDisjointed(VK_IMAGE_ASPECT_PLANE_0_BIT, totalImageMemSize);
            CHECK(disjointMemoryPlane);
            texMemory.push_back(disjointMemoryPlane);
            totalImageMemSizes.push_back(totalImageMemSize);

            totalImageMemSize = 0;
            disjointMemoryPlane = AllocateDisjointed(VK_IMAGE_ASPECT_PLANE_1_BIT, totalImageMemSize);
            CHECK(disjointMemoryPlane);
            texMemory.push_back(disjointMemoryPlane);
            totalImageMemSizes.push_back(totalImageMemSize);

            constexpr const std::array<const VkBindImagePlaneMemoryInfo,2> bindImagePlaneMemoryInfo{
                VkBindImagePlaneMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO,
                    .pNext = nullptr,
                    .planeAspect = VK_IMAGE_ASPECT_PLANE_0_BIT
                },
                VkBindImagePlaneMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO,
                    .pNext = nullptr,
                    .planeAspect = VK_IMAGE_ASPECT_PLANE_1_BIT
                },
            };
            const std::array<const VkBindImageMemoryInfo, 2> bindImageMemoryInfo{
                VkBindImageMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
                    .pNext = &bindImagePlaneMemoryInfo[0],
                    .image = texImage,
                    .memory = texMemory[0],
                    .memoryOffset = 0
                },
                VkBindImageMemoryInfo {
                    .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
                    .pNext = &bindImagePlaneMemoryInfo[1],
                    .image = texImage,
                    .memory = texMemory[1],
                    .memoryOffset = 0
                },
            };
            CHECK_VKCMD(vkBindImageMemory2(m_vkCtx->device, (std::uint32_t)bindImageMemoryInfo.size(), bindImageMemoryInfo.data()));
        }
    }
#endif

    void TransitionLayoutV1(CmdBuffer& cmdBuffer, const VkImageLayout newLayout,
                            const uint32_t srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                            const uint32_t dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED)
    {
        const auto oldLayout = m_vkLayout;
        VkAccessFlags srcAccessMask = VK_ACCESS_NONE;
        VkAccessFlags dstAccessMask = VK_ACCESS_NONE;
        VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_NONE;
        VkPipelineStageFlags dstStageMask = VK_PIPELINE_STAGE_NONE;

        if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
            newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            dstStageMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        else if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStageMask  = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        else if (oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStageMask  = VK_PIPELINE_STAGE_TRANSFER_BIT;
            dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        else if (oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            srcStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            dstStageMask  = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        else if ((oldLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR || oldLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            srcAccessMask = (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStageMask  = (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
            dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        else if (oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            (newLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR || newLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)) {
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dstAccessMask = (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            srcStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            dstStageMask  = (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        else {
            Log::Write(Log::Level::Warning, Fmt("unsupported layout transition, old layout: %u target layout: %u, falling back to src/dst VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT", 
                oldLayout, newLayout));
        }

        const VkImageMemoryBarrier imageMemoryBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = srcAccessMask,
            .dstAccessMask = dstAccessMask,
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = srcQueueFamilyIndex,
            .dstQueueFamilyIndex = dstQueueFamilyIndex,
            .image = texImage,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        vkCmdPipelineBarrier
        (
            cmdBuffer.buf, srcStageMask, dstStageMask, 0, 0,
            nullptr, 0, nullptr, 1, &imageMemoryBarrier
        );

        m_vkLayout = newLayout;
    }

    void TransitionLayoutV2(CmdBuffer& cmdBuffer, const VkImageLayout newLayout,
        const uint32_t srcQueueFamilyIndex,
        const uint32_t dstQueueFamilyIndex)
    {
#ifdef VK_KHR_synchronization2
        VkAccessFlags2 srcAccessMask = VK_ACCESS_2_NONE_KHR;
        VkAccessFlags2 dstAccessMask = VK_ACCESS_2_NONE_KHR;
        VkPipelineStageFlags2 srcStageMask = VK_PIPELINE_STAGE_2_NONE_KHR;
        VkPipelineStageFlags2 dstStageMask = VK_PIPELINE_STAGE_2_NONE_KHR;

        if (m_vkLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
            newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            srcStageMask  = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR;
            dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        }
        else if (m_vkLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT_KHR;
            srcStageMask  = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR;
            dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT_KHR;
        }
        else if (m_vkLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT_KHR;
            srcStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
            dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT_KHR;
        }
        else if (m_vkLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT_KHR;
            dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            srcStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT_KHR;
            dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        }
        else if ((m_vkLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR || m_vkLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) &&
            newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            srcAccessMask = (VK_ACCESS_2_SHADER_WRITE_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR); // | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
            dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT_KHR;
            srcStageMask = (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR); // | VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR);
            dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT_KHR;
        }
        else if (m_vkLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            (newLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR || newLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)) {
            srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT_KHR;
            dstAccessMask = (VK_ACCESS_2_SHADER_WRITE_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR); // | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
            srcStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT_KHR;
            dstStageMask = (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR); //| VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR);
        }
        else {
            Log::Write(Log::Level::Warning, Fmt("unsupported layout transition, old layout: %u target layout: %u, falling back to src/dst VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT",
                m_vkLayout, newLayout));
        }

        const VkImageMemoryBarrier2KHR imageMemoryBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR,
            .srcStageMask  = srcStageMask,
            .srcAccessMask = srcAccessMask,
            .dstStageMask  = dstStageMask,
            .dstAccessMask = dstAccessMask,
            .oldLayout = m_vkLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = srcQueueFamilyIndex,
            .dstQueueFamilyIndex = dstQueueFamilyIndex,
            .image = texImage,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            },
        };
        const VkDependencyInfoKHR dependencyInfo = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &imageMemoryBarrier,
        };
        m_vkCtx->vkCmdPipelineBarrier2KHR(cmdBuffer.buf, &dependencyInfo);
        m_vkLayout = newLayout;
#endif
    }

    void TransitionLayout(CmdBuffer& cmdBuffer, const VkImageLayout newLayout,
        const uint32_t srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        const uint32_t dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED) {
        if (newLayout == m_vkLayout)
            return;
#ifdef VK_KHR_synchronization2
        if (m_vkCtx->vkCmdPipelineBarrier2KHR)
            TransitionLayoutV2(cmdBuffer, newLayout, srcQueueFamilyIndex, dstQueueFamilyIndex);
        else
#endif
            TransitionLayoutV1(cmdBuffer, newLayout, srcQueueFamilyIndex, dstQueueFamilyIndex);
    }
};

// RenderPass wrapper
struct RenderPass {
    VkFormat colorFmt{VK_FORMAT_UNDEFINED};
    VkFormat depthFmt{VK_FORMAT_UNDEFINED};
    VkRenderPass pass{VK_NULL_HANDLE};
    std::uint32_t arraySize = 0;
    bool enableVisibilityMask = false;

    RenderPass() = default;

    bool Create(VkDevice device, VkFormat aColorFmt, VkFormat aDepthFmt, const std::uint32_t arraySizeParam, const bool visibilityMask) {
        m_vkDevice = device;
        colorFmt = aColorFmt;
        depthFmt = aDepthFmt;
        arraySize = arraySizeParam;
        enableVisibilityMask = visibilityMask;
        assert(arraySize > 0);
        const bool isMultiView = arraySize > 1;

        // Subpass dependencies for layout transitions
        constexpr static const std::array<const VkSubpassDependency, 2> dependencies = {
            VkSubpassDependency {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
            },
            VkSubpassDependency {
                .srcSubpass = 0,
                .dstSubpass = VK_SUBPASS_EXTERNAL,
                .srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
            },
        };
        //
        //  Setup multiview info for the renderpass
        //
        //  Bit mask that specifies which view rendering is broadcast to
        //  0011 = Broadcast to first and second view (layer)
        //
        constexpr static const std::uint32_t viewMask = 0b00000011;
        //
        //  Bit mask that specifies correlation between views
        //  An implementation may use this for optimizations (concurrent render)
        //
        constexpr static const std::uint32_t correlationMask = 0b00000011;

        constexpr static const VkRenderPassMultiviewCreateInfoKHR renderPassMultiviewCI {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO_KHR,
            .pNext = nullptr,
            .subpassCount = 1,
            .pViewMasks = &viewMask,
            .correlationMaskCount = 1,
            .pCorrelationMasks = &correlationMask,
        };

        VkSubpassDescription subpass = {
            .flags = 0,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS
        };
        std::array<VkAttachmentDescription, 2> at = {};
        VkRenderPassCreateInfo rpInfo{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .pNext = isMultiView ? &renderPassMultiviewCI : nullptr,
            .attachmentCount = 0,
            .pAttachments = at.data(),
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = isMultiView ? (std::uint32_t)dependencies.size() : 0,
            .pDependencies = isMultiView ? dependencies.data() : nullptr
        };
        VkAttachmentReference colorRef {
            .attachment = 0,
            .layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
        };
        if (colorFmt != VK_FORMAT_UNDEFINED) {
            Log::Write(Log::Level::Info, Fmt("setting color frame layout, format: %ld", colorFmt));
            colorRef.attachment = rpInfo.attachmentCount++;
            at[colorRef.attachment] = {
                .format = colorFmt,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,//VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            };
            subpass.colorAttachmentCount = 1;
            subpass.pColorAttachments = &colorRef;
        }

        VkAttachmentReference depthRef {
            .attachment = 1,
            .layout     = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        };
        if (depthFmt != VK_FORMAT_UNDEFINED) {
            depthRef.attachment = rpInfo.attachmentCount++;
            at[depthRef.attachment] = {
                .format = depthFmt,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .stencilLoadOp = enableVisibilityMask ?
                    VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencilStoreOp = enableVisibilityMask ?
                    VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = enableVisibilityMask ?
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            };
            subpass.pDepthStencilAttachment = &depthRef;
        }

        CHECK_VKCMD(vkCreateRenderPass(m_vkDevice, &rpInfo, nullptr, &pass));

        return true;
    }

    ~RenderPass() {
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (pass != VK_NULL_HANDLE) {
                vkDestroyRenderPass(m_vkDevice, pass, nullptr);
            }
        }
        pass = VK_NULL_HANDLE;
        m_vkDevice = VK_NULL_HANDLE;
    }

    RenderPass(const RenderPass&) = delete;
    RenderPass& operator=(const RenderPass&) = delete;
    RenderPass(RenderPass&&) = delete;
    RenderPass& operator=(RenderPass&&) = delete;

   private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
};

// VkImage + framebuffer wrapper
struct RenderTarget {
    VkImage colorImage{VK_NULL_HANDLE};
    VkImage depthImage{VK_NULL_HANDLE};
    VkImageView colorView{VK_NULL_HANDLE};
    VkImageView depthView{VK_NULL_HANDLE};
    VkFramebuffer fb{VK_NULL_HANDLE};

    RenderTarget() = default;

    ~RenderTarget() {
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (fb != VK_NULL_HANDLE) {
                vkDestroyFramebuffer(m_vkDevice, fb, nullptr);
            }
            if (colorView != VK_NULL_HANDLE) {
                vkDestroyImageView(m_vkDevice, colorView, nullptr);
            }
            if (depthView != VK_NULL_HANDLE) {
                vkDestroyImageView(m_vkDevice, depthView, nullptr);
            }
        }

        // Note we don't own color/depthImage, it will get destroyed when xrDestroySwapchain is called
        colorImage = VK_NULL_HANDLE;
        depthImage = VK_NULL_HANDLE;
        colorView = VK_NULL_HANDLE;
        depthView = VK_NULL_HANDLE;
        fb = VK_NULL_HANDLE;
        m_vkDevice = VK_NULL_HANDLE;
    }

    RenderTarget(RenderTarget&& other) noexcept : RenderTarget() {
        using std::swap;
        swap(colorImage, other.colorImage);
        swap(depthImage, other.depthImage);
        swap(colorView, other.colorView);
        swap(depthView, other.depthView);
        swap(fb, other.fb);
        swap(m_vkDevice, other.m_vkDevice);
    }

    RenderTarget& operator=(RenderTarget&& other) noexcept {
        if (&other == this) {
            return *this;
        }
        // Clean up ourselves.
        this->~RenderTarget();
        using std::swap;
        swap(colorImage, other.colorImage);
        swap(depthImage, other.depthImage);
        swap(colorView, other.colorView);
        swap(depthView, other.depthView);
        swap(fb, other.fb);
        swap(m_vkDevice, other.m_vkDevice);
        return *this;
    }

    void Create(VkDevice device, VkImage aColorImage, VkImage aDepthImage, VkExtent2D size, RenderPass& renderPass) {
        m_vkDevice = device;

        colorImage = aColorImage;
        depthImage = aDepthImage;
        assert(renderPass.arraySize > 0);
        const bool isMultiView = renderPass.arraySize > 1;
        const VkImageViewType viewType = isMultiView ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;

        uint32_t attachmentCount = 0;
        std::array<VkImageView, 2> attachments{};

        // Create color image view
        if (colorImage != VK_NULL_HANDLE) {
            const VkImageViewCreateInfo colorViewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = colorImage,
                .viewType = viewType,
                .format = renderPass.colorFmt,
                .components {
                    .r = VK_COMPONENT_SWIZZLE_R,
                    .g = VK_COMPONENT_SWIZZLE_G,
                    .b = VK_COMPONENT_SWIZZLE_B,
                    .a = VK_COMPONENT_SWIZZLE_A
                },
                .subresourceRange {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = renderPass.arraySize
                }
            };
            CHECK_VKCMD(vkCreateImageView(m_vkDevice, &colorViewInfo, nullptr, &colorView));
            attachments[attachmentCount++] = colorView;
        }

        // Create depth image view
        if (depthImage != VK_NULL_HANDLE) {
            constexpr const VkImageAspectFlags DepthOnlyAspectMask{ VK_IMAGE_ASPECT_DEPTH_BIT };
            constexpr const VkImageAspectFlags DepthStencialAspectMask{ VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
            const VkImageAspectFlags aspectMask = renderPass.enableVisibilityMask ? DepthStencialAspectMask : DepthOnlyAspectMask;

            const VkImageViewCreateInfo depthViewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = depthImage,
                .viewType = viewType,
                .format = renderPass.depthFmt,
                .components {
                    .r = VK_COMPONENT_SWIZZLE_R,
                    .g = VK_COMPONENT_SWIZZLE_G,
                    .b = VK_COMPONENT_SWIZZLE_B,
                    .a = VK_COMPONENT_SWIZZLE_A
                },
                .subresourceRange {
                    .aspectMask = aspectMask,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = renderPass.arraySize
                }
            };
            CHECK_VKCMD(vkCreateImageView(m_vkDevice, &depthViewInfo, nullptr, &depthView));
            attachments[attachmentCount++] = depthView;
        }

        const VkFramebufferCreateInfo fbInfo {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .pNext = nullptr,
            .renderPass = renderPass.pass,
            .attachmentCount = attachmentCount,
            .pAttachments = attachments.data(),
            .width = size.width,
            .height = size.height,
            .layers = 1
        };
        CHECK_VKCMD(vkCreateFramebuffer(m_vkDevice, &fbInfo, nullptr, &fb));
    }

    RenderTarget(const RenderTarget&) = delete;
    RenderTarget& operator=(const RenderTarget&) = delete;

private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
};

using f32x16 = float[16];

struct alignas(16) ViewProjectionUniform {
    f32x16 mvp;
};
static_assert(std::is_trivially_copyable_v<ViewProjectionUniform>);

struct alignas(16) MultiViewProjectionUniform {
    f32x16 mvp[2];
};
static_assert(std::is_trivially_copyable_v<MultiViewProjectionUniform>);

// Simple vertex MVP xform & color fragment shader layout
struct PipelineLayout {
    VkPipelineLayout layout{VK_NULL_HANDLE};

    inline PipelineLayout() = default;

    inline void Clear() {
        if (m_vkCtx && m_vkCtx->device != VK_NULL_HANDLE)
        {
            if (layout != VK_NULL_HANDLE)
                vkDestroyPipelineLayout(m_vkCtx->device, layout, nullptr);
            if (descriptorSetLayout != VK_NULL_HANDLE)
                vkDestroyDescriptorSetLayout(m_vkCtx->device, descriptorSetLayout, nullptr);
            if (textureSampler != VK_NULL_HANDLE)
                vkDestroySampler(m_vkCtx->device, textureSampler, nullptr);
            if (m_vkCtx->instance != VK_NULL_HANDLE &&
                ycbcrSamplerConversion != VK_NULL_HANDLE) {
#if 1
                const auto fpDestroySamplerYcbcrConversion =
                    (PFN_vkDestroySamplerYcbcrConversion)vkGetInstanceProcAddr(m_vkCtx->instance, "vkDestroySamplerYcbcrConversion");
                if (fpDestroySamplerYcbcrConversion == nullptr) {
                    throw std::runtime_error(
                        "Vulkan: Proc address for \"vkDestroySamplerYcbcrConversion\" not "
                        "found.\n");
                }
#else
                constexpr const PFN_vkDestroySamplerYcbcrConversion fpDestroySamplerYcbcrConversion =
                    vkDestroySamplerYcbcrConversion;
#endif
                fpDestroySamplerYcbcrConversion(m_vkCtx->device, ycbcrSamplerConversion, nullptr);
            }
        }
        ycbcrSamplerConversion = VK_NULL_HANDLE;
        textureSampler = VK_NULL_HANDLE;
        descriptorSetLayout = VK_NULL_HANDLE;
        layout = VK_NULL_HANDLE;
        m_vkCtx = nullptr;
    }

    ~PipelineLayout() {
        Clear();
    }

    // Simple vertex MVP xform & color fragment shader layout
    void Create(const ALXR::Vk::VkContext& vkCtx, const bool isMultiView) {
        CHECK(vkCtx.IsValid());
        Clear();
        m_vkCtx = &vkCtx;
        static_assert(sizeof(MultiViewProjectionUniform) <= 128);
        static_assert(sizeof(ViewProjectionUniform) <= 128);
        // MVP matrix is a push_constant
        const VkPushConstantRange pcr {
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            .offset = 0,
            .size = (std::uint32_t)(isMultiView ? sizeof(MultiViewProjectionUniform) : sizeof(ViewProjectionUniform)),
        };
        const VkPipelineLayoutCreateInfo pipelineLayoutCreateInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pcr
        };
        CHECK_VKCMD(vkCreatePipelineLayout(m_vkCtx->device, &pipelineLayoutCreateInfo, nullptr, &layout));
    }

    bool IsNull() const { return layout == VK_NULL_HANDLE; }

//////////////////////////////////////////////////////////////////////////////////////////
// Begin Video Stream Layout
    VkSamplerYcbcrConversion ycbcrSamplerConversion{ VK_NULL_HANDLE };
    VkSampler textureSampler{ VK_NULL_HANDLE };
    VkDescriptorSetLayout descriptorSetLayout{ VK_NULL_HANDLE };

    void CreateVideoStreamLayout
    (
        const VkSamplerYcbcrConversionCreateInfo& conversionInfo,
        const ALXR::Vk::VkContext& vkCtx, const bool isMultiview
    )
    {
        CHECK(vkCtx.IsValid());
        Clear();
        m_vkCtx = &vkCtx;
#if 1
        const PFN_vkCreateSamplerYcbcrConversion fpCreateSamplerYcbcrConversion =
            (PFN_vkCreateSamplerYcbcrConversion)vkGetInstanceProcAddr(m_vkCtx->instance, "vkCreateSamplerYcbcrConversion");
        if (fpCreateSamplerYcbcrConversion == nullptr) {
            throw std::runtime_error(
                "Vulkan: Proc address for \"vkCreateSamplerYcbcrConversion\" not "
                "found.\n");
        }
#else
        constexpr const PFN_vkCreateSamplerYcbcrConversion fpCreateSamplerYcbcrConversion =
            vkCreateSamplerYcbcrConversion;
#endif
        CHECK_VKCMD(fpCreateSamplerYcbcrConversion(m_vkCtx->device, &conversionInfo, nullptr, &ycbcrSamplerConversion));

        const VkSamplerYcbcrConversionInfo ycbcrConverInfo {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            .pNext = nullptr,
            .conversion = ycbcrSamplerConversion
        };
        const VkSamplerCreateInfo samplerInfo {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .pNext = &ycbcrConverInfo,
            .flags = 0,            
            .magFilter = conversionInfo.chromaFilter,
            .minFilter = conversionInfo.chromaFilter,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .mipLodBias = 0.0f,            
            .anisotropyEnable = VK_FALSE,
            .maxAnisotropy = 1.0f,
            .compareEnable = VK_FALSE,
            .compareOp = VK_COMPARE_OP_NEVER,
            .minLod = 0.0f,
            .maxLod = 0.0f,
            .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
            .unnormalizedCoordinates = VK_FALSE,
        };
        CHECK_VKCMD(vkCreateSampler(m_vkCtx->device, &samplerInfo, nullptr, &textureSampler));
        
        const std::array<const VkDescriptorSetLayoutBinding, 1> layoutBindings {
            VkDescriptorSetLayoutBinding {
                .binding = 0,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = &textureSampler,
            }
        };
        const VkDescriptorSetLayoutCreateInfo layoutInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .bindingCount = (std::uint32_t)layoutBindings.size(),
            .pBindings = layoutBindings.data()
        };
        CHECK_VKCMD(vkCreateDescriptorSetLayout(m_vkCtx->device, &layoutInfo, nullptr, &descriptorSetLayout));

        constexpr const VkPushConstantRange pcr {
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            .offset = 0,
            .size = (std::uint32_t)sizeof(std::uint32_t),
        };
        CHECK(pcr.size <= 128);
        const VkPipelineLayoutCreateInfo pipelineLayoutCreateInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .setLayoutCount = 1,
            .pSetLayouts = &descriptorSetLayout,
            .pushConstantRangeCount = isMultiview ? 0u : 1u,
            .pPushConstantRanges = isMultiview ? nullptr : &pcr,
        };
        CHECK_VKCMD(vkCreatePipelineLayout(m_vkCtx->device, &pipelineLayoutCreateInfo, nullptr, &layout));
    }
// Begin Video Stream Layout
//////////////////////////////////////////////////////////////////////////////////////////

    PipelineLayout(const PipelineLayout&) = delete;
    PipelineLayout& operator=(const PipelineLayout&) = delete;
    PipelineLayout(PipelineLayout&&) = delete;
    PipelineLayout& operator=(PipelineLayout&&) = delete;

private:
    const ALXR::Vk::VkContext* m_vkCtx{ nullptr };
};

// Pipeline wrapper for rendering pipeline state
struct Pipeline {
    VkPipeline pipe{VK_NULL_HANDLE};
    static constexpr const VkPrimitiveTopology topology{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    std::vector<VkDynamicState> dynamicStateEnables;

    Pipeline() = default;
    ~Pipeline() { Clear(); }

    //void Dynamic(VkDynamicState state) { dynamicStateEnables.emplace_back(state); }

    void Create(VkDevice device, VkExtent2D size, const PipelineLayout& layout, const RenderPass& rp, const ShaderProgram& sp,
                const VertexBufferBase* vb = nullptr) {
        m_vkDevice = device;

        const VkPipelineDynamicStateCreateInfo dynamicState {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .pNext = nullptr,
            .dynamicStateCount = (uint32_t)dynamicStateEnables.size(),
            .pDynamicStates = dynamicStateEnables.data()
        };

        const VkPipelineVertexInputStateCreateInfo vi {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .pNext = nullptr,
            .vertexBindingDescriptionCount = vb ? 1u : 0u,
            .pVertexBindingDescriptions = vb ? &vb->bindDesc : nullptr,
            .vertexAttributeDescriptionCount = vb ? (uint32_t)vb->attrDesc.size() : 0u,
            .pVertexAttributeDescriptions = vb ? vb->attrDesc.data() : nullptr,
        };

        constexpr const VkPipelineInputAssemblyStateCreateInfo ia {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .pNext = nullptr,
            .topology = topology,
            .primitiveRestartEnable = VK_FALSE
        };

        constexpr const VkPipelineRasterizationStateCreateInfo rs {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .pNext = nullptr,
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_BACK_BIT,
            .frontFace = VK_FRONT_FACE_CLOCKWISE,
            .depthBiasEnable = VK_FALSE,
            .depthBiasConstantFactor = 0,
            .depthBiasClamp = 0,
            .depthBiasSlopeFactor = 0,
            .lineWidth = 1.0f,
        };

        constexpr const VkPipelineColorBlendAttachmentState attachState {
            .blendEnable = 0,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
            .colorBlendOp = VK_BLEND_OP_ADD,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .alphaBlendOp = VK_BLEND_OP_ADD,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
        };
        const VkPipelineColorBlendStateCreateInfo cb {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .pNext = nullptr,
            .logicOpEnable = VK_FALSE,
            .logicOp = VK_LOGIC_OP_NO_OP,
            .attachmentCount = 1,
            .pAttachments = &attachState,
            .blendConstants {
                1.0f,
                1.0f,
                1.0f,
                1.0f,
            }
        };
        const VkRect2D scissor = {{0, 0}, size};
#if defined(ORIGIN_BOTTOM_LEFT)
        // Flipped view so origin is bottom-left like GL (requires VK_KHR_maintenance1)
        const VkViewport viewport = {0.0f, (float)size.height, (float)size.width, -(float)size.height, 0.0f, 1.0f};
#else
        // Will invert y after projection
        const VkViewport viewport = {0.0f, 0.0f, (float)size.width, (float)size.height, 0.0f, 1.0f};
#endif
        const VkPipelineViewportStateCreateInfo vp {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .pNext = nullptr,
            .viewportCount = 1,
            .pViewports = &viewport,
            .scissorCount = 1,
            .pScissors = &scissor,
        };
        VkStencilOpState stencilOpState = {
            .failOp = VK_STENCIL_OP_KEEP,
            .passOp = VK_STENCIL_OP_KEEP,
            .depthFailOp = VK_STENCIL_OP_KEEP,
            .compareOp = VK_COMPARE_OP_ALWAYS,
        };
        if (rp.enableVisibilityMask) {
            stencilOpState = {
                .failOp = VK_STENCIL_OP_KEEP,         // Keep current value on stencil test fail
                .passOp = VK_STENCIL_OP_KEEP,         // Keep current value on depth test pass
                .depthFailOp = VK_STENCIL_OP_KEEP,    // Keep current value on depth test fail
                .compareOp = VK_COMPARE_OP_NOT_EQUAL, // Only pass if stencil value (not) equals the reference
                .compareMask = 0xFF,                  // Comparison mask
                .writeMask = 0x00,                    // Disable writing to stencil (read-only)
                .reference = 1,                       // Reference value for comparison
            };
        }
        const VkPipelineDepthStencilStateCreateInfo ds {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .pNext = nullptr,
            .depthTestEnable = VK_TRUE,
            .depthWriteEnable = VK_TRUE,
            .depthCompareOp = VK_COMPARE_OP_LESS,
            .depthBoundsTestEnable = VK_FALSE,
            .stencilTestEnable = rp.enableVisibilityMask ? VK_TRUE : VK_FALSE,
            .front = stencilOpState,
            .back = stencilOpState,
            .minDepthBounds = 0.0f,
            .maxDepthBounds = 1.0f,
        };
        constexpr const VkPipelineMultisampleStateCreateInfo ms {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .pNext = nullptr,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        };
        const VkGraphicsPipelineCreateInfo pipeInfo {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .stageCount = (uint32_t)sp.shaderInfo.size(),
            .pStages = sp.shaderInfo.data(),
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pTessellationState = nullptr,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pDepthStencilState = &ds,
            .pColorBlendState = &cb,
            .pDynamicState = dynamicState.dynamicStateCount > 0 ? &dynamicState : nullptr,
            .layout = layout.layout,
            .renderPass = rp.pass,
            .subpass = 0,
        };
        CHECK_VKCMD(vkCreateGraphicsPipelines(m_vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipe));
    }

    void Clear() {
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (pipe != VK_NULL_HANDLE) {
                vkDestroyPipeline(m_vkDevice, pipe, nullptr);
            }
        }
        pipe = VK_NULL_HANDLE;
        m_vkDevice = VK_NULL_HANDLE;
        dynamicStateEnables.clear();
    }

private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
};

struct DepthBuffer {
    VkDeviceMemory depthMemory{VK_NULL_HANDLE};
    VkImage depthImage{VK_NULL_HANDLE};
    bool hasStencil{false};

    DepthBuffer() = default;

    ~DepthBuffer() {
        if (m_vkDevice != VK_NULL_HANDLE) {
            if (depthImage != VK_NULL_HANDLE) {
                vkDestroyImage(m_vkDevice, depthImage, nullptr);
            }
            if (depthMemory != VK_NULL_HANDLE) {
                vkFreeMemory(m_vkDevice, depthMemory, nullptr);
            }
        }
        depthImage = VK_NULL_HANDLE;
        depthMemory = VK_NULL_HANDLE;
        m_vkDevice = VK_NULL_HANDLE;
        m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    DepthBuffer(DepthBuffer&& other) noexcept : DepthBuffer() {
        using std::swap;

        swap(depthImage, other.depthImage);
        swap(depthMemory, other.depthMemory);
        swap(m_vkDevice, other.m_vkDevice);
        swap(m_vkLayout, other.m_vkLayout);
    }
    DepthBuffer& operator=(DepthBuffer&& other) noexcept {
        if (&other == this) {
            return *this;
        }
        // clean up self
        this->~DepthBuffer();
        using std::swap;

        swap(depthImage, other.depthImage);
        swap(depthMemory, other.depthMemory);
        swap(m_vkDevice, other.m_vkDevice);
        swap(m_vkLayout, other.m_vkLayout);
        return *this;
    }

    void Create(VkDevice device, MemoryAllocator* memAllocator, VkFormat depthFormat, bool stencilEnable,
                const XrSwapchainCreateInfo& swapchainCreateInfo) {
        m_vkDevice = device;
        hasStencil = stencilEnable;
        assert(swapchainCreateInfo.arraySize > 0);
        const VkExtent2D size = {swapchainCreateInfo.width, swapchainCreateInfo.height};
        // Create a D32 depthbuffer
        const VkImageCreateInfo imageInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = depthFormat,
            .extent {
                .width = size.width,
                .height = size.height,
                .depth = 1
             },
            .mipLevels = 1,
            .arrayLayers = swapchainCreateInfo.arraySize,
            .samples = (VkSampleCountFlagBits)swapchainCreateInfo.sampleCount,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        CHECK_VKCMD(vkCreateImage(device, &imageInfo, nullptr, &depthImage));

        VkMemoryRequirements memRequirements{};
        vkGetImageMemoryRequirements(device, depthImage, &memRequirements);
        memAllocator->Allocate(memRequirements, &depthMemory, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK_VKCMD(vkBindImageMemory(device, depthImage, depthMemory, 0));
    }

    void TransitionLayout(CmdBuffer& cmdBuffer, VkImageLayout newLayout) {
        if (newLayout == m_vkLayout)
            return;
        
        constexpr const VkImageAspectFlags DepthOnlyAspectMask{ VK_IMAGE_ASPECT_DEPTH_BIT };
        constexpr const VkImageAspectFlags DepthStencialAspectMask{ VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT };
        const VkImageAspectFlags aspectMask = hasStencil ? DepthStencialAspectMask : DepthOnlyAspectMask;

        const VkImageMemoryBarrier depthBarrier {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
            .oldLayout = m_vkLayout,
            .newLayout = newLayout,
            .image = depthImage,
            .subresourceRange { aspectMask, 0, 1, 0, 1},
        };
        vkCmdPipelineBarrier(cmdBuffer.buf, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &depthBarrier);

        m_vkLayout = newLayout;
    }

    DepthBuffer(const DepthBuffer&) = delete;
    DepthBuffer& operator=(const DepthBuffer&) = delete;

   private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
    VkImageLayout m_vkLayout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct SwapchainImageContext {
    SwapchainImageContext(XrStructureType _swapchainImageType) : swapchainImageType(_swapchainImageType) {}

    // A packed array of XrSwapchainImageVulkan2KHR's for xrEnumerateSwapchainImages
    std::vector<XrSwapchainImageVulkan2KHR> swapchainImages;
    std::vector<RenderTarget> renderTarget;
    VkExtent2D size{};
    DepthBuffer depthBuffer{};
    RenderPass rp{};
    Pipeline pipe{};
    XrStructureType swapchainImageType;
    std::uint32_t arraySize = 0;

    SwapchainImageContext() = default;

    std::vector<XrSwapchainImageBaseHeader*> Create
    (
        VkDevice device, MemoryAllocator* memAllocator, uint32_t capacity,
        const XrSwapchainCreateInfo& swapchainCreateInfo, const PipelineLayout& layout,
        const ShaderProgram& sp, const VertexBuffer<Geometry::Vertex>& vb,
        const bool enableVisibilityMask
    )
    {
        m_vkDevice = device;
        arraySize = swapchainCreateInfo.arraySize;
        assert(arraySize > 0);
        size = {swapchainCreateInfo.width, swapchainCreateInfo.height};

        const VkFormat colorFormat = static_cast<VkFormat>(swapchainCreateInfo.format);
        const VkFormat depthFormat = enableVisibilityMask ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
        // XXX handle swapchainCreateInfo.sampleCount
        
        depthBuffer.Create(m_vkDevice, memAllocator, depthFormat, enableVisibilityMask, swapchainCreateInfo);
        rp.Create(m_vkDevice, colorFormat, depthFormat, arraySize, enableVisibilityMask);
        pipe.Create(m_vkDevice, size, layout, rp, sp, &vb);

        swapchainImages.resize(capacity);
        renderTarget.resize(capacity);
        std::vector<XrSwapchainImageBaseHeader*> bases(capacity);
        for (uint32_t i = 0; i < capacity; ++i) {
            swapchainImages[i] = {
                .type = swapchainImageType,
                .next = nullptr,
                .image = VK_NULL_HANDLE
            };
            bases[i] = reinterpret_cast<XrSwapchainImageBaseHeader*>(&swapchainImages[i]);
        }

        return bases;
    }

    uint32_t ImageIndex(const XrSwapchainImageBaseHeader* swapchainImageHeader) const {
        const auto p = reinterpret_cast<const XrSwapchainImageVulkan2KHR*>(swapchainImageHeader);
        return (uint32_t)(p - &swapchainImages[0]);
    }

    inline void BindRenderTarget(const std::uint32_t index, VkRenderPassBeginInfo& renderPassBeginInfo) {
        if (renderTarget[index].fb == VK_NULL_HANDLE) {
            renderTarget[index].Create(m_vkDevice, swapchainImages[index].image, depthBuffer.depthImage, size, rp);
        }
        renderPassBeginInfo.renderPass = rp.pass;
        renderPassBeginInfo.framebuffer = renderTarget[index].fb;
        renderPassBeginInfo.renderArea.offset = {0, 0};
        renderPassBeginInfo.renderArea.extent = size;
    }

   private:
    VkDevice m_vkDevice{VK_NULL_HANDLE};
};

struct VulkanGraphicsPlugin : public IGraphicsPlugin {
    VulkanGraphicsPlugin(const std::shared_ptr<Options>& options, std::shared_ptr<IPlatformPlugin> /*unused*/) {
        m_graphicsBinding.type = GetGraphicsBindingType();
        if (options) {
            m_noServerFramerateLock = options->NoServerFramerateLock;
            m_noFrameSkip = options->NoFrameSkip;
            m_noMultiview = options->NoMultiviewRendering;
        }
    };

    std::vector<std::string> GetInstanceExtensions() const override { return { XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME }; }

    // Note: The output must not outlive the input - this modifies the input and returns a collection of views into that modified
    // input!
    std::vector<const char*> ParseExtensionString(char* names) {
        std::vector<const char*> list;
        while (*names != 0) {
            list.push_back(names);
            while (*(++names) != 0) {
                if (*names == ' ') {
                    *names++ = '\0';
                    break;
                }
            }
        }
        return list;
    }

    static std::vector<std::string> GetAvailableInstanceExts(const std::span<const char* const> enabledLayers = {}) {
        std::vector<std::string> results;

        const auto add_extensions = [&](const char* layerName) {
            uint32_t instanceExtensionCount = 0;
            if (vkEnumerateInstanceExtensionProperties(layerName, &instanceExtensionCount, nullptr) != VK_SUCCESS) {
                return;
            }
            std::vector<VkExtensionProperties> extensions{ instanceExtensionCount };
            if (XR_FAILED(vkEnumerateInstanceExtensionProperties(layerName, &instanceExtensionCount, extensions.data()))) {
                return;
            }
            for (const VkExtensionProperties& extension : extensions) {
                results.push_back(extension.extensionName);
            }
        };

        // add non-layer extensions (layerName==nullptr).
        add_extensions(nullptr);

        // add extensions of only the layers which will be enabled, extensions belonging to an
        // installed but not enabled layer are rejected by vkCreateInstance.
        for (const char* const layerName : enabledLayers) {
            add_extensions(layerName);
        }

        std::sort(results.begin(), results.end());
        return results;
    }

    static std::vector<std::string> GetAvailableDeviceExts(VkPhysicalDevice physicalDevice) {
        std::vector<std::string> results;
        if (physicalDevice == VK_NULL_HANDLE) {
            return results;
        }

        const auto add_extensions = [&](const char* layerName) {
            uint32_t instanceExtensionCount = 0;
            if (vkEnumerateDeviceExtensionProperties(physicalDevice, layerName, &instanceExtensionCount, nullptr) != VK_SUCCESS) {
                return;
            }
            std::vector<VkExtensionProperties> extensions{ instanceExtensionCount };
            if (XR_FAILED(vkEnumerateDeviceExtensionProperties(physicalDevice, layerName, &instanceExtensionCount, extensions.data()))) {
                return;
            }
            for (const VkExtensionProperties& extension : extensions) {
                results.push_back(extension.extensionName);
            }
            };

        // add non-layer extensions (layerName==nullptr).
        add_extensions(nullptr);

        // add layers extensions.
        {
            uint32_t layerCount = 0;
            if (vkEnumerateDeviceLayerProperties(physicalDevice, &layerCount, nullptr) != VK_SUCCESS) {
                goto lastStep;
            }
            std::vector<VkLayerProperties> availableLayers{ layerCount };
            if (vkEnumerateDeviceLayerProperties(physicalDevice, &layerCount, availableLayers.data()) != VK_SUCCESS) {
                goto lastStep;
            }
            for (const VkLayerProperties& layer : availableLayers) {
                add_extensions(layer.layerName);
            }
        }
    lastStep:
        std::sort(results.begin(), results.end());
        return results;
    }

    static const char* const GetValidationLayerName() {
        uint32_t layerCount = 0;
        vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
        std::vector<VkLayerProperties> availableLayers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

        static constexpr const std::array<const char*,2> validationLayerNames{
            "VK_LAYER_KHRONOS_validation",
            "VK_LAYER_LUNARG_standard_validation"
        };

        // Enable only one validation layer from the list above. Prefer KHRONOS.
        for (const auto& validationLayerName : validationLayerNames) {
            for (const auto& layerProperties : availableLayers) {
                if (0 == strcmp(validationLayerName, layerProperties.layerName)) {
                    return validationLayerName;
                }
            }
        }

        return nullptr;
    }

    void InitDeviceUUID()
    {
        CHECK(m_vkCtx.physicalDevice != VK_NULL_HANDLE)
#if 1
        const auto fpGetPhysicalDeviceProperties2 = m_vkCtx.GetInstanceProcAddr<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2");
        if (fpGetPhysicalDeviceProperties2 == NULL) {
            throw std::runtime_error(
                "Vulkan: Proc address for \"vkGetPhysicalDeviceProperties2KHR\" not "
                "found.\n");
        }
#else
        constexpr const PFN_vkGetPhysicalDeviceProperties2 fpGetPhysicalDeviceProperties2 =
            vkGetPhysicalDeviceProperties2;
#endif
        VkPhysicalDeviceIDProperties vkPhysicalDeviceIDProperties {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
            .pNext = nullptr
        };
        VkPhysicalDeviceProperties2 vkPhysicalDeviceProperties2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &vkPhysicalDeviceIDProperties
        };
        fpGetPhysicalDeviceProperties2(m_vkCtx.physicalDevice, &vkPhysicalDeviceProperties2);

        std::memcpy(m_vkDeviceUUID.data(), vkPhysicalDeviceIDProperties.deviceUUID, VK_UUID_SIZE);

        if (vkPhysicalDeviceIDProperties.deviceLUIDValid)
            std::memcpy(m_vkDeviceLUID.data(), vkPhysicalDeviceIDProperties.deviceLUID, sizeof(vkPhysicalDeviceIDProperties.deviceLUID));
    }

    void InitExtDebugUtils() {

        if (!m_vkCtx.IsInstanceExtEnabled(VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
            return;

        auto pVkCreateDebugUtilsMessengerEXT =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(m_vkCtx.instance, "vkCreateDebugUtilsMessengerEXT");
        if (pVkCreateDebugUtilsMessengerEXT == nullptr) {
            Log::Write(Log::Level::Warning, "Failed to load vkCreateDebugUtilsMessengerEXT");
			return;
		}

        m_vkDestroyDebugUtilsMessengerEXT =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(m_vkCtx.instance, "vkDestroyDebugUtilsMessengerEXT");
        if (m_vkDestroyDebugUtilsMessengerEXT == nullptr) {
            Log::Write(Log::Level::Warning, "Failed to load vkDestroyDebugUtilsMessengerEXT");
            return;
        }

        m_vkSetDebugUtilsObjectNameEXT =
            (PFN_vkSetDebugUtilsObjectNameEXT)vkGetInstanceProcAddr(m_vkCtx.instance, "vkSetDebugUtilsObjectNameEXT");
        if (m_vkSetDebugUtilsObjectNameEXT == nullptr) {
            Log::Write(Log::Level::Warning, "Failed to load vkSetDebugUtilsObjectNameEXT");
        }

        const VkDebugUtilsMessengerCreateInfoEXT createInfo = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .pNext = nullptr,
#ifdef XR_ENABLE_VULKAN_VALIDATION_LAYER
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
#else
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
#endif
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debugMessageThunk,
            .pUserData = this
        };
        if (pVkCreateDebugUtilsMessengerEXT(m_vkCtx.instance, &createInfo, nullptr, &m_vkDebugUtilsMessenger) != VK_SUCCESS) {
            Log::Write(Log::Level::Warning, "Failed to create vulkan debug messenger");
            m_vkDebugUtilsMessenger = VK_NULL_HANDLE;
            return;
        }
        Log::Write(Log::Level::Verbose, "Vulkan debug utils initialized");
    }

    static constexpr const char* const AVVulkanInstanceExts[] = {
#if !defined(XR_USE_PLATFORM_ANDROID) && !defined(XR_DISABLE_DECODER_THREAD)
        VK_EXT_LAYER_SETTINGS_EXTENSION_NAME,
        // VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,  only used for apple/macos support.
#else
        nullptr,
#endif
    };

    static constexpr const char* const AVVulkanDeviceExts[] = {
#if !defined(XR_USE_PLATFORM_ANDROID) && !defined(XR_DISABLE_DECODER_THREAD)
        // VK_EXT_subgroup_size_control
        // VK_KHR_driver_properties 
        /* Misc or required by other extensions */
//#if defined(VK_KHR_portability_subset)
//  only used for apple/macos support.
//        VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
//#endif
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
        VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
        VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
        VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_NV_OPTICAL_FLOW_EXTENSION_NAME,
        VK_EXT_SHADER_OBJECT_EXTENSION_NAME,
        VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME,
#ifdef VK_EXT_host_image_copy
        VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME,
#endif
        VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME,
#ifdef VK_EXT_shader_replicated_composites
        VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME,
#endif
#ifdef VK_EXT_shader_long_vector
        VK_EXT_SHADER_LONG_VECTOR_EXTENSION_NAME,
#endif
#ifdef VK_EXT_zero_initialize_device_memory
        VK_EXT_ZERO_INITIALIZE_DEVICE_MEMORY_EXTENSION_NAME,
#endif
#ifdef VK_KHR_shader_expect_assume
        VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME,
#endif
#ifdef VK_KHR_shader_maximal_reconvergence
        VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME,
#endif
#ifdef VK_KHR_maintenance9
        VK_KHR_MAINTENANCE_9_EXTENSION_NAME,
#endif
#ifdef VK_KHR_maintenance11
        VK_KHR_MAINTENANCE_11_EXTENSION_NAME,
#endif
#ifdef VK_KHR_unified_image_layouts
        VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME,
#endif
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
#ifdef VK_KHR_video_maintenance2
        VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME,
#endif

        /* Imports / exports */
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#if (defined(_WIN32) || defined(_WIN64))
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#endif

        /* Video encoding / decoding */
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        //VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        //VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        //VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        //VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
#else
        nullptr,
#endif
    };

#if defined(XR_USE_PLATFORM_ANDROID) && !defined(XR_DISABLE_DECODER_THREAD)
    #if defined(VK_API_VERSION_1_1) && (VK_VERSION_1_1 > 0)
        #define ALXR_MIN_VK_API_VERSION VK_API_VERSION_1_1
    #else
        #error "Vulkan versions below 1.1 are not supported!"
    #endif
#else // TODO: replace this with runtime checks for vulkan-decode usage (ffmpeg-vulkan requires min 1.3)
    #if defined(VK_API_VERSION_1_3) && (VK_VERSION_1_3 > 0)
        #define ALXR_MIN_VK_API_VERSION VK_API_VERSION_1_3
    #else
        #error "Vulkan versions below 1.3 are not supported, ffmpeg-vulkan requires a min 1.3"
    #endif
#endif

    static std::uint32_t MakeMinReqApiVersion(const XrGraphicsRequirementsVulkan2KHR& graphicsRequirements) {

        const std::uint32_t predefinedMajor = VK_VERSION_MAJOR(ALXR_MIN_VK_API_VERSION);
        const std::uint32_t predefinedMinor = VK_VERSION_MINOR(ALXR_MIN_VK_API_VERSION);
        const std::uint32_t predefinedPatch = VK_VERSION_PATCH(ALXR_MIN_VK_API_VERSION);

        const std::uint32_t runtimeMajor = XR_VERSION_MAJOR(graphicsRequirements.minApiVersionSupported);
        const std::uint32_t runtimeMinor = XR_VERSION_MINOR(graphicsRequirements.minApiVersionSupported);
        const std::uint32_t runtimePatch = XR_VERSION_PATCH(graphicsRequirements.minApiVersionSupported);

        std::uint32_t selectedMajor = predefinedMajor;
        std::uint32_t selectedMinor = predefinedMinor;
        std::uint32_t selectedPatch = predefinedPatch;

        if (runtimeMajor > selectedMajor) {
            selectedMajor = runtimeMajor;
            selectedMinor = runtimeMinor;
            selectedPatch = runtimePatch;
        } else if (runtimeMajor == selectedMajor) {
            if (runtimeMinor > selectedMinor) {
                selectedMinor = runtimeMinor;
                selectedPatch = runtimePatch;
            } else if (runtimeMinor == selectedMinor && runtimePatch > selectedPatch) {
                selectedPatch = runtimePatch;
            }
        }

#ifndef VK_MAKE_API_VERSION // very old versions of sdk headers don't have this defined...
#define VK_MAKE_API_VERSION(variant, major, minor, patch) \
    ((((uint32_t)(variant)) << 29U) | (((uint32_t)(major)) << 22U) | (((uint32_t)(minor)) << 12U) | ((uint32_t)(patch)))
#endif
        return VK_MAKE_API_VERSION(0, selectedMajor, selectedMinor, selectedPatch);
    }

    void InitializeDevice(XrInstance instance, XrSystemId systemId, const XrEnvironmentBlendMode newMode, const bool enableVisibilityMask) override {
        m_visibilityMaskEnabled = enableVisibilityMask;
        // Create the Vulkan device for the adapter associated with the system.
        // Extension function must be loaded by name
        XrGraphicsRequirementsVulkan2KHR graphicsRequirements{ .type=XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR, .next=nullptr };
        CHECK_XRCMD(GetVulkanGraphicsRequirements2KHR(instance, systemId, &graphicsRequirements));

        std::vector<const char*> layers;
#ifdef XR_ENABLE_VULKAN_VALIDATION_LAYER
        if (const char* const validationLayerName = GetValidationLayerName()) {
            layers.push_back(validationLayerName);
        }
        else {
            Log::Write(Log::Level::Warning, "No validation layers found in the system, skipping");
        }
#endif

        m_vkCtx.instanceExtensions = {
            VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        };

        const auto IsInstanceExtSupported = [availableInstanceExts = GetAvailableInstanceExts(layers)](const char* extName) {
            if (extName == nullptr) return false;
            return std::find(availableInstanceExts.begin(), availableInstanceExts.end(), extName) != availableInstanceExts.end();
        };
        for (const char* const extName : AVVulkanInstanceExts) {
            if (IsInstanceExtSupported(extName)) {
                m_vkCtx.instanceExtensions.push_back(extName);
            }
        }

        const bool isDebugUtilsSupported = IsInstanceExtSupported(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (isDebugUtilsSupported) {
            m_vkCtx.instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pNext = nullptr,
            .pApplicationName = "alxr-client",
            .applicationVersion = VK_MAKE_VERSION(1,0,0),
            .pEngineName = "alxr-engine",
            .engineVersion = VK_MAKE_VERSION(1,0,0),
            .apiVersion = MakeMinReqApiVersion(graphicsRequirements),
        };
        Log::Write(Log::Level::Info, Fmt("Using Vulkan version: %u.%u.%u",
            VK_VERSION_MAJOR(appInfo.apiVersion),
            VK_VERSION_MINOR(appInfo.apiVersion),
            VK_VERSION_PATCH(appInfo.apiVersion)
        ));

        const VkInstanceCreateInfo instInfo{
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pNext = nullptr,
            .pApplicationInfo = &appInfo,
            .enabledLayerCount = (uint32_t)layers.size(),
            .ppEnabledLayerNames = layers.empty() ? nullptr : layers.data(),
            .enabledExtensionCount = (uint32_t)m_vkCtx.instanceExtensions.size(),
            .ppEnabledExtensionNames = m_vkCtx.instanceExtensions.empty() ?
                nullptr : m_vkCtx.instanceExtensions.data(),
        };
        const XrVulkanInstanceCreateInfoKHR createInfo{
            .type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR,
            .next = nullptr,
            .systemId = systemId,
            .pfnGetInstanceProcAddr = &vkGetInstanceProcAddr,
            .vulkanCreateInfo = &instInfo,
            .vulkanAllocator = nullptr
        };
        VkResult err{};
        CHECK_XRCMD(CreateVulkanInstanceKHR(instance, &createInfo, &m_vkCtx.instance, &err));
        CHECK_VKCMD(err);

        if (isDebugUtilsSupported) {
            InitExtDebugUtils();
        }

        const XrVulkanGraphicsDeviceGetInfoKHR deviceGetInfo{
            .type = XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR,
            .next = nullptr,
            .systemId = systemId,
            .vulkanInstance = m_vkCtx.instance
        };
        CHECK_XRCMD(GetVulkanGraphicsDevice2KHR(instance, &deviceGetInfo, &m_vkCtx.physicalDevice));

        InitDeviceUUID();

        const auto IsDeviceExtSupported = [availableDeviceExts = GetAvailableDeviceExts(m_vkCtx.physicalDevice)](const char* extName) {
        if (extName == nullptr) return false;
            return std::find(availableDeviceExts.begin(), availableDeviceExts.end(), extName) != availableDeviceExts.end();
        };

        uint32_t queueFamilyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties2(m_vkCtx.physicalDevice, &queueFamilyCount, nullptr);
        std::vector<VkQueueFamilyVideoPropertiesKHR> queueFamilyVideoProps(queueFamilyCount, VkQueueFamilyVideoPropertiesKHR {
            .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR,
            .pNext = nullptr,
            .videoCodecOperations = VK_VIDEO_CODEC_OPERATION_NONE_KHR,
        });
        std::vector<VkQueueFamilyProperties2> queueFamilyProps(queueFamilyCount, {
            .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2,
            .pNext = nullptr,
        });
        if (IsDeviceExtSupported(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME)) {
            for (uint32_t idx = 0; idx < queueFamilyCount; ++idx) {
                queueFamilyProps[idx].pNext = &queueFamilyVideoProps[idx];
            }
        }
        vkGetPhysicalDeviceQueueFamilyProperties2(m_vkCtx.physicalDevice, &queueFamilyCount, queueFamilyProps.data());

        //
        // alxr needs a min of two (family-)queues:
        //    1x graphics
        //    1x transfer (only for certain types of codec interop)
        // 
        // Platforms where ffmpg is used, for vulkan support the bare min family-queue types required
        //    1x compute
        //    1x transfer
        //    1x video-decode (only when vk-video-decode is enabled) 
        // 
        // AV-vulkan support, device / decode ctx default creation tries to enable/utilize all available queues from
        // list of family-queues with queue counts, this list is filled based on "picking the least used qf with the fewest unneeded flags"
        // meaning this may not neccessarily mean all queues of all families are used and can overlap.
        // This is still probably overkill for what is really needed, only decode without any kind of video transformation.
        // since alxr will control the creation of AV-vulkan context, only enable as many compute and transfer capable queues (potentially 2x txr-queues)
        // as there are decode queues. If no decode queues (with the required VkVideoCodecOperationFlagBitsKHR) are available
        // then no extra queue shall be created since at this point it wont be used (this may change in the future if av_hwframe_transfer_data used
        // for API buffer interop instead of the current method of bespoke interop code)
        // 

        const auto getQueueFamilyProps = [&queueFamilyProps](const std::uint32_t queueFamilyIndex) -> const VkQueueFamilyProperties& {
            return queueFamilyProps[queueFamilyIndex].queueFamilyProperties;
        };
                
        std::vector<std::uint32_t> queueFamilyUsedCounts(queueFamilyProps.size(), std::uint32_t{0});

        struct FindFreeFamilyQueueIndex final {
            std::uint32_t queueFamilyIndex;
            std::uint32_t reservedQueueCount;
        };
        using FindFreeFamilyQueueIndexResult = std::optional<FindFreeFamilyQueueIndex>;

        const auto findFreeFamilyQueueIndex = [&](
            const VkQueueFlags queueCapMask,
            const std::uint32_t minQueueCount = 1,
            const VkVideoCodecOperationFlagsKHR videoOpMask = VK_VIDEO_CODEC_OPERATION_NONE_KHR
        ) -> FindFreeFamilyQueueIndexResult {

            if (videoOpMask != VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
                constexpr const VkQueueFlags VideoQueueMask = VK_QUEUE_VIDEO_DECODE_BIT_KHR |
                    VK_QUEUE_VIDEO_ENCODE_BIT_KHR |
                    VK_QUEUE_OPTICAL_FLOW_BIT_NV;
                if ((queueCapMask & VideoQueueMask) == 0) {
                    return std::nullopt;
                }
            }

            const bool wantsTransferCap = (queueCapMask & VK_QUEUE_TRANSFER_BIT) != 0u;

            const auto familyQueueHasRequiredCaps = [&](std::uint32_t queueFamilyIndex) {
                if (queueFamilyIndex >= queueFamilyProps.size()) return false;

                const auto& queueFamilyProperties = getQueueFamilyProps(queueFamilyIndex);
                if (queueFamilyProperties.queueCount == 0) return false;

                VkQueueFlags queueFlags = queueFamilyProperties.queueFlags;
                if (wantsTransferCap && (queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0u) {
                    queueFlags |= VK_QUEUE_TRANSFER_BIT;
                }

                if ((queueFamilyProperties.queueFlags & queueCapMask) == 0u)
                    return false;

                if (videoOpMask != VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
                    const auto& queueFamilyVideoProp = queueFamilyVideoProps[queueFamilyIndex];
                    if ((queueFamilyVideoProp.videoCodecOperations & videoOpMask) == 0u)
                        return false;
                }

                return true;
            };
            
            const std::uint32_t queueFamilyCount = (std::uint32_t)queueFamilyProps.size();  

            std::vector<std::uint32_t> matchingFamilyIndices;
            matchingFamilyIndices.reserve(queueFamilyCount);
            for (std::uint32_t queueFamilyIndex = 0; queueFamilyIndex < queueFamilyCount; ++queueFamilyIndex) {
                if (familyQueueHasRequiredCaps(queueFamilyIndex)) {
                    matchingFamilyIndices.push_back(queueFamilyIndex);
                }
            }

            std::sort(matchingFamilyIndices.begin(), matchingFamilyIndices.end(), [&](std::uint32_t qf1, std::uint32_t qf2) {
                const auto& queueFamilyPropLhs = getQueueFamilyProps(qf1);
                const auto& queueFamilyPropRhs = getQueueFamilyProps(qf2);
                const std::uint32_t capBitCountLhs = std::popcount(queueFamilyPropLhs.queueFlags);// + queueFamilyPropLhs.timestampValidBits;
                const std::uint32_t capBitCountRhs = std::popcount(queueFamilyPropRhs.queueFlags);// + queueFamilyPropRhs.timestampValidBits;
                return capBitCountLhs < capBitCountRhs;
            });

            std::int32_t largestQueueSizeFamilyIndex = -1;
            std::int32_t largestQueueSize = -1;
            for (const auto queueFamilyIndex : matchingFamilyIndices) {
                
                const auto& queueFamilyProperties = getQueueFamilyProps(queueFamilyIndex);
                assert(queueFamilyUsedCounts[queueFamilyIndex] <= queueFamilyProperties.queueCount);
                const auto availableQueues = static_cast<std::int32_t>(queueFamilyProperties.queueCount - queueFamilyUsedCounts[queueFamilyIndex]);
                // the family queue with the least cap bits has available queues >= minQueueCount just return
                if (static_cast<std::uint32_t>(availableQueues) >= minQueueCount) {
                    queueFamilyUsedCounts[queueFamilyIndex] += minQueueCount;
                    return FindFreeFamilyQueueIndex{queueFamilyIndex, minQueueCount};
                }
                // otherwise find the family queue with largest queue size nearest to minQueueCount
                if (availableQueues > largestQueueSize) {
                    largestQueueSize = availableQueues;
                    largestQueueSizeFamilyIndex = static_cast<std::int32_t>(queueFamilyIndex);
                }
            }

            if (largestQueueSizeFamilyIndex < 0 || largestQueueSize < 0)
                return std::nullopt;

            // this queue family has less than minQueueCount queues available, so all available queues will be used,
            // some will need to be re-used with locking (if used in different threads), in practice will
            // still have mutexes for every queue for simplification but some may actually have locks takens.
            queueFamilyUsedCounts[largestQueueSizeFamilyIndex] = getQueueFamilyProps(largestQueueSizeFamilyIndex).queueCount;

            return FindFreeFamilyQueueIndex{(std::uint32_t)largestQueueSizeFamilyIndex, (std::uint32_t)largestQueueSize};
        };

        const auto graphicsQueueFamilyOpt = findFreeFamilyQueueIndex(VK_QUEUE_GRAPHICS_BIT, 1);
        CHECK_MSG(graphicsQueueFamilyOpt.has_value() && graphicsQueueFamilyOpt->reservedQueueCount == 1,
            "No family queues found which supports grahpics commands! "
            "at least one family queue with one queue which supports graphics commands must be supported to run!");

        auto cpyTransferQueueFamilyOpt = findFreeFamilyQueueIndex(VK_QUEUE_GRAPHICS_BIT, 1);
        if (!cpyTransferQueueFamilyOpt.has_value()) {
            cpyTransferQueueFamilyOpt = FindFreeFamilyQueueIndex{graphicsQueueFamilyOpt->queueFamilyIndex, 0};
        }
        CHECK(cpyTransferQueueFamilyOpt.has_value());

        constexpr const VkVideoCodecOperationFlagsKHR VideoOpMask =
            VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;

        auto decodeFamilyQueueOpt = findFreeFamilyQueueIndex(
            VK_QUEUE_VIDEO_DECODE_BIT_KHR,
            std::numeric_limits<std::uint32_t>::max(),
            VideoOpMask
        );
        FindFreeFamilyQueueIndexResult computeFamilyQueueOpt, transferFamilyQueueOpt;
        if (decodeFamilyQueueOpt.has_value()) {

            const std::uint32_t decodeQueueCount = decodeFamilyQueueOpt->reservedQueueCount;
            //
            // Based on looking at results for top end consumer GPUs on vulkan.gpuinfo,
            // decode queue families are always dedicated queue families with no 
            //
            assert(decodeQueueCount > 0);

            computeFamilyQueueOpt = findFreeFamilyQueueIndex(VK_QUEUE_COMPUTE_BIT, decodeQueueCount);
            if (computeFamilyQueueOpt.has_value()) {
                transferFamilyQueueOpt = findFreeFamilyQueueIndex(VK_QUEUE_TRANSFER_BIT, decodeQueueCount);
                if (!transferFamilyQueueOpt.has_value()) {
                    transferFamilyQueueOpt = FindFreeFamilyQueueIndex{computeFamilyQueueOpt->queueFamilyIndex, 0};
                }
            }
            else {
                queueFamilyUsedCounts[decodeFamilyQueueOpt->queueFamilyIndex] -= decodeQueueCount;
                decodeFamilyQueueOpt.reset();
            }
        }

        using QueueProrityList = std::vector<float>;
        using QueueFamilyProrityMap = std::unordered_map<std::uint32_t, QueueProrityList>;
        QueueFamilyProrityMap queueFamilyQueuePriorities;

        for (std::uint32_t queueFamilyIndex = 0; queueFamilyIndex < (std::uint32_t)queueFamilyUsedCounts.size(); ++queueFamilyIndex) {
            const auto queueCount = queueFamilyUsedCounts[queueFamilyIndex];
            if (queueCount == 0) continue;
            auto& queuePriorities = queueFamilyQueuePriorities[queueFamilyIndex];
            queuePriorities.resize(queueCount, 1.0f);
        }

        using VkDeviceQueueCreateInfoList = std::vector< VkDeviceQueueCreateInfo>;
        VkDeviceQueueCreateInfoList queueInfoList;
        queueInfoList.reserve(queueFamilyQueuePriorities.size());
        for (const auto& [queueFamilyIndex, queuePriorities] : queueFamilyQueuePriorities) {
            const VkDeviceQueueCreateInfo queueCreateInfo = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .queueFamilyIndex = queueFamilyIndex,
                .queueCount = (uint32_t)queuePriorities.size(),
                .pQueuePriorities = queuePriorities.data(),
            };
            queueInfoList.push_back(queueCreateInfo);
        }

        m_vkCtx.deviceExtensions = {
#ifdef XR_USE_PLATFORM_ANDROID
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
#else
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
#ifdef _WIN64
            VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#else
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
#endif
            VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
            VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
#endif
            VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME
        };

        std::vector<const char*> optionalDeviceExtensions = {
            VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
            VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME, // used by MetaXR simulator.
        };
        if (!m_noMultiview) {
            optionalDeviceExtensions.push_back(VK_KHR_MULTIVIEW_EXTENSION_NAME);
        }
        for (const char* const extName : optionalDeviceExtensions) {
            if (IsDeviceExtSupported(extName))
                m_vkCtx.deviceExtensions.push_back(extName);
        }
        for (const char* const extName : AVVulkanDeviceExts) {
            if (IsDeviceExtSupported(extName))
                m_vkCtx.deviceExtensions.push_back(extName);
        }

        ALXR::Vk::DeviceProperties deviceProperties = {};
        m_vkCtx.GetDeviceProperties(deviceProperties);
        {
            ALXR::Vk::DeviceFeatures supportedFeatures = {};
            m_vkCtx.GetSupportedDeviceFeatures(supportedFeatures);

            const auto& multiviewFeature = supportedFeatures.multiview;
            const auto& multiviewProps = deviceProperties.multiview;

            Log::Write(Log::Level::Verbose, Fmt(
                "VulkanGraphicsPlugin: Multiview features:\n"
                "\tmultiview: %s\n"
                "\tmultiviewGeometryShader: %s\n"
                "\tmultiviewTessellationShader: %s",
                multiviewFeature.multiview ? "true" : "false",
                multiviewFeature.multiviewGeometryShader ? "true" : "false",
                multiviewFeature.multiviewTessellationShader ? "true" : "false"));
            Log::Write(Log::Level::Verbose, Fmt(
                "VulkanGraphicsPlugin: Multiview properties:\n"
                "\tmaxMultiviewViewCount: %d\n"
                "\tmaxMultiviewInstanceIndex: %d",
                multiviewProps.maxMultiviewViewCount,
                multiviewProps.maxMultiviewInstanceIndex));
        }

        ALXR::Vk::DeviceFeatures requiredFeatures = {};
        CHECK_MSG(m_vkCtx.GetRequiredDeviceFeatures(requiredFeatures), "Missing required Vulkan features!");

        const auto& multiviewFeature = requiredFeatures.multiview;
        const auto& multiviewProps = deviceProperties.multiview;
        if (!m_noMultiview && multiviewFeature.multiview && multiviewProps.maxMultiviewViewCount > 1) {
            m_isMultiViewSupported = true;
        }

        const VkDeviceCreateInfo deviceInfo{
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = &requiredFeatures.features2,
            .queueCreateInfoCount = (uint32_t)queueInfoList.size(),
            .pQueueCreateInfos = queueInfoList.data(),
            .enabledLayerCount = 0,
            .ppEnabledLayerNames = nullptr,
            .enabledExtensionCount = (uint32_t)m_vkCtx.deviceExtensions.size(),
            .ppEnabledExtensionNames = m_vkCtx.deviceExtensions.empty() ?
                nullptr : m_vkCtx.deviceExtensions.data(),
            .pEnabledFeatures = nullptr
        };
        const XrVulkanDeviceCreateInfoKHR deviceCreateInfo {
            .type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR,
            .next = nullptr,
            .systemId = systemId,
            .pfnGetInstanceProcAddr = &vkGetInstanceProcAddr,
            .vulkanPhysicalDevice = m_vkCtx.physicalDevice,
            .vulkanCreateInfo = &deviceInfo,            
            .vulkanAllocator = nullptr,
        };
        CHECK_XRCMD(CreateVulkanDeviceKHR(instance, &deviceCreateInfo, &m_vkCtx.device, &err));
        CHECK_VKCMD(err);
        
        m_vkCtx.InitExtFunctions();

        CHECK(graphicsQueueFamilyOpt.has_value() && queueFamilyUsedCounts[graphicsQueueFamilyOpt->queueFamilyIndex] > 0);
        CHECK(cpyTransferQueueFamilyOpt.has_value() && queueFamilyUsedCounts[cpyTransferQueueFamilyOpt->queueFamilyIndex] > 0);

        for (std::uint32_t queueFamilyIndex = 0; queueFamilyIndex < queueFamilyUsedCounts.size(); ++queueFamilyIndex) {
            const auto queueCount = queueFamilyUsedCounts[queueFamilyIndex];
            if (queueCount == 0) continue;
            for (std::uint32_t queueIndex = 0; queueIndex < queueCount; ++queueIndex) {
                [[maybe_unused]] const auto& newQueueMutex = m_queueFamilyMutexMap[{ queueFamilyIndex, queueIndex }];
            }
        }
        
        const auto popQueueIndex = [&](const FindFreeFamilyQueueIndexResult& queueFamilyOpt) {
            CHECK(queueFamilyOpt.has_value());
            auto& queueFamilyUsedCount = queueFamilyUsedCounts[queueFamilyOpt->queueFamilyIndex];
            CHECK(queueFamilyUsedCount > 0);
            const std::uint32_t queueIndex = queueFamilyUsedCount - 1;
            const bool reuseLastQueue =
                queueFamilyOpt->reservedQueueCount == 0 || queueFamilyUsedCount < 2;
            if (!reuseLastQueue) {
                --queueFamilyUsedCount;
            }
            CHECK(queueFamilyUsedCount > 0);
            return queueIndex;
        };

        m_cpyTransferQueue = {
            .queueIndex = {
                .queueFamilyIndex = cpyTransferQueueFamilyOpt->queueFamilyIndex,
                .queueIndex = popQueueIndex(cpyTransferQueueFamilyOpt),
            },
        };      
        vkGetDeviceQueue(m_vkCtx.device,
            m_cpyTransferQueue.FamilyIndex(), m_cpyTransferQueue.Index(),
            &m_cpyTransferQueue.queue
        );
        CHECK(m_cpyTransferQueue.IsValid());

        m_graphicsQueue = {
            .queueIndex = {
                .queueFamilyIndex = graphicsQueueFamilyOpt->queueFamilyIndex,
                .queueIndex = popQueueIndex(graphicsQueueFamilyOpt),
            },
        };
        vkGetDeviceQueue(m_vkCtx.device,
            m_graphicsQueue.FamilyIndex(), m_graphicsQueue.Index(),
            &m_graphicsQueue.queue
        );
        CHECK(m_graphicsQueue.IsValid());

        if (decodeFamilyQueueOpt.has_value()) {
            assert(computeFamilyQueueOpt.has_value());
            assert(transferFamilyQueueOpt.has_value());

            m_vkCtx.avQueueFamilies.queueFamilyIndex = {
                .graphics = graphicsQueueFamilyOpt->queueFamilyIndex,
                .decode = decodeFamilyQueueOpt->queueFamilyIndex,
                .compute = computeFamilyQueueOpt->queueFamilyIndex,
                .transfer = transferFamilyQueueOpt->queueFamilyIndex,
            };
            assert(m_vkCtx.avQueueFamilies.queueFamilies.empty());
            //for (std::uint32_t queueFamilyIdx = 0; queueFamilyIdx < queueFamilyUsedCounts.size(); ++queueFamilyIdx) {
            for (const auto queueFamilyIdx : {
                    decodeFamilyQueueOpt->queueFamilyIndex,
                    computeFamilyQueueOpt->queueFamilyIndex,
                    transferFamilyQueueOpt->queueFamilyIndex,
                    graphicsQueueFamilyOpt->queueFamilyIndex,
                }) {
                if (queueFamilyIdx >= queueFamilyUsedCounts.size())
                    continue;
                const std::uint32_t enabledCount = queueFamilyUsedCounts[queueFamilyIdx];
                if (enabledCount == 0)
                    continue;
                const auto& queueFamilyProps = getQueueFamilyProps(queueFamilyIdx);
                const auto& queueFamilyVideoCaps = queueFamilyVideoProps[queueFamilyIdx];
                m_vkCtx.avQueueFamilies.queueFamilies.push_back({
                    .familyIndex = queueFamilyIdx,
                    .queueCount = enabledCount,
                    .queueFlags = queueFamilyProps.queueFlags,
                    .videoCodecOperations = queueFamilyVideoCaps.videoCodecOperations,
                });
            }
        }

        m_memAllocator.Init(m_vkCtx);

        InitializeResources();

        m_graphicsBinding.instance = m_vkCtx.instance;
        m_graphicsBinding.physicalDevice = m_vkCtx.physicalDevice;
        m_graphicsBinding.device = m_vkCtx.device;
        m_graphicsBinding.queueFamilyIndex = m_graphicsQueue.FamilyIndex();
        m_graphicsBinding.queueIndex = m_graphicsQueue.Index();

        SetEnvironmentBlendMode(newMode);
    }

#ifdef USE_ONLINE_VULKAN_SHADERC
    // Compile a shader to a SPIR-V binary.
    std::vector<uint32_t> CompileGlslShader(const std::string& name, shaderc_shader_kind kind, const std::string& source) {
        shaderc::Compiler compiler;
        shaderc::CompileOptions options;

        options.SetOptimizationLevel(shaderc_optimization_level_size);

        shaderc::SpvCompilationResult module = compiler.CompileGlslToSpv(source, kind, name.c_str(), options);

        if (module.GetCompilationStatus() != shaderc_compilation_status_success) {
            Log::Write(Log::Level::Error, Fmt("Shader %s compilation failed: %s", name.c_str(), module.GetErrorMessage().c_str()));
            return std::vector<uint32_t>();
        }

        return { module.cbegin(), module.cend() };
    }
#endif

    void InitializeD3D11VA()
    {
#if defined(XR_USE_GRAPHICS_API_D3D11)
        using namespace Microsoft::WRL;
        using namespace DirectX;
        const LUID adapterLUID = *reinterpret_cast<const LUID*>(m_vkDeviceLUID.data());
        const ComPtr<IDXGIAdapter1> adapter = ALXR::GetAdapter(adapterLUID);
        if (adapter == nullptr) {
            Log::Write(Log::Level::Warning, "Failed to find suitable adaptor, client will fallback to an unknown device type.");
        }
        using FeatureLvlList = std::vector<D3D_FEATURE_LEVEL>;
        const FeatureLvlList featureLevels =
        {
            D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if !defined(NDEBUG)
        creationFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
        // Create the Direct3D 11 API device object and a corresponding context.
        D3D_DRIVER_TYPE driverType = ((adapter == nullptr) ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_UNKNOWN);
        Log::Write(Log::Level::Verbose, Fmt("Selected driver type: %d", static_cast<int>(driverType)));

    TryAgain:
        const HRESULT hr = D3D11CreateDevice
        (
            adapter.Get(), driverType, 0, creationFlags,
            featureLevels.data(), (UINT)featureLevels.size(),
            D3D11_SDK_VERSION, m_d3d11vaDevice.ReleaseAndGetAddressOf(),
            nullptr, nullptr//m_d3d11vaDeviceCtx.ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            // If initialization failed, it may be because device debugging isn't supported, so retry without that.
            if ((creationFlags & D3D11_CREATE_DEVICE_DEBUG) && (hr == DXGI_ERROR_SDK_COMPONENT_MISSING)) {
                creationFlags &= ~D3D11_CREATE_DEVICE_DEBUG;
                goto TryAgain;
            }

            // If the initialization still fails, fall back to the WARP device.
            // For more information on WARP, see: http://go.microsoft.com/fwlink/?LinkId=286690
            if (driverType != D3D_DRIVER_TYPE_WARP) {
                driverType = D3D_DRIVER_TYPE_WARP;
                goto TryAgain;
            }
        }

        CHECK(m_d3d11vaDevice != nullptr);
        ID3D10Multithread* pMultithread = nullptr;
        if (SUCCEEDED(m_d3d11vaDevice->QueryInterface(__uuidof(ID3D10Multithread), (void**)&pMultithread))
            && pMultithread != nullptr) {
            pMultithread->SetMultithreadProtected(TRUE);
            pMultithread->Release();
        }
#endif
    }

#if defined(XR_USE_GRAPHICS_API_D3D11)
    virtual const void* GetD3D11AVDevice() const { return m_d3d11vaDevice.Get(); }
    virtual void* GetD3D11AVDevice() { return m_d3d11vaDevice.Get(); }

    virtual const void* GetD3D11VADeviceContext() const { return nullptr; }// return m_d3d11vaDeviceCtx.Get(); }
    virtual void* GetD3D11VADeviceContext() { return nullptr; }//return m_d3d11vaDeviceCtx.Get(); }
#endif

    enum /*class*/ VideoFragShaderType : std::size_t {
        Normal,
        FoveatedDecode,
        TypeCount
    };

    void InitializeVideoResources() 
    {
        InitializeD3D11VA();
#ifndef XR_USE_PLATFORM_ANDROID
        m_texRendereComplete.Create(m_vkCtx.device, true);
        m_texCopy.Create(m_vkCtx.device, true);
#endif
#ifdef XR_ENABLE_CUDA_INTEROP
        InitCuda();
#endif

        using CodeBufferList = std::array<CodeBuffer, size_t(PassthroughMode::TypeCount)>;
        using CodeBufferMap  = std::array<CodeBufferList, VideoFragShaderType::TypeCount>;

        CodeBuffer vertexShader;
        CodeBufferMap fragShaders;
        if (IsMultiViewEnabled()) {
            vertexShader =
                SPV_PREFIX
                    #include "shaders/multiview/videoStream_vert.spv"
                SPV_SUFFIX;
            fragShaders[VideoFragShaderType::Normal] = {{
                SPV_PREFIX
                    #include "shaders/multiview/videoStream_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/multiview/passthroughBlend_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/multiview/passthroughMask_frag.spv"
                SPV_SUFFIX
            } };
            fragShaders[VideoFragShaderType::FoveatedDecode] = {{
                SPV_PREFIX
                    #include "shaders/multiview/fovDecode/videoStream_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/multiview/fovDecode/passthroughBlend_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/multiview/fovDecode/passthroughMask_frag.spv"
                SPV_SUFFIX
            }};
        }
        else {
            vertexShader =
                SPV_PREFIX
                    #include "shaders/videoStream_vert.spv"
                SPV_SUFFIX;
            fragShaders[VideoFragShaderType::Normal] = {{
                SPV_PREFIX
                    #include "shaders/videoStream_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/passthroughBlend_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/passthroughMask_frag.spv"
                SPV_SUFFIX
            }};
            fragShaders[VideoFragShaderType::FoveatedDecode] = { {
                SPV_PREFIX
                    #include "shaders/fovDecode/videoStream_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/fovDecode/passthroughBlend_frag.spv"
                SPV_SUFFIX,
                SPV_PREFIX
                    #include "shaders/fovDecode/passthroughMask_frag.spv"
                SPV_SUFFIX
            }};
        }

        for (const auto shaderType : { VideoFragShaderType::Normal,
                                       VideoFragShaderType::FoveatedDecode }) {
            
            const auto& fragList = fragShaders[shaderType];
            auto& vsList = m_videoShaders[shaderType];
            assert(fragList.size() == vsList.size());

            for (std::size_t index = 0; index < fragList.size(); ++index) {
                const auto& fragShader = fragList[index];
                CHECK(fragShader.size() > 0);
                auto& vidShader = vsList[index];
                vidShader.Init(m_vkCtx.device);
                vidShader.LoadVertexShader(vertexShader);
                vidShader.LoadFragmentShader(fragShader);
            }
        }

        if (!m_videoCpyCmdBuffer.Init(m_vkCtx.device, m_cpyTransferQueue.FamilyIndex())) THROW("Failed to create command buffer");
    }

    using CodeBuffer = ShaderProgram::CodeBuffer;

    void InitializeResources() {

        CodeBuffer vertexSPIRV, fragmentSPIRV;
        if (IsMultiViewEnabled()) {
            vertexSPIRV =
                SPV_PREFIX
                    #include "shaders/multiview/lobby_vert.spv"
                SPV_SUFFIX;            
            fragmentSPIRV =
                SPV_PREFIX
                    #include "shaders/multiview/lobby_frag.spv"
                SPV_SUFFIX;
        }
        else {
            vertexSPIRV =
                SPV_PREFIX
                    #include "shaders/lobby_vert.spv"
                SPV_SUFFIX;            
            fragmentSPIRV =
                SPV_PREFIX
                    #include "shaders/lobby_frag.spv"
                SPV_SUFFIX;
        }

        if (vertexSPIRV.empty()) THROW("Failed to compile vertex shader");
        if (fragmentSPIRV.empty()) THROW("Failed to compile fragment shader");

        m_shaderProgram.Init(m_vkCtx.device);
        m_shaderProgram.LoadVertexShader(vertexSPIRV);
        m_shaderProgram.LoadFragmentShader(fragmentSPIRV);

        if (!m_cmdBuffer.Init(m_vkCtx.device, m_graphicsQueue.FamilyIndex())) THROW("Failed to create command buffer");

        m_pipelineLayout.Create(m_vkCtx, m_isMultiViewSupported);

        static_assert(sizeof(Geometry::Vertex) == 24, "Unexpected Vertex size");
        m_drawBuffer.Init(m_vkCtx.device, &m_memAllocator,
            { {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Geometry::Vertex, Position)},
             {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Geometry::Vertex, Color)} });
        uint32_t numCubeIdicies = sizeof(Geometry::c_cubeIndices) / sizeof(Geometry::c_cubeIndices[0]);
        uint32_t numCubeVerticies = sizeof(Geometry::c_cubeVertices) / sizeof(Geometry::c_cubeVertices[0]);
        m_drawBuffer.Create(numCubeIdicies, numCubeVerticies);
        m_drawBuffer.UpdateIndices(Geometry::c_cubeIndices, numCubeIdicies, 0);
        m_drawBuffer.UpdateVertices(Geometry::c_cubeVertices, numCubeVerticies, 0);

        InitializeVideoResources();
    }

    int64_t SelectColorSwapchainFormat(const std::vector<int64_t>& runtimeFormats) const override {
        // List of supported color swapchain formats.
        constexpr const int64_t SupportedColorSwapchainFormats[] = {
            VK_FORMAT_B8G8R8A8_SRGB , VK_FORMAT_R8G8B8A8_SRGB,
            VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM
        };
        for (const auto acceptedFormat : SupportedColorSwapchainFormats) {
            const auto swapchainFormatIt = std::find(runtimeFormats.begin(), runtimeFormats.end(), acceptedFormat);
            if (swapchainFormatIt != runtimeFormats.end()) {
                assert(acceptedFormat == *swapchainFormatIt);
                return acceptedFormat;
            }
        }
        return 0;
    }

    const XrBaseInStructure* GetGraphicsBinding() const override {
        return reinterpret_cast<const XrBaseInStructure*>(&m_graphicsBinding);
    }

    std::vector<XrSwapchainImageBaseHeader*> AllocateSwapchainImageStructs(
        uint32_t capacity, const XrSwapchainCreateInfo& swapchainCreateInfo) override {
        // Allocate and initialize the buffer of image structs (must be sequential in memory for xrEnumerateSwapchainImages).
        // Return back an array of pointers to each swapchain image struct so the consumer doesn't need to know the type/size.
        // Keep the buffer alive by adding it into the list of buffers.
        m_swapchainImageContexts.emplace_back(GetSwapchainImageType());
        SwapchainImageContext& swapchainImageContext = m_swapchainImageContexts.back();

        std::vector<XrSwapchainImageBaseHeader*> bases = swapchainImageContext.Create(
            m_vkCtx.device, &m_memAllocator, capacity, swapchainCreateInfo,
            m_pipelineLayout, m_shaderProgram, m_drawBuffer, m_visibilityMaskEnabled
        );

        // Map every swapchainImage base pointer to this context
        for (auto& base : bases) {
            m_swapchainImageContextMap[base] = &swapchainImageContext;
        }

        return bases;
    }

    virtual void ClearSwapchainImageStructs() override
    {
        if (m_graphicsQueue.IsValid()) {
            std::scoped_lock lock { QueueMutex(m_graphicsQueue) };
            vkQueueWaitIdle(m_graphicsQueue.queue);
        }
        m_swapchainImageContextMap.clear();
        m_swapchainImageContexts.clear();
        if (m_visibilityMask.pipe != VK_NULL_HANDLE) {
            vkDestroyPipeline(m_vkCtx.device, m_visibilityMask.pipe, nullptr);
            m_visibilityMask.pipe = VK_NULL_HANDLE;
        }
    }

    static inline Eigen::Matrix4f MakeViewProjMatrix(const XrCompositionLayerProjectionView& layerView) {
        
        const Eigen::Matrix4f proj = ALXR::CreateProjectionFov(ALXR::GraphicsAPI::Vulkan, layerView.fov, 0.05f, 100.0f);
        const Eigen::Matrix4f view = ALXR::ToMatrix4f(layerView.pose).inverse();
        return proj * view;
    }

    inline SwapchainImageContext& GetSwapchainImageContext(
        const XrSwapchainImageBaseHeader* swapchainImage,
        std::uint32_t& imageIndex
    ) {
        assert(swapchainImage != nullptr);
        assert(m_swapchainImageContextMap.find(swapchainImage) != m_swapchainImageContextMap.end());
        auto swapchainContextPtr = m_swapchainImageContextMap[swapchainImage];
        assert(swapchainContextPtr != nullptr);
        imageIndex = swapchainContextPtr->ImageIndex(swapchainImage);
        return *swapchainContextPtr;
    }

    inline void RenderBegin() {
        if (m_cmdBufferWaitNextFrame) {
            m_cmdBuffer.Wait();
        }
        m_cmdBuffer.Reset();
#if 1 //def XR_USE_PLATFORM_ANDROID
        m_videoTextures[VidTextureIndex::DeferredDelete].Clear();
#endif
        m_cmdBuffer.Begin();
    }

    inline void RenderEnd(VkSubmitInfo& submitInfo) {
        m_cmdBuffer.End();
        {
            std::scoped_lock lock{ QueueMutex(m_graphicsQueue) };
            m_cmdBuffer.Exec(m_graphicsQueue.queue, submitInfo);
        }
        if (!m_cmdBufferWaitNextFrame) {
            m_cmdBuffer.Wait();
        }
    }

    inline void RenderEnd() {
        VkSubmitInfo submitInfo = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = nullptr,
        };
        RenderEnd(submitInfo);
    }

    template < typename RenderFunc >
    inline void RenderViewImpl(RenderFunc&& renderFun) {
        RenderBegin();
        renderFun();
        RenderEnd();
    }

    using ClearValueT = std::array<const VkClearValue, 2>;
    using OpaqueClear = ClearValueT;
    using AdditiveClear = ClearValueT;
    using AlphaBlendClear = ClearValueT;
    using CColorType = std::array<const float, 3>;
    constexpr static const CColorType DarkGraySlate{ 0.184313729f, 0.309803933f, 0.309803933f };
    constexpr static const CColorType CClear { 0.0f, 0.0f, 0.0f };

    constexpr static const VkClearValue ClearDepthStencilValue{
        .depthStencil {
            .depth = 1.0f,
            .stencil = 0
        }
    };
    constexpr static const std::array<const ClearValueT, 3> ConstClearValues{
        OpaqueClear {
            VkClearValue {.color {.float32 = { DarkGraySlate[0], DarkGraySlate[1], DarkGraySlate[2], 0.f}}},
            ClearDepthStencilValue
        },
        AdditiveClear {
            VkClearValue {.color {.float32 = { CClear[0], CClear[1], CClear[2], 0.0f}}},
            ClearDepthStencilValue
        },
        AlphaBlendClear {
            // set the alpha channel to zero to show passthrough and render elements on top.
            VkClearValue {.color {.float32 = { CClear[0], CClear[1], CClear[2], 0.0f }}},
            ClearDepthStencilValue
        },
    };
    static_assert(ConstClearValues.size() >= 3);

    constexpr static const std::array<const ClearValueT, 3> VideoClearValues{
        OpaqueClear {
            //
            // Typically the alpha channel is ignored for XR_ENVIRONMENT_BLEND_MODE_OPAQUE but
            // for runtimes which only support passthrough via explicit extensions such as XR_FB_passthrough & XR_HTC_passthrough
            // and only have the an Opaque blend, the alpha channel is relevent/used in this case.
            // 
            VkClearValue {.color {.float32 = { CClear[0], CClear[1], CClear[2], 0.f }}},
            ClearDepthStencilValue
        },
        AdditiveClear {
            VkClearValue {.color {.float32 = { CClear[0], CClear[1], CClear[2], 0.0f }}},
            ClearDepthStencilValue
        },
        AlphaBlendClear {
            //
            // set the alpha channel to zero to show passthrough, if a video frame isn't rendered for whatever reason
            // only the passthrough feed will show rather than jarring random black-opaque frames popping in
            //
            VkClearValue {.color {.float32 = { CClear[0], CClear[1], CClear[2], 0.0f }}},
            ClearDepthStencilValue
        },
    };
    static_assert(VideoClearValues.size() >= 3);

    inline std::size_t ClearValueIndex(const PassthroughMode /*ptMode*/) const {       
        return m_clearColorIndex;
    }

    struct DepthStencilView final {
        VkExtent2D size{};
        VkImageView imageView{ VK_NULL_HANDLE };
        VkFramebuffer frameBuffer{ VK_NULL_HANDLE };
        bool IsValid() const { return imageView != VK_NULL_HANDLE && frameBuffer != VK_NULL_HANDLE; }
    };
    using DepthStencilViewList = std::array<DepthStencilView, 2>;
    DepthStencilViewList CreateDepthStencilViewsFromImageArray(
        std::span<const XrSwapchainImageBaseHeader* const> swapchainImages,
        VkRenderPass renderPass
    ) {
        assert(swapchainImages.size() > 0 && swapchainImages.size() < 3);
        const bool isMultiView = swapchainImages.size() == 1;

        DepthStencilViewList depthStencilViews = {};
        for (std::size_t viewIdx = 0; viewIdx < depthStencilViews.size(); ++viewIdx) {

            auto swapchainImage = swapchainImages[isMultiView ? 0 : viewIdx];
            std::uint32_t imageIndex{ 0 };
            auto& swapchainContext = GetSwapchainImageContext(swapchainImage, imageIndex);
            assert(swapchainContext.depthBuffer.depthImage != VK_NULL_HANDLE);

            const VkImageViewCreateInfo depthViewInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = swapchainContext.depthBuffer.depthImage,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                .components {
                    .r = VK_COMPONENT_SWIZZLE_R,
                    .g = VK_COMPONENT_SWIZZLE_G,
                    .b = VK_COMPONENT_SWIZZLE_B,
                    .a = VK_COMPONENT_SWIZZLE_A
                },
                .subresourceRange {
                    .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = isMultiView ? (std::uint32_t)viewIdx : 0,
                    .layerCount = 1
                }
            };
            DepthStencilView depthStencilView = {};
            if (vkCreateImageView(m_vkCtx.device, &depthViewInfo, nullptr, &depthStencilView.imageView) != VK_SUCCESS) {
                Log::Write(Log::Level::Error, "Failed to create depth-stencil view");
                return {};
            }
            const VkFramebufferCreateInfo fbInfo = {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .pNext = nullptr,
                .renderPass = renderPass,
                .attachmentCount = 1,
                .pAttachments = &depthStencilView.imageView,
                .width = swapchainContext.size.width,
                .height = swapchainContext.size.height,
                .layers = 1
            };
            if (vkCreateFramebuffer(m_vkCtx.device, &fbInfo, nullptr, &depthStencilView.frameBuffer) != VK_SUCCESS) {
                Log::Write(Log::Level::Error, "Failed to create framebufferfrom depth-stencil view");
                return {};
            }
            depthStencilView.size = swapchainContext.size;
            depthStencilViews[viewIdx] = depthStencilView;
        }
        return depthStencilViews;
    }

    inline bool RenderVisibilityMaskPass(
        std::span<const XrSwapchainImageBaseHeader* const> swapchainImages,
        const std::array<XrCompositionLayerProjectionView,2>& layerViews
    ) {
        if (!m_visibilityMask.isDirty)
            return true;

        assert(m_visibilityMaskEnabled);
        assert(swapchainImages.size() > 0 && swapchainImages.size() < 3);
        assert(layerViews.size() > 0);

        const bool isMultiView = swapchainImages.size() == 1;
        assert(isMultiView == m_isMultiViewSupported);

        auto depthStencialViews = CreateDepthStencilViewsFromImageArray(
            swapchainImages,
            m_visibilityMask.pass
        );
        if (!depthStencialViews[0].IsValid() ||
            !depthStencialViews[1].IsValid()) {
            return false;
        }
        RenderViewImpl([&, this]() {
            for (std::size_t viewIdx = 0; viewIdx < depthStencialViews.size(); ++viewIdx)
            {
                auto& depthStencialView = depthStencialViews[viewIdx];
                VkRenderPassBeginInfo renderPassBeginInfo = {
                    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                    .pNext = nullptr,
                    .renderPass = m_visibilityMask.pass,
                    .framebuffer = depthStencialView.frameBuffer,
                    .renderArea = {
                        .offset = {0, 0},
                        .extent = depthStencialView.size,
                    },
                    .clearValueCount = 1,
                    .pClearValues = &ClearDepthStencilValue,
                };
                renderPassBeginInfo.renderPass = m_visibilityMask.pass;

                vkCmdBeginRenderPass(m_cmdBuffer.buf, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdBindPipeline(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_visibilityMask.pipe);

                // Bind index and vertex buffers
                const auto& vb = m_visibilityMask.vertexBuffer[viewIdx];
                vkCmdBindIndexBuffer(m_cmdBuffer.buf, vb.idxBuf, 0, VK_INDEX_TYPE_UINT16);
                constexpr const VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(m_cmdBuffer.buf, 0, 1, &vb.vtxBuf, &offset);

                const auto& pipeLayout = m_visibilityMask.pipeLayout;
                alignas(16) const auto mvp = ALXR::CreateProjectionFov(ALXR::GraphicsAPI::Vulkan, layerViews[viewIdx].fov, 0.05f, 100.0f);
                vkCmdPushConstants(m_cmdBuffer.buf, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(ViewProjectionUniform), mvp.data());
                vkCmdDrawIndexed(m_cmdBuffer.buf, vb.count.idx, 1, 0, 0, 0);

                vkCmdEndRenderPass(m_cmdBuffer.buf);
            }
        });
        
        if (m_cmdBufferWaitNextFrame) { // Don't wait next frame to wait!
            m_cmdBuffer.Wait();
            m_cmdBuffer.Reset();
        }
        for (auto& depthStencialView : depthStencialViews) {
            if (depthStencialView.frameBuffer != VK_NULL_HANDLE)
                vkDestroyFramebuffer(m_vkCtx.device, depthStencialView.frameBuffer, nullptr);
            if (depthStencialView.imageView != VK_NULL_HANDLE)
                vkDestroyImageView(m_vkCtx.device, depthStencialView.imageView, nullptr);
        }
        m_visibilityMask.isDirty = false;
        return true;
    }

    void RenderMultiView
    (
        const std::array<XrCompositionLayerProjectionView, 2>& layerViews,
        const XrSwapchainImageBaseHeader* swapchainImage,
        const std::int64_t /*swapchainFormat*/,
        const PassthroughMode newMode,
        const std::vector<Cube>& cubes
    ) override {
        assert(m_isMultiViewSupported);
        std::array<const XrSwapchainImageBaseHeader*,1> swapchainImages = {swapchainImage};
        RenderVisibilityMaskPass(swapchainImages, layerViews);

        RenderViewImpl([&, this]() {

            std::uint32_t imageIndex{0};
            auto& swapchainContext = GetSwapchainImageContext(swapchainImage, imageIndex);
            swapchainContext.depthBuffer.TransitionLayout(m_cmdBuffer, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

            const auto& clearValues = ConstClearValues[ClearValueIndex(newMode)];
            VkRenderPassBeginInfo renderPassBeginInfo{
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .pNext = nullptr,
                .clearValueCount = (uint32_t)clearValues.size(),
                .pClearValues = clearValues.data()
            };
            // Bind and clear eye render target
            swapchainContext.BindRenderTarget(imageIndex, /*out*/ renderPassBeginInfo);

            vkCmdBeginRenderPass(m_cmdBuffer.buf, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);

            if (cubes.size() > 0) {
                vkCmdBindPipeline(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, swapchainContext.pipe.pipe);

                // Bind index and vertex buffers
                vkCmdBindIndexBuffer(m_cmdBuffer.buf, m_drawBuffer.idxBuf, 0, VK_INDEX_TYPE_UINT16);
                constexpr const VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(m_cmdBuffer.buf, 0, 1, &m_drawBuffer.vtxBuf, &offset);

                // Compute the view-projection transform.
                // Note all matrixes (including OpenXR's) are column-major, right-handed.
                std::array<Eigen::Matrix4f, 2> vps{};
                for (std::size_t viewIndex = 0; viewIndex < layerViews.size(); ++viewIndex) {
                    vps[viewIndex] = MakeViewProjMatrix(layerViews[viewIndex]);
                }

                // Render each cube
                for (const Cube& cube : cubes) {
                    // Compute the model-view-projection transform and push it.
                    MultiViewProjectionUniform mvps;
                    for (std::size_t viewIndex = 0; viewIndex < layerViews.size(); ++viewIndex) {
                        const Eigen::Affine3f model = ALXR::CreateTRS(cube.Pose, cube.Scale);
                        const Eigen::Matrix4f mvp = (vps[viewIndex] * model).matrix();
                        std::memcpy(mvps.mvp[viewIndex], mvp.data(), sizeof(f32x16));
                    }
                    vkCmdPushConstants(m_cmdBuffer.buf, m_pipelineLayout.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(MultiViewProjectionUniform), &mvps);

                    // Draw the cube.
                    vkCmdDrawIndexed(m_cmdBuffer.buf, m_drawBuffer.count.idx, 1, 0, 0, 0);
                }
            }

            vkCmdEndRenderPass(m_cmdBuffer.buf);
        });
    }

    void RenderView
    (
        const std::array<XrCompositionLayerProjectionView, 2>& layerViews,
        const std::array<const XrSwapchainImageBaseHeader*, 2>& swapchainImages,
        const std::int64_t /*swapchainFormat*/, const PassthroughMode newMode,
        const std::vector<Cube>& cubes
    ) override {
        
        RenderVisibilityMaskPass(swapchainImages, layerViews);

        RenderViewImpl([&, this]() {
            for (std::size_t viewID = 0; viewID < layerViews.size(); ++viewID) {

                const auto& layerView = layerViews[viewID];
                assert(layerView.subImage.imageArrayIndex == 0);  // Texture arrays not supported here.

                std::uint32_t imageIndex{0};
                auto& swapchainContext = GetSwapchainImageContext(swapchainImages[viewID], imageIndex);
                swapchainContext.depthBuffer.TransitionLayout(m_cmdBuffer, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

                const auto& clearValues = ConstClearValues[ClearValueIndex(newMode)];
                VkRenderPassBeginInfo renderPassBeginInfo{
                    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                    .pNext = nullptr,
                    .clearValueCount = (uint32_t)clearValues.size(),
                    .pClearValues = clearValues.data()
                };
                // Bind and clear eye render target
                swapchainContext.BindRenderTarget(imageIndex, /*out*/ renderPassBeginInfo);

                vkCmdBeginRenderPass(m_cmdBuffer.buf, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
                if (cubes.size() > 0) {
                    vkCmdBindPipeline(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, swapchainContext.pipe.pipe);

                    // Bind index and vertex buffers
                    vkCmdBindIndexBuffer(m_cmdBuffer.buf, m_drawBuffer.idxBuf, 0, VK_INDEX_TYPE_UINT16);
                    constexpr const VkDeviceSize offset = 0;
                    vkCmdBindVertexBuffers(m_cmdBuffer.buf, 0, 1, &m_drawBuffer.vtxBuf, &offset);

                    // Compute the view-projection transform.
                    // Note all matrixes (including OpenXR's) are column-major, right-handed.
                    const Eigen::Matrix4f vp = MakeViewProjMatrix(layerView);

                    // Render each cube
                    for (const Cube& cube : cubes) {
                        // Compute the model-view-projection transform and push it.
                        const Eigen::Affine3f model = ALXR::CreateTRS(cube.Pose, cube.Scale);
                        alignas(16) const Eigen::Matrix4f mvp = (vp * model).matrix();
                        vkCmdPushConstants(m_cmdBuffer.buf, m_pipelineLayout.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(ViewProjectionUniform), mvp.data());

                        // Draw the cube.
                        vkCmdDrawIndexed(m_cmdBuffer.buf, m_drawBuffer.count.idx, 1, 0, 0, 0);
                    }
                }
                vkCmdEndRenderPass(m_cmdBuffer.buf);
            }
        });
    }

    uint32_t GetSupportedSwapchainSampleCount(const XrViewConfigurationView&) override { return VK_SAMPLE_COUNT_1_BIT; }

    constexpr static VkFormat MapFormat(const ALXR::YcbcrFormat pixfmt)
    {
        switch (pixfmt)
        {
        case ALXR::YcbcrFormat::G8_B8_R8_3PLANE_420:
            return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM;
        case ALXR::YcbcrFormat::G10X6_B10X6_R10X6_3PLANE_420:
            return VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16;
        case ALXR::YcbcrFormat::NV12:
            return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        case ALXR::YcbcrFormat::P010LE:
            return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        default:return VK_FORMAT_UNDEFINED;
        }
    }

    constexpr static inline VkFormat GetLumaFormat(const VkFormat pixfmt)
    {
        switch (pixfmt)
        {
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM: // TODO: Change this how this works!
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16: // TODO: Change this how this works!
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16: return VK_FORMAT_R10X6_UNORM_PACK16;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    constexpr static inline VkFormat GetChromaFormat(const VkFormat pixfmt)
    {
        switch (pixfmt)
        {
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM: // TODO: Change this how this works!
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16: // TODO: Change this how this works!
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16: return VK_FORMAT_R10X6G10X6_UNORM_2PACK16;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    constexpr static inline std::size_t FormatSize(const VkFormat pixfmt)
    {
        switch (pixfmt)
        {
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8_UNORM: return sizeof(std::uint8_t);
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8_UNORM: return sizeof(std::uint8_t) * 2;
        case VK_FORMAT_R10X6_UNORM_PACK16: return sizeof(std::uint16_t);
        case VK_FORMAT_R10X6G10X6_UNORM_2PACK16: return sizeof(std::uint16_t) * 2;
        default: return 0;
        }
    }

    constexpr static inline std::size_t LumaSize(const VkFormat pixfmt)
    {
        return FormatSize(GetLumaFormat(pixfmt));
    }

    constexpr static inline std::size_t ChromaSize(const VkFormat pixfmt)
    {
        return FormatSize(GetChromaFormat(pixfmt));
    }

    constexpr static inline std::size_t StagingBufferSize(const std::size_t w, const std::size_t h, const VkFormat format)
    {
        return (w * h * LumaSize(format)) + (((w * h) / 4) * ChromaSize(format));
    }

    VkDeviceSize createStaggingBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, VkBuffer& buffer, VkDeviceMemory& bufferMemory)
    {
        const VkBufferCreateInfo bufferInfo {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE
        };
        CHECK_VKCMD(vkCreateBuffer(m_vkCtx.device, &bufferInfo, nullptr, &buffer));

        VkMemoryRequirements memRequirements{};
        vkGetBufferMemoryRequirements(m_vkCtx.device, buffer, &memRequirements);
        m_memAllocator.Allocate(memRequirements, &bufferMemory, properties);

        CHECK_VKCMD(vkBindBufferMemory(m_vkCtx.device, buffer, bufferMemory, 0));

        return memRequirements.size;
    }

    void ClearImageDescriptorSets()
    {
#if 1 //def XR_USE_PLATFORM_ANDROID
        m_DescriptorSetSlot = 0;
        m_descriptorSets.clear();
#endif
        if (m_vkCtx.device != VK_NULL_HANDLE && m_descriptorPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(m_vkCtx.device, m_descriptorPool, nullptr);
        }
        m_descriptorPool = VK_NULL_HANDLE;
    }

    void CreateImageDescriptorSets()
    {
        if (m_descriptorPool != VK_NULL_HANDLE ||
            m_vkCtx.device == VK_NULL_HANDLE)
            return;

        // 
        // The combind_image_sampler here will be ycbcr conversion sample: 
        // Notes https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#VkDescriptorPoolSize
        //
        //    "...When creating a descriptor pool that will contain descriptors for combined image samplers of multi-planar formats, 
        //     an application needs to account for non-trivial descriptor consumption when choosing the descriptorCount value, as 
        //     indicated by VkSamplerYcbcrConversionImageFormatProperties::combinedImageSamplerDescriptorCount.
        // 
        //     For simplicity the application can use the 
        //     VkPhysicalDeviceMaintenance6PropertiesKHR::maxCombinedImageSamplerDescriptorCount property, which is 
        //     sized to accommodate any and all formats that require a sampler Y′CBCR conversion supported by the implementation."
        //
        // As of writing VK_KHR_maintenance6 has very low device coverage, no Android based device supports its so for now we just use
        // the maxium possible planes (+ potential alpha) for the descriptor count.
        // for more details refer to https://github.com/KhronosGroup/Vulkan-Guide/blob/main/chapters/extensions/VK_KHR_sampler_ycbcr_conversion.adoc#combinedimagesamplerdescriptorcount
        //
        //
        constexpr const std::uint32_t MaxCombinedImageSamplerYcbcrDescriptorCount = 4;

#if 1 //def XR_USE_PLATFORM_ANDROID
        constexpr const std::uint32_t MaxDescriptorSets = 12;
#else
        const std::uint32_t MaxDescriptorSets = static_cast<std::uint32_t>(m_videoTextures.size());
#endif
        const std::uint32_t descriptorCount = MaxCombinedImageSamplerYcbcrDescriptorCount * MaxDescriptorSets;

        const std::array<const VkDescriptorPoolSize, 1> poolSizes{
            VkDescriptorPoolSize {
                .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = descriptorCount,
            }
        };
        const VkDescriptorPoolCreateInfo poolInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .maxSets = MaxDescriptorSets,
            .poolSizeCount = static_cast<std::uint32_t>(poolSizes.size()),
            .pPoolSizes = poolSizes.data()
        };
        CHECK_VKCMD(vkCreateDescriptorPool(m_vkCtx.device, &poolInfo, nullptr, &m_descriptorPool));
        CHECK(m_descriptorPool != VK_NULL_HANDLE);

#if 1// def XR_USE_PLATFORM_ANDROID
        CHECK(m_videoStreamLayout.descriptorSetLayout != VK_NULL_HANDLE);
        m_DescriptorSetSlot = 0;
        m_descriptorSets.clear();
        m_descriptorSets.resize(MaxDescriptorSets, VK_NULL_HANDLE);
        for (auto& desciptor : m_descriptorSets) {
            const VkDescriptorSetAllocateInfo allocInfo = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .pNext = nullptr,
                .descriptorPool = m_descriptorPool,
                .descriptorSetCount = 1,
                .pSetLayouts = &m_videoStreamLayout.descriptorSetLayout
            };
            CHECK_VKCMD(vkAllocateDescriptorSets(m_vkCtx.device, &allocInfo, &desciptor));
            CHECK(desciptor != VK_NULL_HANDLE);
        }
#endif
    }

    struct alignas(16) SpecializationData {
        ALXR::FoveatedDecodeParams fdParams;
        VkBool32 enableSRGBLinearize;
        float alphaValue;     // Blend or Mask mode.
        XrVector3f keyColour; // Mask Mode only.
    };
    using SpecializationMap = std::vector<VkSpecializationMapEntry>;
    SpecializationMap MakeSpecializationMap
    (
        const bool enableFDParams,
        const PassthroughMode ptMode
    ) const
    {
#define VEC2_OFFSET_OF(STRUCT, MEMBER)  \
    offsetof(STRUCT, MEMBER.x),         \
	offsetof(STRUCT, MEMBER.y)

#define VEC3_OFFSET_OF(STRUCT, MEMBER)  \
    VEC2_OFFSET_OF(STRUCT, MEMBER),     \
	offsetof(STRUCT, MEMBER.z)

        using SDType = SpecializationData;
        static_assert(std::is_standard_layout<SDType>::value);
        constexpr static const std::array<std::uint32_t, 21> MemberOffsets {
            VEC2_OFFSET_OF(SDType, fdParams.eyeSizeRatio),
            VEC2_OFFSET_OF(SDType, fdParams.edgeRatio),
            VEC2_OFFSET_OF(SDType, fdParams.loBound),
            VEC2_OFFSET_OF(SDType, fdParams.hiBound),
            VEC2_OFFSET_OF(SDType, fdParams.encLoBound),
            VEC2_OFFSET_OF(SDType, fdParams.encHiBound),
            VEC2_OFFSET_OF(SDType, fdParams.centerScale),
            VEC2_OFFSET_OF(SDType, fdParams.encHalfTexel),
            offsetof(SDType, enableSRGBLinearize),
            offsetof(SDType, alphaValue),
            VEC3_OFFSET_OF(SDType, keyColour),
        };
#undef VEC2_OFFSET_OF
#undef VEC3_OFFSET_OF
        // decodeFoveation.glsl uses constant IDs [0, FoveationConstantCount); the rest follow it.
        constexpr static const std::uint32_t FoveationConstantCount = 16;
        static_assert(sizeof(ALXR::FoveatedDecodeParams) == FoveationConstantCount * sizeof(float));

        std::uint32_t memberOffsetPos = 0;
        SpecializationMap specializationEMap{};
        specializationEMap.reserve(MemberOffsets.size());
        if (enableFDParams) {
            for (; memberOffsetPos < FoveationConstantCount; ++memberOffsetPos) {
                assert(memberOffsetPos < MemberOffsets.size());
                specializationEMap.push_back({
                    .constantID = memberOffsetPos,
                    .offset = MemberOffsets[memberOffsetPos],
                    .size = sizeof(float)
                    });
            }
        } else {
            memberOffsetPos = FoveationConstantCount;
        }

        const std::uint32_t constID = memberOffsetPos++;
        assert(memberOffsetPos < MemberOffsets.size());
        specializationEMap.push_back({
            .constantID = constID,
            .offset = MemberOffsets[constID],
            .size = sizeof(VkBool32)
        });

        switch (ptMode) {
            case PassthroughMode::MaskLayer:
            case PassthroughMode::BlendLayer:
            {
                const std::uint32_t constID = memberOffsetPos++;
                assert(memberOffsetPos < MemberOffsets.size());
                specializationEMap.push_back({
                    .constantID = constID,
                    .offset = MemberOffsets[constID],
                    .size = sizeof(float)
                });
                break;
            }
        }

        if (ptMode == PassthroughMode::MaskLayer) {
            for (; memberOffsetPos < MemberOffsets.size(); ++memberOffsetPos) {
                specializationEMap.push_back({
                    .constantID = memberOffsetPos,
                    .offset = MemberOffsets[memberOffsetPos],
                    .size = sizeof(float)
                });
            }
        }

        return specializationEMap;
    }

    void CreateVideoStreamPipeline(const VkSamplerYcbcrConversionCreateInfo& conversionInfo)
    {
        //ClearVideoTextures();
        /////////////////////////
        assert(m_videoStreamLayout.IsNull());
        m_videoStreamLayout.CreateVideoStreamLayout(conversionInfo, m_vkCtx, m_isMultiViewSupported);
                
        const auto fovDecodeParamPtr = m_fovDecodeParams;
        const auto shaderType = fovDecodeParamPtr ?
            VideoFragShaderType::FoveatedDecode :
            VideoFragShaderType::Normal;

        CHECK(m_swapchainImageContexts.size() > 0);
        const auto& swapChainInfo = m_swapchainImageContexts.back();
        std::size_t pipelineIdx = 0;
        auto& shaderList = m_videoShaders[shaderType];
        assert(shaderList.size() <= m_videoStreamPipelines.size());
        for (std::size_t videoShaderIdx = 0; videoShaderIdx < shaderList.size(); ++videoShaderIdx) {
            auto& videoShader = shaderList[videoShaderIdx];
            auto& fragShaderInfo = videoShader.shaderInfo[1];

            const auto passthroughMode = static_cast<PassthroughMode>(videoShaderIdx);
            const SpecializationData specializationConst{
                .fdParams = fovDecodeParamPtr ? *fovDecodeParamPtr : ALXR::FoveatedDecodeParams{},
                .enableSRGBLinearize = m_enableSRGBLinearize,
                .alphaValue = passthroughMode == PassthroughMode::BlendLayer ? m_blendModeAlpha : m_maskModeAlpha,
                .keyColour  = m_maskModeKeyColor
            };

            const auto specializationMap = MakeSpecializationMap(fovDecodeParamPtr != nullptr, passthroughMode);
            assert(!specializationMap.empty());
            const VkSpecializationInfo speicalizationInfo{
                .mapEntryCount = (std::uint32_t)specializationMap.size(),
                .pMapEntries = specializationMap.data(),
                .dataSize = sizeof(specializationConst),
                .pData = &specializationConst
            };

            fragShaderInfo.pSpecializationInfo = &speicalizationInfo;
            m_videoStreamPipelines[pipelineIdx++].Create
            (
                m_vkCtx.device,
                swapChainInfo.size,
                m_videoStreamLayout,
                swapChainInfo.rp,
                videoShader
            );
            // null-out pSpecializationInfo as it refers to local stack vars.
            fragShaderInfo.pSpecializationInfo = nullptr;
        }
        CreateImageDescriptorSets();
    }

    void CreateVideoStreamPipeline(const VkFormat pixFmt,
                                   const ALXR::YcbcrModel ycbcrModel,
                                   const ALXR::YcbcrRange ycbcrRange)
    {
        CHECK(pixFmt != VkFormat::VK_FORMAT_UNDEFINED);
        const VkSamplerYcbcrConversionCreateInfo conversionInfo {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
            .pNext = nullptr,
            .format = pixFmt,
            .ycbcrModel = static_cast<VkSamplerYcbcrModelConversion>(ycbcrModel),
            .ycbcrRange = static_cast<VkSamplerYcbcrRange>(ycbcrRange),
            .components {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY
            },
            .xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT,
            .yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT,
            .chromaFilter = VK_FILTER_LINEAR,
            .forceExplicitReconstruction = VK_FALSE,
        };
        CreateVideoStreamPipeline(conversionInfo);
    }

    virtual void SetEnableLinearizeRGB(const bool enable) override {
        m_enableSRGBLinearize = enable;
    }

    virtual void SetFoveatedDecode(const ALXR::FoveatedDecodeParams* fovDecParm) override {
        m_fovDecodeParams = fovDecParm ?
            std::make_shared<ALXR::FoveatedDecodeParams>(*fovDecParm) : nullptr;
    }

    virtual void SetCmdBufferWaitNextFrame(const bool enable) override {
        m_cmdBufferWaitNextFrame = enable;
    }

    virtual void SetMaskModeParams
    (
        const XrVector3f& keyColour /*= { 0.01f, 0.01f, 0.01f }*/,
        const float alpha /*= 0.3f*/
    ) override
    {
        m_maskModeKeyColor = keyColour;
        m_maskModeAlpha = alpha;
    }

    virtual void SetBlendModeParams(const float alpha /*= 0.6f*/) override
    {
        m_blendModeAlpha = alpha;
    }

#if XR_USE_DECODER_FFMPEG
    constexpr static const std::size_t VideoQueueSize = 5;
#else
    constexpr static const std::size_t VideoQueueSize = 2;
#endif

    virtual void ClearVideoTextures() override
    {
#ifdef XR_ENABLE_CUDA_INTEROP
        ClearVideoTexturesCUDA();
#endif
        m_renderTex = std::size_t(-1);
        m_currentVideoTex = 0;
        
        //m_texRendereComplete.WaitForGpu();
        m_videoTextures = { VideoTexture {}, VideoTexture {} };
#if 1 //def XR_USE_PLATFORM_ANDROID
        m_videoTexQueue = VideoTextureQueue(VideoQueueSize);
#else
        m_lastTexIndex = std::size_t(-1);
        textureIdx = std::size_t(-1);
#endif
        ClearImageDescriptorSets();
        for (auto& pipeline : m_videoStreamPipelines)
            pipeline.Clear();
        m_videoStreamLayout.Clear();
    }

    virtual void CreateVideoTextures(const CreateVideoTextureInfo& info) override
    {
        const auto pixelFmt = MapFormat(info.pixfmt);
        CreateVideoStreamPipeline(pixelFmt, info.ycbcrModel, info.ycbcrRange);

        const VkDeviceSize texSize = StagingBufferSize(info.width, info.height, pixelFmt);
        for (auto& vidTex : m_videoTextures)
        {
            vidTex.width = info.width;
            vidTex.height = info.height;
            vidTex.format = pixelFmt;
            vidTex.stagingBufferSize = createStaggingBuffer
            (
                texSize,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                vidTex.stagingBuffer,
                vidTex.stagingBufferMemory
            );
            vidTex.texture.Create
            (
                m_vkCtx, &m_memAllocator,
                static_cast<std::uint32_t>(info.width), static_cast<std::uint32_t>(info.height), pixelFmt,
                VK_IMAGE_TILING_OPTIMAL
            );
            CHECK(vidTex.texture.IsValid());
            
            const VkSamplerYcbcrConversionInfo ycbcrConverInfo {
                .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
                .pNext = nullptr,
                .conversion = m_videoStreamLayout.ycbcrSamplerConversion
            };
            const VkImageViewCreateInfo viewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = &ycbcrConverInfo,
                .image = vidTex.texture.texImage,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = pixelFmt,
                .subresourceRange {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                }
            };
            CHECK_VKCMD(vkCreateImageView(m_vkCtx.device, &viewInfo, nullptr, &vidTex.imageView));

            SetVideoTextureBindings(vidTex);
        }
    }

    virtual void CreateVideoTexturesMediaCodec(const CreateVideoTextureInfo& /*info*/) override
    {
        // NOT USED OR REQUIRED, Please check UpdateVideoTexturesMediaCodec Instead.
#if 0
        const auto pixelFmt = MapFormat(pixfmt);
        CreateVideoStreamPipeline(pixelFmt, info.ycbcrModel, info.ycbcrRange);
        
        //const VkDeviceSize texSize = StagingBufferSize(width, height, pixelFmt);
        for (auto& vidTex : m_videoTextures)
        {
            vidTex.width = width;
            vidTex.height = height;
            vidTex.format = pixelFmt;
            vidTex.texture.Create
            (
                m_vkCtx, &m_memAllocator,
                static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                pixelFmt, VK_IMAGE_TILING_OPTIMAL, 0
            );

            const VkSamplerYcbcrConversionInfo ycbcrConverInfo {
                .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
                .pNext = nullptr,
                .conversion = m_videoStreamLayout.ycbcrSamplerConversion
            };
            const VkImageViewCreateInfo viewInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = &ycbcrConverInfo,
                .image = vidTex.texture.texImage,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = pixelFmt,
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1
                }
            };
            CHECK_VKCMD(vkCreateImageView(m_vkDevice, &viewInfo, nullptr, &vidTex.imageView));

            SetVideoTextureBindings(vidTex);
        }
#endif
    }

    virtual void CreateVideoTexturesD3D11VA(const CreateVideoTextureInfo& info) override
    {
#if !defined(ALXR_ENABLE_VULKAN_D3D11VA_BUFFER_INTEROP)
        CreateVideoTextures(info);
#else
#if defined(XR_USE_GRAPHICS_API_D3D11)
        CHECK_MSG((pixfmt != XrPixelFormat::G8_B8_R8_3PLANE_420 &&
            pixfmt != XrPixelFormat::G10X6_B10X6_R10X6_3PLANE_420), "3-Planes formats are not supported!");

        const auto pixelFmt = MapFormat(info.pixfmt);
        CreateVideoStreamPipeline(pixelFmt, info.ycbcrModel, info.ycbcrRange);

        constexpr const auto MapFormat = [](const XrPixelFormat pixfmt) -> DXGI_FORMAT {
            switch (pixfmt) {
            case XrPixelFormat::NV12: return DXGI_FORMAT_NV12;
            case XrPixelFormat::P010LE: return DXGI_FORMAT_P010;
            }
            return DXGI_FORMAT_UNKNOWN;
        };
        constexpr const auto GetSharedHandle = [](const ID3D11Texture2DPtr& newTex)
        {
            assert(newTex != nullptr);
            Microsoft::WRL::ComPtr<IDXGIResource1> DxgiResource1{};
            CHECK(SUCCEEDED(newTex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(DxgiResource1.GetAddressOf()))));
            HANDLE sharedHandle = 0;
            CHECK(SUCCEEDED(DxgiResource1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle)));
            CHECK(sharedHandle != 0);
            return sharedHandle;
        };
        for (auto& vidTex : m_videoTextures)
        {
            const D3D11_TEXTURE2D_DESC descDepth {
                .Width = static_cast<UINT> (info.width),
                .Height = static_cast<UINT>(info.height),
                .MipLevels = 1,
                .ArraySize = 1,
                .Format = MapFormat(info.pixfmt),
                .SampleDesc {
                    .Count = 1,
                    .Quality = 0
                },
                .Usage = D3D11_USAGE_DEFAULT,
                .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                .CPUAccessFlags = 0,
                .MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED
            };
            ID3D11Texture2DPtr newTex{};
            if (FAILED(m_d3d11vaDevice->CreateTexture2D(&descDepth, nullptr, newTex.ReleaseAndGetAddressOf())))
            {
                Log::Write(Log::Level::Info, "CreateTexture2D Failed");
                CHECK(false);
            }
            vidTex.d3d11vaSharedTexture = newTex;
            vidTex.sharedHandle = GetSharedHandle(newTex);
            CHECK(vidTex.sharedHandle != 0);

            vidTex.width = info.width;
            vidTex.height = info.height;
            vidTex.format = info.pixelFmt;
            vidTex.texture.CreateImportedD3D11Texture
            (
                m_vkCtx, &m_memAllocator,
                vidTex.sharedHandle, static_cast<std::uint32_t>(info.width), static_cast<std::uint32_t>(info.height), pixelFmt,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_CREATE_DISJOINT_BIT
            );
            //CloseHandle(vidTex.sharedHandle);

            const VkSamplerYcbcrConversionInfo ycbcrConverInfo {
                .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
                .pNext = nullptr,
                .conversion = m_videoStreamLayout.ycbcrSamplerConversion
            };
            const VkImageViewCreateInfo viewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = &ycbcrConverInfo,
                .image = vidTex.texture.texImage,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = pixelFmt,
                .subresourceRange {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, // VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT;//VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                }
            };
            CHECK_VKCMD(vkCreateImageView(m_vkDevice, &viewInfo, nullptr, &vidTex.imageView));

            SetVideoTextureBindings(vidTex);
        }
#else
        (void)info;
#endif
#endif
    }

    bool WaitForAvailableBuffer()
    {
        //m_texRendereComplete.WaitForGpu();
        //Log::Write(Log::Level::Info, Fmt("render idx: %d, copy idx: %d", m_renderTex.load(), m_currentVideoTex.load()));
        //CHECK_HRCMD(m_texRendereComplete.Wait(m_videoTexCmdCpyQueue));
        return true;
    }

    virtual void UpdateVideoTexture(const YUVBuffer& yuvBuffer) override
    {
        const std::size_t freeIndex = m_currentVideoTex.load();
        auto& videoTex = m_videoTextures[freeIndex];

        const bool has3Planes = yuvBuffer.chroma2.data != nullptr;
        const std::size_t lumaSize    = LumaSize(videoTex.format);
        const std::size_t chromaSize  = ChromaSize(videoTex.format);
        const std::size_t chromaUSize = has3Planes ? (chromaSize / 2) : chromaSize;
        const std::size_t chromaVSize = has3Planes ? chromaUSize : 0;

        const std::size_t textureSize = videoTex.width * videoTex.height;
        const VkDeviceSize uPlaneOffset = textureSize * lumaSize;
        const VkDeviceSize vPlaneOffset = has3Planes ? (uPlaneOffset + ((textureSize / 4) * chromaUSize)) : 0;

        void* data = nullptr;
        vkMapMemory(m_vkCtx.device, videoTex.stagingBufferMemory, 0, videoTex.stagingBufferSize, 0, &data);
        {
            constexpr const auto copy2d = []
            (
                std::uint8_t* dst, const std::uint8_t* src,
                const std::size_t pitchInBytes, const std::size_t width, const std::size_t height, const std::size_t formatSize
            )
            {
                const std::size_t lineDstSize = width * formatSize;
                if (lineDstSize == pitchInBytes) {
                    //using namespace std::execution;
                    //std::uninitialized_copy_n(par_unseq, src, lineDstSize * height, dst);
                    std::memcpy(dst, src, lineDstSize * height);
                    return;
                }
                for (std::size_t h = 0; h < height; ++h)
                {
                    auto lineDstPtr = dst + (lineDstSize * h);
                    const auto lineSrcPtr = src + (pitchInBytes * h);
                    std::memcpy(lineDstPtr, lineSrcPtr, lineDstSize);
                    //std::copy_n(par_unseq, src, chromaLineSize, dst);
                }
            };

            const auto& luma = yuvBuffer.luma;
            const auto yPlanePtr = reinterpret_cast<std::uint8_t*>(data);               
            copy2d
            (
                yPlanePtr, reinterpret_cast<const std::uint8_t*>(luma.data),
                luma.pitch, videoTex.width, luma.height, lumaSize
            );

            const auto& chroma = yuvBuffer.chroma;
            const auto uPlanePtr = yPlanePtr + uPlaneOffset;
            copy2d
            (
                uPlanePtr, reinterpret_cast<const std::uint8_t*>(chroma.data),
                chroma.pitch, videoTex.width / 2, chroma.height, chromaUSize
            );

            if (has3Planes)
            {
                const auto& chromaV = yuvBuffer.chroma2;
                const auto vPlanePtr = yPlanePtr + vPlaneOffset;
                copy2d
                (
                    vPlanePtr, reinterpret_cast<const std::uint8_t*>(chromaV.data),
                    chromaV.pitch, videoTex.width / 2, chromaV.height, chromaVSize
                );
            }
        }
        vkUnmapMemory(m_vkCtx.device, videoTex.stagingBufferMemory);

        m_videoCpyCmdBuffer.Reset();
        m_videoCpyCmdBuffer.Begin();

        videoTex.texture.TransitionLayout(m_videoCpyCmdBuffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        {
            const VkBufferImageCopy buffImgCopy{
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource {
                    .aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset = { 0, 0, 0 },
                .imageExtent = {
                    static_cast<std::uint32_t>(videoTex.width),
                    static_cast<std::uint32_t>(videoTex.height),
                    1
                }
            };
            std::array<VkBufferImageCopy, 3> region{ buffImgCopy, buffImgCopy, buffImgCopy };
            region[1].bufferOffset = uPlaneOffset;
            region[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            region[1].imageExtent = {
                static_cast<std::uint32_t>(videoTex.width / 2),
                static_cast<std::uint32_t>(videoTex.height / 2),
                1
            };
            region[2] = region[1];
            region[2].bufferOffset = vPlaneOffset;
            region[2].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_2_BIT;
            const auto regionCount = static_cast<std::uint32_t>(has3Planes ? region.size() : 2);
            const auto texImage = videoTex.texture.texImage;
            vkCmdCopyBufferToImage(m_videoCpyCmdBuffer.buf, videoTex.stagingBuffer, texImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regionCount, region.data());
        }
        videoTex.texture.TransitionLayout(m_videoCpyCmdBuffer, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        m_videoCpyCmdBuffer.End();
        {
            std::scoped_lock lock{ QueueMutex(m_cpyTransferQueue) };
            m_videoCpyCmdBuffer.Exec(m_cpyTransferQueue.queue);//ExecSignalers<1>(m_cpyTransferQueue.queue, { &m_texCopy }); //Exec(m_cpyTransferQueue.queue);
        }
        m_videoCpyCmdBuffer.Wait();
        
        videoTex.frameIndex = yuvBuffer.frameIndex;
        m_currentVideoTex.store((freeIndex + 1) % VideoTexCount);
        m_renderTex.store(freeIndex);
    }

    virtual void BeginVideoView() override
    {
#if 1 // def XR_USE_PLATFORM_ANDROID
        VideoTexture newVideoTex{};

        if (m_noFrameSkip) {
            m_videoTexQueue.try_dequeue(newVideoTex);
        } else {
            std::size_t popCount = 0;
            while (m_videoTexQueue.try_dequeue(newVideoTex) && popCount < VideoQueueSize) {
                ++popCount;
            }
        }

        if (!m_noServerFramerateLock && !newVideoTex.IsValid()) {
            using namespace std::literals::chrono_literals;
            constexpr static const auto QueueTextureWaitTime = 100ms;
            m_videoTexQueue.wait_dequeue_timed(newVideoTex, QueueTextureWaitTime);
        }

        if (newVideoTex.IsValid()) {
            auto& newCurrentTexture = m_videoTextures[VidTextureIndex::Current];
            m_videoTextures[VidTextureIndex::DeferredDelete] = std::move(newCurrentTexture);
            newCurrentTexture = std::move(newVideoTex);
        }
#else
        textureIdx = m_renderTex.load();
        if (textureIdx == std::size_t(-1) || textureIdx == m_lastTexIndex)
            return;
        m_lastTexIndex = textureIdx;
#endif
    }

    virtual void EndVideoView() override
    {
#ifdef XR_USE_PLATFORM_ANDROID
#else
#endif
    }
    
    virtual std::uint64_t GetVideoFrameIndex() const override {
#if 1 // def XR_USE_PLATFORM_ANDROID
        return m_videoTextures[VidTextureIndex::Current].frameIndex;
#else
        return textureIdx == std::uint64_t(-1) ?
            textureIdx :
            m_videoTextures[textureIdx].frameIndex;
#endif
    }

#ifdef XR_USE_PLATFORM_ANDROID

    static inline void LogSuggestedYCBCRConversionParams(const Texture::AHBufferFormatProperties& formatProperties, const MediaCodecBuffer& mcBuffer) {
        constexpr const auto YcbcrModelConversionToStr = [](const VkSamplerYcbcrModelConversion ymc) {
            switch (ymc) {
            case VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY_KHR:
            //case VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY:
                return "RGB_IDENTITY";
            case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_IDENTITY_KHR:
            //case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_IDENTITY:
                return "YCBCR_IDENTITY";
            case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709_KHR:
            //case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709:
                return "YCBCR_709";
            case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601_KHR:
            //case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601:
                return "YCBCR_601";
            case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020_KHR:
            //case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020:
                return "YCBCR_2020";
            default: return "unknown";
            }            
        };
        constexpr const auto YcbcrRangeToStr = [](const VkSamplerYcbcrRange range) {
            switch (range) {
            //case VK_SAMPLER_YCBCR_RANGE_ITU_FULL:
            case VK_SAMPLER_YCBCR_RANGE_ITU_FULL_KHR:
                return "ITU_FULL";
            //case VK_SAMPLER_YCBCR_RANGE_ITU_NARROW:
            case VK_SAMPLER_YCBCR_RANGE_ITU_NARROW_KHR:
                return "ITU_NARROW";
            default: return "unknown";
            }

        };
        constexpr const auto ChromaLocationToStr = [](const VkChromaLocation chromaLoc) {
            switch (chromaLoc) {
            //case VK_CHROMA_LOCATION_COSITED_EVEN:
            case VK_CHROMA_LOCATION_COSITED_EVEN_KHR:
                return "COSITED_EVEN";
            //case VK_CHROMA_LOCATION_MIDPOINT:
            case VK_CHROMA_LOCATION_MIDPOINT_KHR:
                return "MIDPOINT";
            default: return "unknown";
            }
        };
        Log::Write(Log::Level::Info, Fmt("Vk driver suggested Ycbcr conversion parameters:\n"
            "\tYcbcrModel: %s\n"
            "\tYcbcrRange: %s\n"
            "\tX-ChromaOffset: %s\n"
            "\tY-ChromaOffset: %s",
            YcbcrModelConversionToStr(formatProperties.suggestedYcbcrModel),
            YcbcrRangeToStr(formatProperties.suggestedYcbcrRange),
            ChromaLocationToStr(formatProperties.suggestedXChromaOffset),
            ChromaLocationToStr(formatProperties.suggestedYChromaOffset)));

        Log::Write(Log::Level::Info, Fmt("MediaFormat values for the following parameters:\n"
            "\tYcbcrModel: %s\n"
            "\tYcbcrRange: %s\n"
            "Using MediaFormat reported values instead.",
            YcbcrModelConversionToStr(static_cast<VkSamplerYcbcrModelConversion>(mcBuffer.ycbcrModel)),
            YcbcrRangeToStr(static_cast<VkSamplerYcbcrRange>(mcBuffer.ycbcrRange))));
    }

    virtual void UpdateVideoTextureMediaCodec(const MediaCodecBuffer& mcBuffer) override
    {
        const auto& yuvBuffer = mcBuffer.ycbcrBuffer;
        AImage* img = reinterpret_cast<AImage*>(yuvBuffer.luma.data);
        if (img == nullptr)
            return;
        if (yuvBuffer.frameIndex == std::uint64_t(-1)) {
            AImage_delete(img);
            return;
        }

        AHardwareBuffer* hwBuff = nullptr;
        if (AImage_getHardwareBuffer(img, &hwBuff) != AMEDIA_OK || hwBuff == nullptr) {
            AImage_delete(img);
            return;
        }

        AHardwareBuffer_Desc hwbuffDesc{};
        AHardwareBuffer_describe(hwBuff, &hwbuffDesc);

        //auto start = GetSteadyTimestampUs();
        VideoTexture newVideoTex{};
        newVideoTex.ndkImage = img;
        newVideoTex.frameIndex = yuvBuffer.frameIndex;
        newVideoTex.width = hwbuffDesc.width;   // yuvBuffer.luma.pitch;
        newVideoTex.height = hwbuffDesc.height; // yuvBuffer.luma.height;
        
        Texture::AHBufferFormatProperties formatProperties;
        newVideoTex.texture.CreateAHardwareBufferImported
        (
            m_vkCtx, &m_memAllocator,
            hwBuff, newVideoTex.width, newVideoTex.height,
            formatProperties
        );

        if (m_videoStreamLayout.IsNull()) {
            const VkExternalFormatANDROID externalFormat{
                .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
                .pNext = nullptr,
                .externalFormat = formatProperties.externalFormat
            };
            const VkSamplerYcbcrConversionCreateInfo samplerInfo{
                .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
                .pNext = &externalFormat,
                .format = formatProperties.format,
                .ycbcrModel = static_cast<VkSamplerYcbcrModelConversion>(mcBuffer.ycbcrModel),
                .ycbcrRange = static_cast<VkSamplerYcbcrRange>(mcBuffer.ycbcrRange),
                .components = formatProperties.samplerYcbcrConversionComponents,
                .xChromaOffset = formatProperties.suggestedXChromaOffset,
                .yChromaOffset = formatProperties.suggestedYChromaOffset,
                .chromaFilter = ((formatProperties.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0) ?
                    VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                .forceExplicitReconstruction = (formatProperties.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_CHROMA_RECONSTRUCTION_EXPLICIT_BIT) != 0
            };
            LogSuggestedYCBCRConversionParams(formatProperties, mcBuffer);
            CreateVideoStreamPipeline(samplerInfo);
        }
        CHECK(!m_videoStreamLayout.IsNull() && m_videoStreamLayout.ycbcrSamplerConversion != VK_NULL_HANDLE);

        const VkSamplerYcbcrConversionInfo ycbcrConverInfo{
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            .pNext = nullptr,
            .conversion = m_videoStreamLayout.ycbcrSamplerConversion,
        };
        const VkImageViewCreateInfo viewInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &ycbcrConverInfo,
            .image = newVideoTex.texture.texImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = formatProperties.format,
            .components = {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY
            },
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        CHECK_VKCMD(vkCreateImageView(m_vkDevice, &viewInfo, nullptr, &newVideoTex.imageView));

        newVideoTex.descriptorSet = m_descriptorSets[m_DescriptorSetSlot];
        assert(newVideoTex.descriptorSet != VK_NULL_HANDLE);
        m_DescriptorSetSlot = (m_DescriptorSetSlot + 1) % m_descriptorSets.size();

        const VkDescriptorImageInfo imageInfo{
            .sampler = m_videoStreamLayout.textureSampler,
            .imageView = newVideoTex.imageView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        };
        const std::array<VkWriteDescriptorSet, 1> descriptorWrites{
            VkWriteDescriptorSet {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = newVideoTex.descriptorSet,
                .dstBinding = 0,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &imageInfo,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr
            }
        };
        vkUpdateDescriptorSets(m_vkDevice, static_cast<uint32_t>(descriptorWrites.size()), descriptorWrites.data(), 0, nullptr);

        using namespace std::literals::chrono_literals;
        constexpr static const auto QueueTextureWaitTime = 100ms;
        if (!m_videoTexQueue.wait_enqueue_timed(std::move(newVideoTex), QueueTextureWaitTime)) {
            Log::Write(Log::Level::Warning, Fmt("Waiting to queue decoded video frame (pts: %llu) timed-out after %lld seconds, this frame will be ignored", yuvBuffer.frameIndex, QueueTextureWaitTime.count()));
        }
    }
#endif

#if XR_USE_DECODER_FFMPEG
    virtual void UpdateVideoTextureVk(const YUVBuffer& yuvBuffer) override
    {
        if (yuvBuffer.frameIndex == std::uint64_t(-1)) {
            return;
        }

        VideoTexture newVideoTex{};
        newVideoTex.avFrame = yuvBuffer.avFrame;
        newVideoTex.frameIndex = yuvBuffer.frameIndex;
        newVideoTex.width = yuvBuffer.luma.pitch;
        newVideoTex.height = yuvBuffer.luma.height;

        auto avvkFrame = (AVVkFrame*)newVideoTex.avFrame->data[0];

        auto& texture = newVideoTex.texture;
        texture.isOwner = false;
        texture.m_vkCtx = &m_vkCtx;
        texture.texImage = avvkFrame->img[0];
        texture.texMemory.push_back(avvkFrame->mem[0]);
        texture.totalImageMemSizes.push_back(avvkFrame->size[0]);
        texture.m_vkLayout = avvkFrame->layout[0];

        const VkFormat format = MapFormat(yuvBuffer.format);

        if (m_videoStreamLayout.IsNull()) {
            CreateVideoStreamPipeline(format, ALXR::YcbcrModel::BT709, ALXR::YcbcrRange::ITU_Full);
        }
        CHECK(!m_videoStreamLayout.IsNull() && m_videoStreamLayout.ycbcrSamplerConversion != VK_NULL_HANDLE);

        const VkSamplerYcbcrConversionInfo ycbcrConverInfo{
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            .pNext = nullptr,
            .conversion = m_videoStreamLayout.ycbcrSamplerConversion,
        };
        const VkImageViewUsageCreateInfo viewUsageInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
            .pNext = &ycbcrConverInfo,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        const VkImageViewCreateInfo viewInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &viewUsageInfo,
            .image = newVideoTex.texture.texImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .components = {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY
            },
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1
            }
        };
        CHECK_VKCMD(vkCreateImageView(m_vkCtx.device, &viewInfo, nullptr, &newVideoTex.imageView));

        newVideoTex.descriptorSet = m_descriptorSets[m_DescriptorSetSlot];
        assert(newVideoTex.descriptorSet != VK_NULL_HANDLE);
        m_DescriptorSetSlot = (m_DescriptorSetSlot + 1) % m_descriptorSets.size();

        const VkDescriptorImageInfo imageInfo = {
            .sampler = m_videoStreamLayout.textureSampler,
            .imageView = newVideoTex.imageView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        };
        const std::array<VkWriteDescriptorSet, 1> descriptorWrites{
            VkWriteDescriptorSet {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = newVideoTex.descriptorSet,
                .dstBinding = 0,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &imageInfo,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr
            }
        };
        vkUpdateDescriptorSets(m_vkCtx.device, static_cast<uint32_t>(descriptorWrites.size()), descriptorWrites.data(), 0, nullptr);

        using namespace std::literals::chrono_literals;
        constexpr static const auto QueueTextureWaitTime = 100ms;
        if (!m_videoTexQueue.wait_enqueue_timed(std::move(newVideoTex), QueueTextureWaitTime)) {
            Log::Write(Log::Level::Warning, Fmt("Waiting to queue decoded video frame (pts: %llu) timed-out after %lld seconds, this frame will be ignored", yuvBuffer.frameIndex, QueueTextureWaitTime.count()));
        }
    }
#endif

    virtual void UpdateVideoTextureD3D11VA(const YUVBuffer& yuvBuffer) override
    {
#if !defined(ALXR_ENABLE_VULKAN_D3D11VA_BUFFER_INTEROP)
        UpdateVideoTexture(yuvBuffer);
#else
#if defined(XR_USE_GRAPHICS_API_D3D11)
        const std::size_t freeIndex = m_currentVideoTex.load();
        {
            /*const*/ auto& videoTex = m_videoTextures[freeIndex];
            videoTex.frameIndex = yuvBuffer.frameIndex;
            auto dstVideoTexture = videoTex.d3d11vaSharedTexture;
            CHECK(dstVideoTexture != nullptr);

            D3D11_TEXTURE2D_DESC desc;
            dstVideoTexture->GetDesc(&desc);

            const ID3D11Texture2DPtr src_texture = reinterpret_cast<ID3D11Texture2D*>(yuvBuffer.luma.data);
            const auto texture_index = (UINT)reinterpret_cast<std::intptr_t>(yuvBuffer.chroma.data);

            ID3D11DeviceContext* devCtx = nullptr;
            m_d3d11vaDevice->GetImmediateContext(&devCtx);
            CHECK(devCtx);

            const D3D11_BOX sourceRegion {
                .left = 0,
                .top = 0,
                .front = 0,
                .right = desc.Width,                
                .bottom = desc.Height,                
                .back = 1,
            };
            m_videoCpyCmdBuffer.Wait();
            m_videoCpyCmdBuffer.Reset();
            m_videoCpyCmdBuffer.Begin();

            videoTex.texture.TransitionLayout(m_videoCpyCmdBuffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            devCtx->CopySubresourceRegion(dstVideoTexture.Get(), 0, 0, 0, 0, src_texture.Get(), texture_index, &sourceRegion);
            // Flush to submit the 11 command list to the shared command queue.
            devCtx->Flush();

            videoTex.texture.TransitionLayout(m_videoCpyCmdBuffer, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            m_videoCpyCmdBuffer.End();
            {
                std::scoped_lock lock{QueueMutex(m_cpyTransferQueue)};
                m_videoCpyCmdBuffer.ExecSignalers<1>(m_cpyTransferQueue.queue, { &m_texCopy });//Exec(m_cpyTransferQueue.queue);//ExecSignalers<1>(m_cpyTransferQueue.queue, { &m_texCopy }); //Exec(m_cpyTransferQueue.queue);
            }
        }

        m_currentVideoTex.store((freeIndex + 1) % m_videoTextures.size());
        m_renderTex.store(freeIndex);
#else
        (void)yuvBuffer;
#endif
#endif
    }

    virtual void RenderVideoMultiView
    (
        const std::array<XrCompositionLayerProjectionView, 2>& layerViews,
        const XrSwapchainImageBaseHeader* swapchainImage, const std::int64_t /*swapchainFormat*/,
        const PassthroughMode newMode /*= PassthroughMode::None*/
    ) override
    {
        assert(m_isMultiViewSupported);
        std::array<const XrSwapchainImageBaseHeader*, 1> swapchainImages = { swapchainImage };
        RenderVisibilityMaskPass(swapchainImages, layerViews);

        RenderBegin();

        std::uint32_t imageIndex{ 0 };
        auto& swapchainContext = GetSwapchainImageContext(swapchainImage, imageIndex);
        swapchainContext.depthBuffer.TransitionLayout(m_cmdBuffer, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

        const auto& clearValues = VideoClearValues[ClearValueIndex(newMode)];
        VkRenderPassBeginInfo renderPassBeginInfo{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .pNext = nullptr,
            .clearValueCount = (uint32_t)clearValues.size(),
            .pClearValues = clearValues.data()
        };
        // Bind and clear eye render target
        swapchainContext.BindRenderTarget(imageIndex, /*out*/ renderPassBeginInfo);

        auto& currentTexture = m_videoTextures[VidTextureIndex::Current];
        if (currentTexture.texture.texImage == VK_NULL_HANDLE) {
            RenderEnd();
            return;
        }

        LockAVVkFrame(currentTexture);
        currentTexture.TransitionLayout(
            m_cmdBuffer,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        );
        
        vkCmdBeginRenderPass(m_cmdBuffer.buf, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);

        vkCmdBindPipeline(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_videoStreamPipelines[static_cast<std::size_t>(newMode)].pipe);

        assert(currentTexture.descriptorSet != VK_NULL_HANDLE);
        vkCmdBindDescriptorSets(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_videoStreamLayout.layout, 0, 1, &currentTexture.descriptorSet, 0, nullptr);

        vkCmdDraw(m_cmdBuffer.buf, 3, 1, 0, 0);

        vkCmdEndRenderPass(m_cmdBuffer.buf);

#ifndef XR_USE_PLATFORM_ANDROID
        constexpr const VkPipelineStageFlags waitStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        auto frameSempahore = currentTexture.TimelineSemaphore();
        auto frameWaitSemValuePtr = currentTexture.SemaphoreValue();
        auto frameSignalSemValue = *frameWaitSemValuePtr + 1;

        VkTimelineSemaphoreSubmitInfoKHR timelineInfo = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR,
            .pNext = nullptr,
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = frameWaitSemValuePtr,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &frameSignalSemValue,
        };
        VkSubmitInfo submitInfo = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &timelineInfo,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &frameSempahore,
            .pWaitDstStageMask = &waitStageMask,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &frameSempahore,
        };
        RenderEnd(submitInfo);
        *frameWaitSemValuePtr = frameSignalSemValue;
#else
        RenderEnd();
#endif
        UnlockAVVkFrame(currentTexture);
    }

    virtual void RenderVideoView
    (
        const std::array<XrCompositionLayerProjectionView, 2>& layerViews,
        const std::array<const XrSwapchainImageBaseHeader*, 2>& swapchainImages,
        const std::int64_t /*swapchainFormat*/,
        const PassthroughMode mode /*= PassthroughMode::None*/
    ) override
    {
        RenderVisibilityMaskPass(std::span{ swapchainImages }, layerViews);

        RenderBegin();

        auto& currentTexture = m_videoTextures[VidTextureIndex::Current];
        if (currentTexture.texture.texImage == VK_NULL_HANDLE) {
            RenderEnd();
            return;
        }

        LockAVVkFrame(currentTexture);
        currentTexture.TransitionLayout(
            m_cmdBuffer,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        );

        for (std::size_t viewID = 0; viewID < swapchainImages.size(); ++viewID) {                
            std::uint32_t imageIndex{ 0 };
            auto& swapchainContext = GetSwapchainImageContext(swapchainImages[viewID], imageIndex);
            swapchainContext.depthBuffer.TransitionLayout(m_cmdBuffer, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

            const auto& clearValues = VideoClearValues[ClearValueIndex(mode)];
            VkRenderPassBeginInfo renderPassBeginInfo{
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .pNext = nullptr,
                .clearValueCount = (uint32_t)clearValues.size(),
                .pClearValues = clearValues.data()
            };
            // Bind and clear eye render target
            swapchainContext.BindRenderTarget(imageIndex, /*out*/ renderPassBeginInfo);

            vkCmdBeginRenderPass(m_cmdBuffer.buf, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);

            vkCmdBindPipeline(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_videoStreamPipelines[static_cast<std::size_t>(mode)].pipe);

            assert(currentTexture.descriptorSet != VK_NULL_HANDLE);
            vkCmdBindDescriptorSets(m_cmdBuffer.buf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_videoStreamLayout.layout, 0, 1, &currentTexture.descriptorSet, 0, nullptr);

            vkCmdPushConstants(m_cmdBuffer.buf, m_videoStreamLayout.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(std::uint32_t), &viewID);
            vkCmdDraw(m_cmdBuffer.buf, 3, 1, 0, 0);

            vkCmdEndRenderPass(m_cmdBuffer.buf);
        }

#ifndef XR_USE_PLATFORM_ANDROID
        constexpr const VkPipelineStageFlags waitStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        auto frameSempahore = currentTexture.TimelineSemaphore();
        auto frameWaitSemValuePtr = currentTexture.SemaphoreValue();
        auto frameSignalSemValue = *frameWaitSemValuePtr + 1;

        VkTimelineSemaphoreSubmitInfoKHR timelineInfo = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR,
            .pNext = nullptr,
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = frameWaitSemValuePtr,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &frameSignalSemValue,
        };
        VkSubmitInfo submitInfo = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &timelineInfo,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &frameSempahore,
            .pWaitDstStageMask = &waitStageMask,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &frameSempahore,
        };
        RenderEnd(submitInfo);
        *frameWaitSemValuePtr = frameSignalSemValue;
#else
        RenderEnd();
#endif
        UnlockAVVkFrame(currentTexture);
    }

    virtual inline void SetEnvironmentBlendMode(const XrEnvironmentBlendMode newMode) override {
        static_assert(XR_ENVIRONMENT_BLEND_MODE_OPAQUE == 1);
        assert(newMode > 0 && newMode < 4);
        m_clearColorIndex = (newMode - 1);
    }

    virtual inline bool IsMultiViewEnabled() const override {
        return m_isMultiViewSupported;
    }

    bool CreateVisiblityMaskShaders() {
        if (!m_visibilityMaskEnabled)
            return false;
        if (m_visibilityMask.shaderProgram.AllLoaded())
            return true;

        CodeBuffer vertexSPIRV, fragmentSPIRV;
        //if (IsMultiViewEnabled()) {
        //    vertexSPIRV =
        //        SPV_PREFIX
        //            #include "shaders/multiview/visibilityMask_vert.spv"
        //        SPV_SUFFIX;
        //    fragmentSPIRV =
        //        SPV_PREFIX
        //            #include "shaders/multiview/noop_frag.spv"
        //        SPV_SUFFIX;
        //} else {
            vertexSPIRV =
                SPV_PREFIX
                    #include "shaders/visibilityMask_vert.spv"
                SPV_SUFFIX;
            fragmentSPIRV =
                SPV_PREFIX
                    #include "shaders/noop_frag.spv"
                SPV_SUFFIX;
        //}

        if (vertexSPIRV.empty()) {
            Log::Write(Log::Level::Error, "Failed to compile visiblity mask vertex shader");
            return false;
        }
        if (fragmentSPIRV.empty()) {
            Log::Write(Log::Level::Error, "Failed to compile visiblity mask vertex shader");
            return false;
        }

        m_visibilityMask.shaderProgram.Init(m_vkCtx.device);
        m_visibilityMask.shaderProgram.LoadVertexShader(vertexSPIRV);
        m_visibilityMask.shaderProgram.LoadFragmentShader(fragmentSPIRV);
        return m_visibilityMask.shaderProgram.AllLoaded();
    }

    bool CreateVisibilityMaskRenderPass() {
        if (!m_visibilityMaskEnabled)// || m_swapchainImageContexts.empty())
            return false;
        if (m_visibilityMask.pass != VK_NULL_HANDLE)
            return true;

        //const auto& swapChainInfo = m_swapchainImageContexts.back();        
        //const bool isMultiView = swapChainInfo.arraySize > 1;

        //// Subpass dependencies for layout transitions
        //constexpr static const std::array<const VkSubpassDependency, 1> dependencies = {
        //    VkSubpassDependency {
        //        .srcSubpass = VK_SUBPASS_EXTERNAL,
        //        .dstSubpass = 0,
        //        .srcStageMask    = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        //        .dstStageMask    = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
        //        .srcAccessMask   = VK_ACCESS_MEMORY_READ_BIT,
        //        .dstAccessMask   = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        //        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT
        //    },
        //};
        //constexpr static const std::uint32_t viewMask = 0b00000011;
        //constexpr static const std::uint32_t correlationMask = 0b00000011;
        //constexpr static const VkRenderPassMultiviewCreateInfoKHR renderPassMultiviewCI = {
        //    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO_KHR,
        //    .pNext = nullptr,
        //    .subpassCount = 1,
        //    .pViewMasks = &viewMask,
        //    .correlationMaskCount = 1,
        //    .pCorrelationMasks = &correlationMask,
        //};
        constexpr const VkAttachmentReference colorRef = {
            .attachment = VK_ATTACHMENT_UNUSED,
            .layout = VK_IMAGE_LAYOUT_UNDEFINED
        };
        constexpr const VkAttachmentReference depthRef = {
            .attachment = 0,
            .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        };
        const VkSubpassDescription subpass = {
            .flags = 0,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &colorRef,
            .pDepthStencilAttachment = &depthRef
        };
        const std::array<VkAttachmentDescription, 1> at = {
            VkAttachmentDescription {
                .format         = VK_FORMAT_D32_SFLOAT_S8_UINT,
                .samples        = VK_SAMPLE_COUNT_1_BIT,
                .loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .storeOp        = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
                .initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED,
                .finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            }
        };
        VkRenderPassCreateInfo rpInfo{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .pNext = nullptr, //isMultiView ? &renderPassMultiviewCI : nullptr,
            .attachmentCount = (uint32_t)at.size(),
            .pAttachments = at.data(),
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = 0, //isMultiView ? (std::uint32_t)dependencies.size() : 0,
            .pDependencies = nullptr, // isMultiView ? dependencies.data() : nullptr
        };
        m_visibilityMask.pass = VK_NULL_HANDLE;
        if (vkCreateRenderPass(m_vkCtx.device, &rpInfo, nullptr, &m_visibilityMask.pass) != VK_SUCCESS) {
            Log::Write(Log::Level::Error, "Failed to create visibility mask render pass");
            return false;
        }
        Log::Write(Log::Level::Verbose, "Visibility mask render pass created.");
        return m_visibilityMask.pass != VK_NULL_HANDLE;
    }

    bool CreateVisibilityMaskPipeline() {
        if (!m_visibilityMaskEnabled)
            return false;
        if (m_visibilityMask.pipe != VK_NULL_HANDLE) {
            assert(m_visibilityMask.pipeLayout != VK_NULL_HANDLE);
            assert(m_visibilityMask.pipe != VK_NULL_HANDLE);
            assert(m_visibilityMask.shaderProgram.AllLoaded());
            return true;
        }

        if (m_swapchainImageContexts.empty()) {
            Log::Write(Log::Level::Error, "Failed to create visibility mask pipeline, No swapchain image contexts available, ");
            return false;
        }

        if (!CreateVisiblityMaskShaders())
            return false;
        if (!CreateVisibilityMaskRenderPass())
            return false;

        assert(m_swapchainImageContexts.size() > 0);
        const auto& swapChainInfo = m_swapchainImageContexts.back();
        const auto& size = swapChainInfo.size;
        //const bool isMultiView = swapChainInfo.arraySize > 1;

        if (m_visibilityMask.pipeLayout == VK_NULL_HANDLE) {
            static_assert(sizeof(MultiViewProjectionUniform) <= 128);
            static_assert(sizeof(ViewProjectionUniform) <= 128);
            // MVP matrix is a push_constant
            const VkPushConstantRange pcr = {
                .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
                .offset = 0,
                .size = (std::uint32_t)sizeof(ViewProjectionUniform), //(isMultiView ? sizeof(MultiViewProjectionUniform) : sizeof(ViewProjectionUniform)),
            };
            const VkPipelineLayoutCreateInfo pipelineLayoutInfo = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pcr
            };
            if (vkCreatePipelineLayout(m_vkCtx.device, &pipelineLayoutInfo, nullptr, &m_visibilityMask.pipeLayout) != VK_SUCCESS ||
                m_visibilityMask.pipeLayout == VK_NULL_HANDLE) {
                Log::Write(Log::Level::Error, "Failed to create pipeline layout for visibility mask rendering");
                return false;
            }
            Log::Write(Log::Level::Verbose, "Created pipeline layout for visibility mask rendering");
        }
        assert(m_visibilityMask.pipeLayout != VK_NULL_HANDLE);

        const auto& vb = m_visibilityMask.vertexBuffer[0];
        VkPipelineVertexInputStateCreateInfo vertexInputInfo = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .pNext = nullptr,
            .vertexBindingDescriptionCount = 1u,
            .pVertexBindingDescriptions = &vb.bindDesc,
            .vertexAttributeDescriptionCount = (uint32_t)vb.attrDesc.size(),
            .pVertexAttributeDescriptions = vb.attrDesc.data(),
        };
        constexpr const VkPipelineInputAssemblyStateCreateInfo inputAssembly = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .pNext = nullptr,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            .primitiveRestartEnable = VK_FALSE
        };
        const VkRect2D scissor = { {0, 0}, size };
#if defined(ORIGIN_BOTTOM_LEFT)
        // Flipped view so origin is bottom-left like GL (requires VK_KHR_maintenance1)
        const VkViewport viewport = { 0.0f, (float)size.height, (float)size.width, -(float)size.height, 0.0f, 1.0f };
#else
        // Will invert y after projection
        const VkViewport viewport = { 0.0f, 0.0f, (float)size.width, (float)size.height, 0.0f, 1.0f };
#endif
        const VkPipelineViewportStateCreateInfo viewportState = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .pNext = nullptr,
            .viewportCount = 1,
            .pViewports = &viewport,
            .scissorCount = 1,
            .pScissors = &scissor,
        };
        constexpr const VkPipelineRasterizationStateCreateInfo rasterizer = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .pNext = nullptr,
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
            .lineWidth = 1.0f,                        
        };
        constexpr const VkPipelineMultisampleStateCreateInfo multisampling = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
            .sampleShadingEnable = VK_FALSE,
            .minSampleShading = 0.0f,
            .pSampleMask = nullptr,
            .alphaToCoverageEnable = VK_FALSE,
            .alphaToOneEnable = VK_FALSE,
        };
        constexpr const VkStencilOpState stencilOpState = {
            .failOp = VK_STENCIL_OP_KEEP,
            .passOp = VK_STENCIL_OP_REPLACE,
            .depthFailOp = VK_STENCIL_OP_KEEP,
            .compareOp = VK_COMPARE_OP_ALWAYS,
            .compareMask = 0xFF,
            .writeMask = 0xFF,
            .reference = 1,
        };
        constexpr const VkPipelineDepthStencilStateCreateInfo depthStencil = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .pNext = nullptr,
            .depthTestEnable = VK_FALSE,
            .depthWriteEnable = VK_FALSE,
            .depthCompareOp = VK_COMPARE_OP_ALWAYS,
            .depthBoundsTestEnable = VK_FALSE,
            .stencilTestEnable = VK_TRUE,
            .front = stencilOpState,
            .back = stencilOpState,
            .minDepthBounds = 0.0f,
            .maxDepthBounds = 1.0f,
        };
        constexpr const VkPipelineColorBlendAttachmentState colorBlendAttachment = {
            .blendEnable = VK_FALSE,
            .colorWriteMask = 0x0,
        };
        /*constexpr*/ const VkPipelineColorBlendStateCreateInfo colorBlending = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .pNext = nullptr,
            .logicOpEnable = VK_FALSE,
            .logicOp = VK_LOGIC_OP_NO_OP,
            .attachmentCount = 1,
            .pAttachments = &colorBlendAttachment,
        };
        const std::array<VkPipelineShaderStageCreateInfo,2> shaderStages = {
            VkPipelineShaderStageCreateInfo {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = m_visibilityMask.shaderProgram.shaderInfo[0].module,
                .pName = "main",
            },
            VkPipelineShaderStageCreateInfo {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = m_visibilityMask.shaderProgram.shaderInfo[1].module,
                .pName = "main",
            },
        };
        const VkGraphicsPipelineCreateInfo pipelineInfo = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .stageCount = (std::uint32_t)shaderStages.size(),
            .pStages = shaderStages.data(),
            .pVertexInputState = &vertexInputInfo,
            .pInputAssemblyState = &inputAssembly,
            .pViewportState = &viewportState,
            .pRasterizationState = &rasterizer,
            .pMultisampleState = &multisampling,
            .pDepthStencilState = &depthStencil,
            .pColorBlendState = &colorBlending,
            .layout = m_visibilityMask.pipeLayout,
            .renderPass = m_visibilityMask.pass,
            .subpass = 0,
        };
        if (vkCreateGraphicsPipelines(m_vkCtx.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &m_visibilityMask.pipe) != VK_SUCCESS) {
            Log::Write(Log::Level::Error, "Failed to create graphics pipeline for visibility mask rendering");
            return false;
        }
        Log::Write(Log::Level::Verbose, "Visibility mask pipeline created.");
        return true;
    }

    virtual bool SetVisibilityMask(uint32_t viewIndex, const struct XrVisibilityMaskKHR& visibilityMask) override {

        if (visibilityMask.vertexCountOutput == 0 ||
            visibilityMask.indexCountOutput == 0 ||
            visibilityMask.vertices == nullptr ||
            visibilityMask.indices == nullptr) {
            return false;
        }

        if (!m_visibilityMaskEnabled) {
            Log::Write(Log::Level::Warning, "Attempting to set a visibility mask when not enabled.");
            return false;
        }

        auto& visMaskBuffer = m_visibilityMask.vertexBuffer[viewIndex];

        if (visibilityMask.vertexCountOutput > visMaskBuffer.count.vtx ||
            visibilityMask.indexCountOutput > visMaskBuffer.count.idx) {
            visMaskBuffer.Clear();
            visMaskBuffer.Init(m_vkCtx.device, &m_memAllocator, { {0, 0, VK_FORMAT_R32G32_SFLOAT, 0} });
            if (!visMaskBuffer.Create(visibilityMask.indexCountOutput, visibilityMask.vertexCountOutput)) {
                Log::Write(Log::Level::Error, "Failed to create visibility mask vertex buffer.");
                return false;
            }
        }

        visMaskBuffer.UpdateIndices(visibilityMask.indices, visibilityMask.indexCountOutput, 0);
        visMaskBuffer.UpdateVertices(visibilityMask.vertices, visibilityMask.vertexCountOutput, 0);

        if (!CreateVisibilityMaskPipeline()) {
            visMaskBuffer.Clear();
            Log::Write(Log::Level::Error, "Failed to create visibility mask pipeline.");
            return false;
        }

        m_visibilityMask.isDirty = true;
        Log::Write(Log::Level::Info, "Visibility mask updated.");
        return true;
    }

    virtual const ALXR::Vk::VkContext* GetVkContext() const override {
        return &m_vkCtx;
    }

    virtual void LockQueue(const QueueIndex& queueIndex) override {
        const auto queueItr = m_queueFamilyMutexMap.find(queueIndex);
        if (queueItr == m_queueFamilyMutexMap.end())
            return;
        queueItr->second.lock();
    }

    virtual void UnlockQueue(const QueueIndex& queueIndex) override {
        const auto queueItr = m_queueFamilyMutexMap.find(queueIndex);
        if (queueItr == m_queueFamilyMutexMap.end())
            return;
        queueItr->second.unlock();
    }

    virtual void SetAVHWFramesContext(AVHWFramesContext* hwFrameCtx) override {
#if XR_USE_DECODER_FFMPEG
        m_avhwctx = hwFrameCtx;
#endif
    }
    
    virtual ~VulkanGraphicsPlugin() override {
        ClearImageDescriptorSets();

        if (m_vkDebugUtilsMessenger != VK_NULL_HANDLE) {
            if (m_vkDestroyDebugUtilsMessengerEXT)
                m_vkDestroyDebugUtilsMessengerEXT(m_vkCtx.instance, m_vkDebugUtilsMessenger, nullptr);
        }
        Log::Write(Log::Level::Verbose, "VulkanGraphicsPlugin destroyed.");
    }

#include "cuda/vulkancuda_interop.inl"

   protected:
    XrGraphicsBindingVulkan2KHR m_graphicsBinding{
        .type = XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR,
        .next = nullptr,
        .instance= VK_NULL_HANDLE,
        .physicalDevice = VK_NULL_HANDLE,
        .device = VK_NULL_HANDLE,
        .queueFamilyIndex = 0,
        .queueIndex = 0,
    };
    std::list<SwapchainImageContext> m_swapchainImageContexts;
    std::map<const XrSwapchainImageBaseHeader*, SwapchainImageContext*> m_swapchainImageContextMap;

    ALXR::Vk::VkContext m_vkCtx{};

    struct QueueData final {
        QueueIndex queueIndex;
        VkQueue queue{ VK_NULL_HANDLE };
        constexpr std::uint32_t FamilyIndex() const noexcept { return queueIndex.queueFamilyIndex; }
        constexpr std::uint32_t Index() const noexcept { return queueIndex.queueIndex; }
        constexpr bool IsValid() const { return queue != VK_NULL_HANDLE; }
    };
    QueueData m_graphicsQueue = {
        .queueIndex = {0, 0},
    };

    struct QueueIndexHash final {
        std::size_t operator()(const QueueIndex& key) const noexcept {
            return HashCombineAll(key.queueFamilyIndex, key.queueIndex);
        }
    };
    using QueueFamilyMutexMap = std::unordered_map<QueueIndex, std::mutex, QueueIndexHash>;
    mutable QueueFamilyMutexMap m_queueFamilyMutexMap;

    std::mutex& QueueMutex(const QueueData& qd) const {
        assert(m_queueFamilyMutexMap.find(qd.queueIndex) != m_queueFamilyMutexMap.end());
        return m_queueFamilyMutexMap[qd.queueIndex];
    }
    
    MemoryAllocator m_memAllocator{};
    ShaderProgram m_shaderProgram{};
    CmdBuffer m_cmdBuffer{};
    PipelineLayout m_pipelineLayout{};
    VertexBuffer<Geometry::Vertex> m_drawBuffer{};
    bool m_isMultiViewSupported = false;

    struct VisibilityMaskData final {
        using MaskVB = VertexBuffer<XrVector2f>;
        std::array<MaskVB,2> vertexBuffer{};
        VkRenderPass         pass{VK_NULL_HANDLE};
        ShaderProgram        shaderProgram{};
        VkPipelineLayout     pipeLayout{VK_NULL_HANDLE};
        VkPipeline           pipe{VK_NULL_HANDLE};
        std::atomic_bool     isDirty{false};
    } m_visibilityMask;
    bool m_visibilityMaskEnabled = false;

// BEGIN VIDEO STREAM DATA /////////////////////////////////////////////////////////////
    std::array<std::uint8_t, VK_UUID_SIZE> m_vkDeviceUUID{};
    std::array<std::uint8_t, 8> m_vkDeviceLUID{};

#if defined(XR_USE_GRAPHICS_API_D3D11)
    Microsoft::WRL::ComPtr<ID3D11Device>        m_d3d11vaDevice{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3d11vaDeviceCtx{};
#endif

    QueueData m_cpyTransferQueue = {
        .queueIndex = {0, 0},
    };

    VkDescriptorPool m_descriptorPool{ VK_NULL_HANDLE };
#if 1 //def XR_USE_PLATFORM_ANDROID
    std::vector<VkDescriptorSet> m_descriptorSets{};
    std::size_t m_DescriptorSetSlot = 0;
#endif

    CmdBuffer m_videoCpyCmdBuffer{};
    
    using VideoShaderList = std::array<ShaderProgram, size_t(PassthroughMode::TypeCount)>;
    using VideoShaderMap  = std::array<VideoShaderList, size_t(VideoFragShaderType::TypeCount)>;
    VideoShaderMap m_videoShaders {};
    
    PipelineLayout m_videoStreamLayout{};
    using PipelineList = std::array<Pipeline, size_t(PassthroughMode::TypeCount)>;
    PipelineList m_videoStreamPipelines{};
    bool m_enableSRGBLinearize = true;

    using FoveatedDecodeParamsPtr = std::shared_ptr<ALXR::FoveatedDecodeParams>;
    FoveatedDecodeParamsPtr m_fovDecodeParams{};

    XrVector3f m_maskModeKeyColor = { 0.01f, 0.01f, 0.01f };
    float      m_maskModeAlpha = 0.3f;
    float      m_blendModeAlpha = 0.6f;

    bool m_cmdBufferWaitNextFrame = true;

    constexpr static const std::size_t VideoTexCount = 2;

#ifndef XR_USE_PLATFORM_ANDROID
    SemaphoreTimeline m_texRendereComplete{};
    SemaphoreTimeline m_texCopy{};
#endif

#if defined(XR_USE_GRAPHICS_API_D3D11)
    using ID3D11Texture2DPtr = Microsoft::WRL::ComPtr<ID3D11Texture2D>;
#endif

#if XR_USE_DECODER_FFMPEG
    AVHWFramesContext* m_avhwctx{ nullptr };
#endif

    struct VideoTexture {

        Texture texture{};

        VkBuffer stagingBuffer{ VK_NULL_HANDLE };
        VkDeviceMemory stagingBufferMemory{ VK_NULL_HANDLE };
        VkDeviceSize stagingBufferSize {0};

        VkImageView imageView{ VK_NULL_HANDLE };

#if XR_USE_DECODER_FFMPEG
        AVFramePtr avFrame{};
        inline AVVkFrame* GetAVVkFrame() const noexcept {
            return reinterpret_cast<AVVkFrame*>(avFrame->data[0]);
        }
#endif

#if defined(XR_USE_GRAPHICS_API_D3D11)
        ID3D11Texture2DPtr d3d11vaSharedTexture{};
        HANDLE        sharedHandle{};
#endif

#ifdef XR_USE_PLATFORM_ANDROID
        AImage* ndkImage = nullptr;
#endif
        std::uint64_t frameIndex = std::uint64_t(-1);
        std::size_t width = 0;
        std::size_t height = 0;
        VkFormat    format = VK_FORMAT_UNDEFINED;

        VkDescriptorSet descriptorSet{ VK_NULL_HANDLE };

        inline VideoTexture() noexcept = default;
        inline ~VideoTexture() noexcept {
            Clear();
        }

        inline VideoTexture(VideoTexture&& other) noexcept
        : VideoTexture()
        {
            texture = std::move(other.texture);
            std::swap(stagingBuffer, other.stagingBuffer);
            std::swap(stagingBufferMemory, other.stagingBufferMemory);
            std::swap(stagingBufferSize, other.stagingBufferSize);
            std::swap(imageView, other.imageView);
            std::swap(frameIndex, other.frameIndex);
            std::swap(width, other.width);
            std::swap(height, other.height);
            std::swap(format, other.format);
            std::swap(descriptorSet, other.descriptorSet);
#if defined(XR_USE_GRAPHICS_API_D3D11)
            d3d11vaSharedTexture.Swap(other.d3d11vaSharedTexture);
            std::swap(sharedHandle, other.sharedHandle);
#endif
#ifdef XR_USE_PLATFORM_ANDROID
            std::swap(ndkImage, other.ndkImage);
#endif
#if XR_USE_DECODER_FFMPEG
            std::swap(avFrame, other.avFrame);
#endif
        }

        inline VideoTexture& operator=(VideoTexture&& other) noexcept
        {
            if (this == &other)
                return *this;
            Clear();
            texture = std::move(other.texture);
            std::swap(stagingBuffer, other.stagingBuffer);
            std::swap(stagingBufferMemory, other.stagingBufferMemory);
            std::swap(stagingBufferSize, other.stagingBufferSize);
            std::swap(imageView, other.imageView);
            std::swap(frameIndex, other.frameIndex);
            std::swap(width, other.width);
            std::swap(height, other.height);
            std::swap(format, other.format);
            std::swap(descriptorSet, other.descriptorSet);
#if defined(XR_USE_GRAPHICS_API_D3D11)
            d3d11vaSharedTexture.Swap(other.d3d11vaSharedTexture);
            std::swap(sharedHandle, other.sharedHandle);
#endif
#ifdef XR_USE_PLATFORM_ANDROID
            std::swap(ndkImage, other.ndkImage);
#endif
#if XR_USE_DECODER_FFMPEG
            std::swap(avFrame, other.avFrame);
#endif
            return *this;
        }

        inline VideoTexture(const VideoTexture&) noexcept = delete;
        inline VideoTexture& operator=(const VideoTexture&) noexcept = delete;

        void Clear()
        {
#if defined(XR_USE_GRAPHICS_API_D3D11)
            d3d11vaSharedTexture.Reset();
            sharedHandle = 0;
#endif
            if (texture.m_vkCtx && texture.m_vkCtx->device != VK_NULL_HANDLE)
            {
                const auto vkDevice = texture.m_vkCtx->device;
                if (stagingBuffer != VK_NULL_HANDLE) {
                    vkDestroyBuffer(vkDevice, stagingBuffer, nullptr);
                }
                if (stagingBufferMemory != VK_NULL_HANDLE) {
                    vkFreeMemory(vkDevice, stagingBufferMemory, nullptr);
                }
                if (imageView != VK_NULL_HANDLE) {
                    vkDestroyImageView(vkDevice, imageView, nullptr);
                }
            }
            stagingBuffer = VK_NULL_HANDLE;
            stagingBufferMemory = VK_NULL_HANDLE;
            stagingBufferSize = 0;
            imageView = VK_NULL_HANDLE;
            texture.Clear();
            frameIndex = std::uint64_t(-1);
            width = 0;
            height = 0;
            format = VK_FORMAT_UNDEFINED;
            descriptorSet = VK_NULL_HANDLE;
#ifdef XR_USE_PLATFORM_ANDROID
            if (ndkImage != nullptr) {
                //Log::Write(Log::Level::Info, "Deleteing AImage!!!");
                AImage_delete(ndkImage);
            }
            ndkImage = nullptr;
#endif
#if XR_USE_DECODER_FFMPEG
            avFrame.reset();
#endif
        }

        inline bool IsValid() const {
            return texture.IsValid();
        }

        constexpr inline std::size_t StagingBufferSize() const
        {
            return VulkanGraphicsPlugin::StagingBufferSize(width, height, format);
        }

        inline VkSemaphore TimelineSemaphore() const {
#if XR_USE_DECODER_FFMPEG
            if (!IsValid()) return VK_NULL_HANDLE;
            return GetAVVkFrame()->sem[0];
#else
            return VK_NULL_HANDLE;
#endif
        }

        inline std::uint64_t* SemaphoreValue() {
#if XR_USE_DECODER_FFMPEG
            if (!IsValid()) return nullptr;
            return &GetAVVkFrame()->sem_value[0];
#else
            return nullptr;
#endif
        }

        inline void TransitionLayout(CmdBuffer& cmdBuffer, const VkImageLayout newLayout,
            const uint32_t srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            const uint32_t dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED)
        {
            texture.TransitionLayout(
                cmdBuffer,
                newLayout,
                srcQueueFamilyIndex,
                dstQueueFamilyIndex
            );
#if XR_USE_DECODER_FFMPEG
            if (auto avVKFrame = GetAVVkFrame()) {
                avVKFrame->layout[0] = newLayout;
            }
#endif
        }

    };

    inline void LockAVVkFrame(const VideoTexture& vt) {
#if XR_USE_DECODER_FFMPEG
        if (auto avVkFrame = vt.GetAVVkFrame()) {
            if (auto vkFramesCtx = (AVVulkanFramesContext*)m_avhwctx->hwctx) {
                vkFramesCtx->lock_frame(m_avhwctx, avVkFrame);
            }
        }
#endif
    }

    inline void UnlockAVVkFrame(const VideoTexture& vt) {
#if XR_USE_DECODER_FFMPEG
        if (auto avVkFrame = vt.GetAVVkFrame()) {
            if (auto vkFramesCtx = (AVVulkanFramesContext*)m_avhwctx->hwctx) {
                vkFramesCtx->unlock_frame(m_avhwctx, avVkFrame);
            }
        }
#endif
    }

    void SetVideoTextureBindings(VideoTexture& vidTex) {
        assert(m_vkCtx.device != VK_NULL_HANDLE && m_descriptorPool != VK_NULL_HANDLE);
        assert(m_videoStreamLayout.descriptorSetLayout != VK_NULL_HANDLE);
        assert(vidTex.IsValid());

        const VkDescriptorSetAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .pNext = nullptr,
            .descriptorPool = m_descriptorPool,
            .descriptorSetCount = 1,
            .pSetLayouts = &m_videoStreamLayout.descriptorSetLayout
        };
        CHECK_VKCMD(vkAllocateDescriptorSets(m_vkCtx.device, &allocInfo, &vidTex.descriptorSet));

        const VkDescriptorImageInfo imageInfo{
            .sampler = m_videoStreamLayout.textureSampler,
            .imageView = vidTex.imageView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        };
        const std::array<VkWriteDescriptorSet, 1> descriptorWrites{
            VkWriteDescriptorSet {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = vidTex.descriptorSet,
                .dstBinding = 0,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &imageInfo,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr
            }
        };
        vkUpdateDescriptorSets(m_vkCtx.device, static_cast<uint32_t>(descriptorWrites.size()), descriptorWrites.data(), 0, nullptr);
    }

    static_assert(VideoTexCount >= 2);
    std::array<VideoTexture, VideoTexCount>  m_videoTextures{};
    std::atomic<std::size_t>            m_currentVideoTex{ 0 },
                                        m_renderTex{ std::size_t(-1) };

#if 0 //ndef XR_USE_PLATFORM_ANDROID
    std::size_t m_lastTexIndex = std::size_t(-1);
    std::size_t textureIdx = std::size_t(-1);
#else
    enum VidTextureIndex : std::size_t {
        Current,
        DeferredDelete
    };
    using VideoTextureQueue = moodycamel::BlockingReaderWriterCircularBuffer<VideoTexture>;
    VideoTextureQueue m_videoTexQueue{ VideoQueueSize };
#endif

    static_assert(XR_ENVIRONMENT_BLEND_MODE_OPAQUE == 1);
    std::size_t m_clearColorIndex{ (XR_ENVIRONMENT_BLEND_MODE_OPAQUE - 1) };
    
    bool m_noServerFramerateLock = false;
    bool m_noFrameSkip = false;
    bool m_noMultiview = false;

// END VIDEO STREAM DATA /////////////////////////////////////////////////////////////

    PFN_vkDestroyDebugUtilsMessengerEXT m_vkDestroyDebugUtilsMessengerEXT{nullptr};
    PFN_vkSetDebugUtilsObjectNameEXT m_vkSetDebugUtilsObjectNameEXT{ nullptr };
    VkDebugUtilsMessengerEXT m_vkDebugUtilsMessenger{VK_NULL_HANDLE};

    struct VkUnknownType {};
#define LIST_VK_OBJECT_TYPES_BASE(_)                 \
    _(UNKNOWN, VkUnknownType)                        \
    _(INSTANCE, VkInstance)                          \
    _(PHYSICAL_DEVICE, VkPhysicalDevice)             \
    _(DEVICE, VkDevice)                              \
    _(QUEUE, VkQueue)                                \
    _(SEMAPHORE, VkSemaphore)                        \
    _(COMMAND_BUFFER, VkCommandBuffer)               \
    _(FENCE, VkFence)                                \
    _(DEVICE_MEMORY, VkDeviceMemory)                 \
    _(BUFFER, VkBuffer)                              \
    _(IMAGE, VkImage)                                \
    _(EVENT, VkEvent)                                \
    _(QUERY_POOL, VkQueryPool)                       \
    _(BUFFER_VIEW, VkBufferView)                     \
    _(IMAGE_VIEW, VkImageView)                       \
    _(SHADER_MODULE, VkShaderModule)                 \
    _(PIPELINE_CACHE, VkPipelineCache)               \
    _(PIPELINE_LAYOUT, VkPipelineLayout)             \
    _(RENDER_PASS, VkRenderPass)                     \
    _(PIPELINE, VkPipeline)                          \
    _(DESCRIPTOR_SET_LAYOUT, VkDescriptorSetLayout)  \
    _(SAMPLER, VkSampler)                            \
    _(DESCRIPTOR_POOL, VkDescriptorPool)             \
    _(DESCRIPTOR_SET, VkDescriptorSet)               \
    _(FRAMEBUFFER, VkFramebuffer)                    \
    _(COMMAND_POOL, VkCommandPool)

#define LIST_VK_OBJECT_TYPES_1_1(_)                                      \
    LIST_VK_OBJECT_TYPES_BASE(_)                                         \
    _(SAMPLER_YCBCR_CONVERSION, VkSamplerYcbcrConversion)                \
    _(DESCRIPTOR_UPDATE_TEMPLATE, VkDescriptorUpdateTemplate)            \
    _(SURFACE_KHR, VkSurfaceKHR)                                         \
    _(SWAPCHAIN_KHR, VkSwapchainKHR)                                     \
    _(DISPLAY_KHR, VkDisplayKHR)                                         \
    _(DISPLAY_MODE_KHR, VkDisplayModeKHR)                                \
    _(DEBUG_REPORT_CALLBACK_EXT, VkDebugReportCallbackEXT)               \
    _(DEBUG_UTILS_MESSENGER_EXT, VkDebugUtilsMessengerEXT)               \
    _(VALIDATION_CACHE_EXT, VkValidationCacheEXT)                        \
    _(ACCELERATION_STRUCTURE_NV, VkAccelerationStructureNV)              \
    _(PERFORMANCE_CONFIGURATION_INTEL, VkPerformanceConfigurationINTEL)  \
    _(DESCRIPTOR_UPDATE_TEMPLATE_KHR, VkDescriptorUpdateTemplateKHR)
    // _(OBJECT_TABLE_NVX, void*)                                        \
    // _(INDIRECT_COMMANDS_LAYOUT_NVX, void*)                            \

#define LIST_VK_OBJECT_TYPES_1_2(_)                                      \
    LIST_VK_OBJECT_TYPES_BASE(_)                                         \
    _(SAMPLER_YCBCR_CONVERSION, VkSamplerYcbcrConversion)                \
    _(DESCRIPTOR_UPDATE_TEMPLATE, VkDescriptorUpdateTemplate)            \
    _(SURFACE_KHR, VkSurfaceKHR)                                         \
    _(SWAPCHAIN_KHR, VkSwapchainKHR)                                     \
    _(DISPLAY_KHR, VkDisplayKHR)                                         \
    _(DISPLAY_MODE_KHR, VkDisplayModeKHR)                                \
    _(DEBUG_REPORT_CALLBACK_EXT, VkDebugReportCallbackEXT)               \
    _(CU_MODULE_NVX, VkCuModuleNVX)                                      \
    _(CU_FUNCTION_NVX, VkCuFunctionNVX)                                  \
    _(DEBUG_UTILS_MESSENGER_EXT, VkDebugUtilsMessengerEXT)               \
    _(ACCELERATION_STRUCTURE_KHR, VkAccelerationStructureKHR)            \
    _(VALIDATION_CACHE_EXT, VkValidationCacheEXT)                        \
    _(ACCELERATION_STRUCTURE_NV, VkAccelerationStructureNV)              \
    _(PERFORMANCE_CONFIGURATION_INTEL, VkPerformanceConfigurationINTEL)  \
    _(DEFERRED_OPERATION_KHR, VkDeferredOperationKHR)                    \
    _(INDIRECT_COMMANDS_LAYOUT_NV, VkIndirectCommandsLayoutNV)           \
    _(PRIVATE_DATA_SLOT_EXT, VkPrivateDataSlotEXT)                       \
    // _(BUFFER_COLLECTION_FUCHSIA, VkBufferCollectionFUCHSIA)

#define LIST_VK_OBJECT_TYPES_1_3(_)                                      \
    LIST_VK_OBJECT_TYPES_BASE(_)                                         \
    _(SAMPLER_YCBCR_CONVERSION, VkSamplerYcbcrConversion)                \
    _(DESCRIPTOR_UPDATE_TEMPLATE, VkDescriptorUpdateTemplate)            \
    _(PRIVATE_DATA_SLOT, VkPrivateDataSlot)                              \
    _(SURFACE_KHR, VkSurfaceKHR)                                         \
    _(SWAPCHAIN_KHR, VkSwapchainKHR)                                     \
    _(DISPLAY_KHR, VkDisplayKHR)                                         \
    _(DISPLAY_MODE_KHR, VkDisplayModeKHR)                                \
    _(DEBUG_REPORT_CALLBACK_EXT, VkDebugReportCallbackEXT)               \
    _(VIDEO_SESSION_KHR, VkVideoSessionKHR)                              \
    _(VIDEO_SESSION_PARAMETERS_KHR, VkVideoSessionParametersKHR)         \
    _(CU_MODULE_NVX, VkCuModuleNVX)                                      \
    _(CU_FUNCTION_NVX, VkCuFunctionNVX)                                  \
    _(DEBUG_UTILS_MESSENGER_EXT, VkDebugUtilsMessengerEXT)               \
    _(ACCELERATION_STRUCTURE_KHR, VkAccelerationStructureKHR)            \
    _(VALIDATION_CACHE_EXT, VkValidationCacheEXT)                        \
    _(ACCELERATION_STRUCTURE_NV, VkAccelerationStructureNV)              \
    _(PERFORMANCE_CONFIGURATION_INTEL, VkPerformanceConfigurationINTEL)  \
    _(DEFERRED_OPERATION_KHR, VkDeferredOperationKHR)                    \
    _(INDIRECT_COMMANDS_LAYOUT_NV, VkIndirectCommandsLayoutNV)           \
    _(MICROMAP_EXT, VkMicromapEXT)                                       \
    _(OPTICAL_FLOW_SESSION_NV, VkOpticalFlowSessionNV)                   \
    _(SHADER_EXT, VkShaderEXT)                                           \
    _(PIPELINE_BINARY_KHR, VkPipelineBinaryKHR)                          \
    _(INDIRECT_COMMANDS_LAYOUT_EXT, VkIndirectCommandsLayoutEXT)         \
    _(INDIRECT_EXECUTION_SET_EXT, VkIndirectExecutionSetEXT)
    // _(BUFFER_COLLECTION_FUCHSIA, VkBufferCollectionFUCHSIA)

#if defined(VK_API_VERSION_1_3) && (VK_VERSION_1_3 > 0)
    #define LIST_VK_OBJECT_TYPES(_) LIST_VK_OBJECT_TYPES_1_3(_)
#elif defined(VK_API_VERSION_1_2) && (VK_VERSION_1_2 > 0)
    #define LIST_VK_OBJECT_TYPES(_) LIST_VK_OBJECT_TYPES_1_2(_)
#elif defined(VK_API_VERSION_1_1) && (VK_VERSION_1_1 > 0)
    #define LIST_VK_OBJECT_TYPES(_) LIST_VK_OBJECT_TYPES_1_2(_)
#else
    #error "Vulkan versions below 1.1 are not supported!"
#endif

#define MK_TO_VK_OBJECT_TYPE_FN(objName, vkHandleT) \
    static constexpr VkObjectType ToVkObjectType(const vkHandleT) { return VK_OBJECT_TYPE_##objName; }
    LIST_VK_OBJECT_TYPES(MK_TO_VK_OBJECT_TYPE_FN)
#undef MK_TO_VK_OBJECT_TYPE_FN

    static std::string vkObjectTypeToString(VkObjectType objectType) {
        switch (objectType) {
#define MK_OBJECT_TYPE_CASE(name, _)  \
        case VK_OBJECT_TYPE_##name:   \
            return #name;
        LIST_VK_OBJECT_TYPES(MK_OBJECT_TYPE_CASE)
#undef MK_OBJECT_TYPE_CASE
        default: return "UNKNOWN-TYPE";
        }
    }

    template < typename VkObjectHandleT >
    VkResult SetVkObjectName(VkObjectHandleT vkObjectHandle, const char* objName) {
        if (!m_vkCtx.IsValid() || m_vkSetDebugUtilsObjectNameEXT == nullptr)
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        if (objName == nullptr || vkObjectHandle == VK_NULL_HANDLE)
            return VK_ERROR_NOT_PERMITTED;
        const auto vkObjectType = ToVkObjectType(vkObjectHandle);
        if (vkObjectType == VK_OBJECT_TYPE_UNKNOWN)
            return VK_ERROR_NOT_PERMITTED;
        const VkDebugUtilsObjectNameInfoEXT nameInfo = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
            .pNext = nullptr,
            .objectType = vkObjectType,
            .objectHandle = (std::uint64_t)vkObjectHandle,
            .pObjectName = objName,
        };
        return m_vkSetDebugUtilsObjectNameEXT(m_vkCtx.device, &nameInfo);
    }

    VkBool32 debugMessage(
        VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        VkDebugUtilsMessageTypeFlagsEXT messageTypes,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData
    ) {
        std::string flagNames;
        Log::Level level = Log::Level::Error;

        if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT) {
            flagNames += "DEBUG:";
            level = Log::Level::Verbose;
        }
        if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT) {
            flagNames += "INFO:";
            level = Log::Level::Info;
        }
        if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
            flagNames += "WARN:";
            level = Log::Level::Warning;
        }
        if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
            flagNames += "ERROR:";
            level = Log::Level::Error;
        }
        if (messageTypes & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT) {
            flagNames += "PERF:";
            level = Log::Level::Warning;
        }

        std::string objName;
        std::uint64_t object = 0;
        if (pCallbackData->objectCount > 0) {
            const auto objectType = pCallbackData->pObjects[0].objectType;
            // skip loader messages about device extensions
            if ((objectType == VK_OBJECT_TYPE_INSTANCE) && (strncmp(pCallbackData->pMessage, "Device Extension:", 17) == 0)) {
                return VK_FALSE;
            }
            objName = vkObjectTypeToString(objectType);
            object = pCallbackData->pObjects[0].objectHandle;
            if (pCallbackData->pObjects[0].pObjectName != nullptr) {
                objName += " " + std::string(pCallbackData->pObjects[0].pObjectName);
            }
        }

        Log::Write(level, Fmt("%s (%s 0x%llx) %s", flagNames.c_str(), objName.c_str(), object, pCallbackData->pMessage));

        return VK_FALSE;
    }

    static VKAPI_ATTR VkBool32 VKAPI_CALL debugMessageThunk(
        VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        VkDebugUtilsMessageTypeFlagsEXT messageTypes,
        const VkDebugUtilsMessengerCallbackDataEXT * pCallbackData,
        void* pUserData
    ) {
        return static_cast<VulkanGraphicsPlugin*>(pUserData)->debugMessage(messageSeverity, messageTypes, pCallbackData);
    }

    virtual XrStructureType GetGraphicsBindingType() const { return XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR; }
    virtual XrStructureType GetSwapchainImageType() const { return XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR; }

    virtual XrResult CreateVulkanInstanceKHR(XrInstance instance, const XrVulkanInstanceCreateInfoKHR* createInfo,
                                             VkInstance* vulkanInstance, VkResult* vulkanResult) {
        PFN_xrCreateVulkanInstanceKHR pfnCreateVulkanInstanceKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrCreateVulkanInstanceKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnCreateVulkanInstanceKHR)));

        return pfnCreateVulkanInstanceKHR(instance, createInfo, vulkanInstance, vulkanResult);
    }

    virtual XrResult CreateVulkanDeviceKHR(XrInstance instance, const XrVulkanDeviceCreateInfoKHR* createInfo,
                                           VkDevice* vulkanDevice, VkResult* vulkanResult) {
        PFN_xrCreateVulkanDeviceKHR pfnCreateVulkanDeviceKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrCreateVulkanDeviceKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnCreateVulkanDeviceKHR)));

        return pfnCreateVulkanDeviceKHR(instance, createInfo, vulkanDevice, vulkanResult);
    }

    virtual XrResult GetVulkanGraphicsDevice2KHR(XrInstance instance, const XrVulkanGraphicsDeviceGetInfoKHR* getInfo,
                                                 VkPhysicalDevice* vulkanPhysicalDevice) {
        PFN_xrGetVulkanGraphicsDevice2KHR pfnGetVulkanGraphicsDevice2KHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsDevice2KHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsDevice2KHR)));

        return pfnGetVulkanGraphicsDevice2KHR(instance, getInfo, vulkanPhysicalDevice);
    }

    virtual XrResult GetVulkanGraphicsRequirements2KHR(XrInstance instance, XrSystemId systemId,
                                                       XrGraphicsRequirementsVulkan2KHR* graphicsRequirements) {
        PFN_xrGetVulkanGraphicsRequirements2KHR pfnGetVulkanGraphicsRequirements2KHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsRequirements2KHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsRequirements2KHR)));

        return pfnGetVulkanGraphicsRequirements2KHR(instance, systemId, graphicsRequirements);
    }
};

// A compatibility class that implements the KHR_vulkan_enable2 functionality on top of KHR_vulkan_enable
struct VulkanGraphicsPluginLegacy final : public VulkanGraphicsPlugin {
    VulkanGraphicsPluginLegacy(const std::shared_ptr<Options>& options, std::shared_ptr<IPlatformPlugin> platformPlugin)
        : VulkanGraphicsPlugin(options, platformPlugin) {
        m_graphicsBinding.type = GetGraphicsBindingType();
    };

    std::vector<std::string> GetInstanceExtensions() const override { return {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME}; }
    virtual XrStructureType GetGraphicsBindingType() const override { return XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR; }
    virtual XrStructureType GetSwapchainImageType() const override { return XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR; }

    virtual XrResult CreateVulkanInstanceKHR(XrInstance instance, const XrVulkanInstanceCreateInfoKHR* createInfo,
                                             VkInstance* vulkanInstance, VkResult* vulkanResult) override {
        PFN_xrGetVulkanInstanceExtensionsKHR pfnGetVulkanInstanceExtensionsKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanInstanceExtensionsKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanInstanceExtensionsKHR)));

        uint32_t extensionNamesSize = 0;
        CHECK_XRCMD(pfnGetVulkanInstanceExtensionsKHR(instance, createInfo->systemId, 0, &extensionNamesSize, nullptr));

        std::vector<char> extensionNames(extensionNamesSize);
        if (extensionNamesSize > 0) {
            CHECK_XRCMD(pfnGetVulkanInstanceExtensionsKHR(instance, createInfo->systemId, extensionNamesSize, &extensionNamesSize,
                &extensionNames[0]));
        }

        {
            // Note: This cannot outlive the extensionNames above, since it's just a collection of views into that string!
            std::vector<const char*> extensions{};
            if (extensionNamesSize > 0) {
                extensions = ParseExtensionString(&extensionNames[0]);
            }

            // Merge the runtime's request with the applications requests
            for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; ++i) {
                extensions.push_back(createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
            }

            VkInstanceCreateInfo instInfo{.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pNext=nullptr};
            memcpy(&instInfo, createInfo->vulkanCreateInfo, sizeof(instInfo));
            instInfo.enabledExtensionCount = (uint32_t)extensions.size();
            instInfo.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();

            auto pfnCreateInstance = (PFN_vkCreateInstance)createInfo->pfnGetInstanceProcAddr(nullptr, "vkCreateInstance");
            *vulkanResult = pfnCreateInstance(&instInfo, createInfo->vulkanAllocator, vulkanInstance);
        }

        return XR_SUCCESS;
    }

    virtual XrResult CreateVulkanDeviceKHR(XrInstance instance, const XrVulkanDeviceCreateInfoKHR* createInfo,
                                           VkDevice* vulkanDevice, VkResult* vulkanResult) override {
        PFN_xrGetVulkanDeviceExtensionsKHR pfnGetVulkanDeviceExtensionsKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanDeviceExtensionsKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanDeviceExtensionsKHR)));

        uint32_t deviceExtensionNamesSize = 0;
        CHECK_XRCMD(pfnGetVulkanDeviceExtensionsKHR(instance, createInfo->systemId, 0, &deviceExtensionNamesSize, nullptr));
        std::vector<char> deviceExtensionNames(deviceExtensionNamesSize);
        if (deviceExtensionNamesSize > 0) {
            CHECK_XRCMD(pfnGetVulkanDeviceExtensionsKHR(instance, createInfo->systemId, deviceExtensionNamesSize,
                &deviceExtensionNamesSize, &deviceExtensionNames[0]));
        }
        {
            // Note: This cannot outlive the extensionNames above, since it's just a collection of views into that string!
            std::vector<const char*> extensions{};
            if (deviceExtensionNamesSize > 0) {
                extensions = ParseExtensionString(&deviceExtensionNames[0]);
            }

            // Merge the runtime's request with the applications requests
            for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; ++i) {
                extensions.push_back(createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
            }

            // NOTE: Calling function's passed XrVulkanDeviceCreateInfoKHR::VkDeviceCreateInfo will be shallo cloned
            //       pointer chains will still refer to parent stack, this is intentional to maintain any extension structures/flags.

            VkDeviceCreateInfo deviceInfo{.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext=nullptr};
            std::memcpy(&deviceInfo, createInfo->vulkanCreateInfo, sizeof(deviceInfo));
            deviceInfo.enabledExtensionCount = (uint32_t)extensions.size();
            deviceInfo.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();

            auto pfnCreateDevice = (PFN_vkCreateDevice)createInfo->pfnGetInstanceProcAddr(m_vkCtx.instance, "vkCreateDevice");
            *vulkanResult = pfnCreateDevice(m_vkCtx.physicalDevice, &deviceInfo, createInfo->vulkanAllocator, vulkanDevice);
        }

        return XR_SUCCESS;
    }

    virtual XrResult GetVulkanGraphicsDevice2KHR(XrInstance instance, const XrVulkanGraphicsDeviceGetInfoKHR* getInfo,
                                                 VkPhysicalDevice* vulkanPhysicalDevice) override {
        PFN_xrGetVulkanGraphicsDeviceKHR pfnGetVulkanGraphicsDeviceKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsDeviceKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsDeviceKHR)));

        if (getInfo->next != nullptr) {
            return XR_ERROR_FEATURE_UNSUPPORTED;
        }

        CHECK_XRCMD(pfnGetVulkanGraphicsDeviceKHR(instance, getInfo->systemId, getInfo->vulkanInstance, vulkanPhysicalDevice));

        return XR_SUCCESS;
    }

    virtual XrResult GetVulkanGraphicsRequirements2KHR(XrInstance instance, XrSystemId systemId,
                                                       XrGraphicsRequirementsVulkan2KHR* graphicsRequirements) override {
        PFN_xrGetVulkanGraphicsRequirementsKHR pfnGetVulkanGraphicsRequirementsKHR = nullptr;
        CHECK_XRCMD(xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsRequirementsKHR",
                                          reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsRequirementsKHR)));

        XrGraphicsRequirementsVulkanKHR legacyRequirements{.type=XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR, .next=nullptr};
        CHECK_XRCMD(pfnGetVulkanGraphicsRequirementsKHR(instance, systemId, &legacyRequirements));

        graphicsRequirements->maxApiVersionSupported = legacyRequirements.maxApiVersionSupported;
        graphicsRequirements->minApiVersionSupported = legacyRequirements.minApiVersionSupported;

        return XR_SUCCESS;
    }
};

}  // namespace

std::shared_ptr<IGraphicsPlugin> CreateGraphicsPlugin_Vulkan(const std::shared_ptr<Options>& options,
                                                             std::shared_ptr<IPlatformPlugin> platformPlugin) {
    return std::make_shared<VulkanGraphicsPlugin>(options, std::move(platformPlugin));
}

std::shared_ptr<IGraphicsPlugin> CreateGraphicsPlugin_VulkanLegacy(const std::shared_ptr<Options>& options,
                                                                   std::shared_ptr<IPlatformPlugin> platformPlugin) {
    return std::make_shared<VulkanGraphicsPluginLegacy>(options, std::move(platformPlugin));
}

#endif  // XR_USE_GRAPHICS_API_VULKAN
