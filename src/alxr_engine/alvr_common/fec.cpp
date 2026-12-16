#include <vector>
#include <algorithm>
#include <utility>
#include <stdlib.h>
#include <inttypes.h>
#include "fec.h"
#include "packet_types.h"
#include <cstring>

namespace {
    inline void LOGI(...) {}
    inline void LOGE(...) {}
    inline void FrameLog(uint64_t /*frameIndex*/, const char*/*format*/, ...) {}

    // Packets at most this many frames behind are late; further back, the sender restarted.
    constexpr const std::uint64_t MaxStaleFrameDistance = 256;
    // A wrong frame index can hide the stream. If only packets of frames that it skipped keep
    // coming for this long, from newer and newer ones, they are the stream.
    constexpr const std::chrono::milliseconds MaxStaleTime{ 500 };
    constexpr const std::chrono::milliseconds MaxStalePause{ 100 };
    constexpr const std::uint32_t MinNewerFrames = 16;
    // This many frames in their turn after a jump prove it real. Half as many as above, so that
    // copies of them cannot pass for a stream.
    constexpr const std::uint64_t MinFollowers = MinNewerFrames / 2;

    // Only guards the buffer size against a nonsensical header.
    constexpr const std::uint32_t MaxFrameByteSize = 64u * 1024u * 1024u;

    constexpr inline bool IsValidFrameHeader(const VideoFrame& header) {
        return header.frameByteSize > 0 &&
               header.frameByteSize <= MaxFrameByteSize &&
               header.fecPercentage > 0 &&
               header.fecPercentage <= 100;
    }

    // All packets of a frame share these values. If only one differs, it is damaged.
    constexpr inline bool IsSameFrame(const VideoFrame& a, const VideoFrame& b) {
        return a.sentTime == b.sentTime || a.trackingFrameIndex == b.trackingFrameIndex;
    }
}

std::once_flag FECQueue::reed_solomon_initialized{};

FECQueue::FECQueue(NowFn now)
: m_currentFrame {
    .type = ALVR_PACKET_TYPE_VIDEO_FRAME,
    .packetCounter = 0,
    .trackingFrameIndex = 0,
    .videoFrameIndex = UINT64_MAX,
    .sentTime = 0,
    .frameByteSize = 0,
    .fecIndex = 0,
    .fecPercentage = 0
  },
  m_shardPackets(0),
  m_blockSize(0),
  m_totalDataShards(0),
  m_totalParityShards(0),
  m_totalShards(0),
  m_now(now)
{
    std::call_once(reed_solomon_initialized, reed_solomon_init);
}

void FECQueue::noteJump(const uint64_t videoFrameIndex, const bool isAhead) {
    if (isAhead) {
        m_lastJump.followers += m_currentFrame.videoFrameIndex - m_lastJump.to;
        if (m_lastJump.followers >= MinFollowers) {
            m_lastJump.from = m_currentFrame.videoFrameIndex; // its other packets may still come
            m_lastJump.followers = 0;
        }
    } else {
        // The first frame, or the count restarted: this may not be where.
        m_lastJump.from = 0;
        m_lastJump.followers = 0;
    }
    m_lastJump.to = videoFrameIndex;
}

// Call for each packet of an older frame. Returns true if they are not late but the stream.
bool FECQueue::isHiddenStream(const uint64_t videoFrameIndex) {
    // The jump was real, or this is from before it: decoded already, or lost.
    if (m_currentFrame.videoFrameIndex - m_lastJump.to >= MinFollowers ||
        videoFrameIndex < m_lastJump.from) {
        return false;
    }

    const auto now = m_now();
    // Repeats do not count, or they would keep a run going.
    if (!m_staleRun || now - m_staleRun->newestAt > MaxStalePause) {
        m_staleRun = StaleRun{ now, now, videoFrameIndex, 0 };
        return false;
    }

    auto& run = *m_staleRun;
    if (videoFrameIndex <= run.newestFrame) {
        return false;
    }

    run.newestFrame = videoFrameIndex;
    run.newestAt = now;
    ++run.advances;
    return run.advances >= MinNewerFrames && now - run.start >= MaxStaleTime;
}

