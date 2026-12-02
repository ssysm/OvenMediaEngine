//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2025 AirenSoft. All rights reserved.
//
//==============================================================================

#include "rtc_bandwidth_estimator.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

#include "rtc_private.h"

std::shared_ptr<RtcBandwidthEstimator> RtcBandwidthEstimator::Create(const std::shared_ptr<RtcBandwidthEstimatorObserver> &observer)
{
	return std::make_shared<RtcBandwidthEstimator>(observer);
}

void RtcBandwidthEstimator::Release()
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	_observer.reset();
	_last_signal.reset();
	_tcc_feedbacks.clear();
}

RtcBandwidthEstimator::RtcBandwidthEstimator(const std::shared_ptr<RtcBandwidthEstimatorObserver> &observer)
{
	_observer = observer;

	_rtp_history.resize(kMaxRtpPacketHistory);
	_reported_seqs.resize(kMaxRtpPacketHistory);
}

RtcBandwidthEstimator::~RtcBandwidthEstimator()
{
}

void RtcBandwidthEstimator::SetClockForTesting(ClockFn clock)
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	_clock			  = std::move(clock);
	_state_entry_time = Now();
}

std::chrono::steady_clock::time_point RtcBandwidthEstimator::Now() const
{
	return _clock ? _clock() : std::chrono::steady_clock::now();
}

int64_t RtcBandwidthEstimator::NowMs() const
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(Now().time_since_epoch()).count();
}

void RtcBandwidthEstimator::OnRenditionSwitchRequested(SwitchDirection direction)
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	_pending_switch = direction;
}

void RtcBandwidthEstimator::OnRenditionSwitchCommitted(SwitchDirection direction)
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	const auto now = Now();
	_pending_switch.reset();
	_overuse_since.reset();
	if (direction == SwitchDirection::Upgrade)
	{
		_last_upgrade = now;
	}
	else
	{
		_last_downgrade = now;
		_last_upgrade.reset();
		_state			  = InternalState::Cooldown;
		_state_entry_time = now;
	}
}

void RtcBandwidthEstimator::OnRenditionSwitchRejected(SwitchDirection direction)
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	if (_pending_switch.has_value() && *_pending_switch == direction)
	{
		_pending_switch.reset();
	}
}

std::shared_ptr<RtcBandwidthEstimatorSignal> RtcBandwidthEstimator::CreateSignalUnlocked(RtcBandwidthEstimatorSignal::State state)
{
	if (_observer == nullptr)
	{
		return nullptr;
	}

	auto signal = std::make_shared<RtcBandwidthEstimatorSignal>();
	signal->SetState(state);
	_last_signal = signal;
	return signal;
}

RtcBandwidthEstimator::CongestionSnapshot RtcBandwidthEstimator::GetCongestionSnapshot() const
{
	std::lock_guard<std::mutex> lock(_snapshot_mutex);
	return _congestion_snapshot;
}

int64_t RtcBandwidthEstimator::GetQueueDelayMs() const
{
	return GetCongestionSnapshot().queue_delay_ms;
}

double RtcBandwidthEstimator::GetQueueGrowth() const
{
	return GetCongestionSnapshot().queue_growth;
}

double RtcBandwidthEstimator::GetRecentLoss() const
{
	return GetCongestionSnapshot().recent_loss;
}

int64_t RtcBandwidthEstimator::GetQueueSampleSendMs() const
{
	return GetCongestionSnapshot().sample_send_ms;
}

double RtcBandwidthEstimator::GetLinkCapacityBps() const
{
	return GetCongestionSnapshot().link_capacity_bps;
}

int64_t RtcBandwidthEstimator::GetBaseRttMs() const
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	if (_rtt_samples.empty())
	{
		return 0;
	}

	const int64_t now_ms = NowMs();
	while (_rtt_samples.empty() == false && (now_ms - _rtt_samples.front().first) > kBaseRttWindowMs)
	{
		_rtt_samples.pop_front();
	}
	return _rtt_samples.empty() ? 0 : _rtt_samples.front().second;
}

void RtcBandwidthEstimator::PublishCongestionSnapshotUnlocked(const CongestionSnapshot &snapshot)
{
	std::lock_guard<std::mutex> lock(_snapshot_mutex);
	_congestion_snapshot = snapshot;
}

void RtcBandwidthEstimator::OnRtpSent(uint16_t wide_seq_no, const std::shared_ptr<const RtpPacket> &rtp_packet, bool is_rtx)
{
	if (rtp_packet == nullptr)
	{
		return;
	}

	const auto sent_time = Now();
	std::lock_guard<std::shared_mutex> lock(_rtp_history_guard);
	const uint64_t send_order = ++_next_send_order;
	_rtp_history[wide_seq_no % kMaxRtpPacketHistory] = RtpHistory{
		.wide_sequence_number = wide_seq_no,
		.payload_type		  = rtp_packet->PayloadType(),
		.timestamp			  = rtp_packet->Timestamp(),
		.packet_size		  = rtp_packet->GetDataLength(),
		.is_video			  = rtp_packet->IsVideoPacket(),
		.track_id			  = rtp_packet->GetTrackId(),
		.is_rtx				  = is_rtx,
		.send_order			  = send_order,
		.sent_time			  = sent_time
	};

	if (rtp_packet->IsVideoPacket() && is_rtx == false)
	{
		const uint64_t key = (static_cast<uint64_t>(rtp_packet->GetTrackId()) << 32) | rtp_packet->Timestamp();
		auto [it, inserted] = _frame_sent_counts.emplace(key, 1u);
		if (inserted == false)
		{
			it->second += 1u;
		}
		else
		{
			_frame_sent_order.push_back(key);
			while (_frame_sent_order.size() > kMaxTrackedFrameSentCounts)
			{
				_frame_sent_counts.erase(_frame_sent_order.front());
				_frame_sent_order.pop_front();
			}
		}
	}
}

