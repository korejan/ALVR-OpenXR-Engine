#pragma once
#ifndef ALXR_NAL_UTILS_H
#define ALXR_NAL_UTILS_H

#include <cstddef>
#include <cstdint>
#include <span>
#include "packet_types.h"
#include "alxr_ctypes.h"

enum class NalType : std::uint8_t
{
    NonIDR = 1, // a slice of any non-IDR picture (I, P or B)
    IDR = 5,
    SPS = 7,
    HEVC_RASL_R = 9,
    HEVC_BLA_W_LP = 16,
    HEVC_CRA = 21,
    HEVC_VPS = 32,
    Unknown = 0xFF
};
constexpr inline bool is_config(const NalType t, const ALVR_CODEC codec) {
    switch (codec) {
    case ALVR_CODEC_H264: return t == NalType::SPS;
    case ALVR_CODEC_H265: return t == NalType::HEVC_VPS;
    }
    return false;
}
constexpr inline bool is_idr(const NalType t, const ALVR_CODEC codec) {
    switch (codec) {
    case ALVR_CODEC_H264: return t == NalType::IDR;
    // Any random-access picture (BLA, IDR or CRA): x265 encodes requested keyframes as CRA.
    case ALVR_CODEC_H265: return t >= NalType::HEVC_BLA_W_LP && t <= NalType::HEVC_CRA;
    }
    return false;
}
constexpr inline bool is_slice(const NalType t, const ALVR_CODEC codec) {
    switch (codec) {
    case ALVR_CODEC_H264: return t >= NalType::NonIDR && t <= NalType::IDR;
    // Types 10-15 and 22-31 are reserved, which decoders ignore.
    case ALVR_CODEC_H265: return t <= NalType::HEVC_RASL_R || is_idr(t, codec);
    }
    return false;
}

using ConstPacketType = std::span<const std::uint8_t>;

static_assert(ALVR_CODEC(ALXRCodecType::H264_CODEC) == ALVR_CODEC_H264 && ALVR_CODEC(ALXRCodecType::HEVC_CODEC) == ALVR_CODEC_H265);

constexpr inline NalType get_nal_type(const std::uint8_t header, const ALVR_CODEC codec)
{
    return NalType(codec == ALVR_CODEC_H264 ? (header & 0x1F) : ((header >> 1) & 0x3F));
}

// A unit's header is one byte in H.264 and two in H.265; a type is read only when its whole header is there.
constexpr inline std::size_t nal_header_size(const ALVR_CODEC codec)
{
    return codec == ALVR_CODEC_H265 ? 2 : 1;
}

// The type of the packet's first unit. The packet must start with its start code, 00 00 01 after
// any number of zero bytes (the 4 byte start code and the stream's leading zeros).
constexpr inline NalType get_nal_type(const ConstPacketType& packet, const ALVR_CODEC codec)
{
    std::size_t i = 0;
    while (i < packet.size() && packet[i] == 0)
        ++i;
    if (i < 2 || i + nal_header_size(codec) >= packet.size() || packet[i] != 1)
        return NalType::Unknown;
    return get_nal_type(packet[i + 1], codec);
}

constexpr inline bool is_config(const ConstPacketType& packet, const ALVR_CODEC codec) {
    return is_config(get_nal_type(packet, codec), codec);
}

constexpr inline bool is_config(const ConstPacketType& packet, const ALXRCodecType codec) {
    return is_config(packet, static_cast<ALVR_CODEC>(codec));
}

// Where the header of the first unit whose 00 00 01 start code begins at or after `from`, a position
// in the packet, starts, or the packet's size if there is no such unit with a whole header.
constexpr inline std::size_t next_nal(const ConstPacketType& packet, const std::size_t from, const ALVR_CODEC codec)
{
    for (std::size_t i = from + 2; i + nal_header_size(codec) < packet.size(); ++i) {
        if (packet[i] == 1 && packet[i - 1] == 0 && packet[i - 2] == 0)
            return i + 1;
    }
    return packet.size();
}

// Whether the first slice is a keyframe's, skipping units before it such as the filler FFmpeg's
// Vulkan encoders add to align slice data. Stops at that slice, so a frame is not scanned in full.
constexpr inline bool is_idr(const ConstPacketType& packet, const ALVR_CODEC codec)
{
    std::size_t h = 0;
    while ((h = next_nal(packet, h, codec)) < packet.size()) {
        const NalType type = get_nal_type(packet[h], codec);
        if (is_slice(type, codec))
            return is_idr(type, codec);
    }
    return false;
}

constexpr inline bool is_idr(const ConstPacketType& packet, const ALXRCodecType codec) {
    return is_idr(packet, static_cast<ALVR_CODEC>(codec));
}

// The parameter sets a keyframe starts with, SPS + PPS (H.264) or VPS + SPS + PPS (H.265): the packet
// up to the start code of its 3rd (4th) unit. Empty if it does not start with an SPS (VPS) or has no such unit.
constexpr inline ConstPacketType find_vpssps(const ConstPacketType& packet, const ALVR_CODEC codec)
{
    if (!is_config(packet, codec))
        return {};
    std::size_t h = 0;   // the header of the unit after the parameter sets
    for (int n = codec == ALVR_CODEC_H265 ? 4 : 3; n > 0 && h < packet.size(); --n)
        h = next_nal(packet, h, codec);
    if (h == packet.size())
        return {};
    const std::size_t start = h - 3;   // its start code, 3 or 4 bytes long
    return packet.first(packet[start - 1] == 0 ? start - 1 : start);
}

constexpr inline ConstPacketType find_vpssps(const ConstPacketType& packet, const ALXRCodecType codec) {
    return find_vpssps(packet, static_cast<ALVR_CODEC>(codec));
}

#endif
