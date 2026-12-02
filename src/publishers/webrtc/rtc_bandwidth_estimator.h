//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2025 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <modules/rtp_rtcp/rtcp_info/remb.h>
#include <modules/rtp_rtcp/rtcp_info/transport_cc.h>
#include <modules/rtp_rtcp/rtp_packet.h>

#include <atomic>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class RtcBandwidthEstimatorSignal
{
public:
	enum class State
	{
		UnderUse,
		Stable,
		OverUse
	};

	void SetState(State state)
	{
		_state = state;
	}

	State GetState() const
	{
		return _state;
	}

private:
	State _state = State::Stable;
};

class RtcBandwidthEstimatorObserver : public ov::EnableSharedFromThis<RtcBandwidthEstimatorObserver>
{
public:
	virtual void OnSignal(const std::shared_ptr<RtcBandwidthEstimatorSignal> &signal) = 0;

	virtual uint64_t GetCurrentBitrateBps() const								= 0;
	virtual uint64_t GetNextHigherBitrateBps() const							= 0;  // For UnderUse state
};

static constexpr uint32_t kMaxRtpPacketHistory = 8192;
class RtcBandwidthEstimator
{
public:
	enum class Mechanism
	{
		TransportCc,
		Remb
	};

	enum class SwitchDirection
	{
		Upgrade,
		Downgrade
	};

	struct CongestionSnapshot
	{
		int64_t queue_delay_ms	 = 0;
		double queue_growth		 = 0.0;
		double recent_loss		 = 0.0;
		double link_capacity_bps = 0.0;
		int64_t sample_send_ms	 = 0;
		int64_t updated_at_ms	 = 0;
		uint32_t track_id		 = 0;
		bool valid				 = false;
	};

	using ClockFn = std::function<std::chrono::steady_clock::time_point()>;

	static std::shared_ptr<RtcBandwidthEstimator> Create(const std::shared_ptr<RtcBandwidthEstimatorObserver> &observer);
	void Release();

	explicit RtcBandwidthEstimator(const std::shared_ptr<RtcBandwidthEstimatorObserver> &observer);
	virtual ~RtcBandwidthEstimator();

	// Optional deterministic clock injection for unit tests.
	void SetClockForTesting(ClockFn clock);

	// Rendition switch lifecycle callbacks from RtcSession so ABR settling and
	// failed-upgrade backoff timers start when a switch actually commits.
	void OnRenditionSwitchRequested(SwitchDirection direction);
	void OnRenditionSwitchCommitted(SwitchDirection direction);
	void OnRenditionSwitchRejected(SwitchDirection direction);

	// is_rtx: a retransmission (or padding): counted in packet trains, not in its frame's statistics
	void OnRtpSent(uint16_t wide_seq_no, const std::shared_ptr<const RtpPacket> &rtp_packet, bool is_rtx = false);
	void OnTransportCc(const std::shared_ptr<const TransportCc> &transport_cc);

	// Coherent, timestamped snapshot of queue delay, growth, recent loss, and link capacity. Any thread.
	CongestionSnapshot GetCongestionSnapshot() const;

	// The queue in front of the receiver, as of the newest feedback: a video frame's first packet's one-way
	// delay over the lowest of the last kQueueBaseWindowMs (the clock offset cancels). 0 until known.
	// Any thread.
	int64_t GetQueueDelayMs() const;
	// How fast that queue grows: the least-squares slope of the one-way delay over send time across the
	// last kQueueGrowthWindowMs (ms of delay per ms sent). A link narrower than the session's wire rate
	// keeps it positive (1.2x over the link: 0.2); a jittery path that carries the rate swings it around
	// 0. 0 until known. Any thread.
	double GetQueueGrowth() const;
	// The share of video packets lost over the same window (including fully lost frames). Any thread.
	double GetRecentLoss() const;
	// When the newest frame behind those three was sent (steady clock ms): they describe the path as of
	// then, a one-way delay plus a feedback interval ago. 0 until known. Any thread.
	int64_t GetQueueSampleSendMs() const;
	// The link's capacity as the receiver's packet trains show it (median over kCapacityWindowMs as of the
	// newest train; uncongested/short/sender-paced trains contribute their actual measured lower bound,
	// never a synthetic unlimited rate). 0 until known. Any thread.
	double GetLinkCapacityBps() const;
	// The path's round trip without its queues: the lowest of the last kBaseRttWindowMs of (a
	// transport-wide feedback's arrival - the send of the newest packet it reports received).
	// Expires to 0 once all samples are older than kBaseRttWindowMs. Any thread.
	int64_t GetBaseRttMs() const;
	void OnRemb(const std::shared_ptr<const REMB> &remb);

