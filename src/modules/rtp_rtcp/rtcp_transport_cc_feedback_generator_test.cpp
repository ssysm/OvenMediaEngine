//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: RtcpTransportCcFeedbackGenerator (atomic check-and-generate)
//
//==============================================================================
#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "rtcp_info/rtcp_transport_cc_feedback_generator.h"
#include "rtp_header_extension/rtp_header_extension_transport_cc.h"
#include "rtp_header_extension/rtp_header_extensions.h"
#include "rtp_packet.h"

namespace
{
constexpr uint8_t kExtId = 5;
constexpr uint32_t kSenderSsrc = 0x11111111;
constexpr uint32_t kMediaSsrc = 0xDEADBEEF;

// Build a received RTP packet carrying a transport-wide sequence number.
// SetExtensions writes only the wire buffer (GetExtension reads the parsed
// map), so serialize and re-parse to populate it the way the receive path does.
std::shared_ptr<RtpPacket> MakeTwccPacket(uint16_t tw_seq, uint16_t rtp_seq)
{
	auto src = std::make_shared<RtpPacket>();
	src->SetPayloadType(96);
	src->SetSequenceNumber(rtp_seq);
	src->SetSsrc(kMediaSsrc);
	src->SetTimestamp(static_cast<uint32_t>(rtp_seq) * 90);

	auto ext = std::make_shared<RtpHeaderExtensionTransportCc>(kExtId);
	ext->SetSequenceNumber(tw_seq);

	RtpHeaderExtensions extensions;
	extensions.AddExtention(ext);
	src->SetExtensions(extensions);

	uint8_t payload[16] = {0};
	src->SetPayload(payload, sizeof(payload));

	return std::make_shared<RtpPacket>(src->GetData());
}
}  // namespace

// Sanity: the helper produces a packet whose transport-wide seq round-trips.
// If this fails, the generator tests below are testing the wrong thing.
TEST(RtcpTransportCcFeedbackGenerator, HelperRoundTripsExtension)
{
	auto packet = MakeTwccPacket(1234, 1000);
	auto value = packet->GetExtension<uint16_t>(kExtId);
	ASSERT_TRUE(value.has_value());
	EXPECT_EQ(*value, 1234);
}

// No packets accumulated -> nothing to send regardless of elapsed time.
TEST(RtcpTransportCcFeedbackGenerator, EmptyReturnsNull)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// The fix: check-and-consume happen under one lock. After a message is
// generated the batch is consumed, so an immediate second call returns null
// even though the 0ms interval check would otherwise pass again.
TEST(RtcpTransportCcFeedbackGenerator, GeneratesThenResets)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1, 1000)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(2, 1001)));

	ASSERT_NE(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// When the interval has not elapsed the batch must be kept, not consumed.
TEST(RtcpTransportCcFeedbackGenerator, NotElapsedKeepsBatch)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1, 1000)));

	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(100000), nullptr);
	EXPECT_NE(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// Many threads add and generate against one generator: must not crash or
// deadlock, and must still produce feedback. Run under ThreadSanitizer to
// catch data races on the generator's internal state.
TEST(RtcpTransportCcFeedbackGenerator, ConcurrentAddAndGenerate)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);

	std::vector<std::shared_ptr<RtpPacket>> pool;
	for (int i = 0; i < 256; i++)
	{
		pool.push_back(MakeTwccPacket(static_cast<uint16_t>(i), static_cast<uint16_t>(1000 + i)));
	}

	constexpr int kThreads = 8;
	constexpr int kIters = 500;
	std::atomic<int> generated{0};

	std::vector<std::thread> threads;
	for (int t = 0; t < kThreads; t++)
	{
		threads.emplace_back([&, t]() {
			for (int i = 0; i < kIters; i++)
			{
				gen.AddReceivedRtpPacket(pool[(t * kIters + i) % pool.size()]);
				if (gen.GenerateTransportCcMessageIfElapsed(0) != nullptr)
				{
					generated.fetch_add(1);
				}
			}
		});
	}
	for (auto &thread : threads)
	{
		thread.join();
	}

	EXPECT_GT(generated.load(), 0);
}

