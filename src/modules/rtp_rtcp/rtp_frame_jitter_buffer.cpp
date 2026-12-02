#include "rtp_frame_jitter_buffer.h"

#include "rtp_nack_generator.h"

#define OV_LOG_TAG "RtpVideoJitterBuffer"

/************************************************************************
 *                               RtpFrame
 ***********************************************************************/

RtpFrame::RtpFrame(uint32_t timestamp)
{
	_timestamp = timestamp;
	_stop_watch.Start();
	_last_packet_at = std::chrono::steady_clock::now();
}

bool RtpFrame::InsertPacket(const std::shared_ptr<RtpPacket> &packet)
{
	if (packet == nullptr || packet->Timestamp() != _timestamp)
	{
		logte("Invalid packet : %s (expected ts : %u)",
			  packet != nullptr ? packet->Dump().CStr() : "null", _timestamp);
		return false;
	}

	logtt("Insert packet : %s", packet->Dump().CStr());

	// Frame start: DD marks it authoritatively (IsFirstPacketOfFrame, one per
	// frame); without DD the codec parse only marks NAL/unit starts
	// (IsStartOfUnit), which a multi-NAL access unit sets on several packets.
	// Either way, keep the earliest seq as the start (wrap-safe) so it is the
	// true frame start, not the last NAL to arrive.
	if (packet->IsFirstPacketOfFrame() || packet->IsStartOfUnit())
	{
		if (_has_start == false || static_cast<int16_t>(packet->SequenceNumber() - _start_seq) < 0)
		{
			_start_seq = packet->SequenceNumber();
			_has_start = true;
		}
	}
	if (packet->IsLastPacketOfFrame())
	{
		_end_seq = packet->SequenceNumber();
		_has_end = true;
	}
	if (packet->IsKeyframe())
	{
		_is_keyframe = true;
	}

	// Only a packet not seen before counts as progress; a duplicate copy must
	// not keep an incomplete frame alive.
	if (_packets.emplace(packet->SequenceNumber(), packet).second)
	{
		_last_packet_at = std::chrono::steady_clock::now();
	}

	auto seq = packet->SequenceNumber();
	if (_has_received == false || static_cast<int16_t>(seq - _max_received_seq) > 0)
	{
		_max_received_seq = seq;
	}
	if (_has_received == false || static_cast<int16_t>(seq - _min_received_seq) < 0)
	{
		_min_received_seq = seq;
	}
	_has_received = true;

	if (_has_start && _has_end)
	{
		CheckCompleted();
	}

	return true;
}

bool RtpFrame::IsMarked()
{
	return _has_end;
}

bool RtpFrame::IsCompleted()
{
	if (_completed)
	{
		return true;
	}
	if (_has_start && _has_end)
	{
		return CheckCompleted();
	}
	return false;
}

bool RtpFrame::CheckCompleted()
{
	if (_completed)
	{
		return true;
	}
	if (_has_start == false || _has_end == false)
	{
		return false;
	}

	// uint16 subtraction handles seq wrap (e.g. start=65530, end=5 → 12).
	uint16_t expected = static_cast<uint16_t>(_end_seq - _start_seq + 1);
	if (_packets.size() == expected)
	{
		_completed = true;
		logtt("Frame completed: ts(%u) start_seq(%u) end_seq(%u) packets(%zu)",
			  _timestamp, _start_seq, _end_seq, _packets.size());
		return true;
	}

	if (_incomplete_logged == false)
	{
		_incomplete_logged = true;
		logtd("Incomplete frame: ts(%u) start_seq(%u) end_seq(%u) %zu/%u",
			  _timestamp, _start_seq, _end_seq, _packets.size(), expected);
	}
	return false;
}

uint64_t RtpFrame::GetElapsed()
{
	return _stop_watch.Elapsed();
}

uint64_t RtpFrame::GetElapsedSinceLastPacket()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
			   std::chrono::steady_clock::now() - _last_packet_at)
		.count();
}

std::shared_ptr<RtpPacket> RtpFrame::GetFirstRtpPacket()
{
	if (IsCompleted() == false)
	{
		return nullptr;
	}
	_curr_seq = _start_seq;
	auto it = _packets.find(_curr_seq);
	return (it != _packets.end()) ? it->second : nullptr;
}

