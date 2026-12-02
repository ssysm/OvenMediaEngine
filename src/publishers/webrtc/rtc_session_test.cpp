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
#include <modules/rtp_rtcp/red_rtp_packet.h>
#include <modules/rtp_rtcp/rtcp_info/nack.h>
#include <modules/rtp_rtcp/rtcp_info/transport_cc.h>
#include <modules/rtp_rtcp/rtcp_packet.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_playout_delay.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_transport_cc.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extensions.h>

#include <thread>

#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_rtp_rewrite_rule.h"
#include "rtc_stream.h"
#include "whep_negotiator.h"
#include <modules/sdp/sdp_regex_pattern.h>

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
				{
					std::lock_guard<std::mutex> lock(mutex);
					rtp_packets.push_back(data);
				}
				cv.notify_all();
			}
			return true;
		}

		bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
		{
			return true;
		}

		bool WaitForCount(size_t count, std::chrono::milliseconds timeout)
		{
			std::unique_lock<std::mutex> lock(mutex);
			return cv.wait_for(lock, timeout, [this, count]() { return rtp_packets.size() >= count; });
		}

		std::vector<std::shared_ptr<ov::Data>> SnapshotPackets() const
		{
			std::lock_guard<std::mutex> lock(mutex);
			return rtp_packets;
		}

		mutable std::mutex mutex;
		std::condition_variable cv;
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
		app	   = std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
		stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);
		ASSERT_TRUE(stream->EnterStart());

		auto video = std::make_shared<MediaTrack>();
		video->SetId(kVideoTrackId);
		video->SetCodecId(cmn::MediaCodecId::Vp8);
		// RTX is off in the default config, so the stream has no history yet.
		stream->_ulpfec_enabled = true;
		stream->AddRtpHistory(video);
		history		= stream->GetHistory(kVideoTrackId, kVideoPayloadType);
		red_history = stream->GetHistory(kVideoTrackId, static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE));
		ASSERT_NE(history, nullptr);
		ASSERT_NE(red_history, nullptr);

		session = std::make_shared<RtcSession>(info::Session(*stream, 1), nullptr, nullptr, stream, "test",
											   std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer), nullptr,
											   nullptr, 0, nullptr);
		session->_rtx_enabled = true;
		session->_video_ssrc  = kVideoSsrc;
		session->_rtp_rtcp	  = std::make_shared<RtpRtcp>(nullptr);
		ASSERT_TRUE(session->_rtp_rtcp->AddRtpSender(kVideoPayloadType, kVideoSsrc, 90000, "test"));
		session->_rtp_rtcp->RegisterNextNode(wire);
		ASSERT_TRUE(session->_rtp_rtcp->Start());

		// Retransmissions go out on the session's send thread; this test drains its queue itself.
		session->SetState(pub::Session::SessionState::Started);
		std::lock_guard<std::mutex> lock(session->_send_queue_mutex);
		session->_send_queue_open = true;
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

	void LogSentVideoPacket(uint16_t sequence_number, bool with_twcc = false, uint16_t twcc_seq = 0, uint64_t packet_index = 0)
	{
		auto packet = std::make_shared<RtpPacket>();
		packet->SetTrackId(kVideoTrackId);
		packet->SetVideoPacket(true);
		packet->SetPayloadType(kVideoPayloadType);
		packet->SetSequenceNumber(sequence_number);
		if (with_twcc)
		{
			RtpHeaderExtensions exts;
			auto twcc = std::make_shared<RtpHeaderExtensionTransportCc>();
			twcc->SetSequenceNumber(twcc_seq);
			exts.AddExtention(twcc);
			packet->SetExtensions(exts);
		}
		uint8_t payload[64];
		memset(payload, static_cast<uint8_t>(sequence_number & 0xFF), sizeof(payload));
		packet->SetPayload(payload, sizeof(payload));
		history->StoreRtpPacket(packet);
		// Seed the sent-packet lookup; this test exercises NACK processing.
		auto sent = std::make_shared<RtcSession::RtpSentLog>();
		if (packet_index == 0)
		{
			packet_index = ++session->_video_sent_packet_index;
		}
		else if (packet_index > session->_video_sent_packet_index)
		{
			session->_video_sent_packet_index = packet_index;
		}
		sent->_packet_index = packet_index;
		sent->_track_id = kVideoTrackId;
		sent->_payload_type = kVideoPayloadType;
		sent->_origin_sequence_number = sequence_number;
		sent->_sequence_number = sequence_number;
		session->_video_rtp_sent_record_map[sequence_number % MAX_RTP_RECORDS] = sent;
		session->_newest_video_sent_sequence_number = sequence_number;
		session->_has_sent_video_record = true;
	}

	void LogSentRedMediaPacket(uint16_t sequence_number, uint16_t origin_sequence_number)
	{
		auto base_header = std::make_shared<RtpPacket>();
		base_header->SetTrackId(kVideoTrackId);
		base_header->SetVideoPacket(true);
		base_header->SetPayloadType(kVideoPayloadType);
		uint8_t payload[64];
		memset(payload, static_cast<uint8_t>(origin_sequence_number & 0xFF), sizeof(payload));
		base_header->SetPayload(payload, sizeof(payload));
		auto red_packet = std::make_shared<RedRtpPacket>(
			static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), *base_header);
		red_packet->SetSequenceNumber(origin_sequence_number);
		red_packet->PackageAsRtp();
		red_history->StoreRtpPacket(red_packet);

		auto sent = std::make_shared<RtcSession::RtpSentLog>();
		sent->_packet_index = ++session->_video_sent_packet_index;
		sent->_track_id = kVideoTrackId;
		sent->_payload_type = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE);
		sent->_origin_sequence_number = origin_sequence_number;
		sent->_sequence_number = sequence_number;
		session->_video_rtp_sent_record_map[sequence_number % MAX_RTP_RECORDS] = sent;
		session->_newest_video_sent_sequence_number = sequence_number;
		session->_has_sent_video_record = true;
	}

	void LogSentFecPacket(uint16_t sequence_number, uint16_t origin_sequence_number, uint16_t origin_sn_base = 0, uint16_t mapped_sn_base = 0)
	{
		if (origin_sn_base == 0)
		{
			origin_sn_base = static_cast<uint16_t>(origin_sequence_number - 1);
		}
		if (mapped_sn_base == 0)
		{
			mapped_sn_base = static_cast<uint16_t>(sequence_number - 1);
		}
		auto base_header = std::make_shared<RtpPacket>();
		base_header->SetTrackId(kVideoTrackId);
		base_header->SetVideoPacket(true);
		base_header->SetPayloadType(kVideoPayloadType);
		auto fec_packet = std::make_shared<RedRtpPacket>(
			static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
			static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE),
			*base_header);
		fec_packet->SetUlpfec(true, kVideoPayloadType);
		fec_packet->SetSequenceNumber(origin_sequence_number);
		uint8_t fec_body[16] = {};
		ByteWriter<uint16_t>::WriteBigEndian(&fec_body[2], origin_sn_base);
		fec_body[12] = 0x80;  // mask bit 0 set
		fec_packet->SetPayload(fec_body, sizeof(fec_body));
		fec_packet->PackageAsRtp();
		red_history->StoreRtpPacket(fec_packet);

		auto sent = std::make_shared<RtcSession::RtpSentLog>();
		sent->_packet_index = ++session->_video_sent_packet_index;
		sent->_track_id = kVideoTrackId;
		sent->_payload_type = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE);
		sent->_origin_sequence_number = origin_sequence_number;
		sent->_sequence_number = sequence_number;
		sent->_is_fec = true;
		sent->_fec_sn_base = mapped_sn_base;
		session->_video_rtp_sent_record_map[sequence_number % MAX_RTP_RECORDS] = sent;
		session->_newest_video_sent_sequence_number = sequence_number;
		session->_has_sent_video_record = true;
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
		// What the send thread does when woken
		session->SendQueuedRtx();
	}

	uint16_t NextRtxSequenceNumber() const
	{
		return session->_rtx_sequence_number;
	}

	void EnableVideoTwcc(uint16_t initial_wide_seq)
	{
		session->_video_transport_cc_enabled = true;
		session->_wide_sequence_number		 = initial_wide_seq;
	}

	uint16_t WideSequenceNumber() const
	{
		return session->_wide_sequence_number;
	}

	void SetNewestKeyframeByIndex(uint64_t packet_index, int64_t age_ms)
	{
		std::lock_guard<std::shared_mutex> lock(session->_rtp_record_map_lock);
		session->_has_sent_keyframe			  = true;
		session->_newest_keyframe_packet_index = packet_index;
		session->_newest_keyframe_sent_ms	  = std::chrono::duration_cast<std::chrono::milliseconds>(
												std::chrono::steady_clock::now().time_since_epoch())
												.count() -
											age_ms;
	}

	void SetNewestKeyframe(uint16_t seq, int64_t age_ms)
	{
		auto log = session->TraceRtpSentByVideoSeqNo(seq);
		ASSERT_NE(log, nullptr);
		SetNewestKeyframeByIndex(log->_packet_index, age_ms);
	}

	void RecordVideoSequenceMapping(uint32_t track_id, uint16_t origin_seq, uint16_t session_seq, bool is_fec = false)
	{
		session->_video_sequence_map[origin_seq % RtcSession::kSequenceMapSize] = {track_id, origin_seq, session_seq, true, is_fec};
	}

	bool RemapFecSnBase(RtpPacket &fec, uint16_t &out_mapped_sn_base)
	{
		return session->RemapFecSnBase(fec, out_mapped_sn_base);
	}

	void SetMediaRateBytesPerSecond(double bytes_per_sec, uint64_t burst_bytes)
	{
		session->_media_bytes_per_second.store(bytes_per_sec, std::memory_order_relaxed);
		session->_rtx_burst_bytes.store(burst_bytes, std::memory_order_relaxed);
	}

	void SetRedCapabilities(bool red, bool ulpfec, bool red_rtx)
	{
		session->_red_enabled	  = red;
		session->_ulpfec_enabled  = ulpfec;
		session->_red_rtx_enabled = red_rtx;
	}

	void NegotiateVideoCapabilities(const MediaDescription &peer_media_desc, uint8_t video_pt)
	{
		session->_video_payload_type = video_pt;
		session->NegotiateVideoCapabilities(peer_media_desc);
	}

	void SetCurrentRendition(const std::shared_ptr<const RtcRendition> &rendition)
	{
		session->_current_rendition = rendition;
	}

	void SetRtxTokens(double tokens)
	{
		std::lock_guard<std::mutex> lock(session->_rtx_budget_mutex);
		session->_rtx_refilled_at = std::chrono::steady_clock::now();
		session->_rtx_tokens	  = tokens;
	}

	bool IsSelectedPacket(const std::shared_ptr<const RtpPacket> &pkt, size_t &audio_slot)
	{
		return session->IsSelectedPacket(pkt, audio_slot);
	}

	size_t GetSendQueueSize() const
	{
		return session->GetSendQueueSize();
	}

	void ProcessNackOnly(const std::shared_ptr<NACK> &nack)
	{
		session->ProcessNACK(nack);
	}

	void DrainRtxQueue()
	{
		session->SendQueuedRtx();
	}

	static std::shared_ptr<RedRtpPacket> MakeFecPacket(uint16_t origin_base, uint16_t short_mask)
	{
		auto base_header = std::make_shared<RtpPacket>();
		base_header->SetTrackId(kVideoTrackId);
		base_header->SetVideoPacket(true);
		base_header->SetPayloadType(kVideoPayloadType);
		auto fec = std::make_shared<RedRtpPacket>(
			static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
			static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE),
			*base_header);
		fec->SetUlpfec(true, kVideoPayloadType);
		uint8_t body[16] = {};
		ByteWriter<uint16_t>::WriteBigEndian(&body[2], origin_base);
		ByteWriter<uint16_t>::WriteBigEndian(&body[12], short_mask);
		fec->SetPayload(body, sizeof(body));
		fec->PackageAsRtp();
		return fec;
	}

	std::shared_ptr<RtcApplication> app;
	std::shared_ptr<RtcStream> stream;
	std::shared_ptr<RtpHistory> history;
	std::shared_ptr<RtpHistory> red_history;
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

TEST_F(RtcSessionNackTest, DoesNotAnswerNackForOverwrittenSentLogSlot)
{
	LogSentVideoPacket(10);
	// Overwrite the same ring slot with a newer sequence number
	LogSentVideoPacket(static_cast<uint16_t>(10 + MAX_RTP_RECORDS));

	ReceiveNack({10});
	EXPECT_TRUE(wire->rtp_packets.empty());
}

