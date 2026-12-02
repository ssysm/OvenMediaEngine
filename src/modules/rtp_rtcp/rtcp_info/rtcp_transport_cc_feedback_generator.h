//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <utility>
#include "../rtp_packet.h"
#include "transport_cc.h"


// https://datatracker.ietf.org/doc/html/draft-holmer-rmcat-transport-wide-cc-extensions-01

class RtcpTransportCcFeedbackGenerator
{
public:
	// Flush feedback early once this many packets (or sequence span) accumulate,
	// so large bursts/keyframes get prompt congestion feedback and stay well below MTU.
	static constexpr uint32_t DEFAULT_MAX_PACKETS_PER_FEEDBACK = 100;
	// Maximum sequence span encoded in a single RTCP TWCC feedback message.
	static constexpr uint16_t MAX_SEQUENCE_GAP = 0x0800;
	// Hard upper bound on received packets encoded in one RTCP packet to stay under MTU.
	static constexpr uint32_t MAX_PACKETS_PER_RTCP_PACKET = 256;
	// Hard memory bound if packets are added without periodic feedback drains.
	static constexpr size_t MAX_PENDING_ARRIVALS = 2048;
	// Late-arriving packets within this many sequence numbers behind _next_report_seq
	// can still be acknowledged using bounded recent receipt history.
	static constexpr int64_t LATE_PACKET_WINDOW = 64;
	static constexpr size_t MAX_RECENT_HISTORY = 256;

	RtcpTransportCcFeedbackGenerator(uint8_t extension_id,
									 uint32_t sender_ssrc,
									 uint32_t max_packets_per_feedback = DEFAULT_MAX_PACKETS_PER_FEEDBACK,
									 std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now());

	bool AddReceivedRtpPacket(const std::shared_ptr<RtpPacket> &packet);
	bool AddReceivedRtpPacket(const std::shared_ptr<RtpPacket> &packet,
							  std::chrono::steady_clock::time_point arrival_time);

	// Atomically: if at least `milliseconds` elapsed since the last report, OR
	// sufficient packets have accumulated, OR a split remainder is waiting,
	// build and return the feedback packet (advancing the reporting window); else nullptr.
	std::shared_ptr<RtcpPacket> GenerateTransportCcMessageIfElapsed(uint32_t milliseconds);
	std::shared_ptr<RtcpPacket> GenerateTransportCcMessageIfElapsed(uint32_t milliseconds,
																	std::chrono::steady_clock::time_point now);

	uint32_t GetPacketStatusCount() const;
	uint32_t GetSenderSsrc() const { return _sender_ssrc; }
	bool HasPendingFeedback() const { return _has_pending.load(std::memory_order_acquire); }

private:
	void PruneRecentHistoryLocked() OV_REQUIRES(_lock);

	std::chrono::steady_clock::time_point _created_time;
	uint8_t _extension_id = 0;
	uint32_t _sender_ssrc = 0;
	uint32_t _max_packets_per_feedback = DEFAULT_MAX_PACKETS_PER_FEEDBACK;
	uint32_t _last_media_ssrc OV_GUARDED_BY(_lock) = 0;

	bool _initialized OV_GUARDED_BY(_lock) = false;
	bool _has_sent_feedback OV_GUARDED_BY(_lock) = false;
	bool _has_split_remainder OV_GUARDED_BY(_lock) = false;
	int64_t _highest_unwrapped_seq OV_GUARDED_BY(_lock) = 0;
	int64_t _next_report_seq OV_GUARDED_BY(_lock) = 0;
	std::chrono::steady_clock::time_point _last_arrival_time OV_GUARDED_BY(_lock);

	// Candidate for detecting a >32767 sequence jump / sender reset without tripping on a single outlier.
	std::optional<std::pair<uint16_t, std::chrono::steady_clock::time_point>> _discontinuity_candidate OV_GUARDED_BY(_lock);

	// Unwrapped transport-wide sequence number -> first arrival timestamp
	std::map<int64_t, std::chrono::steady_clock::time_point> _pending_arrivals OV_GUARDED_BY(_lock);
	// Bounded recent receipt history so late-arriving packets behind _next_report_seq can be acknowledged
	// without falsely marking intervening already-received packets as lost.
	std::map<int64_t, std::chrono::steady_clock::time_point> _recent_arrivals OV_GUARDED_BY(_lock);

	uint8_t _fb_pkt_count OV_GUARDED_BY(_lock) = 0;
	std::chrono::steady_clock::time_point _last_report_time OV_GUARDED_BY(_lock);
	std::atomic<bool> _has_pending{false};

	mutable ov::Mutex _lock;
};
