#ifndef ALVRCLIENT_LATENCY_COLLECTOR_H
#define ALVRCLIENT_LATENCY_COLLECTOR_H

#include <memory>
#include <vector>
#include <map>
#include <atomic>
#include <mutex>

class LatencyCollector {
public:
    static LatencyCollector &Instance();

    uint64_t getTrackingPredictionLatency() const;
    uint64_t getLatency(uint32_t i) const;
    uint64_t getPacketsLostTotal() const;
    uint64_t getPacketsLostInSecond() const;
    uint64_t getFecFailureTotal() const;
    uint64_t getFecFailureInSecond() const;
    float getFramesInSecond() const;

    // Returns a tag, never 0, for the second the loss was counted in, for packetArrivedLate.
    uint8_t packetLoss(int64_t lost);
    void packetArrivedLate(uint8_t lossTag);
    void fecFailure();

    void setTotalLatency(uint32_t latency);

    void tracking(uint64_t frameIndex);
    void estimatedSent(uint64_t frameIndex, uint64_t offset);
    void received(uint64_t frameIndex);
    void receivedFirst(uint64_t frameIndex, uint64_t videoFrameIndex);
    void receivedLast(uint64_t frameIndex);
    void decoderInput(uint64_t frameIndex);
    void decoderOutput(uint64_t frameIndex);
    void rendered1(uint64_t frameIndex);
    void rendered2(uint64_t frameIndex);
    void submit(uint64_t frameIndex);

    void resetAll();
private:
    LatencyCollector();

    uint64_t rollSecondLocked(); // m_secondMutex must be held; returns the current second
    void checkAndResetSecond();

    static LatencyCollector m_Instance;

    struct FrameTimestamp {
        uint64_t frameIndex;
        uint64_t videoFrameIndex; // the newest one with this index; they count from 1

        // Timestamp in microsec.
        uint64_t tracking;
        uint64_t estimatedSent;
        uint64_t received;
        uint64_t arrivalStart; // of videoFrameIndex; receivedFirst once it is complete
        uint64_t receivedFirst;
        uint64_t receivedLast;
        uint64_t decoderInput;
        uint64_t decoderOutput;
        uint64_t rendered1;
        uint64_t rendered2;
        uint64_t submit;
    };
    constexpr static const int MAX_FRAMES = 1024;
    std::map<uint64_t, FrameTimestamp> m_Frames = std::map<uint64_t, FrameTimestamp>();
    std::mutex m_framesMutex;
    // Held to roll the per-second counters over and to count or take back a loss or failure.
    std::mutex m_secondMutex;

    // Only used with m_secondMutex held: the counts of the second that is still running.
    uint64_t m_PacketsLostInSecond = 0;
    uint64_t m_FecFailureInSecond = 0;
    // The second m_PacketsLostPrevious belongs to (0: none yet).
    uint8_t m_PreviousSecondTag = 0;

    // Written under m_secondMutex by the receive and render threads; atomic to be read without it.
    std::atomic<uint64_t> m_StatisticsTime;
    std::atomic<uint64_t> m_PacketsLostTotal { 0 };
    std::atomic<uint64_t> m_PacketsLostPrevious { 0 };
    std::atomic<uint64_t> m_FecFailureTotal { 0 };
    std::atomic<uint64_t> m_FecFailurePrevious { 0 };

    std::atomic<uint32_t> m_ServerTotalLatency { 0 };

    // Total/Transport/Decode/Idle latency
    // Atomic because resetAll runs on another thread than submit.
    std::atomic<uint64_t> m_Latency[5]{ 0,0,0,0,0 };

    std::atomic<uint64_t> m_LastSubmit { 0 };
    std::atomic<float> m_FramesInSecond { 0 };

    // Calls setTime(frame, now) with m_framesMutex held.
    template <typename SetTime>
    void stamp(uint64_t frameIndex, SetTime &&setTime);
    // m_framesMutex must be held, also while the returned reference is used.
    FrameTimestamp & getFrame(uint64_t frameIndex);
};

#endif //ALVRCLIENT_LATENCY_COLLECTOR_H