// Add packet to queue. packet must point to buffer whose size=ALVR_MAX_PACKET_SIZE.
void FECQueue::addVideoPacket(const VideoFrame& packet, const FECQueue::VideoPacket& vidFrameBuffer, bool& fecFailure) {
    const bool hasFrame = m_frameState != FrameState::NoFrame && m_frameState != FrameState::SkipNext;
    if (hasFrame && packet.videoFrameIndex < m_currentFrame.videoFrameIndex &&
        m_currentFrame.videoFrameIndex - packet.videoFrameIndex <= MaxStaleFrameDistance &&
        !isHiddenStream(packet.videoFrameIndex)) {
        // Late packet of an earlier frame; starting over would discard the current one.
        LOGI("Stale packet. videoFrame=%llu currentVideoFrame=%llu",
             packet.videoFrameIndex, m_currentFrame.videoFrameIndex);
        return;
    }

    const bool isNextFrame = !hasFrame || m_currentFrame.videoFrameIndex != packet.videoFrameIndex;
    const bool isConflicting = !isNextFrame && !IsSameFrame(packet, m_currentFrame);
    // The packets contradict each other, and the first can have a wrong frame index: go on with
    // the second.
    const bool startOver = isConflicting && m_acceptedPackets <= 1 &&
                           m_frameState != FrameState::Finished && IsValidFrameHeader(packet);
    if (isNextFrame || startOver) {
        m_staleRun.reset();
        m_acceptedPackets = 0;
        if (isNextFrame && !(hasFrame && packet.videoFrameIndex == m_currentFrame.videoFrameIndex + 1)) {
            noteJump(packet.videoFrameIndex, hasFrame && packet.videoFrameIndex > m_currentFrame.videoFrameIndex);
        }
    
        if (isNextFrame && (m_frameState == FrameState::Assembling || m_frameState == FrameState::Unusable)) {
            FrameLog(m_currentFrame.trackingFrameIndex,
                     "Previous frame cannot be recovered. videoFrame=%llu shards=%u:%u frameByteSize=%d"
                     " fecPercentage=%d m_totalShards=%u m_shardPackets=%u m_blockSize=%u",
                     m_currentFrame.videoFrameIndex,
                     m_totalDataShards,
                     m_totalParityShards,
                     m_currentFrame.frameByteSize, m_currentFrame.fecPercentage, m_totalShards,
                     m_shardPackets, m_blockSize);
            for (uint32_t packet = 0; packet < m_shardPackets; ++packet) {
                FrameLog(m_currentFrame.trackingFrameIndex,
                         "packetIndex=%d, shards=%u:%u",
                         packet, m_receivedDataShards[packet], m_receivedParityShards[packet]);
            }
            fecFailure = true;
        }
        m_currentFrame = packet;
        const bool skipFrame = m_frameState == FrameState::SkipNext;
        m_frameState = skipFrame ? FrameState::Finished : FrameState::Unusable; // until set up below
        // Stays empty unless this frame turns out to tell where the next one starts.
        auto expectedStartPacket = std::exchange(m_firstPacketOfNextFrame, std::nullopt);
        if (startOver) {
            expectedStartPacket.reset(); // it came from the packet that is not believed
        }

        if (!IsValidFrameHeader(m_currentFrame)) {
            // The frame counts as lost; the next frame reports the failure.
            LOGE("Invalid frame header. videoFrame=%llu frameByteSize=%u fecPercentage=%u",
                 m_currentFrame.videoFrameIndex, m_currentFrame.frameByteSize, m_currentFrame.fecPercentage);
            return;
        }

        const uint32_t fecDataPackets = (packet.frameByteSize + ALVR_MAX_VIDEO_BUFFER_SIZE - 1) /
                                  ALVR_MAX_VIDEO_BUFFER_SIZE;
        m_shardPackets = CalculateFECShardPackets(m_currentFrame.frameByteSize,
                                                  m_currentFrame.fecPercentage);
        m_blockSize = m_shardPackets * ALVR_MAX_VIDEO_BUFFER_SIZE;

        m_totalDataShards = (m_currentFrame.frameByteSize + m_blockSize - 1) / m_blockSize;
        m_totalParityShards = CalculateParityShards(m_totalDataShards,
                                                    m_currentFrame.fecPercentage);
        m_totalShards = m_totalDataShards + m_totalParityShards;

        m_recoveredPacket.clear();
        m_recoveredPacket.resize(m_shardPackets);

        m_receivedDataShards.clear();
        m_receivedDataShards.resize(m_shardPackets);
        m_receivedParityShards.clear();
        m_receivedParityShards.resize(m_shardPackets);

        m_shards.resize(m_totalShards);

        if (!m_rs.init(m_totalDataShards, m_totalParityShards)) {
            return;
        }

        m_marks.resize(m_shardPackets);
        for (uint32_t i = 0; i < m_shardPackets; ++i) {
            m_marks[i].resize(m_totalShards);
            memset(&m_marks[i][0], 1, m_totalShards);
        }

        if (m_frameBuffer.size() < m_totalShards * m_blockSize) {
            // Only expand buffer for performance reason.
            m_frameBuffer.resize(m_totalShards * m_blockSize);
        }
        memset(&m_frameBuffer[0], 0, m_totalShards * m_blockSize);

        // Padding packets are not sent, so we can fill bitmap by default.
        const uint32_t padding = m_totalDataShards * m_shardPackets - fecDataPackets;
        for (uint32_t i = 0; i < padding; ++i) {
            m_marks[m_shardPackets - i - 1][m_totalDataShards - 1] = 0;
            ++m_receivedDataShards[m_shardPackets - i - 1];
        }

        // Detect a wholly lost frame from where this one starts. A packet that has no place in the
        // frame (refused below) cannot tell: the check is skipped for this frame and the next.
        if (isMissing(packet.fecIndex)) {
            // Padding lies between data and parity: it has a fecIndex but no packet counter.
            const bool isParity = packet.fecIndex >= m_totalDataShards * m_shardPackets;
            const uint32_t startPacket = packet.packetCounter - packet.fecIndex + (isParity ? padding : 0);
            if (expectedStartPacket.has_value() && *expectedStartPacket != startPacket) {
                FrameLog(m_currentFrame.trackingFrameIndex,
                         "Previous frame was completely lost. videoFrame=%llu expectedStartPacket=%u startPacket=%u currentPacket=%u",
                         m_currentFrame.videoFrameIndex, *expectedStartPacket, startPacket, packet.packetCounter);
                fecFailure = true;
            }
            m_firstPacketOfNextFrame = startPacket + m_totalShards * m_shardPackets - padding;
        }
        if (!skipFrame) {
            m_frameState = FrameState::Assembling;
        }

        FrameLog(m_currentFrame.trackingFrameIndex,
                 "Start new frame. videoFrame=%llu frameByteSize=%d fecPercentage=%d m_totalDataShards=%u m_totalParityShards=%u"
                 " m_totalShards=%u m_shardPackets=%u m_blockSize=%u",
                 m_currentFrame.videoFrameIndex, m_currentFrame.frameByteSize, m_currentFrame.fecPercentage, m_totalDataShards,
                 m_totalParityShards, m_totalShards, m_shardPackets, m_blockSize);
    }
    if (m_frameState != FrameState::Assembling) {
        return;
    }
    if ((isConflicting && !startOver) ||
        packet.frameByteSize != m_currentFrame.frameByteSize ||
        packet.fecPercentage != m_currentFrame.fecPercentage ||
        !isMissing(packet.fecIndex)) {
        LOGE("Invalid or duplicate packet. packetCounter=%u fecIndex=%u", packet.packetCounter, packet.fecIndex);
        return;
    }
    const uint32_t shardIndex = packet.fecIndex / m_shardPackets;
    const uint32_t packetIndex = packet.fecIndex % m_shardPackets;
    // Only the packet holding the frame's end may be short; another size is damage, left for FEC.
    // frameByteSize - offset cannot wrap: padding past the end is marked received, refused above.
    const uint32_t offset = packet.fecIndex * ALVR_MAX_VIDEO_BUFFER_SIZE;
    const uint32_t expectedSize = shardIndex < m_totalDataShards ?
        std::min<uint32_t>(m_currentFrame.frameByteSize - offset, ALVR_MAX_VIDEO_BUFFER_SIZE) :
        ALVR_MAX_VIDEO_BUFFER_SIZE;
    if (vidFrameBuffer.size() != expectedSize) {
        LOGE("Invalid packet size. packetCounter=%u fecIndex=%u size=%zu",
             packet.packetCounter, packet.fecIndex, vidFrameBuffer.size());
        return;
    }
    // Only now: a refused packet, such as a duplicate, does not prove that the stream is here.
    m_staleRun.reset();
    ++m_acceptedPackets;
    m_marks[packetIndex][shardIndex] = 0;
    if (shardIndex < m_totalDataShards) {
        ++m_receivedDataShards[packetIndex];
    } else {
        ++m_receivedParityShards[packetIndex];
    }

    // The rest of a shorter packet is already zero: the buffer was cleared for this frame.
    std::memcpy(&m_frameBuffer[offset], vidFrameBuffer.data(), expectedSize);
}

