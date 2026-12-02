//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: FramePacer dispatches frames in decode (push) order
//
//==============================================================================
#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "frame_pacer.h"

namespace
{
constexpr int64_t kTimebaseDen = 90000;
constexpr int64_t kFrameDuration = 1500;  // 60fps @ 90kHz

std::shared_ptr<MediaPacket> MakeVideoPacket(int64_t pts, int64_t dts, bool key)
{
	uint8_t payload[4] = {0x00, 0x00, 0x00, 0x01};
	return std::make_shared<MediaPacket>(cmn::MediaType::Video, 0, payload, sizeof(payload),
										 pts, dts, kFrameDuration,
										 key ? MediaPacketFlag::Key : MediaPacketFlag::NoFlag,
										 cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
}

class Collector
{
public:
	void Add(const std::shared_ptr<MediaPacket> &packet)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		_dts.push_back(packet->GetDts());
		_cv.notify_all();
	}

	std::vector<int64_t> WaitFor(size_t count)
	{
		std::unique_lock<std::mutex> lock(_mutex);
		_cv.wait_for(lock, std::chrono::seconds(5), [&] { return _dts.size() >= count; });
		return _dts;
	}

private:
	std::mutex _mutex;
	std::condition_variable _cv;
	std::vector<int64_t> _dts;
};

// IPBB... in decode order, as an x264/OBS source with B-frames delivers it.
// pts = display index, dts = decode index (shifted so dts <= pts).
std::vector<std::shared_ptr<MediaPacket>> MakeIPBBSequence(int groups)
{
	std::vector<std::shared_ptr<MediaPacket>> packets;
	int64_t decode_index = 0;
	// I0
	packets.push_back(MakeVideoPacket(2 * kFrameDuration, decode_index++ * kFrameDuration, true));
	for (int g = 0; g < groups; g++)
	{
		int64_t base = (g * 3 + 1);
		// P(base+2), B(base), B(base+1)
		packets.push_back(MakeVideoPacket((base + 2 + 2) * kFrameDuration, decode_index++ * kFrameDuration, false));
		packets.push_back(MakeVideoPacket((base + 0 + 2) * kFrameDuration, decode_index++ * kFrameDuration, false));
		packets.push_back(MakeVideoPacket((base + 1 + 2) * kFrameDuration, decode_index++ * kFrameDuration, false));
	}
	return packets;
}
}  // namespace

class FramePacerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		_scheduler = std::make_shared<ov::DelayQueue>("FramePacerTest");
		_scheduler->Start();
	}

	void TearDown() override
	{
		_scheduler->Stop();
	}

	std::shared_ptr<ov::DelayQueue> _scheduler;
};

// A burst of B-frame content (all pushed at once) must come out in decode order.
TEST_F(FramePacerTest, BFramesBurstDispatchInDecodeOrder)
{
	Collector collector;
	FramePacer pacer("test/burst", 1, kTimebaseDen, 20);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) { collector.Add(p); });

	auto packets = MakeIPBBSequence(10);
	std::vector<int64_t> expected;
	for (auto &p : packets)
	{
		expected.push_back(p->GetDts());
		pacer.Push(p, std::chrono::steady_clock::now());
	}

	EXPECT_EQ(collector.WaitFor(packets.size()), expected);
}

// Frames arriving in real time at their cadence must also stay in decode order.
TEST_F(FramePacerTest, BFramesRealtimeDispatchInDecodeOrder)
{
	Collector collector;
	FramePacer pacer("test/realtime", 1, kTimebaseDen, 20);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) { collector.Add(p); });

	auto packets = MakeIPBBSequence(10);
	std::vector<int64_t> expected;
	auto start = std::chrono::steady_clock::now();
	for (size_t i = 0; i < packets.size(); i++)
	{
		std::this_thread::sleep_until(start + std::chrono::microseconds(i * kFrameDuration * 1000000 / kTimebaseDen));
		expected.push_back(packets[i]->GetDts());
		pacer.Push(packets[i], std::chrono::steady_clock::now());
	}

	EXPECT_EQ(collector.WaitFor(packets.size()), expected);
}