std::shared_ptr<RtpPacket> RtpFrame::GetNextRtpPacket()
{
	if (IsCompleted() == false)
	{
		return nullptr;
	}
	if (_curr_seq == _end_seq)
	{
		return nullptr;
	}
	_curr_seq = static_cast<uint16_t>(_curr_seq + 1);
	auto it = _packets.find(_curr_seq);
	return (it != _packets.end()) ? it->second : nullptr;
}

/************************************************************************
 *                          RtpFrameJitterBuffer
 ***********************************************************************/

uint64_t RtpFrameJitterBuffer::GetExtentedTimestamp(uint32_t timestamp)
{
	if (timestamp < _last_timestamp && _last_timestamp - timestamp > 0x80000000)
	{
		_timestamp_cycle++;
	}
	_last_timestamp = timestamp;
	return (static_cast<uint64_t>(_timestamp_cycle) << 32) | timestamp;
}

uint32_t RtpFrameJitterBuffer::CurrentHoldMs()
{
	return _hold_ms_provider ? _hold_ms_provider() : 0;
}

bool RtpFrameJitterBuffer::IsBeyondRepair(const RtpFrame &frame)
{
	// Only the track's first frame can reach back before the first observed
	// seq; once anything was processed the comparison would only wrap
	if (_has_processed_timestamp || frame.HasStart() || frame.HasReceivedAny() == false || _first_observed_seq_provider == nullptr)
	{
		return false;
	}
	auto first_observed = _first_observed_seq_provider();
	if (first_observed.has_value() == false)
	{
		return false;
	}
	// Its missing start lies before anything the NACK generator saw
	return static_cast<int16_t>(frame.GetMinReceivedSeq() - *first_observed) <= 0;
}

void RtpFrameJitterBuffer::DispatchDiscardNotifications(const std::function<void(bool)> &callback,
														const std::vector<bool> &notifications)
{
	if (callback == nullptr)
	{
		return;
	}
	for (bool keyframe_arriving : notifications)
	{
		callback(keyframe_arriving);
	}
}

bool RtpFrameJitterBuffer::InsertPacket(const std::shared_ptr<RtpPacket> &packet)
{
	std::function<void(bool)> on_discarded;
	std::vector<bool> discard_notifications;
	{
		ov::LockGuard<ov::Mutex> lock(_lock);
		auto timestamp = GetExtentedTimestamp(packet->Timestamp());

		// Reject packets for an already-emitted/dropped frame. Without this a
		// late RTX would resurrect a phantom RtpFrame for an old timestamp.
		if (_has_processed_timestamp && timestamp <= _last_processed_timestamp)
		{
			return false;
		}

		auto it = _rtp_frames.find(timestamp);
		std::shared_ptr<RtpFrame> frame;
		if (it == _rtp_frames.end())
		{
			frame = std::make_shared<RtpFrame>(packet->Timestamp());
			_rtp_frames[timestamp] = frame;
		}
		else
		{
			frame = it->second;
		}

		auto packets_before = frame->PacketCount();
		bool keyframe_before = frame->IsKeyframe();
		frame->InsertPacket(packet);
		_packet_count += frame->PacketCount() - packets_before;
		if (keyframe_before == false && frame->IsKeyframe())
		{
			_keyframe_count++;
		}
		_has_frames.store(true, std::memory_order_relaxed);
		EnforcePacketBudget(discard_notifications);
		if (discard_notifications.empty() == false)
		{
			on_discarded = _on_frame_discarded;
		}
	}

	DispatchDiscardNotifications(on_discarded, discard_notifications);
	return true;
}

bool RtpFrameJitterBuffer::IsEmpty()
{
	ov::LockGuard<ov::Mutex> lock(_lock);
	return _rtp_frames.empty();
}

bool RtpFrameJitterBuffer::HasKeyframe() const
{
	ov::LockGuard<ov::Mutex> lock(_lock);
	return _keyframe_count > 0;
}