TEST_F(RtcSessionNackTest, AssignsFreshTransportWideSeqAndAppliesWhepRewriteOnRtx)
{
	EnableVideoTwcc(500);

	auto rewrite = std::make_shared<RtcRtpRewriteRule>();
	rewrite->SetPayloadType(kVideoPayloadType + 1, 105);
	rewrite->SetExtensionId(true, RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, 7);
	session->SetRtpRewriteRule(rewrite);

	LogSentVideoPacket(42, /*with_twcc=*/true, /*twcc_seq=*/10);
	ReceiveNack({42});

	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	RtpPacket rtx(wire->rtp_packets[0]);
	EXPECT_EQ(rtx.PayloadType(), 105);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(rtx.Payload()), 42);
	// Extension id 3 was rewritten to player id 7, carrying the fresh wide seq 500 (not 10)
	EXPECT_FALSE(rtx.GetExtension<uint16_t>(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID).has_value());
	auto wide_seq = rtx.GetExtension<uint16_t>(7);
	ASSERT_TRUE(wide_seq.has_value());
	EXPECT_EQ(*wide_seq, 500u);
	EXPECT_EQ(WideSequenceNumber(), 501u);
}

TEST_F(RtcSessionNackTest, DropsStaleRtxOlderThanNewestKeyframeAfter200Ms)
{
	LogSentVideoPacket(10);
	LogSentVideoPacket(20);
	LogSentVideoPacket(25);

	// Keyframe at seq 20 sent 250 ms ago supersedes seq 10, but not seq 20 or 25
	SetNewestKeyframe(20, 250);

	ReceiveNack({10, 20, 25});
	ASSERT_EQ(wire->rtp_packets.size(), 2u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(RtpPacket(wire->rtp_packets[0]).Payload()), 20);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(RtpPacket(wire->rtp_packets[1]).Payload()), 25);
}

TEST_F(RtcSessionNackTest, RateLimitsRtxWhenTokenBucketExhausted)
{
	// Configure a known media rate so the 1x RTX token bucket is active (burst = kMinRtxBurstBytes = 64 KiB)
	SetMediaRateBytesPerSecond(100000.0, 0);

	// Send > 64 KiB worth of NACKs in one burst (each packet is ~78 bytes; 1000 packets > 64 KiB)
	std::vector<uint16_t> lost;
	for (uint16_t seq = 1; seq <= 1000; seq++)
	{
		LogSentVideoPacket(seq);
		lost.push_back(seq);
	}

	ReceiveNack(lost);
	EXPECT_GT(wire->rtp_packets.size(), 0u);
	EXPECT_LT(wire->rtp_packets.size(), 1000u);
}

TEST_F(RtcSessionNackTest, ReannouncesForgottenFecPaddingAfterSlowRepair)
{
	SetRedCapabilities(/*red=*/true, /*ulpfec=*/true, /*red_rtx=*/true);
	LogSentVideoPacket(100);
	LogSentFecPacket(105, 505);
	// Advance newest sent seq > 80 ahead of 105 so libwebrtc would have evicted padding for 105
	LogSentVideoPacket(250);

	ReceiveNack({100});

	// 1 repair for seq 100 + 2 empty-payload RTX padding packets for FEC seq 105
	ASSERT_EQ(wire->rtp_packets.size(), 3u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(RtpPacket(wire->rtp_packets[0]).Payload()), 100);
	for (size_t i = 1; i <= 2; i++)
	{
		RtpPacket pad(wire->rtp_packets[i]);
		EXPECT_EQ(pad.PayloadSize(), RTX_HEADER_SIZE);
		EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(pad.Payload()), 105);
	}
}

TEST_F(RtcSessionNackTest, RemapFecSnBaseValidatesEachProtectedMaskBit)
{
	// Stream seq 500..502 -> session seq 10..12
	RecordVideoSequenceMapping(kVideoTrackId, 500, 10);
	RecordVideoSequenceMapping(kVideoTrackId, 501, 11);
	RecordVideoSequenceMapping(kVideoTrackId, 502, 12);

	uint16_t mapped_base = 0;

	// Mask protects bits 0, 1, 2 (500..502): all map contiguously to 10..12
	auto valid_fec = MakeFecPacket(500, 0xE000);
	ASSERT_TRUE(RemapFecSnBase(*valid_fec, mapped_base));
	EXPECT_EQ(mapped_base, 10u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(valid_fec->Payload() + 3), 10u);

	// Empty mask must be rejected
	auto empty_mask_fec = MakeFecPacket(500, 0x0000);
	EXPECT_FALSE(RemapFecSnBase(*empty_mask_fec, mapped_base));

	// Gap in protected packets (503 mapped to 14 instead of 13): must reject
	RecordVideoSequenceMapping(kVideoTrackId, 503, 14);
	auto gap_fec = MakeFecPacket(500, 0xF000);
	EXPECT_FALSE(RemapFecSnBase(*gap_fec, mapped_base));

	// Unknown origin base: must reject
	auto unknown_fec = MakeFecPacket(510, 0x8000);
	EXPECT_FALSE(RemapFecSnBase(*unknown_fec, mapped_base));
}

// Dropping an earlier FEC parity packet shifts the parity packet's own stream-vs-session offset,
// but later parity packets protecting contiguous media must still remap and retransmit with the
// exact rewritten SN base.
TEST_F(RtcSessionNackTest, DroppedEarlierFecPacketDoesNotInvalidateLaterParityOrFecRtx)
{
	SetRedCapabilities(/*red=*/true, /*ulpfec=*/true, /*red_rtx=*/true);

	// Block 1: origin 500..502 -> session 10..12; Block 2: origin 503..505 -> session 13..15
	for (uint16_t i = 0; i < 6; i++)
	{
		RecordVideoSequenceMapping(kVideoTrackId, static_cast<uint16_t>(500 + i), static_cast<uint16_t>(10 + i));
	}

	// Simulate earlier parity packet (origin 506) being dropped (takes no session seq).
	// Later parity packet (origin 507) arrives at session seq 16 (offset -491 != media offset -490)
	// protecting Block 2 (origin 503..505, mask 0xE000).
	auto later_fec = MakeFecPacket(503, 0xE000);
	uint16_t mapped_base = 0;
	ASSERT_TRUE(RemapFecSnBase(*later_fec, mapped_base));
	EXPECT_EQ(mapped_base, 13u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(later_fec->Payload() + 3), 13u);

	// Store in history & sent log as sent at session seq 16 (origin 507, mapped SN base 13)
	LogSentFecPacket(/*sequence_number=*/16, /*origin_sequence_number=*/507, /*origin_sn_base=*/503, /*mapped_sn_base=*/mapped_base);

	ReceiveNack({16});
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	RtpPacket rtx(wire->rtp_packets[0]);
	EXPECT_EQ(rtx.PayloadType(), static_cast<uint8_t>(FixedRtcPayloadType::RED_RTX_PAYLOAD_TYPE));
	// OSN is session seq 16; SN base inside RED+FEC payload after OSN is 13 (NOT 503 + (16 - 507) = 12).
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(rtx.Payload()), 16u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(rtx.Payload() + RTX_HEADER_SIZE + 3), 13u);
}

// Monotonic 64-bit packet index prevents keyframe cutoff from breaking after >32,767 packets.
TEST_F(RtcSessionNackTest, KeyframeCutoffSurvivesMoreThan32767Packets)
{
	LogSentVideoPacket(/*sequence_number=*/100, false, 0, /*packet_index=*/100);
	SetNewestKeyframeByIndex(/*packet_index=*/100, /*age_ms=*/250);

	// 40,000 packets later (> 32,767): 16-bit signed diff (40100 - 100) wraps negative,
	// but monotonic 64-bit index 40,100 >= 100 must NOT be superseded by the old keyframe.
	const uint16_t later_seq = static_cast<uint16_t>(100 + 40000);
	LogSentVideoPacket(later_seq, false, 0, /*packet_index=*/40100);

	ReceiveNack({later_seq});
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(RtpPacket(wire->rtp_packets[0]).Payload()), later_seq);
}

// Padding replay must: (1) coalesce duplicates across multiple repairs, (2) share the single
// send-side 1x RTX budget based on measured media rate (ignoring inflated nominal bitrate), and
// (3) not schedule when the repair itself does not go out.
TEST_F(RtcSessionNackTest, PaddingReplayCoalescesAndRespectsMeasuredRateBudget)
{
	SetRedCapabilities(/*red=*/true, /*ulpfec=*/true, /*red_rtx=*/true);

	// Attach a rendition with an inflated nominal bitrate (100 Mbps) while measured rate is tiny.
	auto v = std::make_shared<MediaTrack>();
	v->SetId(kVideoTrackId);
	v->SetMediaType(cmn::MediaType::Video);
	v->SetCodecId(cmn::MediaCodecId::Vp8);
	v->SetBitrateByConfig(100000000);
	SetCurrentRendition(std::make_shared<RtcRendition>("inflated", v, nullptr));

	LogSentVideoPacket(100);
	LogSentVideoPacket(101);
	LogSentVideoPacket(102);
	LogSentFecPacket(105, 505);
	LogSentVideoPacket(250);

	// 3 repairs in one NACK must coalesce duplicate padding replays for FEC seq 105 into 2 copies (not 6).
	ReceiveNack({100, 101, 102});
	ASSERT_EQ(wire->rtp_packets.size(), 5u);
	size_t padding_count = 0;
	for (const auto &raw : wire->rtp_packets)
	{
		RtpPacket pkt(raw);
		if (pkt.PayloadSize() == RTX_HEADER_SIZE)
		{
			EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(pkt.Payload()), 105u);
			padding_count++;
		}
	}
	EXPECT_EQ(padding_count, 2u);

	// Exhaust the 1x budget using a tiny measured rate (100 B/s) despite 100 Mbps nominal bitrate.
	wire->rtp_packets.clear();
	SetMediaRateBytesPerSecond(100.0, 0);
	// Drain initial burst (~64 KiB) completely.
	SetRtxTokens(10.0);  // too small for even an empty-payload RTX padding packet
	ReceiveNack({100});
	// Neither the repair nor any padding replay may bypass the exhausted 1x RTX budget.
	EXPECT_TRUE(wire->rtp_packets.empty());
}

