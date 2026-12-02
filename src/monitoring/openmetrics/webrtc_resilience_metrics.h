//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include "openmetrics_formatter.h"

namespace mon::openmetrics
{
	struct WebRtcResilienceSnapshot
	{
		uint64_t rtx_sent_packets			= 0;
		uint64_t rtx_dropped_superseded		= 0;
		uint64_t rtx_dropped_budget			= 0;
		uint64_t rtx_dropped_miss			= 0;
		uint64_t ulpfec_sent_packets		= 0;
		uint64_t shed_video_frames			= 0;
		uint64_t send_queue_dropped_packets = 0;
		std::optional<int> adaptive_playout_delay_min_ms;
	};

	// Lock-free relaxed atomic counters updated on the WebRTC hot path and read on scrape.
	class WebRtcResilienceCounters
	{
	public:
		void IncRtxSentPackets(uint64_t count = 1)
		{
			_rtx_sent_packets.fetch_add(count, std::memory_order_relaxed);
		}

		void IncRtxDroppedSuperseded(uint64_t count = 1)
		{
			_rtx_dropped_superseded.fetch_add(count, std::memory_order_relaxed);
		}

		void IncRtxDroppedBudget(uint64_t count = 1)
		{
			_rtx_dropped_budget.fetch_add(count, std::memory_order_relaxed);
		}

		void IncRtxDroppedMiss(uint64_t count = 1)
		{
			_rtx_dropped_miss.fetch_add(count, std::memory_order_relaxed);
		}

		void IncUlpfecSentPackets(uint64_t count = 1)
		{
			_ulpfec_sent_packets.fetch_add(count, std::memory_order_relaxed);
		}

		void IncShedVideoFrames(uint64_t count = 1)
		{
			_shed_video_frames.fetch_add(count, std::memory_order_relaxed);
		}

		void IncSendQueueDroppedPackets(uint64_t count = 1)
		{
			_send_queue_dropped_packets.fetch_add(count, std::memory_order_relaxed);
		}

		uint64_t GetSendQueueDroppedPackets() const
		{
			return _send_queue_dropped_packets.load(std::memory_order_relaxed);
		}

		WebRtcResilienceSnapshot Snapshot(std::optional<int> adaptive_playout_delay_min_ms = std::nullopt) const
		{
			WebRtcResilienceSnapshot snap;
			snap.rtx_sent_packets			   = _rtx_sent_packets.load(std::memory_order_relaxed);
			snap.rtx_dropped_superseded		   = _rtx_dropped_superseded.load(std::memory_order_relaxed);
			snap.rtx_dropped_budget			   = _rtx_dropped_budget.load(std::memory_order_relaxed);
			snap.rtx_dropped_miss			   = _rtx_dropped_miss.load(std::memory_order_relaxed);
			snap.ulpfec_sent_packets		   = _ulpfec_sent_packets.load(std::memory_order_relaxed);
			snap.shed_video_frames			   = _shed_video_frames.load(std::memory_order_relaxed);
			snap.send_queue_dropped_packets	   = _send_queue_dropped_packets.load(std::memory_order_relaxed);
			snap.adaptive_playout_delay_min_ms = adaptive_playout_delay_min_ms;
			return snap;
		}

	private:
		std::atomic<uint64_t> _rtx_sent_packets{0};
		std::atomic<uint64_t> _rtx_dropped_superseded{0};
		std::atomic<uint64_t> _rtx_dropped_budget{0};
		std::atomic<uint64_t> _rtx_dropped_miss{0};
		std::atomic<uint64_t> _ulpfec_sent_packets{0};
		std::atomic<uint64_t> _shed_video_frames{0};
		std::atomic<uint64_t> _send_queue_dropped_packets{0};
	};

	void DeclareWebRtcStreamResilienceFamilies(OpenMetricsBuilder &builder);
	void AppendWebRtcStreamResilienceSamples(OpenMetricsBuilder &builder,
											 const std::vector<Label> &stream_labels,
											 const WebRtcResilienceSnapshot &snapshot);

	void DeclareWebRtcSessionResilienceFamilies(OpenMetricsBuilder &builder);
	void AppendWebRtcSessionResilienceSamples(OpenMetricsBuilder &builder,
											  const std::vector<Label> &session_labels,
											  const WebRtcResilienceSnapshot &snapshot);
}  // namespace mon::openmetrics