namespace
{
using TimePoint = std::chrono::steady_clock::time_point;

std::shared_ptr<TransportCc> ParseFeedbackPacket(const std::shared_ptr<RtcpPacket> &rtcp)
{
	if (rtcp == nullptr || rtcp->GetData() == nullptr)
	{
		return nullptr;
	}
	auto raw = rtcp->GetData();
	RtcpPacket parsed_hdr;
	size_t block_size = 0;
	if (parsed_hdr.Parse(raw->GetDataAs<uint8_t>(), raw->GetLength(), block_size) == false)
	{
		return nullptr;
	}
	if (block_size != raw->GetLength() ||
		parsed_hdr.GetType() != RtcpPacketType::RTPFB ||
		parsed_hdr.GetFMT() != static_cast<uint8_t>(RTPFBFMT::TRANSPORT_CC))
	{
		return nullptr;
	}
	auto parsed = std::make_shared<TransportCc>();
	if (parsed->Parse(parsed_hdr) == false)
	{
		return nullptr;
	}
	return parsed;
}
}  // namespace

TEST(RtcpTransportCcFeedbackGenerator, WireRoundTripWithPaddingAndHeaders)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(100);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	// Test packet counts 1..5 so every 4-byte padding alignment case (0, 1, 2, 3 bytes) is exercised.
	uint16_t seq = 100;
	TimePoint now = t0;
	for (int count = 1; count <= 5; ++count)
	{
		for (int i = 0; i < count; ++i)
		{
			now += std::chrono::milliseconds(5);
			ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(seq, seq), now));
			seq++;
		}
		now += std::chrono::milliseconds(100);
		auto pkt = gen.GenerateTransportCcMessageIfElapsed(100, now);
		ASSERT_NE(pkt, nullptr);
		EXPECT_EQ(pkt->GetData()->GetLength() % 4, 0u);

		auto parsed = ParseFeedbackPacket(pkt);
		ASSERT_NE(parsed, nullptr) << "failed to round-trip batch of " << count << " packets";
		EXPECT_EQ(parsed->GetSenderSsrc(), kSenderSsrc);
		EXPECT_EQ(parsed->GetMediaSsrc(), kMediaSsrc);
		EXPECT_EQ(parsed->GetPacketStatusCount(), static_cast<uint16_t>(count));
		EXPECT_EQ(parsed->GetFeedbackPacketCount(), static_cast<uint8_t>(count - 1));
		for (uint16_t i = 0; i < count; ++i)
		{
			auto info = parsed->GetPacketFeedbackInfo(i);
			ASSERT_NE(info, nullptr);
			EXPECT_TRUE(info->_received);
		}
	}
}

TEST(RtcpTransportCcFeedbackGenerator, ReportsPacketLossGapsAccurately)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(10, 10), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(11, 11), t0 + std::chrono::milliseconds(15)));
	// 12 and 13 lost
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(14, 14), t0 + std::chrono::milliseconds(30)));

	auto pkt = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120));
	auto parsed = ParseFeedbackPacket(pkt);
	ASSERT_NE(parsed, nullptr);
	EXPECT_EQ(parsed->GetBaseSequenceNumber(), 10);
	ASSERT_EQ(parsed->GetPacketStatusCount(), 5);

	EXPECT_TRUE(parsed->GetPacketFeedbackInfo(0)->_received);
	EXPECT_TRUE(parsed->GetPacketFeedbackInfo(1)->_received);
	EXPECT_FALSE(parsed->GetPacketFeedbackInfo(2)->_received);
	EXPECT_FALSE(parsed->GetPacketFeedbackInfo(3)->_received);
	EXPECT_TRUE(parsed->GetPacketFeedbackInfo(4)->_received);
}

TEST(RtcpTransportCcFeedbackGenerator, HandlesOutOfOrderPacketsWithNegativeDelta)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	// Arrive out of order: 10 @ +10ms, 12 @ +14ms, 11 @ +16ms
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(10, 10), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(12, 12), t0 + std::chrono::milliseconds(14)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(11, 11), t0 + std::chrono::milliseconds(16)));

	auto pkt = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120));
	auto parsed = ParseFeedbackPacket(pkt);
	ASSERT_NE(parsed, nullptr);
	EXPECT_EQ(parsed->GetBaseSequenceNumber(), 10);
	ASSERT_EQ(parsed->GetPacketStatusCount(), 3);

	// All three must be marked received; seq 11 arrived 6ms after seq 10 (+24 ticks),
	// and seq 12 arrived 2ms BEFORE seq 11 (-8 ticks, 2-byte negative delta).
	auto f10 = parsed->GetPacketFeedbackInfo(0);
	auto f11 = parsed->GetPacketFeedbackInfo(1);
	auto f12 = parsed->GetPacketFeedbackInfo(2);
	EXPECT_TRUE(f10->_received);
	EXPECT_TRUE(f11->_received);
	EXPECT_TRUE(f12->_received);
	EXPECT_EQ(f11->_received_delta, 24);
	EXPECT_EQ(f12->_delta_size, 2);
	EXPECT_EQ(f12->_received_delta, -8);
	EXPECT_EQ(f11->_arrival_time_ms - f10->_arrival_time_ms, 6);
	EXPECT_EQ(f12->_arrival_time_ms - f10->_arrival_time_ms, 4);
}