bool FECQueue::reconstruct() {
    if (m_frameState != FrameState::Assembling) {
        return false;
    }

    bool ret = true;
    // On server side, we encoded all buffer in one call of reed_solomon_encode.
    // But client side, we should split shards for more resilient recovery.
    for (uint32_t packet = 0; packet < m_shardPackets; ++packet) {
        if (m_recoveredPacket[packet]) {
            continue;
        }
        if (m_receivedDataShards[packet] == m_totalDataShards) {
            // We've received a full packet with no need for FEC.
            //FrameLog(m_currentFrame.frameIndex, "No need for FEC. packetIndex=%d", packet);
            m_recoveredPacket[packet] = true;
            continue;
        }
        
        const uint32_t receivedShards = m_receivedDataShards[packet] + m_receivedParityShards[packet];
        if (receivedShards < m_totalDataShards) {
            // Not enough parity data
            ret = false;
            continue;
        }

        FrameLog(m_currentFrame.trackingFrameIndex,
                 "Recovering. packetIndex=%d receivedDataShards=%d/%d receivedParityShards=%d/%d",
                 packet, m_receivedDataShards[packet], m_totalDataShards,
                 m_receivedParityShards[packet], m_totalParityShards);

        for (uint32_t i = 0; i < m_totalShards; ++i) {
            m_shards[i] = &m_frameBuffer[(i * m_shardPackets + packet) * ALVR_MAX_VIDEO_BUFFER_SIZE];
        }

        const int result = m_rs.reconstruct(m_shards.data(),
                                            &m_marks[packet][0],
                                            m_totalShards, ALVR_MAX_VIDEO_BUFFER_SIZE);
        // We should always provide enough parity to recover the missing data successfully.
        // If this fails, something is probably wrong with our FEC state.
        if (result != 0) {
            LOGE("reed_solomon_reconstruct failed.");
            return false;
        }
        m_recoveredPacket[packet] = true;
        /*
        for(int i = 0; i < m_totalShards * m_shardPackets; i++) {
            char *p = &frameBuffer[ALVR_MAX_VIDEO_BUFFER_SIZE * i];
            LOGI("Reconstructed packets. i=%d shardIndex=%d buffer=[%02X %02X %02X %02X %02X ...]", i, i / m_shardPackets, p[0], p[1], p[2], p[3], p[4]);
        }*/
    }
    if (ret) {
        m_frameState = FrameState::Finished;
        FrameLog(m_currentFrame.trackingFrameIndex, "Frame was successfully recovered by FEC.");
    }
    return ret;
}