RtpFrameJitterBuffer::FrameMap::iterator RtpFrameJitterBuffer::RemoveFrame(FrameMap::iterator it, bool was_discarded)
{
	auto frame = it->second;
	MarkFrameProcessed(it->first, *frame);
	_last_processed_was_discard = was_discarded;
	_packet_count -= std::min(_packet_count, frame->PacketCount());
	if (frame->IsKeyframe() && _keyframe_count > 0)
	{
		_keyframe_count--;
	}
	auto next = _rtp_frames.erase(it);
	_has_frames.store(_rtp_frames.empty() == false, std::memory_order_relaxed);
	return next;
}

void RtpFrameJitterBuffer::EnforcePacketBudget(std::vector<bool> &discard_notifications)
{
	// Only an incomplete head can pin the buffer; a complete head drains on
	// the next pop
	while (_packet_count > MAX_PACKETS && _rtp_frames.empty() == false)
	{
		auto it = _rtp_frames.begin();
		auto frame = it->second;
		if (frame->IsCompleted())
		{
			break;
		}
		if (_budget_warned == false)
		{
			_budget_warned = true;
			logtw("Frame buffer over %zu packets, giving up the incomplete head frame - ts(%u) packets(%zu) buffered_frames(%zu)",
				  MAX_PACKETS, frame->Timestamp(), frame->PacketCount(), _rtp_frames.size());
		}
		else
		{
			logtd("Frame buffer over %zu packets, giving up the incomplete head frame - ts(%u) packets(%zu) buffered_frames(%zu)",
				  MAX_PACKETS, frame->Timestamp(), frame->PacketCount(), _rtp_frames.size());
		}
		RemoveFrame(it, /*was_discarded=*/true);
		discard_notifications.push_back(_keyframe_count > 0);
	}
}

void RtpFrameJitterBuffer::MarkFrameProcessed(uint64_t extended_timestamp, RtpFrame &frame)
{
	_last_processed_timestamp = extended_timestamp;
	_has_processed_timestamp = true;
	AdvanceProcessedSeq(frame);
}

void RtpFrameJitterBuffer::AdvanceProcessedSeq(RtpFrame &frame)
{
	if (frame.HasReceivedAny() == false)
	{
		return;
	}
	auto seq = frame.GetMaxReceivedSeq();
	if (_has_processed_seq == false || static_cast<int16_t>(seq - _last_processed_max_seq) > 0)
	{
		logtt("Advance processed seq: ts(%u) max_recv_seq(%u) prev(%u) packets(%zu) completed(%s)",
			  frame.Timestamp(), seq, _last_processed_max_seq, frame.PacketCount(),
			  frame.IsCompleted() ? "true" : "false");
		_last_processed_max_seq = seq;
		_has_processed_seq = true;
		if (_on_processed_seq_advance)
		{
			_on_processed_seq_advance(seq);
		}
	}
}