// RED, ULPFEC, codec RTX, RED-RTX, NACK, and TWCC capabilities are negotiated and enforced independently.
TEST_F(RtcSessionNackTest, IndependentRedUlpfecAndRedRtxCapabilities)
{
	auto make_peer_media = [](bool with_red,
							  bool with_ulpfec,
							  bool with_codec_rtx,
							  bool with_red_rtx,
							  uint8_t red_rtx_apt = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
							  bool with_codec_nack = true,
							  bool with_red_nack = false,
							  bool with_twcc_ext = false,
							  bool with_codec_twcc_fb = false,
							  bool with_red_twcc_fb = false) {
		MediaDescription desc;
		desc.SetMediaType(MediaDescription::MediaType::Video);
		if (with_twcc_ext)
		{
			desc.AddExtmap(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE);
		}
		auto video = std::make_shared<PayloadAttr>();
		video->SetRtpmap(kVideoPayloadType, "VP8", 90000);
		if (with_codec_nack)
		{
			video->EnableRtcpFb(PayloadAttr::RtcpFbType::Nack, true);
		}
		if (with_codec_twcc_fb)
		{
			video->EnableRtcpFb(PayloadAttr::RtcpFbType::TransportCc, true);
		}
		desc.AddPayload(video);
		if (with_codec_rtx)
		{
			auto rtx = std::make_shared<PayloadAttr>();
			rtx->SetRtpmap(kVideoPayloadType + 1, "rtx", 90000);
			rtx->SetFmtp(ov::String::FormatString("apt=%u", kVideoPayloadType));
			desc.AddPayload(rtx);
		}
		if (with_red)
		{
			auto red = std::make_shared<PayloadAttr>();
			red->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), "red", 90000);
			if (with_red_nack)
			{
				red->EnableRtcpFb(PayloadAttr::RtcpFbType::Nack, true);
			}
			if (with_red_twcc_fb)
			{
				red->EnableRtcpFb(PayloadAttr::RtcpFbType::TransportCc, true);
			}
			desc.AddPayload(red);
		}
		if (with_ulpfec)
		{
			auto ulpfec = std::make_shared<PayloadAttr>();
			ulpfec->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE), "ulpfec", 90000);
			desc.AddPayload(ulpfec);
		}
		if (with_red_rtx)
		{
			auto red_rtx = std::make_shared<PayloadAttr>();
			red_rtx->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::RED_RTX_PAYLOAD_TYPE), "rtx", 90000);
			red_rtx->SetFmtp(ov::String::FormatString("apt=%u", red_rtx_apt));
			desc.AddPayload(red_rtx);
		}
		return desc;
	};

	auto v = std::make_shared<MediaTrack>();
	v->SetId(kVideoTrackId);
	v->SetMediaType(cmn::MediaType::Video);
	v->SetCodecId(cmn::MediaCodecId::Vp8);
	SetCurrentRendition(std::make_shared<RtcRendition>("r1", v, nullptr));

	// Case 1: RED accepted WITHOUT ULPFEC and WITHOUT RED-RTX
	NegotiateVideoCapabilities(make_peer_media(/*red=*/true, /*ulpfec=*/false, /*codec_rtx=*/true, /*red_rtx=*/false), kVideoPayloadType);
	EXPECT_TRUE(session->IsRedEnabled());
	EXPECT_FALSE(session->IsUlpfecEnabled());
	EXPECT_FALSE(session->IsRedRtxEnabled());

	auto red_media = std::make_shared<RtpPacket>();
	red_media->SetTrackId(kVideoTrackId);
	red_media->SetVideoPacket(true);
	red_media->SetPayloadType(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE));
	size_t audio_slot = 0;
	EXPECT_TRUE(IsSelectedPacket(red_media, audio_slot));

	auto red_fec = MakeFecPacket(10, 0x8000);
	EXPECT_FALSE(IsSelectedPacket(red_fec, audio_slot));

	// RtcStream::OnRtpPacketized also routes RED media without delivering ULPFEC parity when ulpfec=false.
	stream->SetSessionDemandedTracks(session, {kVideoTrackId}, {}, /*red_enabled=*/true, /*ulpfec_enabled=*/false);
	EXPECT_TRUE(stream->OnRtpPacketized(red_fec));
	EXPECT_EQ(GetSendQueueSize(), 0u);
	EXPECT_TRUE(stream->OnRtpPacketized(red_media));
	EXPECT_EQ(GetSendQueueSize(), 1u);
	stream->ClearSessionDemandedTracks(session->GetId());

	// Case 2: RED + ULPFEC + codec RTX, but RED-RTX has mismatched apt -> no RED-RTX repairs or padding replay
	NegotiateVideoCapabilities(make_peer_media(/*red=*/true, /*ulpfec=*/true, /*codec_rtx=*/true, /*red_rtx=*/true, /*red_rtx_apt=*/kVideoPayloadType), kVideoPayloadType);
	EXPECT_TRUE(session->IsRedEnabled());
	EXPECT_TRUE(session->IsUlpfecEnabled());
	EXPECT_FALSE(session->IsRedRtxEnabled());
	EXPECT_TRUE(IsSelectedPacket(red_fec, audio_slot));

	LogSentRedMediaPacket(200, 600);
	LogSentFecPacket(205, 605);
	LogSentRedMediaPacket(350, 750);
	ReceiveNack({200, 205});
	EXPECT_TRUE(wire->rtp_packets.empty());

	// Case 3: WHEP-style raw codec + codec RTX (no RED/ULPFEC/RED-RTX) keeps raw RTX intact
	NegotiateVideoCapabilities(make_peer_media(/*red=*/false, /*ulpfec=*/false, /*codec_rtx=*/true, /*red_rtx=*/false), kVideoPayloadType);
	EXPECT_FALSE(session->IsRedEnabled());
	EXPECT_FALSE(session->IsUlpfecEnabled());
	EXPECT_FALSE(session->IsRedRtxEnabled());
	LogSentVideoPacket(400);
	ReceiveNack({400});
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	EXPECT_EQ(RtpPacket(wire->rtp_packets[0]).PayloadType(), kVideoPayloadType + 1);

	// Case 4: Matching RTX payloads WITHOUT generic nack feedback (or with only nack pli) must disable RTX/RED-RTX
	wire->rtp_packets.clear();
	auto no_nack_desc = make_peer_media(/*red=*/false, /*ulpfec=*/false, /*codec_rtx=*/true, /*red_rtx=*/false,
										static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
										/*with_codec_nack=*/false, /*with_red_nack=*/false);
	no_nack_desc.GetPayload(kVideoPayloadType)->EnableRtcpFb(PayloadAttr::RtcpFbType::NackPli, true);
	NegotiateVideoCapabilities(no_nack_desc, kVideoPayloadType);
	EXPECT_FALSE(session->IsRtxEnabled());
	EXPECT_FALSE(session->IsRedRtxEnabled());
	ReceiveNack({400, 999});
	EXPECT_TRUE(wire->rtp_packets.empty());
	EXPECT_EQ(session->GetSessionWebRtcResilienceSnapshot()->rtx_dropped_miss, 0u);

	// Case 5: RED-RTX enabled when generic nack is on RED PT (even without nack on codec PT),
	//         and disabled when generic nack is absent from both RED PT and codec PT.
	NegotiateVideoCapabilities(
		make_peer_media(/*red=*/true, /*ulpfec=*/true, /*codec_rtx=*/true, /*red_rtx=*/true,
						static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						/*with_codec_nack=*/false, /*with_red_nack=*/true),
		kVideoPayloadType);
	EXPECT_FALSE(session->IsRtxEnabled());
	EXPECT_TRUE(session->IsRedRtxEnabled());

	NegotiateVideoCapabilities(
		make_peer_media(/*red=*/true, /*ulpfec=*/true, /*codec_rtx=*/true, /*red_rtx=*/true,
						static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						/*with_codec_nack=*/false, /*with_red_nack=*/false),
		kVideoPayloadType);
	EXPECT_FALSE(session->IsRtxEnabled());
	EXPECT_FALSE(session->IsRedRtxEnabled());

	// Case 6: TWCC requires BOTH transport-wide-cc extmap AND a=rtcp-fb:<pt> transport-cc (codec PT or RED PT)
	NegotiateVideoCapabilities(
		make_peer_media(false, false, false, false, static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						false, false, /*with_twcc_ext=*/true, /*with_codec_twcc_fb=*/false, /*with_red_twcc_fb=*/false),
		kVideoPayloadType);
	EXPECT_FALSE(session->IsVideoTransportCcEnabled());

	NegotiateVideoCapabilities(
		make_peer_media(false, false, false, false, static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						false, false, /*with_twcc_ext=*/false, /*with_codec_twcc_fb=*/true, /*with_red_twcc_fb=*/false),
		kVideoPayloadType);
	EXPECT_FALSE(session->IsVideoTransportCcEnabled());

	NegotiateVideoCapabilities(
		make_peer_media(false, false, false, false, static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						false, false, /*with_twcc_ext=*/true, /*with_codec_twcc_fb=*/true, /*with_red_twcc_fb=*/false),
		kVideoPayloadType);
	EXPECT_TRUE(session->IsVideoTransportCcEnabled());

	NegotiateVideoCapabilities(
		make_peer_media(true, true, false, false, static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
						false, false, /*with_twcc_ext=*/true, /*with_codec_twcc_fb=*/false, /*with_red_twcc_fb=*/true),
		kVideoPayloadType);
	EXPECT_TRUE(session->IsVideoTransportCcEnabled());
}

// Concurrent ProcessNACK calls (as when StreamWorkerCount=0) safely enqueue without racing on RTX token bucket.
TEST_F(RtcSessionNackTest, ConcurrentNacksShareRtxTokenBucketSafely)
{
	SetMediaRateBytesPerSecond(50000.0, 0);
	for (uint16_t seq = 1; seq <= 200; seq++)
	{
		LogSentVideoPacket(seq);
	}

	std::vector<std::thread> threads;
	for (int t = 0; t < 4; t++)
	{
		threads.emplace_back([&, t]() {
			for (int round = 0; round < 10; round++)
			{
				auto nack = std::make_shared<NACK>();
				nack->SetMediaSsrc(kVideoSsrc);
				for (uint16_t s = static_cast<uint16_t>(t * 50 + 1); s <= static_cast<uint16_t>((t + 1) * 50); s++)
				{
					nack->AddLostId(s);
				}
				ProcessNackOnly(nack);
			}
		});
	}
	for (auto &th : threads)
	{
		th.join();
	}

	DrainRtxQueue();
	EXPECT_GT(wire->rtp_packets.size(), 0u);
	EXPECT_LT(wire->rtp_packets.size(), 2000u);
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
	uint64_t GetSendQueueDrops() const { return session->_resilience_counters.GetSendQueueDroppedPackets(); }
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

	bool HasSentKeyframe() const
	{
		std::shared_lock<std::shared_mutex> lock(session->_rtp_record_map_lock);
		return session->_has_sent_keyframe;
	}

	uint64_t NewestKeyframePacketIndex() const
	{
		std::shared_lock<std::shared_mutex> lock(session->_rtp_record_map_lock);
		return session->_newest_keyframe_packet_index;
	}

	void SetClockForTesting(std::function<std::chrono::steady_clock::time_point()> clock)
	{
		session->_clock_for_testing = std::move(clock);
	}

	void SetPaceSleepForTesting(std::function<void(std::chrono::steady_clock::duration)> sleep_fn)
	{
		session->_pace_sleep_for_testing = std::move(sleep_fn);
	}

	void EnableSendPacing(bool enabled) { session->_send_pacing_enabled = enabled; }
	void EnableVideoShedding(bool enabled) { session->_video_shedding_enabled = enabled; }
	void SetAutoAbr(bool enabled) { session->_auto_abr.store(enabled, std::memory_order_release); }
	void SetBurstAndMediaRate(uint64_t burst_bytes, double media_bytes_per_sec)
	{
		session->_rtx_burst_bytes.store(burst_bytes, std::memory_order_relaxed);
		session->_media_bytes_per_second.store(media_bytes_per_sec, std::memory_order_relaxed);
		session->_unshed_media_bytes_per_second = media_bytes_per_sec;
	}
	bool PaceSend(size_t bytes) { return session->PaceSend(bytes, false) == RtcSession::PaceResult::Proceed; }
	void AttachBandwidthEstimator(std::shared_ptr<RtcBandwidthEstimator> bwe)
	{
		session->_bandwidth_estimator = std::move(bwe);
	}
	void EnableAdaptivePlayoutDelay(int min_ms, int max_ms)
	{
		const auto norm					   = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(min_ms, max_ms);
		session->_playout_delay_negotiated = true;
		session->_config_playout_min_ms	   = norm.min_ms;
		session->_config_playout_max_ms	   = norm.max_ms;
		session->_playout_min_ms.store(norm.min_ms, std::memory_order_relaxed);
		session->_playout_max_ms.store(norm.max_ms, std::memory_order_relaxed);
	}
	void SetRedUlpfec(bool red, bool ulpfec)
	{
		session->_red_enabled	 = red;
		session->_ulpfec_enabled = ulpfec;
	}
	void SetRtxEnabled(bool enabled) { session->_rtx_enabled = enabled; }
	void RecordRtcpRttMs(int64_t rtt_ms) { session->RecordRtcpRttMs(rtt_ms); }
	void TriggerAdaptivePlayoutNack() { session->UpdateAdaptivePlayoutDelay(); }
	bool SetPlayoutDelayDirect(const std::shared_ptr<RtpPacket> &pkt, int min_ms, int max_ms)
	{
		return session->SetPlayoutDelay(pkt, min_ms, max_ms);
	}
	void StartSendThread() { session->StartSendThread(); }
	void EnqueueRtxPacket(std::shared_ptr<RtpPacket> pkt, uint16_t orig_seq)
	{
		session->EnqueueRtx(RtcSession::PendingRtx{std::move(pkt), 0, orig_seq, false});
	}
	void SendRtxNow(std::shared_ptr<RtpPacket> pkt, uint16_t orig_seq)
	{
		session->SendRtx(RtcSession::PendingRtx{std::move(pkt), 0, orig_seq, false});
	}
	size_t AdaptiveNackRingCount() const { return session->_nack_second_ring_count; }
	int CurrentPlayoutMinMs() const { return session->_playout_min_ms.load(std::memory_order_relaxed); }
	int CurrentPlayoutMaxMs() const { return session->_playout_max_ms.load(std::memory_order_relaxed); }
	uint16_t VideoRtpSeqNo() const { return session->_video_rtp_sequence_number; }
	bool IsShedding() const { return session->_shedding; }
	bool IsAutoAbrEnabled() const { return session->_auto_abr.load(std::memory_order_acquire); }

	std::shared_ptr<RtcSession> SetupWhepSessionForTest(const std::shared_ptr<const SessionDescription> &local_sdp,
														const std::shared_ptr<const SessionDescription> &peer_sdp,
														const std::shared_ptr<const RtcRtpRewriteRule> &rewrite_rule,
														const ov::String &initial_rendition,
														const std::shared_ptr<RtcPlaylist> &playlist,
														const std::shared_ptr<RecordingNode> &wire)
	{
		auto whep_session = std::make_shared<RtcSession>(
			info::Session(*stream, local_sdp->GetSessionId()), nullptr, nullptr, stream, "master",
			local_sdp, peer_sdp, nullptr, 0, nullptr,
			initial_rendition, rewrite_rule);
		whep_session->SetWhepSessionId("whep-test-id");

		auto peer_video = peer_sdp->GetMediaList()[0];
		whep_session->_video_payload_type = peer_video->GetFirstPayload()->GetId();
		whep_session->_video_ssrc		  = local_sdp->GetMediaList()[0]->GetSsrc().value_or(1111);
		whep_session->NegotiateVideoCapabilities(*peer_video);

		whep_session->_playlist = playlist;
		whep_session->_auto_abr.store(playlist->IsWebRtcAutoAbr(), std::memory_order_release);
		whep_session->_current_rendition = playlist->GetFirstRendition();
		if (whep_session->_initial_rendition.IsEmpty() == false)
		{
			if (auto req = playlist->GetRendition(whep_session->_initial_rendition); req != nullptr)
			{
				whep_session->_current_rendition = req;
				whep_session->_auto_abr.store(false, std::memory_order_release);
			}
		}
		whep_session->PublishTrackDemand();

		whep_session->_rtp_rtcp = std::make_shared<RtpRtcp>(nullptr);
		EXPECT_TRUE(whep_session->_rtp_rtcp->AddRtpSender(whep_session->_video_payload_type, whep_session->_video_ssrc, 90000, "scname"));
		whep_session->_rtp_rtcp->RegisterNextNode(wire);
		EXPECT_TRUE(whep_session->_rtp_rtcp->Start());
		EXPECT_TRUE(whep_session->pub::Session::Start());
		return whep_session;
	}

	static bool SessionAutoAbr(const std::shared_ptr<RtcSession> &s)
	{
		return s->_auto_abr.load(std::memory_order_acquire);
	}

	static std::shared_ptr<const RtcRendition> SessionCurrentRendition(const std::shared_ptr<RtcSession> &s)
	{
		return s->GetCurrentRendition();
	}

	static void SessionProcessOutgoingRtp(const std::shared_ptr<RtcSession> &s, const std::shared_ptr<RtpPacket> &pkt)
	{
		s->ProcessOutgoingRtp(pkt);
	}
	void SetupRecordingSession(const std::shared_ptr<RtcPlaylist> &playlist,
							   const std::shared_ptr<const RtcRendition> &rendition,
							   const std::shared_ptr<RecordingNode> &wire,
							   bool with_audio_slot = false)
	{
		session->_video_payload_type = kVideoPayloadType;
		session->_video_ssrc		 = 1000;
		session->_playlist			 = playlist;
		session->_current_rendition	 = rendition;
		session->_rtp_rtcp			 = std::make_shared<RtpRtcp>(nullptr);
		ASSERT_TRUE(session->_rtp_rtcp->AddRtpSender(kVideoPayloadType, 1000, 90000, "test"));
		if (with_audio_slot)
		{
			AddAudioSlot(2000, kAudioPayloadType);
		}
		session->_rtp_rtcp->RegisterNextNode(wire);
		ASSERT_TRUE(session->_rtp_rtcp->Start());
		ASSERT_TRUE(session->pub::Session::Start());
	}

	void AddAudioSlot(uint32_t ssrc, uint8_t payload_type)
	{
		session->_audio_payload_type = payload_type;
		RtcSession::AudioSlot slot;
		slot.mid		  = "audio0";
		slot.ssrc		  = ssrc;
		slot.payload_type = payload_type;
		slot.active		  = true;
		session->_audio_slots.push_back(slot);
		ASSERT_TRUE(session->_rtp_rtcp->AddRtpSender(payload_type, ssrc, 48000, "test"));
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

// Keyframe cutoff must only arm once the entire keyframe finishes sending successfully.
TEST_F(RtcSessionTest, KeyframeCutoffArmsOnlyAfterCompleteSuccessfulSend)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1000000);
	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);

	auto wire = std::make_shared<FailingSrtpNode>();
	SetupSendBytesTestSession(r1, wire);

	auto make_kf_part = [](uint16_t seq, uint32_t ts, bool first, bool last) {
		auto pkt = std::make_shared<RtpPacket>();
		pkt->SetTrackId(1);
		pkt->SetVideoPacket(true);
		pkt->SetPayloadType(kVideoPayloadType);
		pkt->SetSequenceNumber(seq);
		pkt->SetTimestamp(ts);
		pkt->SetKeyframe(true);
		pkt->SetFirstPacketOfFrame(first);
		pkt->SetLastPacketOfFrame(last);
		pkt->SetMarker(last);
		return pkt;
	};

	// Keyframe 1: first packet fails, last succeeds -> cutoff must NOT arm.
	wire->allow_send = false;
	ProcessOutgoingRtp(make_kf_part(1, 1000, true, false));
	wire->allow_send = true;
	ProcessOutgoingRtp(make_kf_part(2, 1000, false, true));
	EXPECT_FALSE(HasSentKeyframe());

	// Keyframe 2: first packet succeeds, last fails -> cutoff must NOT arm.
	wire->allow_send = true;
	ProcessOutgoingRtp(make_kf_part(3, 2000, true, false));
	EXPECT_FALSE(HasSentKeyframe());
	wire->allow_send = false;
	ProcessOutgoingRtp(make_kf_part(4, 2000, false, true));
	EXPECT_FALSE(HasSentKeyframe());

	// Keyframe 3: both packets succeed -> cutoff arms only on the last packet.
	wire->allow_send = true;
	ProcessOutgoingRtp(make_kf_part(5, 3000, true, false));
	EXPECT_FALSE(HasSentKeyframe());
	ProcessOutgoingRtp(make_kf_part(6, 3000, false, true));
	EXPECT_TRUE(HasSentKeyframe());
	EXPECT_EQ(NewestKeyframePacketIndex(), 5u);
}

