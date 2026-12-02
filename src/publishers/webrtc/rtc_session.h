//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once
#include <modules/http/server/web_socket/web_socket_session.h>
#include <monitoring/monitoring.h>
#include <monitoring/openmetrics/frame_latency.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>

#include "base/info/media_track.h"
#include "base/ovlibrary/queue.h"
#include "base/publisher/session.h"
#include "modules/dtls_srtp/dtls_transport.h"
#include "modules/ice/ice_port.h"
#include "modules/rtp_rtcp/rtp_packetizer_interface.h"
#include "modules/rtp_rtcp/rtp_rtcp.h"
#include "modules/sdp/session_description.h"
#include "rtc_playlist.h"
#include "rtc_bandwidth_estimator.h"
#include "rtc_rtp_rewrite_rule.h"

/*	Node Connection
 * [  RTP_RTCP ]
 * [SRTP] [SCTP]				
 * [    DTLS   ]
 * [  ICE/STUN ]
 * [ RtcSession](Edge Node)	 ----> Send packet
 *		  <----------------------- Recv packet
 *   
 */

class WebRtcPublisher;
class RtcApplication;
class RtcStream;

class RtcSession : public pub::Session, public RtpRtcpInterface, public ov::Node, public RtcBandwidthEstimatorObserver
{
	// Unit-test access (see rtc_session_test.cpp)
	friend class RtcSessionNackTest;
	friend class RtcSessionTest;

public:
	static std::shared_ptr<RtcSession> Create(const std::shared_ptr<WebRtcPublisher> &publisher,
											  const std::shared_ptr<pub::Application> &application,
											  const std::shared_ptr<pub::Stream> &stream,
											  const ov::String &file_name,
											  const std::shared_ptr<const SessionDescription> &offer_sdp,
											  const std::shared_ptr<const SessionDescription> &peer_sdp,
											  const std::shared_ptr<IcePort> &ice_port,
											  session_id_t ice_session_id,
											  const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
											  const ov::String &initial_rendition = "",
											  const std::shared_ptr<const RtcRtpRewriteRule> &rtp_rewrite_rule = nullptr);

	RtcSession(const info::Session &session_info,
			   const std::shared_ptr<WebRtcPublisher> &publisher,
			   const std::shared_ptr<pub::Application> &application,
			   const std::shared_ptr<pub::Stream> &stream,
			   const ov::String &file_name,
			   const std::shared_ptr<const SessionDescription> &offer_sdp,
			   const std::shared_ptr<const SessionDescription> &peer_sdp,
			   const std::shared_ptr<IcePort> &ice_port,
			   session_id_t ice_session_id,
			   const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
			   const ov::String &initial_rendition = "",
			   const std::shared_ptr<const RtcRtpRewriteRule> &rtp_rewrite_rule = nullptr);
	~RtcSession() override;

	bool Start() override;
	bool Stop() override;

	void SetSessionExpiredTime(uint64_t expired_time);

	const std::shared_ptr<const SessionDescription> &GetPeerSDP() const;
	const std::shared_ptr<const SessionDescription> &GetOfferSDP() const;
	const std::shared_ptr<http::svr::ws::WebSocketSession> &GetWSClient();

	// pub::Session Interface
	void SendOutgoingData(const std::any &packet) override;
	void OnMessageReceived(const std::any &message) override;

	// RtpRtcp Interface
	void OnRtpFrameReceived(const std::vector<std::shared_ptr<RtpPacket>> &rtp_packets) override;
	void OnRtcpReceived(const std::shared_ptr<RtcpInfo> &rtcp_info) override;

	// ov::Node Interface
	bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override;
	bool OnDataReceivedFromNextNode(NodeType from_node, const std::shared_ptr<const ov::Data> &data) override;

	bool RequestChangeRendition(const ov::String &rendition_name);

	enum class SwitchOver : uint8_t
	{
		HIGHER,
		LOWER
	};

	bool RequestChangeRendition(SwitchOver switch_over);
	bool SetAutoAbr(bool auto_abr);

	// RtcBandwidthEstimatorObserver Interface
	void OnSignal(const std::shared_ptr<RtcBandwidthEstimatorSignal> &signal) override;
	uint64_t GetCurrentBitrateBps() const override;
	uint64_t GetNextHigherBitrateBps() const override;

	session_id_t GetIceSessionId() const
	{
		return _ice_session_id;
	}

	bool IsRedEnabled() const
	{
		return _red_enabled;
	}

