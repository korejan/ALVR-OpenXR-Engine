#ifndef ALVRCLIENT_FEC_H
#define ALVRCLIENT_FEC_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cassert>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <mutex>
#include "packet_types.h"
#include "rs_auto.h"

class FECQueue {
public:
    using Clock = std::chrono::steady_clock;
    using NowFn = Clock::time_point (*)() noexcept;
    explicit FECQueue(NowFn now = Clock::now);

    using VideoPacket = std::span<const std::uint8_t>;
    void addVideoPacket(const VideoFrame& header, const VideoPacket& packet, bool& fecFailure);

    void addVideoPacket(const VideoFrame* packet, std::size_t packetSize, bool& fecFailure) {
        assert(packet != nullptr && packetSize > sizeof(VideoFrame));
        addVideoPacket(*packet, {
            reinterpret_cast<const std::uint8_t*>(packet) + sizeof(VideoFrame),
            packetSize - sizeof(VideoFrame)
        }, fecFailure);
    }

    bool reconstruct();

    const std::uint8_t* getFrameBuffer() const {
        return &m_frameBuffer[0];
    }

    uint32_t getFrameByteSize() const {
        return m_currentFrame.frameByteSize;
    }

    // Drops the current frame and the frame of the next packet (it may miss its start),
    // without reporting a failure.
    void onPacketsSkipped() {
        m_frameState = FrameState::SkipNext;
        m_firstPacketOfNextFrame.reset();
    }

    FECQueue(const FECQueue&) = delete;
    FECQueue& operator=(const FECQueue&) = delete;
private:

    enum class FrameState : std::uint8_t {
        NoFrame,    // No packet has arrived yet: m_currentFrame is a placeholder.
        SkipNext,   // As NoFrame, after onPacketsSkipped: the next frame to start is ignored.
        Assembling, // Packets are collected. The frame is lost if the next one starts now.
        Unusable,   // The header could not be used: packets are ignored, the frame is lost.
        Finished    // Recovered, or ignored on purpose: the rest of its packets are ignored.
    };

    VideoFrame m_currentFrame;
    FrameState m_frameState = FrameState::NoFrame;
    uint32_t m_shardPackets;
    uint32_t m_blockSize;
    uint32_t m_totalDataShards;
    uint32_t m_totalParityShards;
    uint32_t m_totalShards;
    uint32_t m_acceptedPackets = 0; // of the current frame
    // Packet counter the next frame should start with, empty when not known.
    std::optional<uint32_t> m_firstPacketOfNextFrame;

    struct StaleRun {
        Clock::time_point start, newestAt;
        uint64_t newestFrame;
        uint32_t advances; // how often a frame was newer than all before
    };
    std::optional<StaleRun> m_staleRun;

    struct Jump {
        // Start of the first jump that was not proven real before the next one. The stream can be
        // hidden from here on.
        uint64_t from;
        uint64_t to;
        uint64_t followers; // since `from`, without those since `to`
    };
    Jump m_lastJump{};
    NowFn m_now;

    void noteJump(const uint64_t videoFrameIndex, const bool isAhead);
    bool isHiddenStream(const uint64_t videoFrameIndex);

    std::vector<std::vector<std::uint8_t>> m_marks;
    std::vector<std::uint8_t> m_frameBuffer;
    std::vector<uint32_t> m_receivedDataShards;
    std::vector<uint32_t> m_receivedParityShards;
    std::vector<bool> m_recoveredPacket;
    std::vector<std::uint8_t*> m_shards;

    struct ReedSolomon final {

        std::vector<std::uint8_t> m_rs_buf{};
        reed_solomon* m_rs{ nullptr };
        
        ReedSolomon(const ReedSolomon&) = delete;
        ReedSolomon& operator=(const ReedSolomon&) = delete;

        ReedSolomon() noexcept = default;
        ReedSolomon(ReedSolomon&& src) noexcept = default;
        ReedSolomon& operator=(ReedSolomon&& src) noexcept = default;

        bool isValid() const noexcept {
            return m_rs != nullptr;
        }

		bool init(const std::uint32_t data_shards, const std::uint32_t parity_shards) {
            const size_t newSize = reed_solomon_bufsize(data_shards, parity_shards);
            if (m_rs_buf.size() < newSize) {
                m_rs_buf.resize(newSize);
            }
            m_rs = reed_solomon_new_static(m_rs_buf.data(), newSize, 
                static_cast<int>(data_shards),
                static_cast<int>(parity_shards));
            return isValid();
		}

        int reconstruct(uint8_t** shards, uint8_t* marks, std::uint32_t nr_shards, std::uint32_t bs) {
            if (!isValid()) {
                return -1;
            }
            return reed_solomon_reconstruct(m_rs, shards, marks, 
                static_cast<int>(nr_shards),
                static_cast<int>(bs));
        }
	};
    ReedSolomon m_rs{};

    // In the current frame and not received yet. Padding is never sent and is marked received.
    bool isMissing(const std::uint32_t fecIndex) const {
        return fecIndex < m_totalShards * m_shardPackets &&
               m_marks[fecIndex % m_shardPackets][fecIndex / m_shardPackets] != 0;
    }

    static std::once_flag reed_solomon_initialized;
};

#endif //ALVRCLIENT_FEC_H
