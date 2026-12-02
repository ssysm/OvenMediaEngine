//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "rtp_packetizer.h"

#include <base/ovlibrary/byte_io.h>
#include <gtest/gtest.h>

#include "rtp_header_extension/rtp_header_extension_playout_delay.h"
#include "rtp_packet.h"

namespace
{
	// Collects what the packetizer hands the session
	class CollectingSession : public RtpPacketizerInterface
	{
	public:
		bool OnRtpPacketized(std::shared_ptr<RtpPacket> packet) override
		{
			packets.push_back(packet);
			return true;
		}

		std::vector<std::shared_ptr<RtpPacket>> packets;
	};
}  // namespace

// `RtpFrameBoundaryDetector` runs in `RtpRtcp::OnRtpReceived()`, so it never sees a packet made here.
// The packetizer marks both boundaries itself: the first at `i == 0`, the last on the final fragment.
TEST(RtpPacketizerFrameBoundary, AVideoFrameIsMarkedAtItsFirstAndLastPacket)
{
	auto session = std::make_shared<CollectingSession>();
	RtpPacketizer packetizer(session);

	ASSERT_TRUE(packetizer.SetCodec(cmn::MediaCodecId::H264));
	packetizer.SetTrackId(1);
	packetizer.SetPayloadType(96);
	packetizer.SetSSRC(0x11223344);

	// One NAL larger than a packet's payload, so the frame is fragmented and only one packet ends it
	std::vector<uint8_t> frame(4000, 0x00);
	frame[0] = 0x65;  // IDR slice

	FragmentationHeader fragmentation;
	fragmentation.AddFragment(0, frame.size());

	RTPVideoHeader video_header						  = {};
	video_header.codec								  = cmn::MediaCodecId::H264;
	video_header.codec_header.h26X.packetization_mode = H26XPacketizationMode::NonInterleaved;
	video_header.codec_header.h26X.nalus_length		  = 0;

	ASSERT_TRUE(packetizer.Packetize(FrameType::VideoFrameKey, 90000, 0, frame.data(), frame.size(),
									 &fragmentation, &video_header));

	ASSERT_GT(session->packets.size(), 1u);

	for (size_t i = 0; i < session->packets.size(); i++)
	{
		const bool last = ((i + 1) == session->packets.size());
		EXPECT_EQ(session->packets[i]->IsFirstPacketOfFrame(), (i == 0)) << "packet " << i;
		EXPECT_EQ(session->packets[i]->IsLastPacketOfFrame(), last) << "packet " << i;
	}
}

// One audio access unit is one packet, so it both starts and ends its frame
TEST(RtpPacketizerFrameBoundary, AnAudioPacketIsAWholeFrame)
{
	auto session = std::make_shared<CollectingSession>();
	RtpPacketizer packetizer(session);

	ASSERT_TRUE(packetizer.SetCodec(cmn::MediaCodecId::Opus));
	packetizer.SetTrackId(2);
	packetizer.SetPayloadType(111);
	packetizer.SetSSRC(0x55667788);

	const std::vector<uint8_t> frame(160, 0x7F);
	ASSERT_TRUE(packetizer.Packetize(FrameType::AudioFrameSpeech, 48000, 0, frame.data(), frame.size(),
									 nullptr, nullptr));

	ASSERT_EQ(session->packets.size(), 1u);
	EXPECT_TRUE(session->packets[0]->IsFirstPacketOfFrame());
	EXPECT_TRUE(session->packets[0]->IsLastPacketOfFrame());
}

TEST(RtpPacketizerPlayoutDelay, NormalizesNonMultiplesOf10MsAndEnforcesOrdering)
{
	// Non-multiples of 10 ms round up cleanly to 10 ms wire steps and never truncate non-zero Min to 0.
	const auto norm_non_mult = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(55, 205);
	EXPECT_EQ(norm_non_mult.min_ms, 60);
	EXPECT_EQ(norm_non_mult.max_ms, 210);

	const auto norm_small = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(5, 5);
	EXPECT_EQ(norm_small.min_ms, 10);
	EXPECT_EQ(norm_small.max_ms, 10);

	const auto norm_zero = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(0, 0);
	EXPECT_EQ(norm_zero.min_ms, 0);
	EXPECT_EQ(norm_zero.max_ms, 0);

	const auto norm_inverted = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(300, 100);
	EXPECT_EQ(norm_inverted.min_ms, 300);
	EXPECT_EQ(norm_inverted.max_ms, 300);

	const auto norm_clamped = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(-10, 50000);
	EXPECT_EQ(norm_clamped.min_ms, 0);
	EXPECT_EQ(norm_clamped.max_ms, 40950);

	// Packetizer static playout-delay extension must match EncodeMilliseconds(55, 205).
	auto session = std::make_shared<CollectingSession>();
	RtpPacketizer packetizer(session);
	ASSERT_TRUE(packetizer.SetCodec(cmn::MediaCodecId::H264));
	packetizer.SetTrackId(1);
	packetizer.SetPayloadType(98);
	packetizer.SetSSRC(0x11223344);
	packetizer.SetPlayoutDelay(55, 205);

	std::vector<uint8_t> frame(200, 0x00);
	frame[0] = 0x65;
	FragmentationHeader fragmentation;
	fragmentation.AddFragment(0, frame.size());
	RTPVideoHeader video_header						  = {};
	video_header.codec								  = cmn::MediaCodecId::H264;
	video_header.codec_header.h26X.packetization_mode = H26XPacketizationMode::NonInterleaved;

	ASSERT_TRUE(packetizer.Packetize(FrameType::VideoFrameKey, 90000, 0, frame.data(), frame.size(),
									 &fragmentation, &video_header));
	ASSERT_EQ(session->packets.size(), 1u);

	const uint8_t *ext = session->packets[0]->Extension(RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID);
	ASSERT_NE(ext, nullptr);
	const size_t offset = (session->packets[0]->GetExtensionType() == RtpHeaderExtension::HeaderType::ONE_BYTE_HEADER) ? 1 : 2;
	const uint32_t wire_val = ByteReader<uint24_t>::ReadBigEndian(ext + offset);
	EXPECT_EQ(wire_val, RtpHeaderExtensionPlayoutDelay::EncodeMilliseconds(55, 205));
	EXPECT_EQ(((wire_val >> 12) & 0xFFF) * 10u, 60u);
	EXPECT_EQ((wire_val & 0xFFF) * 10u, 210u);
}