	bool IsUlpfecEnabled() const
	{
		return _ulpfec_enabled;
	}

	bool IsRedRtxEnabled() const
	{
		return _red_rtx_enabled;
	}

	bool IsRtxEnabled() const
	{
		return _rtx_enabled;
	}

	bool IsVideoTransportCcEnabled() const
	{
		return _video_transport_cc_enabled;
	}

	// WHEP (ssysm fork): a session negotiated over WHEP has no signalling WebSocket, and the player
	// picked the payload types and extension ids, so each sent packet is rewritten with `rule`.
	// Must be called before the session is added to the stream.
	void SetRtpRewriteRule(const std::shared_ptr<const RtcRtpRewriteRule> &rule)
	{
		_rtp_rewrite_rule = rule;
	}

	void SetWhepSessionId(const ov::String &whep_session_id)
	{
		_whep_session_id = whep_session_id;
	}

	const ov::String &GetWhepSessionId() const
	{
		return _whep_session_id;
	}

	bool IsWhepSession() const
	{
		return _whep_session_id.IsEmpty() == false;
	}

	const std::shared_ptr<WebRtcPublisher> &GetPublisher() const
	{
		return _publisher;
	}

	// pub::Session observability overrides
	std::shared_ptr<ov::Socket> GetSessionTransportSocket() const override
	{
		return (_ice_port != nullptr) ? _ice_port->GetSessionActiveSocket(_ice_session_id) : nullptr;
	}

	std::optional<double> GetSessionRtcpRttSeconds() const override
	{
		return _rtcp_rtt_seconds.load(std::memory_order_relaxed);
	}

	std::optional<double> GetSessionStunRttSeconds() const override
	{
		if (_ice_port == nullptr)
		{
			return 0.0;
		}
		return _ice_port->GetSessionStunRttSeconds(_ice_session_id).value_or(0.0);
	}

	const mon::openmetrics::SessionEgressLatency &GetSessionEgressLatency() const
	{
		return _egress_latency;
	}

	std::vector<pub::Session::EgressLatencySummary> GetSessionEgressLatencySnapshot() const override
	{
		auto snap = _egress_latency.GetSnapshot();
		std::vector<pub::Session::EgressLatencySummary> out;
		out.reserve(snap.size());
		for (const auto &item : snap)
		{
			out.push_back(pub::Session::EgressLatencySummary{item.track_id, item.count, item.sum_seconds});
		}
		return out;
	}

	std::optional<mon::openmetrics::WebRtcResilienceSnapshot> GetSessionWebRtcResilienceSnapshot() const override
	{
		std::optional<int> adaptive_min_ms;
		if (IsAdaptivePlayoutDelayActive())
		{
			adaptive_min_ms = _playout_min_ms.load(std::memory_order_relaxed);
		}
		return _resilience_counters.Snapshot(adaptive_min_ms);
	}

private:
	struct PendingRtx
	{
		std::shared_ptr<RtpPacket> packet;
		uint64_t packet_index = 0;
		uint16_t original_sequence_number = 0;
		bool is_padding_replay = false;
	};

	void NegotiateVideoCapabilities(const MediaDescription &peer_media_desc);
	bool ProcessReceiverReport(const std::shared_ptr<RtcpInfo> &rtcp_info);
	bool ProcessNACK(const std::shared_ptr<RtcpInfo> &rtcp_info);
	void ReannounceFecPadding(const std::shared_ptr<RtcStream> &stream, uint16_t repaired_sequence_number);
	bool RemapFecSnBase(RtpPacket &fec_packet, uint16_t &out_mapped_sn_base);
	bool ProcessTransportCc(const std::shared_ptr<RtcpInfo> &rtcp_info);
	bool ProcessRemb(const std::shared_ptr<RtcpInfo> &rtcp_info);
	// For an audio packet, audio_slot_index receives the slot (m=audio section) that carries it
	bool IsSelectedPacket(const std::shared_ptr<const RtpPacket> &rtp_packet, size_t &audio_slot_index);
	void ProcessOutgoingRtp(const std::shared_ptr<RtpPacket> &session_packet);
	void StartSendThread();
	void StopSendThread();
	void SendThreadProc();
	size_t GetSendQueueSize() const;
	void FinishKeyframeDrain(const char *reason);
	// Hands an RTX packet to the send thread, which sends it ahead of queued media
	void EnqueueRtx(PendingRtx &&pending);
	void SendQueuedRtx();
	void SendQueuedRtxLocked();
	void SendRtx(const PendingRtx &pending);
	void SendRtxLocked(const PendingRtx &pending);
	std::chrono::steady_clock::time_point SteadyNow() const;
	int64_t SteadyNowMs() const;
	bool HasSentKeyframe() const;
	enum class PaceResult
	{
		Proceed,
		PreemptedByRtx,
		Stopped
	};
	PaceResult PaceSend(size_t bytes, bool allow_rtx_preempt = false);
	// Whether this video packet is shed (see kShedQueueDelayMs)
	bool ShedVideo(const std::shared_ptr<const RtpPacket> &packet, bool is_fec, bool is_key_media);
	void UpdateMediaRateSample(size_t bytes);
	bool IsSupersededByKeyframe(uint64_t packet_index) const;
	// Single send-side 1x RTX token bucket shared by repairs and padding replays.
	bool ConsumeRtxBudget(size_t bytes);
	void RecordSendQueueDrops(uint64_t count);

