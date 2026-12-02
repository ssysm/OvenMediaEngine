//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "rtc_bandwidth_estimator.h"

#include <base/ovlibrary/byte_io.h>
#include <gtest/gtest.h>
#include <modules/rtp_rtcp/rtcp_info/remb.h>
#include <modules/rtp_rtcp/rtcp_info/transport_cc.h>
#include <modules/rtp_rtcp/rtcp_packet.h>
#include <modules/rtp_rtcp/rtp_packet.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
	class FakeObserver : public RtcBandwidthEstimatorObserver
	{
	public:
		void OnSignal(const std::shared_ptr<RtcBandwidthEstimatorSignal> &signal) override
		{
			if (signal != nullptr)
			{
				{
					std::lock_guard<std::mutex> lock(mutex);
					signals.push_back(signal->GetState());
				}
				if (on_signal_callback)
				{
					on_signal_callback(signal->GetState());
				}
			}
		}

		uint64_t GetCurrentBitrateBps() const override
		{
			return current_bitrate_bps.load(std::memory_order_relaxed);
		}

		uint64_t GetNextHigherBitrateBps() const override
		{
			return next_higher_bitrate_bps.load(std::memory_order_relaxed);
		}

		size_t CountSignals(RtcBandwidthEstimatorSignal::State state) const
		{
			std::lock_guard<std::mutex> lock(mutex);
			size_t count = 0;
			for (auto s : signals)
			{
				if (s == state)
				{
					count++;
				}
			}
			return count;
		}

		size_t TotalSignals() const
		{
			std::lock_guard<std::mutex> lock(mutex);
			return signals.size();
		}

		std::atomic<uint64_t> current_bitrate_bps{4000000};
		std::atomic<uint64_t> next_higher_bitrate_bps{0};
		mutable std::mutex mutex;
		std::vector<RtcBandwidthEstimatorSignal::State> signals;
		std::function<void(RtcBandwidthEstimatorSignal::State)> on_signal_callback;
	};

	// Builds a real RTCP TransportCc wire packet and parses it through TransportCc::Parse()
	// so every test exercises the real parser and cumulative delta decoding.
	std::shared_ptr<TransportCc> BuildParsedTransportCc(int32_t reference_time_24,
														uint8_t fb_count,
														uint16_t base_seq,
														const std::vector<std::pair<bool, int32_t>> &status_and_delta_ticks)
	{
		auto writer = std::make_shared<TransportCc>();
		writer->SetSenderSsrc(0x11111111);
		writer->SetMediaSsrc(0x22222222);
		writer->SetBaseSequenceNumber(base_seq);
		writer->SetReferenceTime(reference_time_24);
		writer->SetFeedbackPacketCount(fb_count);

		for (size_t i = 0; i < status_and_delta_ticks.size(); ++i)
		{
			const uint16_t seq	 = static_cast<uint16_t>(base_seq + i);
			const bool received	 = status_and_delta_ticks[i].first;
			const int32_t ticks	 = status_and_delta_ticks[i].second;
			uint8_t delta_size	 = 0;
			if (received)
			{
				delta_size = (ticks >= 0 && ticks <= 255) ? 1 : 2;
			}
			auto info = std::make_shared<TransportCc::PacketFeedbackInfo>(seq, received, delta_size, received ? ticks : 0);
			EXPECT_TRUE(writer->AddPacketFeedbackInfo(info));
		}

		RtcpPacket built;
		EXPECT_TRUE(built.Build(writer));
		auto wire = built.GetData();
		EXPECT_NE(wire, nullptr);
		if (wire == nullptr)
		{
			return nullptr;
		}

		RtcpPacket rtcp_pkt;
		size_t block_size = 0;
		EXPECT_TRUE(rtcp_pkt.Parse(wire->GetDataAs<uint8_t>(), wire->GetLength(), block_size));

		auto parsed = std::make_shared<TransportCc>();
		EXPECT_TRUE(parsed->Parse(rtcp_pkt));
		return parsed;
	}

	std::shared_ptr<REMB> BuildParsedRemb(uint64_t bitrate_bps)
	{
		uint8_t exp		  = 0;
		uint64_t mantissa = bitrate_bps;
		while (mantissa > 0x3FFFF)
		{
			mantissa >>= 1;
			exp++;
		}

		std::vector<uint8_t> raw(24, 0);
		raw[0] = 0x8F;	// V=2, P=0, FMT=15 (AFB)
		raw[1] = 206;	// PT=PSFB
		ByteWriter<uint16_t>::WriteBigEndian(&raw[2], 5);  // 24 / 4 - 1 = 5
		ByteWriter<uint32_t>::WriteBigEndian(&raw[4], 0x11111111);
		ByteWriter<uint32_t>::WriteBigEndian(&raw[8], 0x22222222);
		ByteWriter<uint32_t>::WriteBigEndian(&raw[12], 0x52454D42);	 // 'R','E','M','B'
		raw[16] = 1;												 // num_ssrc = 1
		const uint32_t br_field = (static_cast<uint32_t>(exp & 0x3F) << 18) | static_cast<uint32_t>(mantissa & 0x3FFFF);
		ByteWriter<uint24_t>::WriteBigEndian(&raw[17], br_field);
		ByteWriter<uint32_t>::WriteBigEndian(&raw[20], 0x22222222);

		RtcpPacket rtcp_pkt;
		size_t block_size = 0;
		EXPECT_TRUE(rtcp_pkt.Parse(raw.data(), raw.size(), block_size));
		auto remb = std::make_shared<REMB>();
		EXPECT_TRUE(remb->Parse(rtcp_pkt));
		return remb;
	}

	std::shared_ptr<RtpPacket> MakeRtp(uint32_t track_id, uint32_t timestamp, size_t payload_size, bool is_video = true)
	{
		auto pkt = std::make_shared<RtpPacket>();
		pkt->SetTrackId(track_id);
		pkt->SetVideoPacket(is_video);
		pkt->SetPayloadType(is_video ? 98 : 110);
		pkt->SetTimestamp(timestamp);
		std::vector<uint8_t> data(payload_size, 0xAA);
		pkt->SetPayload(data.data(), data.size());
		return pkt;
	}
}  // namespace

class RtcBandwidthEstimatorTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		now_ms	  = 100000;
		observer  = std::make_shared<FakeObserver>();
		estimator = RtcBandwidthEstimator::Create(observer);
		estimator->SetClockForTesting([this]() {
			return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms));
		});
	}

	// Sends a multi-packet video frame instantaneously at `now_ms`, then delivers a TWCC
	// feedback reporting the frame's packets arriving starting at `first_arrival_ms` with
	// `per_packet_spread_ms` between consecutive received packets.
	void SendAndAckFrame(uint32_t track_id,
						 uint32_t rtp_ts,
						 int num_packets,
						 size_t payload_size,
						 int64_t first_arrival_ms,
						 int64_t per_packet_spread_ms,
						 int lost_count = 0,
						 int64_t feedback_delay_ms = 20)
	{
		const uint16_t base_seq = next_wide_seq;
		for (int i = 0; i < num_packets; ++i)
		{
			auto pkt = MakeRtp(track_id, rtp_ts, payload_size, true);
			estimator->OnRtpSent(next_wide_seq++, pkt, false);
		}

		now_ms += feedback_delay_ms;

		// Encode arrival times via reference_time = floor(first_arrival_ms / 64) and cumulative 250us deltas
		const int32_t ref_24 = static_cast<int32_t>(first_arrival_ms / 64);
		int64_t prev_ticks	 = static_cast<int64_t>(ref_24) * 64 * 4;
		std::vector<std::pair<bool, int32_t>> reports;
		reports.reserve(num_packets);
		for (int i = 0; i < num_packets; ++i)
		{
			const bool received = (i >= lost_count);
			if (received)
			{
				const int64_t target_ticks = (first_arrival_ms + static_cast<int64_t>(i) * per_packet_spread_ms) * 4;
				reports.emplace_back(true, static_cast<int32_t>(target_ticks - prev_ticks));
				prev_ticks = target_ticks;
			}
			else
			{
				reports.emplace_back(false, 0);
			}
		}

		auto tcc = BuildParsedTransportCc(ref_24, fb_count++, base_seq, reports);
		ASSERT_NE(tcc, nullptr);
		estimator->OnTransportCc(tcc);
	}

	int64_t now_ms			= 100000;
	uint16_t next_wide_seq	= 1;
	uint8_t fb_count		= 0;
	std::shared_ptr<FakeObserver> observer;
	std::shared_ptr<RtcBandwidthEstimator> estimator;
};

// Packet trains spread by a bottleneck produce an accurate capacity estimate,
// while audio/RTX traffic does not pollute frame stats.
TEST_F(RtcBandwidthEstimatorTest, PacketTrainMeasuresBottleneckCapacity)
{
	// 6 packets * ~1012 bytes each (12-byte RTP header + 1000-byte payload).
	// After the first packet, 5 packets = 5060 bytes arrive over 5 * 2ms = 10ms -> ~4.048 Mbps.
	const int64_t base_arrival = 64000;
	for (int f = 0; f < 5; ++f)
	{
		SendAndAckFrame(1, static_cast<uint32_t>(1000 + f * 3000), 6, 1000, base_arrival + f * 50, 2, 0, 30);
		now_ms += 20;
	}

	// ProcessTransportCc keeps the latest frame open, so 4 completed frames have been sampled.
	const double cap_bps = estimator->GetLinkCapacityBps();
	EXPECT_GT(cap_bps, 3.5e6);
	EXPECT_LT(cap_bps, 4.6e6);
	EXPECT_EQ(estimator->GetBaseRttMs(), 30);
}

