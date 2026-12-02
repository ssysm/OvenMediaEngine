//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: RtpPacketizerH264
//          - AUD and HRD-timing-only SEI are not sent (IsDispensableNalUnit)
//          - other SEI (user data) and slices are
//          - a delta frame then takes only its slice's packets
//
//==============================================================================
#include <gtest/gtest.h>
#include <modules/bitstream/h264/h264_parser.h>

#include "rtp_packetizer_h264.h"

namespace
{
	// As NVENC writes them in front of every frame (the SEI ends with a 4-byte start code's first byte)
	const std::vector<uint8_t> kAudNal{0x09, 0xF0};
	const std::vector<uint8_t> kPicTimingSeiNal{0x06, 0x01, 0x04, 0x00, 0x78, 0x08, 0x10, 0x80, 0x00};
	// buffering_period (0) and pic_timing (1) in one SEI NAL unit
	const std::vector<uint8_t> kHrdSeiNal{0x06, 0x00, 0x02, 0xAA, 0xBB, 0x01, 0x01, 0xCC, 0x80};
	// user_data_registered_itu_t_t35 (4): captions
	const std::vector<uint8_t> kCaptionSeiNal{0x06, 0x04, 0x03, 0xB5, 0x00, 0x31, 0x80};
	// pic_timing followed by user data: not only timing
	const std::vector<uint8_t> kMixedSeiNal{0x06, 0x01, 0x01, 0x10, 0x04, 0x02, 0xB5, 0x00, 0x80};

	bool Dispensable(const std::vector<uint8_t> &nal)
	{
		return RtpPacketizerH264::IsDispensableNalUnit(nal.data(), nal.size());
	}
}  // namespace

TEST(RtpPacketizerH264, AudAndTimingSeiAreDispensable)
{
	EXPECT_TRUE(Dispensable(kAudNal));
	EXPECT_TRUE(Dispensable(kPicTimingSeiNal));
	EXPECT_TRUE(Dispensable(kHrdSeiNal));
}

TEST(RtpPacketizerH264, OtherNalUnitsAreKept)
{
	EXPECT_FALSE(Dispensable(kCaptionSeiNal));
	EXPECT_FALSE(Dispensable(kMixedSeiNal));
	EXPECT_FALSE(Dispensable({0x67, 0x42, 0x00, 0x1F}));  // SPS
	EXPECT_FALSE(Dispensable({0x68, 0xCE, 0x3C, 0x80}));  // PPS
	EXPECT_FALSE(Dispensable({0x41, 0x9A, 0x00}));		  // non-IDR slice
	EXPECT_FALSE(Dispensable({0x65, 0x88, 0x84}));		  // IDR slice
	// Truncated or malformed SEI is kept
	EXPECT_FALSE(Dispensable({0x06, 0x01, 0x08, 0x00}));
	EXPECT_FALSE(Dispensable({0x06, 0x01, 0x01, 0x00, 0x7F}));
	EXPECT_FALSE(Dispensable({0x06}));
}

TEST(RtpPacketizerH264, DeltaFrameTakesOnlyItsSlicePackets)
{
	std::vector<uint8_t> slice_nal(3000, 0x5A);
	slice_nal[0] = 0x41;
	const std::vector<uint8_t> &slice = slice_nal;

	std::vector<uint8_t> frame;
	FragmentationHeader fragmentation;
	for (const auto *nal : {&kAudNal, &kPicTimingSeiNal, &slice})
	{
		fragmentation.fragmentation_offset.push_back(frame.size());
		fragmentation.fragmentation_length.push_back(nal->size());
		frame.insert(frame.end(), nal->begin(), nal->end());
	}

	RTPVideoTypeHeader header{};
	header.h26X.packetization_mode = H26XPacketizationMode::NonInterleaved;

	RtpPacketizerH264 packetizer;
	const size_t packets = packetizer.SetPayloadData(1200, 0, &header, FrameType::VideoFrameDelta, frame.data(), frame.size(), &fragmentation);

	// 3000 bytes in FU-A at 1200: 3 packets, none for the AUD and SEI
	EXPECT_EQ(packets, 3u);
}

