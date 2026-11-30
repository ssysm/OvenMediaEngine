//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#include "rtc_session.h"

#include <utility>

#include "base/info/stream.h"
#include "modules/rtp_rtcp/rtcp_info/nack.h"
#include "modules/rtp_rtcp/rtcp_info/remb.h"
#include "modules/rtp_rtcp/rtcp_info/transport_cc.h"
#include "modules/rtp_rtcp/ulpfec_generator.h"
#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_private.h"
#include "rtc_stream.h"
#include "webrtc_publisher.h"

std::shared_ptr<RtcSession> RtcSession::Create(const std::shared_ptr<WebRtcPublisher> &publisher,
											   const std::shared_ptr<pub::Application> &application,
											   const std::shared_ptr<pub::Stream> &stream,
											   const ov::String &file_name,
											   const std::shared_ptr<const SessionDescription> &offer_sdp,
											   const std::shared_ptr<const SessionDescription> &peer_sdp,
											   const std::shared_ptr<IcePort> &ice_port,
											   session_id_t ice_session_id,
											   const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session)
{
	// Session Id of the offer sdp is unique value
	auto session_info = info::Session(*std::static_pointer_cast<info::Stream>(stream), offer_sdp->GetSessionId());
	auto session	  = std::make_shared<RtcSession>(session_info, publisher, application, stream, file_name, offer_sdp, peer_sdp, ice_port, ice_session_id, ws_session);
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
					   const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session)
	: Session(session_info, application, stream), Node(NodeType::Edge)
{
	_publisher		= publisher;
	_offer_sdp		= offer_sdp;
	_peer_sdp		= peer_sdp;
	_ice_port		= ice_port;
	_ice_session_id = ice_session_id;
	_ws_session		= ws_session;
	_file_name		= file_name;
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

		bool media_transport_cc_enabled = peer_media_desc->GetExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID).IsEmpty() == false;
		media_transport_cc_enabled = media_transport_cc_enabled || first_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc);

		bool media_remb_enabled = first_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb);

		if (peer_media_desc->GetMediaType() == MediaDescription::MediaType::Audio)
		{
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

			auto payload = peer_media_desc->GetPayload(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE));
			if (payload != nullptr)
			{
				if (payload->GetCodec() == PayloadAttr::SupportCodec::RED)
				{
					_red_enabled = true;
				}
			}

			// Retransmission, We always define the RTX payload as payload + 1
			payload = peer_media_desc->GetPayload(_video_payload_type + 1);
			if (payload != nullptr)
			{
				if (payload->GetCodec() == PayloadAttr::SupportCodec::RTX)
				{
					_rtx_enabled = true;
				}
			}

			_video_transport_cc_enabled = media_transport_cc_enabled;
		}

		transport_cc_enabled = transport_cc_enabled || media_transport_cc_enabled;
		remb_enabled = remb_enabled || media_remb_enabled;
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

	_auto_abr = _playlist->IsWebRtcAutoAbr();
	_current_rendition = _playlist->GetFirstRendition();

	auto current_video_track = _current_rendition->GetVideoTrack();
	auto current_audio_track = _current_rendition->GetAudioTrack();

	SendPlaylistInfo(_playlist);
	SendRenditionChanged(_current_rendition);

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

	return Session::Start();
}

bool RtcSession::Stop()
{
	// start and stop must be called independently.
	std::lock_guard<std::shared_mutex> lock(_start_stop_lock);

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
	auto rendition = _playlist->GetRendition(rendition_name);
	if (rendition == nullptr)
	{
		logte("Failed to get the rendition (%s) because there is no available rendition", rendition_name.CStr());
		return false;
	}

	if (rendition == GetCurrentRendition())
	{
		logtt("The rendition (%s) is already selected", rendition_name.CStr());
		return true;
	}

	SetNextRendition(rendition);

	return true;
}

bool RtcSession::RequestChangeRendition(SwitchOver switch_over)
{
	// is changing
	if (GetNextRendition() != nullptr)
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

	if (next_rendition != nullptr)
	{
		SetNextRendition(next_rendition);
	}
	else
	{
		// No more higher/lower rendition
		return false; 
	}

	return true;
}

bool RtcSession::SetAutoAbr(bool auto_abr)
{
	_auto_abr = auto_abr;
	SendRenditionChanged(_current_rendition);
	return true;
}

void RtcSession::OnSignal(const std::shared_ptr<RtcBandwidthEstimatorSignal> &signal)
{
	if (_auto_abr == false)
	{
		return;
	}

	if (signal->GetState() == RtcBandwidthEstimatorSignal::State::OverUse)
	{
		if (RequestChangeRendition(SwitchOver::LOWER) == true)
		{
			logtd("Bandwidth OverUse detected. Requested to lower the rendition.");
		}
		else
		{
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
			logtd("Bandwidth UnderUse detected. Requested to higher the rendition.");
		}
		else
		{
			logtd("Bandwidth UnderUse detected. But there is no higher rendition or changing state.");
			return;
		}
	}
}

