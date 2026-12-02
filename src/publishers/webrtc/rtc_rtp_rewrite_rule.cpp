//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#include "rtc_rtp_rewrite_rule.h"

#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension.h>

#include <algorithm>
#include <bitset>
#include <cstring>

namespace
{
	constexpr size_t RTP_FIXED_HEADER_SIZE		 = 12;
	constexpr size_t RTP_EXTENSION_HEADER_SIZE	 = 4;
	constexpr size_t RTX_OSN_HEADER_SIZE		 = 2;
	constexpr size_t ULPFEC_HEADER_SIZE			 = 10;
	constexpr size_t ULPFEC_LEVEL0_LENGTH_SIZE	 = 2;
	constexpr uint16_t ONE_BYTE_HEADER_PROFILE	 = 0xBEDE;
	constexpr uint16_t TWO_BYTE_HEADER_PROFILE	 = 0x1000;
	constexpr uint16_t TWO_BYTE_HEADER_MASK		 = 0xFFF0;
	constexpr uint8_t ONE_BYTE_HEADER_MAX_ID	 = 14;
	constexpr uint8_t ONE_BYTE_HEADER_STOP_ID	 = 15;

	std::optional<size_t> ComputeRtpHeaderSize(const uint8_t *buffer, size_t buffer_size)
	{
		if (buffer == nullptr || buffer_size < RTP_FIXED_HEADER_SIZE)
		{
			return std::nullopt;
		}

		const size_t csrc_count = buffer[0] & 0x0F;
		size_t offset			= RTP_FIXED_HEADER_SIZE + (csrc_count * 4);
		if (offset > buffer_size)
		{
			return std::nullopt;
		}

		if ((buffer[0] & 0x10) != 0)
		{
			if (offset + RTP_EXTENSION_HEADER_SIZE > buffer_size)
			{
				return std::nullopt;
			}
			const size_t length_words = static_cast<size_t>((buffer[offset + 2] << 8) | buffer[offset + 3]);
			offset += RTP_EXTENSION_HEADER_SIZE + (length_words * 4);
			if (offset > buffer_size)
			{
				return std::nullopt;
			}
		}

		return offset;
	}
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

void RtcRtpRewriteRule::SetRedPayloadTypes(uint8_t local_red_payload_type,
										   std::optional<uint8_t> local_red_rtx_payload_type,
										   std::optional<uint8_t> local_ulpfec_payload_type,
										   std::optional<uint8_t> local_video_payload_type)
{
	_local_red_payload_type		= local_red_payload_type;
	_local_red_rtx_payload_type = local_red_rtx_payload_type;
	_local_ulpfec_payload_type	= local_ulpfec_payload_type;
	_local_video_payload_type	= local_video_payload_type;
}

std::optional<uint8_t> RtcRtpRewriteRule::GetLocalRedPayloadType() const
{
	return _local_red_payload_type;
}

std::optional<uint8_t> RtcRtpRewriteRule::GetLocalRedRtxPayloadType() const
{
	return _local_red_rtx_payload_type;
}

std::optional<uint8_t> RtcRtpRewriteRule::GetLocalUlpfecPayloadType() const
{
	return _local_ulpfec_payload_type;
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

std::optional<std::pair<uint8_t, size_t>> RtcRtpRewriteRule::RewriteRedBlockPayloadTypes(
	uint8_t *red_payload, size_t red_payload_size, const std::map<uint8_t, uint8_t> &payload_types)
{
	if (red_payload == nullptr || red_payload_size == 0)
	{
		return std::nullopt;
	}

	// Pass 1: Walk RFC 2198 headers, sum declared redundant block lengths, and verify the
	// primary block offset stays within `red_payload_size` before mutating any header bytes.
	size_t offset			  = 0;
	size_t redundant_data_len = 0;
	size_t headers_end		  = 0;
	uint8_t primary_pt		  = 0;
	bool found_primary		  = false;

	while (offset < red_payload_size)
	{
		const uint8_t block_header = red_payload[offset];
		const bool has_more		   = (block_header & 0x80) != 0;

		if (has_more)
		{
			// RFC 2198 redundant block header (4 bytes) must be followed by at least the 1-byte primary header
			if (offset + 4 >= red_payload_size)
			{
				return std::nullopt;
			}
			const size_t block_len = static_cast<size_t>(((red_payload[offset + 2] & 0x03) << 8) | red_payload[offset + 3]);
			redundant_data_len += block_len;
			offset += 4;
		}
		else
		{
			primary_pt	  = block_header & 0x7F;
			headers_end	  = offset + 1;
			found_primary = true;
			break;
		}
	}

	if (found_primary == false || redundant_data_len > red_payload_size - headers_end)
	{
		return std::nullopt;
	}

	const size_t primary_offset = headers_end + redundant_data_len;

	// Pass 2: Rewrite redundant and primary block payload types in place.
	for (size_t pos = 0; pos + 1 < headers_end; pos += 4)
	{
		const uint8_t block_pt = red_payload[pos] & 0x7F;
		auto it				   = payload_types.find(block_pt);
		if (it != payload_types.end())
		{
			red_payload[pos] = static_cast<uint8_t>(0x80 | (it->second & 0x7F));
		}
	}

	if (auto it = payload_types.find(primary_pt); it != payload_types.end())
	{
		red_payload[headers_end - 1] = static_cast<uint8_t>(it->second & 0x7F);
	}

	return std::make_pair(primary_pt, primary_offset);
}

void RtcRtpRewriteRule::RewriteUlpfecParityForOddProtectedCount(const uint8_t *rtp_buffer,
																size_t rtp_header_size,
																uint8_t *fec_payload,
																size_t fec_payload_size,
																uint8_t origin_payload_type) const
{
	constexpr size_t kMinHeader = ULPFEC_HEADER_SIZE + ULPFEC_LEVEL0_LENGTH_SIZE;
	if (rtp_buffer == nullptr || fec_payload == nullptr || fec_payload_size < kMinHeader)
	{
		return;
	}

	const bool long_mask	= (fec_payload[0] & 0x40) != 0;
	const size_t mask_len	= long_mask ? 6 : 2;
	const size_t fec_hdr_sz = kMinHeader + mask_len;
	if (fec_payload_size < fec_hdr_sz)
	{
		return;
	}

	size_t protected_count = 0;
	for (size_t i = 0; i < mask_len; i++)
	{
		protected_count += std::bitset<8>(fec_payload[kMinHeader + i]).count();
	}

	// An even number of protected packets cancels every constant per-packet XOR delta.
	if ((protected_count & 1u) == 0)
	{
		return;
	}

	// 1. Adjust RFC 5109 PT recovery field (low 7 bits of fec_payload[1]) from OME video PT to client video PT.
	const uint8_t local_video_pt = (origin_payload_type != 0)
									   ? origin_payload_type
									   : _local_video_payload_type.value_or(0);
	if (local_video_pt != 0)
	{
		if (auto remote_video_pt = GetRemotePayloadType(local_video_pt); remote_video_pt.has_value())
		{
			fec_payload[1] ^= static_cast<uint8_t>((local_video_pt ^ remote_video_pt.value()) & 0x7F);
		}
	}

	// 2. Adjust XOR'd RTP header extension bytes in the ULPFEC payload to match the rewritten
	//    extension IDs (and zeroed unnegotiated extensions) on the protected media packets.
	if (rtp_header_size < RTP_FIXED_HEADER_SIZE || (rtp_buffer[0] & 0x10) == 0)
	{
		return;
	}

	const size_t csrc_count = rtp_buffer[0] & 0x0F;
	size_t offset			= RTP_FIXED_HEADER_SIZE + (csrc_count * 4);
	if (offset + RTP_EXTENSION_HEADER_SIZE > rtp_header_size)
	{
		return;
	}

	const uint16_t profile	  = static_cast<uint16_t>((rtp_buffer[offset] << 8) | rtp_buffer[offset + 1]);
	const size_t length_words = static_cast<size_t>((rtp_buffer[offset + 2] << 8) | rtp_buffer[offset + 3]);
	offset += RTP_EXTENSION_HEADER_SIZE;
	const size_t end = offset + (length_words * 4);
	if (end > rtp_header_size)
	{
		return;
	}

	const size_t level0_prot_len  = static_cast<size_t>((fec_payload[ULPFEC_HEADER_SIZE] << 8) | fec_payload[ULPFEC_HEADER_SIZE + 1]);
	const size_t level0_write_end = fec_hdr_sz + std::min(fec_payload_size - fec_hdr_sz, level0_prot_len);

	auto xor_fec_byte = [&](size_t rtp_offset, uint8_t delta) {
		if (delta == 0 || rtp_offset < RTP_FIXED_HEADER_SIZE)
		{
			return;
		}
		const size_t fec_index = fec_hdr_sz + (rtp_offset - RTP_FIXED_HEADER_SIZE);
		if (fec_index < level0_write_end)
		{
			fec_payload[fec_index] ^= delta;
		}
	};

	if (profile == ONE_BYTE_HEADER_PROFILE)
	{
		while (offset < end)
		{
			const uint8_t element_header = rtp_buffer[offset];
			if (element_header == 0)
			{
				offset++;
				continue;
			}

			const uint8_t id = element_header >> 4;
			if (id == ONE_BYTE_HEADER_STOP_ID)
			{
				break;
			}

			const size_t data_length = static_cast<size_t>(element_header & 0x0F) + 1;
			if (offset + 1 + data_length > end)
			{
				return;
			}

			auto it = _video_extension_ids.find(id);
			if (it != _video_extension_ids.end() && it->second >= 1 && it->second <= ONE_BYTE_HEADER_MAX_ID)
			{
				const uint8_t rewritten = static_cast<uint8_t>((it->second << 4) | (element_header & 0x0F));
				xor_fec_byte(offset, static_cast<uint8_t>(element_header ^ rewritten));
			}
			else
			{
				xor_fec_byte(offset, element_header);
				// TWCC and abs-send-time values were zeroed before ULPFEC XOR generation, so only static
				// unnegotiated extensions (e.g. playout-delay) contributed non-zero data bytes to parity.
				if (id != RTP_HEADER_EXTENSION_TRANSPORT_CC_ID && id != RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID)
				{
					for (size_t j = 0; j < data_length; j++)
					{
						xor_fec_byte(offset + 1 + j, rtp_buffer[offset + 1 + j]);
					}
				}
			}

			offset += 1 + data_length;
		}
	}
	else if ((profile & TWO_BYTE_HEADER_MASK) == TWO_BYTE_HEADER_PROFILE)
	{
		while (offset < end)
		{
			const uint8_t id = rtp_buffer[offset];
			if (id == 0)
			{
				offset++;
				continue;
			}
			if (offset + 2 > end)
			{
				return;
			}

			const size_t data_length = rtp_buffer[offset + 1];
			if (offset + 2 + data_length > end)
			{
				return;
			}

			auto it = _video_extension_ids.find(id);
			if (it != _video_extension_ids.end() && it->second >= 1)
			{
				xor_fec_byte(offset, static_cast<uint8_t>(id ^ it->second));
			}
			else
			{
				xor_fec_byte(offset, id);
				xor_fec_byte(offset + 1, rtp_buffer[offset + 1]);
				if (id != RTP_HEADER_EXTENSION_TRANSPORT_CC_ID && id != RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID)
				{
					for (size_t j = 0; j < data_length; j++)
					{
						xor_fec_byte(offset + 2 + j, rtp_buffer[offset + 2 + j]);
					}
				}
			}

			offset += 2 + data_length;
		}
	}
}

void RtcRtpRewriteRule::Apply(RtpPacket &packet, bool is_video) const
{
	const uint8_t local_pt = packet.PayloadType();

	auto remote_payload_type = GetRemotePayloadType(local_pt);
	if (remote_payload_type.has_value())
	{
		packet.SetPayloadType(remote_payload_type.value());
	}

	const bool is_red	  = is_video && _local_red_payload_type.has_value() && local_pt == _local_red_payload_type.value();
	const bool is_red_rtx = is_video && _local_red_rtx_payload_type.has_value() && local_pt == _local_red_rtx_payload_type.value();

	if (is_red || is_red_rtx)
	{
		uint8_t *buffer		   = packet.Buffer();
		const size_t total_len = packet.GetDataLength();
		const size_t pad_len   = packet.PaddingSize();
		const size_t data_end  = (total_len >= pad_len) ? (total_len - pad_len) : 0;

		if (auto rtp_header_size = ComputeRtpHeaderSize(buffer, data_end); rtp_header_size.has_value())
		{
			const size_t red_offset = rtp_header_size.value() + (is_red_rtx ? RTX_OSN_HEADER_SIZE : 0);
			if (red_offset < data_end)
			{
				auto red_info = RewriteRedBlockPayloadTypes(buffer + red_offset, data_end - red_offset, _payload_types);
				if (red_info.has_value() &&
					_local_ulpfec_payload_type.has_value() &&
					red_info->first == _local_ulpfec_payload_type.value())
				{
					const size_t fec_offset = red_offset + red_info->second;
					if (fec_offset < data_end)
					{
						RewriteUlpfecParityForOddProtectedCount(
							buffer, rtp_header_size.value(),
							buffer + fec_offset, data_end - fec_offset,
							packet.OriginPayloadType());
					}
				}
			}
		}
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