	uint8_t GetOriginPayloadTypeFromRedRtpPacket(const std::shared_ptr<const RedRtpPacket> &red_rtp_packet);

	bool SendPlaylistInfo(const std::shared_ptr<const RtcPlaylist> &playlist) const;
	bool SendRenditionChanged(const std::shared_ptr<const RtcRendition> &rendition) const;

	std::shared_ptr<WebRtcPublisher> _publisher;

	std::shared_ptr<RtpRtcp> _rtp_rtcp;
	std::shared_ptr<SrtpTransport> _srtp_transport;
	std::shared_ptr<DtlsTransport> _dtls_transport;

	std::shared_ptr<const SessionDescription> _offer_sdp;
	std::shared_ptr<const SessionDescription> _peer_sdp;
	std::shared_ptr<IcePort> _ice_port;
	std::shared_ptr<http::svr::ws::WebSocketSession> _ws_session;  // Signalling (nullptr for a WHEP session)

	// WHEP (ssysm fork)
	std::shared_ptr<const RtcRtpRewriteRule> _rtp_rewrite_rule;
	ov::String _whep_session_id;

	uint8_t _video_payload_type = 0;
	uint32_t _video_ssrc = 0;

	// The audio payload type every active audio slot negotiated
	uint8_t _audio_payload_type = 0;

	// One per m=audio section, in offer order. Slot N carries the Nth audio track of the
	// current rendition (RtcRendition::GetAudioTracks).
	struct AudioSlot
	{
		ov::String mid;
		uint32_t ssrc = 0;
		uint8_t payload_type = 0;
		bool transport_cc_enabled = false;
		// false when the player rejected the m=audio section (port 0) or chose another codec
		bool active = false;
		uint16_t rtp_sequence_number = 0;
	};
	std::vector<AudioSlot> _audio_slots;

	bool _red_enabled = false;
	bool _ulpfec_enabled = false;
	bool _rtx_enabled = false;
	bool _red_rtx_enabled = false;
	bool _video_transport_cc_enabled = false;

	uint16_t _rtx_sequence_number = 1;
	uint64_t _session_expired_time = 0;

	std::shared_mutex _start_stop_lock;

	// Per-session send thread: pace/StreamWorker only enqueue; SRTP/ICE runs here
	// so 4K+ULPFEC cannot stall other rungs or the packetize DelayQueue.
	// Soft bound only: sequence numbers are assigned at send time, so dropping
	// here is invisible as packetsLost and manifests as freezes. Prefer growth
	// + EAGAIN backpressure; drop only under extreme backlog (~2s at 4K).
	static constexpr size_t kHardDropQueuePackets = 24000;
	static constexpr size_t kHardDropRtxQueuePackets = 8000;
	mutable std::mutex _send_queue_mutex;
	std::condition_variable _send_queue_cv;
	std::deque<std::shared_ptr<RtpPacket>> _send_queue;
	// Retransmissions, sent ahead of queued media (which is newer and cannot be shown before the repair anyway).
	std::deque<PendingRtx> _rtx_queue;
	// Pending padding-replay packet counts per session sequence number (guarded by _send_queue_mutex)
	// so overlapping repairs coalesce instead of enqueuing duplicate padding replays.
	std::unordered_map<uint16_t, size_t> _pending_padding_replay_counts;
	bool _send_queue_open = false;

	std::mutex _send_thread_mutex;
	std::thread _send_thread;
	std::atomic<uint64_t> _send_enqueued{0};
	std::atomic<uint64_t> _send_processed{0};