// <SendPacing>: off by default; when enabled, allows one keyframe burst (at least 64 KB)
// immediately, then paces excess traffic at 2.5x max(media_rate, rendition_bitrate).
TEST_F(RtcSessionTest, SendPacingAllowsKeyframeBurstThenPacesAt2_5xRate)
{
	int64_t now_us = 1000000;
	std::vector<int64_t> sleeps_us;
	SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::microseconds(now_us));
	});
	SetPaceSleepForTesting([&](std::chrono::steady_clock::duration d) {
		const auto us = std::chrono::duration_cast<std::chrono::microseconds>(d).count();
		sleeps_us.push_back(us);
		now_us += us;
	});

	// 1 MB/s media rate, 64 KB burst -> pacing rate = 2.5 MB/s (2,500,000 B/s).
	SetBurstAndMediaRate(64 * 1024, 1000000.0);

	// Off by default: never paces.
	for (int i = 0; i < 100; ++i)
	{
		EXPECT_TRUE(PaceSend(1200));
	}
	EXPECT_TRUE(sleeps_us.empty());

	// Enable pacing: initial 64 KB burst goes out immediately without sleeping.
	EnableSendPacing(true);
	size_t sent_in_burst = 0;
	while (sent_in_burst <= 64 * 1024)
	{
		EXPECT_TRUE(PaceSend(1200));
		sent_in_burst += 1200;
	}
	EXPECT_TRUE(sleeps_us.empty());

	// Next packets exceed the burst -> must sleep at 2.5 MB/s (1200 B / 2.5 MB/s = 480 us per packet).
	for (int i = 0; i < 10; ++i)
	{
		EXPECT_TRUE(PaceSend(1200));
	}
	EXPECT_EQ(sleeps_us.size(), 10u);
	// After the first overdraw remainder, steady-state sleep per 1200-byte packet is ~480 us.
	EXPECT_NEAR(static_cast<double>(sleeps_us.back()), 480.0, 20.0);
}

// <SendPacing>: uses rendition bitrate as a floor so an up-switch is not throttled at the old rung's rate.
TEST_F(RtcSessionTest, SendPacingHonorsRenditionBitrateFloor)
{
	auto v_high = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 8000000);  // 8 Mbps = 1 MB/s
	auto r_high = std::make_shared<RtcRendition>("high", v_high, nullptr);
	auto pl		= std::make_shared<RtcPlaylist>("test", "test", cmn::MediaCodecId::Vp8, cmn::MediaCodecId::None);
	pl->AddRendition(r_high);
	SetupVideoPlaylistSession(pl, r_high);

	int64_t now_us = 1000000;
	std::vector<int64_t> sleeps_us;
	SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::microseconds(now_us));
	});
	SetPaceSleepForTesting([&](std::chrono::steady_clock::duration d) {
		const auto us = std::chrono::duration_cast<std::chrono::microseconds>(d).count();
		sleeps_us.push_back(us);
		now_us += us;
	});

	// Measured rate is still from an old 2 Mbps rung (250 KB/s), but rendition is 8 Mbps (1 MB/s).
	// Pacing rate must be 2.5 * 1 MB/s = 2.5 MB/s (480 us / 1200 B), NOT 2.5 * 250 KB/s (1920 us / 1200 B).
	SetBurstAndMediaRate(64 * 1024, 250000.0);
	EnableSendPacing(true);
	for (int i = 0; i < 65; ++i)
	{
		EXPECT_TRUE(PaceSend(1200));
	}
	ASSERT_FALSE(sleeps_us.empty());
	EXPECT_NEAR(static_cast<double>(sleeps_us.back()), 480.0, 20.0);
}

// <VideoShedding>: pinned session on a congested narrow link sheds delta video without advancing
// video sequence numbers, keeps audio alive, and resumes cleanly at the next keyframe.
TEST_F(RtcSessionTest, VideoSheddingSkipsDeltaFramesWithoutNumberingAndKeepsAudioAlive)
{
	auto v_low	= MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 4000000);
	auto a_opus = MakeTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 64000);
	auto r_low	= std::make_shared<RtcRendition>("low", v_low, a_opus);
	auto pl		= std::make_shared<RtcPlaylist>("test", "test", cmn::MediaCodecId::Vp8, cmn::MediaCodecId::Opus);
	pl->AddRendition(r_low);

	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(pl, r_low, wire, true);

	int64_t now_ms = 100000;
	SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});

	auto bwe = RtcBandwidthEstimator::Create(session);
	bwe->SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});
	AttachBandwidthEstimator(bwe);
	EnableVideoShedding(true);
	SetAutoAbr(false);	// pinned viewer
	SetBurstAndMediaRate(64 * 1024, 500000.0);

	// Send an initial keyframe so HasSentKeyframe() is armed.
	auto kf0 = MakeVideoRtp(1, kVideoPayloadType, 10, true);
	kf0->SetTimestamp(9000);
	ProcessOutgoingRtp(kf0);
	ASSERT_TRUE(HasSentKeyframe());
	const uint16_t seq_after_kf0 = VideoRtpSeqNo();
	EXPECT_EQ(seq_after_kf0, 1u);

	// Feed TWCC showing queue growing past 200 ms (> 0.1 growth) and link capacity ~1.6 Mbps < 4 Mbps.
	uint16_t wide_seq = 1;
	uint8_t fb_seq	  = 0;
	for (int f = 0; f < 14; ++f)
	{
		const uint16_t base = wide_seq;
		for (int p = 0; p < 5; ++p)
		{
			auto pkt = std::make_shared<RtpPacket>();
			pkt->SetTrackId(1);
			pkt->SetVideoPacket(true);
			pkt->SetPayloadType(kVideoPayloadType);
			pkt->SetTimestamp(static_cast<uint32_t>(18000 + f * 3000));
			std::vector<uint8_t> buf(1000, 0x55);
			pkt->SetPayload(buf.data(), buf.size());
			bwe->OnRtpSent(wide_seq++, pkt, false);
		}
		// Queue grows +25 ms per 50 ms frame (growth = 0.5, total queue = 325 ms > 200 ms),
		// spread = 20 ms over 4048 bytes -> ~1.6 Mbps < 4 Mbps.
		const int64_t arrival_ms = 64000 + f * 75;
		const int32_t ref_24	 = static_cast<int32_t>(arrival_ms / 64);
		int64_t prev_ticks		 = static_cast<int64_t>(ref_24) * 64 * 4;
		auto writer				 = std::make_shared<TransportCc>();
		writer->SetSenderSsrc(1);
		writer->SetMediaSsrc(1000);
		writer->SetBaseSequenceNumber(base);
		writer->SetReferenceTime(ref_24);
		writer->SetFeedbackPacketCount(fb_seq++);
		for (int p = 0; p < 5; ++p)
		{
			const int64_t target_ticks = (arrival_ms + p * 5) * 4;
			const int32_t delta		   = static_cast<int32_t>(target_ticks - prev_ticks);
			prev_ticks				   = target_ticks;
			const uint8_t dsize		   = (delta >= 0 && delta <= 255) ? 1 : 2;
			ASSERT_TRUE(writer->AddPacketFeedbackInfo(std::make_shared<TransportCc::PacketFeedbackInfo>(
				static_cast<uint16_t>(base + p), true, dsize, delta)));
		}
		RtcpPacket built;
		ASSERT_TRUE(built.Build(writer));
		auto raw = built.GetData();
		ASSERT_NE(raw, nullptr);
		RtcpPacket rtcp;
		size_t block_size = 0;
		ASSERT_TRUE(rtcp.Parse(raw->GetDataAs<uint8_t>(), raw->GetLength(), block_size));
		auto parsed = std::make_shared<TransportCc>();
		ASSERT_TRUE(parsed->Parse(rtcp));
		bwe->OnTransportCc(parsed);
		now_ms += 50;
	}

	ASSERT_GT(bwe->GetQueueDelayMs(), 200);
	ASSERT_GT(bwe->GetQueueGrowth(), 0.1);
	ASSERT_LT(bwe->GetLinkCapacityBps(), 4000000.0);

	// Next delta video frame must be shed and MUST NOT advance _video_rtp_sequence_number.
	const size_t packets_before_shed = wire->rtp_packets.size();
	auto delta1 = MakeVideoRtp(1, kVideoPayloadType, 11, false);
	delta1->SetTimestamp(12000);
	ProcessOutgoingRtp(delta1);
	EXPECT_TRUE(IsShedding());
	EXPECT_EQ(VideoRtpSeqNo(), seq_after_kf0);
	EXPECT_EQ(wire->rtp_packets.size(), packets_before_shed);

	// Audio packets continue flowing while video is shedding!
	auto audio1 = MakeAudioRtp(2, kAudioPayloadType, 1);
	audio1->SetTimestamp(4800);
	ProcessOutgoingRtp(audio1);
	EXPECT_EQ(wire->rtp_packets.size(), packets_before_shed + 1);
	EXPECT_EQ(VideoRtpSeqNo(), seq_after_kf0);

	// Next keyframe resumes video seamlessly with the very next video sequence number (no gap!).
	auto kf1 = MakeVideoRtp(1, kVideoPayloadType, 12, true);
	kf1->SetTimestamp(15000);
	ProcessOutgoingRtp(kf1);
	EXPECT_FALSE(IsShedding());
	EXPECT_EQ(VideoRtpSeqNo(), static_cast<uint16_t>(seq_after_kf0 + 1));
	EXPECT_EQ(wire->rtp_packets.size(), packets_before_shed + 2);

	// A delta frame immediately after resume must NOT re-shed on stale pre-resume feedback.
	auto delta2 = MakeVideoRtp(1, kVideoPayloadType, 13, false);
	delta2->SetTimestamp(18000);
	ProcessOutgoingRtp(delta2);
	EXPECT_FALSE(IsShedding());
	EXPECT_EQ(VideoRtpSeqNo(), static_cast<uint16_t>(seq_after_kf0 + 2));
}