TEST(RtcpTransportCcFeedbackGenerator, HandlesSequenceNumberWraparoundAndReorder)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(65534, 1), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(65535, 2), t0 + std::chrono::milliseconds(12)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1, 4), t0 + std::chrono::milliseconds(16)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(0, 3), t0 + std::chrono::milliseconds(18)));

	auto pkt1 = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120));
	auto parsed1 = ParseFeedbackPacket(pkt1);
	ASSERT_NE(parsed1, nullptr);
	EXPECT_EQ(parsed1->GetBaseSequenceNumber(), 65534);
	ASSERT_EQ(parsed1->GetPacketStatusCount(), 4);
	for (uint16_t i = 0; i < 4; ++i)
	{
		EXPECT_TRUE(parsed1->GetPacketFeedbackInfo(i)->_received);
	}

	// Next window continues cleanly at seq 2
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(2, 5), t0 + std::chrono::milliseconds(130)));
	auto pkt2 = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(250));
	auto parsed2 = ParseFeedbackPacket(pkt2);
	ASSERT_NE(parsed2, nullptr);
	EXPECT_EQ(parsed2->GetBaseSequenceNumber(), 2);
	EXPECT_EQ(parsed2->GetPacketStatusCount(), 1);
}

TEST(RtcpTransportCcFeedbackGenerator, NoCumulativeQuantizationDrift)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	// 20 packets spaced 200us apart (total spread = 3800us = 15.2 ticks of 250us).
	// Naive per-packet truncation (200/250 == 0) would lose all 3800us and report 0ms!
	for (uint16_t i = 0; i < 20; ++i)
	{
		ASSERT_TRUE(gen.AddReceivedRtpPacket(
			MakeTwccPacket(100 + i, 100 + i),
			t0 + std::chrono::microseconds(10000 + i * 200)));
	}

	auto pkt = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120));
	auto parsed = ParseFeedbackPacket(pkt);
	ASSERT_NE(parsed, nullptr);
	ASSERT_EQ(parsed->GetPacketStatusCount(), 20);

	int64_t total_delta_ticks = 0;
	for (uint16_t i = 1; i < 20; ++i)
	{
		total_delta_ticks += parsed->GetPacketFeedbackInfo(i)->_received_delta;
	}
	int64_t reported_spread_us = total_delta_ticks * 250;
	EXPECT_NEAR(static_cast<double>(reported_spread_us), 3800.0, 250.0);
}

TEST(RtcpTransportCcFeedbackGenerator, LatePacketWithinHistoryWindowAcknowledgedWithoutFalseLoss)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(10, 10), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(12, 12), t0 + std::chrono::milliseconds(15)));
	auto pkt1 = ParseFeedbackPacket(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120)));
	ASSERT_NE(pkt1, nullptr);
	EXPECT_EQ(pkt1->GetBaseSequenceNumber(), 10);
	ASSERT_EQ(pkt1->GetPacketStatusCount(), 3);
	EXPECT_FALSE(pkt1->GetPacketFeedbackInfo(1)->_received);

	// Late seq 11 arrives within bounded history window: acknowledged without marking seq 12 as lost.
	EXPECT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(11, 11), t0 + std::chrono::milliseconds(125)));
	// Duplicate of already-acknowledged seq 12 must be ignored.
	EXPECT_FALSE(gen.AddReceivedRtpPacket(MakeTwccPacket(12, 12), t0 + std::chrono::milliseconds(126)));

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(13, 13), t0 + std::chrono::milliseconds(130)));
	auto pkt2 = ParseFeedbackPacket(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(240)));
	ASSERT_NE(pkt2, nullptr);
	EXPECT_EQ(pkt2->GetBaseSequenceNumber(), 11);
	ASSERT_EQ(pkt2->GetPacketStatusCount(), 3);
	EXPECT_TRUE(pkt2->GetPacketFeedbackInfo(0)->_received);  // 11
	EXPECT_TRUE(pkt2->GetPacketFeedbackInfo(1)->_received);  // 12 preserved from recent history
	EXPECT_TRUE(pkt2->GetPacketFeedbackInfo(2)->_received);  // 13
}

