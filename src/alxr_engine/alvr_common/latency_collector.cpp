#include "latency_collector.h"
#include <chrono>
#include <utility>

namespace {
#if 0//def __linux__
    struct XrSteadyClock : std::chrono::steady_clock
    {
        using time_point = std::chrono::time_point<XrSteadyClock, duration>;
        constexpr static const bool is_steady = true;
        static inline time_point now() noexcept
        {
            using namespace std::chrono;
            struct timespec ts;
            clock_gettime(CLOCK_BOOTTIME, &ts);
            return time_point(seconds(ts.tv_sec) + nanoseconds(ts.tv_nsec));
        }
    };
#else
    using XrSteadyClock = std::chrono::steady_clock;
#endif
    constexpr const std::uint64_t USECS_IN_SEC = 1000 * 1000;

    inline std::uint64_t getTimestampUs() {
        using namespace std::chrono;
        using ClockType = XrSteadyClock;
        static_assert(ClockType::is_steady);
        using microsecondsU64 = duration<std::uint64_t, microseconds::period>;
        return duration_cast<microsecondsU64>(ClockType::now().time_since_epoch()).count();
    }
    inline void FrameLog(...) {}

    inline std::uint64_t currentSecond() {
        return getTimestampUs() / USECS_IN_SEC;
    }
    // One-byte tag for a second, never 0. Repeats every 255 s, far longer than a packet is late.
    inline std::uint8_t secondTag(const std::uint64_t second) {
        return static_cast<std::uint8_t>(1 + second % 255);
    }
    // For a counter whose writers all hold m_secondMutex.
    inline void decrementIfPositive(auto& counter) {
        if (counter > 0)
            --counter;
    }
}

LatencyCollector LatencyCollector::m_Instance;

LatencyCollector::LatencyCollector()
: m_StatisticsTime(currentSecond()) {
}

LatencyCollector::FrameTimestamp &LatencyCollector::getFrame(uint64_t frameIndex) {
    if (m_Frames.size() > MAX_FRAMES) {
        m_Frames.erase(m_Frames.cbegin());
    }
    auto &frame = m_Frames[frameIndex];
    frame.frameIndex = frameIndex;
    return frame;
}

void LatencyCollector::setTotalLatency(uint32_t latency) {
    if (latency < 2e5)
        m_ServerTotalLatency.store(latency * 0.05 + m_ServerTotalLatency.load() * 0.95);
}
template <typename SetTime>
void LatencyCollector::stamp(const uint64_t frameIndex, SetTime &&setTime) {
    const auto now = getTimestampUs();
    std::scoped_lock<std::mutex> lock(m_framesMutex);
    setTime(getFrame(frameIndex), now);
}
void LatencyCollector::tracking(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.tracking = now; });
}
void LatencyCollector::estimatedSent(uint64_t frameIndex, uint64_t offset) {
    stamp(frameIndex, [offset](auto &frame, const uint64_t now) { frame.estimatedSent = now + offset; });
}
void LatencyCollector::received(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.received = now; }); // Round trip
}
void LatencyCollector::receivedFirst(uint64_t frameIndex, uint64_t videoFrameIndex) {
    stamp(frameIndex, [videoFrameIndex](auto &frame, const uint64_t now) {
        // A late packet of a frame that was already received must not move its start time, but a
        // newer frame can have the same tracking index.
        if (videoFrameIndex > frame.videoFrameIndex) {
            frame.arrivalStart = now;
            frame.videoFrameIndex = videoFrameIndex;
        }
    });
}
void LatencyCollector::receivedLast(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) {
        // Only now: until then, an earlier frame with this index can still be shown.
        frame.receivedFirst = frame.arrivalStart;
        frame.receivedLast = now;
    });
}
void LatencyCollector::decoderInput(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.decoderInput = now; });
}
void LatencyCollector::decoderOutput(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.decoderOutput = now; });
}
void LatencyCollector::rendered1(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.rendered1 = now; });
}
void LatencyCollector::rendered2(uint64_t frameIndex) {
    stamp(frameIndex, [](auto &frame, const uint64_t now) { frame.rendered2 = now; });
}