	// Retransmission guards (ProcessNACK). Retransmissions go before media, so under congestion they
	// could fill the path on their own: lost again, NACKed again, while new media starved. They get
	// at most kRtxRateFactor x the media rate, and nothing older than the newest keyframe once that
	// keyframe has had time to arrive.
	static constexpr double kRtxRateFactor = 1.0;
	static constexpr int64_t kKeyframeSupersedesMs = 200;
	static constexpr uint64_t kMinRtxBurstBytes = 64 * 1024;
	std::atomic<uint64_t> _rtx_burst_bytes{0};
	std::atomic<double> _media_bytes_per_second{0.0};
	// The same, from windows in which no video was shed: what the stream needs, for kShedCapacity. A shed
	// lowers the measured rate for seconds, and against it a link of 0.8x the stream looked wide enough
	// to stop shedding: it dropped packets of every frame for ~4 s per GOP.
	double _unshed_media_bytes_per_second = 0.0;
	bool _shed_in_media_window = false;
	uint64_t _media_bytes_in_window = 0;
	std::chrono::steady_clock::time_point _media_window_start{};
	std::mutex _rtx_budget_mutex;
	double _rtx_tokens = 0.0;
	std::chrono::steady_clock::time_point _rtx_refilled_at{};

	// Send pacing, a token bucket over all this session sends (send thread only). A burst up to the
	// largest keyframe still goes out at once, as before. A bigger one is spread at kPacingFactor times
	// the session's media rate, so a bottleneck queue on the path does not drop it: the NACK answer
	// after an outage, or a backlog released after an ingest stall. Until a keyframe and a second of
	// media have been measured, nothing is paced.
	// Only with <SendPacing>.
	bool _send_pacing_enabled = false;
	static constexpr double kPacingFactor = 2.5;  // libwebrtc's pacing factor
	static constexpr uint64_t kMinPacingBurstBytes = kMinRtxBurstBytes;
	double _pacing_tokens = 0.0;
	std::chrono::steady_clock::time_point _pacing_refilled_at{};

	// Frame shedding (send thread only), for a session with no lower rung to switch to: pinned with
	// ?rendition=, or auto ABR on its lowest rung. When the queue in front of the receiver
	// (RtcBandwidthEstimator::GetQueueDelayMs) exceeds kShedQueueDelayMs while the link carries less than
	// this session sends (the queue grows by more than kShedQueueGrowth, GetQueueGrowth, or over
	// kShedLoss of the packets are lost, GetRecentLoss: a full drop-tail queue stops growing), video stops
	// at the next delta frame and resumes at the next keyframe. Shed frames are dropped before this session
	// numbers them, so the receiver sees no gap and asks for nothing; audio continues uninterrupted.
	static constexpr int64_t kShedQueueDelayMs	  = 200;
	static constexpr double kShedQueueGrowth	  = 0.1;
	static constexpr double kShedLoss			  = 0.05;
	static constexpr double kShedCapacity		  = 1.0;
	static constexpr int64_t kShedSnapshotMaxAgeMs = 2000;
	std::atomic<int64_t> _shed_evidence_since_ms{0};
	// Only with <VideoShedding>.
	bool _video_shedding_enabled = false;
	bool _shedding = false;
	uint32_t _last_sent_video_timestamp = 0;
	uint64_t _shed_frames = 0;
	uint64_t _shed_episodes = 0;

