//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#include "whep_negotiator.h"

#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension.h>

#include "rtc_private.h"

namespace
{
	constexpr uint8_t ONE_BYTE_HEADER_MAX_ID = 14;

	const PayloadAttr::RtcpFbType NEGOTIABLE_RTCP_FB_TYPES[] = {
		PayloadAttr::RtcpFbType::GoogRemb,
		PayloadAttr::RtcpFbType::TransportCc,
		PayloadAttr::RtcpFbType::CcmFir,
		PayloadAttr::RtcpFbType::Nack,
		PayloadAttr::RtcpFbType::NackPli,
	};

	bool IsMediaCodec(PayloadAttr::SupportCodec codec)
	{
		switch (codec)
		{
			case PayloadAttr::SupportCodec::H264:
			case PayloadAttr::SupportCodec::H265:
			case PayloadAttr::SupportCodec::VP8:
			case PayloadAttr::SupportCodec::AV1:
			case PayloadAttr::SupportCodec::OPUS:
				return true;
			default:
				return false;
		}
	}

	std::shared_ptr<const MediaDescription> FindFirstMedia(const SessionDescription &sdp, MediaDescription::MediaType type)
	{
		for (const auto &media_desc : sdp.GetMediaList())
		{
			if (media_desc->GetMediaType() == type)
			{
				return media_desc;
			}
		}
		return nullptr;
	}

	// The primary (non-RTX) payload of a media description for a codec
	std::shared_ptr<const PayloadAttr> FindPayloadByCodec(const MediaDescription &media_desc, PayloadAttr::SupportCodec codec)
	{
		for (const auto &payload : media_desc.GetPayloadList())
		{
			if (payload->GetCodec() == codec)
			{
				return payload;
			}
		}
		return nullptr;
	}

	// The RTX payload whose apt= is `primary_payload_type`
	std::shared_ptr<const PayloadAttr> FindRtxPayload(const MediaDescription &media_desc, uint8_t primary_payload_type)
	{
		for (const auto &payload : media_desc.GetPayloadList())
		{
			if (payload->GetCodec() != PayloadAttr::SupportCodec::RTX)
			{
				continue;
			}

			auto params = WhepNegotiator::ParseFmtp(payload->GetFmtp());
			auto apt	= params.find("apt");
			if (apt != params.end() && ov::Converter::ToInt32(apt->second.CStr()) == primary_payload_type)
			{
				return payload;
			}
		}
		return nullptr;
	}

	// The extension URI of an a=extmap attribute ("<uri> [<extension attributes>]")
	ov::String ExtmapUri(const ov::String &attribute)
	{
		auto tokens = attribute.Trim().Split(" ");
		return tokens.empty() ? ov::String() : tokens[0];
	}

	std::optional<uint8_t> FindExtmapId(const MediaDescription &media_desc, const ov::String &uri)
	{
		for (const auto &[id, attribute] : media_desc.GetExtmap())
		{
			if (ExtmapUri(attribute) == uri)
			{
				return id;
			}
		}
		return std::nullopt;
	}

	std::shared_ptr<PayloadAttr> CopyRtpmap(const PayloadAttr &payload, uint8_t payload_type)
	{
		auto copied = std::make_shared<PayloadAttr>();
		copied->SetRtpmap(payload_type, payload.GetCodecStr(), payload.GetCodecRate(), payload.GetCodecParams());
		return copied;
	}

	// A rejected (port 0) m= section, RFC 3264 section 6
	std::shared_ptr<MediaDescription> MakeRejectedMedia(MediaDescription::MediaType type, const ov::String &mid, const std::shared_ptr<const PayloadAttr> &payload)
	{
		auto media_desc = std::make_shared<MediaDescription>();
		media_desc->SetMediaType(type);
		media_desc->UseDtls(true);
		media_desc->SetPort(0);
		media_desc->SetConnection(4, "0.0.0.0");
		media_desc->SetMid(mid);
		media_desc->SetDirection(MediaDescription::Direction::Inactive);
		media_desc->SetSetup(MediaDescription::SetupType::Passive);
		media_desc->UseRtcpMux(true);

		if (payload != nullptr)
		{
			media_desc->AddPayload(CopyRtpmap(*payload, payload->GetId()));
		}

		media_desc->Update();
		return media_desc;
	}
}  // namespace

