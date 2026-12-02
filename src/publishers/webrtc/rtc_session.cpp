//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#include "rtc_session.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <thread>
#include <utility>

#include "base/info/stream.h"
#include "modules/rtp_rtcp/rtcp_info/nack.h"
#include "modules/rtp_rtcp/rtcp_info/remb.h"
#include "modules/rtp_rtcp/rtcp_info/transport_cc.h"
#include "modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_playout_delay.h"
#include "modules/rtp_rtcp/ulpfec_generator.h"
#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_private.h"
#include "rtc_stream.h"
#include "webrtc_publisher.h"

namespace
{
	// In a RED-wrapped ULPFEC payload: [RED header (1)][E L P X CC (1)][M PT (1)][SN base (2)]...
	constexpr size_t kFecSnBaseOffset = 3;

	std::optional<uint8_t> ParseRtxApt(const ov::String &fmtp)
	{
		for (const auto &item : fmtp.Split(";"))
		{
			auto trimmed = item.Trim();
			if (trimmed.IsEmpty())
			{
				continue;
			}
			auto kv = trimmed.Split("=", 2);
			if (kv.size() == 2 && kv[0].Trim().LowerCaseString() == "apt")
			{
				const auto value = kv[1].Trim();
				if (value.IsEmpty())
				{
					return std::nullopt;
				}
				for (size_t i = 0; i < value.GetLength(); i++)
				{
					if (std::isdigit(static_cast<unsigned char>(value[i])) == 0)
					{
						return std::nullopt;
					}
				}
				const int32_t apt = ov::Converter::ToInt32(value.CStr());
				if (apt >= 0 && apt <= 127)
				{
					return static_cast<uint8_t>(apt);
				}
				return std::nullopt;
			}
		}
		return std::nullopt;
	}

	bool HasMatchingRtxPayload(const MediaDescription &media_desc, uint8_t expected_rtx_pt, uint8_t expected_apt)
	{
		auto payload = media_desc.GetPayload(expected_rtx_pt);
		if (payload == nullptr || payload->GetCodec() != PayloadAttr::SupportCodec::RTX)
		{
			return false;
		}
		auto apt = ParseRtxApt(payload->GetFmtp());
		return apt.has_value() && *apt == expected_apt;
	}

	thread_local bool s_is_rtc_send_thread = false;

	struct ScopedRtcSendThreadFlag
	{
		ScopedRtcSendThreadFlag() { s_is_rtc_send_thread = true; }
		~ScopedRtcSendThreadFlag() { s_is_rtc_send_thread = false; }
	};
}  // namespace

std::shared_ptr<RtcSession> RtcSession::Create(const std::shared_ptr<WebRtcPublisher> &publisher,
											   const std::shared_ptr<pub::Application> &application,
											   const std::shared_ptr<pub::Stream> &stream,
											   const ov::String &file_name,
											   const std::shared_ptr<const SessionDescription> &offer_sdp,
											   const std::shared_ptr<const SessionDescription> &peer_sdp,
											   const std::shared_ptr<IcePort> &ice_port,
											   session_id_t ice_session_id,
											   const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
											   const ov::String &initial_rendition,
											   const std::shared_ptr<const RtcRtpRewriteRule> &rtp_rewrite_rule)
{
	// Session Id of the offer sdp is unique value
	auto session_info = info::Session(*std::static_pointer_cast<info::Stream>(stream), offer_sdp->GetSessionId());
	auto session	  = std::make_shared<RtcSession>(session_info, publisher, application, stream, file_name, offer_sdp, peer_sdp, ice_port, ice_session_id, ws_session, initial_rendition, rtp_rewrite_rule);
	if (!session->Start())
	{
		return nullptr;
	}
	return session;
}

RtcSession::RtcSession(const info::Session &session_info,
					   const std::shared_ptr<WebRtcPublisher> &publisher,
					   const std::shared_ptr<pub::Application> &application,
					   const std::shared_ptr<pub::Stream> &stream,
					   const ov::String &file_name,
					   const std::shared_ptr<const SessionDescription> &offer_sdp,
					   const std::shared_ptr<const SessionDescription> &peer_sdp,
					   const std::shared_ptr<IcePort> &ice_port,
					   session_id_t ice_session_id,
					   const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
					   const ov::String &initial_rendition,
					   const std::shared_ptr<const RtcRtpRewriteRule> &rtp_rewrite_rule)
	: Session(session_info, application, stream), Node(NodeType::Edge)
{
	_publisher		   = publisher;
	_offer_sdp		   = offer_sdp;
	_peer_sdp		   = peer_sdp;
	_ice_port		   = ice_port;
	_ice_session_id	   = ice_session_id;
	_ws_session		   = ws_session;
	_file_name		   = file_name;
	_initial_rendition = initial_rendition;
	_rtp_rewrite_rule  = rtp_rewrite_rule;
}

RtcSession::~RtcSession()
{
	Stop();
	logtt("RtcSession(%d) has been terminated finally", GetId());
}

bool RtcSession::Start()
{
	// start and stop must be called independently.
	std::lock_guard<std::shared_mutex> lock(_start_stop_lock);

	if (pub::Session::GetState() != SessionState::Ready)
	{
		return false;
	}

	logtd("[WebRTC Publisher] OfferSDP");
	logtd("%s\n", _offer_sdp->ToString().CStr());
	logtd("[WebRTC Publisher] AnswerSDP");
	logtd("%s", _peer_sdp->ToString().CStr());

	auto offer_media_desc_list = _offer_sdp->GetMediaList();
	auto peer_media_desc_list  = _peer_sdp->GetMediaList();

	if (offer_media_desc_list.size() != peer_media_desc_list.size())
	{
		logte("m= line of answer does not correspond with offer");
		return false;
	}

	// Create nodes

	_rtp_rtcp = std::make_shared<RtpRtcp>(RtpRtcpInterface::GetSharedPtr());
	_srtp_transport = std::make_shared<SrtpTransport>();

	_dtls_transport = std::make_shared<DtlsTransport>();
	std::shared_ptr<RtcApplication> application = std::static_pointer_cast<RtcApplication>(GetApplication());
	_dtls_transport->SetLocalCertificate(application->GetCertificate());

	// Bind the peer fingerprint advertised in the remote (player) SDP so the
	// DTLS handshake refuses any peer whose certificate digest does not match.
	ov::String peer_fingerprint_algorithm = _peer_sdp->GetFingerprintAlgorithm();
	ov::String peer_fingerprint_value = _peer_sdp->GetFingerprintValue();
	if (peer_fingerprint_algorithm.IsEmpty() || peer_fingerprint_value.IsEmpty())
	{
		logte("Peer SDP does not include a DTLS fingerprint; refusing to start DTLS");
		return false;
	}
	_dtls_transport->SetPeerFingerprint(peer_fingerprint_algorithm, peer_fingerprint_value);

	_dtls_transport->StartDTLS();

	bool transport_cc_enabled = false;
	bool remb_enabled = false;
	// The audio payload type the offer proposed, used to find the playlist if the player rejects every audio slot
	uint8_t offered_audio_payload_type = 0;
	// Likewise for video, if the player rejects the video section (e.g. an audio-only WHEP player)
	uint8_t offered_video_payload_type = 0;
	// RFC3264
	// For each "m=" line in the offer, there MUST be a corresponding "m=" line in the answer.
	for (size_t i = 0; i < peer_media_desc_list.size(); i++)
	{
		auto peer_media_desc  = peer_media_desc_list[i];
		auto offer_media_desc = offer_media_desc_list[i];

		if (offer_media_desc->GetMediaType() == MediaDescription::MediaType::Audio && peer_media_desc->GetPort() == 0 && peer_media_desc->IsBundleOnly() == false)
		{
			// RFC 3264: port 0 rejects the m= section, unless RFC 8843 bundle-only marks it as bundled.
			// Keep the slot so the slot indexes still follow the offer.
			AudioSlot slot;
			slot.mid	= offer_media_desc->GetMid().value_or("");
			slot.ssrc	= offer_media_desc->GetSsrc().value_or(0);
			slot.active = false;
			_audio_slots.push_back(slot);

			auto offered_payload = offer_media_desc->GetFirstPayload();
			if (offered_audio_payload_type == 0 && offered_payload != nullptr)
			{
				offered_audio_payload_type = offered_payload->GetId();
			}

			logtd("The player rejected audio slot %zu (mid: %s)", _audio_slots.size() - 1, slot.mid.CStr());
			continue;
		}

		if (offer_media_desc->GetMediaType() == MediaDescription::MediaType::Video && peer_media_desc->GetPort() == 0 && peer_media_desc->IsBundleOnly() == false)
		{
			// The player rejected the video section: no video is sent
			auto offered_payload = offer_media_desc->GetFirstPayload();
			if (offered_video_payload_type == 0 && offered_payload != nullptr)
			{
				offered_video_payload_type = offered_payload->GetId();
			}

			logtd("The player rejected the video section (mid: %s)", offer_media_desc->GetMid().value_or("").CStr());
			continue;
		}

		// The first payload has the highest priority.
		auto first_payload	  = peer_media_desc->GetFirstPayload();
		if (first_payload == nullptr)
		{
			logte("Failed to get the first Payload type of peer sdp");
			return false;
		}

		const bool has_twcc_extmap		= peer_media_desc->GetExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID).IsEmpty() == false;
		bool media_transport_cc_enabled = false;
		bool media_remb_enabled			= first_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb);

		if (peer_media_desc->GetMediaType() == MediaDescription::MediaType::Audio)
		{
			media_transport_cc_enabled = has_twcc_extmap &&
										 first_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc);

			AudioSlot slot;
			slot.mid				  = offer_media_desc->GetMid().value_or("");
			slot.ssrc				  = offer_media_desc->GetSsrc().value_or(0);
			slot.payload_type		  = first_payload->GetId();
			slot.transport_cc_enabled = media_transport_cc_enabled;
			slot.active				  = true;

			// All audio slots carry tracks of one codec, so every slot must use the first slot's payload type
			if (_audio_payload_type == 0)
			{
				_audio_payload_type = slot.payload_type;
			}
			else if (slot.payload_type != _audio_payload_type)
			{
				logtw("Audio slot %zu (mid: %s) negotiated payload type %d, but the other audio slots use %d. The slot is not sent.",
					  _audio_slots.size(), slot.mid.CStr(), slot.payload_type, _audio_payload_type);
				slot.active = false;
			}

			if (slot.active)
			{
				// RTCP SR per SSRC; every slot shares the video's CNAME for lip sync
				_rtp_rtcp->AddRtpSender(slot.payload_type, slot.ssrc, first_payload->GetCodecRate(), offer_media_desc->GetCname().value_or(""));
			}

			_audio_slots.push_back(slot);
		}
		else
		{
			_video_payload_type = first_payload->GetId();
			_video_ssrc = offer_media_desc->GetSsrc().value_or(0);
			_rtp_rtcp->AddRtpSender(_video_payload_type, _video_ssrc, first_payload->GetCodecRate(), offer_media_desc->GetCname().value_or(""));

			NegotiateVideoCapabilities(*peer_media_desc);
			media_transport_cc_enabled = _video_transport_cc_enabled;

			if (_red_enabled)
			{
				auto red_payload = peer_media_desc->GetPayload(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE));
				if (red_payload != nullptr && red_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb))
				{
					media_remb_enabled = true;
				}
			}

			auto rtc_stream = std::static_pointer_cast<RtcStream>(GetStream());
			// <PlayoutDelay><Adaptive>: this session sets its own delay (see UpdateAdaptivePlayoutDelay).
			// When RED+ULPFEC parity is active, keep the stream's static playout-delay bytes untouched so
			// per-session header extension mutations do not disagree with the stream-level ULPFEC parity.
			if (rtc_stream != nullptr && rtc_stream->IsAdaptivePlayoutDelayEnabled() &&
				peer_media_desc->GetExtmapItem(RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID).IsEmpty() == false)
			{
				const auto norm = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(
					rtc_stream->GetPlayoutDelayMin(), rtc_stream->GetPlayoutDelayMax());
				_config_playout_min_ms = norm.min_ms;
				_config_playout_max_ms = norm.max_ms;
				_playout_min_ms.store(_config_playout_min_ms, std::memory_order_relaxed);
				_playout_max_ms.store(_config_playout_max_ms, std::memory_order_relaxed);

				if (_red_enabled && _ulpfec_enabled)
				{
					logtd("Session %u negotiated ULPFEC: keeping static PlayoutDelay %d:%d ms to preserve FEC parity",
						  GetId(), _config_playout_min_ms, _config_playout_max_ms);
				}
				else
				{
					_playout_delay_negotiated = true;
				}
			}
		}

		transport_cc_enabled = transport_cc_enabled || media_transport_cc_enabled;
		remb_enabled = remb_enabled || media_remb_enabled;
	}

	if (auto rtc_stream = std::static_pointer_cast<RtcStream>(GetStream()); rtc_stream != nullptr)
	{
		_send_pacing_enabled	= rtc_stream->IsSendPacingEnabled();
		_video_shedding_enabled = rtc_stream->IsVideoSheddingEnabled();
	}

	// Init bandwidth estimator
	if (transport_cc_enabled || remb_enabled)
	{
		_bandwidth_estimator = RtcBandwidthEstimator::Create(RtcBandwidthEstimatorObserver::GetSharedPtr());
	}
	
	// Get Playlist
	// If the player rejected every audio slot, no audio is sent, but the playlist is still the one the offer was built for
	auto playlist_audio_payload_type = (_audio_payload_type != 0) ? _audio_payload_type : offered_audio_payload_type;
	auto playlist_video_payload_type = (_video_payload_type != 0) ? _video_payload_type : offered_video_payload_type;
	_playlist = std::static_pointer_cast<RtcStream>(GetStream())->GetRtcPlaylist(_file_name, CodecIdFromPayloadTypeNumber(playlist_video_payload_type), CodecIdFromPayloadTypeNumber(playlist_audio_payload_type));
	if (_playlist == nullptr)
	{
		logte("Failed to get the playlist (%s/%s/%s) because there is no available rendition", GetApplication()->GetVHostAppName().CStr(), GetStream()->GetName().CStr(), _file_name.CStr());
		return false;
	}

	_auto_abr.store(_playlist->IsWebRtcAutoAbr(), std::memory_order_release);
	{
		std::unique_lock<std::shared_mutex> demand_lock(_change_rendition_lock);
		_demand_closed	   = false;
		_current_rendition = _playlist->GetFirstRendition();
		// Optional initial rendition (signalling/WHEP URL ?rendition=Name). Without
		// this, every auto-playlist session starts on GetFirstRendition() — often
		// Bypass — until a later change_rendition+keyframe.
		if (_initial_rendition.IsEmpty() == false)
		{
			auto requested = _playlist->GetRendition(_initial_rendition);
			if (requested != nullptr)
			{
				_current_rendition = requested;
				// Explicit rung selection disables auto ABR for this session.
				_auto_abr.store(false, std::memory_order_release);
			}
			else
			{
				logtw("Initial rendition %s not in playlist %s — using first rendition",
					  _initial_rendition.CStr(), _file_name.CStr());
			}
		}
		PublishTrackDemandUnlocked();
	}

	auto current_rendition	 = GetCurrentRendition();
	auto current_video_track = current_rendition->GetVideoTrack();
	auto current_audio_track = current_rendition->GetAudioTrack();

	SendPlaylistInfo(_playlist);
	SendRenditionChanged(current_rendition);

	logtt("Video PT(%d) Audio PT(%d) Video TrackID(%u) Audio TrackID(%u) Audio slots(%zu)", _video_payload_type, _audio_payload_type,
		  current_video_track ? current_video_track->GetId() : -1,
		  current_audio_track ? current_audio_track->GetId() : -1,
		  _audio_slots.size());

	// Connect nodes

	// [RTP_RTCP] -> [SRTP] -> [DTLS] -> [RtcSession(Edge)]

	_rtp_rtcp->RegisterPrevNode(nullptr);
	_rtp_rtcp->RegisterNextNode(_srtp_transport);
	_rtp_rtcp->Start();
	_srtp_transport->RegisterPrevNode(_rtp_rtcp);
	_srtp_transport->RegisterNextNode(_dtls_transport);
	_srtp_transport->Start();
	_dtls_transport->RegisterPrevNode(_srtp_transport);
	_dtls_transport->RegisterNextNode(ov::Node::GetSharedPtr());
	_dtls_transport->Start();

	RegisterPrevNode(_dtls_transport);
	RegisterNextNode(nullptr);
	ov::Node::Start();

	if (Session::Start() == false)
	{
		std::unique_lock<std::shared_mutex> demand_lock(_change_rendition_lock);
		_demand_closed = true;
		auto rtc_stream = std::static_pointer_cast<RtcStream>(GetStream());
		if (rtc_stream != nullptr)
		{
			rtc_stream->ClearSessionDemandedTracks(GetId());
		}
		return false;
	}

	StartSendThread();
	return true;
}

