//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================

#include "rtcp_transport_cc_feedback_generator.h"

#include <algorithm>
#include <atomic>

#include "../rtp_header_extension/rtp_header_extension_transport_cc.h"

#define OV_LOG_TAG "transport-cc"

RtcpTransportCcFeedbackGenerator::RtcpTransportCcFeedbackGenerator(
	uint8_t extension_id,
	uint32_t sender_ssrc,
	uint32_t max_packets_per_feedback,
	std::chrono::steady_clock::time_point start_time)
	: _created_time(start_time),
	  _extension_id(extension_id),
	  _sender_ssrc(sender_ssrc),
	  _max_packets_per_feedback(max_packets_per_feedback),
	  _last_arrival_time(start_time),
	  _last_report_time(start_time)
{
}

void RtcpTransportCcFeedbackGenerator::PruneRecentHistoryLocked()
{
	while (_recent_arrivals.size() > MAX_RECENT_HISTORY)
	{
		_recent_arrivals.erase(_recent_arrivals.begin());
	}
	int64_t min_keep = _next_report_seq - static_cast<int64_t>(MAX_RECENT_HISTORY);
	while (_recent_arrivals.empty() == false && _recent_arrivals.begin()->first < min_keep)
	{
		_recent_arrivals.erase(_recent_arrivals.begin());
	}
}

bool RtcpTransportCcFeedbackGenerator::AddReceivedRtpPacket(const std::shared_ptr<RtpPacket> &packet)
{
	return AddReceivedRtpPacket(packet, std::chrono::steady_clock::now());
}

bool RtcpTransportCcFeedbackGenerator::AddReceivedRtpPacket(
	const std::shared_ptr<RtpPacket> &packet,
	std::chrono::steady_clock::time_point arrival_time)
{
	if (packet == nullptr || packet->IsAvailable() == false)
	{
		return false;
	}

	// Extension read uses only the packet (local) and _extension_id (set once in
	// ctor), so it stays outside the lock; a packet without it never contends.
	auto wide_sequence_number_opt = packet->GetExtension<uint16_t>(_extension_id);
	if (wide_sequence_number_opt.has_value() == false)
	{
		static std::atomic<int> log_remaining{10};
		int cur = log_remaining.load(std::memory_order_relaxed);
		while (cur > 0 && log_remaining.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed) == false)
		{
		}
		if (cur > 0)
		{
			logtw("AddReceivedRtpPacket: There is no transport-wide sequence number in the RTP header extension : %s", packet->Dump().CStr());
		}
		return false;
	}

	auto wide_sequence_number = wide_sequence_number_opt.value();
	logtt("AddReceivedRtpPacket: wide_seq(%u) %s", wide_sequence_number, packet->Dump().CStr());

	ov::LockGuard<ov::Mutex> lock(_lock);

	int64_t unwrapped_seq = 0;
	if (_initialized == false)
	{
		_initialized = true;
		unwrapped_seq = static_cast<int64_t>(wide_sequence_number);
		_highest_unwrapped_seq = unwrapped_seq;
		_next_report_seq = unwrapped_seq;
	}
	else
	{
		int16_t delta = static_cast<int16_t>(wide_sequence_number - static_cast<uint16_t>(_highest_unwrapped_seq));
		unwrapped_seq = _highest_unwrapped_seq + static_cast<int64_t>(delta);

		if (unwrapped_seq < _next_report_seq)
		{
			int64_t behind = _next_report_seq - unwrapped_seq;

			// Case 1: Startup reordering before any feedback has been sent (e.g. seq 0 then seq 65535).
			if (_has_sent_feedback == false && (_highest_unwrapped_seq - unwrapped_seq) < MAX_SEQUENCE_GAP)
			{
				_next_report_seq = unwrapped_seq;
				_discontinuity_candidate.reset();
			}
			// Case 2: Recent late packet within the bounded history window.
			else if (behind <= LATE_PACKET_WINDOW)
			{
				_discontinuity_candidate.reset();
				if (_recent_arrivals.find(unwrapped_seq) != _recent_arrivals.end())
				{
					// Already acknowledged as received; ignore duplicate.
					return false;
				}

				// Re-include already-received intervening packets from recent history so
				// pulling _next_report_seq back does not falsely mark them as lost.
				for (auto hist_it = _recent_arrivals.upper_bound(unwrapped_seq);
					 hist_it != _recent_arrivals.end() && hist_it->first < _next_report_seq;
					 ++hist_it)
				{
					_pending_arrivals.emplace(hist_it->first, hist_it->second);
				}
				_next_report_seq = unwrapped_seq;
			}
			// Case 3: Far outside the late window — either a stale outlier or a jump > half 16-bit space.
			else
			{
				bool idle_resync = _pending_arrivals.empty() &&
								   (arrival_time - _last_arrival_time) >= std::chrono::seconds(2);
				bool confirmed_jump = false;
				int16_t cand_delta = 0;
				if (_discontinuity_candidate.has_value())
				{
					cand_delta = static_cast<int16_t>(wide_sequence_number - _discontinuity_candidate->first);
					if (cand_delta > 0 && cand_delta <= 64)
					{
						confirmed_jump = true;
					}
				}

				if (idle_resync || confirmed_jump)
				{
					logtd("AddReceivedRtpPacket: resync after large jump/discontinuity -> wide_seq(%u)", wide_sequence_number);
					auto saved_candidate = _discontinuity_candidate;
					_pending_arrivals.clear();
					_recent_arrivals.clear();
					_has_sent_feedback = false;
					_has_split_remainder = false;
					_discontinuity_candidate.reset();

					unwrapped_seq = static_cast<int64_t>(wide_sequence_number);
					_highest_unwrapped_seq = unwrapped_seq;
					_next_report_seq = unwrapped_seq;

					if (confirmed_jump && saved_candidate.has_value())
					{
						int64_t cand_unwrapped = unwrapped_seq - static_cast<int64_t>(cand_delta);
						_next_report_seq = cand_unwrapped;
						_pending_arrivals.emplace(cand_unwrapped, saved_candidate->second);
					}
				}
				else
				{
					_discontinuity_candidate = std::make_pair(wide_sequence_number, arrival_time);
					logtd("AddReceivedRtpPacket: ignoring out-of-window wide_seq(%u) behind next_report_seq(%" PRId64 ")",
						  wide_sequence_number, _next_report_seq);
					return false;
				}
			}
		}
		else
		{
			_discontinuity_candidate.reset();

			if (unwrapped_seq > _highest_unwrapped_seq)
			{
				_highest_unwrapped_seq = unwrapped_seq;
			}

			// If the window is empty and the sender jumped forward past MAX_SEQUENCE_GAP
			// (e.g., long outage or sender reset), resync the window start.
			if (_pending_arrivals.empty() && (unwrapped_seq - _next_report_seq) >= MAX_SEQUENCE_GAP)
			{
				logtd("AddReceivedRtpPacket: resync window start %" PRId64 " -> %" PRId64,
					  _next_report_seq, unwrapped_seq);
				_next_report_seq = unwrapped_seq;
				_recent_arrivals.clear();
			}
		}
	}

	// Keep only the first arrival time for duplicate sequence numbers (draft-holmer section 3.1.5).
	if (_recent_arrivals.find(unwrapped_seq) != _recent_arrivals.end())
	{
		return false;
	}
	auto [it, inserted] = _pending_arrivals.emplace(unwrapped_seq, arrival_time);
	if (inserted == false)
	{
		return false;
	}
	(void)it;
	_last_media_ssrc = packet->Ssrc();
	_last_arrival_time = arrival_time;

	// Bound memory if packets arrive without feedback generation draining them.
	if (_pending_arrivals.size() > MAX_PENDING_ARRIVALS)
	{
		size_t excess = _pending_arrivals.size() - MAX_PENDING_ARRIVALS;
		auto erase_end = _pending_arrivals.begin();
		std::advance(erase_end, static_cast<std::ptrdiff_t>(excess));
		_pending_arrivals.erase(_pending_arrivals.begin(), erase_end);
		if (_pending_arrivals.empty() == false && _next_report_seq < _pending_arrivals.begin()->first)
		{
			_next_report_seq = _pending_arrivals.begin()->first;
		}
	}

	_has_pending.store(_pending_arrivals.empty() == false, std::memory_order_release);
	return true;
}

