//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "rtc_session.h"

#include <base/info/application.h>
#include <base/ovlibrary/byte_io.h>
#include <gtest/gtest.h>
#include <modules/rtp_rtcp/rtcp_info/nack.h>

#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_stream.h"

namespace
{
	class TestApplicationInfo : public info::Application
	{
	public:
		using info::Application::GetInvalidApplication;
	};

	// Stands in for the SRTP node and keeps every RTP packet the session sends.
	class RecordingNode : public ov::Node
	{
	public:
		RecordingNode()
			: ov::Node(NodeType::Srtp)
		{
		}

		bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override
		{
			if (from_node == NodeType::Rtp)
			{
				rtp_packets.push_back(data);
			}
			return true;
		}

		bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
		{
			return true;
		}

		std::vector<std::shared_ptr<ov::Data>> rtp_packets;
	};
}  // namespace

// Friended by RtcSession and RtcStream; TEST_F bodies go through its helpers.
class RtcSessionNackTest : public ::testing::Test
{
protected:
	static constexpr uint32_t kVideoTrackId = 1;
	static constexpr uint32_t kVideoSsrc = 1000;
	static constexpr uint8_t kVideoPayloadType = static_cast<uint8_t>(FixedRtcPayloadType::VP8_PAYLOAD_TYPE);

	void SetUp() override
	{
		auto app = std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
		auto stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
		ASSERT_TRUE(stream->EnterStart());

		auto video = std::make_shared<MediaTrack>();
		video->SetId(kVideoTrackId);
		video->SetCodecId(cmn::MediaCodecId::Vp8);
		// RTX is off in the default config, so the stream has no history yet.
		stream->AddRtpHistory(video);
		history = stream->GetHistory(kVideoTrackId, kVideoPayloadType);
		ASSERT_NE(history, nullptr);

		session = std::make_shared<RtcSession>(info::Session(*stream, 1), nullptr, nullptr, stream, "test",
											   std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer), nullptr,
											   nullptr, 0, nullptr);
		session->_rtx_enabled = true;
		session->_video_ssrc = kVideoSsrc;
		session->_rtp_rtcp = std::make_shared<RtpRtcp>(nullptr);
		ASSERT_TRUE(session->_rtp_rtcp->AddRtpSender(kVideoPayloadType, kVideoSsrc, 90000, "test"));
		session->_rtp_rtcp->RegisterNextNode(wire);
		ASSERT_TRUE(session->_rtp_rtcp->Start());
	}

	void LogSentVideoPacket(uint16_t sequence_number)
	{
		auto packet = std::make_shared<RtpPacket>();
		packet->SetTrackId(kVideoTrackId);
		packet->SetVideoPacket(true);
		packet->SetPayloadType(kVideoPayloadType);
		packet->SetSequenceNumber(sequence_number);
		history->StoreRtpPacket(packet);
		// Seed the sent-packet lookup; this test exercises NACK processing.
		auto sent = std::make_shared<RtcSession::RtpSentLog>();
		sent->_track_id = kVideoTrackId;
		sent->_payload_type = kVideoPayloadType;
		sent->_origin_sequence_number = sequence_number;
		sent->_sequence_number = sequence_number;
		session->_video_rtp_sent_record_map[sequence_number % MAX_RTP_RECORDS] = sent;
	}

	void ReceiveNack(const std::vector<uint16_t> &lost_ids)
	{
		auto nack = std::make_shared<NACK>();
		nack->SetMediaSsrc(kVideoSsrc);
		for (auto id : lost_ids)
		{
			nack->AddLostId(id);
		}
		session->ProcessNACK(nack);
	}

	uint16_t NextRtxSequenceNumber() const
	{
		return session->_rtx_sequence_number;
	}

	std::shared_ptr<RtpHistory> history;
	std::shared_ptr<RtcSession> session;
	std::shared_ptr<RecordingNode> wire = std::make_shared<RecordingNode>();
};

TEST_F(RtcSessionNackTest, RetransmitsEveryLostPacketInOneNack)
{
	LogSentVideoPacket(10);
	LogSentVideoPacket(11);
	LogSentVideoPacket(12);
	auto first_rtx_sequence_number = NextRtxSequenceNumber();

	ReceiveNack({10, 11, 12});

	ASSERT_EQ(wire->rtp_packets.size(), 3u);
	for (uint16_t i = 0; i < 3; i++)
	{
		RtpPacket rtx(wire->rtp_packets[i]);
		EXPECT_EQ(rtx.SequenceNumber(), static_cast<uint16_t>(first_rtx_sequence_number + i));
		// RFC 4588: the RTX payload starts with the original sequence number.
		EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(rtx.Payload()), 10 + i);
	}
}

