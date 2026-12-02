//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#include <gtest/gtest.h>

#include <base/ovlibrary/byte_io.h>
#include <modules/rtp_rtcp/red_rtp_packet.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_abs_send_time.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_playout_delay.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_transport_cc.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extensions.h>
#include <modules/rtp_rtcp/rtx_rtp_packet.h>
#include <modules/rtp_rtcp/ulpfec_generator.h>
#include <modules/sdp/sdp_regex_pattern.h>

#include "rtc_rtp_rewrite_rule.h"
#include "whep_negotiator.h"

namespace
{
	// What RtcStream::CreateSessionDescription() makes for a stream with H264 video (RTX on) and stereo Opus
	ov::String StreamSdp(bool stereo = true, bool with_video = true, bool with_audio = true)
	{
		ov::String sdp =
			"v=0\r\n"
			"o=OvenMediaEngine 100 2 IN IP4 127.0.0.1\r\n"
			"s=-\r\n"
			"t=0 0\r\n"
			"a=group:BUNDLE vmid01 amid01\r\n"
			"a=msid-semantic:WMS streammsid\r\n"
			"a=fingerprint:sha-256 AA:BB:CC:DD\r\n"
			"a=ice-options:trickle\r\n"
			"a=ice-ufrag:streamufrag\r\n"
			"a=ice-pwd:streampwdstreampwdstreampwd\r\n";

		if (with_video)
		{
			sdp +=
				"m=video 9 UDP/TLS/RTP/SAVPF 98 99\r\n"
				"c=IN IP4 0.0.0.0\r\n"
				"a=sendonly\r\n"
				"a=mid:vmid01\r\n"
				"a=setup:actpass\r\n"
				"a=rtcp-mux\r\n"
				"a=rtcp-rsize\r\n"
				"a=msid:streammsid videotrack\r\n"
				"a=extmap:1 urn:ietf:params:rtp-hdrext:framemarking\r\n"
				"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
				"a=extmap:4 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
				"a=rtpmap:98 H264/90000\r\n"
				"a=fmtp:98 packetization-mode=1;profile-level-id=42e01f;level-asymmetry-allowed=1\r\n"
				"a=rtcp-fb:98 goog-remb\r\n"
				"a=rtcp-fb:98 transport-cc\r\n"
				"a=rtcp-fb:98 nack\r\n"
				"a=rtpmap:99 rtx/90000\r\n"
				"a=fmtp:99 apt=98\r\n"
				"a=ssrc-group:FID 1111 2222\r\n"
				"a=ssrc:1111 cname:streamcname\r\n"
				"a=ssrc:2222 cname:streamcname\r\n";
		}

		if (with_audio)
		{
			sdp +=
				"m=audio 9 UDP/TLS/RTP/SAVPF 110\r\n"
				"c=IN IP4 0.0.0.0\r\n"
				"a=sendonly\r\n"
				"a=mid:amid01\r\n"
				"a=setup:actpass\r\n"
				"a=rtcp-mux\r\n"
				"a=rtcp-rsize\r\n"
				"a=msid:streammsid audiotrack\r\n"
				"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
				"a=extmap:4 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
				"a=rtpmap:110 OPUS/48000/2\r\n";
			sdp += stereo ? "a=fmtp:110 sprop-stereo=1;stereo=1;minptime=10;useinbandfec=1\r\n"
						  : "a=fmtp:110 sprop-stereo=0;stereo=0;minptime=10;useinbandfec=1\r\n";
			sdp +=
				"a=rtcp-fb:110 transport-cc\r\n"
				"a=ssrc:3333 cname:streamcname\r\n";
		}

		return sdp;
	}

	const char *CHROME_AUDIO_SECTION =
		"m=audio 9 UDP/TLS/RTP/SAVPF 111 63 9 0 8\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=rtcp:9 IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pUfr\r\n"
		"a=ice-pwd:peerpwdpeerpwdpeerpwdpe\r\n"
		"a=ice-options:trickle\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:0\r\n"
		"a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
		"a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtcp-rsize\r\n"
		"a=rtpmap:111 opus/48000/2\r\n"
		"a=rtcp-fb:111 transport-cc\r\n"
		"a=fmtp:111 minptime=10;useinbandfec=1;stereo=1\r\n"
		"a=rtpmap:63 red/48000/2\r\n"
		"a=fmtp:63 111/111\r\n"
		"a=rtpmap:9 G722/8000\r\n"
		"a=rtpmap:0 PCMU/8000\r\n"
		"a=rtpmap:8 PCMA/8000\r\n";

	const char *CHROME_VIDEO_SECTION =
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=rtcp:9 IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pUfr\r\n"
		"a=ice-pwd:peerpwdpeerpwdpeerpwdpe\r\n"
		"a=ice-options:trickle\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:1\r\n"
		"a=extmap:14 urn:ietf:params:rtp-hdrext:toffset\r\n"
		"a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
		"a=extmap:13 urn:3gpp:video-orientation\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n"
		"a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtcp-rsize\r\n"
		"a=rtpmap:96 VP8/90000\r\n"
		"a=rtcp-fb:96 goog-remb\r\n"
		"a=rtcp-fb:96 transport-cc\r\n"
		"a=rtcp-fb:96 ccm fir\r\n"
		"a=rtcp-fb:96 nack\r\n"
		"a=rtcp-fb:96 nack pli\r\n"
		"a=rtpmap:97 rtx/90000\r\n"
		"a=fmtp:97 apt=96\r\n"
		"a=rtpmap:102 H264/90000\r\n"
		"a=rtcp-fb:102 goog-remb\r\n"
		"a=rtcp-fb:102 transport-cc\r\n"
		"a=rtcp-fb:102 nack\r\n"
		"a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f\r\n"
		"a=rtpmap:103 rtx/90000\r\n"
		"a=fmtp:103 apt=102\r\n"
		"a=rtpmap:106 H264/90000\r\n"
		"a=rtcp-fb:106 goog-remb\r\n"
		"a=rtcp-fb:106 transport-cc\r\n"
		"a=rtcp-fb:106 nack\r\n"
		"a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
		"a=rtpmap:107 rtx/90000\r\n"
		"a=fmtp:107 apt=106\r\n"
		"a=rtpmap:39 H264/90000\r\n"
		"a=fmtp:39 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f\r\n"
		"a=rtpmap:40 rtx/90000\r\n"
		"a=fmtp:40 apt=39\r\n";

	ov::String ChromeOffer(bool with_audio = true, bool with_video = true)
	{
		ov::String mids;
		if (with_audio)
		{
			mids += " 0";
		}
		if (with_video)
		{
			mids += " 1";
		}

		ov::String sdp =
			"v=0\r\n"
			"o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
			"s=-\r\n"
			"t=0 0\r\n";
		sdp.AppendFormat("a=group:BUNDLE%s\r\n", mids.CStr());
		sdp += "a=extmap-allow-mixed\r\n"
			   "a=msid-semantic: WMS\r\n";

		if (with_audio)
		{
			sdp += CHROME_AUDIO_SECTION;
		}
		if (with_video)
		{
			sdp += CHROME_VIDEO_SECTION;
		}

		return sdp;
	}

	std::shared_ptr<SessionDescription> Parse(const ov::String &text, SessionDescription::SdpType type)
	{
		// main() compiles these at startup
		static const bool compiled = SDPRegexPattern::GetInstance()->Compile();
		EXPECT_TRUE(compiled);

		auto sdp = std::make_shared<SessionDescription>(type);
		EXPECT_TRUE(sdp->FromString(text)) << text.CStr();
		return sdp;
	}

	WhepNegotiator::Result Negotiate(const ov::String &stream_sdp, const ov::String &offer_sdp)
	{
		std::vector<IceCandidate> candidates;
		candidates.emplace_back(IceCandidate("UDP", ov::SocketAddress::CreateAndGetFirst("192.0.2.10", 10000)));

		return WhepNegotiator::Negotiate(Parse(stream_sdp, SessionDescription::SdpType::Offer),
										 Parse(offer_sdp, SessionDescription::SdpType::Offer),
										 "localufr", "localpwdlocalpwdlocalpwdlocalpwd",
										 candidates, 12345);
	}
}  // namespace

