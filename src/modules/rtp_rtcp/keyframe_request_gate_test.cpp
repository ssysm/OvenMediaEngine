//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: KeyframeRequestGate
//
//==============================================================================
#include <gtest/gtest.h>

#include "keyframe_request_gate.h"

namespace
{
using namespace std::chrono_literals;
using TimePoint = KeyframeRequestGate::TimePoint;
constexpr auto kInterval = 3000ms;
constexpr auto kBudget = 600ms;
constexpr uint32_t kTrack = 2;
const TimePoint kT0 = TimePoint{} + 10s;
}  // namespace

TEST(KeyframeRequestGate, RequestsWhenNoKeyframeWasEverReceived)
{
	KeyframeRequestGate gate;
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, NoRequestWhileKeyframeIsRecent)
{
	KeyframeRequestGate gate;
	gate.OnKeyframeReceived(kTrack, kT0);
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 1000ms, kInterval, kBudget, false));
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 2999ms, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, RequestsOnceKeyframeIsOlderThanInterval)
{
	KeyframeRequestGate gate;
	gate.OnKeyframeReceived(kTrack, kT0);
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 3000ms, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, WaitsForPeriodicRequestInFlight)
{
	KeyframeRequestGate gate;
	gate.OnPeriodicRequestSent(kT0);
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 300ms, kInterval, kBudget, false));
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 600ms, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, WaitsForOwnRequestInFlight)
{
	KeyframeRequestGate gate;
	ASSERT_TRUE(gate.OnFrameDiscarded(kTrack, kT0, kInterval, kBudget, false));
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 300ms, kInterval, kBudget, false));  // burst of give-ups
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 600ms, kInterval, kBudget, false));   // still no keyframe, ask again
}

TEST(KeyframeRequestGate, KeyframeAfterRequestClosesTheGate)
{
	KeyframeRequestGate gate;
	ASSERT_TRUE(gate.OnFrameDiscarded(kTrack, kT0, kInterval, kBudget, false));
	gate.OnKeyframeReceived(kTrack, kT0 + 200ms);
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 1000ms, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, TracksAreIndependent)
{
	KeyframeRequestGate gate;
	gate.OnKeyframeReceived(kTrack, kT0);
	ASSERT_TRUE(gate.OnFrameDiscarded(3, kT0 + 100ms, kInterval, kBudget, false));        // track 3 never got one
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 100ms, kInterval, kBudget, false));  // track 2 is fine
	EXPECT_FALSE(gate.OnFrameDiscarded(3, kT0 + 200ms, kInterval, kBudget, false));       // track 3 request in flight
}

TEST(KeyframeRequestGate, ZeroIntervalMeansEveryGiveUpQualifies)
{
	KeyframeRequestGate gate;
	gate.OnKeyframeReceived(kTrack, kT0);
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 1ms, 0ms, kBudget, false));
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 2ms, 0ms, kBudget, false));
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 601ms, 0ms, kBudget, false));
}

TEST(KeyframeRequestGate, NoRequestWhileKeyframeIsArriving)
{
	KeyframeRequestGate gate;
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0, kInterval, kBudget, true));          // even with none received yet
	gate.OnKeyframeReceived(kTrack, kT0);
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 5000ms, kInterval, kBudget, true));
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 5000ms, kInterval, kBudget, false));
}

TEST(KeyframeRequestGate, AdaptivePliRateLimitsBurstOfUnrecoverableLosses)
{
	KeyframeRequestGate gate;
	constexpr auto kAdaptiveInterval = 0ms;
	constexpr auto kPliMinInterval = 1000ms;

	// Keyframe received at T0; P-frame unrecoverably lost 100ms later.
	gate.OnKeyframeReceived(kTrack, kT0);
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 100ms, kAdaptiveInterval, kPliMinInterval, false));

	// Burst of subsequent frame drops within PliMinInterval must not flood PLIs.
	for (int offset_ms = 133; offset_ms < 1100; offset_ms += 33)
	{
		EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + std::chrono::milliseconds(offset_ms), kAdaptiveInterval, kPliMinInterval, false));
	}

	// Once PliMinInterval has elapsed, another unrecoverable loss may request PLI again.
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 1100ms, kAdaptiveInterval, kPliMinInterval, false));

	// A periodic FIR also enforces the cooldown so FIR + PLI never fire back-to-back.
	gate.OnPeriodicRequestSent(kT0 + 2500ms);
	EXPECT_FALSE(gate.OnFrameDiscarded(kTrack, kT0 + 3000ms, kAdaptiveInterval, kPliMinInterval, false));
	EXPECT_TRUE(gate.OnFrameDiscarded(kTrack, kT0 + 3500ms, kAdaptiveInterval, kPliMinInterval, false));
}

TEST(KeyframeRequestGate, PerTargetSsrcBidirectionalCooldownAndDeferredRecovery)
{
	KeyframeRequestGate gate;
	constexpr uint32_t kSsrcA = 0x1001;
	constexpr uint32_t kSsrcB = 0x2002;
	constexpr auto kFirInterval = 3000ms;
	constexpr auto kPliMin = 1000ms;

	// Initialize per-SSRC FIR baselines at T0
	EXPECT_FALSE(gate.TryBeginFir(kSsrcA, kT0, kFirInterval, kPliMin));
	EXPECT_FALSE(gate.TryBeginFir(kSsrcB, kT0, kFirInterval, kPliMin));

	// Failed PLI does not start cooldown and retains pending recovery
	ASSERT_TRUE(gate.TryBeginPli(kSsrcA, kT0 + 2500ms, kPliMin, false));
	gate.CommitPliSent(kSsrcA, kT0 + 2500ms, /*succeeded=*/false);
	EXPECT_TRUE(gate.HasPendingRecovery(kSsrcA));
	ASSERT_TRUE(gate.PollPendingRecovery(kSsrcA, kT0 + 2501ms, kPliMin, false));
	gate.CommitPliSent(kSsrcA, kT0 + 2501ms, /*succeeded=*/true);
	EXPECT_FALSE(gate.HasPendingRecovery(kSsrcA));

	// Bidirectional PLI->FIR cooldown: SSRC A's FIR due at +3000ms is suppressed until +3501ms,
	// while SSRC B's FIR is completely independent and fires at +3000ms!
	EXPECT_FALSE(gate.TryBeginFir(kSsrcA, kT0 + 3000ms, kFirInterval, kPliMin));
	EXPECT_TRUE(gate.TryBeginFir(kSsrcB, kT0 + 3000ms, kFirInterval, kPliMin));
	gate.CommitFirSent(kSsrcB, kT0 + 3000ms, true);
	EXPECT_TRUE(gate.TryBeginFir(kSsrcA, kT0 + 3501ms, kFirInterval, kPliMin));

	// Bidirectional FIR->PLI cooldown on SSRC B retains suppressed recovery until cooldown expires
	EXPECT_FALSE(gate.TryBeginPli(kSsrcB, kT0 + 3200ms, kPliMin, false));
	EXPECT_TRUE(gate.HasPendingRecovery(kSsrcB));
	EXPECT_FALSE(gate.PollPendingRecovery(kSsrcB, kT0 + 3999ms, kPliMin, false));
	EXPECT_TRUE(gate.PollPendingRecovery(kSsrcB, kT0 + 4000ms, kPliMin, false));

	// Arriving keyframe clears pending recovery
	gate.OnKeyframeReceived(kSsrcB, kT0 + 4005ms);
	EXPECT_FALSE(gate.HasPendingRecovery(kSsrcB));
}