// Fast link whose packet trains arrive within <= 3 ms spread reports a real lower-bound capacity
// (>= measured rate, never a synthetic 10 Gbps) and upgrades when that lower bound supports the next rung.
TEST_F(RtcBandwidthEstimatorTest, UpgradesWhenFastLinkHasUpgradeHeadroom)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 4000000;

	// 5 packets * 1012 bytes -> 4048 bytes over 3 ms minimum spread = ~10.79 Mbps lower bound (>= 4 * 1.7 = 6.8 Mbps).
	const int64_t base_arrival = 64000;
	for (int f = 0; f < 4; ++f)
	{
		SendAndAckFrame(1, static_cast<uint32_t>(1000 + f * 3000), 5, 1000, base_arrival + f * 40, 0, 0, 20);
		now_ms += 20;
	}

	const double cap_bps = estimator->GetLinkCapacityBps();
	EXPECT_GT(cap_bps, 9.0e6);
	EXPECT_LT(cap_bps, 20.0e6);	 // Must NOT inject a synthetic 10 Gbps sample
	EXPECT_GE(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), 1u);
}

// Sustained congestion (capacity below 1.5x current bitrate for >= 500ms, or >10% loss) triggers OverUse.
TEST_F(RtcBandwidthEstimatorTest, DowngradesOnSustainedCongestionAndRespectsCooldown)
{
	observer->current_bitrate_bps	  = 5000000;
	observer->next_higher_bitrate_bps = 0;

	// Link capacity ~2 Mbps (5 * 1012 bytes over 20 ms = 2.024 Mbps) < 1.5 * 5 Mbps.
	const int64_t base_arrival = 64000;
	for (int f = 0; f < 20; ++f)
	{
		SendAndAckFrame(1, static_cast<uint32_t>(1000 + f * 3000), 6, 1000, base_arrival + f * 50, 4, 0, 30);
		now_ms += 20;
	}

	// OverUse fires after >= 500 ms, and cooldown (2000 ms) prevents firing on every frame.
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);
}

// REMB is ignored while TWCC feedback is actively flowing (< 2000 ms old), and resumes once TWCC stops.
TEST_F(RtcBandwidthEstimatorTest, IgnoresRembWhileTwccFlowsThenFallsBackWhenStale)
{
	observer->current_bitrate_bps	  = 4000000;
	observer->next_higher_bitrate_bps = 6000000;

	// Receive fresh TWCC feedback on a fast link (no OverUse).
	SendAndAckFrame(1, 1000, 5, 1000, 64000, 0, 0, 20);
	SendAndAckFrame(1, 4000, 5, 1000, 64040, 0, 0, 20);
	const size_t signals_before_remb = observer->signals.size();

	// Chrome sends bogus low REMB (200 kbps) alongside TWCC for 1.5 s -> must be ignored completely.
	auto low_remb = BuildParsedRemb(200000);
	ASSERT_NE(low_remb, nullptr);
	for (int i = 0; i < 10; ++i)
	{
		now_ms += 100;
		estimator->OnRemb(low_remb);
	}
	EXPECT_EQ(observer->signals.size(), signals_before_remb);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);

	// Advance past kTransportCcFreshMs (2000 ms) without TWCC -> REMB fallback activates and detects OverUse.
	now_ms += 2500;
	for (int i = 0; i < 8; ++i)
	{
		estimator->OnRemb(low_remb);
		now_ms += 100;
	}
	EXPECT_GE(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);
}