TEST(WhepNegotiator, AnswersChromeOfferWithPlayerNumbering)
{
	auto result = Negotiate(StreamSdp(), ChromeOffer());
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	// The answer follows the offer's m= order and mids
	const auto &answer_media = result.answer_sdp->GetMediaList();
	ASSERT_EQ(answer_media.size(), 2u);

	auto audio = answer_media[0];
	auto video = answer_media[1];

	EXPECT_EQ(audio->GetMediaType(), MediaDescription::MediaType::Audio);
	EXPECT_EQ(audio->GetMid().value_or(""), "0");
	EXPECT_EQ(audio->GetDirection(), MediaDescription::Direction::SendOnly);
	EXPECT_EQ(audio->GetSetup(), MediaDescription::SetupType::Passive);
	EXPECT_EQ(audio->GetSsrc().value_or(0), 3333u);
	EXPECT_EQ(audio->GetIceUfrag(), "localufr");

	EXPECT_EQ(video->GetMediaType(), MediaDescription::MediaType::Video);
	EXPECT_EQ(video->GetMid().value_or(""), "1");
	EXPECT_EQ(video->GetSsrc().value_or(0), 1111u);
	EXPECT_EQ(video->GetRtxSsrc().value_or(0), 2222u);

	// Opus with the player's payload type and the stream's stereo parameters
	auto opus = audio->GetFirstPayload();
	ASSERT_NE(opus, nullptr);
	EXPECT_EQ(opus->GetId(), 111);
	EXPECT_EQ(opus->GetCodec(), PayloadAttr::SupportCodec::OPUS);
	EXPECT_EQ(opus->GetCodecRate(), 48000u);
	EXPECT_EQ(opus->GetCodecParams(), "2");
	EXPECT_NE(opus->GetFmtp().IndexOf("stereo=1"), -1);
	EXPECT_NE(opus->GetFmtp().IndexOf("sprop-stereo=1"), -1);
	EXPECT_EQ(audio->GetPayloadList().size(), 1u);

	// H264: the 42e01f packetization-mode=1 payload, with its RTX
	auto h264 = video->GetFirstPayload();
	ASSERT_NE(h264, nullptr);
	EXPECT_EQ(h264->GetId(), 106);
	EXPECT_EQ(h264->GetCodec(), PayloadAttr::SupportCodec::H264);
	EXPECT_NE(h264->GetFmtp().IndexOf("profile-level-id=42e01f"), -1);
	EXPECT_TRUE(h264->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack));
	EXPECT_TRUE(h264->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_FALSE(h264->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::NackPli));

	auto rtx = video->GetPayload(107);
	ASSERT_NE(rtx, nullptr);
	EXPECT_EQ(rtx->GetCodec(), PayloadAttr::SupportCodec::RTX);
	EXPECT_EQ(rtx->GetFmtp(), "apt=106");
	EXPECT_EQ(video->GetPayloadList().size(), 2u);

	// Extensions OME writes, under the player's ids; framemarking was not offered
	EXPECT_EQ(video->GetExtmapItem(3), "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
	EXPECT_EQ(video->GetExtmapItem(2), "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time");
	EXPECT_EQ(video->GetExtmap().size(), 2u);

	auto answer_text = result.answer_sdp->ToString();
	EXPECT_NE(answer_text.IndexOf("a=group:BUNDLE 0 1"), -1) << answer_text.CStr();
	EXPECT_NE(answer_text.IndexOf("a=candidate:"), -1);

	// Packets go from OME's numbering to the player's
	auto &rule = *result.rewrite_rule;
	EXPECT_EQ(rule.GetRemotePayloadType(98).value_or(0), 106);
	EXPECT_EQ(rule.GetRemotePayloadType(99).value_or(0), 107);
	EXPECT_EQ(rule.GetRemotePayloadType(110).value_or(0), 111);
	EXPECT_EQ(rule.GetRemoteExtensionId(true, 3).value_or(0), 3);
	EXPECT_EQ(rule.GetRemoteExtensionId(true, 4).value_or(0), 2);
	EXPECT_FALSE(rule.GetRemoteExtensionId(true, 1).has_value());
	EXPECT_EQ(rule.GetRemoteExtensionId(false, 4).value_or(0), 2);

	// The internal descriptions are in OME's numbering, in the stream's order
	const auto &local_media = result.local_sdp->GetMediaList();
	const auto &peer_media	= result.peer_sdp->GetMediaList();
	ASSERT_EQ(local_media.size(), 2u);
	ASSERT_EQ(peer_media.size(), 2u);
	EXPECT_EQ(local_media[0]->GetMid().value_or(""), "vmid01");
	EXPECT_EQ(peer_media[0]->GetFirstPayload()->GetId(), 98);
	ASSERT_NE(peer_media[0]->GetPayload(99), nullptr);
	EXPECT_EQ(peer_media[0]->GetPayload(99)->GetCodec(), PayloadAttr::SupportCodec::RTX);
	EXPECT_FALSE(peer_media[0]->GetExtmapItem(3).IsEmpty());
	EXPECT_EQ(peer_media[1]->GetFirstPayload()->GetId(), 110);

	EXPECT_EQ(result.local_sdp->GetSessionId(), 12345u);
	EXPECT_EQ(result.local_sdp->GetIceUfrag(), "localufr");
	EXPECT_EQ(result.peer_sdp->GetIceUfrag(), "pUfr");
	EXPECT_EQ(result.peer_sdp->GetFingerprintValue(), "11:22:33:44");
}

TEST(WhepNegotiator, MonoStreamAnswersStereoZero)
{
	auto result = Negotiate(StreamSdp(false), ChromeOffer());
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	auto opus = result.answer_sdp->GetMediaList()[0]->GetFirstPayload();
	EXPECT_NE(opus->GetFmtp().IndexOf("stereo=0"), -1);
}

TEST(WhepNegotiator, AudioOnlyOfferRejectsVideoInternally)
{
	auto result = Negotiate(StreamSdp(), ChromeOffer(true, false));
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	ASSERT_EQ(result.answer_sdp->GetMediaList().size(), 1u);

	// RtcSession still sees the stream's video section, as rejected, so it finds the stream's playlist
	const auto &peer_media = result.peer_sdp->GetMediaList();
	ASSERT_EQ(peer_media.size(), 2u);
	EXPECT_EQ(peer_media[0]->GetMediaType(), MediaDescription::MediaType::Video);
	EXPECT_EQ(peer_media[0]->GetPort(), 0);
	EXPECT_EQ(peer_media[1]->GetPort(), 9);
}

TEST(WhepNegotiator, AudioOnlyStreamRejectsOfferedVideo)
{
	auto result = Negotiate(StreamSdp(true, false, true), ChromeOffer());
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	const auto &answer_media = result.answer_sdp->GetMediaList();
	ASSERT_EQ(answer_media.size(), 2u);
	EXPECT_EQ(answer_media[0]->GetPort(), 9);
	EXPECT_EQ(answer_media[1]->GetPort(), 0);

	// A rejected section stays out of the BUNDLE group
	auto answer_text = result.answer_sdp->ToString();
	EXPECT_NE(answer_text.IndexOf("a=group:BUNDLE 0\r\n"), -1) << answer_text.CStr();
	EXPECT_NE(answer_text.IndexOf("m=video 0 "), -1) << answer_text.CStr();

	ASSERT_EQ(result.peer_sdp->GetMediaList().size(), 1u);
}