void RtpFrameJitterBuffer::BurnOutExpiredFrames(std::vector<bool> &discard_notifications)
{
	// Non-NACK path:
	// 1. If a later completed frame exists, discard incomplete predecessors immediately.
	// 2. Otherwise (e.g. only incomplete frames arrived or the video track went idle),
	//    discard an incomplete head once no new packet has arrived for _non_nack_hold_ms.
	if (!_hold_ms_provider)
	{
		auto completed_it = _rtp_frames.begin();
		while (completed_it != _rtp_frames.end() && completed_it->second->IsCompleted() == false)
		{
			++completed_it;
		}
		if (completed_it != _rtp_frames.begin() && completed_it != _rtp_frames.end())
		{
			auto it = _rtp_frames.begin();
			while (it != completed_it)
			{
				auto frame = it->second;
				logtt("Frame discarded - ts(%u) packets(%zu) marked(%s)",
					  frame->Timestamp(), frame->PacketCount(), frame->IsMarked() ? "true" : "false");
				it = RemoveFrame(it, /*was_discarded=*/true);
				discard_notifications.push_back(_keyframe_count > 0);
			}
			return;
		}

		auto it = _rtp_frames.begin();
		while (it != _rtp_frames.end())
		{
			auto frame = it->second;
			if (frame->IsCompleted() || frame->GetElapsedSinceLastPacket() <= _non_nack_hold_ms)
			{
				break;
			}
			logtd("Frame discarded after non-NACK hold %ums - ts(%u) packets(%zu) marked(%s) since_last(%llums)",
				  _non_nack_hold_ms, frame->Timestamp(), frame->PacketCount(),
				  frame->IsMarked() ? "true" : "false",
				  static_cast<unsigned long long>(frame->GetElapsedSinceLastPacket()));
			it = RemoveFrame(it, /*was_discarded=*/true);
			discard_notifications.push_back(_keyframe_count > 0);
		}
		return;
	}

	// NACK-aware path: hold an incomplete head frame while it is still
	// progressing; drop it once no packet of it arrived for hold_ms so
	// subsequent completed frames can flow.
	uint32_t hold_ms = CurrentHoldMs();
	auto it = _rtp_frames.begin();
	while (it != _rtp_frames.end())
	{
		auto frame = it->second;
		if (frame->IsCompleted())
		{
			break;
		}
		// A frame whose lost start can never be requested is given up once the
		// NACK reorder dwell has passed since its first packet, the same window
		// a late start gets anywhere else; waiting out the hold would gain nothing
		if (IsBeyondRepair(*frame) && frame->GetElapsed() > RtpNackGenerator::INITIAL_NACK_DWELL_MS)
		{
			logtd("Frame given up, its start was lost before the stream was observed - ts(%u) packets(%zu) min_recv_seq(%u) max_recv_seq(%u) elapsed(%llums)",
				  frame->Timestamp(), frame->PacketCount(), frame->GetMinReceivedSeq(), frame->GetMaxReceivedSeq(),
				  static_cast<unsigned long long>(frame->GetElapsed()));
			it = RemoveFrame(it, /*was_discarded=*/true);
			discard_notifications.push_back(_keyframe_count > 0);
			continue;
		}
		// The hold clock runs from the frame's last new packet: a large keyframe
		// crawling over a slow uplink keeps resetting it, so only a frame that
		// stopped progressing is discarded.
		if (frame->GetElapsedSinceLastPacket() <= hold_ms)
		{
			break;
		}
		// Frame dropped after exhausting the NACK hold; log its extent so
		// recovery failures can be traced.
		logtd("Frame discarded after NACK hold %ums - ts(%u) packets(%zu) marked(%s) "
			  "has_start(%s) start_seq(%u) has_end(%s) end_seq(%u) max_recv_seq(%u) elapsed(%llums) since_last(%llums)",
			  hold_ms, frame->Timestamp(), frame->PacketCount(), frame->IsMarked() ? "true" : "false",
			  frame->HasStart() ? "true" : "false",
			  frame->GetFirstSequenceNumber(),
			  frame->IsMarked() ? "true" : "false",
			  frame->GetMarkerSequenceNumber(),
			  frame->GetMaxReceivedSeq(),
			  static_cast<unsigned long long>(frame->GetElapsed()),
			  static_cast<unsigned long long>(frame->GetElapsedSinceLastPacket()));
		it = RemoveFrame(it, /*was_discarded=*/true);
		discard_notifications.push_back(_keyframe_count > 0);
	}
}

bool RtpFrameJitterBuffer::HasAvailableFrame()
{
	bool available = false;
	std::function<void(bool)> on_discarded;
	std::vector<bool> discard_notifications;
	{
		ov::LockGuard<ov::Mutex> lock(_lock);
		available = HasAvailableFrameInternal(discard_notifications);
		if (discard_notifications.empty() == false)
		{
			on_discarded = _on_frame_discarded;
		}
	}
	DispatchDiscardNotifications(on_discarded, discard_notifications);
	return available;
}