namespace
{
	class FailingSrtpNode : public ov::Node
	{
	public:
		FailingSrtpNode()
			: ov::Node(NodeType::Srtp)
		{
		}

		bool OnDataReceivedFromPrevNode(NodeType, const std::shared_ptr<ov::Data> &) override
		{
			return allow_send;
		}

		bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
		{
			return true;
		}

		bool allow_send = false;
	};
}  // namespace

// Friended by RtcSession (and uses public RtcStream demand APIs).
class RtcSessionTest : public ::testing::Test
{
protected:
	static constexpr uint8_t kAudioPayloadType = static_cast<uint8_t>(FixedRtcPayloadType::OPUS_PAYLOAD_TYPE);
	static constexpr uint8_t kVideoPayloadType = static_cast<uint8_t>(FixedRtcPayloadType::VP8_PAYLOAD_TYPE);

	void SetUp() override
	{
		app	   = std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
		stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
		ASSERT_TRUE(stream->EnterStart());

		session = std::make_shared<RtcSession>(info::Session(*stream, 42), nullptr, nullptr, stream, "test",
											   std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer), nullptr,
											   nullptr, 0, nullptr);
	}

	void TearDown() override
	{
		if (session != nullptr)
		{
			session->Stop();
		}
		if (stream != nullptr)
		{
			stream->EnterStop(pub::Stream::StopCause::StreamDeleted);
		}
	}

	static std::shared_ptr<MediaTrack> MakeTrack(uint32_t id, cmn::MediaType type, cmn::MediaCodecId codec, int32_t bitrate)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetMediaType(type);
		track->SetCodecId(codec);
		track->SetBitrateByConfig(bitrate);
		return track;
	}

	static std::shared_ptr<RtpPacket> MakeAudioRtp(uint32_t track_id, uint8_t payload_type, uint16_t seq)
	{
		auto pkt = std::make_shared<RtpPacket>();
		pkt->SetTrackId(track_id);
		pkt->SetVideoPacket(false);
		pkt->SetPayloadType(payload_type);
		pkt->SetSequenceNumber(seq);
		pkt->SetFirstPacketOfFrame(true);
		pkt->SetLastPacketOfFrame(true);
		return pkt;
	}

	static std::shared_ptr<RtpPacket> MakeVideoRtp(uint32_t track_id, uint8_t payload_type, uint16_t seq, bool keyframe)
	{
		auto pkt = std::make_shared<RtpPacket>();
		pkt->SetTrackId(track_id);
		pkt->SetVideoPacket(true);
		pkt->SetPayloadType(payload_type);
		pkt->SetSequenceNumber(seq);
		pkt->SetKeyframe(keyframe);
		pkt->SetFirstPacketOfFrame(true);
		pkt->SetLastPacketOfFrame(true);
		return pkt;
	}

	void SetupAudioOnlyMultiSlotSession(std::shared_ptr<RtcRendition> &out_r1, std::shared_ptr<RtcRendition> &out_r2)
	{
		auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 2000000);
		auto a1_slot0 = MakeTrack(10, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 64000);
		auto a1_slot1 = MakeTrack(11, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 64000);

		auto v2 = MakeTrack(2, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1000000);
		auto a2_slot0 = MakeTrack(20, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 48000);
		auto a2_slot1 = MakeTrack(21, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 48000);

		out_r1 = std::make_shared<RtcRendition>("high", v1, a1_slot0, std::vector<std::shared_ptr<const MediaTrack>>{a1_slot0, a1_slot1});
		out_r2 = std::make_shared<RtcRendition>("low", v2, a2_slot0, std::vector<std::shared_ptr<const MediaTrack>>{a2_slot0, a2_slot1});

		auto playlist = std::make_shared<RtcPlaylist>("test", "test", cmn::MediaCodecId::Vp8, cmn::MediaCodecId::Opus);
		playlist->AddRendition(out_r1);
		playlist->AddRendition(out_r2);

		// Video rejected (_video_payload_type == 0), audio slot 0 rejected, audio slot 1 active.
		session->_video_payload_type = 0;
		session->_audio_payload_type = kAudioPayloadType;

		RtcSession::AudioSlot slot0;
		slot0.mid	 = "audio0";
		slot0.ssrc	 = 2000;
		slot0.active = false;

		RtcSession::AudioSlot slot1;
		slot1.mid		   = "audio1";
		slot1.ssrc		   = 2001;
		slot1.payload_type = kAudioPayloadType;
		slot1.active	   = true;

		session->_audio_slots		= {slot0, slot1};
		session->_playlist			= playlist;
		session->_current_rendition = out_r1;
		session->PublishTrackDemand();
	}

	std::shared_ptr<const RtcRendition> CurrentRendition() const { return session->GetCurrentRendition(); }
	std::shared_ptr<const RtcRendition> NextRendition() const { return session->GetNextRendition(); }
	void SetNextRendition(const std::shared_ptr<const RtcRendition> &r) { session->SetNextRendition(r); }
	void ChangeRendition(const std::shared_ptr<const RtcRendition> &expected) { session->ChangeRendition(expected); }
	void PublishTrackDemand() { session->PublishTrackDemand(); }
	bool IsSelectedPacket(const std::shared_ptr<const RtpPacket> &pkt, size_t &slot_index) { return session->IsSelectedPacket(pkt, slot_index); }
	void ProcessOutgoingRtp(const std::shared_ptr<RtpPacket> &pkt) { session->ProcessOutgoingRtp(pkt); }
	void StopSendThread() { session->StopSendThread(); }
	size_t GetSendQueueSize() const { return session->GetSendQueueSize(); }
	uint64_t GetSendQueueDrops() const { return session->_send_queue_drops.load(); }
	static constexpr size_t HardDropQueueCap() { return RtcSession::kHardDropQueuePackets; }

	void OpenSendQueueWithoutThread()
	{
		std::lock_guard<std::mutex> lock(session->_send_queue_mutex);
		session->_send_queue_open = true;
	}

	void SetupVideoPlaylistSession(const std::shared_ptr<RtcPlaylist> &playlist,
								   const std::shared_ptr<const RtcRendition> &initial)
	{
		session->_video_payload_type = kVideoPayloadType;
		session->_playlist			 = playlist;
		session->_current_rendition	 = initial;
	}

	void SetupSendBytesTestSession(const std::shared_ptr<RtcRendition> &r1,
								   const std::shared_ptr<FailingSrtpNode> &wire)
	{
		session->_video_payload_type = kVideoPayloadType;
		session->_video_ssrc		 = 1000;
		session->_current_rendition	 = r1;
		session->_rtp_rtcp			 = std::make_shared<RtpRtcp>(nullptr);
		ASSERT_TRUE(session->_rtp_rtcp->AddRtpSender(kVideoPayloadType, 1000, 90000, "test"));
		session->_rtp_rtcp->RegisterNextNode(wire);
		ASSERT_TRUE(session->_rtp_rtcp->Start());
		ASSERT_TRUE(session->pub::Session::Start());
	}

	std::shared_ptr<RtcApplication> app;
	std::shared_ptr<RtcStream> stream;
	std::shared_ptr<RtcSession> session;
};