TEST(WhepNegotiator, SecondAudioSectionIsRejected)
{
	ov::String offer = ChromeOffer(true, false);
	ov::String second_audio(CHROME_AUDIO_SECTION);
	second_audio = second_audio.Replace("a=mid:0", "a=mid:2");
	offer += second_audio;

	auto result = Negotiate(StreamSdp(), offer);
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	const auto &answer_media = result.answer_sdp->GetMediaList();
	ASSERT_EQ(answer_media.size(), 2u);
	EXPECT_EQ(answer_media[0]->GetPort(), 9);
	EXPECT_EQ(answer_media[1]->GetPort(), 0);
	EXPECT_EQ(answer_media[1]->GetMid().value_or(""), "2");
}

TEST(WhepNegotiator, NoCommonCodecIsNotAcceptable)
{
	// The player only takes VP8, the stream only has H264 (and no audio)
	ov::String offer =
		"v=0\r\n"
		"o=- 1 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=group:BUNDLE 0\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pUfr\r\n"
		"a=ice-pwd:peerpwdpeerpwdpeerpwdpe\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:0\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtpmap:96 VP8/90000\r\n";

	auto result = Negotiate(StreamSdp(true, true, false), offer);
	EXPECT_FALSE(result.IsSucceeded());
	EXPECT_EQ(result.status_code, http::StatusCode::NotAcceptable);
}

TEST(WhepNegotiator, PassiveSetupIsNotAcceptable)
{
	ov::String offer = ChromeOffer().Replace("a=setup:actpass", "a=setup:passive");

	auto result = Negotiate(StreamSdp(), offer);
	EXPECT_FALSE(result.IsSucceeded());
	EXPECT_EQ(result.status_code, http::StatusCode::NotAcceptable);
}

TEST(WhepNegotiator, MissingFingerprintIsBadRequest)
{
	ov::String offer = ChromeOffer().Replace("a=fingerprint:sha-256 11:22:33:44\r\n", "");

	auto result = Negotiate(StreamSdp(), offer);
	EXPECT_FALSE(result.IsSucceeded());
	EXPECT_EQ(result.status_code, http::StatusCode::BadRequest);
}

TEST(WhepNegotiator, SelectH264PayloadNeedsPacketizationMode1)
{
	auto offer = Parse(ChromeOffer(false, true), SessionDescription::SdpType::Offer);
	auto video = offer->GetMediaList()[0];

	auto selected = WhepNegotiator::SelectH264Payload(*video);
	ASSERT_NE(selected, nullptr);
	EXPECT_EQ(selected->GetId(), 106);
}

TEST(WhepNegotiator, ParseFmtp)
{
	auto params = WhepNegotiator::ParseFmtp(" Packetization-Mode=1; profile-level-id=42e01f;stereo ");
	EXPECT_EQ(params["packetization-mode"], "1");
	EXPECT_EQ(params["profile-level-id"], "42e01f");
	EXPECT_EQ(params.count("stereo"), 1u);
}

TEST(RtcRtpRewriteRule, RewritesOneByteHeaderExtensions)
{
	// V=2 X=1 CC=0, PT 98, extension block (0xBEDE, 2 words):
	//   id 3 (len 2): 0x31 aa bb   id 4 (len 3): 0x42 cc dd ee   id 1 (len 1): 0x10 ff
	uint8_t packet[] = {
		0x90, 98, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1,
		0xBE, 0xDE, 0x00, 0x03,
		0x31, 0xAA, 0xBB,
		0x42, 0xCC, 0xDD, 0xEE,
		0x10, 0xFF,
		0x00, 0x00, 0x00};

	std::map<uint8_t, uint8_t> id_map = {{3, 5}, {4, 2}};
	ASSERT_TRUE(RtcRtpRewriteRule::RewriteExtensionIds(packet, sizeof(packet), id_map));

	EXPECT_EQ(packet[16], 0x51);  // 3 -> 5
	EXPECT_EQ(packet[17], 0xAA);
	EXPECT_EQ(packet[19], 0x22);  // 4 -> 2, length kept
	EXPECT_EQ(packet[20], 0xCC);
	EXPECT_EQ(packet[23], 0x00);  // id 1 is not negotiated: padding
	EXPECT_EQ(packet[24], 0x00);
}

TEST(RtcRtpRewriteRule, RewritesTwoByteHeaderExtensions)
{
	uint8_t packet[] = {
		0x90, 98, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1,
		0x10, 0x00, 0x00, 0x02,
		0x03, 0x02, 0xAA, 0xBB,
		0x07, 0x01, 0xCC, 0x00};

	std::map<uint8_t, uint8_t> id_map = {{3, 20}};
	ASSERT_TRUE(RtcRtpRewriteRule::RewriteExtensionIds(packet, sizeof(packet), id_map));

	EXPECT_EQ(packet[16], 20);
	EXPECT_EQ(packet[18], 0xAA);
	EXPECT_EQ(packet[20], 0x00);
	EXPECT_EQ(packet[21], 0x00);
	EXPECT_EQ(packet[22], 0x00);
}

TEST(RtcRtpRewriteRule, RejectsTruncatedExtensionBlock)
{
	uint8_t packet[] = {
		0x90, 98, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1,
		0xBE, 0xDE, 0x00, 0x04,
		0x31, 0xAA, 0xBB, 0x00};

	EXPECT_FALSE(RtcRtpRewriteRule::RewriteExtensionIds(packet, sizeof(packet), {}));
}

TEST(RtcRtpRewriteRule, PacketWithoutExtensionIsUntouched)
{
	uint8_t packet[] = {0x80, 98, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1};
	uint8_t copy[sizeof(packet)];
	memcpy(copy, packet, sizeof(packet));

	EXPECT_TRUE(RtcRtpRewriteRule::RewriteExtensionIds(packet, sizeof(packet), {{1, 2}}));
	EXPECT_EQ(memcmp(packet, copy, sizeof(packet)), 0);
}

