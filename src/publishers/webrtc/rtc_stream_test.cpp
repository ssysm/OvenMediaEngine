//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "rtc_stream.h"

#include <base/info/application.h>
#include <gtest/gtest.h>

#include <chrono>

#include "rtc_application.h"

namespace
{
	class TestApplicationInfo : public info::Application
	{
	public:
		using info::Application::GetInvalidApplication;
	};
}  // namespace

// Friended by RtcStream; TEST_F bodies go through its helpers.
class RtcStreamStopTest : public ::testing::Test
{
protected:
	static size_t AddVideoPacketizer(const std::shared_ptr<RtcStream> &stream)
	{
		auto video = std::make_shared<MediaTrack>();
		video->SetId(1);
		video->SetMediaType(cmn::MediaType::Video);
		video->SetCodecId(cmn::MediaCodecId::Vp8);

		stream->_video_ssrc = 1000;
		stream->AddPacketizer(video);

		return stream->_packetizers.size();
	}

	static std::weak_ptr<RtcStream::PaceGroup> AttachPacerWithFutureFrame(
		const std::shared_ptr<RtcStream> &stream,
		uint32_t track_id,
		uint32_t delay_ms,
		std::weak_ptr<MediaPacket> &out_packet_weak)
	{
		auto group = std::make_shared<RtcStream::PaceGroup>();
		group->scheduler = std::make_shared<ov::DelayQueue>("TestFP");
		group->scheduler->Start();
		group->packetize_running.store(true, std::memory_order_release);
		std::weak_ptr<RtcStream::PaceGroup> group_weak = group;
		group->packetize_thread = std::thread([group_weak]() {
			while (true)
			{
				auto locked = group_weak.lock();
				if (locked == nullptr)
				{
					break;
				}
				auto pkt = locked->packetize_queue.Dequeue();
				locked.reset();
				if (pkt.has_value() == false)
				{
					break;
				}
			}
		});

		auto pacer = std::make_shared<FramePacer>("test/teardown", 1, 90000, delay_ms);
		pacer->Init(group->scheduler,
					[group_weak](const std::shared_ptr<MediaPacket> &pkt) {
						auto locked = group_weak.lock();
						if (locked == nullptr || locked->packetize_running.load(std::memory_order_acquire) == false)
						{
							return;
						}
						locked->packetize_queue.Enqueue(pkt);
					});

		{
			std::lock_guard<std::shared_mutex> lock(stream->_pacers_lock);
			stream->_pacer_enabled		  = true;
			stream->_jitter_buffer_enabled = true;
			stream->_jitter_buffer_max_ms  = static_cast<int>(delay_ms);
			stream->_pace_groups[track_id] = group;
			stream->_pacers[track_id]	   = pacer;
		}

		uint8_t payload[4] = {0x00, 0x00, 0x00, 0x01};
		auto packet = std::make_shared<MediaPacket>(cmn::MediaType::Video, track_id, payload, sizeof(payload),
													0, 0, 1500, MediaPacketFlag::Key,
													cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
		out_packet_weak = packet;
		pacer->Push(packet, std::chrono::steady_clock::now());

		return group_weak;
	}

	static void ConfigurePendingHold(const std::shared_ptr<RtcStream> &stream, int max_jitter_ms)
	{
		stream->_pacer_enabled		   = true;
		stream->_jitter_buffer_enabled = true;
		stream->_jitter_buffer_max_ms  = max_jitter_ms;
	}
};

// A stream that never started is released once it is stopped, with the packetizers it holds.
// `RtcStream::Start()` stops itself this way on its no-playlist failure, which a test config cannot select
TEST_F(RtcStreamStopTest, StopReleasesPacketizersOfStreamThatNeverStarted)
{
	auto app	= std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
	auto stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
	ASSERT_NE(stream, nullptr);
	ASSERT_EQ(AddVideoPacketizer(stream), 1u);

	std::weak_ptr<RtcStream> weak_stream = stream;

	// Never started, so `Stop()` reports that there was nothing to stop
	EXPECT_FALSE(stream->EnterStop(pub::Stream::StopCause::StreamDeleted));
	stream.reset();

	EXPECT_TRUE(weak_stream.expired());
}

// Stopping a stream while a frame is scheduled far in the future must cleanly release
// the PaceGroup, DelayQueue callbacks, queued MediaPacket, and RtcStream immediately.
TEST_F(RtcStreamStopTest, StopWithFutureScheduledFrameDestroysPaceGroupAndMedia)
{
	auto app	= std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
	auto stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
	ASSERT_NE(stream, nullptr);
	ASSERT_TRUE(stream->EnterStart());

	std::weak_ptr<MediaPacket> weak_packet;
	auto weak_group = AttachPacerWithFutureFrame(stream, 1, 5000, weak_packet);
	ASSERT_FALSE(weak_group.expired());
	ASSERT_FALSE(weak_packet.expired());

	std::weak_ptr<RtcStream> weak_stream = stream;

	const auto stop_start = std::chrono::steady_clock::now();
	EXPECT_TRUE(stream->EnterStop(pub::Stream::StopCause::StreamDeleted));
	const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
							 std::chrono::steady_clock::now() - stop_start)
							 .count();
	stream.reset();

	EXPECT_LT(stop_ms, 2000);
	EXPECT_TRUE(weak_group.expired());
	EXPECT_TRUE(weak_packet.expired());
	EXPECT_TRUE(weak_stream.expired());
}

// Pending-rung hold window must scale with pacing delay + headroom so delta frames
// are not dropped while the pending keyframe is still being held in the pacer.
TEST_F(RtcStreamStopTest, PendingRungHoldScalesWithPacingDelay)
{
	auto app	= std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
	auto stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
	ASSERT_NE(stream, nullptr);
	ASSERT_TRUE(stream->EnterStart());

	ConfigurePendingHold(stream, 2000);
	EXPECT_GE(stream->GetPendingRungHoldWindow(2), std::chrono::milliseconds(3500));

	auto dummy_session = std::make_shared<RtcSession>(info::Session(*stream, 1), nullptr, nullptr, stream, "test",
													  std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer), nullptr,
													  nullptr, 0, nullptr);
	// Track 1 is current, track 2 is pending next.
	stream->SetSessionDemandedTracks(dummy_session, {1}, {2}, false);

	const auto t0 = std::chrono::steady_clock::now();
	// Delta before keyframe is dropped.
	EXPECT_FALSE(stream->PassesDemandFilter(2, false, t0));
	// Keyframe opens the pending hold window.
	EXPECT_TRUE(stream->PassesDemandFilter(2, true, t0));
	// Delta at t0 + 1800ms (past old fixed 1000ms hold, but within 2000+1500ms) is still allowed.
	EXPECT_TRUE(stream->PassesDemandFilter(2, false, t0 + std::chrono::milliseconds(1800)));
	// Delta past scaled window (t0 + 4000ms) expires cleanly.
	EXPECT_FALSE(stream->PassesDemandFilter(2, false, t0 + std::chrono::milliseconds(4000)));

	stream->ClearSessionDemandedTracks(dummy_session->GetId());
	EXPECT_TRUE(stream->EnterStop(pub::Stream::StopCause::StreamDeleted));
}