// <PlayoutDelay><Adaptive>: raises min to base_rtt + 80 ms on sustained NACKs across 5 distinct
// seconds when base RTT > 100 ms, rewrites the RTP playout-delay extension, and decays slowly after 60 s quiet.
TEST_F(RtcSessionTest, AdaptivePlayoutDelayRaisesOnSustainedLossAndDecaysAfterQuiet)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 2000000);
	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);

	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);

	int64_t now_ms = 100000;
	SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});

	auto bwe = RtcBandwidthEstimator::Create(session);
	bwe->SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});
	AttachBandwidthEstimator(bwe);
	EnableAdaptivePlayoutDelay(50, 200);

	// Seed base RTT = 300 ms via a sent packet + TWCC 300 ms later.
	{
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, 1, true);
		bwe->OnRtpSent(1, pkt, false);
		now_ms += 300;
		auto writer = std::make_shared<TransportCc>();
		writer->SetSenderSsrc(1);
		writer->SetMediaSsrc(1000);
		writer->SetBaseSequenceNumber(1);
		writer->SetReferenceTime(1000);
		writer->SetFeedbackPacketCount(0);
		ASSERT_TRUE(writer->AddPacketFeedbackInfo(std::make_shared<TransportCc::PacketFeedbackInfo>(1, true, 1, 0)));
		RtcpPacket built;
		ASSERT_TRUE(built.Build(writer));
		auto raw = built.GetData();
		ASSERT_NE(raw, nullptr);
		RtcpPacket rtcp;
		size_t block_size = 0;
		ASSERT_TRUE(rtcp.Parse(raw->GetDataAs<uint8_t>(), raw->GetLength(), block_size));
		auto parsed = std::make_shared<TransportCc>();
		ASSERT_TRUE(parsed->Parse(rtcp));
		bwe->OnTransportCc(parsed);
	}
	ASSERT_EQ(bwe->GetBaseRttMs(), 300);

	// A burst of many NACKs within a single second (1-second outage) must NOT raise delay.
	for (int i = 0; i < 20; ++i)
	{
		TriggerAdaptivePlayoutNack();
		now_ms += 10;
	}
	EXPECT_EQ(CurrentPlayoutMinMs(), 50);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 200);

	// NACKs across 4 more distinct seconds (total 5 distinct seconds within 10 s) -> raises to 300 + 80 = 380 ms, max = 580 ms.
	for (int s = 0; s < 4; ++s)
	{
		now_ms += 1000;
		TriggerAdaptivePlayoutNack();
	}
	EXPECT_EQ(CurrentPlayoutMinMs(), 380);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 580);

	// Helper to build a video packet with a playout-delay RTP header extension.
	auto make_playout_pkt = [](uint16_t seq, uint32_t ts) {
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, seq, true);
		pkt->SetTimestamp(ts);
		RtpHeaderExtensions exts;
		auto pd = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
		pd->SetDelayMilliseconds(50, 200);
		exts.AddExtention(pd);
		pkt->SetExtensions(exts);
		return pkt;
	};

	auto decode_playout_ms = [](const std::shared_ptr<ov::Data> &wire_pkt) -> std::pair<int, int> {
		if (wire_pkt == nullptr || wire_pkt->GetLength() < 16)
		{
			return {-1, -1};
		}
		const uint8_t *buf = wire_pkt->GetDataAs<uint8_t>();
		if ((buf[0] & 0x10) == 0)
		{
			return {-1, -1};
		}
		size_t offset = 12 + (buf[0] & 0x0F) * 4;
		if (offset + 4 > wire_pkt->GetLength())
		{
			return {-1, -1};
		}
		const uint16_t profile = ByteReader<uint16_t>::ReadBigEndian(buf + offset);
		const size_t ext_bytes = static_cast<size_t>(ByteReader<uint16_t>::ReadBigEndian(buf + offset + 2)) * 4;
		offset += 4;
		const size_t end = std::min(wire_pkt->GetLength(), offset + ext_bytes);
		if (profile == 0xBEDE)
		{
			while (offset < end)
			{
				const uint8_t hdr = buf[offset];
				if (hdr == 0)
				{
					offset++;
					continue;
				}
				const uint8_t id = hdr >> 4;
				const size_t len = static_cast<size_t>(hdr & 0x0F) + 1;
				if (id == 15 || offset + 1 + len > end)
				{
					break;
				}
				if (id == RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID && len == 3)
				{
					const uint32_t val24 = ByteReader<uint24_t>::ReadBigEndian(buf + offset + 1);
					const int min_ms	 = static_cast<int>((val24 >> 12) & 0xFFF) * 10;
					const int max_ms	 = static_cast<int>(val24 & 0xFFF) * 10;
					return {min_ms, max_ms};
				}
				offset += 1 + len;
			}
		}
		else if ((profile & 0xFFF0) == 0x1000)
		{
			while (offset < end)
			{
				const uint8_t id = buf[offset];
				if (id == 0)
				{
					offset++;
					continue;
				}
				if (offset + 2 > end)
				{
					break;
				}
				const size_t len = buf[offset + 1];
				if (offset + 2 + len > end)
				{
					break;
				}
				if (id == RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID && len == 3)
				{
					const uint32_t val24 = ByteReader<uint24_t>::ReadBigEndian(buf + offset + 2);
					const int min_ms	 = static_cast<int>((val24 >> 12) & 0xFFF) * 10;
					const int max_ms	 = static_cast<int>(val24 & 0xFFF) * 10;
					return {min_ms, max_ms};
				}
				offset += 2 + len;
			}
		}
		return {-1, -1};
	};

	// Outgoing video packet must carry the raised 380:580 ms playout delay on the wire.
	ProcessOutgoingRtp(make_playout_pkt(10, 9000));
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	auto [wire_min, wire_max] = decode_playout_ms(wire->rtp_packets.back());
	EXPECT_EQ(wire_min, 380);
	EXPECT_EQ(wire_max, 580);

	// Still quiet for 59 s -> must NOT decay yet.
	now_ms += 59000;
	ProcessOutgoingRtp(make_playout_pkt(11, 12000));
	EXPECT_EQ(CurrentPlayoutMinMs(), 380);

	// Past 60 s quiet -> decays by 10 ms every 500 ms back to configured 50:200 ms.
	now_ms += 2000;
	ProcessOutgoingRtp(make_playout_pkt(12, 15000));
	EXPECT_EQ(CurrentPlayoutMinMs(), 370);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 570);

	for (int step = 0; step < 32; ++step)
	{
		now_ms += 500;
		ProcessOutgoingRtp(make_playout_pkt(static_cast<uint16_t>(13 + step), static_cast<uint32_t>(18000 + step * 3000)));
	}
	EXPECT_EQ(CurrentPlayoutMinMs(), 50);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 200);
	auto [final_min, final_max] = decode_playout_ms(wire->rtp_packets.back());
	EXPECT_EQ(final_min, 50);
	EXPECT_EQ(final_max, 200);
}