int64_t RtcBandwidthEstimator::UnwrapReferenceTimeOffsetMsUnlocked(int32_t reference_time)
{
	// TransportCc::Parse() sign-extends the 24-bit wire reference_time into [-2^23, 2^23 - 1]
	// (units of 64 ms). Mask to 24 bits so both signed and unsigned 24-bit values unwrap cleanly.
	const uint32_t ref_24_u = static_cast<uint32_t>(reference_time) & 0xFFFFFFu;
	const int32_t ref_24	= (ref_24_u & 0x800000u) != 0
								  ? static_cast<int32_t>(ref_24_u | 0xFF000000u)
								  : static_cast<int32_t>(ref_24_u);
	int64_t unwrapped_ref = 0;
	if (_has_reference_time == false)
	{
		_has_reference_time		  = true;
		_unwrapped_reference_time = ref_24;
		unwrapped_ref			  = ref_24;
	}
	else
	{
		const uint32_t diff_u = (ref_24_u - static_cast<uint32_t>(_unwrapped_reference_time)) & 0xFFFFFFu;
		const int64_t diff	  = (diff_u & 0x800000u) != 0
									? static_cast<int64_t>(static_cast<int32_t>(diff_u | 0xFF000000u))
									: static_cast<int64_t>(diff_u);
		unwrapped_ref = _unwrapped_reference_time + diff;
		if (diff > 0)
		{
			_unwrapped_reference_time = unwrapped_ref;
		}
	}

	// Difference between unwrapped reference_time and the raw value used to compute _arrival_time_ms.
	// Across a 0x7FFFFF -> 0x800000 wrap this adds +2^24 * 64 ms (+1,073,741,824 ms); for a late
	// pre-wrap report arriving after a post-wrap report it subtracts 2^24 * 64 ms.
	return (unwrapped_ref - static_cast<int64_t>(reference_time)) * 64;
}

RtcBandwidthEstimator::SeqReportStatus RtcBandwidthEstimator::TrackReportedSeqUnlocked(uint16_t wide_seq_no, bool received)
{
	if (_has_reported_seq == false)
	{
		_has_reported_seq	   = true;
		_highest_reported_seq  = wide_seq_no;
		_reported_seqs[wide_seq_no % kMaxRtpPacketHistory] = ReportedSeqEntry{wide_seq_no, true, received};
		return SeqReportStatus::New;
	}

	const int16_t diff = static_cast<int16_t>(wide_seq_no - _highest_reported_seq);
	if (diff < -static_cast<int16_t>(kMaxRtpPacketHistory - 1))
	{
		return SeqReportStatus::DuplicateOrTooOld;
	}

	if (diff > 0)
	{
		const uint32_t step = static_cast<uint32_t>(diff);
		if (step >= kMaxRtpPacketHistory)
		{
			for (auto &slot : _reported_seqs)
			{
				slot.valid = false;
			}
		}
		else
		{
			for (uint32_t i = 1; i <= step; ++i)
			{
				const uint16_t s = static_cast<uint16_t>(_highest_reported_seq + i);
				_reported_seqs[s % kMaxRtpPacketHistory].valid = false;
			}
		}
		_highest_reported_seq = wide_seq_no;
	}

	auto &slot = _reported_seqs[wide_seq_no % kMaxRtpPacketHistory];
	if (slot.valid && slot.seq == wide_seq_no)
	{
		if (slot.received == false && received)
		{
			slot.received = true;
			return SeqReportStatus::UpgradedToReceived;
		}
		return SeqReportStatus::DuplicateOrTooOld;
	}

	slot = ReportedSeqEntry{wide_seq_no, true, received};
	return SeqReportStatus::New;
}

void RtcBandwidthEstimator::MarkFrameFinalizedUnlocked(uint64_t key, uint64_t first_send_order)
{
	auto [it, inserted] = _finalized_frames.insert(key);
	if (inserted)
	{
		_finalized_frame_order.push_back(key);
		while (_finalized_frame_order.size() > kMaxFinalizedFrames)
		{
			_finalized_frames.erase(_finalized_frame_order.front());
			_finalized_frame_order.pop_front();
		}
	}
	if (first_send_order != std::numeric_limits<uint64_t>::max() &&
		first_send_order > _last_finalized_send_order)
	{
		_last_finalized_send_order = first_send_order;
	}
}

void RtcBandwidthEstimator::OnTransportCc(const std::shared_ptr<const TransportCc> &transport_cc)
{
	if (transport_cc == nullptr || transport_cc->GetPacketStatusCount() == 0)
	{
		return;
	}

	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		if (_observer == nullptr)
		{
			return;
		}

		const int64_t now_ms = NowMs();
		if (_last_transport_cc_ms < 0 || (now_ms - _last_transport_cc_ms) >= kTransportCcFreshMs)
		{
			_first_transport_cc_ms = now_ms;
		}
		_last_transport_cc_ms = now_ms;

		const int64_t wrap_offset_ms = UnwrapReferenceTimeOffsetMsUnlocked(transport_cc->GetReferenceTime());

		for (uint32_t i = 0; i < transport_cc->GetPacketStatusCount(); i++)
		{
			auto packet_feedback = transport_cc->GetPacketFeedbackInfo(i);
			if (packet_feedback == nullptr)
			{
				continue;
			}

			TransportCCFeedback feedback;
			feedback.wide_seq_no	 = packet_feedback->_wide_sequence_number;
			feedback.received		 = packet_feedback->_received;
			feedback.arrival_time_ms = feedback.received ? (packet_feedback->_arrival_time_ms + wrap_offset_ms) : 0;
			_tcc_feedbacks.push_back(feedback);
		}
	}

	ProcessTransportCc();
}

