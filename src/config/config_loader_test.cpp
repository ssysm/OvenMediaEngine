//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  tests/config/test_config_loader.cpp
//  Covers: cfg::ConfigManager, cfg::Server loading fundamentals
//
//  NOTE: These are skeleton tests. Expand with actual config XML snippets
//        once the test fixture infrastructure is established.
//
//==============================================================================
#include <gtest/gtest.h>

#include "config_manager.h"
#include "items/items.h"

namespace
{
	cfg::vhost::app::pub::WebrtcPublisher ParseWebRtcPublisherXml(const char *xml)
	{
		auto doc = std::make_shared<pugi::xml_document>();
		auto res = doc->load_string(xml);
		EXPECT_TRUE(res) << res.description();

		cfg::DataSource ds("", "Server.xml", doc, doc->child("WebRTC"));
		cfg::vhost::app::pub::WebrtcPublisher pub;
		pub.FromDataSource("WebRTC", cfg::ItemName("WebRTC"), ds);
		return pub;
	}
}  // namespace

TEST(WebRtcPublisherConfigTest, JitterBufferDelayAboveDefaultMaxParsesCleanly)
{
	auto pub = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<JitterBuffer>true</JitterBuffer>
			<JitterBufferDelay>
				<Min>1000</Min>
				<Max>2000</Max>
			</JitterBufferDelay>
		</WebRTC>
	)XML");

	EXPECT_TRUE(pub.IsJitterBufferEnabled());
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMin(), 1000);
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMax(), 2000);
}

TEST(WebRtcPublisherConfigTest, JitterBufferDelayZeroMinWithPositiveMaxParsesCleanly)
{
	auto pub = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<JitterBuffer>true</JitterBuffer>
			<JitterBufferDelay>
				<Min>0</Min>
				<Max>500</Max>
			</JitterBufferDelay>
		</WebRTC>
	)XML");

	EXPECT_TRUE(pub.IsJitterBufferEnabled());
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMin(), 0);
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMax(), 500);
}

TEST(WebRtcPublisherConfigTest, JitterBufferDelayRejectsInvalidRanges)
{
	// Min > Max explicitly
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<JitterBufferDelay>
					<Min>600</Min>
					<Max>300</Max>
				</JitterBufferDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Min > default Max (500) when Max is omitted
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<JitterBufferDelay>
					<Min>1000</Min>
				</JitterBufferDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Negative Min
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<JitterBufferDelay>
					<Min>-1</Min>
					<Max>100</Max>
				</JitterBufferDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Max above 5000ms ceiling
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<JitterBufferDelay>
					<Min>20</Min>
					<Max>5001</Max>
				</JitterBufferDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);
}

TEST(WebRtcPublisherConfigTest, ResilienceOptionsDefaultToDisabled)
{
	auto pub = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<Timeout>30000</Timeout>
		</WebRTC>
	)XML");

	bool playout_parsed = true;
	auto playout		= pub.GetPlayoutDelay(&playout_parsed);
	EXPECT_FALSE(playout_parsed);
	EXPECT_FALSE(playout.IsAdaptive());
	EXPECT_FALSE(pub.IsSendPacingEnabled());
	EXPECT_FALSE(pub.IsVideoSheddingEnabled());
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMin(), 20);
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMax(), 500);
}

TEST(WebRtcPublisherConfigTest, ResilienceOptionsAndCrossDomainsParseCleanly)
{
	auto pub = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<Timeout>30000</Timeout>
			<Rtx>true</Rtx>
			<Ulpfec>true</Ulpfec>
			<JitterBuffer>true</JitterBuffer>
			<JitterBufferDelay>
				<Min>80</Min>
				<Max>500</Max>
			</JitterBufferDelay>
			<PlayoutDelay>
				<Min>50</Min>
				<Max>200</Max>
				<Adaptive>true</Adaptive>
			</PlayoutDelay>
			<SendPacing>true</SendPacing>
			<VideoShedding>true</VideoShedding>
			<CrossDomains>
				<Url>https://player.example.com</Url>
			</CrossDomains>
		</WebRTC>
	)XML");

	bool playout_parsed = false;
	auto playout		= pub.GetPlayoutDelay(&playout_parsed);
	EXPECT_TRUE(playout_parsed);
	EXPECT_EQ(playout.GetMin(), 50);
	EXPECT_EQ(playout.GetMax(), 200);
	EXPECT_TRUE(playout.IsAdaptive());
	EXPECT_TRUE(pub.IsSendPacingEnabled());
	EXPECT_TRUE(pub.IsVideoSheddingEnabled());
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMin(), 80);
	EXPECT_EQ(pub.GetJitterBufferDelay().GetMax(), 500);

	bool cors_parsed = false;
	auto cors		 = pub.GetCrossDomains(&cors_parsed);
	EXPECT_TRUE(cors_parsed);
	EXPECT_FALSE(cors.GetUrls().empty());
}

TEST(WebRtcPublisherConfigTest, PlayoutDelayAdaptiveDefaultsToFalseWhenOmitted)
{
	auto pub = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<PlayoutDelay>
				<Min>50</Min>
				<Max>200</Max>
			</PlayoutDelay>
		</WebRTC>
	)XML");

	bool playout_parsed = false;
	auto playout		= pub.GetPlayoutDelay(&playout_parsed);
	EXPECT_TRUE(playout_parsed);
	EXPECT_EQ(playout.GetMin(), 50);
	EXPECT_EQ(playout.GetMax(), 200);
	EXPECT_FALSE(playout.IsAdaptive());
}

TEST(WebRtcPublisherConfigTest, PlayoutDelayRejectsInvalidRanges)
{
	// Negative Min
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<PlayoutDelay>
					<Min>-1</Min>
					<Max>100</Max>
				</PlayoutDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Min > Max
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<PlayoutDelay>
					<Min>500</Min>
					<Max>50</Max>
				</PlayoutDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Max above 40950 ms wire ceiling
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<PlayoutDelay>
					<Min>50</Min>
					<Max>50000</Max>
				</PlayoutDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);

	// Min above 40950 ms wire ceiling
	EXPECT_THROW(
		ParseWebRtcPublisherXml(R"XML(
			<WebRTC>
				<PlayoutDelay>
					<Min>50000</Min>
					<Max>50000</Max>
				</PlayoutDelay>
			</WebRTC>
		)XML"),
		cfg::ConfigError);
}

TEST(WebRtcPublisherConfigTest, PlayoutDelayAcceptsBoundariesAndNonMultiplesOf10Ms)
{
	auto boundary = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<PlayoutDelay>
				<Min>0</Min>
				<Max>40950</Max>
			</PlayoutDelay>
		</WebRTC>
	)XML");
	bool parsed = false;
	auto pd		= boundary.GetPlayoutDelay(&parsed);
	EXPECT_TRUE(parsed);
	EXPECT_EQ(pd.GetMin(), 0);
	EXPECT_EQ(pd.GetMax(), 40950);

	auto non_multiple = ParseWebRtcPublisherXml(R"XML(
		<WebRTC>
			<PlayoutDelay>
				<Min>55</Min>
				<Max>205</Max>
				<Adaptive>true</Adaptive>
			</PlayoutDelay>
		</WebRTC>
	)XML");
	parsed = false;
	auto pd2 = non_multiple.GetPlayoutDelay(&parsed);
	EXPECT_TRUE(parsed);
	EXPECT_EQ(pd2.GetMin(), 55);
	EXPECT_EQ(pd2.GetMax(), 205);
	EXPECT_TRUE(pd2.IsAdaptive());
}