// Without B-frames (pts == dts) pacing still delays by roughly the configured amount.
TEST_F(FramePacerTest, DispatchIsDelayedByPacerDelay)
{
	std::mutex mutex;
	std::condition_variable cv;
	std::chrono::steady_clock::time_point dispatched_at;
	bool dispatched = false;

	FramePacer pacer("test/delay", 1, kTimebaseDen, 50);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &) {
		std::lock_guard<std::mutex> lock(mutex);
		dispatched_at = std::chrono::steady_clock::now();
		dispatched	  = true;
		cv.notify_all();
	});

	auto pushed_at = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(0, 0, true), pushed_at);

	std::unique_lock<std::mutex> lock(mutex);
	ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return dispatched; }));
	auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(dispatched_at - pushed_at).count();
	EXPECT_GE(elapsed_ms, 40);
	EXPECT_LT(elapsed_ms, 500);
}

// A frame that arrives late (and the frames queued behind it) is held only for
// what is left of its delay, so it leaves on its DTS cadence: the source's
// arrival jitter is absorbed rather than passed on to the viewer.
TEST_F(FramePacerTest, LateFramesLeaveOnDtsCadence)
{
	constexpr int kFrames	   = 120;
	constexpr int kSteadyFrames = 40;  // on cadence, so the anchor calibrates first
	std::mutex mutex;
	std::vector<std::chrono::steady_clock::time_point> sent(kFrames);
	int sent_count = 0;
	std::condition_variable cv;

	FramePacer pacer("test/jitter", 1, kTimebaseDen, 50);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) {
		std::lock_guard<std::mutex> lock(mutex);
		sent[p->GetDts() / kFrameDuration] = std::chrono::steady_clock::now();
		sent_count++;
		cv.notify_all();
	});

	auto frame_time = [](int i) { return std::chrono::microseconds(i * kFrameDuration * 1000000 / kTimebaseDen); };
	auto start		= std::chrono::steady_clock::now();
	auto arrival	= start;
	for (int i = 0; i < kFrames; i++)
	{
		// Every 8th frame after the steady part is 30 ms late; the frames behind
		// it can't overtake it, so they arrive in a burst with it.
		auto late = (i >= kSteadyFrames && i % 8 == 0) ? std::chrono::milliseconds(30) : std::chrono::milliseconds(0);
		arrival	  = std::max(arrival, start + frame_time(i) + late);
		std::this_thread::sleep_until(arrival);
		pacer.Push(MakeVideoPacket(i * kFrameDuration, i * kFrameDuration, i == 0), std::chrono::steady_clock::now());
	}

	std::unique_lock<std::mutex> lock(mutex);
	ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return sent_count == kFrames; }));
	int64_t lo = INT64_MAX, hi = INT64_MIN;
	for (int i = kSteadyFrames; i < kFrames; i++)
	{
		auto offset_ms = std::chrono::duration_cast<std::chrono::milliseconds>(sent[i] - (start + frame_time(i))).count();
		lo			   = std::min(lo, offset_ms);
		hi			   = std::max(hi, offset_ms);
	}
	// Released at arrival + 50 ms, the late frames would trail by 30 ms
	EXPECT_LT(hi - lo, 15) << "send offset vs DTS ranges " << lo << ".." << hi << " ms";
}