void RtcBandwidthEstimator::OnRemb(const std::shared_ptr<const REMB> &remb)
{
	if (remb == nullptr)
	{
		return;
	}

	std::shared_ptr<RtcBandwidthEstimatorObserver> observer;
	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		observer = _observer;
	}
	if (observer == nullptr)
	{
		return;
	}

	// Read observer bitrates strictly outside _state_mutex.
	const double remb_bitrate_bps		 = static_cast<double>(remb->GetBitrateBps());
	const double current_bitrate_bps	 = static_cast<double>(observer->GetCurrentBitrateBps());
	[[maybe_unused]] const double next_higher_bitrate_bps = static_cast<double>(observer->GetNextHigherBitrateBps());

	std::shared_ptr<RtcBandwidthEstimatorSignal> pending_signal;
	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		if (_observer == nullptr)
		{
			return;
		}

		const int64_t now_ms	 = NowMs();
		const bool tcc_fresh	 = (_last_transport_cc_ms >= 0) && ((now_ms - _last_transport_cc_ms) < kTransportCcFreshMs);
		if (tcc_fresh)
		{
			// Only suppress REMB while TWCC is actively producing qualifying capacity estimates
			// (or during its initial warmup window). If TWCC flows with frames too short/sparse
			// to yield capacity trains, allow REMB fallback instead of suppressing it forever.
			const bool has_tcc_capacity = (GetCapacityBpsUnlocked(kCapacityWindowMs) > 0.0) ||
										  (_last_qualifying_capacity_ms >= 0 && (now_ms - _last_qualifying_capacity_ms) < kCapacityWindowMs);
			const bool in_warmup = (_first_transport_cc_ms >= 0) && ((now_ms - _first_transport_cc_ms) < kCapacityWindowMs);
			if (has_tcc_capacity || in_warmup)
			{
				return;
			}
		}

		// The receiver's own estimate: over-use below the current rung, and the capacity for upgrades
		const double simulated_slope	= (remb_bitrate_bps < current_bitrate_bps * 0.97) ? 1.0 : 0.0;
		const double current_loss_ratio = 0.0;

		logtt("REMB received: Estimated Bandwidth=%.2f Mbps, CurrentBitrate=%.2f Mbps, NextHigherBitrate=%.2f Mbps, SimulatedSlope=%.6f",
			  remb_bitrate_bps / 1e6, current_bitrate_bps / 1e6, next_higher_bitrate_bps / 1e6, simulated_slope);

		pending_signal = DetermineNetworkStateUnlocked(
			simulated_slope, current_loss_ratio, remb_bitrate_bps, current_bitrate_bps, next_higher_bitrate_bps, true);
	}

	if (pending_signal != nullptr)
	{
		observer->OnSignal(pending_signal);
	}
}

std::shared_ptr<RtcBandwidthEstimatorSignal> RtcBandwidthEstimator::GetLastSignal() const
{
	std::lock_guard<std::mutex> lock(_state_mutex);
	return _last_signal;
}