TEST(RtcpTransportCcFeedbackGenerator, VeryOldOutlierDoesNotCorruptNextWindow)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1000, 1000), t0 + std::chrono::milliseconds(10)));
	ASSERT_NE(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120)), nullptr);

	// Single ancient outlier 500 packets behind (> LATE_PACKET_WINDOW): ignored.
	EXPECT_FALSE(gen.AddReceivedRtpPacket(MakeTwccPacket(500, 500), t0 + std::chrono::milliseconds(125)));

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1001, 1001), t0 + std::chrono::milliseconds(130)));
	auto pkt2 = ParseFeedbackPacket(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(240)));
	ASSERT_NE(pkt2, nullptr);
	EXPECT_EQ(pkt2->GetBaseSequenceNumber(), 1001);
	EXPECT_EQ(pkt2->GetPacketStatusCount(), 1);
}

TEST(RtcpTransportCcFeedbackGenerator, StartupReorderingZeroBefore65535)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	// First packet is seq 0, followed by reordered predecessor seq 65535.
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(0, 10), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(65535, 9), t0 + std::chrono::milliseconds(14)));

	auto pkt = ParseFeedbackPacket(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120)));
	ASSERT_NE(pkt, nullptr);
	EXPECT_EQ(pkt->GetBaseSequenceNumber(), 65535);
	ASSERT_EQ(pkt->GetPacketStatusCount(), 2);
	EXPECT_TRUE(pkt->GetPacketFeedbackInfo(0)->_received);
	EXPECT_TRUE(pkt->GetPacketFeedbackInfo(1)->_received);
	EXPECT_EQ(pkt->GetPacketFeedbackInfo(1)->_received_delta, -16);  // -4ms
}

TEST(RtcpTransportCcFeedbackGenerator, HandlesSequenceJumpGreaterThanHalf16BitSpace)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(100, 100), t0 + std::chrono::milliseconds(10)));
	ASSERT_NE(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(120)), nullptr);

	// Jump by 40,000 (> 32767): first packet records discontinuity candidate, second confirms and resyncs.
	EXPECT_FALSE(gen.AddReceivedRtpPacket(MakeTwccPacket(40100, 1), t0 + std::chrono::milliseconds(130)));
	EXPECT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(40101, 2), t0 + std::chrono::milliseconds(135)));

	auto pkt = ParseFeedbackPacket(gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::milliseconds(250)));
	ASSERT_NE(pkt, nullptr);
	EXPECT_EQ(pkt->GetBaseSequenceNumber(), 40100);
	ASSERT_EQ(pkt->GetPacketStatusCount(), 2);
	EXPECT_TRUE(pkt->GetPacketFeedbackInfo(0)->_received);
	EXPECT_TRUE(pkt->GetPacketFeedbackInfo(1)->_received);
}

TEST(RtcpTransportCcFeedbackGenerator, FlushesEarlyWhenSufficientPacketsArrive)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, /*max_packets_per_feedback=*/10, t0);

	for (uint16_t i = 0; i < 9; ++i)
	{
		ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(i, i), t0 + std::chrono::milliseconds(1)));
	}
	// Interval hasn't elapsed and only 9 packets accumulated
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(100000, t0 + std::chrono::milliseconds(2)), nullptr);

	// 10th packet hits the packet threshold -> immediate flush
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(9, 9), t0 + std::chrono::milliseconds(2)));
	auto pkt = gen.GenerateTransportCcMessageIfElapsed(100000, t0 + std::chrono::milliseconds(2));
	auto parsed = ParseFeedbackPacket(pkt);
	ASSERT_NE(parsed, nullptr);
	EXPECT_EQ(parsed->GetPacketStatusCount(), 10);
}

TEST(RtcpTransportCcFeedbackGenerator, SplitsDeltaExceedingInt16Range)
{
	const TimePoint t0 = TimePoint{} + std::chrono::seconds(10);
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc, 100, t0);

	// 10 seconds apart (> 8.19175s int16 max delta): must split into two feedback packets cleanly.
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(50, 50), t0 + std::chrono::seconds(1)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(51, 51), t0 + std::chrono::seconds(11)));

	auto pkt1 = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::seconds(11));
	auto parsed1 = ParseFeedbackPacket(pkt1);
	ASSERT_NE(parsed1, nullptr);
	EXPECT_EQ(parsed1->GetBaseSequenceNumber(), 50);
	EXPECT_EQ(parsed1->GetPacketStatusCount(), 1);

	// Split remainder drains immediately even with a non-zero interval at the same timestamp.
	auto pkt2 = gen.GenerateTransportCcMessageIfElapsed(100, t0 + std::chrono::seconds(11));
	auto parsed2 = ParseFeedbackPacket(pkt2);
	ASSERT_NE(parsed2, nullptr);
	EXPECT_EQ(parsed2->GetBaseSequenceNumber(), 51);
	EXPECT_EQ(parsed2->GetPacketStatusCount(), 1);
}

