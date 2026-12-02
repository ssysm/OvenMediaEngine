#include <gtest/gtest.h>

#include "config/config.h"
#include "modules/rtp_rtcp/rtp_header_extension/rtp_header_extension.h"
#include "modules/sdp/sdp_regex_pattern.h"
#include "modules/sdp/session_description.h"
#include "webrtc_application.h"

using pvd::WebRTCApplication;

namespace
{
std::shared_ptr<SessionDescription> ParseOfferSdp(const char *sdp_text)
{
	SDPRegexPattern::GetInstance()->Compile();
	auto sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
	if (sdp->FromString(sdp_text) == false)
	{
		return nullptr;
	}
	return sdp;
}

cfg::vhost::app::pvd::WebrtcProvider ParseWebrtcProviderConfig(const char *xml_text)
{
	auto doc = std::make_shared<pugi::xml_document>();
	auto parse_res = doc->load_string(xml_text);
	EXPECT_TRUE(parse_res) << parse_res.description();

	cfg::DataSource ds("", "Server.xml", doc, doc->child("WebRTC"));
	cfg::vhost::app::pvd::WebrtcProvider cfg;
	cfg.FromDataSource("WebRTC", cfg::ItemName("WebRTC"), ds);
	return cfg;
}

constexpr const char *kWhipOfferWithTwcc =
	"v=0\r\n"
	"o=- 12345 2 IN IP4 127.0.0.1\r\n"
	"s=-\r\n"
	"t=0 0\r\n"
	"a=group:BUNDLE 0 1\r\n"
	"a=extmap-allow-mixed\r\n"
	"m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
	"c=IN IP4 0.0.0.0\r\n"
	"a=mid:0\r\n"
	"a=sendonly\r\n"
	"a=rtcp-mux\r\n"
	"a=setup:actpass\r\n"
	"a=ice-ufrag:peerufrag\r\n"
	"a=ice-pwd:peerpassword12345678901234\r\n"
	"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
	"a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
	"a=rtpmap:96 H264/90000\r\n"
	"a=fmtp:96 packetization-mode=1;profile-level-id=42e01f\r\n"
	"a=rtcp-fb:96 nack\r\n"
	"a=rtcp-fb:96 nack pli\r\n"
	"a=rtcp-fb:96 transport-cc\r\n"
	"a=rtpmap:97 rtx/90000\r\n"
	"a=fmtp:97 apt=96\r\n"
	"m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
	"c=IN IP4 0.0.0.0\r\n"
	"a=mid:1\r\n"
	"a=sendonly\r\n"
	"a=rtcp-mux\r\n"
	"a=setup:actpass\r\n"
	"a=ice-ufrag:peerufrag\r\n"
	"a=ice-pwd:peerpassword12345678901234\r\n"
	"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
	"a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
	"a=rtpmap:111 opus/48000/2\r\n"
	"a=rtcp-fb:111 transport-cc\r\n";
}  // namespace

TEST(WebRTCStartBitrateHint, AppendsToExistingFmtp)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("packetization-mode=1;profile-level-id=42e01f", 1000);
	EXPECT_STREQ(fmtp.CStr(), "packetization-mode=1;profile-level-id=42e01f;x-google-start-bitrate=1000");
}

TEST(WebRTCStartBitrateHint, EmptyFmtpCarriesOnlyTheHint)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("", 1000);
	EXPECT_STREQ(fmtp.CStr(), "x-google-start-bitrate=1000");
}

TEST(WebRTCStartBitrateHint, ReplacesOfferedValue)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("x-google-start-bitrate=300; packetization-mode=1", 1000);
	EXPECT_STREQ(fmtp.CStr(), "packetization-mode=1;x-google-start-bitrate=1000");
}

TEST(WhipTransportCcNegotiation, NegotiatesOfferedExtmapIdAndRtcpFb)
{
	auto offer = ParseOfferSdp(kWhipOfferWithTwcc);
	ASSERT_NE(offer, nullptr);

	auto cfg = ParseWebrtcProviderConfig("<WebRTC><Rtx><Enable>true</Enable></Rtx></WebRTC>");
	auto answer = WebRTCApplication::BuildAnswerSDP(offer, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer, nullptr);

	auto media_list = answer->GetMediaList();
	ASSERT_EQ(media_list.size(), 2u);

	uint8_t video_ext_id = 0;
	ov::String video_ext_uri;
	ASSERT_TRUE(media_list[0]->FindExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, video_ext_id, video_ext_uri));
	EXPECT_EQ(video_ext_id, 7);

	auto h264 = media_list[0]->GetPayload(96);
	ASSERT_NE(h264, nullptr);
	EXPECT_TRUE(h264->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));

	auto rtx = media_list[0]->GetPayload(97);
	ASSERT_NE(rtx, nullptr);
	EXPECT_FALSE(rtx->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));

	uint8_t audio_ext_id = 0;
	ov::String audio_ext_uri;
	ASSERT_TRUE(media_list[1]->FindExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, audio_ext_id, audio_ext_uri));
	EXPECT_EQ(audio_ext_id, 7);
	auto opus = media_list[1]->GetPayload(111);
	ASSERT_NE(opus, nullptr);
	EXPECT_TRUE(opus->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
}

