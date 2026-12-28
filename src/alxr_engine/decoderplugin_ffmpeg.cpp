#if !defined(XR_USE_PLATFORM_ANDROID)  && !defined(XR_DISABLE_DECODER_THREAD)

#include "pch.h"
#include "common.h"
#include "decoderplugin.h"

#include <cstring>
#include <functional>
#include <memory>
#include <atomic>
#include <chrono>
#include <mutex>

#include <readerwritercircularbuffer.h>

extern "C" {
#include <libavutil/log.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/pixdesc.h>
//#include <libavdevice/avdevice.h> // TODO: CHECK!
#include <libavcodec/avcodec.h>
// #include <libavformat/avformat.h> TODO: CHECK!
#include <libswscale/swscale.h>
#include <libavutil/hwcontext.h>
#ifdef XR_USE_PLATFORM_WIN32
#include <libavutil/hwcontext_d3d11va.h>
#endif
#include <libavutil/imgutils.h>
#ifdef XR_USE_PLATFORM_ANDROID
#include <libavcodec/jni.h>
#include <libavcodec/mediacodec.h>
#endif
}

#include "alxr_ctypes.h"
#include "graphicsplugin.h"
#include "openxr_program.h"
#include "latency_manager.h"
#include "nal_utils.h"
#include "timing.h"
#include "xr_colorspaces.h"

namespace {;
template < typename AVType, void(&avdeleter)(AVType*) >
struct AVDeleter1 {
    inline void operator()(AVType* avc) const
    {
        if (avc)
            avdeleter(avc);
    }
};

template < typename AVType, void(&avdeleter)(AVType**) >
struct AVDeleter2 {
    inline void operator()(AVType* avc) const
    {
        if (avc)
            avdeleter(&avc);
    }
};

template < typename AVType, void(&avdeleter)(AVType*)>
using make_av_ptr_type1 = std::unique_ptr<
    AVType,
    AVDeleter1<AVType, avdeleter>
>;

template < typename AVType, void(&avdeleter)(AVType**)>
using make_av_ptr_type2 = std::unique_ptr<
    AVType,
    AVDeleter2<AVType, avdeleter>
>;

struct AVPacketDeleter{
    inline void operator()(AVPacket* avc) const {
        if (avc) {
            av_packet_free(&avc);
        }
    }
};
using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;
struct NALPacket
{
    AVPacketPtr data;
    std::uint64_t frameIndex;

    /*constexpr*/ inline NALPacket(AVPacket* p = nullptr, const std::uint64_t fi = std::uint64_t(-1)) noexcept
        : data(p), frameIndex(fi) {}
    /*constexpr*/ inline NALPacket(NALPacket&&) noexcept = default;
    /*constexpr*/ inline NALPacket& operator=(NALPacket&&) noexcept = default;