// Finding 5: Shedding must ignore stale snapshots (> 2 s old), require fresh evidence after a
// rendition switch, and stay suppressed while an ABR down-switch is pending.
TEST_F(RtcSessionTest, VideoSheddingRejectsStaleSnapshotAndSuppressesDuringPendingDownSwitch)
{
	auto v_high = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 4000000);
	auto v_low	= MakeTrack(2, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1000000);
	auto r_high = std::make_shared<RtcRendition>("high", v_high, nullptr);
	auto r_low	= std::make_shared<RtcRendition>("low", v_low, nullptr);
	auto pl		= std::make_shared<RtcPlaylist>("test", "test", cmn::MediaCodecId::Vp8, cmn::MediaCodecId::None);
	pl->AddRendition(r_high);
	pl->AddRendition(r_low);

	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(pl, r_high, wire, false);

	int64_t now_ms = 100000;
	SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms)); });

	auto bwe = RtcBandwidthEstimator::Create(session);
	bwe->SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms)); });
	AttachBandwidthEstimator(bwe);
	EnableVideoShedding(true);
	SetAutoAbr(true);
	SetBurstAndMediaRate(64 * 1024, 500000.0);

	// Send initial keyframe on r_high.
	auto kf0 = MakeVideoRtp(1, kVideoPayloadType, 10, true);
	kf0->SetTimestamp(9000);
	ProcessOutgoingRtp(kf0);
	ASSERT_TRUE(HasSentKeyframe());

	// Feed congested TWCC on track 1 (queue > 200 ms, growth > 0.1, capacity ~1.6 Mbps < 4 Mbps).
	uint16_t wide_seq = 1;
	uint8_t fb_seq	  = 0;
	auto feed_congested = [&](uint32_t track_id, int count, uint32_t ts_base) {
		for (int f = 0; f < count; ++f)
		{
			const uint16_t base = wide_seq;
			for (int p = 0; p < 5; ++p)
			{
				auto pkt = std::make_shared<RtpPacket>();
				pkt->SetTrackId(track_id);
				pkt->SetVideoPacket(true);
				pkt->SetPayloadType(kVideoPayloadType);
				pkt->SetTimestamp(static_cast<uint32_t>(ts_base + f * 3000));
				std::vector<uint8_t> buf(1000, 0x55);
				pkt->SetPayload(buf.data(), buf.size());
				bwe->OnRtpSent(wide_seq++, pkt, false);
			}
			const int64_t arrival_ms = 64000 + f * 75;
			const int32_t ref_24	 = static_cast<int32_t>(arrival_ms / 64);
			int64_t prev_ticks		 = static_cast<int64_t>(ref_24) * 64 * 4;
			auto writer				 = std::make_shared<TransportCc>();
			writer->SetSenderSsrc(1);
			writer->SetMediaSsrc(1000);
			writer->SetBaseSequenceNumber(base);
			writer->SetReferenceTime(ref_24);
			writer->SetFeedbackPacketCount(fb_seq++);
			for (int p = 0; p < 5; ++p)
			{
				const int64_t target_ticks = (arrival_ms + p * 5) * 4;
				const int32_t delta		   = static_cast<int32_t>(target_ticks - prev_ticks);
				prev_ticks				   = target_ticks;
				const uint8_t dsize		   = (delta >= 0 && delta <= 255) ? 1 : 2;
				ASSERT_TRUE(writer->AddPacketFeedbackInfo(std::make_shared<TransportCc::PacketFeedbackInfo>(
					static_cast<uint16_t>(base + p), true, dsize, delta)));
			}
			RtcpPacket built;
			ASSERT_TRUE(built.Build(writer));
			auto raw = built.GetData();
			ASSERT_NE(raw, nullptr);
			RtcpPacket rtcp;
			size_t block_size = 0;
			ASSERT_TRUE(rtcp.Parse(raw->GetDataAs<uint8_t>(), raw->GetLength(), block_size));
			auto parsed = std::make_shared<TransportCc>();
			ASSERT_TRUE(parsed->Parse(rtcp));
			bwe->OnTransportCc(parsed);
			now_ms += 50;
		}
	};

	feed_congested(1, 14, 18000);
	ASSERT_GT(bwe->GetQueueDelayMs(), 200);

	// 1) ABR down-switch is pending (r_high -> r_low): MUST suppress shedding even while waiting for keyframe!
	if (NextRendition() == nullptr)
	{
		ASSERT_TRUE(session->RequestChangeRendition(RtcSession::SwitchOver::LOWER));
	}
	ASSERT_EQ(NextRendition(), r_low);
	auto delta_while_pending = MakeVideoRtp(1, kVideoPayloadType, 11, false);
	delta_while_pending->SetTimestamp(12000);
	ProcessOutgoingRtp(delta_while_pending);
	EXPECT_FALSE(IsShedding());

	// 2) Commit the switch to r_low: pre-switch congestion snapshot from track 1 must NOT trigger shedding!
	auto kf_low = MakeVideoRtp(2, kVideoPayloadType, 12, true);
	kf_low->SetTimestamp(15000);
	ProcessOutgoingRtp(kf_low);
	ASSERT_EQ(CurrentRendition(), r_low);
	auto delta_post_switch = MakeVideoRtp(2, kVideoPayloadType, 13, false);
	delta_post_switch->SetTimestamp(18000);
	ProcessOutgoingRtp(delta_post_switch);
	EXPECT_FALSE(IsShedding());

	// 3) Feed congested TWCC on r_low (lowest rung, no lower rendition), then let snapshot go stale (> 2 s):
	//    stale snapshot must NOT trigger shedding!
	feed_congested(2, 14, 90000);
	ASSERT_GT(bwe->GetQueueDelayMs(), 200);
	now_ms += 2500;	 // > kShedSnapshotMaxAgeMs (2000 ms)
	auto delta_stale = MakeVideoRtp(2, kVideoPayloadType, 14, false);
	delta_stale->SetTimestamp(21000);
	ProcessOutgoingRtp(delta_stale);
	EXPECT_FALSE(IsShedding());
}

// Finding 6 & 8: Adaptive playout delay prefers RTCP RR RTT over TWCC base RTT, expires stale RTT
// after 30 s, and uses a bounded distinct-second ring (at most 16 buckets).
TEST_F(RtcSessionTest, AdaptivePlayoutDelayPrefersRtcpRrRttAndExpiresAfter30Seconds)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 2000000);
	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);

	int64_t now_ms = 100000;
	SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms)); });

	auto bwe = RtcBandwidthEstimator::Create(session);
	bwe->SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms)); });
	AttachBandwidthEstimator(bwe);
	EnableAdaptivePlayoutDelay(50, 200);

	// Seed TWCC base RTT = 300 ms AND RTCP RR RTT = 150 ms.
	{
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, 1, true);
		bwe->OnRtpSent(1, pkt, false);
		now_ms += 300;
		auto writer = std::make_shared<TransportCc>();
		writer->SetSenderSsrc(1);
		writer->SetMediaSsrc(1000);
		writer->SetBaseSequenceNumber(1);
		writer->SetReferenceTime(1000);
		writer->SetFeedbackPacketCount(0);
		ASSERT_TRUE(writer->AddPacketFeedbackInfo(std::make_shared<TransportCc::PacketFeedbackInfo>(1, true, 1, 0)));
		RtcpPacket built;
		ASSERT_TRUE(built.Build(writer));
		RtcpPacket rtcp;
		size_t block_size = 0;
		ASSERT_TRUE(rtcp.Parse(built.GetData()->GetDataAs<uint8_t>(), built.GetData()->GetLength(), block_size));
		auto parsed = std::make_shared<TransportCc>();
		ASSERT_TRUE(parsed->Parse(rtcp));
		bwe->OnTransportCc(parsed);
	}
	ASSERT_EQ(bwe->GetBaseRttMs(), 300);
	RecordRtcpRttMs(150);

	// 5 distinct NACK seconds (with many NACKs per second) -> prefers RTCP RR RTT (150 + 80 = 230 ms), NOT TWCC (380 ms).
	for (int s = 0; s < 5; ++s)
	{
		for (int n = 0; n < 10; ++n)
		{
			TriggerAdaptivePlayoutNack();
			now_ms += 10;
		}
		now_ms += 900;
	}
	EXPECT_EQ(CurrentPlayoutMinMs(), 230);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 430);
	EXPECT_LE(AdaptiveNackRingCount(), 16u);

	// Advance > 30 s with no fresh RTT samples, then trigger 20 more distinct NACK seconds:
	// ring stays bounded <= 16 and expired RTT must NOT allow another adaptive raise!
	now_ms += 35000;
	for (int s = 0; s < 20; ++s)
	{
		TriggerAdaptivePlayoutNack();
		now_ms += 1000;
	}
	EXPECT_LE(AdaptiveNackRingCount(), 16u);
	// Did NOT jump to TWCC's old 380 ms because both RR RTT and TWCC RTT expired after 30 s.
	EXPECT_EQ(CurrentPlayoutMinMs(), 230);
}

// Finding 7 & 9: RTX packets stamp the session's active adaptive playout-delay hint before WHEP
// extension-id rewrite; when RED+ULPFEC is active, adaptive mutation is suppressed so extension
// bytes remain consistent with FEC parity; static and adaptive writers agree on non-multiples of 10 ms.
TEST_F(RtcSessionTest, AdaptivePlayoutDelayStampsRtxBeforeWhepRewriteAndStaysStaticWithUlpfec)
{
	auto v1 = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 2000000);
	auto r1 = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);
	SetRtxEnabled(true);

	int64_t now_ms = 100000;
	SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms)); });

	// Non-multiple of 10 ms (55:205) normalizes identically to 60:210 in both static and adaptive paths.
	EnableAdaptivePlayoutDelay(55, 205);
	EXPECT_EQ(CurrentPlayoutMinMs(), 60);
	EXPECT_EQ(CurrentPlayoutMaxMs(), 210);

	// Raise adaptive playout delay to 300 + 80 = 380:580 ms via RTCP RR RTT.
	RecordRtcpRttMs(300);
	for (int s = 0; s < 5; ++s)
	{
		TriggerAdaptivePlayoutNack();
		now_ms += 1000;
	}
	ASSERT_EQ(CurrentPlayoutMinMs(), 380);
	ASSERT_EQ(CurrentPlayoutMaxMs(), 580);

	// Configure WHEP rewrite: RTX PT (97) -> 105, playout-delay ext id (12) -> 9.
	auto rewrite = std::make_shared<RtcRtpRewriteRule>();
	rewrite->SetPayloadType(kVideoPayloadType + 1, 105);
	rewrite->SetExtensionId(true, RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID, 9);
	session->SetRtpRewriteRule(rewrite);

	// Helper to build an RTX packet carrying static 55:205 playout-delay extension (normalized to 60:210).
	auto make_rtx_with_static_playout = [](uint16_t orig_seq) {
		auto base = std::make_shared<RtpPacket>();
		base->SetTrackId(1);
		base->SetVideoPacket(true);
		base->SetPayloadType(kVideoPayloadType);
		base->SetSequenceNumber(orig_seq);
		base->SetTimestamp(9000);
		RtpHeaderExtensions exts;
		auto pd = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
		pd->SetDelayMilliseconds(55, 205);
		exts.AddExtention(pd);
		base->SetExtensions(exts);
		uint8_t payload[32] = {0x11};
		base->SetPayload(payload, sizeof(payload));
		auto rtx = std::make_shared<RtxRtpPacket>(1001, static_cast<uint8_t>(kVideoPayloadType + 1), *base);
		rtx->SetOriginalSequenceNumber(orig_seq);
		return rtx;
	};

	auto decode_ext_playout_ms = [](const std::shared_ptr<ov::Data> &wire_pkt, uint8_t ext_id) -> std::pair<int, int> {
		if (wire_pkt == nullptr || wire_pkt->GetLength() < 16)
		{
			return {-1, -1};
		}
		const uint8_t *buf = wire_pkt->GetDataAs<uint8_t>();
		if ((buf[0] & 0x10) == 0)
		{
			return {-1, -1};
		}
		size_t offset = 12 + (buf[0] & 0x0F) * 4;
		if (offset + 4 > wire_pkt->GetLength())
		{
			return {-1, -1};
		}
		const uint16_t profile = ByteReader<uint16_t>::ReadBigEndian(buf + offset);
		const size_t ext_bytes = static_cast<size_t>(ByteReader<uint16_t>::ReadBigEndian(buf + offset + 2)) * 4;
		offset += 4;
		const size_t end = std::min(wire_pkt->GetLength(), offset + ext_bytes);
		if (profile == 0xBEDE)
		{
			while (offset < end)
			{
				const uint8_t hdr = buf[offset];
				if (hdr == 0)
				{
					offset++;
					continue;
				}
				const uint8_t id = hdr >> 4;
				const size_t len = static_cast<size_t>(hdr & 0x0F) + 1;
				if (id == 15 || offset + 1 + len > end)
				{
					break;
				}
				if (id == ext_id && len == 3)
				{
					const uint32_t val24 = ByteReader<uint24_t>::ReadBigEndian(buf + offset + 1);
					return {static_cast<int>((val24 >> 12) & 0xFFF) * 10, static_cast<int>(val24 & 0xFFF) * 10};
				}
				offset += 1 + len;
			}
		}
		else if ((profile & 0xFFF0) == 0x1000)
		{
			while (offset < end)
			{
				const uint8_t id = buf[offset];
				if (id == 0)
				{
					offset++;
					continue;
				}
				if (offset + 2 > end)
				{
					break;
				}
				const size_t len = buf[offset + 1];
				if (offset + 2 + len > end)
				{
					break;
				}
				if (id == ext_id && len == 3)
				{
					const uint32_t val24 = ByteReader<uint24_t>::ReadBigEndian(buf + offset + 2);
					return {static_cast<int>((val24 >> 12) & 0xFFF) * 10, static_cast<int>(val24 & 0xFFF) * 10};
				}
				offset += 2 + len;
			}
		}
		return {-1, -1};
	};

	// Send RTX on WHEP session: must carry PT 105, rewritten ext id 9, and active 380:580 ms!
	SendRtxNow(make_rtx_with_static_playout(77), 77);
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	RtpPacket wire_rtx(wire->rtp_packets.back());
	EXPECT_EQ(wire_rtx.PayloadType(), 105);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(wire_rtx.Payload()), 77u);
	EXPECT_EQ(decode_ext_playout_ms(wire->rtp_packets.back(), RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID), std::make_pair(-1, -1));
	EXPECT_EQ(decode_ext_playout_ms(wire->rtp_packets.back(), 9), std::make_pair(380, 580));

	// Now enable RED+ULPFEC parity: adaptive playout-delay mutation MUST be suppressed (keeps static 60:210 ms).
	session->SetRtpRewriteRule(nullptr);
	SetRedUlpfec(true, true);
	wire->rtp_packets.clear();
	SendRtxNow(make_rtx_with_static_playout(78), 78);
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	EXPECT_EQ(decode_ext_playout_ms(wire->rtp_packets.back(), RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID), std::make_pair(60, 210));
}