TEST(WhepNegotiator, NegotiatesPlayoutDelayTwccAbsSendTimeAndExtmapDirections)
{
	// Stream enables playout-delay (2), transport-wide-cc (3), and abs-send-time (4).
	ov::String stream_sdp = StreamSdp().Replace(
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
		"a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n");

	auto result = Negotiate(stream_sdp, ChromeOffer());
	ASSERT_TRUE(result.IsSucceeded()) << result.error_message.CStr();

	auto answer_video = result.answer_sdp->GetMediaList()[1];
	EXPECT_EQ(answer_video->GetExtmapItem(5), "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay");
	EXPECT_EQ(answer_video->GetExtmapItem(3), "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
	EXPECT_EQ(answer_video->GetExtmapItem(2), "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time");
	EXPECT_EQ(answer_video->GetExtmap().size(), 3u);

	auto peer_video = result.peer_sdp->GetMediaList()[0];
	EXPECT_EQ(peer_video->GetExtmapItem(2), "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay");
	EXPECT_EQ(peer_video->GetExtmapItem(3), "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
	EXPECT_EQ(peer_video->GetExtmapItem(4), "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time");

	auto &rule = *result.rewrite_rule;
	EXPECT_EQ(rule.GetRemoteExtensionId(true, 2).value_or(0), 5);
	EXPECT_EQ(rule.GetRemoteExtensionId(true, 3).value_or(0), 3);
	EXPECT_EQ(rule.GetRemoteExtensionId(true, 4).value_or(0), 2);

	// When client omits transport-wide-cc extmap (or marks it sendonly), transport-cc rtcp-fb must NOT be negotiated.
	ov::String no_twcc_offer = ChromeOffer().Replace(
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
		"a=extmap:3/sendonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n");
	auto no_twcc_res = Negotiate(stream_sdp, no_twcc_offer);
	ASSERT_TRUE(no_twcc_res.IsSucceeded()) << no_twcc_res.error_message.CStr();

	auto ans_vid_no_twcc  = no_twcc_res.answer_sdp->GetMediaList()[1];
	auto peer_vid_no_twcc = no_twcc_res.peer_sdp->GetMediaList()[0];
	EXPECT_TRUE(ans_vid_no_twcc->GetExtmapItem(3).IsEmpty());
	EXPECT_FALSE(ans_vid_no_twcc->GetFirstPayload()->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_TRUE(peer_vid_no_twcc->GetExtmapItem(3).IsEmpty());
	EXPECT_FALSE(peer_vid_no_twcc->GetFirstPayload()->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_FALSE(no_twcc_res.rewrite_rule->GetRemoteExtensionId(true, 3).has_value());

	// When client offers transport-wide-cc extmap WITHOUT a=rtcp-fb:<pt> transport-cc,
	// neither extmap nor transport-cc feedback should be negotiated.
	ov::String no_twcc_fb_offer = ChromeOffer()
									  .Replace("a=rtcp-fb:106 transport-cc\r\n", "")
									  .Replace("a=rtcp-fb:111 transport-cc\r\n", "");
	auto no_twcc_fb_res = Negotiate(stream_sdp, no_twcc_fb_offer);
	ASSERT_TRUE(no_twcc_fb_res.IsSucceeded()) << no_twcc_fb_res.error_message.CStr();

	auto ans_aud_no_fb	= no_twcc_fb_res.answer_sdp->GetMediaList()[0];
	auto ans_vid_no_fb	= no_twcc_fb_res.answer_sdp->GetMediaList()[1];
	auto peer_vid_no_fb = no_twcc_fb_res.peer_sdp->GetMediaList()[0];
	auto peer_aud_no_fb = no_twcc_fb_res.peer_sdp->GetMediaList()[1];
	EXPECT_TRUE(ans_aud_no_fb->GetExtmapItem(3).IsEmpty());
	EXPECT_TRUE(ans_vid_no_fb->GetExtmapItem(3).IsEmpty());
	EXPECT_TRUE(peer_vid_no_fb->GetExtmapItem(3).IsEmpty());
	EXPECT_TRUE(peer_aud_no_fb->GetExtmapItem(3).IsEmpty());
	EXPECT_FALSE(ans_vid_no_fb->GetFirstPayload()->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_FALSE(peer_vid_no_fb->GetFirstPayload()->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_FALSE(no_twcc_fb_res.rewrite_rule->GetRemoteExtensionId(true, 3).has_value());
	EXPECT_FALSE(no_twcc_fb_res.rewrite_rule->GetRemoteExtensionId(false, 3).has_value());

	// RFC 8285 §7: media-level explicit /recvonly extmap must be answered with /sendonly.
	ov::String media_recvonly_offer = ChromeOffer()
										  .Replace(
											  "a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
											  "a=extmap:3/recvonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n")
										  .Replace(
											  "a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n",
											  "a=extmap:2/recvonly http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n");
	auto media_recvonly_res = Negotiate(stream_sdp, media_recvonly_offer);
	ASSERT_TRUE(media_recvonly_res.IsSucceeded()) << media_recvonly_res.error_message.CStr();

	auto ans_vid_media_ro = media_recvonly_res.answer_sdp->GetMediaList()[1];
	EXPECT_EQ(ans_vid_media_ro->GetExtmapDirection(3), MediaDescription::Direction::SendOnly);
	EXPECT_EQ(ans_vid_media_ro->GetExtmapDirection(2), MediaDescription::Direction::SendOnly);
	EXPECT_EQ(ans_vid_media_ro->GetExtmapDirection(5), MediaDescription::Direction::Unknown);
	const auto media_ro_text = media_recvonly_res.answer_sdp->ToString();
	EXPECT_NE(media_ro_text.IndexOf("a=extmap:3/sendonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"), -1)
		<< media_ro_text.CStr();
	EXPECT_NE(media_ro_text.IndexOf("a=extmap:2/sendonly http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"), -1)
		<< media_ro_text.CStr();

	// RFC 8285 §5 & §7: session-level explicit /recvonly extmap (when m= section has no media-level extmaps)
	// must also be answered with /sendonly.
	ov::String session_recvonly_offer =
		"v=0\r\n"
		"o=- 1 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=group:BUNDLE 1\r\n"
		"a=extmap:3/recvonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=extmap:2/recvonly http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 106 107\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:pUfr\r\n"
		"a=ice-pwd:peerpwdpeerpwdpeerpwdpe\r\n"
		"a=fingerprint:sha-256 11:22:33:44\r\n"
		"a=setup:actpass\r\n"
		"a=mid:1\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtpmap:106 H264/90000\r\n"
		"a=rtcp-fb:106 transport-cc\r\n"
		"a=rtcp-fb:106 nack\r\n"
		"a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
		"a=rtpmap:107 rtx/90000\r\n"
		"a=fmtp:107 apt=106\r\n";
	auto session_recvonly_res = Negotiate(stream_sdp, session_recvonly_offer);
	ASSERT_TRUE(session_recvonly_res.IsSucceeded()) << session_recvonly_res.error_message.CStr();

	auto ans_vid_sess_ro = session_recvonly_res.answer_sdp->GetMediaList()[0];
	EXPECT_EQ(ans_vid_sess_ro->GetExtmapDirection(3), MediaDescription::Direction::SendOnly);
	EXPECT_EQ(ans_vid_sess_ro->GetExtmapDirection(2), MediaDescription::Direction::SendOnly);
	const auto sess_ro_text = session_recvonly_res.answer_sdp->ToString();
	EXPECT_NE(sess_ro_text.IndexOf("a=extmap:3/sendonly http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"), -1)
		<< sess_ro_text.CStr();
	EXPECT_NE(sess_ro_text.IndexOf("a=extmap:2/sendonly http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"), -1)
		<< sess_ro_text.CStr();
}

TEST(WhepNegotiator, NegotiatesRedUlpfecAndOptionalRedRtx)
{
	ov::String stream_with_fec = StreamSdp().Replace(
		"m=video 9 UDP/TLS/RTP/SAVPF 98 99\r\n",
		"m=video 9 UDP/TLS/RTP/SAVPF 98 99 120 121 122\r\n");
	stream_with_fec = stream_with_fec.Replace(
		"a=fmtp:99 apt=98\r\n",
		"a=fmtp:99 apt=98\r\n"
		"a=rtpmap:120 red/90000\r\n"
		"a=rtpmap:121 rtx/90000\r\n"
		"a=fmtp:121 apt=120\r\n"
		"a=rtpmap:122 ulpfec/90000\r\n");

	// Case 1: Client offers RED + ULPFEC + RED-RTX -> all 3 negotiated with client PTs in answer and OME PTs in peer_sdp.
	ov::String offer_with_fec_rtx = ChromeOffer().Replace(
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40\r\n",
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40 116 117 118\r\n");
	offer_with_fec_rtx +=
		"a=rtpmap:116 red/90000\r\n"
		"a=rtpmap:117 rtx/90000\r\n"
		"a=fmtp:117 apt=116\r\n"
		"a=rtpmap:118 ulpfec/90000\r\n";

	auto res_full = Negotiate(stream_with_fec, offer_with_fec_rtx);
	ASSERT_TRUE(res_full.IsSucceeded()) << res_full.error_message.CStr();

	auto ans_video = res_full.answer_sdp->GetMediaList()[1];
	ASSERT_NE(ans_video->GetPayload(106), nullptr);
	ASSERT_NE(ans_video->GetPayload(107), nullptr);
	ASSERT_NE(ans_video->GetPayload(116), nullptr);
	EXPECT_EQ(ans_video->GetPayload(116)->GetCodec(), PayloadAttr::SupportCodec::RED);
	ASSERT_NE(ans_video->GetPayload(117), nullptr);
	EXPECT_EQ(ans_video->GetPayload(117)->GetCodec(), PayloadAttr::SupportCodec::RTX);
	EXPECT_EQ(ans_video->GetPayload(117)->GetFmtp(), "apt=116");
	ASSERT_NE(ans_video->GetPayload(118), nullptr);
	EXPECT_EQ(ans_video->GetPayload(118)->GetCodecStr().LowerCaseString(), "ulpfec");
	EXPECT_EQ(ans_video->GetRtxSsrc().value_or(0), 2222u);

	auto peer_video = res_full.peer_sdp->GetMediaList()[0];
	ASSERT_NE(peer_video->GetPayload(120), nullptr);
	ASSERT_NE(peer_video->GetPayload(121), nullptr);
	EXPECT_EQ(peer_video->GetPayload(121)->GetFmtp(), "apt=120");
	ASSERT_NE(peer_video->GetPayload(122), nullptr);

	auto &rule_full = *res_full.rewrite_rule;
	EXPECT_EQ(rule_full.GetRemotePayloadType(98).value_or(0), 106);
	EXPECT_EQ(rule_full.GetRemotePayloadType(99).value_or(0), 107);
	EXPECT_EQ(rule_full.GetRemotePayloadType(120).value_or(0), 116);
	EXPECT_EQ(rule_full.GetRemotePayloadType(121).value_or(0), 117);
	EXPECT_EQ(rule_full.GetRemotePayloadType(122).value_or(0), 118);
	EXPECT_EQ(rule_full.GetLocalRedPayloadType().value_or(0), 120);
	EXPECT_EQ(rule_full.GetLocalRedRtxPayloadType().value_or(0), 121);
	EXPECT_EQ(rule_full.GetLocalUlpfecPayloadType().value_or(0), 122);

	// Case 2: Client offers RED + ULPFEC WITHOUT RED-RTX -> RED + ULPFEC negotiated, RED-RTX omitted!
	ov::String offer_fec_no_red_rtx = ChromeOffer().Replace(
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40\r\n",
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40 116 118\r\n");
	offer_fec_no_red_rtx +=
		"a=rtpmap:116 red/90000\r\n"
		"a=rtpmap:118 ulpfec/90000\r\n";

	auto res_no_red_rtx = Negotiate(stream_with_fec, offer_fec_no_red_rtx);
	ASSERT_TRUE(res_no_red_rtx.IsSucceeded()) << res_no_red_rtx.error_message.CStr();

	auto ans_no_red_rtx	 = res_no_red_rtx.answer_sdp->GetMediaList()[1];
	auto peer_no_red_rtx = res_no_red_rtx.peer_sdp->GetMediaList()[0];
	ASSERT_NE(ans_no_red_rtx->GetPayload(116), nullptr);
	ASSERT_NE(ans_no_red_rtx->GetPayload(118), nullptr);
	EXPECT_EQ(ans_no_red_rtx->GetPayload(117), nullptr);
	ASSERT_NE(peer_no_red_rtx->GetPayload(120), nullptr);
	ASSERT_NE(peer_no_red_rtx->GetPayload(122), nullptr);
	EXPECT_EQ(peer_no_red_rtx->GetPayload(121), nullptr);
	EXPECT_FALSE(res_no_red_rtx.rewrite_rule->GetLocalRedRtxPayloadType().has_value());

	// Case 3: Client offers neither RED nor ULPFEC (or only RED without ULPFEC) -> raw RTP fallback.
	auto res_raw = Negotiate(stream_with_fec, ChromeOffer());
	ASSERT_TRUE(res_raw.IsSucceeded()) << res_raw.error_message.CStr();
	EXPECT_EQ(res_raw.peer_sdp->GetMediaList()[0]->GetPayload(120), nullptr);
	EXPECT_EQ(res_raw.peer_sdp->GetMediaList()[0]->GetPayload(122), nullptr);
	EXPECT_FALSE(res_raw.rewrite_rule->GetLocalRedPayloadType().has_value());

	ov::String offer_red_only = ChromeOffer().Replace(
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40\r\n",
		"m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40 116\r\n");
	offer_red_only += "a=rtpmap:116 red/90000\r\n";
	auto res_red_only = Negotiate(stream_with_fec, offer_red_only);
	ASSERT_TRUE(res_red_only.IsSucceeded()) << res_red_only.error_message.CStr();
	EXPECT_EQ(res_red_only.peer_sdp->GetMediaList()[0]->GetPayload(120), nullptr);
	EXPECT_FALSE(res_red_only.rewrite_rule->GetLocalRedPayloadType().has_value());

	// Case 4: RED-specific rtcp-fb attributes (transport-cc, nack, goog-remb) are copied to answer & peer RED payloads.
	ov::String offer_red_fb = ChromeOffer()
								  .Replace("m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40\r\n",
										   "m=video 9 UDP/TLS/RTP/SAVPF 96 97 102 103 106 107 39 40 116 117 118\r\n")
								  .Replace("a=rtcp-fb:106 transport-cc\r\n", "")
								  .Replace("a=rtcp-fb:106 nack\r\n", "");
	offer_red_fb +=
		"a=rtpmap:116 red/90000\r\n"
		"a=rtcp-fb:116 transport-cc\r\n"
		"a=rtcp-fb:116 nack\r\n"
		"a=rtcp-fb:116 goog-remb\r\n"
		"a=rtpmap:117 rtx/90000\r\n"
		"a=fmtp:117 apt=116\r\n"
		"a=rtpmap:118 ulpfec/90000\r\n";

	auto res_red_fb = Negotiate(stream_with_fec, offer_red_fb);
	ASSERT_TRUE(res_red_fb.IsSucceeded()) << res_red_fb.error_message.CStr();

	auto ans_red_fb_vid	 = res_red_fb.answer_sdp->GetMediaList()[1];
	auto peer_red_fb_vid = res_red_fb.peer_sdp->GetMediaList()[0];
	ASSERT_NE(ans_red_fb_vid->GetPayload(116), nullptr);
	EXPECT_TRUE(ans_red_fb_vid->GetPayload(116)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_TRUE(ans_red_fb_vid->GetPayload(116)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack));
	EXPECT_TRUE(ans_red_fb_vid->GetPayload(116)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb));
	EXPECT_FALSE(ans_red_fb_vid->GetPayload(106)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_FALSE(ans_red_fb_vid->GetPayload(106)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack));
	EXPECT_FALSE(ans_red_fb_vid->GetExtmapItem(3).IsEmpty());

	ASSERT_NE(peer_red_fb_vid->GetPayload(120), nullptr);
	EXPECT_TRUE(peer_red_fb_vid->GetPayload(120)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::TransportCc));
	EXPECT_TRUE(peer_red_fb_vid->GetPayload(120)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack));
	EXPECT_TRUE(peer_red_fb_vid->GetPayload(120)->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb));
	EXPECT_FALSE(peer_red_fb_vid->GetExtmapItem(3).IsEmpty());

	// Case 5: RTX payloads with mismatched clock rate (e.g. rtx/48000 for H264/90000 or red/90000) are rejected.
	ov::String offer_bad_rtx_rate = offer_with_fec_rtx
										.Replace("a=rtpmap:107 rtx/90000\r\n", "a=rtpmap:107 rtx/48000\r\n")
										.Replace("a=rtpmap:117 rtx/90000\r\n", "a=rtpmap:117 rtx/48000\r\n");
	auto res_bad_rate = Negotiate(stream_with_fec, offer_bad_rtx_rate);
	ASSERT_TRUE(res_bad_rate.IsSucceeded()) << res_bad_rate.error_message.CStr();

	auto ans_bad_rate  = res_bad_rate.answer_sdp->GetMediaList()[1];
	auto peer_bad_rate = res_bad_rate.peer_sdp->GetMediaList()[0];
	EXPECT_EQ(ans_bad_rate->GetPayload(107), nullptr);
	EXPECT_EQ(ans_bad_rate->GetPayload(117), nullptr);
	EXPECT_FALSE(ans_bad_rate->GetRtxSsrc().has_value());
	EXPECT_EQ(peer_bad_rate->GetPayload(99), nullptr);
	EXPECT_EQ(peer_bad_rate->GetPayload(121), nullptr);
	EXPECT_NE(ans_bad_rate->GetPayload(116), nullptr);
	EXPECT_NE(ans_bad_rate->GetPayload(118), nullptr);
	EXPECT_FALSE(res_bad_rate.rewrite_rule->GetLocalRedRtxPayloadType().has_value());
}

TEST(RtcRtpRewriteRule, RewritesPrimaryRedAndRtxOfRedInnerBlockPayloadTypes)
{
	RtcRtpRewriteRule rule;
	rule.SetPayloadType(98, 106);   // H264
	rule.SetPayloadType(120, 116);  // RED
	rule.SetPayloadType(121, 117);  // RED-RTX
	rule.SetPayloadType(122, 118);  // ULPFEC
	rule.SetRedPayloadTypes(120, 121, 122, 98);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID, 5);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, 3);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, 2);

	RtpHeaderExtensions exts;
	auto playout = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
	playout->SetDelayMilliseconds(50, 200);
	exts.AddExtention(playout);
	auto twcc = std::make_shared<RtpHeaderExtensionTransportCc>();
	twcc->SetSequenceNumber(42);
	exts.AddExtention(twcc);
	auto ast = std::make_shared<RtpHeaderExtensionAbsSendTime>();
	ast->SetAbsSendTime(0x123456);
	exts.AddExtention(ast);

	// 1. Primary RED media packet
	RtpPacket base_media;
	base_media.SetPayloadType(98);
	base_media.SetSequenceNumber(500);
	base_media.SetTimestamp(90000);
	base_media.SetSsrc(1111);
	base_media.SetMarker(true);
	base_media.SetExtensions(exts);
	const uint8_t h264_bytes[] = {0x65, 0x88, 0x84, 0x21};
	base_media.SetPayload(h264_bytes, sizeof(h264_bytes));

	RedRtpPacket red_media(120, base_media);
	red_media.PackageAsRtp();

	// Clone before rewriting so we can also wrap in RTX
	RtxRtpPacket rtx_of_red_media(2222, 121, red_media);
	rtx_of_red_media.SetOriginalSequenceNumber(777);

	rule.Apply(red_media, true);
	EXPECT_EQ(red_media.PayloadType(), 116);
	EXPECT_EQ(red_media.Payload()[0], 106);  // inner RED block PT 98 -> 106
	EXPECT_EQ(memcmp(red_media.Payload() + 1, h264_bytes, sizeof(h264_bytes)), 0);

	// 2. RTX-of-RED media packet
	rule.Apply(rtx_of_red_media, true);
	EXPECT_EQ(rtx_of_red_media.PayloadType(), 117);
	const uint8_t *osn_ptr = rtx_of_red_media.Payload() - RTX_HEADER_SIZE;
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(osn_ptr), 777u);
	EXPECT_EQ(rtx_of_red_media.Payload()[0], 106);  // inner RED block PT 98 -> 106
	EXPECT_EQ(memcmp(rtx_of_red_media.Payload() + 1, h264_bytes, sizeof(h264_bytes)), 0);

	// Verify header extension IDs were rewritten on the wire
	RtpPacket parsed_rtx(rtx_of_red_media.GetData());
	ASSERT_TRUE(parsed_rtx.IsAvailable());
	EXPECT_TRUE(parsed_rtx.GetExtension(5).has_value());
	EXPECT_TRUE(parsed_rtx.GetExtension(3).has_value());
	EXPECT_TRUE(parsed_rtx.GetExtension(2).has_value());
	EXPECT_FALSE(parsed_rtx.GetExtension(4).has_value());

	// 3. Empty-payload RTX-of-RED padding replay (must rewrite outer PT cleanly without touching empty payload)
	RtxRtpPacket padding_rtx(2222, 121, red_media);
	padding_rtx.SetPayloadSize(0);
	padding_rtx.SetOriginalSequenceNumber(778);
	rule.Apply(padding_rtx, true);
	EXPECT_EQ(padding_rtx.PayloadType(), 117);
	EXPECT_EQ(padding_rtx.PayloadSize(), 0u);
	EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(padding_rtx.Payload() - RTX_HEADER_SIZE), 778u);
}