    constexpr inline NALPacket(const NALPacket&) noexcept = delete;
    constexpr inline NALPacket& operator=(const NALPacket&) noexcept = delete;
};

inline auto AverrorToCodeStr(const int errnum)
{
    thread_local char buf[AV_ERROR_MAX_STRING_SIZE];
    return av_make_error_string(buf, AV_ERROR_MAX_STRING_SIZE, errnum);
}

inline void LogLibAV(const Log::Level lvl, const int errnum, const char* msg = nullptr)
{
    const char* errMsg = AverrorToCodeStr(errnum);
    if (errMsg == nullptr)
        errMsg = "Unknown reason";
    Log::Write(lvl, Fmt("%s, error-id:%d reason: %s", msg, errnum, errMsg));
}

constexpr inline AVCodecID ToAVCodecID(const ALXRCodecType ct)
{
    switch (ct)
    {
    case ALXRCodecType::H264_CODEC: return AV_CODEC_ID_H264;
    case ALXRCodecType::HEVC_CODEC: return AV_CODEC_ID_HEVC;
    default: return AV_CODEC_ID_NONE;
    }
}

constexpr inline const char* CuvidDecoderName(const ALXRCodecType ct) {
    switch (ct)
    {
    case ALXRCodecType::H264_CODEC: return "h264_cuvid";
    case ALXRCodecType::HEVC_CODEC: return "hevc_cuvid";
    default: return "";
    }
}

constexpr inline const char* ToString(const ALXRDecoderType dtype)
{
    switch (dtype)
    {
    case ALXRDecoderType::NVDEC:  return "NVDEC";
    case ALXRDecoderType::CUVID:  return "CUVID";
    case ALXRDecoderType::D311VA: return "D3D11VA";
    case ALXRDecoderType::VAAPI: return "VAAPI";
    case ALXRDecoderType::CPU: return "CPU";
    default: return "Unknown";
    }
}

constexpr inline AVHWDeviceType ToAVHWDeviceType(const ALXRDecoderType dtype)
{
    switch (dtype)
    {
    case ALXRDecoderType::NVDEC:  return AV_HWDEVICE_TYPE_CUDA;
    case ALXRDecoderType::CUVID:  return AV_HWDEVICE_TYPE_CUDA;
    case ALXRDecoderType::D311VA: return AV_HWDEVICE_TYPE_D3D11VA;
    case ALXRDecoderType::VAAPI: return AV_HWDEVICE_TYPE_VAAPI;
    default: return AV_HWDEVICE_TYPE_NONE;
    }
}

constexpr inline ALXR::YcbcrFormat ToXrPixelFormat(const AVPixelFormat pixFmt)
{
    switch (pixFmt)
    {
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
        return ALXR::YcbcrFormat::NV12;
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_YUV420P10LE:
        return ALXR::YcbcrFormat::P010LE;
    default: return ALXR::YcbcrFormat::Unknown;
    }
}

constexpr inline ALXR::YcbcrFormat ToXrPixel3PlaneFormat(const AVPixelFormat pixFmt)
{
    switch (pixFmt)
    {
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
        return ALXR::YcbcrFormat::G8_B8_R8_3PLANE_420;
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_YUV420P10LE:
        return ALXR::YcbcrFormat::G10X6_B10X6_R10X6_3PLANE_420;
    default: return ALXR::YcbcrFormat::Unknown;
    }
}

constexpr inline std::size_t PlaneCount(const AVFrame& frame)
{
    for (std::size_t planeCount = 0; planeCount < AV_NUM_DATA_POINTERS; ++planeCount) {
        if (frame.data[planeCount] == nullptr)
            return planeCount;
    }
    return 0;
}

constexpr inline ALXR::YcbcrFormat GetXrPixelFormat(const AVFrame& frame, const AVCodecContext& codecCtx)
{
    if (frame.format < 0)
        return ALXR::YcbcrFormat::Unknown;
    const auto frameFmt = static_cast<AVPixelFormat>(frame.format);
    switch (frameFmt) {
    case AV_PIX_FMT_CUDA:
    case AV_PIX_FMT_D3D11:
    case AV_PIX_FMT_D3D11VA_VLD:
    case AV_PIX_FMT_VAAPI:
        //case AV_PIX_FMT_VULKAN:
        //case AV_PIX_FMT_QSV:
        assert(PlaneCount(frame) < 3);
        return ToXrPixelFormat(codecCtx.sw_pix_fmt);
    default:
        switch (PlaneCount(frame)) {
        case 2:  return ToXrPixelFormat(frameFmt);
        case 3:  return ToXrPixel3PlaneFormat(frameFmt);
        default: return ALXR::YcbcrFormat::Unknown;
        }

    }
}

constexpr inline ALXR::YcbcrModel GetYcbcrModel(const AVFrame& frame, const AVCodecContext&) {
    switch (frame.colorspace) {
    case AVCOL_SPC_BT709:
        return ALXR::YcbcrModel::BT709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return ALXR::YcbcrModel::BT601;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return ALXR::YcbcrModel::BT2020;
    default:
        break;
    }    
    switch (frame.color_primaries) {
    case AVCOL_PRI_BT709:
        return ALXR::YcbcrModel::BT709;
    case AVCOL_PRI_BT2020:
        return ALXR::YcbcrModel::BT2020;
    default:
        break;
    }
    return ALXR::YcbcrModel::BT709;
}

constexpr inline ALXR::YcbcrRange GetYcbcrRange(const AVFrame& frame, const AVCodecContext&) {
    switch (frame.color_range) {
    case AVCOL_RANGE_JPEG:
        return ALXR::YcbcrRange::ITU_Full;
    case AVCOL_RANGE_MPEG:
    default:
        return ALXR::YcbcrRange::ITU_Narrow;
        break;
    }
}

inline void LogFrameInfo(const AVFrame& avFrame, const AVCodecContext& codecCtx) {
    const auto fmtName = av_get_pix_fmt_name(codecCtx.sw_pix_fmt);
    Log::Write(Log::Level::Verbose, Fmt("Video frame info:\n"
        "\twidth            = %d\n"
        "\theight           = %d\n"
        "\tplane-count      = %d\n"
        "\tpitch-0          = %d\n"
        "\tpitch-1          = %d\n"
        "\ttype             = %d\n"
        "\tsw-type          = %d\n"
        "\tsw-type-name     = %s\n"
        "\tcolor-primaries  = %d\n"
        "\tcolor-trc        = %d\n"
        "\tcolorspace       = %d\n"
        "\tcolor-range      = %d\n",
        avFrame.width, avFrame.height, PlaneCount(avFrame), avFrame.linesize[0], avFrame.linesize[1],
        avFrame.format, codecCtx.sw_pix_fmt, fmtName, avFrame.color_primaries,
        avFrame.color_trc, avFrame.colorspace, avFrame.color_range
    ));
}

inline bool IsDamaged(const AVFrame& frame) {
    return frame.decode_error_flags != 0 || 
          (frame.flags & AV_FRAME_FLAG_CORRUPT) != 0;
}

inline bool IsApiVulkan(const IGraphicsPlugin& gp) {
    const auto gpType = gp.GetGraphicsBinding()->type;
    return gpType == XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR || gpType == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR;
}

constexpr inline auto GetVideoTextureMemFuns(const IGraphicsPlugin& gp, const ALXRDecoderType decoderType)
{
    using CreateFnType = decltype(&IGraphicsPlugin::CreateVideoTextures);
    using UpdateFnType = decltype(&IGraphicsPlugin::UpdateVideoTexture);
    using RetType = std::tuple<const CreateFnType, const UpdateFnType, const bool>;
    switch (decoderType)
    {
    case ALXRDecoderType::CUVID:
    case ALXRDecoderType::NVDEC:
        return RetType(&IGraphicsPlugin::CreateVideoTexturesCUDA, &IGraphicsPlugin::UpdateVideoTextureCUDA, true);
    // case ALXRDecoderType::VAAPI:
    //     return RetType(&IGraphicsPlugin::CreateVideoTexturesVAAPI, &IGraphicsPlugin::UpdateVideoTextureVAAPI);
    case ALXRDecoderType::D311VA:
        // D3D11VA-vulkan buffer interop not working.
        if (!IsApiVulkan(gp)) {
            return RetType(&IGraphicsPlugin::CreateVideoTexturesD3D11VA, &IGraphicsPlugin::UpdateVideoTextureD3D11VA, true);
        } // if vulkan, fall through to default.
        [[fallthrough]];
    default: return RetType(&IGraphicsPlugin::CreateVideoTextures, &IGraphicsPlugin::UpdateVideoTexture, false);
    }
}

struct FFMPEGDecoderPlugin final : public IDecoderPlugin {
    