// 24-bit signed reference_time wraparound (0x7FFFFF -> 0x800000 and 0xFFFFFF -> 0x000000)
// through real TransportCc::Parse() must unwrap continuously with no 12.4-day backward jump.
TEST_F(RtcBandwidthEstimatorTest, Unwraps24BitSignedReferenceTimeAcrossWrapBoundary)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 0;

	// Step right across 0x7FFFFF (+8388607) -> 0x800000 (-8388608 after 24-bit sign extension).
	// Each tick of reference_time is 64 ms. Send 1 frame per 64 ms (5 packets, 1000-byte payload,
	// 2 ms spread -> ~16 Mbps capacity, 0 ms queue growth).
	const std::vector<int32_t> refs = {
		0x7FFFFC,
		0x7FFFFD,
		0x7FFFFE,
		0x7FFFFF,
		static_cast<int32_t>(0xFF800000),  // 0x800000 sign-extended (-8388608)
		static_cast<int32_t>(0xFF800001),
		static_cast<int32_t>(0xFF800002),
		static_cast<int32_t>(0xFF800003),
		static_cast<int32_t>(0xFF800004),
		static_cast<int32_t>(0xFF800005),
		static_cast<int32_t>(0xFF800006),
		static_cast<int32_t>(0xFF800007),
		static_cast<int32_t>(0xFF800008),
		static_cast<int32_t>(0xFF800009),
	};

	for (size_t idx = 0; idx < refs.size(); ++idx)
	{
		const uint16_t base_seq = next_wide_seq;
		for (int p = 0; p < 5; ++p)
		{
			auto pkt = MakeRtp(1, static_cast<uint32_t>(1000 + idx * 5760), 1000, true);
			estimator->OnRtpSent(next_wide_seq++, pkt, false);
		}

		// 5 packets arriving at reference_time + 0, 2, 4, 6, 8 ms (8 ticks of 250us each).
		std::vector<std::pair<bool, int32_t>> reports = {
			{true, 0},
			{true, 8},
			{true, 8},
			{true, 8},
			{true, 8},
		};
		auto tcc = BuildParsedTransportCc(refs[idx], fb_count++, base_seq, reports);
		ASSERT_NE(tcc, nullptr);
		if (idx == 4)
		{
			// Confirm the parsed raw wire packet truly wrapped negative at 0x800000 (-8388608).
			EXPECT_EQ(tcc->GetReferenceTime(), -8388608);
			EXPECT_LT(tcc->GetPacketFeedbackInfo(0)->_arrival_time_ms, 0);
		}
		estimator->OnTransportCc(tcc);
		now_ms += 64;
	}

	// If reference_time had NOT been unwrapped, arrival_time_ms would have jumped by -1,073,741,824 ms,
	// poisoning _one_way_delays / _queue_delay_ms / _queue_growth and triggering false OverUse.
	EXPECT_LE(estimator->GetQueueDelayMs(), 2);
	EXPECT_GE(estimator->GetQueueDelayMs(), 0);
	EXPECT_NEAR(estimator->GetQueueGrowth(), 0.0, 0.05);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
	EXPECT_GT(estimator->GetLinkCapacityBps(), 3.0e6);

	// Also verify the 0xFFFFFF (-1) -> 0x000000 (0) boundary remains continuous in the same stream.
	// Jump cleanly within < 2^23 ticks? Start a fresh estimator near 0xFFFFFF to test that boundary too.
	auto obs2 = std::make_shared<FakeObserver>();
	obs2->current_bitrate_bps = 2000000;
	auto est2 = RtcBandwidthEstimator::Create(obs2);
	int64_t t2 = 200000;
	est2->SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(t2)); });

	uint16_t seq2 = 1;
	uint8_t fb2	  = 0;
	const std::vector<int32_t> refs2 = {-2, -1, 0, 1, 2};
	for (size_t idx = 0; idx < refs2.size(); ++idx)
	{
		const uint16_t base = seq2;
		for (int p = 0; p < 5; ++p)
		{
			est2->OnRtpSent(seq2++, MakeRtp(1, static_cast<uint32_t>(1000 + idx * 5760), 1000, true), false);
		}
		auto tcc = BuildParsedTransportCc(refs2[idx], fb2++, base, {{true, 0}, {true, 8}, {true, 8}, {true, 8}, {true, 8}});
		ASSERT_NE(tcc, nullptr);
		est2->OnTransportCc(tcc);
		t2 += 64;
	}
	EXPECT_LE(est2->GetQueueDelayMs(), 2);
	EXPECT_EQ(obs2->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
}

// RTX packets are counted in packet-train arrivals (interleaved traffic) without polluting
// the original video frame's delay/loss statistics.
TEST_F(RtcBandwidthEstimatorTest, RtxPacketsExcludedFromFrameStats)
{
	// Frame 1 sent at t=100000, acked cleanly at arrival=64000.
	SendAndAckFrame(1, 1000, 5, 1000, 64000, 2, 0, 20);
	now_ms += 20;

	// Send an RTX packet for the old timestamp 1000 an RTT later (is_rtx = true).
	const uint16_t rtx_seq = next_wide_seq++;
	auto rtx_pkt		   = MakeRtp(1, 1000, 1000, true);
	estimator->OnRtpSent(rtx_seq, rtx_pkt, true);

	// Frame 2 sent at t=100040, acked along with the RTX packet in the same TWCC feedback.
	for (int p = 0; p < 5; ++p)
	{
		estimator->OnRtpSent(next_wide_seq++, MakeRtp(1, 4000, 1000, true), false);
	}
	now_ms += 20;

	// RTX arrives at 64040, frame 2 arrives at 64042..64050.
	auto tcc = BuildParsedTransportCc(1000, fb_count++, rtx_seq, {
																	{true, 40 * 4},
																	{true, 2 * 4},
																	{true, 2 * 4},
																	{true, 2 * 4},
																	{true, 2 * 4},
																	{true, 2 * 4},
																});
	ASSERT_NE(tcc, nullptr);
	estimator->OnTransportCc(tcc);

	// Frame 3 closes frame 2.
	now_ms += 20;
	SendAndAckFrame(1, 7000, 5, 1000, 64080, 2, 0, 20);

	// Queue delay remains near 0 (RTX did not re-open old frame 1 with huge spread).
	EXPECT_LE(estimator->GetQueueDelayMs(), 10);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
}