	std::shared_ptr<RtcBandwidthEstimatorSignal> GetLastSignal() const;

	bool ProcessTransportCc();

private:
	std::chrono::steady_clock::time_point Now() const;
	int64_t NowMs() const;

	// Lock ordering: _state_mutex -> _rtp_history_guard / _snapshot_mutex.
	// Observer virtual calls are always invoked outside _state_mutex.
	mutable std::mutex _state_mutex;

	ClockFn _clock;

	std::shared_ptr<RtcBandwidthEstimatorObserver> _observer;
	std::shared_ptr<RtcBandwidthEstimatorSignal> _last_signal;

	std::shared_ptr<RtcBandwidthEstimatorSignal> CreateSignalUnlocked(RtcBandwidthEstimatorSignal::State state);

	struct RtpHistory
	{
		uint16_t wide_sequence_number = 0;
		uint8_t payload_type		  = 0;
		uint32_t timestamp			  = 0;
		size_t packet_size			  = 0;
		bool is_video				  = false;
		uint32_t track_id			  = 0;
		bool is_rtx					  = false;
		uint64_t send_order			  = 0;
		std::chrono::steady_clock::time_point sent_time;
	};
	// wide_sequence_number -> RtpHistory (guarded by _rtp_history_guard)
	std::vector<RtpHistory> _rtp_history;
	static constexpr size_t kMaxTrackedFrameSentCounts = 512;
	uint64_t _next_send_order						   = 0;
	std::unordered_map<uint64_t, uint32_t> _frame_sent_counts;
	std::deque<uint64_t> _frame_sent_order;
	mutable std::shared_mutex _rtp_history_guard;

	uint32_t GetRtpHistoryIndex(uint16_t wide_seq_no) const;

	// Base RTT (GetBaseRttMs): feedback ms, RTT ms; increasing from front to back (windowed minimum, under _state_mutex)
	static constexpr int64_t kBaseRttWindowMs = 30000;
	mutable std::deque<std::pair<int64_t, int64_t>> _rtt_samples;
	void UpdateBaseRttUnlocked(uint16_t newest_received_wide_seq_no);

	// 24-bit signed TWCC reference_time unwrapping per feedback stream (under _state_mutex).
	// Prevents a 0x7FFFFF -> 0x800000 wrap (every 2^24 * 64 ms ≈ 12.43 days) from jumping arrival
	// times backwards by 1,073,741,824 ms.
	bool _has_reference_time		  = false;
	int64_t _unwrapped_reference_time = 0;
	int64_t UnwrapReferenceTimeOffsetMsUnlocked(int32_t reference_time);

	// Wrap-aware sequence deduplication ring (under _state_mutex).
	struct ReportedSeqEntry
	{
		uint16_t seq  = 0;
		bool valid	  = false;
		bool received = false;
	};
	enum class SeqReportStatus
	{
		New,
		UpgradedToReceived,
		DuplicateOrTooOld
	};
	std::vector<ReportedSeqEntry> _reported_seqs;
	bool _has_reported_seq		   = false;
	uint16_t _highest_reported_seq = 0;
	SeqReportStatus TrackReportedSeqUnlocked(uint16_t wide_seq_no, bool received);

	struct TransportCCFeedback
	{
		uint16_t wide_seq_no	= 0;
		bool received			= false;
		int64_t arrival_time_ms = 0;
	};
	std::deque<TransportCCFeedback> _tcc_feedbacks;	 // under _state_mutex

	struct FrameStats
	{
		uint32_t track_id		  = 0;
		uint32_t timestamp		  = 0;
		uint64_t first_send_order = std::numeric_limits<uint64_t>::max();
		size_t total_bytes		  = 0;
		int packet_total_count	  = 0;
		int packet_lost_count	  = 0;