TEST(RtcRtpRewriteRule, RewrittenRedAndUlpfecRecoverLostMediaPacketBitForBit)
{
	// Verify both odd (N=3) and even (N=2) protected packet counts recover bit-exact rewritten packets
	// even when video PT, RED PT, ULPFEC PT, and extension IDs differ (including an unnegotiated extension).
	for (const size_t media_count : {2u, 3u})
	{
		RtcRtpRewriteRule rule;
		rule.SetPayloadType(98, 106);   // H264: 98 -> 106
		rule.SetPayloadType(120, 116);  // RED: 120 -> 116
		rule.SetPayloadType(121, 117);  // RED-RTX: 121 -> 117
		rule.SetPayloadType(122, 118);  // ULPFEC: 122 -> 118
		rule.SetRedPayloadTypes(120, 121, 122, 98);
		// Remap TWCC (3 -> 7) and AST (4 -> 2); leave PlayoutDelay (2) unnegotiated so it is stripped to padding!
		rule.SetExtensionId(true, RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, 7);
		rule.SetExtensionId(true, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, 2);

		RtpHeaderExtensions exts;
		auto playout = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
		playout->SetDelayMilliseconds(60, 240);
		exts.AddExtention(playout);
		auto twcc = std::make_shared<RtpHeaderExtensionTransportCc>();
		twcc->SetSequenceNumber(0);
		exts.AddExtention(twcc);
		auto ast = std::make_shared<RtpHeaderExtensionAbsSendTime>();
		ast->SetAbsSendTime(0);
		exts.AddExtention(ast);

		UlpfecGenerator generator;
		std::vector<std::shared_ptr<RtpPacket>> rewritten_decapsulated_media;
		std::shared_ptr<RtpPacket> header_template;

		for (size_t i = 0; i < media_count; i++)
		{
			auto pkt = std::make_shared<RtpPacket>();
			pkt->SetPayloadType(98);
			pkt->SetSequenceNumber(static_cast<uint16_t>(100 + i));
			pkt->SetTimestamp(90000);
			pkt->SetSsrc(1111);
			pkt->SetMarker(i + 1 == media_count);
			pkt->SetFirstPacketOfFrame(i == 0);
			pkt->SetLastPacketOfFrame(i + 1 == media_count);
			pkt->SetExtensions(exts);

			std::vector<uint8_t> payload(32 + i * 7, static_cast<uint8_t>(0x30 + i));
			pkt->SetPayload(payload.data(), payload.size());

			if (header_template == nullptr)
			{
				header_template = std::make_shared<RtpPacket>(*pkt);
				header_template->SetMarker(false);
				header_template->SetPayloadSize(0);
			}

			// Feed pre-rewrite media copy (with zeroed TWCC/AST) into ULPFEC generator, as RtpPacketizer does.
			generator.AddMediaPacket(pkt, static_cast<uint16_t>(100 + i));

			// Wrap in RED and apply WHEP rewrite rule, then simulate receiver RED decapsulation.
			auto red = std::make_shared<RedRtpPacket>(120, *pkt);
			red->PackageAsRtp();
			rule.Apply(*red, true);
			ASSERT_EQ(red->PayloadType(), 116);
			ASSERT_EQ(red->Payload()[0], 106);

			// Decapsulate RED on the receiver: header + payload after 1-byte RED header, PT = inner block PT (106).
			auto decap = std::make_shared<RtpPacket>(*red);
			decap->SetPayloadType(red->Payload()[0]);
			const std::vector<uint8_t> media_body(red->Payload() + 1, red->Payload() + red->PayloadSize());
			decap->SetPayload(media_body.data(), media_body.size());
			rewritten_decapsulated_media.push_back(decap);
		}

		ASSERT_TRUE(generator.IsAvailableFecPackets());
		auto fec_red = std::make_shared<RedRtpPacket>(120, 122, *header_template);
		fec_red->SetUlpfec(true, 98);
		ASSERT_TRUE(generator.NextPacket(fec_red.get()));
		fec_red->PackageAsRtp();

		// Also test RTX-of-RED carrying the exact same ULPFEC parity packet
		auto rtx_fec = std::make_shared<RtxRtpPacket>(2222, 121, *fec_red);
		rtx_fec->SetOriginalSequenceNumber(static_cast<uint16_t>(100 + media_count));

		rule.Apply(*fec_red, true);
		ASSERT_EQ(fec_red->PayloadType(), 116);
		ASSERT_EQ(fec_red->Payload()[0], 118);

		rule.Apply(*rtx_fec, true);
		ASSERT_EQ(rtx_fec->PayloadType(), 117);
		ASSERT_EQ(rtx_fec->Payload()[0], 118);
		ASSERT_EQ(rtx_fec->PayloadSize(), fec_red->PayloadSize());
		EXPECT_EQ(memcmp(rtx_fec->Payload(), fec_red->Payload(), fec_red->PayloadSize()), 0);

		// Simulate receiver dropping packet 0 and recovering it via RFC 5109 XOR from fec_red + packets 1..N-1.
		const uint8_t *fec		= fec_red->Payload() + 1;
		const size_t fec_hdr_sz = 12 + ((fec[0] & 0x40) ? 6 : 2);
		const size_t prot_len	= ByteReader<uint16_t>::ReadBigEndian(&fec[10]);

		uint8_t rec_b0		= fec[0] & 0x3F;  // P, X, CC
		uint8_t rec_b1		= fec[1];         // M, PT
		uint16_t rec_len	= ByteReader<uint16_t>::ReadBigEndian(&fec[8]);
		std::vector<uint8_t> rec_body(fec + fec_hdr_sz, fec + fec_hdr_sz + prot_len);

		for (size_t i = 1; i < media_count; i++)
		{
			const auto &m	  = rewritten_decapsulated_media[i];
			const uint8_t *mb = m->Buffer();
			const size_t mlen = m->GetDataLength() - 12;
			rec_b0 ^= (mb[0] & 0x3F);
			rec_b1 ^= mb[1];
			rec_len ^= static_cast<uint16_t>(mlen);
			for (size_t j = 0; j < mlen; j++)
			{
				rec_body[j] ^= mb[12 + j];
			}
		}

		const auto &lost	 = rewritten_decapsulated_media[0];
		const uint8_t *lostb = lost->Buffer();
		const size_t lostlen = lost->GetDataLength() - 12;

		EXPECT_EQ(rec_b0, lostb[0] & 0x3F) << "media_count=" << media_count;
		EXPECT_EQ(rec_b1, lostb[1]) << "media_count=" << media_count;
		EXPECT_EQ(rec_len, lostlen) << "media_count=" << media_count;
		ASSERT_GE(rec_body.size(), lostlen);
		EXPECT_EQ(memcmp(rec_body.data(), lostb + 12, lostlen), 0) << "media_count=" << media_count;
	}
}