// Finding 11: When the send thread is sleeping in a media pacing wait, an incoming RTX packet
// wakes the wait immediately, refills tokens from elapsed time, and preempts the waiting media packet.
TEST_F(RtcSessionTest, SendThreadPacingPreemptsMediaWaitWhenRtxArrives)
{
	auto v1	  = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 16000);	 // 16 kbps = 2000 B/s
	auto r1	  = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);
	SetRtxEnabled(true);

	// 64 KiB burst, 2000 B/s media rate -> pacing rate = 5000 B/s (5 B/ms, ~240 ms per 1212 B packet).
	SetBurstAndMediaRate(64 * 1024, 2000.0);
	EnableSendPacing(true);
	StartSendThread();

	auto make_sized_video = [](uint16_t seq, uint32_t ts, size_t payload_bytes) {
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, seq, seq == 1);
		pkt->SetTimestamp(ts);
		std::vector<uint8_t> data(payload_bytes, 0x33);
		pkt->SetPayload(data.data(), data.size());
		return pkt;
	};

	// 55 packets * 1212 B = 66,660 B > 65,536 B burst -> packet #55 sends immediately and overdraws
	// pacing tokens by ~1,124 B (~225 ms wait before packet #56 can proceed).
	for (uint16_t i = 1; i <= 55; ++i)
	{
		session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(make_sized_video(i, 9000 + i * 3000, 1200)));
	}
	ASSERT_TRUE(wire->WaitForCount(55, std::chrono::milliseconds(2000)));

	// Enqueue media packet #56 (enters ~225 ms pacing wait in PaceSend).
	session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(make_sized_video(56, 9000 + 56 * 3000, 1200)));
	std::this_thread::sleep_for(std::chrono::milliseconds(20));

	// While media packet #56 is waiting in PaceSend, enqueue an RTX packet (PT = kVideoPayloadType + 1).
	auto base = make_sized_video(10, 12000, 200);
	auto rtx  = std::make_shared<RtxRtpPacket>(1001, static_cast<uint8_t>(kVideoPayloadType + 1), *base);
	rtx->SetOriginalSequenceNumber(10);
	EnqueueRtxPacket(rtx, 10);

	// Both packets (RTX + waiting media #56) must finish sending.
	ASSERT_TRUE(wire->WaitForCount(57, std::chrono::milliseconds(2000)));
	StopSendThread();

	const auto sent = wire->SnapshotPackets();
	ASSERT_GE(sent.size(), 57u);
	// Packet index 55 (the 56th wire packet) MUST be the preempting RTX packet, ahead of media #56!
	RtpPacket pkt_56th(sent[55]);
	RtpPacket pkt_57th(sent[56]);
	EXPECT_EQ(pkt_56th.PayloadType(), kVideoPayloadType + 1);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(pkt_56th.Payload()), 10u);
	EXPECT_EQ(pkt_57th.PayloadType(), kVideoPayloadType);
}

// Finding 11: Shutdown (StopSendThread) during a long media pacing wait must wake the send thread
// promptly without waiting for the pacing duration and without sending the waiting media packet.
TEST_F(RtcSessionTest, SendThreadPacingWakesPromptlyOnShutdownDuringWait)
{
	auto v1	  = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 1600);  // 1.6 kbps = 200 B/s
	auto r1	  = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);

	// 64 KiB burst, 200 B/s media rate -> pacing rate = 500 B/s (0.5 B/ms -> ~2.25 s wait after 1124 B overdraw).
	SetBurstAndMediaRate(64 * 1024, 200.0);
	EnableSendPacing(true);
	StartSendThread();

	auto make_sized_video = [](uint16_t seq, uint32_t ts, size_t payload_bytes) {
		auto pkt = MakeVideoRtp(1, kVideoPayloadType, seq, seq == 1);
		pkt->SetTimestamp(ts);
		std::vector<uint8_t> data(payload_bytes, 0x44);
		pkt->SetPayload(data.data(), data.size());
		return pkt;
	};

	// Exhaust 64 KiB burst and overdraw by ~1,124 B -> packet #56 must wait ~2.25 seconds!
	for (uint16_t i = 1; i <= 55; ++i)
	{
		session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(make_sized_video(i, 9000 + i * 3000, 1200)));
	}
	ASSERT_TRUE(wire->WaitForCount(55, std::chrono::milliseconds(2000)));

	// Enqueue packet #56 which enters the ~2.25 s pacing wait.
	session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(make_sized_video(56, 9000 + 56 * 3000, 1200)));
	std::this_thread::sleep_for(std::chrono::milliseconds(20));

	const auto stop_t0 = std::chrono::steady_clock::now();
	StopSendThread();
	const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
							 std::chrono::steady_clock::now() - stop_t0)
							 .count();

	// Must exit promptly (far below the ~2.25 s pacing wait) and must NOT send packet #56.
	EXPECT_LT(stop_ms, 500);
	EXPECT_EQ(wire->SnapshotPackets().size(), 55u);
}

TEST_F(RtcSessionNackTest, ResilienceMetricsTrackRtxSentAndDropReasons)
{
	// 1. Successful RTX send + NACK miss (unknown seq_no)
	LogSentVideoPacket(10);
	ReceiveNack({10, 999});

	auto sess_snap	 = session->GetSessionWebRtcResilienceSnapshot();
	auto stream_snap = stream->GetStreamWebRtcResilienceSnapshot();
	ASSERT_TRUE(sess_snap.has_value());
	ASSERT_TRUE(stream_snap.has_value());
	EXPECT_EQ(sess_snap->rtx_sent_packets, 1u);
	EXPECT_EQ(sess_snap->rtx_dropped_miss, 1u);
	EXPECT_EQ(sess_snap->rtx_dropped_superseded, 0u);
	EXPECT_EQ(sess_snap->rtx_dropped_budget, 0u);
	EXPECT_EQ(stream_snap->rtx_sent_packets, 1u);
	EXPECT_EQ(stream_snap->rtx_dropped_miss, 1u);

	// 2. Superseded by keyframe drop in ProcessNACK
	LogSentVideoPacket(11);
	SetNewestKeyframeByIndex(100, 300);
	ReceiveNack({11});

	sess_snap	= session->GetSessionWebRtcResilienceSnapshot();
	stream_snap = stream->GetStreamWebRtcResilienceSnapshot();
	EXPECT_EQ(sess_snap->rtx_sent_packets, 1u);
	EXPECT_EQ(sess_snap->rtx_dropped_superseded, 1u);
	EXPECT_EQ(stream_snap->rtx_dropped_superseded, 1u);

	// 3. RTX budget exhaustion drop in SendRtxLocked
	SetMediaRateBytesPerSecond(1000.0, 64 * 1024);
	SetRtxTokens(0.0);
	LogSentVideoPacket(200, false, 0, 200);
	ReceiveNack({200});

	sess_snap	= session->GetSessionWebRtcResilienceSnapshot();
	stream_snap = stream->GetStreamWebRtcResilienceSnapshot();
	EXPECT_EQ(sess_snap->rtx_sent_packets, 1u);
	EXPECT_EQ(sess_snap->rtx_dropped_budget, 1u);
	EXPECT_EQ(stream_snap->rtx_dropped_budget, 1u);

	// 4. Capability-gated miss: in RED mode without RED-RTX (even if raw _rtx_enabled is true),
	//    missing sent-log entries must NOT increment rtx_dropped_miss.
	SetRedCapabilities(/*red=*/true, /*ulpfec=*/true, /*red_rtx=*/false);
	ReceiveNack({888, 889});
	sess_snap	= session->GetSessionWebRtcResilienceSnapshot();
	stream_snap = stream->GetStreamWebRtcResilienceSnapshot();
	EXPECT_EQ(sess_snap->rtx_dropped_miss, 1u);
	EXPECT_EQ(stream_snap->rtx_dropped_miss, 1u);

	// 5. Internally scheduled padding replays dropped by RTX budget must NOT increment rtx_dropped_budget.
	SetRedCapabilities(/*red=*/true, /*ulpfec=*/true, /*red_rtx=*/true);
	LogSentRedMediaPacket(300, 700);
	LogSentFecPacket(305, 705);
	LogSentRedMediaPacket(450, 850);
	// Give just enough tokens for the single RED media repair (~80 B) but NOT for the two padding replays.
	SetMediaRateBytesPerSecond(10.0, 64 * 1024);
	SetRtxTokens(90.0);
	wire->rtp_packets.clear();
	ReceiveNack({300});
	ASSERT_EQ(wire->rtp_packets.size(), 1u);  // repair sent; padding replays dropped by budget
	sess_snap	= session->GetSessionWebRtcResilienceSnapshot();
	stream_snap = stream->GetStreamWebRtcResilienceSnapshot();
	EXPECT_EQ(sess_snap->rtx_sent_packets, 2u);
	EXPECT_EQ(sess_snap->rtx_dropped_budget, 1u);  // unchanged!
	EXPECT_EQ(stream_snap->rtx_dropped_budget, 1u);
}

TEST_F(RtcSessionTest, ResilienceMetricsTrackUlpfecSheddingQueueDropsAndAdaptivePlayout)
{
	auto v1	  = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::Vp8, 4000000);
	auto r1	  = std::make_shared<RtcRendition>("r1", v1, nullptr);
	auto wire = std::make_shared<RecordingNode>();
	SetupRecordingSession(nullptr, r1, wire, false);

	// 1. Adaptive playout delay gauge: absent when inactive, present when active and updates on raise
	EXPECT_FALSE(session->GetSessionWebRtcResilienceSnapshot()->adaptive_playout_delay_min_ms.has_value());

	int64_t now_ms = 100000;
	SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});
	EnableAdaptivePlayoutDelay(50, 200);
	auto snap = session->GetSessionWebRtcResilienceSnapshot();
	ASSERT_TRUE(snap->adaptive_playout_delay_min_ms.has_value());
	EXPECT_EQ(snap->adaptive_playout_delay_min_ms.value(), 50);

	RecordRtcpRttMs(200);
	for (int s = 0; s < 5; ++s)
	{
		now_ms += 1000;
		TriggerAdaptivePlayoutNack();
	}
	snap = session->GetSessionWebRtcResilienceSnapshot();
	ASSERT_TRUE(snap->adaptive_playout_delay_min_ms.has_value());
	EXPECT_EQ(snap->adaptive_playout_delay_min_ms.value(), 280);

	// 2. ULPFEC parity packets sent (enable RED+ULPFEC: also verifies adaptive playout becomes inactive!)
	SetRedUlpfec(true, true);
	EXPECT_FALSE(session->GetSessionWebRtcResilienceSnapshot()->adaptive_playout_delay_min_ms.has_value());

	// Send one RED media packet (seq 10) followed by one RED-wrapped ULPFEC packet protecting seq 10
	auto base_media	  = MakeVideoRtp(1, kVideoPayloadType, 10, true);
	uint8_t dummy[16] = {1, 2, 3, 4};
	base_media->SetPayload(dummy, sizeof(dummy));
	auto red_media = std::make_shared<RedRtpPacket>(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), *base_media);
	red_media->SetSequenceNumber(10);
	red_media->PackageAsRtp();
	ProcessOutgoingRtp(red_media);

	auto fec_pkt = std::make_shared<RedRtpPacket>(
		static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE),
		static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE),
		*base_media);
	fec_pkt->SetUlpfec(true, kVideoPayloadType);
	fec_pkt->SetSequenceNumber(11);
	uint8_t fec_body[16] = {};
	ByteWriter<uint16_t>::WriteBigEndian(&fec_body[2], 10);
	fec_body[12] = 0x80;  // mask bit 0 -> protects origin seq 10
	fec_pkt->SetPayload(fec_body, sizeof(fec_body));
	fec_pkt->PackageAsRtp();
	ProcessOutgoingRtp(fec_pkt);

	EXPECT_EQ(session->GetSessionWebRtcResilienceSnapshot()->ulpfec_sent_packets, 1u);
	EXPECT_EQ(stream->GetStreamWebRtcResilienceSnapshot()->ulpfec_sent_packets, 1u);

	// 3. Video shedding increments shed_video_frames counter on both session & stream
	SetRedUlpfec(false, false);
	EnableVideoShedding(true);
	SetAutoAbr(false);
	auto bwe = RtcBandwidthEstimator::Create(session);
	bwe->SetClockForTesting([&]() {
		return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
	});
	AttachBandwidthEstimator(bwe);
	SetBurstAndMediaRate(64 * 1024, 500000.0);

	auto kf = MakeVideoRtp(1, kVideoPayloadType, 20, true);
	kf->SetTimestamp(9000);
	kf->SetPayload(dummy, sizeof(dummy));
	ProcessOutgoingRtp(kf);
	ASSERT_TRUE(HasSentKeyframe());

	// Feed TWCC showing queue growing past 200 ms and narrow link capacity (< 4 Mbps)
	uint16_t wide_seq = 1;
	uint8_t fb_seq	  = 0;
	for (int f = 0; f < 14; ++f)
	{
		const uint16_t base = wide_seq;
		for (int p = 0; p < 5; ++p)
		{
			auto pkt = std::make_shared<RtpPacket>();
			pkt->SetTrackId(1);
			pkt->SetVideoPacket(true);
			pkt->SetPayloadType(kVideoPayloadType);
			pkt->SetTimestamp(static_cast<uint32_t>(18000 + f * 3000));
			std::vector<uint8_t> buf(1000, 0x55);
			pkt->SetPayload(buf.data(), buf.size());
			bwe->OnRtpSent(wide_seq++, pkt, false);
		}
		const int64_t arrival_ms = 64000 + f * 75;
		const int32_t ref_24	 = static_cast<int32_t>(arrival_ms / 64);
		int64_t prev_ticks		 = static_cast<int64_t>(ref_24) * 64 * 4;
		auto writer				 = std::make_shared<TransportCc>();
		writer->SetSenderSsrc(1);
		writer->SetMediaSsrc(1000);
		writer->SetBaseSequenceNumber(base);
		writer->SetReferenceTime(ref_24);
		writer->SetFeedbackPacketCount(fb_seq++);
		for (int p = 0; p < 5; ++p)
		{
			const int64_t target_ticks = (arrival_ms + p * 5) * 4;
			const int32_t delta		   = static_cast<int32_t>(target_ticks - prev_ticks);
			prev_ticks				   = target_ticks;
			const uint8_t dsize		   = (delta >= 0 && delta <= 255) ? 1 : 2;
			ASSERT_TRUE(writer->AddPacketFeedbackInfo(std::make_shared<TransportCc::PacketFeedbackInfo>(
				static_cast<uint16_t>(base + p), true, dsize, delta)));
		}
		RtcpPacket built;
		ASSERT_TRUE(built.Build(writer));
		auto raw = built.GetData();
		ASSERT_NE(raw, nullptr);
		RtcpPacket rtcp;
		size_t block_size = 0;
		ASSERT_TRUE(rtcp.Parse(raw->GetDataAs<uint8_t>(), raw->GetLength(), block_size));
		auto parsed = std::make_shared<TransportCc>();
		ASSERT_TRUE(parsed->Parse(rtcp));
		bwe->OnTransportCc(parsed);
		now_ms += 50;
	}

	auto delta1 = MakeVideoRtp(1, kVideoPayloadType, 21, false);
	delta1->SetTimestamp(93000);
	delta1->SetPayload(dummy, sizeof(dummy));
	ProcessOutgoingRtp(delta1);

	auto delta2 = MakeVideoRtp(1, kVideoPayloadType, 22, false);
	delta2->SetTimestamp(96000);
	delta2->SetPayload(dummy, sizeof(dummy));
	ProcessOutgoingRtp(delta2);

	EXPECT_TRUE(IsShedding());
	EXPECT_EQ(session->GetSessionWebRtcResilienceSnapshot()->shed_video_frames, 2u);
	EXPECT_EQ(stream->GetStreamWebRtcResilienceSnapshot()->shed_video_frames, 2u);

	// 4. Send-queue overflow increments send_queue_dropped_packets on both session & stream
	OpenSendQueueWithoutThread();
	const size_t cap = HardDropQueueCap();
	for (size_t i = 0; i < cap + 3; ++i)
	{
		session->SendOutgoingData(std::make_any<std::shared_ptr<RtpPacket>>(kf));
	}
	EXPECT_EQ(session->GetSessionWebRtcResilienceSnapshot()->send_queue_dropped_packets, 3u);
	EXPECT_EQ(stream->GetStreamWebRtcResilienceSnapshot()->send_queue_dropped_packets, 3u);
}

