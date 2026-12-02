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
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_transport_cc.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extensions.h>

#include <thread>

#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_rtp_rewrite_rule.h"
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

// RED, ULPFEC, codec RTX, and RED-RTX capabilities are negotiated and enforced independently.
TEST_F(RtcSessionNackTest, IndependentRedUlpfecAndRedRtxCapabilities)
{
	auto make_peer_media = [](bool with_red, bool with_ulpfec, bool with_codec_rtx, bool with_red_rtx, uint8_t red_rtx_apt = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE)) {
		MediaDescription desc;
		desc.SetMediaType(MediaDescription::MediaType::Video);
		auto video = std::make_shared<PayloadAttr>();
		video->SetRtpmap(kVideoPayloadType, "VP8", 90000);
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