// Finding 1: A pre-wrap TWCC report arriving AFTER a post-wrap TWCC report with a video frame
// split across both must unwrap continuously, hold the split frame until complete within the
// reorder window, finalize each frame once in send order, and ignore duplicate reports.
TEST_F(RtcBandwidthEstimatorTest, OutOfOrderPreWrapReportAfterPostWrapFinalizesSplitFrameOnceInSendOrder)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 0;

	// Frame A (6 packets, seq 10..15, sent at t=100000) and Frame B (5 packets, seq 16..20, sent at t=100064).
	next_wide_seq = 10;
	for (int p = 0; p < 6; ++p)
	{
		estimator->OnRtpSent(next_wide_seq++, MakeRtp(1, 1000, 1000, true), false);
	}
	now_ms += 64;
	for (int p = 0; p < 5; ++p)
	{
		estimator->OnRtpSent(next_wide_seq++, MakeRtp(1, 4000, 1000, true), false);
	}

	// Deliver post-wrap report FIRST (ref = 0x800000 -> signed -8388608), covering seq 13..20:
	// Frame A's second half (seq 13..15 at +2, +4, +6 ms) and Frame B (seq 16..20 at +60, +62, +64, +66, +68 ms).
	auto post_wrap = BuildParsedTransportCc(
		static_cast<int32_t>(0xFF800000),
		fb_count++,
		13,
		{
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 54 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
		});
	ASSERT_NE(post_wrap, nullptr);
	ASSERT_EQ(post_wrap->GetReferenceTime(), -8388608);

	now_ms += 20;
	estimator->OnTransportCc(post_wrap);

	// Frame A is incomplete (only 3 of 6 sent packets reported) and within reorder window -> NOT finalized yet!
	EXPECT_EQ(observer->TotalSignals(), 0u);
	EXPECT_FALSE(estimator->GetCongestionSnapshot().valid);

	// Now deliver the late pre-wrap report SECOND (ref = 0x7FFFFF -> +8388607), covering seq 10..12:
	// Frame A's first half arriving at ref + 60, +62, +64 ms (= 0x800000 - 4, -2, 0 ms).
	auto pre_wrap = BuildParsedTransportCc(
		0x7FFFFF,
		fb_count++,
		10,
		{
			{true, 60 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
		});
	ASSERT_NE(pre_wrap, nullptr);
	ASSERT_EQ(pre_wrap->GetReferenceTime(), 0x7FFFFF);

	estimator->OnTransportCc(pre_wrap);

	// Frame A is now complete (all 6 packets, continuous 10 ms spread) and finalized ONCE,
	// while Frame B remains open (tracked as newest by send time, NOT overwritten by late Frame A).
	EXPECT_EQ(observer->TotalSignals(), 1u);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
	const auto snap_after_a = estimator->GetCongestionSnapshot();
	EXPECT_TRUE(snap_after_a.valid);
	EXPECT_EQ(snap_after_a.sample_send_ms, 100000);
	EXPECT_EQ(snap_after_a.queue_delay_ms, 0);

	// Re-delivering the pre-wrap report as a duplicate must be completely ignored (Frame A not
	// re-finalized and Frame B not prematurely closed).
	estimator->OnTransportCc(pre_wrap);
	EXPECT_EQ(observer->TotalSignals(), 1u);
	EXPECT_EQ(estimator->GetCongestionSnapshot().sample_send_ms, 100000);

	// Now send and ack Frame C (ts=7000, sent at t=100128) -> Frame B finalizes ONCE in send order.
	now_ms = 100128;
	const uint16_t base_c = next_wide_seq;
	for (int p = 0; p < 5; ++p)
	{
		estimator->OnRtpSent(next_wide_seq++, MakeRtp(1, 7000, 1000, true), false);
	}
	now_ms += 20;
	auto post_wrap_c = BuildParsedTransportCc(
		static_cast<int32_t>(0xFF800002),
		fb_count++,
		base_c,
		{
			{true, 0},
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
			{true, 2 * 4},
		});
	ASSERT_NE(post_wrap_c, nullptr);
	estimator->OnTransportCc(post_wrap_c);

	EXPECT_EQ(observer->TotalSignals(), 2u);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
	const auto snap_after_b = estimator->GetCongestionSnapshot();
	EXPECT_EQ(snap_after_b.sample_send_ms, 100064);
	EXPECT_LE(snap_after_b.queue_delay_ms, 2);
	// Both Frame A (5060 B / 10 ms = 4.05 Mbps) and Frame B (4048 B / 8 ms = 4.05 Mbps) measured cleanly.
	EXPECT_GT(snap_after_b.link_capacity_bps, 3.5e6);
	EXPECT_LT(snap_after_b.link_capacity_bps, 4.6e6);
}