void RtcSession::NegotiateVideoCapabilities(const MediaDescription &peer_media_desc)
{
	_red_enabled				= false;
	_ulpfec_enabled				= false;
	_rtx_enabled				= false;
	_red_rtx_enabled			= false;
	_video_transport_cc_enabled = false;

	auto video_payload = (_video_payload_type != 0) ? peer_media_desc.GetPayload(_video_payload_type) : nullptr;

	const auto red_pt = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE);
	auto red_payload  = peer_media_desc.GetPayload(red_pt);
	if (red_payload != nullptr && red_payload->GetCodec() == PayloadAttr::SupportCodec::RED)
	{
		_red_enabled = true;
	}

	const auto ulpfec_pt = static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE);
	auto ulpfec_payload	 = peer_media_desc.GetPayload(ulpfec_pt);
	if (ulpfec_payload != nullptr && ulpfec_payload->GetCodecStr().LowerCaseString() == "ulpfec")
	{
		_ulpfec_enabled = true;
	}

	// TWCC requires BOTH the transport-wide-cc header extension AND transport-cc RTCP feedback
	// on the selected codec payload (or on the RED payload when RED is negotiated).
	const bool has_twcc_extmap = peer_media_desc.GetExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID).IsEmpty() == false;
	const bool has_twcc_fb	   = (video_payload != nullptr && video_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc)) ||
								 (_red_enabled && red_payload != nullptr && red_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	_video_transport_cc_enabled = has_twcc_extmap && has_twcc_fb;

	// Generic NACK feedback must be negotiated alongside matching RTX payload types.
	// Raw codec RTX checks generic nack on the codec PT; RED-RTX checks generic nack on RED PT
	// (or on the codec PT, as Chrome/OME advertise nack on the video codec PT even with RED).
	const bool codec_nack_enabled = (video_payload != nullptr && video_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack));
	const bool red_nack_enabled	  = _red_enabled &&
									((red_payload != nullptr && red_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack)) ||
									 codec_nack_enabled);

	// Raw video codec RTX (PT = video PT + 1, apt = video PT), including WHEP sessions.
	if (_video_payload_type != 0 && codec_nack_enabled &&
		HasMatchingRtxPayload(peer_media_desc, static_cast<uint8_t>(_video_payload_type + 1), _video_payload_type))
	{
		_rtx_enabled = true;
	}

	// RED RTX (PT = RED_RTX_PAYLOAD_TYPE, apt = RED_PAYLOAD_TYPE), tracked independently of codec RTX.
	if (_red_enabled && red_nack_enabled &&
		HasMatchingRtxPayload(peer_media_desc, static_cast<uint8_t>(FixedRtcPayloadType::RED_RTX_PAYLOAD_TYPE), red_pt))
	{
		_red_rtx_enabled = true;
	}
}

size_t RtcSession::GetSendQueueSize() const
{
	std::lock_guard<std::mutex> lock(_send_queue_mutex);
	return _send_queue.size();
}

void RtcSession::StartSendThread()
{
	std::lock_guard<std::mutex> thread_lock(_send_thread_mutex);
	{
		std::lock_guard<std::mutex> queue_lock(_send_queue_mutex);
		if (_send_queue_open || _send_thread.joinable())
		{
			return;
		}
		_send_queue.clear();
		_rtx_queue.clear();
		_pending_padding_replay_counts.clear();
		_send_queue_open = true;
	}

	_send_thread = std::thread(&RtcSession::SendThreadProc, this);
}

void RtcSession::StopSendThread()
{
	// Serialize concurrent StopSendThread() callers so every caller waits
	// for the same send-thread join to complete before returning.
	std::lock_guard<std::mutex> thread_lock(_send_thread_mutex);
	{
		std::lock_guard<std::mutex> queue_lock(_send_queue_mutex);
		_send_queue_open = false;
		_send_queue.clear();
		_rtx_queue.clear();
		_pending_padding_replay_counts.clear();
	}
	_send_queue_cv.notify_all();

	if (_send_thread.joinable())
	{
		if (_send_thread.get_id() != std::this_thread::get_id())
		{
			_send_thread.join();
		}
		else
		{
			_send_thread.detach();
		}
	}
}

void RtcSession::FinishKeyframeDrain(const char *reason)
{
	if (_kf_drain_active == false)
	{
		return;
	}

	const auto drain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
							  std::chrono::steady_clock::now() - _kf_drain_start)
							  .count();
	const double copy_ms = static_cast<double>(_kf_drain_copy_ns) / 1.0e6;
	const double send_ms = static_cast<double>(_kf_drain_send_ns) / 1.0e6;
	const size_t queue_now = GetSendQueueSize();

	// Every drain at debug level. A large keyframe alone is normal (a 1080p/4K one is 150-300 packets);
	// warn only when the send itself stalled: a packet waited long enough to show as a freeze, or the
	// queue is still deep after the keyframe. At most once per 10 s per session.
	const bool stalled = drain_ms >= 100 || _kf_drain_max_age_ms >= 100 || queue_now >= 64;
	if (stalled)
	{
		_kf_drain_stalls++;
	}
	const auto now	= std::chrono::steady_clock::now();
	const bool warn = stalled && (now - _kf_drain_warned_at >= std::chrono::seconds(10));
	if (warn || ov_log_get_enabled(OV_LOG_TAG, OVLogLevelDebug))
	{
		const auto line = ov::String::FormatString(
			"RtcKfDrain session=%u reason=%s pkts=%u fec=%u bytes=%" PRIu64
			" drain_ms=%lld q0=%zu max_age_ms=%lld copy_ms=%.1f send_ms=%.1f queue_now=%zu stalls=%u",
			GetId(), reason, _kf_drain_packets, _kf_drain_fec_packets, _kf_drain_bytes,
			static_cast<long long>(drain_ms), _kf_drain_q_start,
			static_cast<long long>(_kf_drain_max_age_ms), copy_ms, send_ms, queue_now, _kf_drain_stalls);
		if (warn)
		{
			logtw("%s", line.CStr());
		}
		else
		{
			logtd("%s", line.CStr());
		}
	}
	if (warn)
	{
		_kf_drain_warned_at = now;
		_kf_drain_stalls	= 0;
	}

	// The largest keyframe (with its parity): RTX burst budget allows retransmitting a full keyframe
	const uint64_t burst = std::max({_rtx_burst_bytes.load(std::memory_order_relaxed), kMinRtxBurstBytes, _kf_drain_bytes});
	_rtx_burst_bytes.store(burst, std::memory_order_relaxed);

	_kf_drain_active	  = false;
	_kf_drain_seen_marker = false;
}

void RtcSession::SendThreadProc()
{
	ov::logger::ThreadHelper thread_helper;
	ScopedRtcSendThreadFlag send_thread_flag;

	// Drain as fast as the kernel accepts, retransmissions ahead of queued media.
	// App-level bitrate caps were tried and caused silent freezes (RTP seq is assigned
	// here, so queue delay != packetsLost). Kernel SO_SNDBUF + sendmsg EAGAIN retry
	// absorb keyframe microbursts.
	auto last_log = std::chrono::steady_clock::now();

	while (true)
	{
		std::shared_ptr<RtpPacket> packet;
		PendingRtx pending_rtx;
		bool is_rtx = false;
		{
			std::unique_lock<std::mutex> lock(_send_queue_mutex);
			_send_queue_cv.wait(lock, [this]() {
				return (_send_queue_open == false) || (_rtx_queue.empty() == false) || (_send_queue.empty() == false);
			});

			if (_send_queue_open == false)
			{
				lock.unlock();
				if (_kf_drain_active)
				{
					FinishKeyframeDrain("queue_stop");
				}
				break;
			}

			// Retransmissions go before queued media (which is newer and cannot be shown before the repair anyway).
			if (_rtx_queue.empty() == false)
			{
				pending_rtx = std::move(_rtx_queue.front());
				_rtx_queue.pop_front();
				if (pending_rtx.is_padding_replay)
				{
					auto it = _pending_padding_replay_counts.find(pending_rtx.original_sequence_number);
					if (it != _pending_padding_replay_counts.end())
					{
						if (it->second <= 1)
						{
							_pending_padding_replay_counts.erase(it);
						}
						else
						{
							it->second--;
						}
					}
				}
				is_rtx = true;
			}
			else
			{
				packet = std::move(_send_queue.front());
				_send_queue.pop_front();
			}
		}

		if (is_rtx)
		{
			SendRtx(pending_rtx);
		}
		else
		{
			ProcessOutgoingRtp(packet);
			_send_processed.fetch_add(1, std::memory_order_relaxed);
		}

		const auto now = std::chrono::steady_clock::now();
		if (now - last_log > std::chrono::seconds(5))
		{
			last_log = now;
			const uint64_t drops = _resilience_counters.GetSendQueueDroppedPackets();
			const uint64_t enq	 = _send_enqueued.load(std::memory_order_relaxed);
			const uint64_t proc	 = _send_processed.load(std::memory_order_relaxed);
			const size_t q_size	 = GetSendQueueSize();
			if (drops > 0 || q_size > 256)
			{
				logtw("RtcSend session=%u queue=%zu drops=%" PRIu64 " enq=%" PRIu64 " proc=%" PRIu64,
					  GetId(), q_size, drops, enq, proc);
			}
		}
	}
}