TEST(WhipTransportCcNegotiation, RespectsWildcardRtcpFb)
{
	const char *wildcard_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=extmap:5 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtpmap:97 rtx/90000\r\n"
		"a=fmtp:97 apt=96\r\n"
		"a=rtcp-fb:* transport-cc\r\n"
		"a=rtcp-fb:* nack pli\r\n";

	auto offer = ParseOfferSdp(wildcard_offer);
	ASSERT_NE(offer, nullptr);

	auto cfg = ParseWebrtcProviderConfig("<WebRTC><Rtx><Enable>true</Enable></Rtx></WebRTC>");
	auto answer = WebRTCApplication::BuildAnswerSDP(offer, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer, nullptr);
	ASSERT_EQ(answer->GetMediaList().size(), 1u);

	auto video = answer->GetMediaList()[0];
	EXPECT_EQ(video->GetPayload(0), nullptr);
	ASSERT_NE(video->GetPayload(96), nullptr);
	EXPECT_TRUE(video->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_TRUE(video->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::NackPli));
	ASSERT_NE(video->GetPayload(97), nullptr);
	EXPECT_FALSE(video->GetPayload(97)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
}

TEST(WhipTransportCcNegotiation, OmitsTransportCcWhenDisabledInConfig)
{
	auto offer = ParseOfferSdp(kWhipOfferWithTwcc);
	ASSERT_NE(offer, nullptr);

	auto cfg = ParseWebrtcProviderConfig("<WebRTC><TransportCc><Enable>false</Enable></TransportCc></WebRTC>");
	auto answer = WebRTCApplication::BuildAnswerSDP(offer, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer, nullptr);

	for (const auto &media : answer->GetMediaList())
	{
		uint8_t ext_id = 0;
		ov::String ext_uri;
		EXPECT_FALSE(media->FindExtmapItem(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, ext_id, ext_uri));
		for (const auto &payload : media->GetPayloadList())
		{
			EXPECT_FALSE(payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
		}
	}
}

TEST(WhipTransportCcNegotiation, OmitsRtcpFbWhenOfferLacksExtmap)
{
	const char *no_extmap_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtcp-fb:96 transport-cc\r\n";

	auto offer = ParseOfferSdp(no_extmap_offer);
	ASSERT_NE(offer, nullptr);

	auto cfg = ParseWebrtcProviderConfig("<WebRTC />");
	auto answer = WebRTCApplication::BuildAnswerSDP(offer, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer, nullptr);
	ASSERT_EQ(answer->GetMediaList().size(), 1u);
	auto h264 = answer->GetMediaList()[0]->GetPayload(96);
	ASSERT_NE(h264, nullptr);
	EXPECT_FALSE(h264->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
}

TEST(WebrtcProviderConfig, ParsesTransportCcAndPliDefaultsAndValidation)
{
	auto defaults = ParseWebrtcProviderConfig("<WebRTC />");
	EXPECT_TRUE(defaults.GetTransportCc().IsEnabled());
	EXPECT_EQ(defaults.GetTransportCc().GetFeedbackIntervalMs(), 100);
	EXPECT_EQ(defaults.GetPliMinIntervalMs(), 1000);

	auto custom = ParseWebrtcProviderConfig(
		"<WebRTC>"
		"  <PliMinIntervalMs>500</PliMinIntervalMs>"
		"  <TransportCc><Enable>false</Enable><FeedbackIntervalMs>50</FeedbackIntervalMs></TransportCc>"
		"</WebRTC>");
	EXPECT_FALSE(custom.GetTransportCc().IsEnabled());
	EXPECT_EQ(custom.GetTransportCc().GetFeedbackIntervalMs(), 50);
	EXPECT_EQ(custom.GetPliMinIntervalMs(), 500);

	EXPECT_THROW(ParseWebrtcProviderConfig("<WebRTC><PliMinIntervalMs>-1</PliMinIntervalMs></WebRTC>"), cfg::ConfigError);
	EXPECT_THROW(ParseWebrtcProviderConfig("<WebRTC><TransportCc><FeedbackIntervalMs>5</FeedbackIntervalMs></TransportCc></WebRTC>"), cfg::ConfigError);
}

TEST(WhipTransportCcNegotiation, RejectsSubstringOnlyTwccUri)
{
	const char *bad_uri_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01-custom\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtcp-fb:96 transport-cc\r\n";

	auto offer = ParseOfferSdp(bad_uri_offer);
	ASSERT_NE(offer, nullptr);

	auto cfg = ParseWebrtcProviderConfig("<WebRTC />");
	auto answer = WebRTCApplication::BuildAnswerSDP(offer, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer, nullptr);
	auto video = answer->GetMediaList()[0];
	uint8_t ext_id = 0;
	ov::String ext_uri;
	EXPECT_FALSE(video->FindExtmapExact(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, ext_id, ext_uri));
	EXPECT_FALSE(video->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
}

TEST(WhipTransportCcNegotiation, RespectsExtmapDirectionAndSessionLevelFallback)
{
	// 1. Inactive / recvonly extmap on sendrecv m-line must NOT negotiate TWCC
	const char *non_sending_extmap_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendrecv\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=extmap:7/recvonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtcp-fb:96 transport-cc\r\n"
		"m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:1\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=extmap:8/inactive http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=rtpmap:111 opus/48000/2\r\n"
		"a=rtcp-fb:111 transport-cc\r\n";

	auto cfg = ParseWebrtcProviderConfig("<WebRTC />");
	auto offer1 = ParseOfferSdp(non_sending_extmap_offer);
	ASSERT_NE(offer1, nullptr);
	auto answer1 = WebRTCApplication::BuildAnswerSDP(offer1, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer1, nullptr);
	for (const auto &media : answer1->GetMediaList())
	{
		uint8_t ext_id = 0;
		ov::String ext_uri;
		EXPECT_FALSE(media->FindExtmapExact(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, ext_id, ext_uri));
		for (const auto &payload : media->GetPayloadList())
		{
			EXPECT_FALSE(payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
		}
	}

	// 2. Session-level extmap with sendonly direction falls back cleanly and answers with recvonly
	const char *session_level_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=extmap:9/sendonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtcp-fb:96 transport-cc\r\n";

	auto offer2 = ParseOfferSdp(session_level_offer);
	ASSERT_NE(offer2, nullptr);
	auto answer2 = WebRTCApplication::BuildAnswerSDP(offer2, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer2, nullptr);
	auto video2 = answer2->GetMediaList()[0];
	uint8_t ext_id = 0;
	ov::String ext_uri;
	MediaDescription::Direction ext_dir = MediaDescription::Direction::Unknown;
	ASSERT_TRUE(video2->FindExtmapExact(RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE, ext_id, ext_uri, &ext_dir));
	EXPECT_EQ(ext_id, 9);
	EXPECT_EQ(video2->GetExtmapDirection(9), MediaDescription::Direction::RecvOnly);
	EXPECT_EQ(ext_dir, MediaDescription::Direction::RecvOnly);
	EXPECT_TRUE(video2->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
}

TEST(WhipTransportCcNegotiation, EchoesRtcpRsizeAndNegotiatedFeedbackCapsOnlyWhenOffered)
{
	const char *rsize_offer =
		"v=0\r\n"
		"o=- 12345 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=mid:0\r\n"
		"a=sendonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtcp-rsize\r\n"
		"a=setup:actpass\r\n"
		"a=ice-ufrag:peerufrag\r\n"
		"a=ice-pwd:peerpassword12345678901234\r\n"
		"a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
		"a=rtpmap:96 H264/90000\r\n"
		"a=rtcp-fb:96 nack pli\r\n";

	auto cfg = ParseWebrtcProviderConfig("<WebRTC />");
	auto offer_with_rsize = ParseOfferSdp(rsize_offer);
	ASSERT_NE(offer_with_rsize, nullptr);
	auto answer_with_rsize = WebRTCApplication::BuildAnswerSDP(offer_with_rsize, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer_with_rsize, nullptr);
	EXPECT_TRUE(answer_with_rsize->GetMediaList()[0]->IsUseRtcpRsize());
	EXPECT_TRUE(answer_with_rsize->GetMediaList()[0]->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::NackPli));
	EXPECT_FALSE(answer_with_rsize->GetMediaList()[0]->GetPayload(96)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::CcmFir));

	// kWhipOfferWithTwcc has no a=rtcp-rsize -> answer must omit it
	auto offer_without_rsize = ParseOfferSdp(kWhipOfferWithTwcc);
	ASSERT_NE(offer_without_rsize, nullptr);
	auto answer_without_rsize = WebRTCApplication::BuildAnswerSDP(offer_without_rsize, "localufrag", {}, "AA:BB:CC", cfg);
	ASSERT_NE(answer_without_rsize, nullptr);
	EXPECT_FALSE(answer_without_rsize->GetMediaList()[0]->IsUseRtcpRsize());
}