bool RtcBandwidthEstimator::ProcessTransportCc()
{
	std::shared_ptr<RtcBandwidthEstimatorObserver> observer;
	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		if (_tcc_feedbacks.empty())
		{
			return true;
		}
		observer = _observer;
	}
	if (observer == nullptr)
	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		_tcc_feedbacks.clear();
		return true;
	}

	// Read observer bitrates strictly outside _state_mutex.
	const double current_bitrate_bps	 = static_cast<double>(observer->GetCurrentBitrateBps());
	const double next_higher_bitrate_bps = static_cast<double>(observer->GetNextHigherBitrateBps());

	std::vector<std::shared_ptr<RtcBandwidthEstimatorSignal>> pending_signals;
	{
		std::lock_guard<std::mutex> lock(_state_mutex);
		if (_observer == nullptr || _tcc_feedbacks.empty())
		{
			return true;
		}

		std::deque<TransportCCFeedback> batch_feedbacks;
		batch_feedbacks.swap(_tcc_feedbacks);

		bool has_video_update = false;
		std::optional<uint16_t> newest_received_seq;
		uint64_t newest_received_send_order = 0;

		for (const auto &feedback : batch_feedbacks)
		{
			const auto seq_status = TrackReportedSeqUnlocked(feedback.wide_seq_no, feedback.received);
			if (seq_status == SeqReportStatus::DuplicateOrTooOld)
			{
				continue;
			}

			// Find RTP history
			RtpHistory rtp_history;
			{
				std::shared_lock<std::shared_mutex> history_lock(_rtp_history_guard);
				const auto &item = _rtp_history[GetRtpHistoryIndex(feedback.wide_seq_no)];
				if (item.wide_sequence_number != feedback.wide_seq_no ||
					item.sent_time.time_since_epoch().count() == 0)
				{
					logtd("Cannot find RTP history for wide_seq_no(%u)", feedback.wide_seq_no);
					continue;
				}

				rtp_history = item;
			}

			if (feedback.received)
			{
				RecordArrivalUnlocked(feedback.arrival_time_ms, rtp_history.packet_size);
				if (newest_received_seq.has_value() == false || rtp_history.send_order >= newest_received_send_order)
				{
					newest_received_seq		   = feedback.wide_seq_no;
					newest_received_send_order = rtp_history.send_order;
				}
			}

			// Video media only: audio shares the transport-wide numbers, but its timestamps are another clock,
			// and its packets in the same table made unrelated "frames" for the delay trend. Retransmissions
			// belong to an old frame and arrive an RTT later.
			if (rtp_history.is_video == false || rtp_history.is_rtx)
			{
				continue;
			}

			const uint64_t key = (static_cast<uint64_t>(rtp_history.track_id) << 32) | rtp_history.timestamp;
			if (_finalized_frames.find(key) != _finalized_frames.end())
			{
				continue;
			}
			const bool frame_open = (_frame_stats.find(key) != _frame_stats.end());
			if (frame_open == false && _last_finalized_send_order > 0 && rtp_history.send_order <= _last_finalized_send_order)
			{
				continue;
			}

			FrameStats &frame_stats = _frame_stats[key];
			frame_stats.track_id	= rtp_history.track_id;
			frame_stats.timestamp	= rtp_history.timestamp;

			if (seq_status == SeqReportStatus::New)
			{
				frame_stats.total_bytes += rtp_history.packet_size;
				frame_stats.packet_total_count += 1;

				if (feedback.received == false)
				{
					frame_stats.packet_lost_count += 1;
				}
				else
				{
					frame_stats.packet_received_count += 1;
					frame_stats.received_bytes += rtp_history.packet_size;
					if (feedback.arrival_time_ms < frame_stats.first_recv_ms)
					{
						frame_stats.first_recv_ms	 = feedback.arrival_time_ms;
						frame_stats.first_recv_bytes = rtp_history.packet_size;
					}
					if (feedback.arrival_time_ms > frame_stats.last_recv_ms)
					{
						frame_stats.last_recv_ms = feedback.arrival_time_ms;
					}
				}
			}
			else if (seq_status == SeqReportStatus::UpgradedToReceived)
			{
				if (frame_stats.packet_lost_count > 0)
				{
					frame_stats.packet_lost_count -= 1;
				}
				frame_stats.packet_received_count += 1;
				frame_stats.received_bytes += rtp_history.packet_size;
				if (feedback.arrival_time_ms < frame_stats.first_recv_ms)
				{
					frame_stats.first_recv_ms	 = feedback.arrival_time_ms;
					frame_stats.first_recv_bytes = rtp_history.packet_size;
				}
				if (feedback.arrival_time_ms > frame_stats.last_recv_ms)
				{
					frame_stats.last_recv_ms = feedback.arrival_time_ms;
				}
			}

			const auto sent_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
										  rtp_history.sent_time.time_since_epoch())
										  .count();
			if (sent_time_ms < frame_stats.first_send_ms)
			{
				frame_stats.first_send_ms = sent_time_ms;
			}
			if (sent_time_ms > frame_stats.last_send_ms)
			{
				frame_stats.last_send_ms = sent_time_ms;
			}
			if (rtp_history.send_order < frame_stats.first_send_order)
			{
				frame_stats.first_send_order = rtp_history.send_order;
			}

			// Track the newest frame strictly by send time (tie-break by monotonic send order),
			// never by "last packet in the batch".
			if (_has_newest_frame == false ||
				frame_stats.first_send_ms > _newest_frame_send_ms ||
				(frame_stats.first_send_ms == _newest_frame_send_ms &&
				 frame_stats.first_send_order > _newest_frame_send_order))
			{
				_has_newest_frame		 = true;
				_newest_frame_send_ms	 = frame_stats.first_send_ms;
				_newest_frame_send_order = frame_stats.first_send_order;
				_newest_frame_key		 = key;
			}
			else if (key == _newest_frame_key)
			{
				// Earlier packets of the current newest frame may arrive out of order and refine its first_send_*.
				_newest_frame_send_ms	 = frame_stats.first_send_ms;
				_newest_frame_send_order = frame_stats.first_send_order;
			}

			has_video_update = true;
		}

		if (newest_received_seq.has_value())
		{
			UpdateBaseRttUnlocked(*newest_received_seq);
		}

		PruneArrivalsUnlocked();

		if (has_video_update == false || _has_newest_frame == false || _frame_stats.empty())
		{
			return true;
		}

		// Order open frames strictly by send order (first_send_ms, then first_send_order).
		struct OpenFrameRef
		{
			uint64_t key;
			int64_t first_send_ms;
			uint64_t first_send_order;
			uint32_t expected_sent_packets;
		};
		std::vector<OpenFrameRef> ordered_frames;
		ordered_frames.reserve(_frame_stats.size());
		{
			std::shared_lock<std::shared_mutex> history_lock(_rtp_history_guard);
			for (const auto &[key, stat] : _frame_stats)
			{
				uint32_t expected_sent = 0;
				auto count_it		   = _frame_sent_counts.find(key);
				if (count_it != _frame_sent_counts.end())
				{
					expected_sent = count_it->second;
				}
				ordered_frames.push_back(OpenFrameRef{key, stat.first_send_ms, stat.first_send_order, expected_sent});
			}
		}

		std::sort(ordered_frames.begin(), ordered_frames.end(), [](const OpenFrameRef &a, const OpenFrameRef &b) {
			if (a.first_send_ms != b.first_send_ms)
			{
				return a.first_send_ms < b.first_send_ms;
			}
			return a.first_send_order < b.first_send_order;
		});

		const uint32_t sending_track_id = static_cast<uint32_t>(_newest_frame_key >> 32);
		bool emitted_upgrade_in_batch	= false;

		for (const auto &ref : ordered_frames)
		{
			// Always keep the newest frame by send time open (more packets may still arrive).
			if (ref.key == _newest_frame_key)
			{
				break;
			}

			auto it = _frame_stats.find(ref.key);
			if (it == _frame_stats.end())
			{
				continue;
			}

			const FrameStats &stat = it->second;
			const bool complete	   = (ref.expected_sent_packets > 0) &&
								 (stat.packet_total_count >= static_cast<int>(ref.expected_sent_packets));
			const bool expired = (_newest_frame_send_ms - stat.last_send_ms > kFrameReorderWindowMs) ||
								 (_frame_stats.size() > kMaxOpenFrames);
			if (complete == false && expired == false)
			{
				// Hold back this incomplete frame (and any newer frames behind it) within the
				// bounded reorder window so frames always finalize once in strict send order.
				break;
			}

			MarkFrameFinalizedUnlocked(ref.key, stat.first_send_order);

			// A train is a train on any rung; the trend, queue delay, and loss follow the rung being sent.
			AddCapacitySampleUnlocked(stat);
			if (stat.track_id != sending_track_id)
			{
				_frame_stats.erase(it);
				continue;
			}
			if (_trend_track_id != stat.track_id)
			{
				StartTrendUnlocked(stat.track_id);
			}

			UpdateQueueDelayUnlocked(stat);
			const auto current_slope	  = UpdateTrendLineUnlocked(stat);
			const auto current_loss_ratio = UpdatePacketLossUnlocked(stat);
			const auto capacity			  = GetCapacityBpsUnlocked();

			logtt("Frame timestamp: %u, TotalBytes: %zu, PacketCount: %d, LostPacketCount: %d, FirstSend: %" PRId64 " ms, FirstRecv: %" PRId64 " ms, LastRecv: %" PRId64 " ms, TrendSlope: %.6f, LossRatio: %.2f%%, Capacity: %.2f Mbps",
				  stat.timestamp, stat.total_bytes, stat.packet_total_count, stat.packet_lost_count,
				  stat.first_send_ms, stat.first_recv_ms, stat.last_recv_ms,
				  current_slope, current_loss_ratio * 100.0, capacity / 1e6);

			auto sig = DetermineNetworkStateUnlocked(
				current_slope, current_loss_ratio, capacity, current_bitrate_bps, next_higher_bitrate_bps,
				emitted_upgrade_in_batch == false);
			if (sig != nullptr)
			{
				if (sig->GetState() == RtcBandwidthEstimatorSignal::State::UnderUse)
				{
					emitted_upgrade_in_batch = true;
				}
				pending_signals.push_back(std::move(sig));
			}

			_frame_stats.erase(it);
		}
	}

	// Invoke observer callbacks strictly outside _state_mutex.
	for (const auto &sig : pending_signals)
	{
		observer->OnSignal(sig);
	}

	return true;
}