// When video is rejected (_video_payload_type == 0) and audio slot 0 is rejected while
// slot 1 is active, a pending rendition switch must complete immediately on active slot 1
// audio packets without getting stuck waiting for a video keyframe.
TEST_F(RtcSessionTest, AudioOnlyWithRejectedSlot0SwitchesImmediatelyOnActiveSlot1)
{
	std::shared_ptr<RtcRendition> r1, r2;
	SetupAudioOnlyMultiSlotSession(r1, r2);

	// Initial demand: only r1's active slot 1 audio track (11).
	EXPECT_FALSE(stream->IsTrackDemanded(1));
	EXPECT_FALSE(stream->IsTrackDemanded(10));
	EXPECT_TRUE(stream->IsTrackFullyDemanded(11));

	// Request ABR downgrade -> sets pending rendition to r2.
	ASSERT_TRUE(session->RequestChangeRendition(RtcSession::SwitchOver::LOWER));
	EXPECT_EQ(NextRendition(), r2);
	EXPECT_FALSE(stream->IsTrackDemanded(2));
	EXPECT_FALSE(stream->IsTrackDemanded(20));
	EXPECT_TRUE(stream->IsTrackDemanded(21));

	// Rejected slot 0 audio packet for r2 must not trigger switch or be selected.
	size_t slot_index = 99;
	EXPECT_FALSE(IsSelectedPacket(MakeAudioRtp(20, kAudioPayloadType, 1), slot_index));
	EXPECT_EQ(CurrentRendition(), r1);
	EXPECT_EQ(NextRendition(), r2);

	// Active slot 1 audio packet for r2 commits the switch immediately and is selected on slot 1.
	EXPECT_TRUE(IsSelectedPacket(MakeAudioRtp(21, kAudioPayloadType, 2), slot_index));
	EXPECT_EQ(slot_index, 1u);
	EXPECT_EQ(CurrentRendition(), r2);
	EXPECT_EQ(NextRendition(), nullptr);

	// Demand updated atomically: r1's track 11 released, r2's track 21 fully demanded.
	EXPECT_FALSE(stream->IsTrackDemanded(11));
	EXPECT_TRUE(stream->IsTrackFullyDemanded(21));
}