void LatencyCollector::submit(uint64_t frameIndex) {
    FrameTimestamp timestamp;
    {
        std::scoped_lock<std::mutex> lock(m_framesMutex);
        timestamp = getFrame(frameIndex);
    }
    timestamp.submit = getTimestampUs();

    // A figure is 0 (not measured) unless both its times were taken, in order. Times can be 0:
    // decoder output is not always matched to its frame, and a tracking packet's reply can be lost.
    const auto span = [](const uint64_t from, const uint64_t to) -> uint64_t {
        return from != 0 && to > from ? to - from : 0;
    };
    m_Latency[0] = span(timestamp.tracking, timestamp.submit);
    m_Latency[2] = span(timestamp.decoderInput, timestamp.decoderOutput);
    m_Latency[3] = span(timestamp.tracking, timestamp.received) / 2;
    m_Latency[1] = span(timestamp.receivedFirst, timestamp.receivedLast) + m_Latency[3];
    m_Latency[4] = span(timestamp.decoderOutput, timestamp.rendered2);

    checkAndResetSecond();

    m_FramesInSecond = 1000000.0 / (timestamp.submit - m_LastSubmit);
    m_LastSubmit = timestamp.submit;
#ifndef NDEBUG
    FrameLog(frameIndex, "totalLatency=%.1f transportLatency=%.1f decodeLatency=%.1f renderLatency1=%.1f renderLatency2=%.1f"
            , m_Latency[0] / 1000.0, m_Latency[1] / 1000.0, m_Latency[2] / 1000.0
            , (timestamp.rendered2 - timestamp.decoderOutput) / 1000.0
            , (timestamp.submit - timestamp.rendered2) / 1000.0);
#endif
}

void LatencyCollector::resetAll() {
    {
        std::scoped_lock lock(m_secondMutex);
        m_PacketsLostTotal = 0;
        m_PacketsLostInSecond = 0;
        m_PacketsLostPrevious = 0;
        m_PreviousSecondTag = 0;

        m_FecFailureTotal = 0;
        m_FecFailureInSecond = 0;
        m_FecFailurePrevious = 0;

        m_StatisticsTime = currentSecond();
    }

    m_FramesInSecond = 0;
    m_LastSubmit = 0;

    for(int i = 0; i < 5; i++) {
        m_Latency[i] = 0;
    }

    {
        std::scoped_lock l(m_framesMutex);
        m_Frames.clear();
    }
    m_ServerTotalLatency.store(0);
}

// The clock is read under the lock: a time read before waiting could roll the counters back.
uint64_t LatencyCollector::rollSecondLocked() {
    const uint64_t current = currentSecond();
    const uint64_t previous = m_StatisticsTime.load();
    if (previous == current)
        return current;
    m_PacketsLostPrevious = std::exchange(m_PacketsLostInSecond, 0);
    m_FecFailurePrevious = std::exchange(m_FecFailureInSecond, 0);
    m_PreviousSecondTag = secondTag(previous);
    // Last: checkAndResetSecond reads it without the lock to see that the rollover is done.
    m_StatisticsTime = current;
    return current;
}

void LatencyCollector::checkAndResetSecond() {
    // Called for every frame: the lock is only taken when the second has changed.
    if (m_StatisticsTime.load() == currentSecond())
        return;
    std::scoped_lock lock(m_secondMutex);
    rollSecondLocked();
}

// Below, m_secondMutex is held so a rollover cannot split counting from tagging (rare paths).
std::uint8_t LatencyCollector::packetLoss(int64_t lost) {
    std::scoped_lock lock(m_secondMutex);
    const uint64_t current = rollSecondLocked();

    m_PacketsLostTotal += lost;
    m_PacketsLostInSecond += lost;
    return secondTag(current);
}

void LatencyCollector::packetArrivedLate(const std::uint8_t lossTag) {
    std::scoped_lock lock(m_secondMutex);
    const uint64_t current = rollSecondLocked();
    // Undo one packetLoss count, in its second if still held; counters may have been reset since.
    decrementIfPositive(m_PacketsLostTotal);
    if (lossTag == secondTag(current))
        decrementIfPositive(m_PacketsLostInSecond);
    else if (lossTag == m_PreviousSecondTag)
        decrementIfPositive(m_PacketsLostPrevious);
}

void LatencyCollector::fecFailure() {
    std::scoped_lock lock(m_secondMutex);
    rollSecondLocked();

    m_FecFailureTotal++;
    m_FecFailureInSecond++;
}

uint64_t LatencyCollector::getTrackingPredictionLatency() const {
    const auto predictionLatency = m_ServerTotalLatency.load();
    return predictionLatency > 2e5 ? 2e5 : predictionLatency;
}

uint64_t LatencyCollector::getLatency(uint32_t i) const {
    return m_Latency[i];
}
uint64_t LatencyCollector::getPacketsLostTotal() const {
    return m_PacketsLostTotal;
}
uint64_t LatencyCollector::getPacketsLostInSecond() const {
    return m_PacketsLostPrevious;
}
uint64_t LatencyCollector::getFecFailureTotal() const {
    return m_FecFailureTotal;
}
uint64_t LatencyCollector::getFecFailureInSecond() const {
    return m_FecFailurePrevious;
}
float LatencyCollector::getFramesInSecond() const {
    return m_FramesInSecond;
}

LatencyCollector &LatencyCollector::Instance() {
    return m_Instance;
}

void decoderInput(long long frameIndex) {
    LatencyCollector::Instance().decoderInput((uint64_t)frameIndex);
}

void decoderOutput(long long frameIndex) {
    LatencyCollector::Instance().decoderOutput((uint64_t)frameIndex);
}