// Finding 2: Concurrent TWCC, REMB, RTP sends, reads, re-entrant observer callbacks, and Release()
// must serialize cleanly without deadlocking or racing.
TEST_F(RtcBandwidthEstimatorTest, ConcurrentFeedbackAndReentrantObserverCallbacksDoNotDeadlock)
{
	// Use wall-clock steady_clock for concurrent multi-threaded access.
	estimator->SetClockForTesting(nullptr);
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 4000000;

	// Observer callback calls back into estimator methods (would deadlock if invoked under _state_mutex).
	std::atomic<uint64_t> callback_count{0};
	observer->on_signal_callback = [this, &callback_count](RtcBandwidthEstimatorSignal::State state) {
		callback_count.fetch_add(1, std::memory_order_relaxed);
		(void)estimator->GetLastSignal();
		(void)estimator->GetCongestionSnapshot();
		(void)estimator->GetBaseRttMs();
		if (state == RtcBandwidthEstimatorSignal::State::UnderUse)
		{
			estimator->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Upgrade);
		}
		else if (state == RtcBandwidthEstimatorSignal::State::OverUse)
		{
			estimator->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Downgrade);
		}
	};

	std::atomic<bool> stop{false};
	std::thread sender([&]() {
		uint16_t seq = 1;
		uint32_t ts	 = 1000;
		for (int f = 0; f < 60 && !stop.load(std::memory_order_relaxed); ++f)
		{
			const uint16_t base = seq;
			for (int p = 0; p < 5; ++p)
			{
				estimator->OnRtpSent(seq++, MakeRtp(1, ts, 1000, true), false);
			}
			ts += 3000;
			auto tcc = BuildParsedTransportCc(1000 + f, static_cast<uint8_t>(f), base,
											  {{true, 0}, {true, 4}, {true, 4}, {true, 4}, {true, 4}});
			if (tcc != nullptr)
			{
				estimator->OnTransportCc(tcc);
			}
		}
	});

	std::thread remb_thread([&]() {
		auto remb = BuildParsedRemb(1000000);
		for (int i = 0; i < 60 && !stop.load(std::memory_order_relaxed); ++i)
		{
			estimator->OnRemb(remb);
			(void)estimator->GetLastSignal();
			(void)estimator->GetCongestionSnapshot();
		}
	});

	sender.join();
	remb_thread.join();
	estimator->Release();
	EXPECT_EQ(estimator->GetLastSignal(), nullptr);
	EXPECT_GT(callback_count.load(std::memory_order_relaxed), 0u);
}

// Finding 3: A rejected upgrade request must NOT arm the failed-upgrade backoff timer.
TEST_F(RtcBandwidthEstimatorTest, RejectedSwitchRequestDoesNotArmFailedUpgradeBackoff)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 4000000;

	// Fast trains (~10.8 Mbps >= 4 * 1.7 = 6.8 Mbps) trigger UnderUse.
	int64_t arrival = 64000;
	uint32_t ts		= 1000;
	for (int f = 0; f < 4; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	ASSERT_GE(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), 1u);

	// Session rejects the upgrade (e.g., auto ABR off or already switching).
	estimator->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Upgrade);

	// Congestion occurs 1 s later (< kFailedUpgradeWindowMs = 5 s): must NOT arm 10 s backoff.
	now_ms += 1000;
	arrival += 1000;
	// 100% loss frame triggers immediate OverUse (> 10% loss).
	SendAndAckFrame(1, ts, 5, 1000, arrival, 2, 5, 20);
	ts += 3000;
	arrival += 40;
	now_ms += 20;
	// Close the lost frame with next frame.
	SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
	ts += 3000;
	arrival += 40;
	now_ms += 20;
	ASSERT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);

	// Drain EMA loss back below 1% while still in Cooldown (so no second OverUse fires),
	// then advance past kUpgradeQuietMs (3 s), still well below kInitialUpgradeBackoffMs (10 s).
	const size_t upgrades_before = observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse);
	for (int f = 0; f < 25; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	ASSERT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);

	now_ms += 2500;	 // total elapsed since OverUse = 1000 + 2500 = 3500 ms (> 3 s quiet, < 10 s backoff)
	arrival += 2500;
	for (int f = 0; f < 5; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}

	// Because the earlier upgrade was rejected (never committed), upgrade is allowed right after 3 s quiet!
	EXPECT_GT(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), upgrades_before);
}