void RtcBandwidthEstimator::StartTrendUnlocked(uint32_t track_id)
{
	_trend_track_id = track_id;
	_trendline_window.clear();
	_prev_frame_stats		= FrameStats{};
	_trendline_slope		= 0.0;
	_ema_trendline_slope	= 0.0;
	_ema_packet_loss_ratio	= 0.0;
	_overuse_since.reset();
	_one_way_delays.clear();
	_recent_frames.clear();
	_current_queue_delay_ms = 0;

	CongestionSnapshot reset_snap;
	reset_snap.link_capacity_bps = GetCapacityBpsUnlocked();
	reset_snap.track_id			 = track_id;
	reset_snap.valid			 = false;
	PublishCongestionSnapshotUnlocked(reset_snap);
}

void RtcBandwidthEstimator::UpdateBaseRttUnlocked(uint16_t newest_received_wide_seq_no)
{
	std::chrono::steady_clock::time_point sent_time;
	{
		std::shared_lock<std::shared_mutex> lock(_rtp_history_guard);
		const auto &item = _rtp_history[GetRtpHistoryIndex(newest_received_wide_seq_no)];
		if (item.wide_sequence_number != newest_received_wide_seq_no || item.sent_time.time_since_epoch().count() == 0)
		{
			return;
		}
		sent_time = item.sent_time;
	}

	// The receiver reports a packet within its feedback interval of receiving it: this feedback's
	// arrival minus that packet's send is an RTT plus at most that interval
	const auto now		 = Now();
	const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
	const int64_t rtt_ms = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(now - sent_time).count());
	while (_rtt_samples.empty() == false && _rtt_samples.back().second >= rtt_ms)
	{
		_rtt_samples.pop_back();
	}
	_rtt_samples.emplace_back(now_ms, rtt_ms);
	while (now_ms - _rtt_samples.front().first > kBaseRttWindowMs)
	{
		_rtt_samples.pop_front();
	}
}

uint32_t RtcBandwidthEstimator::GetRtpHistoryIndex(uint16_t wide_seq_no) const
{
	return wide_seq_no % kMaxRtpPacketHistory;
}

bool RtcBandwidthEstimator::IsNewerRtpTimestamp(uint32_t timestamp, uint32_t prev_timestamp) const
{
	return (timestamp != prev_timestamp) && (static_cast<uint32_t>(timestamp - prev_timestamp) < 0x80000000);
}

double RtcBandwidthEstimator::UpdateTrendLineUnlocked(const FrameStats &current_frame_stats)
{
	static constexpr int64_t kTrendWindowSize = 30;
	static constexpr int64_t kAbsMaxDelayMs	  = 500;  // 500 ms
	if (current_frame_stats.packet_received_count == 0 ||
		current_frame_stats.first_recv_ms == std::numeric_limits<int64_t>::max())
	{
		return _trendline_slope;
	}

	if (_prev_frame_stats.packet_total_count == 0)
	{
		_prev_frame_stats = current_frame_stats;
		return _trendline_slope;
	}

	const int64_t send_delta_ms = current_frame_stats.first_send_ms - _prev_frame_stats.first_send_ms;
	const int64_t recv_delta_ms = current_frame_stats.first_recv_ms - _prev_frame_stats.first_recv_ms;
	const int64_t delay_ms		= recv_delta_ms - send_delta_ms;

	_prev_frame_stats = current_frame_stats;

	// Accumulate delay
	int64_t acc_delay_ms = delay_ms;
	if (_trendline_window.empty() == false)
	{
		acc_delay_ms = _trendline_window.back().delay_variation_ms + delay_ms;
	}

	_trendline_window.push_back(FrameSample{
		.send_time_ms		= current_frame_stats.first_send_ms,
		.arrival_time_ms	= current_frame_stats.last_recv_ms,
		.delay_variation_ms = acc_delay_ms
	});

	if (_trendline_window.size() > kTrendWindowSize)
	{
		_trendline_window.pop_front();
	}

	// To detect cases that steadily increase with a low slope: the standing queue, i.e. the accumulated
	// delay over the lowest in the window. (The accumulated delay itself keeps every past error and offset,
	// so it could stay over the limit on a drained path.)
	int64_t min_delay_ms = acc_delay_ms;
	for (const auto &sample : _trendline_window)
	{
		min_delay_ms = std::min(min_delay_ms, sample.delay_variation_ms);
	}
	if (acc_delay_ms - min_delay_ms > kAbsMaxDelayMs)
	{
		return 1.0;	 // Indicate over-use
	}

	if (_trendline_window.size() < kTrendWindowSize / 2)
	{
		return _trendline_slope;
	}

	_trendline_slope = CalculateTrendlineSlopeUnlocked();

	logtt("Trendline curr_delay: %" PRId64 " ms, acc_delay: %" PRId64 " ms, slope: %.6f", delay_ms, acc_delay_ms, _trendline_slope);

	return _trendline_slope;
}