// Delayed submission (arrival_time captured earlier than Push()) must compute
// the DelayQueue wait relative to now, rather than adding a full delay on top
// of the submission lag.
TEST_F(FramePacerTest, DelayedSubmissionDoesNotDoubleDelay)
{
	std::mutex mutex;
	std::condition_variable cv;
	std::chrono::steady_clock::time_point dispatched_at;
	bool dispatched = false;

	FramePacer pacer("test/delayed_submit", 1, kTimebaseDen, 100);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &) {
		std::lock_guard<std::mutex> lock(mutex);
		dispatched_at = std::chrono::steady_clock::now();
		dispatched	  = true;
		cv.notify_all();
	});

	const auto arrival_time = std::chrono::steady_clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	const auto push_time = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(0, 0, true), arrival_time);

	std::unique_lock<std::mutex> lock(mutex);
	ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return dispatched; }));

	const auto from_arrival_ms = std::chrono::duration_cast<std::chrono::milliseconds>(dispatched_at - arrival_time).count();
	const auto from_push_ms	   = std::chrono::duration_cast<std::chrono::milliseconds>(dispatched_at - push_time).count();
	EXPECT_GE(from_arrival_ms, 90);
	EXPECT_LT(from_arrival_ms, 150);
	// Without absolute-deadline submission adjustment, from_push_ms would be >= 100ms.
	EXPECT_LT(from_push_ms, 80);
}

// When AdaptiveDelayController shrinks while an earlier frame is still pending,
// a later frame must not inherit the earlier frame's longer timer, and frames
// must still dispatch in decode order.
TEST_F(FramePacerTest, ShrinkingAdaptiveDelayDoesNotInheritLongerTimer)
{
	auto controller = std::make_shared<AdaptiveDelayController>("test/shrink", 0, 1000);

	// First RecordSample initializes _last_recompute; after 500ms, 30 high-lateness
	// samples raise current delay immediately to 1000ms.
	controller->RecordSample(0, 1000);
	for (int i = 0; i < 29; ++i)
	{
		controller->RecordSample(0, 1000);
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(510));
	controller->RecordSample(0, 1000);
	ASSERT_EQ(controller->GetCurrentDelayMs(), 1000);

	// Flood window with 0ms samples so p99 drops to 0ms on the next recompute (>500ms later).
	for (int i = 0; i < 3500; ++i)
	{
		controller->RecordSample(0, 0);
	}

	std::mutex mutex;
	std::condition_variable cv;
	struct Event
	{
		int64_t dts;
		std::chrono::steady_clock::time_point sent_at;
	};
	std::vector<Event> events;

	FramePacer pacer("test/shrink", 1, kTimebaseDen, 0);
	pacer.SetAdaptiveController(controller);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) {
		std::lock_guard<std::mutex> lock(mutex);
		events.push_back({p->GetDts(), std::chrono::steady_clock::now()});
		cv.notify_all();
	});

	// Wait until just before the 500ms recompute boundary, then push F1 at 1000ms delay.
	std::this_thread::sleep_for(std::chrono::milliseconds(460));
	const auto t0 = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(0, 0, true), t0);
	ASSERT_EQ(controller->GetCurrentDelayMs(), 1000);

	// Cross the 500ms recompute boundary (55ms later); pushing F2 triggers recompute
	// shrinking delay from 1000ms -> ~902ms (deadline ~t0 + 918ms, >80ms earlier than F1's 1000ms timer).
	std::this_thread::sleep_for(std::chrono::milliseconds(55));
	const auto t1 = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(kFrameDuration, kFrameDuration, false), t1);
	ASSERT_LT(controller->GetCurrentDelayMs(), 950);

	std::unique_lock<std::mutex> lock(mutex);
	ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(3), [&] { return events.size() == 2; }));
	EXPECT_EQ(events[0].dts, 0);
	EXPECT_EQ(events[1].dts, kFrameDuration);
	const auto f2_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(events[1].sent_at - t0).count();
	// F1's original timer was t0 + 1000ms; F2's deadline is ~t0 + 918ms.
	EXPECT_LT(f2_elapsed_ms, 980);
}