// Finding 3: An upgrade waiting longer than kFailedUpgradeWindowMs (5 s) for a keyframe must start
// its failed-upgrade window at COMMIT time, not request time.
TEST_F(RtcBandwidthEstimatorTest, SwitchWaitingLongerThanFailedUpgradeWindowStartsBackoffAtCommit)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 4000000;

	int64_t arrival = 64000;
	uint32_t ts		= 1000;
	for (int f = 0; f < 4; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	const size_t upgrades_at_request = observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse);
	ASSERT_GE(upgrades_at_request, 1u);

	// Session accepts the upgrade request and waits 7 s (> 5 s failed-upgrade window) for a keyframe.
	estimator->OnRenditionSwitchRequested(RtcBandwidthEstimator::SwitchDirection::Upgrade);
	for (int s = 0; s < 7; ++s)
	{
		now_ms += 1000;
		arrival += 1000;
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	// While pending, no duplicate UnderUse signals may fire.
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), upgrades_at_request);

	// Keyframe arrives at t = +7 s and commits the switch!
	observer->current_bitrate_bps	  = 4000000;
	observer->next_higher_bitrate_bps = 6000000;
	estimator->OnRenditionSwitchCommitted(RtcBandwidthEstimator::SwitchDirection::Upgrade);

	// 2 s after commit (< 5 s from commit, even though 9 s from request), congestion hits -> downgrade!
	now_ms += 2000;
	arrival += 2000;
	SendAndAckFrame(2, ts, 5, 1000, arrival, 2, 5, 20);
	ts += 3000;
	arrival += 40;
	now_ms += 20;
	SendAndAckFrame(2, ts, 5, 1000, arrival, 0, 0, 20);
	ts += 3000;
	arrival += 40;
	now_ms += 20;
	ASSERT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);

	// Drop back to lower rung and commit downgrade.
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 4000000;
	estimator->OnRenditionSwitchCommitted(RtcBandwidthEstimator::SwitchDirection::Downgrade);

	// Wait 4 s (> 3 s quiet, < 10 s failed-upgrade backoff) with clean fast frames: MUST stay blocked!
	now_ms += 4000;
	arrival += 4000;
	for (int f = 0; f < 25; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), upgrades_at_request);

	// Advance past the 10 s failed-upgrade backoff: now upgrade is allowed again!
	now_ms += 7000;
	arrival += 7000;
	for (int f = 0; f < 5; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	EXPECT_GT(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), upgrades_at_request);
}

// Finding 3: Pending congestion debounce (500 ms) must block upgrades even when loss is 0% and
// capacity is high.
TEST_F(RtcBandwidthEstimatorTest, PendingCongestionDebounceBlocksUpgrade)
{
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 0;	// disable upgrade while priming trendline window

	// Prime 15 clean frames so trendline slope is active (requires kTrendWindowSize / 2 = 15).
	int64_t arrival = 64000;
	uint32_t ts		= 1000;
	for (int f = 0; f < 16; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	ASSERT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);

	// Now enable upgrade target (4 Mbps -> needs 6.8 Mbps; our fast trains measure ~10.8 Mbps),
	// and inject a standing delay jump (> 500 ms -> trend_slope = 1.0 > 0.4, 0% loss) for 200 ms (< 500 ms debounce).
	// Frame f=0 closes the last clean frame (which had 0 delay), so arm standing delay BEFORE enabling upgrade
	// on that boundary frame, then verify every frame during the 500 ms debounce window blocks UnderUse!
	arrival += 600;
	SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
	ts += 3000;
	now_ms += 20;

	observer->next_higher_bitrate_bps = 4000000;
	for (int f = 0; f < 5; ++f)
	{
		// Keep standing delay > 500 ms (trend_slope = 1.0) with 0% loss while total debounce elapsed < 500 ms.
		arrival += 50;
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		now_ms += 20;
	}

	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), 0u);
}

