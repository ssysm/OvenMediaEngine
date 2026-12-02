#include "keyframe_request_gate.h"

void KeyframeRequestGate::OnKeyframeReceived(uint32_t target_key, TimePoint now)
{
	std::lock_guard<std::mutex> lock(_lock);
	_last_keyframe_at[target_key] = now;
	_recovery_pending.erase(target_key);
}

void KeyframeRequestGate::OnPeriodicRequestSent(TimePoint now)
{
	std::lock_guard<std::mutex> lock(_lock);
	_last_periodic_request_at = now;
}

void KeyframeRequestGate::OnPeriodicRequestSent(uint32_t target_key, TimePoint now)
{
	std::lock_guard<std::mutex> lock(_lock);
	_last_fir_at[target_key] = now;
	_fir_baseline_at[target_key] = now;
	_recovery_pending.erase(target_key);
}

bool KeyframeRequestGate::IsPliCooldownActiveLocked(uint32_t target_key, TimePoint now,
													std::chrono::milliseconds min_interval) const
{
	if (_last_periodic_request_at.has_value() && (now - *_last_periodic_request_at) < min_interval)
	{
		return true;
	}
	auto fir_it = _last_fir_at.find(target_key);
	if (fir_it != _last_fir_at.end() && (now - fir_it->second) < min_interval)
	{
		return true;
	}
	auto request_it = _last_request_at.find(target_key);
	if (request_it != _last_request_at.end() && (now - request_it->second) < min_interval)
	{
		return true;
	}
	return false;
}

bool KeyframeRequestGate::OnFrameDiscarded(uint32_t target_key, TimePoint now,
										   std::chrono::milliseconds periodic_interval,
										   std::chrono::milliseconds round_trip_budget,
										   bool keyframe_arriving)
{
	std::lock_guard<std::mutex> lock(_lock);

	// A keyframe already in the receive buffer repairs the picture by itself
	if (keyframe_arriving)
	{
		return false;
	}

	// A keyframe within the periodic interval means the next one is due soon
	auto keyframe_it = _last_keyframe_at.find(target_key);
	if (keyframe_it != _last_keyframe_at.end() && (now - keyframe_it->second) < periodic_interval)
	{
		return false;
	}

	// A request sent within one round trip may still be answered
	if (IsPliCooldownActiveLocked(target_key, now, round_trip_budget))
	{
		return false;
	}

	_last_request_at[target_key] = now;
	_recovery_pending.erase(target_key);
	return true;
}

bool KeyframeRequestGate::TryBeginPli(uint32_t target_key, TimePoint now,
									  std::chrono::milliseconds min_interval,
									  bool keyframe_arriving)
{
	std::lock_guard<std::mutex> lock(_lock);

	if (keyframe_arriving)
	{
		_recovery_pending.erase(target_key);
		return false;
	}

	if (IsPliCooldownActiveLocked(target_key, now, min_interval))
	{
		_recovery_pending.insert(target_key);
		return false;
	}

	return true;
}

void KeyframeRequestGate::CommitPliSent(uint32_t target_key, TimePoint now, bool succeeded)
{
	std::lock_guard<std::mutex> lock(_lock);
	if (succeeded)
	{
		_last_request_at[target_key] = now;
		_recovery_pending.erase(target_key);
	}
	else
	{
		_recovery_pending.insert(target_key);
	}
}

bool KeyframeRequestGate::PollPendingRecovery(uint32_t target_key, TimePoint now,
											  std::chrono::milliseconds min_interval,
											  bool keyframe_arriving)
{
	std::lock_guard<std::mutex> lock(_lock);
	if (_recovery_pending.find(target_key) == _recovery_pending.end())
	{
		return false;
	}
	if (keyframe_arriving)
	{
		_recovery_pending.erase(target_key);
		return false;
	}
	if (IsPliCooldownActiveLocked(target_key, now, min_interval))
	{
		return false;
	}
	return true;
}

bool KeyframeRequestGate::HasPendingRecovery(uint32_t target_key) const
{
	std::lock_guard<std::mutex> lock(_lock);
	return _recovery_pending.find(target_key) != _recovery_pending.end();
}

bool KeyframeRequestGate::TryBeginFir(uint32_t target_key, TimePoint now,
									  std::chrono::milliseconds fir_interval,
									  std::chrono::milliseconds pli_cooldown)
{
	if (fir_interval.count() <= 0)
	{
		return false;
	}

	std::lock_guard<std::mutex> lock(_lock);

	// Initialize per-target FIR baseline on first frame so FIR fires after fir_interval.
	auto [baseline_it, inserted] = _fir_baseline_at.emplace(target_key, now);
	if (inserted)
	{
		return false;
	}

	auto last_fir_it = _last_fir_at.find(target_key);
	TimePoint reference = (last_fir_it != _last_fir_at.end()) ? last_fir_it->second : baseline_it->second;
	if ((now - reference) < fir_interval)
	{
		return false;
	}

	// Bidirectional PLI->FIR cooldown: suppress periodic FIR if a PLI was recently sent for this target.
	auto last_pli_it = _last_request_at.find(target_key);
	if (pli_cooldown.count() > 0 && last_pli_it != _last_request_at.end() && (now - last_pli_it->second) < pli_cooldown)
	{
		return false;
	}

	return true;
}

void KeyframeRequestGate::CommitFirSent(uint32_t target_key, TimePoint now, bool succeeded)
{
	std::lock_guard<std::mutex> lock(_lock);
	if (succeeded)
	{
		_last_fir_at[target_key] = now;
		_fir_baseline_at[target_key] = now;
		_recovery_pending.erase(target_key);
	}
}
