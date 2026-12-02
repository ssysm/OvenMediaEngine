//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2019 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include "../../../common/cross_domain_support.h"
#include "provider.h"

namespace cfg
{
	namespace vhost
	{
		namespace app
		{
			namespace pvd
			{
				struct Rtx : public Item
				{
					CFG_DECLARE_CONST_REF_GETTER_OF(IsEnabled, _enable)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetMaxHoldMs, _max_hold_ms)

				protected:
					void MakeList() override
					{
						Register<Optional>("Enable", &_enable);
						Register<Optional>("MaxHoldMs", &_max_hold_ms);
					}

					bool _enable = false;
					int _max_hold_ms = 600;
				};

				struct TransportCc : public Item
				{
					CFG_DECLARE_CONST_REF_GETTER_OF(IsEnabled, _enable)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetFeedbackIntervalMs, _feedback_interval_ms)

				protected:
					void MakeList() override
					{
						Register<Optional>("Enable", &_enable);
						Register<Optional>("FeedbackIntervalMs", &_feedback_interval_ms, nullptr,
										   [=]() -> std::shared_ptr<ConfigError> {
											   if (_feedback_interval_ms < 10 || _feedback_interval_ms > 5000)
											   {
												   return CreateConfigErrorPtr("TransportCc FeedbackIntervalMs must be between 10 and 5000: %d", _feedback_interval_ms);
											   }
											   return nullptr;
										   });
					}

					bool _enable = true;
					int _feedback_interval_ms = 100;
				};

				struct WebrtcProvider : public Provider, public cmn::CrossDomainSupport
				{
					ProviderType GetType() const override
					{
						return ProviderType::WebRTC;
					}

					CFG_DECLARE_CONST_REF_GETTER_OF(GetTimeout, _timeout)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetFIRInterval, _fir_interval)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetPliMinIntervalMs, _pli_min_interval_ms)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetRtcpBasedTimestamp, _rtcp_based_timestamp)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetRtx, _rtx)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetTransportCc, _transport_cc)
					CFG_DECLARE_CONST_REF_GETTER_OF(GetStartBitrateHint, _start_bitrate_hint)

				protected:
					void MakeList() override
					{
						Provider::MakeList();

						Register<Optional>("Timeout", &_timeout);
						Register<Optional>("CrossDomains", &_cross_domains);
						Register<Optional>({"FIRInterval", "firInterval"}, &_fir_interval);
						Register<Optional>("PliMinIntervalMs", &_pli_min_interval_ms, nullptr,
										   [=]() -> std::shared_ptr<ConfigError> {
											   // `0` disables adaptive loss-triggered PLI
											   if (_pli_min_interval_ms < 0)
											   {
												   return CreateConfigErrorPtr("PliMinIntervalMs must not be negative: %d", _pli_min_interval_ms);
											   }
											   return nullptr;
										   });
						Register<Optional>("RtcpBasedTimestamp", &_rtcp_based_timestamp);
						Register<Optional>("Rtx", &_rtx);
						Register<Optional>("TransportCc", &_transport_cc);
						Register<Optional>("StartBitrateHint", &_start_bitrate_hint, nullptr,
										   [=]() -> std::shared_ptr<ConfigError> {
											   // `0` turns the hint off, a negative value has no meaning
											   if (_start_bitrate_hint < 0)
											   {
												   return CreateConfigErrorPtr("StartBitrateHint must not be negative: %d", _start_bitrate_hint);
											   }
											   return nullptr;
										   });
					}

					int _timeout = 30000;
					int _fir_interval = 3000;
					// Minimum interval (ms) between adaptive PLI requests on unrecoverable video loss; 0 disables
					int _pli_min_interval_ms = 1000;
					bool _rtcp_based_timestamp = false;
					Rtx _rtx;
					TransportCc _transport_cc;
					// Sent to the WebRTC sender as x-google-start-bitrate in the SDP, in kbps, 0 leaves it out
					int _start_bitrate_hint = 1000;
				};
			}  // namespace pvd
		}  // namespace app
	}  // namespace vhost
}  // namespace cfg