TEST(RtcRtpRewriteRule, Sparse48BitUlpfecMaskOddEvenAndTruncatedMaskSafety)
{
	RtcRtpRewriteRule rule;
	rule.SetPayloadType(98, 106);   // H264: 98 -> 106
	rule.SetPayloadType(120, 116);  // RED: 120 -> 116
	rule.SetPayloadType(122, 118);  // ULPFEC: 122 -> 118
	rule.SetRedPayloadTypes(120, std::nullopt, 122, 98);
	// Remap TWCC (3 -> 7) and AST (4 -> 2); leave PlayoutDelay (2) unnegotiated.
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, 7);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, 2);

	RtpHeaderExtensions exts;
	auto playout = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
	playout->SetDelayMilliseconds(60, 240);
	exts.AddExtention(playout);
	auto twcc = std::make_shared<RtpHeaderExtensionTransportCc>();
	twcc->SetSequenceNumber(0);
	exts.AddExtention(twcc);
	auto ast = std::make_shared<RtpHeaderExtensionAbsSendTime>();
	ast->SetAbsSendTime(0);
	exts.AddExtention(ast);

	// 1. Sparse 48-bit mask (L=1): test both odd (3 bits: offsets 0, 17, 47) and even (4 bits: offsets 0, 17, 31, 47).
	const std::vector<std::vector<uint16_t>> sparse_offset_sets = {
		{0, 17, 47},
		{0, 17, 31, 47},
	};

	for (const auto &offsets : sparse_offset_sets)
	{
		std::vector<std::shared_ptr<RtpPacket>> pre_rewrite_media;
		std::vector<std::shared_ptr<RtpPacket>> post_rewrite_decap;

		size_t max_body_len = 0;
		for (size_t idx = 0; idx < offsets.size(); idx++)
		{
			auto pkt = std::make_shared<RtpPacket>();
			pkt->SetPayloadType(98);
			pkt->SetSequenceNumber(static_cast<uint16_t>(1000 + offsets[idx]));
			pkt->SetTimestamp(90000);
			pkt->SetSsrc(1111);
			pkt->SetMarker(idx + 1 == offsets.size());
			pkt->SetExtensions(exts);

			std::vector<uint8_t> payload(28 + idx * 5, static_cast<uint8_t>(0x41 + idx));
			pkt->SetPayload(payload.data(), payload.size());
			max_body_len = std::max(max_body_len, pkt->GetDataLength() - 12);
			pre_rewrite_media.push_back(pkt);

			auto red = std::make_shared<RedRtpPacket>(120, *pkt);
			red->PackageAsRtp();
			rule.Apply(*red, true);
			auto decap = std::make_shared<RtpPacket>(*red);
			decap->SetPayloadType(red->Payload()[0]);
			std::vector<uint8_t> media_body(red->Payload() + 1, red->Payload() + red->PayloadSize());
			decap->SetPayload(media_body.data(), media_body.size());
			post_rewrite_decap.push_back(decap);
		}

		// Synthesize an RFC 5109 long-mask (L=1, 48-bit) ULPFEC packet over pre_rewrite_media.
		constexpr size_t kLongFecHeaderSize = 18;  // 10 FEC header + 2 level-0 length + 6 mask bytes
		std::vector<uint8_t> fec_buf(kLongFecHeaderSize + max_body_len, 0);
		fec_buf[0] = 0x40;  // L=1 (48-bit mask)
		ByteWriter<uint16_t>::WriteBigEndian(&fec_buf[2], 1000);
		ByteWriter<uint16_t>::WriteBigEndian(&fec_buf[10], static_cast<uint16_t>(max_body_len));

		uint16_t len_recovery = 0;
		for (size_t idx = 0; idx < offsets.size(); idx++)
		{
			const uint16_t bit = offsets[idx];
			fec_buf[12 + (bit / 8)] |= static_cast<uint8_t>(0x80u >> (bit % 8));

			const uint8_t *mb = pre_rewrite_media[idx]->Buffer();
			const size_t mlen = pre_rewrite_media[idx]->GetDataLength() - 12;
			fec_buf[0] ^= (mb[0] & 0x3F);
			fec_buf[1] ^= mb[1];
			len_recovery ^= static_cast<uint16_t>(mlen);
			for (size_t j = 0; j < mlen; j++)
			{
				fec_buf[kLongFecHeaderSize + j] ^= mb[12 + j];
			}
		}
		ByteWriter<uint16_t>::WriteBigEndian(&fec_buf[8], len_recovery);

		auto header_template = std::make_shared<RtpPacket>(*pre_rewrite_media[0]);
		header_template->SetMarker(false);
		header_template->SetPayloadSize(0);
		auto fec_red = std::make_shared<RedRtpPacket>(120, 122, *header_template);
		fec_red->SetUlpfec(true, 98);
		fec_red->SetPayload(fec_buf.data(), fec_buf.size());
		fec_red->PackageAsRtp();

		rule.Apply(*fec_red, true);
		ASSERT_EQ(fec_red->PayloadType(), 116);
		ASSERT_EQ(fec_red->Payload()[0], 118);

		// Recover dropped packet 0 using rewritten FEC + rewritten packets 1..N-1.
		const uint8_t *fec = fec_red->Payload() + 1;
		uint8_t rec_b0	   = fec[0] & 0x3F;
		uint8_t rec_b1	   = fec[1];
		uint16_t rec_len   = ByteReader<uint16_t>::ReadBigEndian(&fec[8]);
		std::vector<uint8_t> rec_body(fec + kLongFecHeaderSize, fec + kLongFecHeaderSize + max_body_len);

		for (size_t i = 1; i < offsets.size(); i++)
		{
			const uint8_t *mb = post_rewrite_decap[i]->Buffer();
			const size_t mlen = post_rewrite_decap[i]->GetDataLength() - 12;
			rec_b0 ^= (mb[0] & 0x3F);
			rec_b1 ^= mb[1];
			rec_len ^= static_cast<uint16_t>(mlen);
			for (size_t j = 0; j < mlen; j++)
			{
				rec_body[j] ^= mb[12 + j];
			}
		}

		const uint8_t *lostb = post_rewrite_decap[0]->Buffer();
		const size_t lostlen = post_rewrite_decap[0]->GetDataLength() - 12;
		EXPECT_EQ(rec_b0, lostb[0] & 0x3F) << "count=" << offsets.size();
		EXPECT_EQ(rec_b1, lostb[1]) << "count=" << offsets.size();
		EXPECT_EQ(rec_len, lostlen) << "count=" << offsets.size();
		EXPECT_EQ(memcmp(rec_body.data(), lostb + 12, lostlen), 0) << "count=" << offsets.size();
	}

	// 2. Truncated-mask packet (L=1 requires 18 bytes, but only 15 bytes are present):
	//    must safely skip parity rewriting without touching FEC bytes or reading out of bounds.
	{
		auto base = std::make_shared<RtpPacket>();
		base->SetPayloadType(98);
		base->SetSequenceNumber(2000);
		base->SetTimestamp(90000);
		base->SetSsrc(1111);
		base->SetExtensions(exts);
		base->SetPayloadSize(0);

		auto trunc_fec = std::make_shared<RedRtpPacket>(120, 122, *base);
		trunc_fec->SetUlpfec(true, 98);
		std::vector<uint8_t> short_fec(15, 0xA5);
		short_fec[0] = 0x40;  // L=1 (needs 18 bytes)
		short_fec[1] = 98;    // PT recovery
		short_fec[12] = 0x80; // odd bit if mistakenly read
		trunc_fec->SetPayload(short_fec.data(), short_fec.size());
		trunc_fec->PackageAsRtp();

		rule.Apply(*trunc_fec, true);
		ASSERT_EQ(trunc_fec->PayloadType(), 116);
		ASSERT_EQ(trunc_fec->Payload()[0], 118);
		EXPECT_EQ(memcmp(trunc_fec->Payload() + 1, short_fec.data(), short_fec.size()), 0);
	}
}

