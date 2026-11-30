//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#include "rtc_rtp_rewrite_rule.h"

#include <cstring>

namespace
{
	constexpr size_t RTP_FIXED_HEADER_SIZE		 = 12;
	constexpr size_t RTP_EXTENSION_HEADER_SIZE	 = 4;
	constexpr uint16_t ONE_BYTE_HEADER_PROFILE	 = 0xBEDE;
	constexpr uint16_t TWO_BYTE_HEADER_PROFILE	 = 0x1000;
	constexpr uint16_t TWO_BYTE_HEADER_MASK		 = 0xFFF0;
	constexpr uint8_t ONE_BYTE_HEADER_MAX_ID	 = 14;
	constexpr uint8_t ONE_BYTE_HEADER_STOP_ID	 = 15;
}  // namespace

void RtcRtpRewriteRule::SetPayloadType(uint8_t local_payload_type, uint8_t remote_payload_type)
{
	_payload_types[local_payload_type] = remote_payload_type;
}

std::optional<uint8_t> RtcRtpRewriteRule::GetRemotePayloadType(uint8_t local_payload_type) const
{
	auto it = _payload_types.find(local_payload_type);
	if (it == _payload_types.end())
	{
		return std::nullopt;
	}

	return it->second;
}

void RtcRtpRewriteRule::SetExtensionId(bool is_video, uint8_t local_id, uint8_t remote_id)
{
	(is_video ? _video_extension_ids : _audio_extension_ids)[local_id] = remote_id;
}

std::optional<uint8_t> RtcRtpRewriteRule::GetRemoteExtensionId(bool is_video, uint8_t local_id) const
{
	const auto &id_map = is_video ? _video_extension_ids : _audio_extension_ids;

	auto it = id_map.find(local_id);
	if (it == id_map.end())
	{
		return std::nullopt;
	}

	return it->second;
}

void RtcRtpRewriteRule::Apply(RtpPacket &packet, bool is_video) const
{
	auto remote_payload_type = GetRemotePayloadType(packet.PayloadType());
	if (remote_payload_type.has_value())
	{
		packet.SetPayloadType(remote_payload_type.value());
	}

	RewriteExtensionIds(packet.Buffer(), packet.HeadersSize(), is_video ? _video_extension_ids : _audio_extension_ids);
}

bool RtcRtpRewriteRule::RewriteExtensionIds(uint8_t *buffer, size_t headers_size, const std::map<uint8_t, uint8_t> &id_map)
{
	if (buffer == nullptr || headers_size < RTP_FIXED_HEADER_SIZE)
	{
		return false;
	}

	// X bit
	if ((buffer[0] & 0x10) == 0)
	{
		return true;
	}

	const size_t csrc_count = buffer[0] & 0x0F;
	size_t offset			= RTP_FIXED_HEADER_SIZE + (csrc_count * 4);

	if (offset + RTP_EXTENSION_HEADER_SIZE > headers_size)
	{
		return false;
	}

	const uint16_t profile	  = static_cast<uint16_t>((buffer[offset] << 8) | buffer[offset + 1]);
	const size_t length_words = static_cast<size_t>((buffer[offset + 2] << 8) | buffer[offset + 3]);

	offset += RTP_EXTENSION_HEADER_SIZE;
	const size_t end = offset + (length_words * 4);

	if (end > headers_size)
	{
		return false;
	}

	if (profile == ONE_BYTE_HEADER_PROFILE)
	{
		while (offset < end)
		{
			const uint8_t element_header = buffer[offset];

			// Padding
			if (element_header == 0)
			{
				offset++;
				continue;
			}

			const uint8_t id = element_header >> 4;
			if (id == ONE_BYTE_HEADER_STOP_ID)
			{
				// The rest of the block must not be parsed (RFC 8285 section 4.2)
				break;
			}

			const size_t data_length = static_cast<size_t>(element_header & 0x0F) + 1;
			if (offset + 1 + data_length > end)
			{
				return false;
			}

			auto it = id_map.find(id);
			if (it != id_map.end() && it->second >= 1 && it->second <= ONE_BYTE_HEADER_MAX_ID)
			{
				buffer[offset] = static_cast<uint8_t>((it->second << 4) | (element_header & 0x0F));
			}
			else
			{
				// Not negotiated with the player: padding bytes are skipped by the receiver
				std::memset(&buffer[offset], 0, 1 + data_length);
			}

			offset += 1 + data_length;
		}

		return true;
	}

	if ((profile & TWO_BYTE_HEADER_MASK) == TWO_BYTE_HEADER_PROFILE)
	{
		while (offset < end)
		{
			const uint8_t id = buffer[offset];

			// Padding
			if (id == 0)
			{
				offset++;
				continue;
			}

			if (offset + 2 > end)
			{
				return false;
			}

			const size_t data_length = buffer[offset + 1];
			if (offset + 2 + data_length > end)
			{
				return false;
			}

			auto it = id_map.find(id);
			if (it != id_map.end() && it->second >= 1)
			{
				buffer[offset] = it->second;
			}
			else
			{
				std::memset(&buffer[offset], 0, 2 + data_length);
			}

			offset += 2 + data_length;
		}

		return true;
	}

	// An extension profile OME does not write; leave it alone
	return true;
}