bool RtcSession::Stop()
{
	// Drain/join send thread before taking _start_stop_lock (send path uses a shared lock).
	StopSendThread();

	// start and stop must be called independently.
	std::lock_guard<std::shared_mutex> lock(_start_stop_lock);

	{
		std::unique_lock<std::shared_mutex> demand_lock(_change_rendition_lock);
		_demand_closed = true;
		auto rtc_stream = std::static_pointer_cast<RtcStream>(GetStream());
		if (rtc_stream != nullptr)
		{
			rtc_stream->ClearSessionDemandedTracks(GetId());
		}
	}

	logtt("Stop session. Peer sdp session id : %u", GetOfferSDP()->GetSessionId());

	if (pub::Session::GetState() != SessionState::Started && pub::Session::GetState() != SessionState::Stopping)
	{
		return true;
	}

	if (_bandwidth_estimator != nullptr)
	{
		_bandwidth_estimator->Release();
		_bandwidth_estimator = nullptr;
	}

	if (_rtp_rtcp != nullptr)
	{
		_rtp_rtcp->Stop();
	}

	if (_dtls_transport != nullptr)
	{
		_dtls_transport->Stop();
	}

	if (_srtp_transport != nullptr)
	{
		_srtp_transport->Stop();
	}

	// TODO(Getroot): Doesn't need this?
	//_ws_session->Close();

	ov::Node::Stop();

	return Session::Stop();
}

void RtcSession::SetSessionExpiredTime(uint64_t expired_time)
{
	_session_expired_time = expired_time;
}

const std::shared_ptr<const SessionDescription> &RtcSession::GetOfferSDP() const
{
	return _offer_sdp;
}

const std::shared_ptr<const SessionDescription> &RtcSession::GetPeerSDP() const
{
	return _peer_sdp;
}

const std::shared_ptr<http::svr::ws::WebSocketSession> &RtcSession::GetWSClient()
{
	return _ws_session;
}

bool RtcSession::RequestChangeRendition(const ov::String &rendition_name)
{
	if (_playlist == nullptr)
	{
		return false;
	}

	auto rendition = _playlist->GetRendition(rendition_name);
	if (rendition == nullptr)
	{
		logte("Failed to get the rendition (%s) because there is no available rendition", rendition_name.CStr());
		return false;
	}

	std::shared_ptr<const RtcRendition> adopted_rendition;
	std::optional<RtcBandwidthEstimator::SwitchDirection> adopted_dir;
	std::optional<RtcBandwidthEstimator::SwitchDirection> cancelled_dir;
	{
		std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);
		if (_demand_closed)
		{
			return false;
		}

		if (rendition == _current_rendition)
		{
			if (_next_rendition != nullptr)
			{
				_next_rendition = nullptr;
				cancelled_dir	= _pending_switch_direction;
				_pending_switch_direction.reset();
				PublishTrackDemandUnlocked();
			}
			logtt("The rendition (%s) is already selected", rendition_name.CStr());
			// Release lock before notifying estimator below.
		}
		// Before any selected video has been sent (or when video is rejected / audio-only),
		// adopt immediately. Auto-playlist sessions otherwise all start on
		// GetFirstRendition() (often Bypass) until the first keyframe after
		// change_rendition — N viewers briefly force N× the top rung onto the wire.
		else if ((_video_payload_type == 0) ||
				 (_has_sent_video_packet.load(std::memory_order_acquire) == false && _next_rendition == nullptr))
		{
			const auto prev_rendition = _current_rendition;
			_current_rendition		  = rendition;
			_next_rendition			  = nullptr;
			_pending_switch_direction.reset();
			adopted_rendition = _current_rendition;
			adopted_dir		  = (prev_rendition != nullptr && rendition->GetBitrates() > prev_rendition->GetBitrates())
									? RtcBandwidthEstimator::SwitchDirection::Upgrade
									: RtcBandwidthEstimator::SwitchDirection::Downgrade;
			PublishTrackDemandUnlocked();
		}
		else
		{
			_next_rendition			  = rendition;
			_pending_switch_direction = (_current_rendition != nullptr && rendition->GetBitrates() > _current_rendition->GetBitrates())
											? RtcBandwidthEstimator::SwitchDirection::Upgrade
											: RtcBandwidthEstimator::SwitchDirection::Downgrade;
			PublishTrackDemandUnlocked();
		}
	}

	if (cancelled_dir.has_value())
	{
		if (auto bwe = _bandwidth_estimator; bwe != nullptr)
		{
			bwe->OnRenditionSwitchRejected(*cancelled_dir);
		}
	}

	if (adopted_rendition != nullptr)
	{
		_shed_evidence_since_ms.store(SteadyNowMs(), std::memory_order_release);
		if (adopted_dir.has_value())
		{
			if (auto bwe = _bandwidth_estimator; bwe != nullptr)
			{
				bwe->OnRenditionSwitchCommitted(*adopted_dir);
			}
		}
		SendRenditionChanged(adopted_rendition);
		logti("Session %u adopted rendition %s immediately",
			  GetId(), rendition_name.CStr());
	}

	return true;
}

bool RtcSession::RequestChangeRendition(SwitchOver switch_over)
{
	if (_playlist == nullptr)
	{
		return false;
	}

	std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);
	if (_demand_closed || _next_rendition != nullptr || _current_rendition == nullptr)
	{
		return false;
	}

	std::shared_ptr<const RtcRendition> next_rendition = nullptr;

	if (switch_over == SwitchOver::HIGHER)
	{
		next_rendition = _playlist->GetNextHigherBitrateRendition(_current_rendition);
	}
	else
	{
		next_rendition = _playlist->GetNextLowerBitrateRendition(_current_rendition);
	}

	if (next_rendition == nullptr)
	{
		// No more higher/lower rendition
		return false;
	}

	_next_rendition			  = next_rendition;
	_pending_switch_direction = (switch_over == SwitchOver::HIGHER)
									? RtcBandwidthEstimator::SwitchDirection::Upgrade
									: RtcBandwidthEstimator::SwitchDirection::Downgrade;
	PublishTrackDemandUnlocked();

	return true;
}

bool RtcSession::SetAutoAbr(bool auto_abr)
{
	_auto_abr.store(auto_abr, std::memory_order_release);
	if (auto current = GetCurrentRendition(); current != nullptr)
	{
		SendRenditionChanged(current);
	}
	return true;
}

void RtcSession::OnSignal(const std::shared_ptr<RtcBandwidthEstimatorSignal> &signal)
{
	if (signal == nullptr)
	{
		return;
	}

	auto bwe = _bandwidth_estimator;
	if (_auto_abr.load(std::memory_order_acquire) == false)
	{
		if (bwe != nullptr)
		{
			if (signal->GetState() == RtcBandwidthEstimatorSignal::State::OverUse)
			{
				bwe->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Downgrade);
			}
			else if (signal->GetState() == RtcBandwidthEstimatorSignal::State::UnderUse)
			{
				bwe->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Upgrade);
			}
		}
		return;
	}

	if (signal->GetState() == RtcBandwidthEstimatorSignal::State::OverUse)
	{
		if (RequestChangeRendition(SwitchOver::LOWER) == true)
		{
			if (bwe != nullptr)
			{
				bwe->OnRenditionSwitchRequested(RtcBandwidthEstimator::SwitchDirection::Downgrade);
			}
			logtd("Bandwidth OverUse detected. Requested to lower the rendition.");
		}
		else
		{
			if (bwe != nullptr)
			{
				bwe->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Downgrade);
			}
			logtd("Bandwidth OverUse detected. But there is no lower rendition or changing state.");
			return;
		}
	}
	else if (signal->GetState() == RtcBandwidthEstimatorSignal::State::Stable)
	{
	}
	else if (signal->GetState() == RtcBandwidthEstimatorSignal::State::UnderUse)
	{
		if (RequestChangeRendition(SwitchOver::HIGHER) == true)
		{
			if (bwe != nullptr)
			{
				bwe->OnRenditionSwitchRequested(RtcBandwidthEstimator::SwitchDirection::Upgrade);
			}
			logtd("Bandwidth UnderUse detected. Requested to higher the rendition.");
		}
		else
		{
			if (bwe != nullptr)
			{
				bwe->OnRenditionSwitchRejected(RtcBandwidthEstimator::SwitchDirection::Upgrade);
			}
			logtd("Bandwidth UnderUse detected. But there is no higher rendition or changing state.");
			return;
		}
	}
}

uint64_t RtcSession::GetCurrentBitrateBps() const
{
	auto current_rendition = GetCurrentRendition();
	if (current_rendition == nullptr)
	{
		return 0;
	}
	return current_rendition->GetBitrates();
}

uint64_t RtcSession::GetNextHigherBitrateBps() const
{
	if (_playlist == nullptr)
	{
		return 0;
	}
	auto current_rendition = GetCurrentRendition();
	if (current_rendition == nullptr)
	{
		return 0;
	}
	auto next_higher_rendition = _playlist->GetNextHigherBitrateRendition(current_rendition);
	if (next_higher_rendition != nullptr)
	{
		return next_higher_rendition->GetBitrates();
	}

	// No higher rendition
	return 0;
}

bool RtcSession::SendPlaylistInfo(const std::shared_ptr<const RtcPlaylist> &playlist) const
{
	// A WHEP session has no signalling channel to notify
	if (_ws_session == nullptr)
	{
		return true;
	}

	auto ws_response = std::static_pointer_cast<http::svr::ws::WebSocketResponse>(_ws_session->GetResponse());
	if (ws_response == nullptr)
	{
		logte("Failed to get the websocket response");
		return false;
	}

	Json::Value json_response;

	json_response["command"] = "notification";
	json_response["type"]	 = "playlist";

	// Message
	json_response["message"] = playlist->ToJson(_auto_abr.load(std::memory_order_acquire));

	// The mid of each audio slot, in slot order, so the player can match a rendition's
	// "audio_tracks" entry N to the transceiver that receives it
	Json::Value audio_mids_json(Json::arrayValue);
	for (const auto &slot : _audio_slots)
	{
		audio_mids_json.append(slot.mid.CStr());
	}
	json_response["message"]["audio_mids"] = audio_mids_json;

	return ws_response->Send(json_response) > 0;
}

bool RtcSession::SendRenditionChanged(const std::shared_ptr<const RtcRendition> &rendition) const
{
	// A WHEP session has no signalling channel to notify
	if (_ws_session == nullptr || rendition == nullptr)
	{
		return true;
	}

	auto ws_response = std::static_pointer_cast<http::svr::ws::WebSocketResponse>(_ws_session->GetResponse());
	if (ws_response == nullptr)
	{
		logte("Failed to get the websocket response");
		return false;
	}

	Json::Value json_response;

	json_response["command"] = "notification";
	json_response["type"]	 = "rendition_changed";

	// Message
	Json::Value json_message;

	json_message["rendition_name"] = rendition->GetName().CStr();
	json_message["auto"]		   = _auto_abr.load(std::memory_order_acquire);

	json_response["message"]	   = json_message;

	return ws_response->Send(json_response) > 0;
}

void RtcSession::OnMessageReceived(const std::any &message)
{
	//It must not be called during start and stop.
	std::shared_lock<std::shared_mutex> lock(_start_stop_lock);

	std::shared_ptr<const ov::Data> data = nullptr;
	try
	{
		data = std::any_cast<std::shared_ptr<const ov::Data>>(message);
		if (data == nullptr)
		{
			return;
		}
	}
	catch (const std::bad_any_cast &e)
	{
		logtt("An incorrect type of packet was input from the stream.");
		return;
	}

	_received_bytes += data->GetLength();

	logtt("Received %" PRIu64 " bytes", _received_bytes);

	// RTP_RTCP -> SRTP -> DTLS -> Edge Node(RtcSession)
	SendDataToPrevNode(data);
}