TEST(RtpPacketizerH264, EscapedTimingSeiFollowedByCaptionsIsKept)
{
	// RBSP: pic_timing (type=1, size=3, payload={0x00, 0x00, 0x01}) followed by
	// ITU-T T.35 captions (type=4, size=3, payload={0xB5, 0x00, 0x31}) + trailing 0x80.
	// In EBSP, 0x00 0x00 0x01 is escaped as 0x00 0x00 0x03 0x01. Without removing the
	// emulation-prevention byte first, skipping 3 raw bytes lands on 0x01 and misparses
	// the following 0x04 as a 4-byte pic_timing payload ending at 0x80, stripping captions.
	const std::vector<uint8_t> kEscapedMixedTimingAndCaptions{
		0x06,
		0x01, 0x03, 0x00, 0x00, 0x03, 0x01,
		0x04, 0x03, 0xB5, 0x00, 0x31,
		0x80};
	EXPECT_FALSE(Dispensable(kEscapedMixedTimingAndCaptions));

	// Pure pic_timing with emulation-prevention bytes inside its payload is still dropped
	// when pic_struct is not present.
	const std::vector<uint8_t> kEscapedTimingOnly{
		0x06,
		0x01, 0x04, 0x00, 0x00, 0x03, 0x00, 0x10,
		0x80};
	EXPECT_TRUE(Dispensable(kEscapedTimingOnly));

	// Malformed emulation-prevention sequence (00 00 03 followed by 0x04) and missing
	// rbsp_trailing_bits (0x80 belongs to payload) are both kept conservatively.
	EXPECT_FALSE(Dispensable({0x06, 0x01, 0x04, 0x00, 0x00, 0x03, 0x04, 0x10, 0x80}));
	EXPECT_FALSE(Dispensable({0x06, 0x01, 0x01, 0x80}));
}

TEST(RtpPacketizerH264, PicTimingSeiIsKeptWhenPicStructPresent)
{
	const std::vector<uint8_t> kBufferingPeriodOnly{0x06, 0x00, 0x02, 0xAA, 0xBB, 0x80};
	EXPECT_TRUE(RtpPacketizerH264::IsDispensableNalUnit(kBufferingPeriodOnly.data(), kBufferingPeriodOnly.size(), /*pic_struct_present=*/true));
	EXPECT_FALSE(RtpPacketizerH264::IsDispensableNalUnit(kPicTimingSeiNal.data(), kPicTimingSeiNal.size(), /*pic_struct_present=*/true));
	EXPECT_FALSE(RtpPacketizerH264::IsDispensableNalUnit(kHrdSeiNal.data(), kHrdSeiNal.size(), /*pic_struct_present=*/true));

	// Real 1080p60 SPS with pic_struct_present_flag=1 (from h264_sps_rewriter_test.cpp).
	const std::vector<uint8_t> kSpsWithPicStruct{
		0x67, 0x42, 0xC0, 0x2A, 0x95, 0xA0, 0x1E, 0x00, 0x89, 0xF9, 0x70, 0x11,
		0x00, 0x00, 0x03, 0x03, 0xE8, 0x00, 0x01, 0xD4, 0xC0, 0xE0, 0x00, 0x00,
		0x13, 0x12, 0xD0, 0x00, 0x04, 0xC4, 0xB5, 0xBB, 0xCB, 0x82, 0x80};
	H264SPS parsed_sps;
	ASSERT_TRUE(H264Parser::ParseSPS(kSpsWithPicStruct.data(), kSpsWithPicStruct.size(), parsed_sps));
	ASSERT_TRUE(parsed_sps.IsPicStructPresent());

	std::vector<uint8_t> slice(3000, 0x5A);
	slice[0] = 0x65;

	auto packetize_and_drain = [&](RtpPacketizerH264 &packetizer, const std::vector<const std::vector<uint8_t> *> &nals) {
		std::vector<uint8_t> frame;
		FragmentationHeader frag;
		for (const auto *nal : nals)
		{
			frag.fragmentation_offset.push_back(frame.size());
			frag.fragmentation_length.push_back(nal->size());
			frame.insert(frame.end(), nal->begin(), nal->end());
		}
		RTPVideoTypeHeader header{};
		header.h26X.packetization_mode = H26XPacketizationMode::NonInterleaved;
		const size_t count = packetizer.SetPayloadData(1200, 0, &header, FrameType::VideoFrameKey, frame.data(), frame.size(), &frag);
		size_t drained = 0;
		RtpPacket pkt;
		while (packetizer.NextPacket(&pkt))
		{
			drained++;
		}
		EXPECT_EQ(drained, count);
		return count;
	};

	// With pic_struct_present_flag=1 in SPS, pic_timing SEI is preserved (takes a packet before the FU-A slice).
	RtpPacketizerH264 keep_packetizer;
	EXPECT_EQ(packetize_and_drain(keep_packetizer, {&kSpsWithPicStruct, &kPicTimingSeiNal, &slice}), 4u);
	// Subsequent delta frame inherits the SPS pic_struct_present_flag and keeps pic_timing SEI too (AUD dropped).
	EXPECT_EQ(packetize_and_drain(keep_packetizer, {&kAudNal, &kPicTimingSeiNal, &slice}), 4u);
}