		int64_t first_send_ms = std::numeric_limits<int64_t>::max();
		int64_t last_send_ms  = std::numeric_limits<int64_t>::min();
		int64_t first_recv_ms = std::numeric_limits<int64_t>::max();
		int64_t last_recv_ms  = std::numeric_limits<int64_t>::min();
		// For the packet-train capacity estimate: received packets, and the bytes of all but the first
		int packet_received_count = 0;
		size_t first_recv_bytes	  = 0;
		size_t received_bytes	  = 0;
	};
	// (track id << 32 | RTP timestamp) -> FrameStats. Not the timestamp alone: at a rung switch the old and
	// new rung's keyframes share one, and their packets merged into a frame with a huge spread.
	std::map<uint64_t, FrameStats> _frame_stats;
	static constexpr int64_t kFrameReorderWindowMs = 200;
	static constexpr size_t kMaxOpenFrames		   = 64;
	static constexpr size_t kMaxFinalizedFrames	   = 1024;
	std::unordered_set<uint64_t> _finalized_frames;
	std::deque<uint64_t> _finalized_frame_order;
	uint64_t _last_finalized_send_order = 0;
	bool _has_newest_frame				= false;
	int64_t _newest_frame_send_ms		= std::numeric_limits<int64_t>::min();
	uint64_t _newest_frame_send_order	= 0;
	uint64_t _newest_frame_key			= 0;
	void MarkFrameFinalizedUnlocked(uint64_t key, uint64_t first_send_order);

	// The track the delay trend and loss follow: the one being sent. A switch starts them afresh, since the
	// old rung's queue and losses say nothing about the new one.
	std::optional<uint32_t> _trend_track_id;
	void StartTrendUnlocked(uint32_t track_id);

	// TrendLine
	struct FrameSample
	{
		int64_t send_time_ms;
		int64_t arrival_time_ms;
		int64_t delay_variation_ms;
	};
	std::deque<FrameSample> _trendline_window;
	FrameStats _prev_frame_stats;
	double _trendline_slope		= 0.0;
	double _ema_trendline_slope = 0.0;
	double UpdateTrendLineUnlocked(const FrameStats &current_frame_stats);

	bool IsNewerRtpTimestamp(uint32_t base, uint32_t comp) const;
	double CalculateTrendlineSlopeUnlocked() const;

	// Packet loss tracking
	double _ema_packet_loss_ratio = 0.0;
	double UpdatePacketLossUnlocked(const FrameStats &stat);

	// Path capacity from packet trains: a frame's packets leave back to back, so behind a bottleneck they
	// arrive spread out at its rate. Short or sender-paced trains are kept as lower bounds (>= measured rate)
	// rather than synthetic unlimited capacity: they never argue for a down-switch, and only authorize
	// upgrades that their measured lower bound actually supports.
	static constexpr int kMinTrainPackets	   = 4;
	static constexpr int64_t kMinTrainSpreadMs = 3;
	static constexpr int64_t kCapacityWindowMs = 4000;
	static constexpr size_t kMinCapacitySamples = 2;
	struct CapacitySample
	{
		std::chrono::steady_clock::time_point timestamp;
		double bps			= 0.0;
		bool is_lower_bound = false;
	};
	std::deque<CapacitySample> _capacity_samples;

	// Ordered arrival log with prefix-sum cumulative bytes for O(log N) packet-train byte accounting.
	struct ArrivalEntry
	{
		int64_t arrival_ms		  = 0;
		size_t bytes			  = 0;
		uint64_t cumulative_bytes = 0;
	};
	std::deque<ArrivalEntry> _arrivals;
	uint64_t _evicted_arrival_bytes = 0;
	void RecordArrivalUnlocked(int64_t arrival_ms, size_t bytes);
	void PruneArrivalsUnlocked();
	size_t SumArrivalsInRangeUnlocked(int64_t after_ms, int64_t up_to_ms) const;

	// REMB is the fallback for peers without transport-wide feedback (or when TWCC flows without
	// producing enough qualifying capacity trains after warmup).
	int64_t _first_transport_cc_ms		= -1;
	int64_t _last_transport_cc_ms		= -1;
	int64_t _last_qualifying_capacity_ms = -1;
	static constexpr int64_t kTransportCcFreshMs = 2000;
	static constexpr int64_t kArrivalsKeepMs	 = 3000;
	void AddCapacitySampleUnlocked(const FrameStats &stat);

