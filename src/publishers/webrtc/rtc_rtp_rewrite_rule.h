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
#include <utility>

// A stream packetizes each frame once, with OME's fixed payload types (see FixedRtcPayloadType) and
// header extension ids, and every session sends a copy. That works when OME makes the offer, since the
// player has to answer with OME's numbers. With WHEP the player makes the offer and picks the numbers,
// so a WHEP session rewrites its copy of each packet into the numbers the player offered.
class RtcRtpRewriteRule
{
public:
	void SetPayloadType(uint8_t local_payload_type, uint8_t remote_payload_type);
	std::optional<uint8_t> GetRemotePayloadType(uint8_t local_payload_type) const;

	// Marks OME's local payload types for RED encapsulation (and optional RED-RTX / ULPFEC / primary video).
	// When Apply() rewrites a RED or RED-RTX video packet, it also rewrites the inner RFC 2198 RED block
	// payload types (and adjusts ULPFEC parity bytes when protecting an odd number of media packets).
	void SetRedPayloadTypes(uint8_t local_red_payload_type,
							std::optional<uint8_t> local_red_rtx_payload_type = std::nullopt,
							std::optional<uint8_t> local_ulpfec_payload_type  = std::nullopt,
							std::optional<uint8_t> local_video_payload_type	  = std::nullopt);
	std::optional<uint8_t> GetLocalRedPayloadType() const;
	std::optional<uint8_t> GetLocalRedRtxPayloadType() const;
	std::optional<uint8_t> GetLocalUlpfecPayloadType() const;

	// The player's id for an extension OME writes. An extension without one is not negotiated,
	// so it is replaced with padding bytes.
	void SetExtensionId(bool is_video, uint8_t local_id, uint8_t remote_id);
	std::optional<uint8_t> GetRemoteExtensionId(bool is_video, uint8_t local_id) const;

	// Rewrites the payload type, inner RED block payload types (for RED / RED-RTX), and header
	// extension ids of a packet in place.
	void Apply(RtpPacket &packet, bool is_video) const;

	// Rewrites RFC 2198 RED block header payload types in `red_payload` (`red_payload_size` bytes).
	// Validates that all declared redundant block spans fit within `red_payload_size` before mutating.
	// Returns {original_primary_block_pt, primary_block_offset} on success, or std::nullopt if empty/malformed.
	static std::optional<std::pair<uint8_t, size_t>> RewriteRedBlockPayloadTypes(
		uint8_t *red_payload, size_t red_payload_size, const std::map<uint8_t, uint8_t> &payload_types);

	// Rewrites the ids of the header extension block (RFC 8285) in `buffer`, which holds the RTP header
	// (`headers_size` bytes: fixed header, CSRCs and extensions). An element whose id is not in `id_map`
	// becomes padding. Returns false if the block is malformed (the rest of it is left as it is).
	static bool RewriteExtensionIds(uint8_t *buffer, size_t headers_size, const std::map<uint8_t, uint8_t> &id_map);

private:
	void RewriteUlpfecParityForOddProtectedCount(const uint8_t *rtp_buffer,
												 size_t rtp_header_size,
												 uint8_t *fec_payload,
												 size_t fec_payload_size,
												 uint8_t origin_payload_type) const;

	std::map<uint8_t, uint8_t> _payload_types;
	std::map<uint8_t, uint8_t> _video_extension_ids;
	std::map<uint8_t, uint8_t> _audio_extension_ids;

	std::optional<uint8_t> _local_red_payload_type;
	std::optional<uint8_t> _local_red_rtx_payload_type;
	std::optional<uint8_t> _local_ulpfec_payload_type;
	std::optional<uint8_t> _local_video_payload_type;
};