// Finding 4: Short and sender-paced trains act as lower bounds (>= measured_rate), never injecting
// synthetic 10 Gbps capacity that authorizes unsupported upgrades or causing false down-switches.
TEST_F(RtcBandwidthEstimatorTest, ShortAndSenderPacedTrainsDoNotAuthorizeUnsupportedUpgrades)
{
	// Part A: Short uncongested trains (5 * 1012 B -> 4048 B / 3 ms = ~10.8 Mbps lower bound)
	// must NOT authorize upgrading to a 10 Mbps rung (which requires 17 Mbps headroom).
	observer->current_bitrate_bps	  = 2000000;
	observer->next_higher_bitrate_bps = 10000000;

	int64_t arrival = 64000;
	uint32_t ts		= 1000;
	for (int f = 0; f < 5; ++f)
	{
		SendAndAckFrame(1, ts, 5, 1000, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 40;
		now_ms += 20;
	}
	EXPECT_LT(estimator->GetLinkCapacityBps(), 15.0e6);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), 0u);
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);

	// Part B: Sender-paced trains (sent over 20 ms, arriving over 20 ms -> ~1.6 Mbps lower bound
	// on a 2 Mbps current rung with a 4 Mbps next rung): must neither force a down-switch nor
	// authorize an unsupported upgrade.
	auto obs2 = std::make_shared<FakeObserver>();
	obs2->current_bitrate_bps	  = 2000000;
	obs2->next_higher_bitrate_bps = 4000000;
	auto est2					  = RtcBandwidthEstimator::Create(obs2);
	int64_t t2					  = 200000;
	est2->SetClockForTesting([&]() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(t2)); });

	uint16_t seq2 = 1;
	uint8_t fb2	  = 0;
	for (int f = 0; f < 15; ++f)
	{
		const uint16_t base = seq2;
		const uint32_t rts	= static_cast<uint32_t>(1000 + f * 4500);
		// Sender paces 5 packets 5 ms apart (send_spread_ms = 20 ms).
		for (int p = 0; p < 5; ++p)
		{
			est2->OnRtpSent(seq2++, MakeRtp(1, rts, 1000, true), false);
			if (p < 4)
			{
				t2 += 5;
			}
		}
		t2 += 20;
		// Packets arrive with the exact same 20 ms spread (no bottleneck stretch).
		const int64_t arr	 = 64000 + f * 70;
		const int32_t ref_24 = static_cast<int32_t>(arr / 64);
		int64_t prev_ticks	 = static_cast<int64_t>(ref_24) * 64 * 4;
		std::vector<std::pair<bool, int32_t>> reports;
		for (int p = 0; p < 5; ++p)
		{
			const int64_t target = (arr + p * 5) * 4;
			reports.emplace_back(true, static_cast<int32_t>(target - prev_ticks));
			prev_ticks = target;
		}
		auto tcc = BuildParsedTransportCc(ref_24, fb2++, base, reports);
		ASSERT_NE(tcc, nullptr);
		est2->OnTransportCc(tcc);
		t2 += 30;
	}
	EXPECT_LT(est2->GetLinkCapacityBps(), 3.0e6);
	EXPECT_EQ(obs2->CountSignals(RtcBandwidthEstimatorSignal::State::UnderUse), 0u);
	EXPECT_EQ(obs2->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);
}

// Finding 4: Continuously flowing TWCC with frames too small to produce qualifying capacity trains
// (< kMinTrainPackets) must NOT suppress REMB forever after the warmup window.
TEST_F(RtcBandwidthEstimatorTest, TwccWithoutQualifyingCapacityTrainsDoesNotSuppressRembForever)
{
	observer->current_bitrate_bps	  = 4000000;
	observer->next_higher_bitrate_bps = 6000000;

	auto low_remb = BuildParsedRemb(500000);
	ASSERT_NE(low_remb, nullptr);

	// Flow 2-packet frames (< kMinTrainPackets = 4 -> 0 capacity samples) continuously every 200 ms.
	int64_t arrival = 64000;
	uint32_t ts		= 1000;
	for (int i = 0; i < 10; ++i)
	{
		SendAndAckFrame(1, ts, 2, 500, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 200;
		now_ms += 180;
		estimator->OnRemb(low_remb);
	}
	// Still inside the 4 s warmup window -> bogus REMB was suppressed.
	EXPECT_EQ(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 0u);

	// Continue flowing 2-packet TWCC past the 4 s warmup window -> REMB fallback now activates!
	for (int i = 0; i < 20; ++i)
	{
		SendAndAckFrame(1, ts, 2, 500, arrival, 0, 0, 20);
		ts += 3000;
		arrival += 200;
		now_ms += 180;
		estimator->OnRemb(low_remb);
	}
	EXPECT_GE(observer->CountSignals(RtcBandwidthEstimatorSignal::State::OverUse), 1u);
}

// Findings 5, 6, 10: Fully lost frames count in CongestionSnapshot::recent_loss, base RTT expires
// after 30 s without fresh samples, and O(log N) prefix-sum arrival accounting includes interleaved
// traffic accurately.
TEST_F(RtcBandwidthEstimatorTest, FullyLostFramesCountInRecentLossAndBaseRttExpiresAfter30s)
{
	observer->current_bitrate_bps = 4000000;

	// Send 1 clean frame (5 packets), 1 fully lost frame (5 lost packets), and 1 closing frame.
	SendAndAckFrame(1, 1000, 5, 1000, 64000, 2, 0, 150);
	now_ms += 20;
	SendAndAckFrame(1, 4000, 5, 1000, 64040, 2, 5, 150);
	now_ms += 20;
	SendAndAckFrame(1, 7000, 5, 1000, 64080, 2, 0, 150);

	// 2 finalized frames: 5 received + 5 lost = 50% recent_loss!
	const auto snap = estimator->GetCongestionSnapshot();
	EXPECT_TRUE(snap.valid);
	EXPECT_NEAR(snap.recent_loss, 0.5, 0.01);
	EXPECT_EQ(estimator->GetBaseRttMs(), 150);

	// Advance > 30 s (kBaseRttWindowMs) without fresh RTT -> GetBaseRttMs() expires to 0.
	now_ms += 31000;
	EXPECT_EQ(estimator->GetBaseRttMs(), 0);
}