	// Adaptive playout delay (with <PlayoutDelay><Adaptive>). A session that keeps NACKing (in
	// kAdaptivePlayoutMinNackSeconds different seconds of kAdaptivePlayoutWindowMs) on a path whose
	// repair RTT (preferring RTCP RR RTT, falling back to TWCC base RTT; rolling minimum expiring
	// after kAdaptivePlayoutRttWindowMs) exceeds kAdaptivePlayoutMinRepairMs raises the minimum for
	// its own viewer to that RTT plus kAdaptivePlayoutMarginMs. The maximum keeps
	// kAdaptivePlayoutMaxHeadroomMs over it. Decays back down slowly after kAdaptivePlayoutQuietMs
	// without NACKs. Disabled when ULPFEC parity is active so extension bytes match FEC parity.
	static constexpr int64_t kAdaptivePlayoutWindowMs		 = 10000;
	static constexpr size_t kAdaptivePlayoutMinNackSeconds	 = 5;
	static constexpr size_t kAdaptivePlayoutNackRingSize	 = 16;
	static constexpr int64_t kAdaptivePlayoutRttWindowMs	 = 30000;
	static constexpr int kAdaptivePlayoutMarginMs			 = 80;
	static constexpr int64_t kAdaptivePlayoutMinRepairMs	 = 100;
	static constexpr int kAdaptivePlayoutMaxHeadroomMs		 = 200;
	static constexpr int kAdaptivePlayoutCapMs				 = 1500;
	static constexpr int64_t kAdaptivePlayoutQuietMs		 = 60000;
	static constexpr int kAdaptivePlayoutStepMs				 = 10;
	static constexpr int64_t kAdaptivePlayoutStepIntervalMs	 = 500;
	bool IsAdaptivePlayoutDelayActive() const
	{
		return _playout_delay_negotiated && ((_red_enabled && _ulpfec_enabled) == false);
	}
	void RecordRtcpRttMs(int64_t rtt_ms);
	int64_t GetAdaptiveRepairRttMsUnlocked(int64_t now_ms);
	void UpdateAdaptivePlayoutDelay();
	void SetAdaptivePlayoutMinUnlocked(int min_ms, size_t nack_seconds);
	void ApplyAdaptivePlayoutDelay(const std::shared_ptr<RtpPacket> &rtp_packet, bool allow_decay = true);
	bool SetPlayoutDelay(const std::shared_ptr<RtpPacket> &rtp_packet, int min_ms, int max_ms);
	// <PlayoutDelay><Adaptive> is on and the peer took the extension: the session writes its own delay
	bool _playout_delay_negotiated = false;
	int _config_playout_min_ms = 0;
	int _config_playout_max_ms = 0;
	std::mutex _playout_delay_mutex;
	struct NackSecondBucket
	{
		bool valid		= false;
		int64_t second	= 0;
		int64_t last_ms = 0;
	};
	std::array<NackSecondBucket, kAdaptivePlayoutNackRingSize> _nack_second_ring{};	// guarded by _playout_delay_mutex
	size_t _nack_second_ring_head  = 0;												// guarded by _playout_delay_mutex
	size_t _nack_second_ring_count = 0;												// guarded by _playout_delay_mutex
	std::deque<std::pair<int64_t, int64_t>> _rtcp_rtt_samples;						// (sample_ms, rtt_ms), guarded by _playout_delay_mutex
	std::atomic<int64_t> _last_nack_ms{0};
	int64_t _last_playout_step_ms = 0;  // guarded by _playout_delay_mutex
	std::atomic<int> _playout_min_ms{0};
	std::atomic<int> _playout_max_ms{0};

	// Optional deterministic hooks for unit tests (unset in production).
	std::function<std::chrono::steady_clock::time_point()> _clock_for_testing;
	std::function<void(std::chrono::steady_clock::duration)> _pace_sleep_for_testing;

	// Keyframe send-drain instrumentation (seq assigned here → HOL freezes).
	bool _kf_drain_active		= false;
	bool _kf_drain_seen_marker	= false;
	uint32_t _kf_drain_timestamp = 0;
	std::chrono::steady_clock::time_point _kf_drain_start{};
	uint32_t _kf_drain_packets	   = 0;
	uint32_t _kf_drain_fec_packets = 0;
	uint64_t _kf_drain_bytes	   = 0;
	uint64_t _kf_drain_copy_ns	   = 0;
	uint64_t _kf_drain_send_ns	   = 0;
	size_t _kf_drain_q_start	   = 0;
	int64_t _kf_drain_max_age_ms   = 0;
	uint32_t _kf_drain_stalls	   = 0;
	std::chrono::steady_clock::time_point _kf_drain_warned_at{};

	// Video send-gap detector: pacer/packetize stalls show as packetsLost=0 freezes.
	bool _have_sent_video = false;
	std::chrono::steady_clock::time_point _last_video_sent{};
	std::chrono::steady_clock::time_point _last_send_gap_warn{};

	ov::String _file_name;
	ov::String _initial_rendition;
	std::shared_ptr<const RtcPlaylist> _playlist;

	std::atomic<bool> _has_sent_video_packet{false};
	uint16_t _video_rtp_sequence_number = 0;
	// Stream -> session video sequence numbers of recently sent packets (send thread only), so that
	// ULPFEC's SN base can be moved into this session's numbering
	struct SequenceMapping
	{
		uint32_t track_id = 0;
		uint16_t origin = 0;
		uint16_t session = 0;
		bool valid = false;
		bool is_fec = false;
	};
	static constexpr size_t kSequenceMapSize = 2048;
	std::array<SequenceMapping, kSequenceMapSize> _video_sequence_map{};
	uint16_t _wide_sequence_number = 0;