TEST(RtcRtpRewriteRule, ValidatesRedBlockSpansAndBoundsLevel0ProtectionLength)
{
	RtcRtpRewriteRule rule;
	rule.SetPayloadType(98, 106);
	rule.SetPayloadType(120, 116);
	rule.SetPayloadType(122, 118);
	rule.SetRedPayloadTypes(120, std::nullopt, 122, 98);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, 7);
	rule.SetExtensionId(true, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, 2);

	const std::map<uint8_t, uint8_t> pt_map = {{98, 106}, {122, 118}};

	// 1. Malformed RED packet whose declared redundant block length (20) exceeds payload size:
	//    must return std::nullopt without mutating any header bytes.
	{
		uint8_t bad_red[] = {
			static_cast<uint8_t>(0x80 | 98), 0x00, 0x00, 20,  // redundant block PT 98, len 20
			122,                                               // primary block PT 122
			0x11, 0x22, 0x33, 0x44                             // only 4 bytes of data
		};
		uint8_t snapshot[sizeof(bad_red)];
		memcpy(snapshot, bad_red, sizeof(bad_red));

		auto res = RtcRtpRewriteRule::RewriteRedBlockPayloadTypes(bad_red, sizeof(bad_red), pt_map);
		EXPECT_FALSE(res.has_value());
		EXPECT_EQ(memcmp(bad_red, snapshot, sizeof(bad_red)), 0);
	}

	// 2. Valid multi-block RED packet (redundant block len 6 + primary ULPFEC block) AND
	//    ULPFEC level-0 protection length shorter than the RTP extension span:
	//    must offset past the redundant block AND stop XOR writes at declared level0_prot_len.
	{
		RtpHeaderExtensions exts;
		auto playout = std::make_shared<RtpHeaderExtensionPlayoutDelay>();
		playout->SetDelayMilliseconds(60, 240);
		exts.AddExtention(playout);
		auto twcc = std::make_shared<RtpHeaderExtensionTransportCc>();
		twcc->SetSequenceNumber(0);
		exts.AddExtention(twcc);
		auto ast = std::make_shared<RtpHeaderExtensionAbsSendTime>();
		ast->SetAbsSendTime(0);
		exts.AddExtention(ast);

		RtpPacket pkt;
		pkt.SetPayloadType(120);
		pkt.SetSequenceNumber(300);
		pkt.SetTimestamp(90000);
		pkt.SetSsrc(1111);
		pkt.SetExtensions(exts);
		pkt.SetUlpfec(true, 98);

		// Build RED payload: [4-byte redundant hdr (PT=98, len=6)][1-byte primary hdr (PT=122)]
		//                    [6 bytes redundant data][14-byte short-mask FEC hdr + 16 bytes payload]
		// Level-0 protection length is declared as 6 bytes; trailing 10 bytes (0xEE sentinel)
		// represent level-1 data and MUST NOT be XORed even though the RTP extension block is 16 bytes.
		std::vector<uint8_t> red_payload;
		red_payload.push_back(static_cast<uint8_t>(0x80 | 98));
		red_payload.push_back(0x00);
		red_payload.push_back(0x00);
		red_payload.push_back(6);
		red_payload.push_back(122);
		const std::vector<uint8_t> redundant_data = {0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5};
		red_payload.insert(red_payload.end(), redundant_data.begin(), redundant_data.end());

		constexpr size_t kShortFecHdr = 14;
		constexpr uint16_t kDeclaredProtLen = 6;
		std::vector<uint8_t> fec(kShortFecHdr + 16, 0xEE);
		fec[0] = 0x10;  // L=0, X=1
		fec[1] = 98;    // PT recovery
		ByteWriter<uint16_t>::WriteBigEndian(&fec[10], kDeclaredProtLen);
		fec[12] = 0x80; // 1 protected packet (odd)
		fec[13] = 0x00;
		for (size_t i = 0; i < kDeclaredProtLen; i++)
		{
			fec[kShortFecHdr + i] = 0x00;
		}
		red_payload.insert(red_payload.end(), fec.begin(), fec.end());

		pkt.SetPayload(red_payload.data(), red_payload.size());
		rule.Apply(pkt, true);

		ASSERT_EQ(pkt.PayloadType(), 116);
		const uint8_t *out = pkt.Payload();
		EXPECT_EQ(out[0], static_cast<uint8_t>(0x80 | 106));  // redundant PT 98 -> 106
		EXPECT_EQ(out[4], 118);                                // primary PT 122 -> 118
		// Redundant data block (bytes 5..10) untouched
		EXPECT_EQ(memcmp(out + 5, redundant_data.data(), redundant_data.size()), 0);
		// Primary ULPFEC block starts at offset 5 + 6 = 11
		const uint8_t *out_fec = out + 11;
		EXPECT_EQ(out_fec[1], 106);  // PT recovery updated: 98 ^ (98 ^ 106) = 106
		// Bytes inside level-0 protection length [0..5] had the unnegotiated playout-delay byte XORed
		EXPECT_NE(out_fec[kShortFecHdr + 4], 0x00);
		// Sentinel bytes beyond declared level0_prot_len (6..15) MUST remain completely untouched (0xEE)!
		for (size_t i = kDeclaredProtLen; i < 16; i++)
		{
			EXPECT_EQ(out_fec[kShortFecHdr + i], 0xEE) << "offset past level0_prot_len=" << i;
		}
	}
}