void RtcSession::ChangeRendition(const std::shared_ptr<const RtcRendition> &expected_next)
{
	std::shared_ptr<const RtcRendition> committed_rendition;
	RtcBandwidthEstimator::SwitchDirection committed_dir = RtcBandwidthEstimator::SwitchDirection::Downgrade;
	{
		std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);

		if (_demand_closed || _next_rendition == nullptr || _next_rendition != expected_next)
		{
			return;
		}

		if (_next_rendition == _current_rendition)
		{
			_next_rendition = nullptr;
			_pending_switch_direction.reset();
			PublishTrackDemandUnlocked();
			logtt("The rendition is already selected");
			return;
		}

		const auto prev_rendition = _current_rendition;
		committed_dir			  = _pending_switch_direction.value_or(
			(prev_rendition != nullptr && _next_rendition->GetBitrates() > prev_rendition->GetBitrates())
				? RtcBandwidthEstimator::SwitchDirection::Upgrade
				: RtcBandwidthEstimator::SwitchDirection::Downgrade);

		_current_rendition	= _next_rendition;
		_next_rendition		= nullptr;
		_pending_switch_direction.reset();
		committed_rendition = _current_rendition;

		PublishTrackDemandUnlocked();
	}

	if (committed_rendition != nullptr)
	{
		// Require fresh post-switch congestion evidence before video shedding can act.
		_shed_evidence_since_ms.store(SteadyNowMs(), std::memory_order_release);
		if (auto bwe = _bandwidth_estimator; bwe != nullptr)
		{
			bwe->OnRenditionSwitchCommitted(committed_dir);
		}
		SendRenditionChanged(committed_rendition);
	}
}

bool RtcSession::IsNextRenditionAvailable() const
{
	return GetNextRendition() != nullptr;
}

bool RtcSession::HasActiveAudioTrack(const std::shared_ptr<const RtcRendition> &rendition) const
{
	if (rendition == nullptr || _audio_payload_type == 0)
	{
		return false;
	}

	const auto &audio_tracks = rendition->GetAudioTracks();
	for (size_t slot_index = 0; slot_index < audio_tracks.size() && slot_index < _audio_slots.size(); slot_index++)
	{
		if (_audio_slots[slot_index].active && audio_tracks[slot_index] != nullptr)
		{
			return true;
		}
	}
	return false;
}

void RtcSession::SetNextRendition(const std::shared_ptr<const RtcRendition> &rendition)
{
	std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);
	if (_demand_closed)
	{
		return;
	}
	_next_rendition = rendition;
	if (rendition == nullptr)
	{
		_pending_switch_direction.reset();
	}
	else if (_current_rendition != nullptr)
	{
		_pending_switch_direction = (rendition->GetBitrates() > _current_rendition->GetBitrates())
										? RtcBandwidthEstimator::SwitchDirection::Upgrade
										: RtcBandwidthEstimator::SwitchDirection::Downgrade;
	}
	// Demand the target rung immediately so it is packetized before the
	// keyframe switch (ChangeRendition) completes.
	PublishTrackDemandUnlocked();
}

void RtcSession::PublishTrackDemand()
{
	std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);
	PublishTrackDemandUnlocked();
}

void RtcSession::PublishTrackDemandUnlocked()
{
	if (_demand_closed)
	{
		return;
	}

	auto rtc_stream = std::static_pointer_cast<RtcStream>(GetStream());
	if (rtc_stream == nullptr)
	{
		return;
	}

	std::unordered_set<uint32_t> current_track_ids;
	std::unordered_set<uint32_t> next_track_ids;
	auto add_rendition_tracks = [this](const std::shared_ptr<const RtcRendition> &rendition,
									   std::unordered_set<uint32_t> &track_ids) {
		if (rendition == nullptr)
		{
			return;
		}
		// Only demand video if the player did not reject the m=video section
		if (_video_payload_type != 0)
		{
			if (auto video = rendition->GetVideoTrack(); video != nullptr)
			{
				track_ids.insert(video->GetId());
			}
		}
		// Demand every active audio slot (supports <WebRtcMultiAudioTrack> and
		// skips audio slots rejected by the player)
		const auto &audio_tracks = rendition->GetAudioTracks();
		for (size_t slot_index = 0; slot_index < audio_tracks.size() && slot_index < _audio_slots.size(); slot_index++)
		{
			if (_audio_slots[slot_index].active && audio_tracks[slot_index] != nullptr)
			{
				track_ids.insert(audio_tracks[slot_index]->GetId());
			}
		}
	};

	add_rendition_tracks(_current_rendition, current_track_ids);
	add_rendition_tracks(_next_rendition, next_track_ids);

	rtc_stream->SetSessionDemandedTracks(pub::Session::GetSharedPtrAs<RtcSession>(), std::move(current_track_ids), std::move(next_track_ids), _red_enabled, _red_enabled && _ulpfec_enabled);
}

std::shared_ptr<const RtcRendition> RtcSession::GetCurrentRendition() const
{
	std::shared_lock<std::shared_mutex> change_lock(_change_rendition_lock);
	return _current_rendition;
}

std::shared_ptr<const RtcRendition> RtcSession::GetNextRendition() const
{
	std::shared_lock<std::shared_mutex> change_lock(_change_rendition_lock);
	return _next_rendition;
}

uint8_t RtcSession::GetOriginPayloadTypeFromRedRtpPacket(const std::shared_ptr<const RedRtpPacket> &red_rtp_packet)
{
	uint8_t rtp_payload_type = 0;

	// RED includes FEC packet or Media packet.
	if (red_rtp_packet->IsUlpfec())
	{
		rtp_payload_type = red_rtp_packet->OriginPayloadType();
	}
	else
	{
		rtp_payload_type = red_rtp_packet->BlockPT();
	}

	return rtp_payload_type;
}

bool RtcSession::IsSelectedPacket(const std::shared_ptr<const RtpPacket> &rtp_packet, size_t &audio_slot_index)
{
	auto reserved_rendition = GetNextRendition();

	// Check if need to change rendition
	if (reserved_rendition != nullptr)
	{
		const bool video_negotiated = (_video_payload_type != 0);
		if (video_negotiated && reserved_rendition->GetVideoTrack() != nullptr)
		{
			// Try to change rendition at the first packet of a keyframe of the next rendition,
			// so the viewer gets the whole frame.
			if (reserved_rendition->GetVideoTrack()->GetId() == rtp_packet->GetTrackId() &&
				rtp_packet->IsKeyframe() && rtp_packet->IsFirstPacketOfFrame())
			{
				ChangeRendition(reserved_rendition);
			}
		}
		else
		{
			// Video was either rejected by the player (_video_payload_type == 0) or the next
			// rendition has no video track. Switch immediately on any active negotiated audio slot
			// (even if slot 0 is rejected and a later slot is active), or immediately if no active
			// audio track exists for the target rendition.
			bool can_switch = false;
			if (rtp_packet->IsVideoPacket() == false)
			{
				const auto next_slot = reserved_rendition->GetAudioSlotIndex(rtp_packet->GetTrackId());
				if (next_slot >= 0 &&
					static_cast<size_t>(next_slot) < _audio_slots.size() &&
					_audio_slots[next_slot].active &&
					rtp_packet->PayloadType() == _audio_payload_type)
				{
					can_switch = true;
				}
			}

			if (!can_switch && HasActiveAudioTrack(reserved_rendition) == false)
			{
				can_switch = true;
			}

			if (can_switch)
			{
				ChangeRendition(reserved_rendition);
			}
		}
	}

	auto current_rendition = GetCurrentRendition();
	if (current_rendition == nullptr)
	{
		return false;
	}
	uint32_t rtp_payload_type = rtp_packet->PayloadType();

	if (rtp_packet->IsVideoPacket() == false)
	{
		// Select the audio slot for ABR: a rendition sends one or more audio tracks, one per slot
		auto slot_index = current_rendition->GetAudioSlotIndex(rtp_packet->GetTrackId());
		if (slot_index < 0 || static_cast<size_t>(slot_index) >= _audio_slots.size() || _audio_slots[slot_index].active == false)
		{
			return false;
		}

		if (rtp_payload_type != _audio_payload_type)
		{
			return false;
		}

		audio_slot_index = static_cast<size_t>(slot_index);
		return true;
	}

	// Select Track for ABR
	auto selected_track = current_rendition->GetVideoTrack();
	if (selected_track == nullptr || rtp_packet->GetTrackId() != selected_track->GetId())
	{
		return false;
	}

	if (_red_enabled == false && rtp_payload_type == _video_payload_type)
	{
		return true;
	}

	if (_red_enabled == true && rtp_payload_type == static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE))
	{
		// Only deliver RED-encapsulated ULPFEC parity to peers that also negotiated ULPFEC.
		if (rtp_packet->IsUlpfec() && _ulpfec_enabled == false)
		{
			return false;
		}
		return true;
	}

	return false;
}

void RtcSession::SendOutgoingData(const std::any &packet)
{
	std::shared_ptr<RtpPacket> session_packet;
	try
	{
		session_packet = std::any_cast<std::shared_ptr<RtpPacket>>(packet);
	}
	catch (const std::bad_any_cast &e)
	{
		logtt("An incorrect type of packet was input from the stream.");
		return;
	}

	if (session_packet == nullptr)
	{
		return;
	}

	uint64_t dropped = 0;
	{
		std::lock_guard<std::mutex> lock(_send_queue_mutex);
		if (_send_queue_open == false)
		{
			return;
		}

		while (_send_queue.size() >= kHardDropQueuePackets)
		{
			_send_queue.pop_front();
			dropped++;
		}

		_send_queue.push_back(std::move(session_packet));
	}

	if (dropped > 0)
	{
		RecordSendQueueDrops(dropped);
	}

	_send_enqueued.fetch_add(1, std::memory_order_relaxed);
	_send_queue_cv.notify_one();
}