double RtcBandwidthEstimator::CalculateTrendlineSlopeUnlocked() const
{
	const size_t N = _trendline_window.size();
	if (N < 2)
	{
		return 0.0;
	}

	double sum_x  = 0.0;
	double sum_y  = 0.0;
	double sum_xy = 0.0;
	double sum_x2 = 0.0;

	const int64_t start_x = _trendline_window.front().arrival_time_ms;
	for (const auto &sample : _trendline_window)
	{
		const double x = static_cast<double>(sample.arrival_time_ms - start_x);
		const double y = static_cast<double>(sample.delay_variation_ms);

		sum_x += x;
		sum_y += y;
		sum_xy += x * y;
		sum_x2 += x * x;
	}

	const double n			 = static_cast<double>(N);
	const double numerator	 = (n * sum_xy) - (sum_x * sum_y);
	const double denominator = (n * sum_x2) - (sum_x * sum_x);

	if (std::abs(denominator) < 1e-9)
	{
		return 0.0;
	}

	return numerator / denominator;
}

double RtcBandwidthEstimator::UpdatePacketLossUnlocked(const FrameStats &stat)
{
	static constexpr double kAlpha = 0.8;

	if (stat.packet_total_count == 0)
	{
		return _ema_packet_loss_ratio;
	}

	const double current_loss = static_cast<double>(stat.packet_lost_count) / static_cast<double>(stat.packet_total_count);

	// Calc EMA packet loss ratio
	if (_ema_packet_loss_ratio == 0.0)
	{
		_ema_packet_loss_ratio = current_loss;
	}
	else
	{
		_ema_packet_loss_ratio = (kAlpha * _ema_packet_loss_ratio) + ((1.0 - kAlpha) * current_loss);
	}

	logtt("Packet Loss: current=%.2f%%, ema=%.2f%%", current_loss * 100.0, _ema_packet_loss_ratio * 100.0);

	return _ema_packet_loss_ratio;
}

void RtcBandwidthEstimator::RecordArrivalUnlocked(int64_t arrival_ms, size_t bytes)
{
	if (_arrivals.empty() || arrival_ms >= _arrivals.back().arrival_ms)
	{
		const uint64_t prev_cum = _arrivals.empty() ? _evicted_arrival_bytes : _arrivals.back().cumulative_bytes;
		_arrivals.push_back(ArrivalEntry{arrival_ms, bytes, prev_cum + bytes});
		return;
	}

	// Out-of-order arrival (e.g., late pre-wrap TWCC report): drop if already outside the keep window,
	// otherwise insert in sorted arrival_ms order and update suffix cumulative_bytes.
	if (_arrivals.back().arrival_ms - arrival_ms > kArrivalsKeepMs)
	{
		return;
	}

	auto it = std::upper_bound(
		_arrivals.begin(), _arrivals.end(), arrival_ms,
		[](int64_t t, const ArrivalEntry &entry) { return t < entry.arrival_ms; });
	const uint64_t prev_cum = (it == _arrivals.begin()) ? _evicted_arrival_bytes : std::prev(it)->cumulative_bytes;
	auto inserted			= _arrivals.insert(it, ArrivalEntry{arrival_ms, bytes, prev_cum + bytes});
	for (auto fix = std::next(inserted); fix != _arrivals.end(); ++fix)
	{
		fix->cumulative_bytes += bytes;
	}
}

void RtcBandwidthEstimator::PruneArrivalsUnlocked()
{
	if (_arrivals.empty())
	{
		return;
	}

	const int64_t newest = _arrivals.back().arrival_ms;
	while (_arrivals.empty() == false && (newest - _arrivals.front().arrival_ms) > kArrivalsKeepMs)
	{
		_evicted_arrival_bytes = _arrivals.front().cumulative_bytes;
		_arrivals.pop_front();
	}
}

size_t RtcBandwidthEstimator::SumArrivalsInRangeUnlocked(int64_t after_ms, int64_t up_to_ms) const
{
	if (_arrivals.empty() || up_to_ms <= after_ms)
	{
		return 0;
	}

	// Binary search over arrival-ordered cumulative byte totals: O(log N) per train.
	auto it_start = std::upper_bound(
		_arrivals.begin(), _arrivals.end(), after_ms,
		[](int64_t t, const ArrivalEntry &entry) { return t < entry.arrival_ms; });
	auto it_end = std::upper_bound(
		_arrivals.begin(), _arrivals.end(), up_to_ms,
		[](int64_t t, const ArrivalEntry &entry) { return t < entry.arrival_ms; });

	if (it_start >= it_end)
	{
		return 0;
	}

	const uint64_t end_cum	 = std::prev(it_end)->cumulative_bytes;
	const uint64_t start_cum = (it_start == _arrivals.begin()) ? _evicted_arrival_bytes : std::prev(it_start)->cumulative_bytes;
	return static_cast<size_t>(end_cum - start_cum);
}

void RtcBandwidthEstimator::AddCapacitySampleUnlocked(const FrameStats &stat)
{
	if (stat.packet_received_count < kMinTrainPackets || stat.received_bytes <= stat.first_recv_bytes)
	{
		return;
	}

	// The first packet's arrival starts the train; everything that arrived after it, up to the frame's last
	// packet, took the spread to cross the bottleneck.
	size_t bytes		= stat.received_bytes - stat.first_recv_bytes;
	const size_t during = SumArrivalsInRangeUnlocked(stat.first_recv_ms, stat.last_recv_ms);
	bytes				= std::max(bytes, during);

	const int64_t measured_spread_ms = stat.last_recv_ms - stat.first_recv_ms;
	const int64_t spread_ms			 = std::max(measured_spread_ms, kMinTrainSpreadMs);
	const double bps				 = static_cast<double>(bytes) * 8.0 * 1000.0 / static_cast<double>(spread_ms);

	// A train measures the bottleneck only if the link spread it out: short bursts (within timestamp
	// resolution) and sender-paced trains are only lower bounds (>= measured_rate), never unbounded
	// capacity. They must not trigger a down-switch, nor authorize upgrades above their measured rate.
	const int64_t send_spread_ms = stat.last_send_ms - stat.first_send_ms;
	const bool is_lower_bound	 = (measured_spread_ms <= kMinTrainSpreadMs) ||
								(measured_spread_ms <= send_spread_ms + kMinTrainSpreadMs);

	logtd("Capacity train: packets=%d bytes=%zu spread=%" PRId64 " ms send_spread=%" PRId64 " ms -> %.2f Mbps%s",
		  stat.packet_received_count, bytes, measured_spread_ms, send_spread_ms, bps / 1e6,
		  is_lower_bound ? " (lower bound)" : "");

	const auto now = Now();
	_capacity_samples.push_back(CapacitySample{now, bps, is_lower_bound});
	while (_capacity_samples.empty() == false && now - _capacity_samples.front().timestamp > std::chrono::milliseconds(kCapacityWindowMs))
	{
		_capacity_samples.pop_front();
	}

	const double cap_bps = GetCapacityBpsUnlocked();
	if (cap_bps > 0.0)
	{
		_last_qualifying_capacity_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
	}

	std::lock_guard<std::mutex> snap_lock(_snapshot_mutex);
	_congestion_snapshot.link_capacity_bps = cap_bps;
}