uint32_t RtcpTransportCcFeedbackGenerator::GetPacketStatusCount() const
{
	ov::LockGuard<ov::Mutex> lock(_lock);
	if (_pending_arrivals.empty())
	{
		return 0;
	}

	int64_t start_seq = _next_report_seq;
	if ((_pending_arrivals.begin()->first - start_seq) >= MAX_SEQUENCE_GAP)
	{
		start_seq = _pending_arrivals.begin()->first;
	}

	int64_t span = _pending_arrivals.rbegin()->first - start_seq + 1;
	if (span <= 0)
	{
		return 0;
	}
	return static_cast<uint32_t>(std::min<int64_t>(span, MAX_SEQUENCE_GAP));
}

std::shared_ptr<RtcpPacket> RtcpTransportCcFeedbackGenerator::GenerateTransportCcMessageIfElapsed(uint32_t milliseconds)
{
	return GenerateTransportCcMessageIfElapsed(milliseconds, std::chrono::steady_clock::now());
}

std::shared_ptr<RtcpPacket> RtcpTransportCcFeedbackGenerator::GenerateTransportCcMessageIfElapsed(
	uint32_t milliseconds,
	std::chrono::steady_clock::time_point now)
{
	ov::LockGuard<ov::Mutex> lock(_lock);

	if (_pending_arrivals.empty())
	{
		_has_split_remainder = false;
		_has_pending.store(false, std::memory_order_release);
		return nullptr;
	}

	int64_t start_seq = _next_report_seq;
	if ((_pending_arrivals.begin()->first - start_seq) >= MAX_SEQUENCE_GAP)
	{
		start_seq = _pending_arrivals.begin()->first;
	}

	int64_t span = _pending_arrivals.rbegin()->first - start_seq + 1;
	auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _last_report_time).count();
	bool enough_packets = (_max_packets_per_feedback > 0) &&
						  (_pending_arrivals.size() >= _max_packets_per_feedback ||
						   span >= static_cast<int64_t>(_max_packets_per_feedback));

	// Check elapsed and build under one lock so concurrent receives can't both
	// pass the interval check and emit feedback for the same window.
	if (_has_split_remainder == false &&
		elapsed < static_cast<int64_t>(milliseconds) &&
		enough_packets == false)
	{
		return nullptr;
	}

	auto first_it = _pending_arrivals.begin();
	int64_t first_arrival_us = std::chrono::duration_cast<std::chrono::microseconds>(first_it->second - _created_time).count();

	// Reference time in multiples of 64ms (64000us), floor-divided so the first
	// packet's delta from reference_time is always in [0, 63.75ms] (1-byte delta).
	int64_t ref_time_64ms = (first_arrival_us >= 0)
								? (first_arrival_us / 64000)
								: ((first_arrival_us - 63999) / 64000);
	int32_t ref_time_24 = static_cast<int32_t>(ref_time_64ms & 0xFFFFFF);
	if ((ref_time_24 & 0x800000) != 0)
	{
		ref_time_24 |= static_cast<int32_t>(0xFF000000);
	}

	auto transport_cc = std::make_shared<TransportCc>();
	transport_cc->SetSenderSsrc(_sender_ssrc);
	transport_cc->SetMediaSsrc(_last_media_ssrc);
	transport_cc->SetBaseSequenceNumber(static_cast<uint16_t>(start_seq));
	transport_cc->SetReferenceTime(ref_time_24);

	// Track the quantized reported arrival time in microseconds so per-packet
	// 250us rounding never accumulates drift across a burst.
	int64_t last_reported_us = ref_time_64ms * 64000;
	int64_t last_included_seq = start_seq - 1;
	uint32_t added_received = 0;

	auto it = _pending_arrivals.begin();
	while (it != _pending_arrivals.end())
	{
		int64_t seq = it->first;
		if (added_received > 0)
		{
			if ((seq - start_seq) >= MAX_SEQUENCE_GAP || added_received >= MAX_PACKETS_PER_RTCP_PACKET)
			{
				break;
			}
		}

		int64_t arrival_us = std::chrono::duration_cast<std::chrono::microseconds>(it->second - _created_time).count();
		int64_t diff_us = arrival_us - last_reported_us;
		// Round to nearest 250us tick
		int64_t delta_ticks = (diff_us >= 0) ? ((diff_us + 125) / 250) : ((diff_us - 125) / 250);

		// If the delta exceeds the 16-bit signed range (~+-8.19s), split into
		// a subsequent feedback packet with a fresh 24-bit reference_time.
		if (delta_ticks < -0x8000 || delta_ticks > 0x7FFF)
		{
			if (added_received > 0)
			{
				break;
			}
			delta_ticks = std::clamp<int64_t>(delta_ticks, -0x8000, 0x7FFF);
		}

		uint8_t delta_size = (delta_ticks >= 0 && delta_ticks <= 0xFF) ? 1 : 2;
		auto info = std::make_shared<TransportCc::PacketFeedbackInfo>(
			static_cast<uint16_t>(seq), true, delta_size, static_cast<int32_t>(delta_ticks));

		if (transport_cc->AddPacketFeedbackInfo(info) == false)
		{
			break;
		}

		last_reported_us += delta_ticks * 250;
		last_included_seq = seq;
		added_received++;
		++it;
	}

	if (added_received == 0)
	{
		return nullptr;
	}

	transport_cc->SetFeedbackPacketCount(_fb_pkt_count++);

	logtt("Generate Transport CC message : Sender SSRC(%u), Media SSRC(%u), Base Sequence Number(%u), Reference Time(%d), Packet Feedback Count(%u)",
		  transport_cc->GetSenderSsrc(), transport_cc->GetMediaSsrc(), transport_cc->GetBaseSequenceNumber(),
		  transport_cc->GetReferenceTime(), transport_cc->GetPacketStatusCount());

	auto rtcp_packet = std::make_shared<RtcpPacket>();
	if (rtcp_packet->Build(transport_cc) == false)
	{
		return nullptr;
	}

	// Record emitted packets into bounded recent history before removing from pending.
	for (auto emitted_it = _pending_arrivals.begin(); emitted_it != it; ++emitted_it)
	{
		_recent_arrivals.emplace(emitted_it->first, emitted_it->second);
	}
	_pending_arrivals.erase(_pending_arrivals.begin(), it);

	_next_report_seq = std::max(_next_report_seq, last_included_seq + 1);
	_has_sent_feedback = true;
	_has_split_remainder = (_pending_arrivals.empty() == false);
	_last_report_time = now;
	PruneRecentHistoryLocked();
	_has_pending.store(_pending_arrivals.empty() == false, std::memory_order_release);

	return rtcp_packet;
}