    using AVPacketQueue = moodycamel::BlockingReaderWriterCircularBuffer<NALPacket>;
    using GraphicsPluginPtr = std::shared_ptr<IGraphicsPlugin>;
    using IOpenXrProgramPtr = std::shared_ptr<IOpenXrProgram>;
    using ALXRClientCtxPtr  = std::shared_ptr<const ALXRClientCtx>;

    IDecoderPlugin::RunCtx m_ctx;

    AVPacketQueue/*Ptr*/ m_avPacketQueue;
    // Frames are numbered as they arrive: their tracking index can repeat or go back. In steps of 2,
    // as the lowest bit marks keyframes: CUVID sets the flag of a decoded frame also for others.
    std::int64_t m_lastFrame = 0;
    std::atomic<std::int64_t> m_lastRefusedFrame{ 0 };
    AVPixelFormat        m_hwPixFmt = AV_PIX_FMT_NONE;
    
    virtual ~FFMPEGDecoderPlugin() override {}

    FFMPEGDecoderPlugin(const IDecoderPlugin::RunCtx& ctx)
    : m_ctx{ ctx }
    , m_avPacketQueue{ 360 }
    {
        static std::once_flag reg_devices_once{};
        std::call_once(reg_devices_once, []()
        {
#if 0 // TODO CHECK!
            Log::Write(Log::Level::Verbose, "Registering all libav devices.");
            avdevice_register_all();
#endif
#ifndef NDEBUG
            av_log_set_flags(AV_LOG_PRINT_LEVEL);
            av_log_set_level(AV_LOG_VERBOSE);
#endif
        });
    }
    