	// Queueing delay (GetQueueDelayMs): one-way delays with a windowed minimum (send ms, delay ms; the
	// delays increase from front to back)
	static constexpr int64_t kQueueBaseWindowMs	   = 10000;
	static constexpr int64_t kQueueGrowthWindowMs  = 4000;
	static constexpr size_t kMinQueueGrowthSamples = 10;
	std::deque<std::pair<int64_t, int64_t>> _one_way_delays;
	struct RecentFrame
	{
		int64_t send_ms = 0;
		std::optional<int64_t> delay_ms;  // absent for fully lost frames
		int packets = 0;
		int lost	= 0;
	};
	std::deque<RecentFrame> _recent_frames;
	int64_t _current_queue_delay_ms = 0;

	mutable std::mutex _snapshot_mutex;
	CongestionSnapshot _congestion_snapshot;
	void PublishCongestionSnapshotUnlocked(const CongestionSnapshot &snapshot);

	void UpdateQueueDelayUnlocked(const FrameStats &stat);
	double GetCapacityBpsUnlocked(int64_t window_ms = kCapacityWindowMs) const;
	double GetBottleneckCapacityBpsUnlocked(int64_t window_ms) const;

	// A rung that no longer fits shows in the capacity before the delay or loss does: a 7 Mbps rung on
	// a 5.8 Mbps link grows the queue by only 0.25 ms per ms, under the slope threshold, until the
	// queue overflows. So a recent bottleneck capacity below kStayHeadroom x the rung counts as over-use too.
	static constexpr int64_t kRecentCapacityWindowMs = 1000;

	// Make decision. Down: delay trend or loss over threshold for kOverUseMinMs (one step, then a
	// cooldown). Up: straight to the next rung once the capacity estimate has kUpgradeHeadroom over its
	// bitrate and nothing overused for kUpgradeQuietMs. An upgrade followed by overuse within
	// kFailedUpgradeWindowMs of commit blocks the next one for a back-off that doubles (kInitial..kMax).
	static constexpr double kOverUseSlopeThreshold	  = 0.4;
	static constexpr double kOverUseLossThreshold	  = 0.05;  // 5%
	static constexpr int64_t kOverUseMinMs			  = 500;
	static constexpr int64_t kDrainMs				  = 3000;
	static constexpr double kStayHeadroom			  = 1.5;
	static constexpr int64_t kOverUseCoolDownMs		  = 2000;
	static constexpr double kUnderUseLossThreshold	  = 0.01;  // 1%
	static constexpr double kUpgradeHeadroom		  = 1.7;
	static constexpr int64_t kUpgradeQuietMs		  = 3000;
	static constexpr int64_t kFailedUpgradeWindowMs	  = 5000;
	static constexpr int64_t kInitialUpgradeBackoffMs = 10000;
	static constexpr int64_t kMaxUpgradeBackoffMs	  = 40000;

	std::optional<SwitchDirection> _pending_switch;
	std::optional<std::chrono::steady_clock::time_point> _overuse_since;
	std::optional<std::chrono::steady_clock::time_point> _last_overuse;
	std::optional<std::chrono::steady_clock::time_point> _last_upgrade;
	std::optional<std::chrono::steady_clock::time_point> _last_downgrade;
	int64_t _upgrade_backoff_ms = 0;
	std::chrono::steady_clock::time_point _upgrade_blocked_until{};

	enum class InternalState
	{
		Neutral,
		Cooldown,  // OverUse recovery period
	};
	InternalState _state								   = InternalState::Neutral;
	std::chrono::steady_clock::time_point _state_entry_time = std::chrono::steady_clock::now();

	InternalState GetStateUnlocked() const;
	std::chrono::steady_clock::time_point GetStateEntryTimeUnlocked() const;
	int64_t GetTimeInStateMsUnlocked() const;
	void SetStateUnlocked(InternalState state);

	std::shared_ptr<RtcBandwidthEstimatorSignal> DetermineNetworkStateUnlocked(
		double trend_slope,
		double loss_ratio,
		double capacity_bps,
		double current_bitrate_bps,
		double next_higher_bitrate_bps,
		bool allow_upgrade_signal);
};