TEST(RtcpTransportCcFeedbackGenerator, ParsesZeroAlignedPacketWithoutPaddingBit)
{
	// Construct a valid 1-packet TWCC payload with 1 trailing zero-alignment byte and P=0.
	// Header(4) + SenderSSRC(4) + MediaSSRC(4) + BaseSeq(2) + Count(2) + RefTime(3) + FbCnt(1)
	// + 1 Chunk(2) + 1 Delta(1) + 1 ZeroPad(1) = 24 bytes (length field = 5).
	const uint8_t wire[24] = {
		0x8F, 0xCD, 0x00, 0x05,  // V=2, P=0, FMT=15, PT=205, length=5 (6*4 = 24 bytes)
		0x11, 0x11, 0x11, 0x11,  // sender ssrc
		0xDE, 0xAD, 0xBE, 0xEF,  // media ssrc
		0x00, 0x2A, 0x00, 0x01,  // base_seq=42, status_count=1
		0x00, 0x00, 0x10, 0x03,  // ref_time=16, fb_pkt_count=3
		0x20, 0x01,              // run-length chunk: symbol=1 (small delta), run=1
		0x08,                    // recv_delta = 8 (2ms)
		0x00                     // 32-bit alignment zero byte (P=0)
	};

	RtcpPacket rtcp;
	size_t block_size = 0;
	ASSERT_TRUE(rtcp.Parse(wire, sizeof(wire), block_size));
	EXPECT_EQ(block_size, sizeof(wire));

	TransportCc parsed;
	ASSERT_TRUE(parsed.Parse(rtcp));
	EXPECT_EQ(parsed.GetBaseSequenceNumber(), 42);
	EXPECT_EQ(parsed.GetPacketStatusCount(), 1);
	EXPECT_EQ(parsed.GetFeedbackPacketCount(), 3);
	ASSERT_NE(parsed.GetPacketFeedbackInfo(0), nullptr);
	EXPECT_TRUE(parsed.GetPacketFeedbackInfo(0)->_received);
	EXPECT_EQ(parsed.GetPacketFeedbackInfo(0)->_received_delta, 8);
}

TEST(RtcpTransportCcFeedbackGenerator, RejectsZeroLengthRunChunk)
{
	const uint8_t wire[24] = {
		0x8F, 0xCD, 0x00, 0x05,
		0x11, 0x11, 0x11, 0x11,
		0xDE, 0xAD, 0xBE, 0xEF,
		0x00, 0x01, 0x00, 0x01,
		0x00, 0x00, 0x01, 0x00,
		0x20, 0x00,              // run-length chunk: symbol=1, run_length=0 (malformed!)
		0x00, 0x00
	};
	RtcpPacket rtcp;
	size_t block_size = 0;
	ASSERT_TRUE(rtcp.Parse(wire, sizeof(wire), block_size));
	TransportCc parsed;
	EXPECT_FALSE(parsed.Parse(rtcp));
}

TEST(RtcpTransportCcFeedbackGenerator, RejectsReservedSymbolInStatusChunks)
{
	// Run-length chunk with reserved symbol 3 (bits 0|11|run=1 -> 0x6001)
	const uint8_t wire_rle[24] = {
		0x8F, 0xCD, 0x00, 0x05,
		0x11, 0x11, 0x11, 0x11,
		0xDE, 0xAD, 0xBE, 0xEF,
		0x00, 0x01, 0x00, 0x01,
		0x00, 0x00, 0x01, 0x00,
		0x60, 0x01,
		0x00, 0x00
	};
	RtcpPacket rtcp_rle;
	size_t block_size = 0;
	ASSERT_TRUE(rtcp_rle.Parse(wire_rle, sizeof(wire_rle), block_size));
	TransportCc parsed_rle;
	EXPECT_FALSE(parsed_rle.Parse(rtcp_rle));

	// Two-bit status vector chunk with reserved symbol 3 (bits 11|11|00... -> 0xF000)
	const uint8_t wire_vec[24] = {
		0x8F, 0xCD, 0x00, 0x05,
		0x11, 0x11, 0x11, 0x11,
		0xDE, 0xAD, 0xBE, 0xEF,
		0x00, 0x01, 0x00, 0x01,
		0x00, 0x00, 0x01, 0x00,
		0xF0, 0x00,
		0x00, 0x00
	};
	RtcpPacket rtcp_vec;
	ASSERT_TRUE(rtcp_vec.Parse(wire_vec, sizeof(wire_vec), block_size));
	TransportCc parsed_vec;
	EXPECT_FALSE(parsed_vec.Parse(rtcp_vec));
}