    virtual bool QueuePacket
    (
        const IDecoderPlugin::PacketType& newPacketData,
        const std::uint64_t trackingFrameIndex
    ) override
    {
        using namespace std::literals::chrono_literals;
        constexpr static const auto QueueWaitTimeout = 500ms;

        m_lastFrame += 2;
        NALPacket packet{ av_packet_alloc(), trackingFrameIndex };
        // av_new_packet also adds the padding after the data that the decoders need.
        if (packet.data != nullptr && av_new_packet(packet.data.get(), static_cast<int>(newPacketData.size())) == 0) {
            std::memcpy(packet.data->data, newPacketData.data(), newPacketData.size());
            // The decoder may return the frame only with a later packet: this tells which one it is.
            packet.data->pts = m_lastFrame | std::int64_t(is_idr(newPacketData, m_ctx.config.codecType));
            if (m_avPacketQueue.wait_enqueue_timed(std::move(packet), QueueWaitTimeout))
                return true;
        }
        m_lastRefusedFrame = m_lastFrame;
        return false;
    }

    virtual bool Run(IDecoderPlugin::shared_bool& isRunningToken) override
    {
        using AVCodecContextPtr = make_av_ptr_type2<AVCodecContext, avcodec_free_context>;
        using AVFramePtr = make_av_ptr_type2<AVFrame, av_frame_free>;
        using AVBufferRefPtr = make_av_ptr_type2<AVBufferRef, av_buffer_unref>;

        if (!isRunningToken || m_ctx.programPtr == nullptr) {
            Log::Write(Log::Level::Warning, "Decoder run parameters not valid.");
            return false;
        }

        const auto graphicsPluginPtr = [&]() -> GraphicsPluginPtr
        {
            if (const auto programPtr = m_ctx.programPtr)
                return programPtr->GetGraphicsPlugin();
            return nullptr;
        }();
        if (graphicsPluginPtr == nullptr) {
            Log::Write(Log::Level::Error, "Failed to get graphics plugin ptr.");
            return false;
        }

        const auto type = ToAVHWDeviceType(m_ctx.decoderType);
        if (type == AV_HWDEVICE_TYPE_NONE) {
            Log::Write(Log::Level::Info, "No hw-accelerated device selected, falling back to sw-decoder");
        }

        const auto hwdeviceName = type == AV_HWDEVICE_TYPE_NONE ? "none" : av_hwdevice_get_type_name(type);
        const auto codecPtr = [&]()
        {
            //const auto decodeName = "hevc_mediacodec"; // "hevc_nvdec"; //"hevc_cuvid"; // hevc_cuvid";//"hevc_mediacodec";
            if (m_ctx.decoderType == ALXRDecoderType::CUVID)
                return avcodec_find_decoder_by_name(CuvidDecoderName(m_ctx.config.codecType));
            return avcodec_find_decoder(ToAVCodecID(m_ctx.config.codecType)); //avcodec_find_decoder_by_name(decodeName);
        }();
        if (codecPtr == nullptr) {
            Log::Write(Log::Level::Error, "Failed to find decoder.");
            return false;
        }

        Log::Write(Log::Level::Info, Fmt("Selected decoder: %s / hw-device: %s", ToString(m_ctx.decoderType), hwdeviceName));
        Log::Write(Log::Level::Info, Fmt("Selected codec: %s", codecPtr->name));

        m_hwPixFmt = AV_PIX_FMT_NONE;
        if (type != AV_HWDEVICE_TYPE_NONE) {
            for (int i = 0;; ++i) {
                const AVCodecHWConfig* config = avcodec_get_hw_config(codecPtr, i);
                if (!config) {
                    Log::Write(Log::Level::Error, Fmt("Decoder %s does not support device type %s.\n", codecPtr->name, av_hwdevice_get_type_name(type)));
                    return false;
                }
                Log::Write(Log::Level::Verbose,
                    Fmt("config, type %d with methods %d (AdHOC | HW_DEV: %d), pix fmt %d (mediacodec is: %d)",
                        config->device_type, (AV_CODEC_HW_CONFIG_METHOD_AD_HOC | AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX), config->methods, config->pix_fmt, AVPixelFormat::AV_PIX_FMT_MEDIACODEC));
                if (config->methods & (AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX | AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX) && //config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX &&
                    config->device_type == type) {
                    //hwconfig = config;
                    m_hwPixFmt = config->pix_fmt;
                    Log::Write(Log::Level::Verbose, Fmt("HWConfig found, type-id:%d method-id: %d, pixfmt-id: %d", type, config->methods, m_hwPixFmt));
                    break;
                }
            }
        }

        const AVCodecContextPtr codecCtx{ avcodec_alloc_context3(codecPtr) };
        if (codecCtx == nullptr) {
            Log::Write(Log::Level::Error, "Failed to create code context.");
            return false;
        }
        CHECK(codecCtx->opaque == nullptr);
        codecCtx->opaque = this;
        const char* const tuneParamStr = m_ctx.config.codecType == ALXRCodecType::HEVC_CODEC ?
            "zerolatency" : "fastdecode,zerolatency";
        av_opt_set(codecCtx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(codecCtx->priv_data, "tune", tuneParamStr, 0);

        if (type != AV_HWDEVICE_TYPE_NONE) {
            codecCtx->get_format = get_hw_format;
            codecCtx->thread_count = 1;
        }
        else {
            codecCtx->thread_count = std::max(1u, m_ctx.config.cpuThreadCount);
        }
        Log::Write(Log::Level::Info, Fmt("Decoder thread count: %d", codecCtx->thread_count));

        AVBufferRefPtr hw_device_ctx{ nullptr };
#ifdef XR_USE_PLATFORM_WIN32
        if (AV_HWDEVICE_TYPE_D3D11VA == type)
        {
            Log::Write(Log::Level::Verbose, "Init AV_HWDEVICE_TYPE_D3D11VA");
            hw_device_ctx.reset(av_hwdevice_ctx_alloc(type));
            if (hw_device_ctx == nullptr) {
                Log::Write(Log::Level::Error, "Failed to create specified HW device.\n");
                return false;
            }
            auto device_context = (AVHWDeviceContext*)hw_device_ctx->data;
            auto d3d11_device_context = (AVD3D11VADeviceContext*)device_context->hwctx;
            d3d11_device_context->device = (ID3D11Device*)graphicsPluginPtr->GetD3D11AVDevice();
            if (d3d11_device_context->device) {
                d3d11_device_context->device->AddRef();
                d3d11_device_context->device_context = (ID3D11DeviceContext*)graphicsPluginPtr->GetD3D11VADeviceContext();
                if (d3d11_device_context->device_context)
                    d3d11_device_context->device_context->AddRef();
            }
            av_hwdevice_ctx_init(hw_device_ctx.get());
            codecCtx->hw_device_ctx = av_buffer_ref(hw_device_ctx.get());
            //codecCtx->opaque = hw_device_ctx.get();
        }
        else
#endif
        if (type != AV_HWDEVICE_TYPE_NONE)
        {
            AVBufferRef* device_ctx = nullptr;
            int err = 0;
            if ((err = av_hwdevice_ctx_create(&device_ctx, type, nullptr, nullptr, 0)) < 0) {
                Log::Write(Log::Level::Error, "Failed to create specified HW device.\n");
                return false;
            }
            codecCtx->hw_device_ctx = av_buffer_ref(device_ctx);
            hw_device_ctx.reset(device_ctx);
        }

        if (avcodec_open2(codecCtx.get(), codecPtr, nullptr) < 0) {
            Log::Write(Log::Level::Error, "Failed to open decodor.");
            return false;
        }

        const AVFramePtr swFrame{ av_frame_alloc() };
        const AVFramePtr hwFrame{ av_frame_alloc() };
        if (swFrame == nullptr || hwFrame == nullptr) {
            Log::Write(Log::Level::Error, "Failed to allocate avFrames.");
            return false;
        }

        const auto [CreateVideoTextures, UpdateVideoTextures, isBufferInteropSupported] = GetVideoTextureMemFuns(*graphicsPluginPtr, m_ctx.decoderType);
        assert(CreateVideoTextures != nullptr && UpdateVideoTextures != nullptr);
                
        using namespace std::literals::chrono_literals;
        static constexpr const auto QueueWaitTimeout = 500ms;
        std::size_t planeCount = 0;
        std::int64_t lastFailedFrame = 0;
        std::once_flag once_flag{};
        while (isRunningToken)
        {
            NALPacket nalPacket{};
            if (!m_avPacketQueue.wait_dequeue_timed(nalPacket, QueueWaitTimeout))
                continue;

            assert(nalPacket.data != nullptr);
            const auto& pkt = nalPacket.data;

            LatencyCollector::Instance().decoderInput(nalPacket.frameIndex);
            const auto result = decode_packet(pkt.get(), codecCtx.get(), hwFrame.get());
            LatencyCollector::Instance().decoderOutput(nalPacket.frameIndex);
            //av_packet_unref(pkt.get());
            if (result < 0)
            {
                LogLibAV(Log::Level::Warning, result, "Failed to decode packet");

                // CUVID reports a failure before the frames ahead of it are out, threaded decoders in order.
                if (codecCtx->thread_count == 1)
                    lastFailedFrame = pkt->pts;
                if (const auto clientCtx = m_ctx.clientCtx)
                    clientCtx->requestIDR(DecoderIdrRequestIntervalMs);
            }
            if (result != 0) // failed, or no frame yet
                continue;

            const auto& avFrame = [&/*, isBTS = isBufferInteropSupported*/]() -> const AVFramePtr& {
                if (isBufferInteropSupported || type == AV_HWDEVICE_TYPE_NONE)
                    return hwFrame;
                CHECK(hwFrame->format == m_hwPixFmt);
                CHECK((av_hwframe_transfer_data(swFrame.get(), hwFrame.get(), 0) == 0));
                av_frame_copy_props(swFrame.get(), hwFrame.get());
                return swFrame;
            }();
            assert(avFrame != nullptr);

            std::call_once(once_flag, [&/*, cvt = CreateVideoTextures*/]()
            {
                LogFrameInfo(*avFrame, *codecCtx);
                const auto pixFmt = GetXrPixelFormat(*avFrame, *codecCtx);
                CHECK(pixFmt != ALXR::YcbcrFormat::Unknown);
                planeCount = ALXR::YcbcrPlaneCount(pixFmt);
                assert(planeCount > 0);
                Log::Write(Log::Level::Verbose, Fmt("ALXR::YcbcrFormat: %lu", pixFmt));

                using CreateVideoTextureInfo = IGraphicsPlugin::CreateVideoTextureInfo;
                const CreateVideoTextureInfo info = {
                    .width = static_cast<std::uint32_t>(avFrame->width),
                    .height = static_cast<std::uint32_t>(avFrame->height),
                    .pixfmt = pixFmt,
                    .ycbcrModel = GetYcbcrModel(*avFrame, *codecCtx),
                    .ycbcrRange = GetYcbcrRange(*avFrame, *codecCtx),
                };
                assert(codecCtx->color_trc == AVCOL_TRC_IEC61966_2_1 || codecCtx->color_trc == AVCOL_TRC_UNSPECIFIED);
                assert(avFrame->color_trc == AVCOL_TRC_IEC61966_2_1 || avFrame->color_trc == AVCOL_TRC_UNSPECIFIED);
                std::invoke(CreateVideoTextures, graphicsPluginPtr, info);

                if (const auto programPtr = m_ctx.programPtr) {
                    programPtr->SetRenderMode(IOpenXrProgram::RenderMode::VideoStream);
                    // The connection may have just ended, see alxr_on_server_disconnect.
                    if (!isRunningToken)
                        programPtr->SetRenderMode(IOpenXrProgram::RenderMode::Lobby);
                }
            });

            // A decoded keyframe answers earlier requests. Told here, not when it arrives: one that
            // cannot be decoded must not cancel its own request.
            if (IsDamaged(*hwFrame)) {
                if (const auto clientCtx = m_ctx.clientCtx)
                    clientCtx->requestIDR(DecoderIdrRequestIntervalMs);
            } else if ((hwFrame->pts & 1) != 0) {
                if (const auto clientCtx = m_ctx.clientCtx) {
                    clientCtx->setWaitingNextIDR(false);
                    // A later frame was refused or failed meanwhile: that takes another keyframe.
                    if (hwFrame->pts < std::max(lastFailedFrame, m_lastRefusedFrame.load()))
                        clientCtx->requestIDR(DecoderIdrRequestIntervalMs);
                }
            }

            const std::size_t uvHeight = static_cast<std::size_t>(avFrame->height / 2);
            IGraphicsPlugin::YUVBuffer buffer{
                .luma {
                    .data = avFrame->data[0],
                    .pitch = static_cast<std::size_t>(avFrame->linesize[0]),
                    .height = static_cast<std::size_t>(avFrame->height)
                },
                .chroma {
                    .data = avFrame->data[1],
                    .pitch = static_cast<std::size_t>(avFrame->linesize[1]),
                    .height = uvHeight
                },
                .frameIndex = nalPacket.frameIndex
            };
            if (planeCount > 2) {
                buffer.chroma2 = {
                    .data = avFrame->data[2],
                    .pitch = static_cast<std::size_t>(avFrame->linesize[2]),
                    .height = uvHeight
                };
            }
            std::invoke(UpdateVideoTextures, graphicsPluginPtr, buffer);
        }
        return true;
    }

#if 1
    // Returns 0 with a frame in hwFrame, 1 when there is no frame yet, negative on failure.
    inline int decode_packet(AVPacket* pPacket, AVCodecContext* pCodecContext, AVFrame* hwFrame)
    {
        int response = avcodec_send_packet(pCodecContext, pPacket);
        int drained = AVERROR(EAGAIN);
        if (response == AVERROR(EAGAIN)) {
            // The decoder is full (after a failure): empty it and give the packet again.
            while ((drained = avcodec_receive_frame(pCodecContext, hwFrame)) >= 0) {}
            response = avcodec_send_packet(pCodecContext, pPacket);
        }
        if (response < 0)
            return response;

        response = avcodec_receive_frame(pCodecContext, hwFrame);
        // A failure found while emptying is reported once this packet's frame is out.
        if (drained != AVERROR(EAGAIN) && drained != AVERROR_EOF)
            return drained;
        if (response == AVERROR(EAGAIN) || response == AVERROR_EOF)
            return 1;
        if (response < 0)
            return response;
#if 0
        //pFrame = hwFrame;
        size_t planeCount = 0;
        for (; planeCount < AV_NUM_DATA_POINTERS; ++planeCount) {
            if (hwFrame->data[planeCount] == nullptr)
                break;
        }
        Log::Write(Log::Level::Info, Fmt(
            "Frame %d (type=%c, size=%d bytes, format=%d, planes=%zu, pitch1=%d,pitch2=%d width=%d, height=%d) pts %d key_frame %d [DTS %d]",
            pCodecContext->frame_number,
            av_get_picture_type_char(hwFrame->pict_type),
            hwFrame->pkt_size,
            pCodecContext->sw_pix_fmt, //pFrame->format,
            planeCount,
            hwFrame->linesize[0], hwFrame->linesize[1],
            hwFrame->width,
            hwFrame->height,
            hwFrame->pts,
            hwFrame->key_frame,
            hwFrame->coded_picture_number
        ));
#endif
        return 0;
    }
#else
    int decode_packet(AVPacket* packet, AVCodecContext* avctx, AVFrame* sw_frame, AVFrame* frame)
    {
        int ret = avcodec_send_packet(avctx, packet);
        if (ret < 0) {
            //fprintf(stderr, "Error during decoding\n");
            return ret;
        }

        while (true) {
            //if (!(frame = av_frame_alloc()) || !(sw_frame = av_frame_alloc())) {
            //    fprintf(stderr, "Can not alloc frame\n");
            //    ret = AVERROR(ENOMEM);
            //    goto fail;
            //}

            ret = avcodec_receive_frame(avctx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                //av_frame_free(&frame);
                //av_frame_free(&sw_frame);
                return ret;
            }
            else if (ret < 0) {
                //fprintf(stderr, "Error while decoding\n");
                goto fail;
            }

            if (frame->format == m_hwPixFmt) {
                /* retrieve data from GPU to CPU */
                if ((ret = av_hwframe_transfer_data(sw_frame, frame, 0)) < 0) {
                    //fprintf(stderr, "Error transferring the data to system memory\n");
                    goto fail;
                }
                //tmp_frame = sw_frame;
            }
            else
                //tmp_frame = frame;

            //size = av_image_get_buffer_size(tmp_frame->format, tmp_frame->width,
            //    tmp_frame->height, 1);
            //buffer = av_malloc(size);
            //if (!buffer) {
            //    fprintf(stderr, "Can not alloc buffer\n");
            //    ret = AVERROR(ENOMEM);
            //    goto fail;
            //}
            //ret = av_image_copy_to_buffer(buffer, size,
            //    (const uint8_t* const*)tmp_frame->data,
            //    (const int*)tmp_frame->linesize, tmp_frame->format,
            //    tmp_frame->width, tmp_frame->height, 1);
            //if (ret < 0) {
            //    fprintf(stderr, "Can not copy image to buffer\n");
            //    goto fail;
            //}

            //if ((ret = fwrite(buffer, 1, size, output_file)) < 0) {
            //    fprintf(stderr, "Failed to dump raw data.\n");
            //    goto fail;
            //}

            fail:
            //av_frame_free(&frame);
            //av_frame_free(&sw_frame);
            //av_freep(&buffer);
            if (ret < 0)
                return ret;
        }
    }
#endif

    static AVPixelFormat get_hw_format(AVCodecContext* avctx, const AVPixelFormat* pix_fmts)
    {
        if (pix_fmts == nullptr || avctx == nullptr) {
            Log::Write(Log::Level::Error, "Failed to get HW surface format.\n");
            return AV_PIX_FMT_NONE;
        }

        const auto this_ = reinterpret_cast<const FFMPEGDecoderPlugin*>(avctx->opaque);
        if (this_ == nullptr) {
            Log::Write(Log::Level::Error, "Context for AVCodecContext::opque has not been set!");
            return AV_PIX_FMT_NONE;
        }

        for (const AVPixelFormat* p = pix_fmts; *p != -1; ++p) {
            if (*p == this_->m_hwPixFmt)
                return *p;
        }
        Log::Write(Log::Level::Error, "Failed to get HW surface format.\n");
        return AV_PIX_FMT_NONE;
    }
};
}

std::shared_ptr<IDecoderPlugin> CreateDecoderPlugin_FFMPEG(const IDecoderPlugin::RunCtx& ctx) {
    return std::make_shared<FFMPEGDecoderPlugin>(ctx);
}

#endif
