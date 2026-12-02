#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

// Decides whether a frame the receiver gave up on warrants a keyframe
// request (PLI) or whether a periodic FIR is due for a target (keyed by
// media SSRC or track ID). Enforces bidirectional PLI<->FIR cooldown per
// target, only commits cooldown timestamps on successful sends, and retains
// suppressed recovery work until either a keyframe arrives or cooldown expires.
// Thread safe.
class KeyframeRequestGate
{
public:
	using TimePoint = std::chrono::steady_clock::time_point;

	void OnKeyframeReceived(uint32_t target_key, TimePoint now);
	// Legacy stream-wide periodic request notification (kept for compatibility).
	void OnPeriodicRequestSent(TimePoint now);
	// Per-target periodic request (FIR) notification.
	void OnPeriodicRequestSent(uint32_t target_key, TimePoint now);

	// Legacy single-step decision used when caller does not separate send/commit.
	bool OnFrameDiscarded(uint32_t target_key, TimePoint now,
						  std::chrono::milliseconds periodic_interval,
						  std::chrono::milliseconds round_trip_budget,
						  bool keyframe_arriving);

	// Two-phase PLI gating with deferred recovery retention:
	//   - Returns true if PLI may be sent now; caller must follow up with CommitPliSent().
	//   - If blocked by cooldown (and no keyframe is arriving), marks recovery pending so
	//     PollPendingRecovery() retries once cooldown expires.
	bool TryBeginPli(uint32_t target_key, TimePoint now,
					 std::chrono::milliseconds min_interval,
					 bool keyframe_arriving);
	void CommitPliSent(uint32_t target_key, TimePoint now, bool succeeded);

	// Checks whether previously suppressed recovery work is ready to retry now.
	// Caller must follow up with CommitPliSent() if true is returned.
	bool PollPendingRecovery(uint32_t target_key, TimePoint now,
							 std::chrono::milliseconds min_interval,
							 bool keyframe_arriving);
	bool HasPendingRecovery(uint32_t target_key) const;

	// Per-target periodic FIR gating with bidirectional PLI->FIR cooldown.
	// Initializes a per-target baseline on first observation so FIR fires after fir_interval.
	// Caller must follow up with CommitFirSent() if true is returned.
	bool TryBeginFir(uint32_t target_key, TimePoint now,
					 std::chrono::milliseconds fir_interval,
					 std::chrono::milliseconds pli_cooldown);
	void CommitFirSent(uint32_t target_key, TimePoint now, bool succeeded);

private:
	bool IsPliCooldownActiveLocked(uint32_t target_key, TimePoint now,
								   std::chrono::milliseconds min_interval) const;

	mutable std::mutex _lock;
	std::unordered_map<uint32_t, TimePoint> _last_keyframe_at;
	std::unordered_map<uint32_t, TimePoint> _last_request_at;
	std::unordered_map<uint32_t, TimePoint> _last_fir_at;
	std::unordered_map<uint32_t, TimePoint> _fir_baseline_at;
	std::unordered_set<uint32_t> _recovery_pending;
	std::optional<TimePoint> _last_periodic_request_at;
};