TEST_F(RtcSessionTest, WhepPostUrlRenditionSelectsInitialRungAndSupportsRawAndRedFallback)
{
	ASSERT_TRUE(SDPRegexPattern::GetInstance()->Compile());

	// 1. Parse WHEP POST URL with ?direction=whep&rendition=720p
	auto whep_url = ov::Url::Parse("http://example.com:3333/app/stream/master?direction=whep&rendition=720p&transport=udp");
	ASSERT_NE(whep_url, nullptr);
	auto final_url = ov::Url::Parse(whep_url->ToUrlString(true));
	ASSERT_NE(final_url, nullptr);
	EXPECT_EQ(final_url->GetQueryValue("direction"), "whep");
	EXPECT_EQ(final_url->File(), "master");
	EXPECT_EQ(final_url->GetQueryValue("rendition"), "720p");

	// Build a two-rung H264 + Opus playlist (1080p first, 720p second) with Auto ABR enabled
	auto v_1080 = MakeTrack(10, cmn::MediaType::Video, cmn::MediaCodecId::H264, 5000000);
	auto v_720	= MakeTrack(20, cmn::MediaType::Video, cmn::MediaCodecId::H264, 2000000);
	auto a_opus = MakeTrack(30, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 128000);

	auto r_1080 = std::make_shared<RtcRendition>("1080p", v_1080, a_opus);
	auto r_720	= std::make_shared<RtcRendition>("720p", v_720, a_opus);

	auto playlist = std::make_shared<RtcPlaylist>("master", "master", cmn::MediaCodecId::H264, cmn::MediaCodecId::Opus);
	playlist->SetWebRtcAutoAbr(true);
	playlist->AddRendition(r_1080);
	playlist->AddRendition(r_720);

	const ov::String stream_sdp_str =
		"v=0\r\n"
		"o=OvenMediaEngine 100 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=group:BUNDLE v0 a0\r\n"
		"a=msid-semantic:WMS streammsid\r\n"
		"a=fingerprint:sha-256 AA:BB:CC:DD\r\n"
		"a=ice-ufrag:sufr\r\n"
		"a=ice-pwd:spwdspwdspwdspwdspwdspwd\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 98 99 120 121 122\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=sendonly\r\n"
		"a=mid:v0\r\n"
		"a=setup:actpass\r\n"
		"a=rtcp-mux\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:98 H264/90000\r\n"
		"a=fmtp:98 packetization-mode=1;profile-level-id=42e01f;level-asymmetry-allowed=1\r\n"
		"a=rtcp-fb:98 transport-cc\r\n"
		"a=rtcp-fb:98 nack\r\n"
		"a=rtpmap:99 rtx/90000\r\n"
		"a=fmtp:99 apt=98\r\n"
		"a=rtpmap:120 red/90000\r\n"
		"a=rtpmap:121 rtx/90000\r\n"
		"a=fmtp:121 apt=120\r\n"
		"a=rtpmap:122 ulpfec/90000\r\n"
		"a=ssrc-group:FID 1111 2222\r\n"
		"a=ssrc:1111 cname:scname\r\n"
		"a=ssrc:2222 cname:scname\r\n"
		"m=audio 9 UDP/TLS/RTP/SAVPF 110\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=sendonly\r\n"
		"a=mid:a0\r\n"
		"a=setup:actpass\r\n"
		"a=rtcp-mux\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:110 OPUS/48000/2\r\n"
		"a=fmtp:110 sprop-stereo=1;stereo=1;minptime=10;useinbandfec=1\r\n"
		"a=rtcp-fb:110 transport-cc\r\n"
		"a=ssrc:3333 cname:scname\r\n";

	// WHEP client without RED/ULPFEC -> must fall back to raw RTP fan-out (`NeedsRawRtpFanout == true`)
	const ov::String offer_no_fec_str =
		"v=0\r\n"
		"o=- 1 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=group:BUNDLE 0 1\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 106 107\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pufr\r\n"
		"a=ice-pwd:ppwdppwdppwdppwdppwdppwd\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:0\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:106 H264/90000\r\n"
		"a=fmtp:106 packetization-mode=1;profile-level-id=42e01f;level-asymmetry-allowed=1\r\n"
		"a=rtcp-fb:106 transport-cc\r\n"
		"a=rtcp-fb:106 nack\r\n"
		"a=rtpmap:107 rtx/90000\r\n"
		"a=fmtp:107 apt=106\r\n"
		"m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pufr\r\n"
		"a=ice-pwd:ppwdppwdppwdppwdppwdppwd\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:1\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:111 opus/48000/2\r\n"
		"a=rtcp-fb:111 transport-cc\r\n";

	auto stream_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
	ASSERT_TRUE(stream_sdp->FromString(stream_sdp_str));
	auto offer_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
	ASSERT_TRUE(offer_sdp->FromString(offer_no_fec_str));

	std::vector<IceCandidate> candidates;
	candidates.emplace_back(IceCandidate("UDP", ov::SocketAddress::CreateAndGetFirst("192.0.2.10", 10000)));
	auto neg = WhepNegotiator::Negotiate(stream_sdp, offer_sdp, "lufr", "lpwdlpwdlpwdlpwdlpwdlpwd", candidates, 777);
	ASSERT_TRUE(neg.IsSucceeded()) << neg.error_message.CStr();

	auto wire		  = std::make_shared<RecordingNode>();
	auto whep_session = SetupWhepSessionForTest(neg.local_sdp, neg.peer_sdp, neg.rewrite_rule, final_url->GetQueryValue("rendition"), playlist, wire);
	EXPECT_FALSE(whep_session->IsRedEnabled());
	EXPECT_FALSE(whep_session->IsUlpfecEnabled());
	EXPECT_FALSE(whep_session->IsRedRtxEnabled());
	EXPECT_EQ(SessionCurrentRendition(whep_session)->GetName(), "720p");
	EXPECT_FALSE(SessionAutoAbr(whep_session));
	EXPECT_TRUE(stream->IsTrackDemanded(20));
	EXPECT_FALSE(stream->IsTrackDemanded(10));
	EXPECT_TRUE(stream->NeedsRawRtpFanout(20));

	uint8_t body[8] = {0x65, 0x01, 0x02, 0x03};
	auto pkt_1080	= MakeVideoRtp(10, static_cast<uint8_t>(FixedRtcPayloadType::H264_PAYLOAD_TYPE), 1, true);
	pkt_1080->SetPayload(body, sizeof(body));
	SessionProcessOutgoingRtp(whep_session, pkt_1080);
	EXPECT_EQ(wire->rtp_packets.size(), 0u);

	auto pkt_720 = MakeVideoRtp(20, static_cast<uint8_t>(FixedRtcPayloadType::H264_PAYLOAD_TYPE), 1, true);
	pkt_720->SetPayload(body, sizeof(body));
	SessionProcessOutgoingRtp(whep_session, pkt_720);
	ASSERT_EQ(wire->rtp_packets.size(), 1u);
	RtpPacket out_pkt(wire->rtp_packets.back());
	EXPECT_EQ(out_pkt.PayloadType(), 106);

	whep_session->Stop();

	// 2. WHEP client WITH RED + ULPFEC + RED-RTX -> negotiates RED/ULPFEC/RED-RTX and needs NO raw RTP fan-out!
	ov::String offer_with_fec_str = offer_no_fec_str.Replace(
		"m=video 9 UDP/TLS/RTP/SAVPF 106 107\r\n",
		"m=video 9 UDP/TLS/RTP/SAVPF 106 107 116 117 118\r\n");
	offer_with_fec_str = offer_with_fec_str.Replace(
		"a=fmtp:107 apt=106\r\n",
		"a=fmtp:107 apt=106\r\n"
		"a=rtpmap:116 red/90000\r\n"
		"a=rtpmap:117 rtx/90000\r\n"
		"a=fmtp:117 apt=116\r\n"
		"a=rtpmap:118 ulpfec/90000\r\n");
	auto offer_fec_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
	ASSERT_TRUE(offer_fec_sdp->FromString(offer_with_fec_str));

	auto neg_fec = WhepNegotiator::Negotiate(stream_sdp, offer_fec_sdp, "lufr", "lpwdlpwdlpwdlpwdlpwdlpwd", candidates, 778);
	ASSERT_TRUE(neg_fec.IsSucceeded()) << neg_fec.error_message.CStr();

	auto wire_fec		  = std::make_shared<RecordingNode>();
	auto whep_fec_session = SetupWhepSessionForTest(neg_fec.local_sdp, neg_fec.peer_sdp, neg_fec.rewrite_rule, "720p", playlist, wire_fec);
	EXPECT_TRUE(whep_fec_session->IsRedEnabled());
	EXPECT_TRUE(whep_fec_session->IsUlpfecEnabled());
	EXPECT_TRUE(whep_fec_session->IsRedRtxEnabled());
	EXPECT_FALSE(stream->NeedsRawRtpFanout(20));

	auto red_720 = std::make_shared<RedRtpPacket>(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), *pkt_720);
	red_720->PackageAsRtp();
	SessionProcessOutgoingRtp(whep_fec_session, red_720);
	ASSERT_EQ(wire_fec->rtp_packets.size(), 1u);
	RtpPacket out_red(wire_fec->rtp_packets.back());
	EXPECT_EQ(out_red.PayloadType(), 116);
	EXPECT_EQ(out_red.Payload()[0], 106);

	whep_fec_session->Stop();
}