	///////////////////////////////////////////////
	// For ABR
	void ChangeRendition(const std::shared_ptr<const RtcRendition> &expected_next);
	std::shared_ptr<const RtcRendition> GetCurrentRendition() const;
	std::shared_ptr<const RtcRendition> GetNextRendition() const;
	void SetNextRendition(const std::shared_ptr<const RtcRendition> &rendition);
	bool IsNextRenditionAvailable() const;
	bool HasActiveAudioTrack(const std::shared_ptr<const RtcRendition> &rendition) const;
	// Tell RtcStream which tracks this session needs (current + pending next).
	void PublishTrackDemand();
	void PublishTrackDemandUnlocked();

	std::shared_ptr<const RtcRendition> _current_rendition = nullptr;
	std::shared_ptr<const RtcRendition> _next_rendition = nullptr;
	std::optional<RtcBandwidthEstimator::SwitchDirection> _pending_switch_direction;
	bool _demand_closed = false;
	mutable std::shared_mutex _change_rendition_lock;

	// Auto switch rendition
	std::atomic<bool> _auto_abr{true};
	std::shared_ptr<RtcBandwidthEstimator> _bandwidth_estimator;
	
	///////////////////////////////
	// For NACK
	struct RtpSentLog
	{
		uint64_t _packet_index = 0;
		uint16_t _wide_sequence_number = 0;
		uint16_t _sequence_number = 0;

		uint32_t _track_id = 0;
		uint8_t _payload_type = 0;
		uint16_t _origin_sequence_number = 0;

		uint32_t _ssrc = 0;
		uint32_t _timestamp = 0;
		bool _marker = false;
		bool _is_fec = false;
		uint16_t _fec_sn_base = 0;

		uint32_t _sent_bytes = 0;
		std::chrono::system_clock::time_point _sent_time;

		ov::String ToString()
		{
			return ov::String::FormatString("WideSeq(%d) SSRC(%u) Seq(%d) Track(%d) PT(%d) Timestamp(%u) Marker(%s) OriginSeq(%d) SentBytes(%u)",
											_wide_sequence_number, _ssrc, _sequence_number, _track_id, _payload_type, _timestamp, _marker == true ? "O" : "X", _origin_sequence_number, _sent_bytes);
		}
	};
	// video sequence number % MAX_RTP_RECORDS : RtpSentRecord	
	std::unordered_map<uint16_t, std::shared_ptr<RtpSentLog>> _video_rtp_sent_record_map;
	mutable std::shared_mutex _rtp_record_map_lock;
	// Newest video and keyframe state (guarded by _rtp_record_map_lock)
	uint64_t _video_sent_packet_index = 0;
	uint16_t _newest_video_sent_sequence_number = 0;
	bool _has_sent_video_record = false;
	bool _has_sent_keyframe = false;
	uint64_t _newest_keyframe_packet_index = 0;
	int64_t _newest_keyframe_sent_ms = 0;  // steady clock
	// Pending keyframe: cutoff only arms after every packet of the keyframe finishes sending successfully.
	bool _pending_keyframe_active = false;
	bool _pending_keyframe_all_sent = false;
	uint32_t _pending_keyframe_timestamp = 0;
	uint64_t _pending_keyframe_start_index = 0;
	// `origin_payload_type` is the payload type of the stream's packet (the RTX history key), which a WHEP
	// session's copy no longer has after the rewrite; -1 takes the packet's own
	bool RecordRtpSent(const std::shared_ptr<const RtpPacket> &rtp_packet, uint16_t origin_sequence_number, uint16_t wide_sequence_number, int16_t origin_payload_type = -1, bool sent = true, uint16_t fec_sn_base = 0);
	std::shared_ptr<RtpSentLog> TraceRtpSentByVideoSeqNo(uint16_t sequence_number);
	/////////////////////////////// For NACK

	// RTP Header Extension Setters
	bool SetTransportWideSequenceNumber(const std::shared_ptr<RtpPacket> &rtp_packet, uint16_t wide_sequence_number);
	bool SetAbsSendTime(const std::shared_ptr<RtpPacket> &rtp_packet, uint64_t time_ms);

	session_id_t _ice_session_id;
	std::atomic<double> _rtcp_rtt_seconds{0.0};
	mon::openmetrics::SessionEgressLatency _egress_latency;
	mon::openmetrics::WebRtcResilienceCounters _resilience_counters;
};