void RtcSession::ProcessOutgoingRtp(const std::shared_ptr<RtpPacket> &session_packet)
{
	// It must not be called during start and stop.
	std::shared_lock<std::shared_mutex> lock(_start_stop_lock);

	if (pub::Session::GetState() != SessionState::Started)
	{
		return;
	}

	// Check expired time
	if (_session_expired_time != 0 && _session_expired_time < ov::Clock::NowMSec())
	{
		_ice_port->DisconnectSession(_ice_session_id);
		SetState(SessionState::Stopping);
		return;
	}

	if (session_packet == nullptr)
	{
		return;
	}

	// Gate media sends until DTLS/SRTP key material is installed so sequence numbers,
	// NACK logs, and stats do not advance while SRTP cannot protect packets yet.
	if (_srtp_transport != nullptr && _srtp_transport->IsReady() == false)
	{
		return;
	}

	// Check the packet is selected.
	size_t audio_slot_index = 0;
	if (IsSelectedPacket(session_packet, audio_slot_index) == false)
	{
		return;
	}

	const bool is_video		= session_packet->IsVideoPacket();
	const bool is_fec		= session_packet->IsUlpfec();
	const bool is_key_media = is_video && session_packet->IsKeyframe() && (is_fec == false);

	if (is_video && ShedVideo(session_packet, is_fec, is_key_media))
	{
		if (_kf_drain_active && session_packet->Timestamp() != _kf_drain_timestamp)
		{
			FinishKeyframeDrain("shed");
		}
		return;
	}

	// Start/extend keyframe drain window (media + trailing FEC of same timestamp).
	if (is_key_media && session_packet->IsFirstPacketOfFrame())
	{
		if (_kf_drain_active)
		{
			FinishKeyframeDrain("new_keyframe");
		}
		_kf_drain_active	  = true;
		_kf_drain_seen_marker = false;
		_kf_drain_timestamp	  = session_packet->Timestamp();
		_kf_drain_start		  = std::chrono::steady_clock::now();
		_kf_drain_packets	  = 0;
		_kf_drain_fec_packets = 0;
		_kf_drain_bytes		  = 0;
		_kf_drain_copy_ns	  = 0;
		_kf_drain_send_ns	  = 0;
		_kf_drain_q_start	  = GetSendQueueSize();
		_kf_drain_max_age_ms  = 0;
	}
	else if (_kf_drain_active && is_video &&
			 session_packet->Timestamp() != _kf_drain_timestamp)
	{
		FinishKeyframeDrain("ts_change");
	}

	if (_kf_drain_active)
	{
		const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
								std::chrono::system_clock::now() - session_packet->GetCreatedTime())
								.count();
		if (age_ms > _kf_drain_max_age_ms)
		{
			_kf_drain_max_age_ms = age_ms;
		}
	}

	// Capture stream-side sequence number and payload type BEFORE mutating our per-session copy.
	const uint16_t origin_sequence_number = session_packet->SequenceNumber();
	const uint8_t origin_payload_type	  = session_packet->PayloadType();
	const bool is_marker				  = session_packet->Marker();

	// Always clone into a freshly-owned per-session packet before mutating headers,
	// payloads, or SRTP encryption in place — stream packets may be shared with RTX
	// history or other sessions, and use_count() == 1 is not race-free across threads.
	const auto t_copy0 = std::chrono::steady_clock::now();
	auto send_packet   = std::make_shared<RtpPacket>(*session_packet);
	const auto copy_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
							 std::chrono::steady_clock::now() - t_copy0)
							 .count();

	bool media_transport_cc_enabled = false;
	uint16_t mapped_fec_sn_base		= 0;
	if (is_video && is_fec && RemapFecSnBase(*send_packet, mapped_fec_sn_base) == false)
	{
		// Its protected packets are not where its mask says in this session's numbering: a receiver
		// would recover the wrong packet. Not sent, so it takes no sequence number either.
		return;
	}

	while (true)
	{
		const auto pace = PaceSend(send_packet->GetDataLength(), /*allow_rtx_preempt=*/true);
		if (pace == PaceResult::Stopped)
		{
			return;
		}
		if (pace == PaceResult::PreemptedByRtx)
		{
			SendQueuedRtxLocked();
			continue;
		}
		break;
	}

	if (is_video)
	{
		_video_sequence_map[origin_sequence_number % kSequenceMapSize] = {
			send_packet->GetTrackId(), origin_sequence_number, _video_rtp_sequence_number, true, is_fec};
		send_packet->SetSequenceNumber(_video_rtp_sequence_number++);
		_has_sent_video_packet.store(true, std::memory_order_release);
		media_transport_cc_enabled = _video_transport_cc_enabled;
	}
	else
	{
		// Each audio slot is its own RTP stream: the slot's SSRC and sequence numbers. The RTP
		// timestamp stays the track's PTS, and the RTCP SR maps it to the same PTS-based NTP
		// clock as the video, so the player can sync every audio slot with the video.
		auto &slot = _audio_slots[audio_slot_index];
		send_packet->SetSsrc(slot.ssrc);
		send_packet->SetSequenceNumber(slot.rtp_sequence_number++);
		media_transport_cc_enabled = slot.transport_cc_enabled;
	}

	// Set transport-wide sequence number. Only a packet that carries the extension takes a
	// transport-wide number, so missing extensions do not create fake loss gaps in TWCC feedback.
	if (media_transport_cc_enabled)
	{
		media_transport_cc_enabled = SetTransportWideSequenceNumber(send_packet, _wide_sequence_number);
	}

	SetAbsSendTime(send_packet, ov::Clock::NowMSec());

	if (IsAdaptivePlayoutDelayActive() && is_video)
	{
		ApplyAdaptivePlayoutDelay(send_packet, /*allow_decay=*/true);
	}

	// WHEP: into the player's payload types and extension ids (after the extensions above are written)
	if (_rtp_rewrite_rule != nullptr)
	{
		_rtp_rewrite_rule->Apply(*send_packet, is_video);
	}

	const auto t_send0 = std::chrono::steady_clock::now();
	// rtp_rtcp -> srtp -> dtls -> Edge Node(RtcSession)
	bool sent		   = _rtp_rtcp->SendRtpPacket(send_packet);
	const auto send_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
							 std::chrono::steady_clock::now() - t_send0)
							 .count();

	const auto &stream_ptr = GetStream();

	if (sent)
	{
		UpdateMediaRateSample(send_packet->GetDataLength());
		if (is_video && is_fec)
		{
			_resilience_counters.IncUlpfecSentPackets();
			if (stream_ptr != nullptr)
			{
				static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncUlpfecSentPackets();
			}
		}
	}

	if (sent && send_packet->IsLastPacketOfFrame() && mon::openmetrics::FrameLatencyManager::GetInstance()->IsEnabled())
	{
		const auto &stamps = send_packet->GetFrameLatencyStamps();
		if (stamps.arrival_us > 0 && stream_ptr != nullptr)
		{
			auto media_type = is_video ? cmn::MediaType::Video : cmn::MediaType::Audio;
			mon::openmetrics::FrameLatencyManager::GetInstance()->OnWebRtcFrameSent(
				*stream_ptr,
				send_packet->GetTrackId(),
				media_type,
				GetId(),
				stamps,
				mon::openmetrics::NowSystemMicros(),
				&_egress_latency);
		}
	}

	if (is_video && (is_fec == false))
	{
		const auto gap_ms = _have_sent_video
								? std::chrono::duration_cast<std::chrono::milliseconds>(
									  t_send0 - _last_video_sent)
									  .count()
								: 0;
		if (_have_sent_video && gap_ms >= 200 &&
			(t_send0 - _last_send_gap_warn) >= std::chrono::milliseconds(500))
		{
			_last_send_gap_warn = t_send0;
			logtw("RtcSendGap session=%u gap_ms=%lld queue=%zu key=%s age_ms=%lld",
				  GetId(), static_cast<long long>(gap_ms), GetSendQueueSize(),
				  is_key_media ? "true" : "false",
				  static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
											 std::chrono::system_clock::now() -
											 send_packet->GetCreatedTime())
											 .count()));
		}
		_last_video_sent = t_send0;
		_have_sent_video = true;
	}

	RecordRtpSent(send_packet, origin_sequence_number, media_transport_cc_enabled ? _wide_sequence_number : 0, origin_payload_type, sent, mapped_fec_sn_base);

	if (media_transport_cc_enabled)
	{
		if (_bandwidth_estimator != nullptr)
		{
			_bandwidth_estimator->OnRtpSent(_wide_sequence_number, send_packet);
		}

		_wide_sequence_number++;
	}

	if (sent)
	{
		RecordSentBytes(send_packet->GetDataLength());
		if (stream_ptr != nullptr)
		{
			MonitorInstance->IncreaseBytesOut(*stream_ptr, PublisherType::Webrtc, send_packet->GetDataLength());
		}
	}

	if (_kf_drain_active)
	{
		_kf_drain_packets++;
		_kf_drain_bytes += send_packet->GetDataLength();
		_kf_drain_copy_ns += static_cast<uint64_t>(copy_ns);
		_kf_drain_send_ns += static_cast<uint64_t>(send_ns);
		if (is_fec)
		{
			_kf_drain_fec_packets++;
		}
		if (is_key_media && is_marker)
		{
			_kf_drain_seen_marker = true;
		}
		// Drain ends on timestamp change (next frame) — see top of this function.
	}
}

bool RtcSession::SetTransportWideSequenceNumber(const std::shared_ptr<RtpPacket> &rtp_packet, uint16_t wide_sequence_number)
{
	auto extension_buffer = rtp_packet->Extension(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID);
	if (extension_buffer == nullptr)
	{
		return false;
	}

	auto payload_offset = rtp_packet->GetExtensionType() == RtpHeaderExtension::HeaderType::ONE_BYTE_HEADER ? 1 : 2;

	ByteWriter<uint16_t>::WriteBigEndian(extension_buffer + payload_offset, wide_sequence_number);

	return true;
}

bool RtcSession::SetAbsSendTime(const std::shared_ptr<RtpPacket> &rtp_packet, uint64_t time_ms)
{
	auto extension_buffer = rtp_packet->Extension(RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID);
	if (extension_buffer == nullptr)
	{
		return false;
	}

	auto payload_offset = rtp_packet->GetExtensionType() == RtpHeaderExtension::HeaderType::ONE_BYTE_HEADER ? 1 : 2;

	auto abs_send_time	= RtpHeaderExtensionAbsSendTime::MsToAbsSendTime(time_ms);
	ByteWriter<uint24_t>::WriteBigEndian(extension_buffer + payload_offset, abs_send_time);

	return true;
}

bool RtcSession::RecordRtpSent(const std::shared_ptr<const RtpPacket> &rtp_packet, uint16_t origin_sequence_number, uint16_t wide_sequence_number, int16_t origin_payload_type, bool sent, uint16_t fec_sn_base)
{
	if (rtp_packet == nullptr)
	{
		return false;
	}

	auto sent_log = std::make_shared<RtpSentLog>();
	sent_log->_sequence_number = rtp_packet->SequenceNumber();
	sent_log->_wide_sequence_number = wide_sequence_number;
	sent_log->_track_id = rtp_packet->GetTrackId();
	sent_log->_payload_type = (origin_payload_type >= 0) ? static_cast<uint8_t>(origin_payload_type) : rtp_packet->PayloadType();
	sent_log->_origin_sequence_number = origin_sequence_number;
	sent_log->_timestamp = rtp_packet->Timestamp();
	sent_log->_marker = rtp_packet->Marker();
	sent_log->_is_fec = rtp_packet->IsUlpfec();
	sent_log->_fec_sn_base = fec_sn_base;
	sent_log->_ssrc = rtp_packet->Ssrc();

	sent_log->_sent_bytes = rtp_packet->GetDataLength();
	sent_log->_sent_time = std::chrono::system_clock::now();

	auto video_rtp_key = sent_log->_sequence_number % MAX_RTP_RECORDS;

	std::lock_guard<std::shared_mutex> lock(_rtp_record_map_lock);

	if (rtp_packet->IsVideoPacket())
	{
		sent_log->_packet_index					  = ++_video_sent_packet_index;
		_video_rtp_sent_record_map[video_rtp_key] = sent_log;
		_newest_video_sent_sequence_number		  = sent_log->_sequence_number;
		_has_sent_video_record					  = true;

		if (rtp_packet->IsUlpfec() == false)
		{
			if (rtp_packet->IsKeyframe())
			{
				if (rtp_packet->IsFirstPacketOfFrame())
				{
					_pending_keyframe_active	  = true;
					_pending_keyframe_all_sent	  = sent;
					_pending_keyframe_timestamp	  = rtp_packet->Timestamp();
					_pending_keyframe_start_index = sent_log->_packet_index;
				}
				else if (_pending_keyframe_active && rtp_packet->Timestamp() == _pending_keyframe_timestamp)
				{
					if (sent == false)
					{
						_pending_keyframe_all_sent = false;
					}
				}
				else
				{
					_pending_keyframe_active   = false;
					_pending_keyframe_all_sent = false;
				}

				if (rtp_packet->IsLastPacketOfFrame())
				{
					// Arm keyframe cutoff only after the entire keyframe finished sending successfully.
					if (_pending_keyframe_active && _pending_keyframe_all_sent)
					{
						_newest_keyframe_packet_index = _pending_keyframe_start_index;
						_newest_keyframe_sent_ms	  = SteadyNowMs();
						_has_sent_keyframe			  = true;
					}
					_pending_keyframe_active   = false;
					_pending_keyframe_all_sent = false;
				}
			}
			else
			{
				_pending_keyframe_active   = false;
				_pending_keyframe_all_sent = false;
			}
		}
	}

	return true;
}

std::shared_ptr<RtcSession::RtpSentLog> RtcSession::TraceRtpSentByVideoSeqNo(uint16_t sequence_number)
{
	std::shared_lock<std::shared_mutex> lock(_rtp_record_map_lock);

	auto key = sequence_number % MAX_RTP_RECORDS;
	auto it	 = _video_rtp_sent_record_map.find(key);
	if (it == _video_rtp_sent_record_map.end())
	{
		return nullptr;
	}

	// The slot is a ring: a NACK older than MAX_RTP_RECORDS packets finds a
	// newer packet here. Retransmitting that one never fills the receiver's
	// hole (it re-NACKs until its packet buffer overflows and it drops to the
	// next keyframe), so treat it as not found.
	if (it->second->_sequence_number != sequence_number)
	{
		return nullptr;
	}

	return it->second;
}

void RtcSession::OnRtpFrameReceived(const std::vector<std::shared_ptr<RtpPacket>> &rtp_packets)
{
	// No player sends RTP packet
}

void RtcSession::OnRtcpReceived(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	if (pub::Session::GetState() != SessionState::Started)
	{
		return;
	}

	if (rtcp_info->GetPacketType() == RtcpPacketType::RR)
	{
		// Process
		ProcessReceiverReport(rtcp_info);
	}
	else if (rtcp_info->GetPacketType() == RtcpPacketType::RTPFB)
	{
		if (rtcp_info->GetCountOrFmt() == static_cast<uint8_t>(RTPFBFMT::NACK))
		{
			// Process
			ProcessNACK(rtcp_info);
		}
		else if (rtcp_info->GetCountOrFmt() == static_cast<uint8_t>(RTPFBFMT::TRANSPORT_CC))
		{
			// Process
			ProcessTransportCc(rtcp_info);
		}
	}
	else if (rtcp_info->GetPacketType() == RtcpPacketType::PSFB)
	{
		if (rtcp_info->GetCountOrFmt() == static_cast<uint8_t>(PSFBFMT::AFB))  // REMB
		{
			// Process
			ProcessRemb(rtcp_info);
		}
	}

	//rtcp_info->DebugPrint();
}

bool RtcSession::ProcessReceiverReport(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	auto rr = std::static_pointer_cast<ReceiverReport>(rtcp_info);
	if (rr == nullptr)
	{
		logte("Could not parse ReceiverReport");
		return false;
	}

	if (_rtp_rtcp != nullptr)
	{
		if (auto rtt = _rtp_rtcp->ComputeRttFromReceiverReport(rr); rtt.has_value())
		{
			_rtcp_rtt_seconds.store(*rtt, std::memory_order_relaxed);
			if (*rtt >= 0.0)
			{
				RecordRtcpRttMs(static_cast<int64_t>(std::llround(*rtt * 1000.0)));
			}
		}
	}

	//rr->DebugPrint();

	return true;
}

