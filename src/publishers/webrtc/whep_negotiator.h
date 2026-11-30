//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <modules/http/http_datastructure.h>
#include <modules/ice/ice_candidate.h>
#include <modules/sdp/session_description.h>

#include "rtc_rtp_rewrite_rule.h"

// Answers the SDP offer of a WHEP player.
//
// The stock WebRTC publisher makes the offer itself (the stream's SDP: OME's payload types, SSRCs and
// extension ids) and the player answers. In WHEP the player offers, so this builds:
//
//   - answer_sdp: the SDP answer for the player. It uses the player's mids, payload types and extension
//     ids, OME's SSRCs/CNAME, and the stream's Opus parameters (stereo=1;sprop-stereo=1 for a stereo track).
//   - local_sdp / peer_sdp: the same session described the way RtcSession expects it from the stock flow,
//     in OME's numbering: local_sdp lists the stream's m= sections (one video, the first audio slot) and
//     peer_sdp what the player accepted of each, a rejected (port 0) section for media it did not take.
//   - rewrite_rule: what each sent packet needs to go from OME's numbering to the player's.
//
// A WHEP session carries at most one video and one audio track; further m= sections of the offer are rejected.
class WhepNegotiator
{
public:
	struct Result
	{
		http::StatusCode status_code = http::StatusCode::OK;
		ov::String error_message;

		std::shared_ptr<SessionDescription> answer_sdp;
		std::shared_ptr<SessionDescription> local_sdp;
		std::shared_ptr<SessionDescription> peer_sdp;
		std::shared_ptr<RtcRtpRewriteRule> rewrite_rule;

		bool IsSucceeded() const
		{
			return status_code == http::StatusCode::OK;
		}
	};

	// `stream_sdp` is the stream's SDP for the requested playlist (RtcStream::GetSessionDescription())
	// `session_id` must be unique among the sessions of the stream (it identifies the RtcSession)
	static Result Negotiate(const std::shared_ptr<const SessionDescription> &stream_sdp,
							const std::shared_ptr<const SessionDescription> &offer_sdp,
							const ov::String &local_ice_ufrag, const ov::String &local_ice_pwd,
							const std::vector<IceCandidate> &ice_candidates,
							uint32_t session_id);

	// Picks the player's H264 payload OME can send: packetization-mode=1, preferring the profile-level-id
	// OME advertises in its own offers (42e01f), then any constrained baseline/baseline one
	static std::shared_ptr<const PayloadAttr> SelectH264Payload(const MediaDescription &offer_media_desc);

	// key=value parameters of an a=fmtp line, keys lower-cased
	static std::map<ov::String, ov::String> ParseFmtp(const ov::String &fmtp);

private:
	static Result Error(http::StatusCode status_code, const ov::String &message);
};