std::map<ov::String, ov::String> WhepNegotiator::ParseFmtp(const ov::String &fmtp)
{
	std::map<ov::String, ov::String> params;

	for (const auto &item : fmtp.Split(";"))
	{
		auto trimmed = item.Trim();
		if (trimmed.IsEmpty())
		{
			continue;
		}

		auto key_value = trimmed.Split("=", 2);
		auto key	   = key_value[0].Trim().LowerCaseString();
		auto value	   = (key_value.size() > 1) ? key_value[1].Trim() : ov::String();

		params[key] = value;
	}

	return params;
}

std::shared_ptr<const PayloadAttr> WhepNegotiator::SelectH264Payload(const MediaDescription &offer_media_desc)
{
	std::shared_ptr<const PayloadAttr> best;
	int best_score = -1;

	for (const auto &payload : offer_media_desc.GetPayloadList())
	{
		if (payload->GetCodec() != PayloadAttr::SupportCodec::H264)
		{
			continue;
		}

		auto params = ParseFmtp(payload->GetFmtp());

		// OME packetizes H264 with FU-A, which needs packetization-mode=1 (RFC 6184)
		auto mode = params.find("packetization-mode");
		if (mode == params.end() || mode->second != "1")
		{
			continue;
		}

		auto profile_level_id = params["profile-level-id"].LowerCaseString();

		int score = 0;
		if (profile_level_id == "42e01f")
		{
			score = 3;
		}
		else if (profile_level_id.HasPrefix("42e0") || profile_level_id.HasPrefix("4200"))
		{
			score = 2;
		}
		else if (profile_level_id.HasPrefix("42"))
		{
			score = 1;
		}

		if (score > best_score)
		{
			best	   = payload;
			best_score = score;
		}
	}

	return best;
}

WhepNegotiator::Result WhepNegotiator::Error(http::StatusCode status_code, const ov::String &message)
{
	Result result;
	result.status_code	 = status_code;
	result.error_message = message;
	return result;
}

