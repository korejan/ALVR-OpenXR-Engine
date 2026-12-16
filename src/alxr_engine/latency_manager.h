#pragma once
#ifndef ALXR_LATENCY_MANAGER_H
#define ALXR_LATENCY_MANAGER_H

#include "latency_collector.h"
#include <array>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <optional>
#include <shared_mutex>

struct VideoFrame;
struct TimeSync;
struct TrackingInfo;

struct LatencyManager
{
	void OnPreVideoPacketRecieved(const VideoFrame& header);

	struct PacketRecievedStatus
	{
		bool complete;
		bool fecFailed;
	};
	void OnPostVideoPacketRecieved
	(
		const VideoFrame& header,
		const PacketRecievedStatus& status
	);
	void OnVideoPacketsSkipped() { m_rt_state.skipPending = true; }
	void OnTimeSyncRecieved(const TimeSync& timeSync);

	// Also for a frame shown again: its figures are resent, as the server takes them as they are.
	inline void SubmitAndSync(const std::uint64_t frameIndex)
	{
		if (frameIndex == std::uint64_t(-1))
			return;
		LatencyCollector::Instance().submit(frameIndex);
		SendTimeSync();
	}

	inline void ResetAll() {
		m_rt_state.nextVideoSequence.reset();
		m_rt_state.skipPending = false;
		m_rt_state.lastFrameIndex = 0;
		m_rt_state.timeDiff = 0;
		m_timeSyncSequence = uint64_t(-1);
		LatencyCollector::Instance().resetAll();
	}
	
	using SendFn = void (*)(const TrackingInfo* data);
	using TimeSyncSendFn = void (*)(const TimeSync* data);
	using VideoErrorReportSendFn = void (*)();
	struct CallbackCtx {
		SendFn					sendFn;
		TimeSyncSendFn			timeSyncSendFn;
		VideoErrorReportSendFn	videoErrorReportSendFn;
	};
	void Init(const CallbackCtx& ctx)
	{
		m_callbackCtx = ctx;
		ResetAll();
	}
	static LatencyManager& Instance() { return m_instance; }

private:
	void ProcessVideoSeq(const VideoFrame& header);
	void SendPacketLossReport
	(
		const std::uint32_t fromPacketCounter,
		const std::uint32_t toPacketCounter
	);
	void SendTimeSync();

	CallbackCtx m_callbackCtx {
		.sendFn = nullptr,
		.timeSyncSendFn = nullptr
	};

	std::uint64_t m_timeSyncSequence = uint64_t(-1);
	// Power of two that divides 2^32, so the slot of a counter stays the same across the wrap.
	static constexpr const std::int32_t SeqWindow = 4096;
	static constexpr const std::uint8_t Arrived = 0; // never a packetLoss tag
	struct RecieveThreadState
	{
		std::atomic<std::int64_t>  timeDiff{ 0 };
		std::uint64_t lastFrameIndex = 0;
		std::optional<std::uint32_t> nextVideoSequence; // empty until the first packet
		bool skipPending = false; // the next gap was made by OnVideoPacketsSkipped
		// Per packet counter of the last SeqWindow packets: Arrived, or the packetLoss tag it was
		// counted as lost with. Tells a late packet, whose loss is taken back, from a duplicate.
		std::array<std::uint8_t, SeqWindow> lossTags{};
	};
	RecieveThreadState m_rt_state{};

	static LatencyManager m_instance;
};
#endif //ALXR_LATENCY_MANAGER_H
