//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <modules/rtp_rtcp/rtp_packet.h>

#include <map>
#include <optional>

// A stream packetizes each frame once, with OME's fixed payload types (see FixedRtcPayloadType) and
// header extension ids, and every session sends a copy. That works when OME makes the offer, since the
// player has to answer with OME's numbers. With WHEP the player makes the offer and picks the numbers,
// so a WHEP session rewrites its copy of each packet into the numbers the player offered.
class RtcRtpRewriteRule
{
public:
	void SetPayloadType(uint8_t local_payload_type, uint8_t remote_payload_type);
	std::optional<uint8_t> GetRemotePayloadType(uint8_t local_payload_type) const;

	// The player's id for an extension OME writes. An extension without one is not negotiated,
	// so it is replaced with padding bytes.
	void SetExtensionId(bool is_video, uint8_t local_id, uint8_t remote_id);
	std::optional<uint8_t> GetRemoteExtensionId(bool is_video, uint8_t local_id) const;

	// Rewrites the payload type and header extension ids of a packet in place
	void Apply(RtpPacket &packet, bool is_video) const;

	// Rewrites the ids of the header extension block (RFC 8285) in `buffer`, which holds the RTP header
	// (`headers_size` bytes: fixed header, CSRCs and extensions). An element whose id is not in `id_map`
	// becomes padding. Returns false if the block is malformed (the rest of it is left as it is).
	static bool RewriteExtensionIds(uint8_t *buffer, size_t headers_size, const std::map<uint8_t, uint8_t> &id_map);

private:
	std::map<uint8_t, uint8_t> _payload_types;
	std::map<uint8_t, uint8_t> _video_extension_ids;
	std::map<uint8_t, uint8_t> _audio_extension_ids;
};