uint64_t RtcSession::GetCurrentBitrateBps() const
{
	auto current_bitrate = GetCurrentRendition()->GetBitrates();
	return current_bitrate;
}

uint64_t RtcSession::GetNextHigherBitrateBps() const
{
	auto current_rendition = GetCurrentRendition();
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
	json_response["message"] = playlist->ToJson(_auto_abr);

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
	json_response["type"]	 = "rendition_changed";

	// Message
	Json::Value json_message;

	json_message["rendition_name"] = rendition->GetName().CStr();
	json_message["auto"]		   = _auto_abr;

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

void RtcSession::ChangeRendition()
{
	std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);

	if (_next_rendition == nullptr)
	{
		return;
	}

	if (_next_rendition == _current_rendition)
	{
		logtt("The rendition is already selected");
		return;
	}

	_current_rendition = _next_rendition;
	_next_rendition = nullptr;

	lock.unlock();

	SendRenditionChanged(_current_rendition);
}

bool RtcSession::IsNextRenditionAvailable() const
{
	return GetNextRendition() != nullptr;
}

void RtcSession::SetNextRendition(const std::shared_ptr<const RtcRendition> &rendition)
{
	std::unique_lock<std::shared_mutex> lock(_change_rendition_lock);
	_next_rendition = rendition;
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
		// Try to change rendition
		// At the first packet of a keyframe of the next rendition, so the viewer gets the whole frame
		if (reserved_rendition->GetVideoTrack() != nullptr && reserved_rendition->GetVideoTrack()->GetId() == rtp_packet->GetTrackId() && rtp_packet->IsKeyframe() && rtp_packet->IsFirstPacketOfFrame())
		{
			ChangeRendition();
		}
		// Can change rendition immediately if next rendition has only audio track
		else if (reserved_rendition->GetVideoTrack() == nullptr)
		{
			ChangeRendition();
		}
	}

	auto current_rendition	  = GetCurrentRendition();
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

	if (
		// if RED is disabled, origin RTP packet is selected
		(_red_enabled == false && rtp_payload_type == _video_payload_type) ||
		// if RED is enabled, RED packet is selected
		(_red_enabled == true && rtp_payload_type == static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE)))
	{
		return true;
	}

	return false;
}

