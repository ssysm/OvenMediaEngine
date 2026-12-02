#pragma once

// https://webrtc.googlesource.com/src/+/refs/heads/main/docs/native-code/rtp-hdrext/playout-delay

#include <algorithm>
#include <base/ovlibrary/ovlibrary.h>
#include "rtp_header_extension.h"

//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |  ID   | len=2 |       MIN delay       |       MAX delay       |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

// a=extmap:12 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay

class RtpHeaderExtensionPlayoutDelay : public RtpHeaderExtension
{
public:
	static constexpr int kMinDelayMs		 = 0;
	static constexpr int kMaxDelayMs		 = 40950;
	static constexpr int kGranularityMs		 = 10;
	static constexpr uint16_t kMaxDelayUnits = 0xFFF;

	struct NormalizedDelay
	{
		uint16_t min_units = 0;	 // 12-bit 10 ms units [0, 4095]
		uint16_t max_units = 0;	 // 12-bit 10 ms units [min_units, 4095]
		int min_ms		   = 0;	 // min_units * 10
		int max_ms		   = 0;	 // max_units * 10
	};

	// Shared normalization for both static (RtpPacketizer) and adaptive (RtcSession) writers:
	// clamps to [0, 40950], rounds non-multiples of 10 ms up to the next 10 ms wire step so a
	// non-zero minimum never truncates to 0, and guarantees min <= max.
	static NormalizedDelay NormalizeMilliseconds(int min_delay_ms, int max_delay_ms)
	{
		const int clamped_min = std::clamp(min_delay_ms, kMinDelayMs, kMaxDelayMs);
		const int clamped_max = std::clamp(max_delay_ms, kMinDelayMs, kMaxDelayMs);

		const uint16_t min_units = static_cast<uint16_t>(std::min<int>((clamped_min + kGranularityMs - 1) / kGranularityMs, kMaxDelayUnits));
		uint16_t max_units		 = static_cast<uint16_t>(std::min<int>((clamped_max + kGranularityMs - 1) / kGranularityMs, kMaxDelayUnits));
		if (max_units < min_units)
		{
			max_units = min_units;
		}

		return NormalizedDelay{
			.min_units = min_units,
			.max_units = max_units,
			.min_ms	   = static_cast<int>(min_units) * kGranularityMs,
			.max_ms	   = static_cast<int>(max_units) * kGranularityMs
		};
	}

	static uint32_t EncodeUnits(uint16_t min_units, uint16_t max_units)
	{
		const uint16_t clamped_min = std::min<uint16_t>(min_units, kMaxDelayUnits);
		const uint16_t clamped_max = std::max<uint16_t>(clamped_min, std::min<uint16_t>(max_units, kMaxDelayUnits));
		return (static_cast<uint32_t>(clamped_min) << 12) | static_cast<uint32_t>(clamped_max);
	}

	static uint32_t EncodeMilliseconds(int min_delay_ms, int max_delay_ms)
	{
		const auto norm = NormalizeMilliseconds(min_delay_ms, max_delay_ms);
		return EncodeUnits(norm.min_units, norm.max_units);
	}

	RtpHeaderExtensionPlayoutDelay()
		: RtpHeaderExtensionPlayoutDelay(RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID)
	{
	}

	RtpHeaderExtensionPlayoutDelay(uint8_t id)
		: RtpHeaderExtension(id)
	{
		_data = std::make_shared<ov::Data>(_buffer, sizeof(_buffer), true);
		memset(_buffer, 0, sizeof(_buffer));
	}

	void SetDelayMilliseconds(uint32_t min_delay_ms, uint32_t max_delay_ms)
	{
		// 12 bits for Minimum and Maximum delay: range 0 - 40950 ms at 10 ms granularity.
		const int clamped_min = static_cast<int>(std::min<uint32_t>(min_delay_ms, static_cast<uint32_t>(kMaxDelayMs)));
		const int clamped_max = static_cast<int>(std::min<uint32_t>(max_delay_ms, static_cast<uint32_t>(kMaxDelayMs)));
		const auto norm		  = NormalizeMilliseconds(clamped_min, clamped_max);
		SetDelay(norm.min_units, norm.max_units);
	}

	bool SetData(const std::shared_ptr<ov::Data> &data) override
	{
		//TODO(Getroot): Parsing
		_data = data;

		return true;
	}

protected:
	std::shared_ptr<ov::Data> GetData(HeaderType type) override
	{
		return _data;
	}

private:
	void SetDelay(uint16_t min_delay, uint16_t max_delay)
	{
		// 12bit value
		if (min_delay > kMaxDelayUnits)
		{
			min_delay = kMaxDelayUnits;
		}

		if (max_delay > kMaxDelayUnits)
		{
			max_delay = kMaxDelayUnits;
		}

		if (max_delay < min_delay)
		{
			max_delay = min_delay;
		}

		_min_delay = min_delay;
		_max_delay = max_delay;

		// 50             | 250
		// 0000 0011 0010 | 0000 1111 1010
		// _buffer[0] = 0b00000011;
		// _buffer[1] = 0b00100000;
		// _buffer[2] = 0b11111010;

		_buffer[0] = (min_delay >> 4) & 0b11111111;
		_buffer[1] = ((min_delay & 0b00001111) << 4) | ((max_delay >> 8) & 0b00001111);
		_buffer[2] = (max_delay & 0b11111111);

		UpdateData();
	}

	std::shared_ptr<ov::Data> _data;
	uint8_t _buffer[3];

	uint16_t _min_delay = 0;
	uint16_t _max_delay = 0;
};