// A backward DTS discontinuity (e.g. timestamp wrap or source restart) must reset
// the anchor cleanly rather than feeding bogus huge lateness or sticking at 0ms hold.
TEST_F(FramePacerTest, BackwardDtsDiscontinuityResetsAnchor)
{
	auto controller = std::make_shared<AdaptiveDelayController>("test/backward", 40, 500);

	std::mutex mutex;
	std::condition_variable cv;
	struct Event
	{
		int64_t dts;
		std::chrono::steady_clock::time_point sent_at;
	};
	std::vector<Event> events;

	FramePacer pacer("test/backward", 1, kTimebaseDen, 40);
	pacer.SetAdaptiveController(controller);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) {
		std::lock_guard<std::mutex> lock(mutex);
		events.push_back({p->GetDts(), std::chrono::steady_clock::now()});
		cv.notify_all();
	});

	// Establish anchor at high DTS (~100s at 90kHz).
	const int64_t high_dts_base = 9000000;
	auto t = std::chrono::steady_clock::now();
	for (int i = 0; i < 5; ++i)
	{
		pacer.Push(MakeVideoPacket(high_dts_base + i * kFrameDuration,
								   high_dts_base + i * kFrameDuration, i == 0),
				   t);
		std::this_thread::sleep_for(std::chrono::milliseconds(16));
		t = std::chrono::steady_clock::now();
	}

	// Backward DTS jump (wrap/restart back to 0).
	const auto wrap_time = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(0, 0, true), wrap_time);
	std::this_thread::sleep_for(std::chrono::milliseconds(16));
	const auto after_wrap_time = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(kFrameDuration, kFrameDuration, false), after_wrap_time);

	std::unique_lock<std::mutex> lock(mutex);
	ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return events.size() == 7; }));

	// AdaptiveDelayController must NOT have spiked to Max (500ms) from bogus lateness.
	EXPECT_EQ(controller->GetCurrentDelayMs(), 40);

	// The frame after the backward wrap must still be paced (~40ms hold, not 0ms).
	const auto after_wrap_hold_ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(events[6].sent_at - after_wrap_time).count();
	EXPECT_GE(after_wrap_hold_ms, 25);
	EXPECT_LT(after_wrap_hold_ms, 200);
	EXPECT_EQ(events[5].dts, 0);
	EXPECT_EQ(events[6].dts, kFrameDuration);
}

// When <JitterBuffer> is enabled with Min=0 and Max>0, FramePacer must still
// feed lateness samples to AdaptiveDelayController so delay can adapt upward.
TEST_F(FramePacerTest, AdaptiveDelayWithZeroMinAdaptsUpward)
{
	auto controller = std::make_shared<AdaptiveDelayController>("test/zero_min", 0, 500);
	ASSERT_EQ(controller->GetCurrentDelayMs(), 0);

	Collector collector;
	FramePacer pacer("test/zero_min", 1, kTimebaseDen, 0);
	pacer.SetAdaptiveController(controller);
	pacer.Init(_scheduler, [&](const std::shared_ptr<MediaPacket> &p) { collector.Add(p); });

	// Feed 40 frames spanning >500ms with 80ms late arrivals after frame 0 so
	// AdaptiveDelayController receives enough samples and recomputes upward.
	const auto base = std::chrono::steady_clock::now();
	pacer.Push(MakeVideoPacket(0, 0, true), base);

	for (int i = 1; i <= 35; ++i)
	{
		const auto dts		  = i * kFrameDuration;
		const auto expected	  = base + std::chrono::microseconds(dts * 1000000 / kTimebaseDen);
		const auto late_arr	  = expected + std::chrono::milliseconds(80);
		pacer.Push(MakeVideoPacket(dts, dts, false), late_arr);
	}

	// Wait past kRecomputeInterval (500ms) and push one more late frame to trigger Recompute().
	std::this_thread::sleep_for(std::chrono::milliseconds(520));
	const int last_idx	   = 36;
	const auto last_dts	   = last_idx * kFrameDuration;
	const auto last_expect = base + std::chrono::microseconds(last_dts * 1000000 / kTimebaseDen);
	pacer.Push(MakeVideoPacket(last_dts, last_dts, false), last_expect + std::chrono::milliseconds(80));

	EXPECT_GT(controller->GetCurrentDelayMs(), 0);
	EXPECT_EQ(collector.WaitFor(37).size(), 37u);
}