WhepNegotiator::Result WhepNegotiator::Negotiate(const std::shared_ptr<const SessionDescription> &stream_sdp,
												 const std::shared_ptr<const SessionDescription> &offer_sdp,
												 const ov::String &local_ice_ufrag, const ov::String &local_ice_pwd,
												 const std::vector<IceCandidate> &ice_candidates,
												 uint32_t session_id)
{
	if (stream_sdp == nullptr || offer_sdp == nullptr)
	{
		return Error(http::StatusCode::InternalServerError, "Invalid SDP");
	}

	// The player's ICE credentials and DTLS fingerprint
	auto peer_ice_ufrag				= offer_sdp->GetIceUfrag();
	auto peer_ice_pwd				= offer_sdp->GetIcePwd();
	auto peer_fingerprint_algorithm = offer_sdp->GetFingerprintAlgorithm();
	auto peer_fingerprint_value		= offer_sdp->GetFingerprintValue();

	if (peer_ice_ufrag.IsEmpty() || peer_ice_pwd.IsEmpty())
	{
		return Error(http::StatusCode::BadRequest, "The SDP offer has no ice-ufrag/ice-pwd");
	}

	if (peer_fingerprint_algorithm.IsEmpty() || peer_fingerprint_value.IsEmpty())
	{
		return Error(http::StatusCode::BadRequest, "The SDP offer has no DTLS fingerprint");
	}

	auto local_fingerprint_algorithm = stream_sdp->GetFingerprintAlgorithm();
	auto local_fingerprint_value	 = stream_sdp->GetFingerprintValue();

	// The stream's m= sections a WHEP session can use: the video and the first audio slot
	auto stream_video_desc = FindFirstMedia(*stream_sdp, MediaDescription::MediaType::Video);
	auto stream_audio_desc = FindFirstMedia(*stream_sdp, MediaDescription::MediaType::Audio);

	auto rewrite_rule	   = std::make_shared<RtcRtpRewriteRule>();

	auto answer_sdp		   = std::make_shared<SessionDescription>(SessionDescription::SdpType::Answer);
	answer_sdp->SetOrigin("OvenMediaEngine", session_id, 2, "IN", 4, "127.0.0.1");
	answer_sdp->SetTiming(0, 0);
	answer_sdp->SetExtmapAllowMixed(offer_sdp->GetExtmapAllowMixed());
	answer_sdp->SetMsidSemantic("WMS", stream_sdp->GetMsidToken());

	// What the player accepted for each media type, in OME's numbering
	std::shared_ptr<MediaDescription> peer_video_desc;
	std::shared_ptr<MediaDescription> peer_audio_desc;

	for (const auto &offer_media_desc : offer_sdp->GetMediaList())
	{
		const auto media_type = offer_media_desc->GetMediaType();
		const auto mid		  = offer_media_desc->GetMid().value_or("");
		const bool is_video	  = (media_type == MediaDescription::MediaType::Video);

		if (media_type != MediaDescription::MediaType::Video && media_type != MediaDescription::MediaType::Audio)
		{
			// MediaDescription can only write RTP m= sections, so even a rejection of this one cannot be answered
			return Error(http::StatusCode::NotAcceptable, ov::String::FormatString("Unsupported m= section (mid: %s, type: %s): WHEP sessions carry audio and video only", mid.CStr(), offer_media_desc->GetMediaTypeStr().CStr()));
		}

		if (offer_media_desc->GetSetup() == MediaDescription::SetupType::Passive)
		{
			// OME's DTLS is server-only, so the player must take the DTLS client (active) role
			return Error(http::StatusCode::NotAcceptable, "a=setup:passive is not supported; offer a=setup:actpass or a=setup:active");
		}

		auto reject = [&](const char *reason) {
			logti("WHEP: rejecting m= section (mid: %s, type: %s): %s", mid.CStr(), offer_media_desc->GetMediaTypeStr().CStr(), reason);
			answer_sdp->AddMedia(MakeRejectedMedia(media_type, mid, offer_media_desc->GetFirstPayload()));
		};

		if (offer_media_desc->GetPort() == 0 && offer_media_desc->IsBundleOnly() == false)
		{
			reject("rejected by the offer");
			continue;
		}

		const auto direction = offer_media_desc->GetDirection();
		if (direction == MediaDescription::Direction::SendOnly || direction == MediaDescription::Direction::Inactive)
		{
			reject("the player does not receive this m= section");
			continue;
		}

		if ((is_video ? peer_video_desc : peer_audio_desc) != nullptr)
		{
			reject("only one track per media type is supported");
			continue;
		}

		auto stream_media_desc = is_video ? stream_video_desc : stream_audio_desc;
		if (stream_media_desc == nullptr)
		{
			reject("the stream has no track of this media type");
			continue;
		}

		// Codec: the player's order of preference
		std::shared_ptr<const PayloadAttr> offer_payload;
		std::shared_ptr<const PayloadAttr> local_payload;

		for (const auto &candidate : offer_media_desc->GetPayloadList())
		{
			if (IsMediaCodec(candidate->GetCodec()) == false)
			{
				continue;
			}

			auto stream_payload = FindPayloadByCodec(*stream_media_desc, candidate->GetCodec());
			if (stream_payload == nullptr)
			{
				continue;
			}

			std::shared_ptr<const PayloadAttr> selected = candidate;
			if (candidate->GetCodec() == PayloadAttr::SupportCodec::H264)
			{
				selected = SelectH264Payload(*offer_media_desc);
			}
			else if (candidate->GetCodec() == PayloadAttr::SupportCodec::OPUS && candidate->GetCodecRate() != 48000)
			{
				selected = nullptr;
			}

			if (selected == nullptr)
			{
				continue;
			}

			offer_payload = selected;
			local_payload = stream_payload;
			break;
		}

		if (offer_payload == nullptr)
		{
			reject("no codec in common with the stream");
			continue;
		}

		rewrite_rule->SetPayloadType(local_payload->GetId(), offer_payload->GetId());

		// RTX, when both the stream and the player have it for the codec
		std::shared_ptr<const PayloadAttr> local_rtx_payload;
		std::shared_ptr<const PayloadAttr> offer_rtx_payload;
		if (is_video)
		{
			local_rtx_payload = FindRtxPayload(*stream_media_desc, local_payload->GetId());
			offer_rtx_payload = FindRtxPayload(*offer_media_desc, offer_payload->GetId());
			if (local_rtx_payload == nullptr || offer_rtx_payload == nullptr)
			{
				local_rtx_payload = nullptr;
				offer_rtx_payload = nullptr;
			}
			else
			{
				rewrite_rule->SetPayloadType(local_rtx_payload->GetId(), offer_rtx_payload->GetId());
			}
		}

		//------------------------------------------------------------
		// Answer for the player (player's numbering)
		//------------------------------------------------------------
		auto answer_media_desc = std::make_shared<MediaDescription>();
		answer_media_desc->SetMediaType(media_type);
		answer_media_desc->UseDtls(true);
		answer_media_desc->SetConnection(4, "0.0.0.0");
		answer_media_desc->SetMid(mid);
		answer_media_desc->SetDirection(MediaDescription::Direction::SendOnly);
		answer_media_desc->SetSetup(MediaDescription::SetupType::Passive);
		answer_media_desc->UseRtcpMux(true);
		answer_media_desc->UseRtcpRsize(offer_media_desc->IsUseRtcpRsize());
		answer_media_desc->SetIceUfrag(local_ice_ufrag);
		answer_media_desc->SetIcePwd(local_ice_pwd);
		answer_media_desc->SetFingerprint(local_fingerprint_algorithm, local_fingerprint_value);
		answer_media_desc->SetMsid(stream_sdp->GetMsidToken(), ov::Random::GenerateString(36));
		answer_media_desc->SetCname(stream_media_desc->GetCname().value_or(""));
		answer_media_desc->SetSsrc(stream_media_desc->GetSsrc().value_or(0));
		if (local_rtx_payload != nullptr && stream_media_desc->GetRtxSsrc().has_value())
		{
			answer_media_desc->SetRtxSsrc(stream_media_desc->GetRtxSsrc().value());
		}

		auto answer_payload = CopyRtpmap(*local_payload, offer_payload->GetId());
		if (is_video)
		{
			// Echo the player's format parameters (H264 profile-level-id, AV1 profile, ...) for the payload it offered
			answer_payload->SetFmtp(offer_payload->GetFmtp());
		}
		else
		{
			// The stream's Opus parameters: "stereo=1;sprop-stereo=1" for a stereo track, so the player
			// decodes both channels (RFC 7587 section 7.1). The RTP clock and channel count are always 48000/2.
			answer_payload->SetFmtp(local_payload->GetFmtp());
		}

		// Internal description of what the player accepted (OME's numbering)
		auto peer_media_desc = std::make_shared<MediaDescription>();
		peer_media_desc->SetMediaType(media_type);
		peer_media_desc->UseDtls(true);
		peer_media_desc->SetConnection(4, "0.0.0.0");
		peer_media_desc->SetMid(stream_media_desc->GetMid().value_or(""));
		peer_media_desc->SetDirection(MediaDescription::Direction::RecvOnly);
		peer_media_desc->SetSetup(MediaDescription::SetupType::Active);
		peer_media_desc->UseRtcpMux(true);

		auto peer_payload = CopyRtpmap(*local_payload, local_payload->GetId());

		for (const auto rtcp_fb_type : NEGOTIABLE_RTCP_FB_TYPES)
		{
			if (local_payload->IsRtcpFbEnabled(rtcp_fb_type) && offer_payload->IsRtcpFbEnabled(rtcp_fb_type))
			{
				answer_payload->EnableRtcpFb(rtcp_fb_type, true);
				peer_payload->EnableRtcpFb(rtcp_fb_type, true);
			}
		}

		answer_media_desc->AddPayload(answer_payload);
		peer_media_desc->AddPayload(peer_payload);

		if (local_rtx_payload != nullptr)
		{
			auto answer_rtx_payload = CopyRtpmap(*local_rtx_payload, offer_rtx_payload->GetId());
			answer_rtx_payload->SetFmtp(ov::String::FormatString("apt=%d", offer_payload->GetId()));
			answer_media_desc->AddPayload(answer_rtx_payload);

			auto peer_rtx_payload = CopyRtpmap(*local_rtx_payload, local_rtx_payload->GetId());
			peer_rtx_payload->SetFmtp(ov::String::FormatString("apt=%d", local_payload->GetId()));
			peer_media_desc->AddPayload(peer_rtx_payload);
		}

		// Header extensions OME writes, under the player's ids
		for (const auto &[local_id, attribute] : stream_media_desc->GetExtmap())
		{
			auto uri	   = ExtmapUri(attribute);
			auto remote_id = FindExtmapId(*offer_media_desc, uri);

			// OME writes one-byte headers, which can only carry ids 1-14
			if (remote_id.has_value() == false || remote_id.value() < 1 || remote_id.value() > ONE_BYTE_HEADER_MAX_ID)
			{
				continue;
			}

			rewrite_rule->SetExtensionId(is_video, local_id, remote_id.value());
			answer_media_desc->AddExtmap(remote_id.value(), uri);
			peer_media_desc->AddExtmap(local_id, uri);
		}

		for (const auto &ice_candidate : ice_candidates)
		{
			answer_media_desc->AddIceCandidate(std::make_shared<IceCandidate>(ice_candidate));
		}

		answer_media_desc->Update();
		peer_media_desc->Update();

		answer_sdp->AddMedia(answer_media_desc);
		(is_video ? peer_video_desc : peer_audio_desc) = peer_media_desc;

		logti("WHEP: m= section (mid: %s) negotiated %s/%u (pt %u -> %u)%s",
			  mid.CStr(), local_payload->GetCodecStr().CStr(), local_payload->GetCodecRate(),
			  local_payload->GetId(), offer_payload->GetId(),
			  (local_rtx_payload != nullptr) ? " with RTX" : "");
	}

	if (peer_video_desc == nullptr && peer_audio_desc == nullptr)
	{
		return Error(http::StatusCode::NotAcceptable, "No acceptable media: the offer has no recvonly audio/video m= section with a codec of the stream (H264, H265, VP8, AV1, Opus)");
	}

	//------------------------------------------------------------
	// Internal SDPs for RtcSession and IcePort (OME's numbering)
	//------------------------------------------------------------
	auto local_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
	local_sdp->SetOrigin("OvenMediaEngine", session_id, 2, "IN", 4, "127.0.0.1");
	local_sdp->SetTiming(0, 0);
	local_sdp->SetMsidSemantic("WMS", stream_sdp->GetMsidToken());
	local_sdp->SetIceUfrag(local_ice_ufrag);
	local_sdp->SetIcePwd(local_ice_pwd);
	local_sdp->SetFingerprint(local_fingerprint_algorithm, local_fingerprint_value);

	auto peer_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Answer);
	peer_sdp->SetOrigin("WHEP", offer_sdp->GetSessionId(), 2, "IN", 4, "127.0.0.1");
	peer_sdp->SetTiming(0, 0);
	peer_sdp->SetIceUfrag(peer_ice_ufrag);
	peer_sdp->SetIcePwd(peer_ice_pwd);
	peer_sdp->SetFingerprint(peer_fingerprint_algorithm, peer_fingerprint_value);

	// Every m= section of the stream's offer gets one in the peer description, a rejected one for media the
	// player did not take, so RtcSession still finds the playlist the stream's SDP was built for
	auto add_section = [&](const std::shared_ptr<const MediaDescription> &stream_media_desc, const std::shared_ptr<MediaDescription> &peer_media_desc) {
		if (stream_media_desc == nullptr)
		{
			return;
		}

		local_sdp->AddMedia(stream_media_desc);

		if (peer_media_desc != nullptr)
		{
			peer_sdp->AddMedia(peer_media_desc);
		}
		else
		{
			peer_sdp->AddMedia(MakeRejectedMedia(stream_media_desc->GetMediaType(), stream_media_desc->GetMid().value_or(""), stream_media_desc->GetFirstPayload()));
		}
	};

	add_section(stream_video_desc, peer_video_desc);
	add_section(stream_audio_desc, peer_audio_desc);

	answer_sdp->Update();
	local_sdp->Update();
	peer_sdp->Update();

	Result result;
	result.answer_sdp	= answer_sdp;
	result.local_sdp	= local_sdp;
	result.peer_sdp		= peer_sdp;
	result.rewrite_rule = rewrite_rule;
	return result;
}