bool RtpFrameJitterBuffer::HasAvailableFrameInternal(std::vector<bool> &discard_notifications)
{
	BurnOutExpiredFrames(discard_notifications);
	auto it = _rtp_frames.begin();
	if (it == _rtp_frames.end())
	{
		return false;
	}
	auto head = it->second;
	if (head->IsCompleted() == false)
	{
		return false;
	}

	// Head is complete, but if NACK is still recovering an earlier seq
	// (a packet from a frame whose object never materialized because all
	// of its packets were lost), hold this frame until NACK either
	// succeeds or the hold window expires. Without this, a single-packet
	// frame can race past the missing prior frame and emit out-of-order.
	if (_lowest_pending_seq_provider)
	{
		auto lowest = _lowest_pending_seq_provider();
		if (lowest.has_value())
		{
			auto head_start = head->GetFirstSequenceNumber();
			// wrap-safe: lowest < head_start ?
			if (static_cast<int16_t>(*lowest - head_start) < 0)
			{
				uint32_t hold_ms = CurrentHoldMs();
				// Wait only while the hold runs and the buffer is within budget
				if (head->GetElapsed() <= hold_ms && _packet_count <= MAX_PACKETS)
				{
					logtt("Hold complete head for prior NACK recovery: ts(%u) head_start(%u) lowest_pending(%u) elapsed(%llums) hold(%ums)",
						  head->Timestamp(), head_start, *lowest,
						  static_cast<unsigned long long>(head->GetElapsed()), hold_ms);
					return false;
				}
				logtd("Release held head despite prior NACK pending: ts(%u) head_start(%u) lowest_pending(%u) elapsed(%llums) hold(%ums) buffered_packets(%zu)",
					  head->Timestamp(), head_start, *lowest,
					  static_cast<unsigned long long>(head->GetElapsed()), hold_ms, _packet_count);
				if (_has_gap_notified_timestamp == false || _last_gap_notified_timestamp != it->first)
				{
					_has_gap_notified_timestamp = true;
					_last_gap_notified_timestamp = it->first;
					discard_notifications.push_back(_keyframe_count > 0);
				}
			}
		}
	}
	else if (_has_processed_seq && _last_processed_was_discard == false && head->IsKeyframe() == false)
	{
		// Non-NACK inter-frame sequence gap detection: if an entire prior frame was lost
		// (so no RtpFrame object ever existed for it) and a complete delta frame arrives
		// after a sequence gap, hold briefly for reordering then surface the loss once.
		uint16_t expected_seq = static_cast<uint16_t>(_last_processed_max_seq + 1);
		uint16_t head_start = head->GetFirstSequenceNumber();
		int16_t gap = static_cast<int16_t>(head_start - expected_seq);
		if (gap > 0)
		{
			if (_reorder_window_ms > 0 && head->GetElapsed() < _reorder_window_ms && _packet_count <= MAX_PACKETS)
			{
				logtt("Hold complete delta head for non-NACK reorder window: ts(%u) expected_seq(%u) head_start(%u) elapsed(%llums) window(%ums)",
					  head->Timestamp(), expected_seq, head_start,
					  static_cast<unsigned long long>(head->GetElapsed()), _reorder_window_ms);
				return false;
			}
			if (_has_gap_notified_timestamp == false || _last_gap_notified_timestamp != it->first)
			{
				logtd("Unresolved non-NACK inter-frame gap: ts(%u) expected_seq(%u) head_start(%u) gap(%d)",
					  head->Timestamp(), expected_seq, head_start, static_cast<int>(gap));
				_has_gap_notified_timestamp = true;
				_last_gap_notified_timestamp = it->first;
				discard_notifications.push_back(_keyframe_count > 0);
			}
		}
	}

	return true;
}

std::shared_ptr<RtpFrame> RtpFrameJitterBuffer::PopAvailableFrame()
{
	std::shared_ptr<RtpFrame> frame;
	std::function<void(bool)> on_discarded;
	std::vector<bool> discard_notifications;
	{
		ov::LockGuard<ov::Mutex> lock(_lock);
		if (HasAvailableFrameInternal(discard_notifications))
		{
			auto it = _rtp_frames.begin();
			frame = it->second;

			logtt("Pop frame ts(%u) ext(%" PRIu64 ") packets(%zu) elapsed(%llums) buffered(%zu)",
				  frame->Timestamp(), it->first, frame->PacketCount(),
				  static_cast<unsigned long long>(frame->GetElapsed()),
				  _rtp_frames.size());

			RemoveFrame(it, /*was_discarded=*/false);
		}
		if (discard_notifications.empty() == false)
		{
			on_discarded = _on_frame_discarded;
		}
	}
	DispatchDiscardNotifications(on_discarded, discard_notifications);
	return frame;
}