bool RtcSession::ProcessNACK(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	// Gate on the active mode's repair capability before inspecting sent-log entries or recording misses.
	const bool repair_enabled = _red_enabled ? _red_rtx_enabled : _rtx_enabled;
	if (repair_enabled == false)
	{
		return true;
	}

	auto stream = std::static_pointer_cast<RtcStream>(GetStream());
	if (stream == nullptr)
	{
		return false;
	}

	auto nack = std::static_pointer_cast<NACK>(rtcp_info);
	if (nack->GetMediaSsrc() != _video_ssrc)
	{
		return false;
	}

	static const bool debug_rtx = std::getenv("OME_DEBUG_RTX") != nullptr;
	bool had_eligible_nack		= false;

	// Retransmission — do not return after the first hit (old bug left the rest
	// of the NACK list unretransmitted).
	for (size_t i = 0; i < nack->GetLostIdCount(); i++)
	{
		auto seq_no	  = nack->GetLostId(i);
		auto sent_log = TraceRtpSentByVideoSeqNo(seq_no);
		if (sent_log == nullptr)
		{
			_resilience_counters.IncRtxDroppedMiss();
			stream->GetResilienceCounters().IncRtxDroppedMiss();
			if (debug_rtx)
			{
				logtw("RtxDebug session=%u nack_seq=%u miss=sent_log", GetId(), seq_no);
			}
			continue;
		}

		// Gate RED-RTX vs raw codec RTX independently so a peer without RED-RTX never receives PT 121.
		const bool is_red_sent = (sent_log->_payload_type == static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE));
		if (is_red_sent ? (_red_rtx_enabled == false) : (_rtx_enabled == false))
		{
			continue;
		}

		had_eligible_nack = true;

		if (IsSupersededByKeyframe(sent_log->_packet_index))
		{
			_resilience_counters.IncRtxDroppedSuperseded();
			stream->GetResilienceCounters().IncRtxDroppedSuperseded();
			if (debug_rtx)
			{
				logtw("RtxDebug session=%u nack_seq=%u skipped (superseded by a keyframe)", GetId(), seq_no);
			}
			continue;
		}

		logtt("RTX requested(%d) - TrackID(%u) PayloadType(%d) OriginSeqNo(%u)", seq_no, sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number);

		auto rtx_packet = stream->GetRtxRtpPacket(sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number);
		if (rtx_packet == nullptr)
		{
			_resilience_counters.IncRtxDroppedMiss();
			stream->GetResilienceCounters().IncRtxDroppedMiss();
			if (debug_rtx)
			{
				logtw("RtxDebug session=%u nack_seq=%u miss=history track=%u pt=%u origin_seq=%u fec=%d", GetId(), seq_no,
					  sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number, sent_log->_is_fec ? 1 : 0);
			}
			continue;
		}

		auto copy_rtx_packet = std::make_shared<RtxRtpPacket>(*rtx_packet);
		copy_rtx_packet->SetOriginalSequenceNumber(sent_log->_sequence_number);

		if (sent_log->_is_fec)
		{
			// Restore the exact rewritten SN base that this session sent originally.
			if (UlpfecGenerator::SetSequenceNumberBase(copy_rtx_packet.get(), sent_log->_fec_sn_base) == false)
			{
				continue;
			}
		}

		if (debug_rtx)
		{
			const uint8_t *osn = copy_rtx_packet->Payload() - RTX_HEADER_SIZE;
			logtw("RtxDebug session=%u nack_seq=%u log_seq=%u origin_seq=%u pt=%u hist_seq=%u hist_ts=%u log_ts=%u osn_bytes=%u len=%zu",
				  GetId(), seq_no, sent_log->_sequence_number, sent_log->_origin_sequence_number, sent_log->_payload_type,
				  rtx_packet->GetOriginalSequenceNumber(), rtx_packet->Timestamp(), sent_log->_timestamp,
				  static_cast<unsigned>((osn[0] << 8) | osn[1]), copy_rtx_packet->GetDataLength());
		}

		EnqueueRtx(PendingRtx{std::move(copy_rtx_packet), sent_log->_packet_index, sent_log->_sequence_number, false});
	}

	if (had_eligible_nack && IsAdaptivePlayoutDelayActive())
	{
		UpdateAdaptivePlayoutDelay();
	}

	return true;
}

std::chrono::steady_clock::time_point RtcSession::SteadyNow() const
{
	return _clock_for_testing ? _clock_for_testing() : std::chrono::steady_clock::now();
}

int64_t RtcSession::SteadyNowMs() const
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyNow().time_since_epoch()).count();
}

bool RtcSession::HasSentKeyframe() const
{
	std::shared_lock<std::shared_mutex> lock(_rtp_record_map_lock);
	return _has_sent_keyframe;
}

void RtcSession::UpdateMediaRateSample(size_t bytes)
{
	const auto now			  = SteadyNow();
	const double current_rate = _media_bytes_per_second.load(std::memory_order_relaxed);
	if (_media_bytes_in_window == 0 && current_rate == 0.0)
	{
		_media_window_start = now;
	}
	_media_bytes_in_window += bytes;
	const double window_s = std::chrono::duration<double>(now - _media_window_start).count();
	if (window_s >= 1.0)
	{
		const double sample	   = static_cast<double>(_media_bytes_in_window) / window_s;
		const double next_rate = (current_rate == 0.0) ? sample : (0.75 * current_rate + 0.25 * sample);
		_media_bytes_per_second.store(next_rate, std::memory_order_relaxed);
		if (_shed_in_media_window == false)
		{
			_unshed_media_bytes_per_second = (_unshed_media_bytes_per_second == 0.0)
												 ? sample
												 : (0.75 * _unshed_media_bytes_per_second + 0.25 * sample);
		}
		_shed_in_media_window  = _shedding;
		_media_bytes_in_window = 0;
		_media_window_start	   = now;
	}
}

RtcSession::PaceResult RtcSession::PaceSend(size_t bytes, bool allow_rtx_preempt)
{
	const uint64_t burst_bytes = _rtx_burst_bytes.load(std::memory_order_relaxed);
	const double media_rate	   = _media_bytes_per_second.load(std::memory_order_relaxed);
	if (_send_pacing_enabled == false || burst_bytes == 0 || media_rate <= 0.0)
	{
		return PaceResult::Proceed;
	}

	// Not below the current rendition's own bitrate: just after an up-switch the measured rate is still the
	// old rung's, and pacing the new one at it throttled it (and the bandwidth estimator measured the pacer)
	const auto rendition					= GetCurrentRendition();
	const double rendition_bytes_per_second = (rendition != nullptr) ? static_cast<double>(rendition->GetBitrates()) / 8.0 : 0.0;
	const double rate						= kPacingFactor * std::max(media_rate, rendition_bytes_per_second);
	const double burst						= static_cast<double>(std::max(burst_bytes, kMinPacingBurstBytes));

	auto refill = [this, rate, burst]() {
		const auto now = SteadyNow();
		if (_pacing_refilled_at == std::chrono::steady_clock::time_point{})
		{
			_pacing_tokens = burst;
		}
		else
		{
			const double elapsed_s = std::max(0.0, std::chrono::duration<double>(now - _pacing_refilled_at).count());
			_pacing_tokens		   = std::min(burst, _pacing_tokens + rate * elapsed_s);
		}
		_pacing_refilled_at = now;
	};

	refill();

	while (_pacing_tokens < 0.0)
	{
		if (allow_rtx_preempt)
		{
			std::lock_guard<std::mutex> lock(_send_queue_mutex);
			if (_pace_sleep_for_testing == nullptr && _send_queue_open == false)
			{
				return PaceResult::Stopped;
			}
			if (_rtx_queue.empty() == false)
			{
				return PaceResult::PreemptedByRtx;
			}
		}

		const auto wait_us = static_cast<int64_t>(std::ceil((-_pacing_tokens / rate) * 1.0e6));
		if (wait_us <= 0)
		{
			break;
		}
		const auto wait_duration = std::chrono::microseconds(wait_us);

		if (_pace_sleep_for_testing)
		{
			const auto before_wait = SteadyNow();
			_pace_sleep_for_testing(wait_duration);
			refill();
			if (SteadyNow() <= before_wait)
			{
				// Defensive guard if a test sleep hook does not advance the test clock.
				_pacing_tokens = std::max(0.0, _pacing_tokens);
				break;
			}
		}
		else
		{
			std::unique_lock<std::mutex> lock(_send_queue_mutex);
			const bool woken = _send_queue_cv.wait_for(lock, wait_duration, [this, allow_rtx_preempt]() {
				return (_send_queue_open == false) || (allow_rtx_preempt && (_rtx_queue.empty() == false));
			});
			const bool stopped = (_send_queue_open == false);
			const bool has_rtx = allow_rtx_preempt && (_rtx_queue.empty() == false);
			lock.unlock();

			// Refill from actual elapsed time on every wake (early preemption, stop, or timeout).
			refill();

			if (stopped)
			{
				return PaceResult::Stopped;
			}
			if (woken && has_rtx)
			{
				return PaceResult::PreemptedByRtx;
			}
		}
	}

	// Re-check RTX queue before committing to send media.
	if (allow_rtx_preempt)
	{
		std::lock_guard<std::mutex> lock(_send_queue_mutex);
		if (_pace_sleep_for_testing == nullptr && _send_queue_open == false)
		{
			return PaceResult::Stopped;
		}
		if (_rtx_queue.empty() == false)
		{
			return PaceResult::PreemptedByRtx;
		}
	}

	// The packet may overdraw: the next one waits for it
	_pacing_tokens -= static_cast<double>(bytes);
	return PaceResult::Proceed;
}

bool RtcSession::ShedVideo(const std::shared_ptr<const RtpPacket> &packet, bool is_fec, bool is_key_media)
{
	if (_video_shedding_enabled == false)
	{
		return false;
	}
	if (is_fec == false && packet->IsFirstPacketOfFrame())
	{
		if (is_key_media)
		{
			if (_shedding)
			{
				logtd("RtcShed session=%u resumed at a keyframe after %" PRIu64 " frame(s) (episode %" PRIu64 ")", GetId(), _shed_frames, _shed_episodes);
				_shed_evidence_since_ms.store(SteadyNowMs(), std::memory_order_release);
			}
			_shedding = false;
		}
		else if (_shedding == false && _bandwidth_estimator != nullptr && HasSentKeyframe())
		{
			const auto snap				   = _bandwidth_estimator->GetCongestionSnapshot();
			const int64_t now_ms		   = SteadyNowMs();
			const int64_t evidence_since   = _shed_evidence_since_ms.load(std::memory_order_acquire);

			std::shared_ptr<const RtcRendition> rendition;
			std::shared_ptr<const RtcRendition> next_rendition;
			std::optional<RtcBandwidthEstimator::SwitchDirection> pending_dir;
			{
				std::shared_lock<std::shared_mutex> change_lock(_change_rendition_lock);
				rendition	   = _current_rendition;
				next_rendition = _next_rendition;
				pending_dir	   = _pending_switch_direction;
			}

			const uint32_t current_video_track_id = (rendition != nullptr && rendition->GetVideoTrack() != nullptr)
														? rendition->GetVideoTrack()->GetId()
														: 0;
			const bool snapshot_fresh = snap.valid &&
										snap.updated_at_ms > 0 &&
										(now_ms - snap.updated_at_ms) <= kShedSnapshotMaxAgeMs &&
										snap.sample_send_ms >= evidence_since &&
										snap.updated_at_ms >= evidence_since &&
										(current_video_track_id == 0 || snap.track_id == 0 || snap.track_id == current_video_track_id);

			if (snapshot_fresh)
			{
				// Suppress shedding while an ABR/manual down-switch is pending OR while auto ABR can still switch down.
				const bool down_switch_pending = (next_rendition != nullptr) &&
												 ((pending_dir.has_value() && *pending_dir == RtcBandwidthEstimator::SwitchDirection::Downgrade) ||
												  (rendition != nullptr && next_rendition->GetBitrates() < rendition->GetBitrates()));
				const bool can_switch_down = down_switch_pending ||
											 (_auto_abr.load(std::memory_order_acquire) &&
											  next_rendition == nullptr &&
											  rendition != nullptr &&
											  _playlist != nullptr &&
											  _playlist->GetNextLowerBitrateRendition(rendition) != nullptr);
				// OME_TEST_SHED_QUEUE_MS overrides the threshold, to measure it (0: never shed)
				static const int64_t shed_queue_ms = std::getenv("OME_TEST_SHED_QUEUE_MS") ? std::atoll(std::getenv("OME_TEST_SHED_QUEUE_MS")) : kShedQueueDelayMs;
				// A link that carries what this session sends drains the queue by itself (see kShedCapacity)
				const double media_bps	   = std::max(_unshed_media_bytes_per_second * 8.0, rendition != nullptr ? static_cast<double>(rendition->GetBitrates()) : 0.0);
				const bool link_narrower   = snap.link_capacity_bps <= 0.0 || media_bps <= 0.0 || snap.link_capacity_bps < media_bps * kShedCapacity;
				if (shed_queue_ms > 0 && snap.queue_delay_ms > shed_queue_ms &&
					(snap.queue_growth > kShedQueueGrowth || snap.recent_loss > kShedLoss) &&
					link_narrower && can_switch_down == false)
				{
					_shedding			  = true;
					_shed_in_media_window = true;
					_shed_frames		  = 0;
					_shed_episodes++;
					logtd("RtcShed session=%u queue=%" PRId64 " ms growth=%.2f loss=%.1f%% capacity=%.2f/%.2f Mbps: video waits for the next keyframe",
						  GetId(), snap.queue_delay_ms, snap.queue_growth, snap.recent_loss * 100.0, snap.link_capacity_bps / 1e6, media_bps / 1e6);
				}
			}
		}

		if (_shedding == false)
		{
			_last_sent_video_timestamp = packet->Timestamp();
		}
		else
		{
			_shed_frames++;
			_resilience_counters.IncShedVideoFrames();
			if (const auto &stream_ptr = GetStream(); stream_ptr != nullptr)
			{
				static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncShedVideoFrames();
			}
		}
	}

	// The parity of the last frame sent still goes out; its media did
	return _shedding && (is_fec == false || packet->Timestamp() != _last_sent_video_timestamp);
}

