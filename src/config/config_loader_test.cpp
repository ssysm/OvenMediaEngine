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