void RtcBandwidthEstimator::UpdateQueueDelayUnlocked(const FrameStats &stat)
{
	if (stat.packet_total_count <= 0 || stat.first_send_ms == std::numeric_limits<int64_t>::max())
	{
		return;
	}

	std::optional<int64_t> delay_ms;
	if (stat.packet_received_count > 0 && stat.first_recv_ms != std::numeric_limits<int64_t>::max())
	{
		// Receive clock minus send clock: the path's delay plus a constant offset, which the minimum removes
		const int64_t d = stat.first_recv_ms - stat.first_send_ms;
		while (_one_way_delays.empty() == false && _one_way_delays.back().second >= d)
		{
			_one_way_delays.pop_back();
		}
		_one_way_delays.emplace_back(stat.first_send_ms, d);
		while (stat.first_send_ms - _one_way_delays.front().first > kQueueBaseWindowMs)
		{
			_one_way_delays.pop_front();
		}

		_current_queue_delay_ms = d - _one_way_delays.front().second;
		delay_ms				= d;
	}

	// Record every video frame in the recent loss window, including 100%-lost frames (delay_ms == nullopt).
	_recent_frames.push_back(RecentFrame{stat.first_send_ms, delay_ms, stat.packet_total_count, stat.packet_lost_count});
	while (_recent_frames.empty() == false && (stat.first_send_ms - _recent_frames.front().send_ms) > kQueueGrowthWindowMs)
	{
		_recent_frames.pop_front();
	}

	int packets				  = 0;
	int lost				  = 0;
	size_t delay_sample_count = 0;
	int64_t first_delay_x	  = 0;
	int64_t first_delay_y	  = 0;
	for (const auto &frame : _recent_frames)
	{
		packets += frame.packets;
		lost += frame.lost;
		if (frame.delay_ms.has_value())
		{
			if (delay_sample_count == 0)
			{
				first_delay_x = frame.send_ms;
				first_delay_y = *frame.delay_ms;
			}
			delay_sample_count++;
		}
	}

	const double recent_loss = (packets > 0) ? static_cast<double>(lost) / static_cast<double>(packets) : 0.0;
	double queue_growth		 = 0.0;
	if (delay_sample_count >= kMinQueueGrowthSamples)
	{
		double sx  = 0.0;
		double sy  = 0.0;
		double sxx = 0.0;
		double sxy = 0.0;
		for (const auto &frame : _recent_frames)
		{
			if (frame.delay_ms.has_value() == false)
			{
				continue;
			}
			const double x = static_cast<double>(frame.send_ms - first_delay_x);
			const double y = static_cast<double>(*frame.delay_ms - first_delay_y);
			sx += x;
			sy += y;
			sxx += x * x;
			sxy += x * y;
		}
		const double n			 = static_cast<double>(delay_sample_count);
		const double denominator = n * sxx - sx * sx;
		queue_growth			 = (denominator > 0.0) ? ((n * sxy - sx * sy) / denominator) : 0.0;
	}

	CongestionSnapshot snap;
	snap.queue_delay_ms	   = _current_queue_delay_ms;
	snap.queue_growth	   = queue_growth;
	snap.recent_loss	   = recent_loss;
	snap.link_capacity_bps = GetCapacityBpsUnlocked();
	snap.sample_send_ms	   = stat.first_send_ms;
	snap.updated_at_ms	   = NowMs();
	snap.track_id		   = stat.track_id;
	snap.valid			   = true;
	PublishCongestionSnapshotUnlocked(snap);
}

double RtcBandwidthEstimator::GetCapacityBpsUnlocked(int64_t window_ms) const
{
	const auto since = Now() - std::chrono::milliseconds(window_ms);
	std::vector<double> values;
	values.reserve(_capacity_samples.size());
	for (const auto &sample : _capacity_samples)
	{
		if (sample.timestamp >= since)
		{
			values.push_back(sample.bps);
		}
	}
	if (values.size() < kMinCapacitySamples)
	{
		return 0.0;	 // unknown
	}
	std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
	return values[values.size() / 2];
}

double RtcBandwidthEstimator::GetBottleneckCapacityBpsUnlocked(int64_t window_ms) const
{
	const auto since = Now() - std::chrono::milliseconds(window_ms);
	std::vector<double> values;
	values.reserve(_capacity_samples.size());
	for (const auto &sample : _capacity_samples)
	{
		if (sample.timestamp >= since && sample.is_lower_bound == false)
		{
			values.push_back(sample.bps);
		}
	}
	if (values.size() < kMinCapacitySamples)
	{
		return 0.0;	 // no bottleneck-stretched measurement
	}
	std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
	return values[values.size() / 2];
}