void RtcSession::RecordRtcpRttMs(int64_t rtt_ms)
{
	if (rtt_ms < 0)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(_playout_delay_mutex);
	const int64_t now_ms = SteadyNowMs();
	while (_rtcp_rtt_samples.empty() == false && _rtcp_rtt_samples.back().second >= rtt_ms)
	{
		_rtcp_rtt_samples.pop_back();
	}
	_rtcp_rtt_samples.emplace_back(now_ms, rtt_ms);
	while (_rtcp_rtt_samples.empty() == false && (now_ms - _rtcp_rtt_samples.front().first) > kAdaptivePlayoutRttWindowMs)
	{
		_rtcp_rtt_samples.pop_front();
	}
}

int64_t RtcSession::GetAdaptiveRepairRttMsUnlocked(int64_t now_ms)
{
	// Prefer RTCP RR RTT (which subtracts receiver report delay DLSR) when fresh; fall back to
	// TWCC base RTT otherwise. Both rolling minima expire after 30 s without fresh samples.
	while (_rtcp_rtt_samples.empty() == false && (now_ms - _rtcp_rtt_samples.front().first) > kAdaptivePlayoutRttWindowMs)
	{
		_rtcp_rtt_samples.pop_front();
	}
	if (_rtcp_rtt_samples.empty() == false)
	{
		return _rtcp_rtt_samples.front().second;
	}
	if (_bandwidth_estimator != nullptr)
	{
		return _bandwidth_estimator->GetBaseRttMs();
	}
	return 0;
}

void RtcSession::UpdateAdaptivePlayoutDelay()
{
	std::lock_guard<std::mutex> lock(_playout_delay_mutex);
	const int64_t now_ms = SteadyNowMs();
	const int64_t sec	 = now_ms / 1000;
	_last_nack_ms.store(now_ms, std::memory_order_relaxed);

	// Bounded ring of distinct second buckets, updated once per eligible RTCP NACK packet.
	bool merged = false;
	if (_nack_second_ring_count > 0)
	{
		const size_t last_idx = (_nack_second_ring_head + kAdaptivePlayoutNackRingSize - 1) % kAdaptivePlayoutNackRingSize;
		if (_nack_second_ring[last_idx].valid && _nack_second_ring[last_idx].second == sec)
		{
			_nack_second_ring[last_idx].last_ms = now_ms;
			merged								= true;
		}
	}
	if (merged == false)
	{
		_nack_second_ring[_nack_second_ring_head] = NackSecondBucket{true, sec, now_ms};
		_nack_second_ring_head					  = (_nack_second_ring_head + 1) % kAdaptivePlayoutNackRingSize;
		if (_nack_second_ring_count < kAdaptivePlayoutNackRingSize)
		{
			_nack_second_ring_count++;
		}
	}

	// Sustained loss: NACKs in enough different seconds of the window. One outage or burst NACKs a
	// lot at once, and needs no deeper buffer afterwards.
	size_t seconds = 0;
	for (size_t i = 0; i < _nack_second_ring_count; i++)
	{
		const auto &bucket = _nack_second_ring[i];
		if (bucket.valid && (now_ms - bucket.last_ms) <= kAdaptivePlayoutWindowMs)
		{
			seconds++;
		}
	}

	const bool raised = (_playout_min_ms.load(std::memory_order_relaxed) != _config_playout_min_ms);
	if (raised == false && seconds < kAdaptivePlayoutMinNackSeconds)
	{
		return;
	}

	// A repair arrives about an RTT after the loss. Prefer RTCP RR RTT, falling back to TWCC base RTT,
	// requiring a non-expired sample within the last 30 s before allowing an adaptive raise.
	const int64_t repair_ms = GetAdaptiveRepairRttMsUnlocked(now_ms);
	if (repair_ms <= kAdaptivePlayoutMinRepairMs)
	{
		return;	 // within what the receiver buffers anyway, or RTT expired/unknown
	}
	const int min_ms = std::clamp(static_cast<int>(repair_ms) + kAdaptivePlayoutMarginMs, _config_playout_min_ms, std::max(_config_playout_min_ms, kAdaptivePlayoutCapMs));
	SetAdaptivePlayoutMinUnlocked(min_ms, seconds);
}

void RtcSession::SetAdaptivePlayoutMinUnlocked(int min_ms, size_t nack_seconds)
{
	// 10 ms granularity on the wire via shared normalization helper. Raised in one go (the viewer freezes
	// until then); lowered only by the send thread's steps (nack_seconds == 0). Small raises are not worth
	// a change in the receiver's target.
	const int current_min_ms = _playout_min_ms.load(std::memory_order_relaxed);
	const int current_max_ms = _playout_max_ms.load(std::memory_order_relaxed);

	const int target_min_ms	 = std::max(_config_playout_min_ms, min_ms);
	const int target_max_ms	 = (target_min_ms == _config_playout_min_ms)
								   ? _config_playout_max_ms
								   : std::max(_config_playout_max_ms, target_min_ms + kAdaptivePlayoutMaxHeadroomMs);
	const auto norm			 = RtpHeaderExtensionPlayoutDelay::NormalizeMilliseconds(target_min_ms, target_max_ms);
	const int normalized_min = std::max(_config_playout_min_ms, norm.min_ms);
	const int normalized_max = (normalized_min == _config_playout_min_ms)
								   ? _config_playout_max_ms
								   : std::max(_config_playout_max_ms, norm.max_ms);

	if (nack_seconds > 0 && normalized_min < current_min_ms + 20)
	{
		return;
	}
	if (normalized_min == current_min_ms && normalized_max == current_max_ms)
	{
		return;
	}
	if (nack_seconds > 0 || normalized_min == _config_playout_min_ms)
	{
		logtd("RtcPlayoutDelay session=%u %d:%d ms -> %d:%d ms (%zu NACK second(s) in %" PRId64 " ms)",
			  GetId(), current_min_ms, current_max_ms, normalized_min, normalized_max, nack_seconds, kAdaptivePlayoutWindowMs);
	}
	_playout_max_ms.store(normalized_max, std::memory_order_relaxed);
	_playout_min_ms.store(normalized_min, std::memory_order_relaxed);
}

void RtcSession::ApplyAdaptivePlayoutDelay(const std::shared_ptr<RtpPacket> &rtp_packet, bool allow_decay)
{
	if (IsAdaptivePlayoutDelayActive() == false)
	{
		return;
	}
	if (_playout_min_ms.load(std::memory_order_relaxed) == _config_playout_min_ms)
	{
		return;
	}

	int min_ms = 0;
	int max_ms = 0;
	{
		std::lock_guard<std::mutex> lock(_playout_delay_mutex);
		const int current_min_ms = _playout_min_ms.load(std::memory_order_relaxed);
		if (allow_decay && current_min_ms != _config_playout_min_ms)
		{
			// The path stopped losing: back towards the configured delay, slowly enough for the receiver's
			// audio sync to follow
			const int64_t now_ms	   = SteadyNowMs();
			const int64_t last_nack_ms = _last_nack_ms.load(std::memory_order_relaxed);
			if (now_ms - last_nack_ms > kAdaptivePlayoutQuietMs &&
				now_ms - _last_playout_step_ms >= kAdaptivePlayoutStepIntervalMs)
			{
				_last_playout_step_ms = now_ms;
				SetAdaptivePlayoutMinUnlocked(current_min_ms - kAdaptivePlayoutStepMs, 0);
			}
		}
		min_ms = _playout_min_ms.load(std::memory_order_relaxed);
		max_ms = _playout_max_ms.load(std::memory_order_relaxed);
	}
	SetPlayoutDelay(rtp_packet, min_ms, max_ms);
}

bool RtcSession::SetPlayoutDelay(const std::shared_ptr<RtpPacket> &rtp_packet, int min_ms, int max_ms)
{
	auto extension_buffer = rtp_packet->Extension(RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID);
	if (extension_buffer == nullptr)
	{
		return false;
	}

	auto payload_offset	 = rtp_packet->GetExtensionType() == RtpHeaderExtension::HeaderType::ONE_BYTE_HEADER ? 1 : 2;
	const uint32_t value = RtpHeaderExtensionPlayoutDelay::EncodeMilliseconds(min_ms, max_ms);
	ByteWriter<uint24_t>::WriteBigEndian(extension_buffer + payload_offset, value);

	return true;
}

bool RtcSession::IsSupersededByKeyframe(uint64_t packet_index) const
{
	// The viewer restarts from the newest keyframe: older packets only cost path capacity
	bool has_sent_keyframe	  = false;
	uint64_t newest_kf_index  = 0;
	int64_t newest_kf_sent_ms = 0;
	{
		std::shared_lock<std::shared_mutex> lock(_rtp_record_map_lock);
		has_sent_keyframe = _has_sent_keyframe;
		newest_kf_index	  = _newest_keyframe_packet_index;
		newest_kf_sent_ms = _newest_keyframe_sent_ms;
	}
	if (has_sent_keyframe == false)
	{
		return false;
	}

	const int64_t now_ms = SteadyNowMs();
	return (now_ms - newest_kf_sent_ms >= kKeyframeSupersedesMs) && (packet_index < newest_kf_index);
}

bool RtcSession::ConsumeRtxBudget(size_t bytes)
{
	// Until the media rate is known (the first second), retransmissions are not limited
	const double media_rate = _media_bytes_per_second.load(std::memory_order_relaxed);
	if (media_rate <= 0.0)
	{
		return true;
	}

	const auto now	   = SteadyNow();
	const double rate  = kRtxRateFactor * media_rate;
	const double burst = static_cast<double>(std::max(_rtx_burst_bytes.load(std::memory_order_relaxed), kMinRtxBurstBytes));

	std::lock_guard<std::mutex> lock(_rtx_budget_mutex);
	if (_rtx_refilled_at == std::chrono::steady_clock::time_point{})
	{
		_rtx_tokens = burst;
	}
	else
	{
		const double elapsed_s = std::max(0.0, std::chrono::duration<double>(now - _rtx_refilled_at).count());
		_rtx_tokens			   = std::min(burst, _rtx_tokens + rate * elapsed_s);
	}
	_rtx_refilled_at = now;

	if (_rtx_tokens < static_cast<double>(bytes))
	{
		return false;  // the receiver asks again
	}
	_rtx_tokens -= static_cast<double>(bytes);
	return true;
}

void RtcSession::RecordSendQueueDrops(uint64_t count)
{
	if (count == 0)
	{
		return;
	}
	_resilience_counters.IncSendQueueDroppedPackets(count);
	if (const auto &stream_ptr = GetStream(); stream_ptr != nullptr)
	{
		static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncSendQueueDroppedPackets(count);
	}
}

void RtcSession::EnqueueRtx(PendingRtx &&pending)
{
	if (pending.packet == nullptr)
	{
		return;
	}

	uint64_t dropped = 0;
	{
		std::lock_guard<std::mutex> lock(_send_queue_mutex);
		if (_send_queue_open == false)
		{
			return;
		}

		while (_rtx_queue.size() >= kHardDropRtxQueuePackets)
		{
			const auto &evicted = _rtx_queue.front();
			if (evicted.is_padding_replay)
			{
				auto it = _pending_padding_replay_counts.find(evicted.original_sequence_number);
				if (it != _pending_padding_replay_counts.end())
				{
					if (it->second <= 1)
					{
						_pending_padding_replay_counts.erase(it);
					}
					else
					{
						it->second--;
					}
				}
			}
			_rtx_queue.pop_front();
			dropped++;
		}

		if (pending.is_padding_replay)
		{
			_pending_padding_replay_counts[pending.original_sequence_number]++;
		}
		_rtx_queue.push_back(std::move(pending));
	}

	if (dropped > 0)
	{
		RecordSendQueueDrops(dropped);
	}

	_send_queue_cv.notify_one();
}

void RtcSession::SendQueuedRtx()
{
	std::shared_lock<std::shared_mutex> lock(_start_stop_lock);
	SendQueuedRtxLocked();
}