void RtcSession::SendOutgoingData(const std::any &packet)
{
	//It must not be called during start and stop.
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

	std::shared_ptr<RtpPacket> session_packet;

	try
	{
		session_packet = std::any_cast<std::shared_ptr<RtpPacket>>(packet);
		if (session_packet == nullptr)
		{
			return;
		}
	}
	catch (const std::bad_any_cast &e)
	{
		logtt("An incorrect type of packet was input from the stream.");
		return;
	}

	// Check the packet is selected.
	size_t audio_slot_index = 0;
	if (IsSelectedPacket(session_packet, audio_slot_index) == false)
	{
		return;
	}

	// RTP Session must be copied and sent because data is altered due to SRTP.
	auto copy_packet = std::make_shared<RtpPacket>(*session_packet);

	bool media_transport_cc_enabled = false;
	if (copy_packet->IsVideoPacket())
	{
		copy_packet->SetSequenceNumber(_video_rtp_sequence_number++);
		media_transport_cc_enabled = _video_transport_cc_enabled;
	}
	else
	{
		// Each audio slot is its own RTP stream: the slot's SSRC and sequence numbers. The RTP
		// timestamp stays the track's PTS, and the RTCP SR maps it to the same PTS-based NTP
		// clock as the video, so the player can sync every audio slot with the video.
		auto &slot = _audio_slots[audio_slot_index];
		copy_packet->SetSsrc(slot.ssrc);
		copy_packet->SetSequenceNumber(slot.rtp_sequence_number++);
		media_transport_cc_enabled = slot.transport_cc_enabled;
	}

	if (copy_packet->IsUlpfec())
	{
		// The FEC header names its packets in the stream's numbering, and the frame's packets went out just before it
		UlpfecGenerator::ShiftSequenceNumberBase(copy_packet.get(), static_cast<uint16_t>(copy_packet->SequenceNumber() - session_packet->SequenceNumber()));
	}

	// Set transport-wide sequence number
	
	if (media_transport_cc_enabled)
	{
		 SetTransportWideSequenceNumber(copy_packet, _wide_sequence_number);
	}

	SetAbsSendTime(copy_packet, ov::Clock::NowMSec());

	// WHEP: into the player's payload types and extension ids (after the extensions above are written)
	if (_rtp_rewrite_rule != nullptr)
	{
		_rtp_rewrite_rule->Apply(*copy_packet, copy_packet->IsVideoPacket());
	}

	// rtp_rtcp -> srtp -> dtls -> Edge Node(RtcSession)
	// Packet loss simulation codes
	// if (ov::Random::GenerateUInt32(1, 33) != 10)
	bool sent = _rtp_rtcp->SendRtpPacket(copy_packet);
	if (sent && copy_packet->IsLastPacketOfFrame() && mon::openmetrics::FrameLatencyManager::GetInstance()->IsEnabled())
	{
		const auto &stamps = copy_packet->GetFrameLatencyStamps();
		if (stamps.arrival_us > 0)
		{
			auto stream_ptr = GetStream();
			if (stream_ptr != nullptr)
			{
				auto media_type = copy_packet->IsVideoPacket() ? cmn::MediaType::Video : cmn::MediaType::Audio;
				mon::openmetrics::FrameLatencyManager::GetInstance()->OnWebRtcFrameSent(
					*stream_ptr,
					copy_packet->GetTrackId(),
					media_type,
					GetId(),
					stamps,
					mon::openmetrics::NowSystemMicros(),
					&_egress_latency);
			}
		}
	}

	RecordRtpSent(copy_packet, session_packet->SequenceNumber(), media_transport_cc_enabled ? _wide_sequence_number : 0, session_packet->PayloadType());

	if (media_transport_cc_enabled)
	{
		if (_bandwidth_estimator != nullptr)
		{
			_bandwidth_estimator->OnRtpSent(_wide_sequence_number, copy_packet);
		}

		_wide_sequence_number++;
	}

	RecordSentBytes(copy_packet->GetDataLength());
	MonitorInstance->IncreaseBytesOut(*GetStream(), PublisherType::Webrtc, copy_packet->GetDataLength());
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

bool RtcSession::RecordRtpSent(const std::shared_ptr<const RtpPacket> &rtp_packet, uint16_t origin_sequence_number, uint16_t wide_sequence_number, int16_t origin_payload_type)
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
	sent_log->_ssrc = rtp_packet->Ssrc();

	sent_log->_sent_bytes = rtp_packet->GetDataLength();
	sent_log->_sent_time = std::chrono::system_clock::now();

	auto video_rtp_key = sent_log->_sequence_number % MAX_RTP_RECORDS;

	std::lock_guard<std::shared_mutex> lock(_rtp_record_map_lock);

	if (rtp_packet->IsVideoPacket())
	{
		_video_rtp_sent_record_map[video_rtp_key] = sent_log;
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
		}
	}

	//rr->DebugPrint();

	return true;
}

bool RtcSession::ProcessNACK(const std::shared_ptr<RtcpInfo> &rtcp_info)
{
	if (_rtx_enabled == false)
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

	// Retransmission
	for (size_t i = 0; i < nack->GetLostIdCount(); i++)
	{
		auto seq_no	  = nack->GetLostId(i);
		auto sent_log = TraceRtpSentByVideoSeqNo(seq_no);
		if (sent_log == nullptr)
		{
			continue;
		}

		logtt("RTX requested(%d) - TrackID(%u) PayloadType(%d) OriginSeqNo(%u)", seq_no, sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number);

		auto rtx_packet = stream->GetRtxRtpPacket(sent_log->_track_id, sent_log->_payload_type, sent_log->_origin_sequence_number);
		if (rtx_packet != nullptr)
		{
			auto copy_rtx_packet = std::make_shared<RtxRtpPacket>(*rtx_packet);
			copy_rtx_packet->SetSequenceNumber(_rtx_sequence_number++);
			copy_rtx_packet->SetOriginalSequenceNumber(sent_log->_sequence_number);

			if (copy_rtx_packet->IsUlpfec())
			{
				// The retransmitted payload is the stream's FEC packet, which names its packets in the stream's numbering
				UlpfecGenerator::ShiftSequenceNumberBase(copy_rtx_packet.get(), static_cast<uint16_t>(sent_log->_sequence_number - sent_log->_origin_sequence_number));
			}

			if (_rtp_rewrite_rule != nullptr)
			{
				// RTX is only negotiated for video
				_rtp_rewrite_rule->Apply(*copy_rtx_packet, true);
			}

			_rtp_rtcp->SendRtpPacket(copy_rtx_packet);
		}
	}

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

	return _ice_port->Send(_ice_session_id, data);
}

// RtcSession Node has not a lower node so it will not be called
bool RtcSession::OnDataReceivedFromNextNode(NodeType from_node, const std::shared_ptr<const ov::Data> &data)
{
	return true;
}