std::shared_ptr<RtcBandwidthEstimatorSignal> RtcBandwidthEstimator::DetermineNetworkStateUnlocked(
	double trend_slope,
	double loss_ratio,
	double capacity_bps,
	double current_bitrate_bps,
	double next_higher_bitrate_bps,
	bool allow_upgrade_signal)
{
	static constexpr double kAlpha = 0.8;
	if (_ema_trendline_slope == 0.0)
	{
		_ema_trendline_slope = trend_slope;
	}
	else
	{
		_ema_trendline_slope = (kAlpha * _ema_trendline_slope) + ((1.0 - kAlpha) * trend_slope);
	}

	logtt("DetermineNetworkState: slope=%.6f, emaSlope=%.6f, loss=%.2f%%, capacity=%.2f Mbps",
		  trend_slope, _ema_trendline_slope, loss_ratio * 100.0, capacity_bps / 1e6);

	const auto now		= Now();
	const auto ms_since = [&now](std::chrono::steady_clock::time_point t) {
		return std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count();
	};

	// Over-use must last kOverUseMinMs (not a few frames: at 60 fps three frames are 50 ms of noise);
	// heavy loss counts at once. Only genuine bottleneck-stretched capacity trains argue for does_not_fit
	// (short or sender-paced lower-bound trains never force a down-switch).
	const double recent_bottleneck_bps = GetBottleneckCapacityBpsUnlocked(kRecentCapacityWindowMs);
	const bool does_not_fit			   = recent_bottleneck_bps > 0.0 && current_bitrate_bps > 0.0 &&
							  recent_bottleneck_bps < current_bitrate_bps * kStayHeadroom;
	const bool overusing = trend_slope > kOverUseSlopeThreshold ||
						   _ema_trendline_slope > kOverUseSlopeThreshold ||
						   loss_ratio > kOverUseLossThreshold ||
						   does_not_fit;
	if (overusing == false)
	{
		_overuse_since.reset();
	}
	else if (_overuse_since.has_value() == false)
	{
		_overuse_since = now;
	}
	bool congested = loss_ratio > 0.1 || (_overuse_since.has_value() && ms_since(*_overuse_since) >= kOverUseMinMs);
	// Loss too: the smoothed loss still carries the old rung's drops for a while after the downgrade commits.
	if (congested && _last_downgrade.has_value() && ms_since(*_last_downgrade) < kDrainMs)
	{
		if (capacity_bps > 0.0 && capacity_bps >= current_bitrate_bps * kStayHeadroom)
		{
			congested = false;	// the previous rung's queue draining
		}
	}

	if (GetStateUnlocked() == InternalState::Cooldown)
	{
		if (GetTimeInStateMsUnlocked() < kOverUseCoolDownMs)
		{
			return nullptr;
		}
		SetStateUnlocked(InternalState::Neutral);
	}

	if (congested)
	{
		_overuse_since.reset();
		_last_overuse = now;
		if (_last_upgrade.has_value() && ms_since(*_last_upgrade) < kFailedUpgradeWindowMs)
		{
			// The rung just committed did not fit: do not try again soon
			_upgrade_backoff_ms	   = std::min(std::max(_upgrade_backoff_ms * 2, kInitialUpgradeBackoffMs), kMaxUpgradeBackoffMs);
			_upgrade_blocked_until = now + std::chrono::milliseconds(_upgrade_backoff_ms);
			_last_upgrade.reset();
			logtd("Network State: upgrade failed, next try in %" PRId64 " ms", _upgrade_backoff_ms);
		}

		// _last_downgrade is started at commit time (OnRenditionSwitchCommitted), not here.
		SetStateUnlocked(InternalState::Cooldown);
		logtd("Network State(%p): OverUse detected. Slope=%.6f, emaSlope=%.6f, Loss=%.2f%%, Capacity=%.2f Mbps (last 1 s bottleneck %.2f, rung %.2f)",
			  static_cast<void *>(this), trend_slope, _ema_trendline_slope, loss_ratio * 100.0,
			  capacity_bps / 1e6, recent_bottleneck_bps / 1e6, current_bitrate_bps / 1e6);
		return CreateSignalUnlocked(RtcBandwidthEstimatorSignal::State::OverUse);
	}

	if (_last_upgrade.has_value() && ms_since(*_last_upgrade) >= kFailedUpgradeWindowMs)
	{
		_upgrade_backoff_ms = 0;  // that committed upgrade held
		_last_upgrade.reset();
	}

	// Block upgrades while a switch is already pending or while congestion debounce (500 ms) is active.
	const bool quiet = (_last_overuse.has_value() == false || ms_since(*_last_overuse) >= kUpgradeQuietMs) &&
					   (_last_upgrade.has_value() == false || ms_since(*_last_upgrade) >= kUpgradeQuietMs);
	const bool fits = next_higher_bitrate_bps > 0.0 && capacity_bps >= next_higher_bitrate_bps * kUpgradeHeadroom;
	if (allow_upgrade_signal &&
		_pending_switch.has_value() == false &&
		_overuse_since.has_value() == false &&
		overusing == false &&
		quiet &&
		fits &&
		loss_ratio < kUnderUseLossThreshold &&
		now >= _upgrade_blocked_until)
	{
		// _last_upgrade is started at commit time (OnRenditionSwitchCommitted), not here.
		logtd("Network State(%p): upgrade. Capacity=%.2f Mbps >= %.1f x next rung %.2f Mbps, Loss=%.2f%%",
			  static_cast<void *>(this), capacity_bps / 1e6, kUpgradeHeadroom, next_higher_bitrate_bps / 1e6, loss_ratio * 100.0);
		return CreateSignalUnlocked(RtcBandwidthEstimatorSignal::State::UnderUse);
	}

	return CreateSignalUnlocked(RtcBandwidthEstimatorSignal::State::Stable);
}

RtcBandwidthEstimator::InternalState RtcBandwidthEstimator::GetStateUnlocked() const
{
	return _state;
}

std::chrono::steady_clock::time_point RtcBandwidthEstimator::GetStateEntryTimeUnlocked() const
{
	return _state_entry_time;
}

int64_t RtcBandwidthEstimator::GetTimeInStateMsUnlocked() const
{
	const auto now = Now();
	return std::chrono::duration_cast<std::chrono::milliseconds>(now - _state_entry_time).count();
}

void RtcBandwidthEstimator::SetStateUnlocked(RtcBandwidthEstimator::InternalState state)
{
	if (_state == state)
	{
		return;
	}
	_state			  = state;
	_state_entry_time = Now();
}