void RtcSession::SendQueuedRtxLocked()
{
	while (true)
	{
		PendingRtx pending;
		{
			std::lock_guard<std::mutex> lock(_send_queue_mutex);
			if (_send_queue_open == false || _rtx_queue.empty())
			{
				return;
			}
			pending = std::move(_rtx_queue.front());
			_rtx_queue.pop_front();
			if (pending.is_padding_replay)
			{
				auto it = _pending_padding_replay_counts.find(pending.original_sequence_number);
				if (it != _pending_padding_replay_counts.end())
				{
					if (it->second <= 1)
					{
						_pending_padding_replay_counts.erase(it);
					}
					else
					{
						it->second--;
					}
				}
			}
		}
		SendRtxLocked(pending);
	}
}

void RtcSession::SendRtx(const PendingRtx &pending)
{
	std::shared_lock<std::shared_mutex> lock(_start_stop_lock);
	SendRtxLocked(pending);
}

void RtcSession::SendRtxLocked(const PendingRtx &pending)
{
	if (pub::Session::GetState() != SessionState::Started)
	{
		return;
	}

	const auto &rtx_packet = pending.packet;
	if (rtx_packet == nullptr)
	{
		return;
	}

	if (_srtp_transport != nullptr && _srtp_transport->IsReady() == false)
	{
		return;
	}

	if (pending.is_padding_replay == false && IsSupersededByKeyframe(pending.packet_index))
	{
		_resilience_counters.IncRtxDroppedSuperseded();
		if (const auto &stream_ptr = GetStream(); stream_ptr != nullptr)
		{
			static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncRtxDroppedSuperseded();
		}
		return;
	}

	// Charge both repairs and padding replays against the single send-side 1x RTX budget.
	// Only count NACK-triggered repairs in rtx_dropped_requests{reason="budget"} (not internal padding replays).
	if (ConsumeRtxBudget(rtx_packet->GetDataLength()) == false)
	{
		if (pending.is_padding_replay == false)
		{
			_resilience_counters.IncRtxDroppedBudget();
			if (const auto &stream_ptr = GetStream(); stream_ptr != nullptr)
			{
				static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncRtxDroppedBudget();
			}
		}
		return;
	}

	if (PaceSend(rtx_packet->GetDataLength(), /*allow_rtx_preempt=*/false) != PaceResult::Proceed)
	{
		return;
	}

	rtx_packet->SetSequenceNumber(_rtx_sequence_number++);

	// A fresh transport-wide number, as libwebrtc does. The copy carried the original's: a lost packet then
	// read as received an RTT late, and its frame's packet train as hugely spread (a tiny capacity sample).
	bool rtx_transport_cc = false;
	if (_video_transport_cc_enabled)
	{
		rtx_transport_cc = SetTransportWideSequenceNumber(rtx_packet, _wide_sequence_number);
	}

	SetAbsSendTime(rtx_packet, ov::Clock::NowMSec());

	// Stamp the session's active adaptive playout-delay hint onto RTX packets before WHEP extension-id
	// rewrite so retransmissions never overwrite the receiver's raised playout delay with the static hint.
	if (IsAdaptivePlayoutDelayActive())
	{
		ApplyAdaptivePlayoutDelay(rtx_packet, /*allow_decay=*/false);
	}

	// WHEP: rewrite RTX payload type and header extension ids into the player's numbering
	if (_rtp_rewrite_rule != nullptr)
	{
		// RTX is only negotiated for video
		_rtp_rewrite_rule->Apply(*rtx_packet, true);
	}

	bool sent = _rtp_rtcp->SendRtpPacket(rtx_packet);

	if (rtx_transport_cc)
	{
		if (_bandwidth_estimator != nullptr)
		{
			_bandwidth_estimator->OnRtpSent(_wide_sequence_number, rtx_packet, true);
		}
		_wide_sequence_number++;
	}

	if (sent)
	{
		_resilience_counters.IncRtxSentPackets();
		RecordSentBytes(rtx_packet->GetDataLength());
		if (const auto &stream_ptr = GetStream(); stream_ptr != nullptr)
		{
			MonitorInstance->IncreaseBytesOut(*stream_ptr, PublisherType::Webrtc, rtx_packet->GetDataLength());
			static_cast<RtcStream *>(stream_ptr.get())->GetResilienceCounters().IncRtxSentPackets();

			// Schedule FEC padding replay only after a repair actually went out.
			// OME_TEST_NO_PADDING_REPLAY=1 turns the replay off, to measure what it is worth.
			static const bool no_padding_replay = std::getenv("OME_TEST_NO_PADDING_REPLAY") != nullptr;
			if (pending.is_padding_replay == false && no_padding_replay == false)
			{
				ReannounceFecPadding(std::static_pointer_cast<RtcStream>(stream_ptr), pending.original_sequence_number);
			}
		}
	}
}

// With RED/ULPFEC the parity packets take video sequence numbers between frames. libwebrtc's H.264
// reference finder (RtpSeqNumOnlyRefFinder) bridges those numbers as padding, but forgets padding more
// than 100 sequence numbers older than the newest it has seen (kMaxPaddingAge). A frame repaired later
// than that finds no bridge to the next one, and every following frame is stashed until a keyframe:
// up to a GOP, as OME does not answer PLI. So once a retransmission repairs an old packet, the FEC
// sequence numbers the receiver has forgotten since then are announced again, right behind it: each
// as an RTX packet with an empty payload, which the receiver restores to an empty packet and takes as
// padding (~30 bytes). The receiver never asks for these (it saw the originals), so each is sent twice.
//
// Each one costs the receiver a frame search, so only the forgotten ones are replayed, and at most
// kMaxReplayed per NACK.
void RtcSession::ReannounceFecPadding(const std::shared_ptr<RtcStream> &stream, uint16_t repaired_sequence_number)
{
	if (_red_rtx_enabled == false || _ulpfec_enabled == false)
	{
		return;
	}

	// libwebrtc keeps padding up to 100 sequence numbers behind the newest; replay what is older than
	// (newest - kStillKnown), which leaves a margin for packets still on their way
	constexpr uint16_t kStillKnown = 80;
	// libwebrtc keeps at most 1000 missing packets in its NACK list
	constexpr uint16_t kMaxReplayRange = 1000;
	constexpr size_t kMaxReplayed = 64;
	constexpr int kCopies = 2;

	uint16_t newest = 0;
	{
		std::shared_lock<std::shared_mutex> lock(_rtp_record_map_lock);
		if (_has_sent_video_record == false)
		{
			return;
		}
		newest = _newest_video_sent_sequence_number;
	}

	const uint16_t age = static_cast<uint16_t>(newest - repaired_sequence_number);
	if (age <= kStillKnown || age > kMaxReplayRange)
	{
		return;
	}

	// From just after the repaired packet up to (newest - kStillKnown)
	const uint16_t count = static_cast<uint16_t>(age - kStillKnown);
	size_t replayed = 0;
	for (uint16_t i = 1; i < count && replayed < kMaxReplayed; i++)
	{
		const uint16_t seq = static_cast<uint16_t>(repaired_sequence_number + i);
		auto sent_log	   = TraceRtpSentByVideoSeqNo(seq);
		if (sent_log == nullptr || sent_log->_is_fec == false)
		{
			continue;
		}

		// Coalesce duplicate pending padding replays for the same FEC sequence number.
		{
			std::lock_guard<std::mutex> lock(_send_queue_mutex);
			if (_send_queue_open == false)
			{
				return;
			}
			if (_pending_padding_replay_counts.find(seq) != _pending_padding_replay_counts.end())
			{
				continue;
			}
		}

		auto rtx_packet = stream->GetRtxRtpPacket(sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number);
		if (rtx_packet == nullptr)
		{
			continue;
		}

		bool enqueued	 = false;
		uint64_t dropped = 0;
		{
			std::lock_guard<std::mutex> lock(_send_queue_mutex);
			if (_send_queue_open == false)
			{
				return;
			}
			if (_pending_padding_replay_counts.find(seq) == _pending_padding_replay_counts.end())
			{
				for (int copy = 0; copy < kCopies; copy++)
				{
					while (_rtx_queue.size() >= kHardDropRtxQueuePackets)
					{
						const auto &evicted = _rtx_queue.front();
						if (evicted.is_padding_replay)
						{
							auto it = _pending_padding_replay_counts.find(evicted.original_sequence_number);
							if (it != _pending_padding_replay_counts.end())
							{
								if (it->second <= 1)
								{
									_pending_padding_replay_counts.erase(it);
								}
								else
								{
									it->second--;
								}
							}
						}
						_rtx_queue.pop_front();
						dropped++;
					}

					auto padding = std::make_shared<RtxRtpPacket>(*rtx_packet);
					padding->SetPayloadSize(0);
					padding->SetOriginalSequenceNumber(seq);
					_pending_padding_replay_counts[seq]++;
					_rtx_queue.push_back(PendingRtx{std::move(padding), 0, seq, true});
				}
				enqueued = true;
			}
		}

		if (dropped > 0)
		{
			RecordSendQueueDrops(dropped);
		}

		if (enqueued)
		{
			_send_queue_cv.notify_one();
			replayed++;
		}
	}
}

// ULPFEC's SN base (RFC 5109) names the first protected packet by sequence number, and the stream
// numbers its packets once for all sessions, while each session renumbers what it sends. Without
// moving the base into this session's numbering the mask names other packets: a receiver never
// recovers anything, or recovers the wrong packet. Validate every set bit in the FEC mask against
// _video_sequence_map relative to the mapped base so dropping an earlier parity packet does not
// invalidate later parity packets whose protected media are still intact and contiguous.
bool RtcSession::RemapFecSnBase(RtpPacket &fec_packet, uint16_t &out_mapped_sn_base)
{
	// RED header (1) + FEC header (10) + ULP level 0 protection length (2) + mask (2 or 6)
	constexpr size_t kMinFecHeaderBytes = RED_HEADER_SIZE + 10 + 2;
	if (fec_packet.PayloadSize() < kMinFecHeaderBytes)
	{
		return false;
	}

	const uint8_t *payload = fec_packet.Payload();
	const bool long_mask   = (payload[RED_HEADER_SIZE] & 0x40) != 0;
	const size_t mask_len  = long_mask ? 6 : 2;
	if (fec_packet.PayloadSize() < kMinFecHeaderBytes + mask_len)
	{
		return false;
	}

	uint8_t *sn_base		   = fec_packet.Payload() + kFecSnBaseOffset;
	const uint16_t origin_base = ByteReader<uint16_t>::ReadBigEndian(sn_base);

	const auto &base = _video_sequence_map[origin_base % kSequenceMapSize];
	if (base.valid == false ||
		base.is_fec == true ||
		base.track_id != fec_packet.GetTrackId() ||
		base.origin != origin_base)
	{
		return false;
	}

	const uint16_t mapped_base = base.session;
	const uint8_t *mask		   = payload + kMinFecHeaderBytes;
	bool has_any_protected	   = false;
	for (size_t bit = 0; bit < mask_len * 8; bit++)
	{
		if ((mask[bit / 8] & (0x80 >> (bit % 8))) == 0)
		{
			continue;
		}
		has_any_protected				= true;
		const uint16_t protected_origin = static_cast<uint16_t>(origin_base + bit);
		const uint16_t expected_session = static_cast<uint16_t>(mapped_base + bit);
		const auto &entry				= _video_sequence_map[protected_origin % kSequenceMapSize];
		if (entry.valid == false ||
			entry.is_fec == true ||
			entry.track_id != fec_packet.GetTrackId() ||
			entry.origin != protected_origin ||
			entry.session != expected_session)
		{
			return false;
		}
	}

	if (has_any_protected == false)
	{
		return false;
	}

	ByteWriter<uint16_t>::WriteBigEndian(sn_base, mapped_base);
	out_mapped_sn_base = mapped_base;
	return true;
}

bool RtcSession::ProcessTransportCc(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	if (_bandwidth_estimator == nullptr)
	{
		return false;
	}

	auto transport_cc = std::static_pointer_cast<TransportCc>(rtcp_info);
	_bandwidth_estimator->OnTransportCc(transport_cc);
	return true;
}

bool RtcSession::ProcessRemb(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	if (_bandwidth_estimator == nullptr)
	{
		return false;
	}

	auto remb = std::static_pointer_cast<REMB>(rtcp_info);
	_bandwidth_estimator->OnRemb(remb);	
	return true;
}

// ov::Node Interface
// RtpRtcp -> SRTP -> DTLS -> Edge(this)
bool RtcSession::OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data)
{
	if (ov::Node::GetNodeState() != ov::Node::NodeState::Started)
	{
		logtt("Node has not started, so the received data has been canceled.");
		return false;
	}

	return _ice_port->Send(_ice_session_id, data, s_is_rtc_send_thread);
}

// RtcSession Node has not a lower node so it will not be called
bool RtcSession::OnDataReceivedFromNextNode(NodeType from_node, const std::shared_ptr<const ov::Data> &data)
{
	return true;
}