// Verifying expected pending target prevents committing a newer target on an older keyframe,
// and stopping a session prevents subsequent demand updates from repopulating RtcStream.
TEST_F(RtcSessionTest, ChangeRenditionChecksExpectedTargetAndStopRejectsDemandUpdates)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 3000000);
	auto v2 = MakeTrack(2, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 2000000);
	auto v3 = MakeTrack(3, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1000000);

	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto r2 = std::make_shared<RtcRendition>("r2", v2, nullptr);
	auto r3 = std::make_shared<RtcRendition>("r3", v3, nullptr);

	auto playlist = std::make_shared<RtcPlaylist>("test", "test", cmn::MediaCodecId::Vp8, cmn::MediaCodecId::None);
	playlist->AddRendition(r1);
	playlist->AddRendition(r2);
	playlist->AddRendition(r3);

	SetupVideoPlaylistSession(playlist, r1);
	SetNextRendition(r3);

	// Attempting to commit with stale expected_next (r2 != r3) must be a no-op.
	ChangeRendition(r2);
	EXPECT_EQ(CurrentRendition(), r1);
	EXPECT_EQ(NextRendition(), r3);

	// Committing with matching expected_next (r3) succeeds.
	ChangeRendition(r3);
	EXPECT_EQ(CurrentRendition(), r3);
	EXPECT_EQ(NextRendition(), nullptr);
	EXPECT_TRUE(stream->IsTrackFullyDemanded(3));

	// Once stopped, late rendition/demand updates must be rejected cleanly.
	ASSERT_TRUE(session->Stop());
	EXPECT_FALSE(stream->IsTrackDemanded(3));
	EXPECT_FALSE(session->RequestChangeRendition("r1"));
	SetNextRendition(r1);
	PublishTrackDemand();
	EXPECT_FALSE(stream->IsTrackDemanded(1));
	EXPECT_FALSE(stream->IsTrackDemanded(3));
}

// Filling the bounded send queue to capacity (24,000) and concurrently stopping the
// send thread must evict cleanly, release queued packets, and never hang teardown.
TEST_F(RtcSessionTest, FullSendQueueEvictsAndStopsCleanlyWithoutHanging)
{
	OpenSendQueueWithoutThread();

	// Fill past the 24,000 hard cap without a consumer running.
	std::weak_ptr<RtpPacket> first_packet_weak;
	for (size_t i = 0; i < HardDropQueueCap() + 16; ++i)
	{
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, static_cast<uint16_t>(i), i == 0);
		if (i == 0)
		{
			first_packet_weak = pkt;
		}
		session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(std::move(pkt)));
	}

	EXPECT_EQ(GetSendQueueSize(), HardDropQueueCap());
	EXPECT_EQ(GetSendQueueDrops(), 16u);
	EXPECT_TRUE(first_packet_weak.expired());

	// StopSendThread() clears all queued packets and closes admission atomically.
	StopSendThread();
	EXPECT_EQ(GetSendQueueSize(), 0u);

	// Sending after close must return immediately without re-enqueuing or looping.
	session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(MakeVideoRtp(1, kVideoPayloadType, 99, true)));
	EXPECT_EQ(GetSendQueueSize(), 0u);
}

// Failed underlying RTP/UDP send must not increment RecordSentBytes().
TEST_F(RtcSessionTest, FailedSendDoesNotCountSentBytes)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1000000);
	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);

	auto wire = std::make_shared<FailingSrtpNode>();
	SetupSendBytesTestSession(r1, wire);

	auto pkt = MakeVideoRtp(1, kVideoPayloadType, 1, true);
	wire->allow_send = false;
	ProcessOutgoingRtp(pkt);
	EXPECT_EQ(session->GetSessionSentBytes(), 0u);

	wire->allow_send = true;
	ProcessOutgoingRtp(pkt);
	EXPECT_GT(session->GetSessionSentBytes(), 0u);
}
