//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: RtpRtcp receive path under concurrent same-track delivery, receiver reports
//
//==============================================================================
#include <gtest/gtest.h>

#include <atomic>
#include <iostream>
#include <thread>
#include <vector>

#include "base/info/media_track.h"
#include "base/ovlibrary/log.h"
#include "rtcp_info/receiver_report.h"
#include "rtcp_info/sender_report.h"
#include "rtp_header_extension/rtp_header_extension_transport_cc.h"
#include "rtp_header_extension/rtp_header_extensions.h"
#include "rtp_packet.h"
#include "rtp_rtcp.h"
#include "rtx_rtp_packet.h"

namespace
{
constexpr uint32_t kVideoTrack = 1;
constexpr uint32_t kAudioTrack = 2;
constexpr uint32_t kMediaSsrc = 0x11111111;
constexpr uint32_t kRtxSsrc = 0x22222222;
constexpr uint32_t kAudioSsrc = 0x33333333;
constexpr uint8_t kMediaPt = 96;
constexpr uint8_t kRtxPt = 97;
constexpr uint8_t kAudioPt = 111;
constexpr uint8_t kTwccExtId = 5;

class CountingObserver : public RtpRtcpInterface
{
public:
	void OnRtpFrameReceived(const std::vector<std::shared_ptr<RtpPacket>> &) override
	{
		_frames.fetch_add(1, std::memory_order_relaxed);
	}
	void OnRtcpReceived(const std::shared_ptr<RtcpInfo> &) override
	{
		_rtcp.fetch_add(1, std::memory_order_relaxed);
	}

	std::atomic<int> _frames{0};
	std::atomic<int> _rtcp{0};
};

std::shared_ptr<MediaTrack> MakeTrack(uint32_t id, cmn::MediaType type, cmn::MediaCodecId codec,
									  int32_t clock_rate, cmn::BitstreamFormat bitstream)
{
	auto track = std::make_shared<MediaTrack>();
	track->SetId(id);
	track->SetMediaType(type);
	track->SetCodecId(codec);
	track->SetTimeBase(1, clock_rate);
	track->SetOriginBitstream(bitstream);
	return track;
}

void AddTwcc(RtpPacket &packet, uint16_t tw_seq)
{
	auto ext = std::make_shared<RtpHeaderExtensionTransportCc>(kTwccExtId);
	ext->SetSequenceNumber(tw_seq);
	RtpHeaderExtensions extensions;
	extensions.AddExtention(ext);
	packet.SetExtensions(extensions);
}

// H264 single-NAL (IDR) media packet. with_twcc adds the transport-wide seq
// extension; empty_payload yields a padding-only (0-length payload) packet.
std::shared_ptr<ov::Data> MakeMediaData(uint16_t seq, uint32_t ts, bool with_twcc, bool empty_payload)
{
	RtpPacket packet;
	packet.SetPayloadType(kMediaPt);
	packet.SetMarker(true);
	packet.SetSequenceNumber(seq);
	packet.SetSsrc(kMediaSsrc);
	packet.SetTimestamp(ts);
	if (with_twcc)
	{
		AddTwcc(packet, seq);
	}
	if (empty_payload == false)
	{
		const uint8_t nal[] = {0x65, 0x88, 0x84, 0x21, 0x00, 0x10, 0x20, 0x30};
		packet.SetPayload(nal, sizeof(nal));
	}
	return packet.GetData();
}

// RTX-wrapped (RFC 4588) retransmission of an original media packet.
std::shared_ptr<ov::Data> MakeRtxData(uint16_t rtx_seq, uint16_t original_seq, uint32_t ts)
{
	RtpPacket original;
	original.SetPayloadType(kMediaPt);
	original.SetMarker(true);
	original.SetSequenceNumber(original_seq);
	original.SetSsrc(kMediaSsrc);
	original.SetTimestamp(ts);
	AddTwcc(original, original_seq);
	const uint8_t nal[] = {0x65, 0x88, 0x84, 0x21, 0x00, 0x10};
	original.SetPayload(nal, sizeof(nal));

	RtxRtpPacket rtx(kRtxSsrc, kRtxPt, original);
	rtx.SetSequenceNumber(rtx_seq);
	return rtx.GetData();
}

// RTX padding-only probe: payload smaller than the OSN header, so Unpack
// returns nullptr (the path that reports the wire seq to transport-cc).
std::shared_ptr<ov::Data> MakeRtxProbeData(uint16_t rtx_seq, uint16_t tw_seq)
{
	RtpPacket packet;
	packet.SetPayloadType(kRtxPt);
	packet.SetSequenceNumber(rtx_seq);
	packet.SetSsrc(kRtxSsrc);
	packet.SetTimestamp(static_cast<uint32_t>(rtx_seq) * 3000);
	AddTwcc(packet, tw_seq);
	return packet.GetData();
}

std::shared_ptr<ov::Data> MakeOpusData(uint16_t seq, uint32_t ts)
{
	RtpPacket packet;
	packet.SetPayloadType(kAudioPt);
	packet.SetMarker(true);
	packet.SetSequenceNumber(seq);
	packet.SetSsrc(kAudioSsrc);
	packet.SetTimestamp(ts);
	const uint8_t opus[] = {0xfc, 0xff, 0xfe, 0x01, 0x02};
	packet.SetPayload(opus, sizeof(opus));
	return packet.GetData();
}
}  // namespace

// The per-packet info/warning logs (NACK / transport-cc reacting to the
// concurrent, out-of-order synthetic load) are expected noise here, not bugs.
// Silence info/warning for these tags so a --gtest_repeat=1000 run stays
// readable, but keep error/critical visible: a real failure (e.g. a corrupted
// map surfacing as a logte) must still print. Crashes, hangs, gtest asserts,
// and TSan race reports are independent of OME logging and unaffected.
class RtpRtcpConcurrentReceive : public ::testing::Test
{
protected:
	void SetUp() override
	{
		for (const char *tag : {"RtpRtcp", "RtpNack", "RTCP", "transport-cc"})
		{
			::ov_log_set_enable(tag, OVLogLevelError, true);
		}
	}
	void TearDown() override
	{
		::ov_log_reset_enable();
	}
};

// Simulates the ICE candidate-pair switch this PR guards against: the same
// session's media briefly arrives on two socket-pool worker threads at once.
// Many threads push a MIX of packet types through the full receive path
// concurrently so every guarded path runs contended:
//   - H264 media with / without the transport-cc extension
//   - RTX retransmissions (unwrap) and RTX padding-only probes
//   - padding-only packets and deliberate seq gaps (NACK firing/retry)
//   - Opus media (minimal jitter buffer)
//
// Build with -DOME_SANITIZE_THREAD=ON and run with --gtest_repeat=1000
// --gtest_shuffle to surface data races on the shared receive state; without
// TSan this still catches crashes / deadlocks.
TEST_F(RtpRtcpConcurrentReceive, MixedTrafficFromManyThreads)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	RtpRtcp::RtpTrackIdentifier audio_id(kAudioTrack);
	audio_id.ssrc = kAudioSsrc;

	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000,
				  cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kAudioTrack, cmn::MediaType::Audio, cmn::MediaCodecId::Opus, 48000,
				  cmn::BitstreamFormat::OPUS_RTP_RFC_7587),
		audio_id));

	rtp_rtcp->EnableNack(kVideoTrack, kMediaSsrc, 400);
	rtp_rtcp->RegisterRtxStream(kRtxSsrc, kMediaSsrc, kRtxPt, kMediaPt);
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId);
	ASSERT_TRUE(rtp_rtcp->Start());

	constexpr int kThreads = 8;
	constexpr int kIters = 600;

	std::atomic<uint32_t> op{0};          // global op counter -> scenario select
	std::atomic<uint32_t> media_seq{0};   // video stream sequence
	std::atomic<uint32_t> rtx_seq{0};     // rtx stream sequence
	std::atomic<uint32_t> audio_seq{0};   // opus stream sequence
	std::atomic<int> in_flight{0};
	std::atomic<int> peak_in_flight{0};

	auto feed = [&](const std::shared_ptr<ov::Data> &data) {
		int cur = in_flight.fetch_add(1, std::memory_order_relaxed) + 1;
		for (int prev = peak_in_flight.load(std::memory_order_relaxed);
			 cur > prev && !peak_in_flight.compare_exchange_weak(prev, cur);)
		{
		}
		rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, data);
		in_flight.fetch_sub(1, std::memory_order_relaxed);
	};

	std::vector<std::thread> threads;
	for (int t = 0; t < kThreads; t++)
	{
		threads.emplace_back([&]() {
			for (int i = 0; i < kIters; i++)
			{
				auto n = op.fetch_add(1, std::memory_order_relaxed);
				switch (n % 8)
				{
					case 0:
					case 1:
					case 2:
					{
						// Normal media; every 11th seq is consumed but not sent
						// to leave a gap the NACK generator must chase.
						auto s = media_seq.fetch_add(1, std::memory_order_relaxed);
						if (n % 11 != 0)
						{
							feed(MakeMediaData(static_cast<uint16_t>(s), s * 3000, true, false));
						}
						break;
					}
					case 3:
					{
						// Media without the transport-cc extension.
						auto s = media_seq.fetch_add(1, std::memory_order_relaxed);
						feed(MakeMediaData(static_cast<uint16_t>(s), s * 3000, false, false));
						break;
					}
					case 4:
					{
						// RTX retransmission of a recent media seq.
						auto r = rtx_seq.fetch_add(1, std::memory_order_relaxed);
						auto osn = static_cast<uint16_t>(media_seq.load(std::memory_order_relaxed));
						feed(MakeRtxData(static_cast<uint16_t>(r), osn, osn * 3000));
						break;
					}
					case 5:
					{
						// RTX padding-only probe.
						auto r = rtx_seq.fetch_add(1, std::memory_order_relaxed);
						feed(MakeRtxProbeData(static_cast<uint16_t>(r), static_cast<uint16_t>(r)));
						break;
					}
					case 6:
					{
						// Padding-only media (0-length payload).
						auto s = media_seq.fetch_add(1, std::memory_order_relaxed);
						feed(MakeMediaData(static_cast<uint16_t>(s), s * 3000, true, true));
						break;
					}
					default:
					{
						// Opus -> minimal jitter buffer.
						auto s = audio_seq.fetch_add(1, std::memory_order_relaxed);
						feed(MakeOpusData(static_cast<uint16_t>(s), s * 960));
						break;
					}
				}
			}
		});
	}
	for (auto &thread : threads)
	{
		thread.join();
	}

	rtp_rtcp->Stop();

	// peak_in_flight is printed (not asserted): observed thread overlap depends
	// on the scheduler, so on a low-core / loaded host it can read 1 even when
	// the code is correct. The race verdict comes from TSan; the only hard
	// check is that the path actually ran end to end (no total packet drop).
	std::cout << "[ INFO     ] " << op.load() << " ops / " << kThreads
			  << " threads, peak " << peak_in_flight.load() << " concurrent in receive, "
			  << observer->_frames.load() << " frames delivered\n";

	EXPECT_GT(observer->_frames.load(), 0);
}

// ---- Session-wide ticking ----

namespace
{
constexpr uint32_t kVideoBTrack = 3;
constexpr uint32_t kVideoBSsrc = 0x44444444;

std::shared_ptr<ov::Data> MakeVideoData(uint32_t ssrc, uint16_t seq, uint32_t ts)
{
	RtpPacket packet;
	packet.SetPayloadType(kMediaPt);
	packet.SetMarker(true);
	packet.SetSequenceNumber(seq);
	packet.SetSsrc(ssrc);
	packet.SetTimestamp(ts);
	const uint8_t nal[] = {0x65, 0x88, 0x84, 0x21, 0x00, 0x10, 0x20, 0x30};
	packet.SetPayload(nal, sizeof(nal));
	return packet.GetData();
}

// Counts RTCP NACK packets per media SSRC on the way out
class NackSink : public ov::Node
{
public:
	NackSink() : ov::Node(NodeType::Srtp) {}
	bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override
	{
		if (from_node == NodeType::Rtcp && data->GetLength() >= 12)
		{
			auto p = data->GetDataAs<uint8_t>();
			if ((p[0] & 0x1F) == 1 && p[1] == 205)   // RTPFB, FMT 1 = NACK
			{
				uint32_t media_ssrc = (static_cast<uint32_t>(p[8]) << 24) | (p[9] << 16) | (p[10] << 8) | p[11];
				_nacks[media_ssrc]++;
			}
		}
		return true;
	}
	bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
	{
		return true;
	}
	std::map<uint32_t, int> _nacks;
};
}  // namespace

// A gap on a track that then goes silent is still re-requested, driven by the
// packets of another track of the same session.
TEST(RtpRtcpTicking, OtherTrackPacketsDriveNackRetries)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<NackSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier a_id(kVideoTrack);
	a_id.ssrc = kMediaSsrc;
	RtpRtcp::RtpTrackIdentifier b_id(kVideoBTrack);
	b_id.ssrc = kVideoBSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184), a_id));
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(MakeTrack(kVideoBTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184), b_id));
	rtp_rtcp->EnableNack(kVideoTrack, kMediaSsrc, 400);
	rtp_rtcp->EnableNack(kVideoBTrack, kVideoBSsrc, 400);
	ASSERT_TRUE(rtp_rtcp->Start());

	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kMediaSsrc, 100, 1000));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kMediaSsrc, 102, 2000));   // 101 lost, A goes silent
	EXPECT_EQ(sink->_nacks[kMediaSsrc], 0);                                                       // dwell not yet over

	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kVideoBSsrc, 500, 1000));  // B's packet ticks A
	EXPECT_EQ(sink->_nacks[kMediaSsrc], 1);

	std::this_thread::sleep_for(std::chrono::milliseconds(RtpNackGenerator::RETRY_INTERVAL_MS + 10));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kVideoBSsrc, 501, 2000));  // and A's retry
	EXPECT_EQ(sink->_nacks[kMediaSsrc], 2);

	rtp_rtcp->Stop();
}

// ---- Receiver report ----

namespace
{
// Keeps the last RTCP receiver report sent out
class ReceiverReportSink : public ov::Node
{
public:
	ReceiverReportSink() : ov::Node(NodeType::Srtp) {}
	bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override
	{
		if (from_node != NodeType::Rtcp)
		{
			return true;
		}

		RtcpPacket packet;
		size_t block_size = 0;
		if (packet.Parse(data->GetDataAs<uint8_t>(), data->GetLength(), block_size) == false || packet.GetType() != RtcpPacketType::RR)
		{
			return true;
		}

		auto report = std::make_shared<ReceiverReport>();
		if (report->Parse(packet))
		{
			_last_report = report;
		}
		return true;
	}
	bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
	{
		return true;
	}
	std::shared_ptr<ReceiverReport> _last_report;
};

std::shared_ptr<ov::Data> MakeSenderReportData(uint32_t ssrc)
{
	auto report = std::make_shared<SenderReport>();
	report->SetSenderSsrc(ssrc);
	report->SetMsw(1);
	report->SetLsw(1);

	RtcpPacket packet;
	packet.Build(report);
	return packet.GetData();
}
}  // namespace

// Repairs and probes sent through RTX do not count as received on the media stream
TEST(RtpRtcpReceiverReport, RtxDoesNotHideLoss)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<ReceiverReportSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier id(kVideoTrack);
	id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184), id));
	rtp_rtcp->RegisterRtxStream(kRtxSsrc, kMediaSsrc, kRtxPt, kMediaPt);
	ASSERT_TRUE(rtp_rtcp->Start());

	// 103 and 106 are lost on the media stream
	for (uint16_t seq : {100, 101, 102, 104, 105, 107, 108, 109})
	{
		rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kMediaSsrc, seq, seq * 3000));
	}

	// RTX repairs 103 and 106, and the publisher probes bandwidth by repeating 101, 102, 104
	uint16_t rtx_seq = 1;
	for (uint16_t original_seq : {103, 106, 101, 102, 104})
	{
		rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxData(rtx_seq, original_seq, original_seq * 3000));
		rtx_seq++;
	}

	// A receiver report goes out on the first packet after an SR and the report interval
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeSenderReportData(kMediaSsrc));
	std::this_thread::sleep_for(std::chrono::milliseconds(RECEIVER_REPORT_CYCLE_MS + 10));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeVideoData(kMediaSsrc, 110, 110 * 3000));

	ASSERT_NE(sink->_last_report, nullptr);
	auto block = sink->_last_report->GetReportBlock(0);
	ASSERT_NE(block, nullptr);
	EXPECT_EQ(block->GetSrcSsrc(), kMediaSsrc);
	EXPECT_EQ(block->GetExtendedHighestSequenceNum(), 110u);
	EXPECT_EQ(block->GetCumulativeLost(), 2u);
	EXPECT_EQ(block->GetFractionLost(), (2 << 8) / 11);

	rtp_rtcp->Stop();
}

// Before any packet of the media stream arrives there is nothing to report, even if RTX and SR do
TEST(RtpRtcpReceiverReport, NoReportBeforeMediaPacket)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<ReceiverReportSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier id(kVideoTrack);
	id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184), id));
	rtp_rtcp->RegisterRtxStream(kRtxSsrc, kMediaSsrc, kRtxPt, kMediaPt);
	ASSERT_TRUE(rtp_rtcp->Start());

	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxData(1, 100, 100 * 3000));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeSenderReportData(kMediaSsrc));
	std::this_thread::sleep_for(std::chrono::milliseconds(RECEIVER_REPORT_CYCLE_MS + 10));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxData(2, 101, 101 * 3000));

	EXPECT_EQ(sink->_last_report, nullptr);

	rtp_rtcp->Stop();
}

// ---- Transport-CC receive path ----

namespace
{
class TransportCcSink : public ov::Node
{
public:
	TransportCcSink() : ov::Node(NodeType::Srtp) {}
	bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override
	{
		if (from_node != NodeType::Rtcp)
		{
			return true;
		}
		const uint8_t *buf = data->GetDataAs<uint8_t>();
		size_t remaining = data->GetLength();
		std::vector<RtcpPacketType> packet_types;
		while (remaining > 0)
		{
			RtcpPacket packet;
			size_t block_size = 0;
			if (packet.Parse(buf, remaining, block_size) == false || block_size == 0 || block_size > remaining)
			{
				break;
			}
			packet_types.push_back(packet.GetType());
			if (packet.GetType() == RtcpPacketType::RTPFB &&
				packet.GetFMT() == static_cast<uint8_t>(RTPFBFMT::TRANSPORT_CC))
			{
				auto fb = std::make_shared<TransportCc>();
				if (fb->Parse(packet))
				{
					_feedbacks.push_back(fb);
				}
			}
			buf += block_size;
			remaining -= block_size;
		}
		if (packet_types.empty() == false)
		{
			_rtcp_packet_shapes.push_back(packet_types);
		}
		return true;
	}
	bool OnDataReceivedFromNextNode(NodeType, const std::shared_ptr<const ov::Data> &) override
	{
		return true;
	}
	std::vector<std::shared_ptr<TransportCc>> _feedbacks;
	std::vector<std::vector<RtcpPacketType>> _rtcp_packet_shapes;
};

class DiscardTrackingObserver : public CountingObserver
{
public:
	void OnRtpFrameDiscarded(uint32_t track_id, bool keyframe_arriving) override
	{
		_discarded_tracks.push_back({track_id, keyframe_arriving});
	}
	std::vector<std::pair<uint32_t, bool>> _discarded_tracks;
};

std::shared_ptr<ov::Data> MakeNonMarkerVideoTwccData(uint16_t seq, uint16_t tw_seq, uint32_t ts)
{
	RtpPacket packet;
	packet.SetPayloadType(kMediaPt);
	packet.SetMarker(false);
	packet.SetSequenceNumber(seq);
	packet.SetSsrc(kMediaSsrc);
	packet.SetTimestamp(ts);
	AddTwcc(packet, tw_seq);
	// H264 FU-A start packet (type 28, S=1, E=0, IDR type 5)
	const uint8_t fua[] = {0x7C, 0x85, 0x88, 0x84, 0x21, 0x00};
	packet.SetPayload(fua, sizeof(fua));
	return packet.GetData();
}
}  // namespace

// Under packet loss the video marker packet may be lost; TWCC feedback must still
// be emitted once the configured feedback interval elapses.
TEST(RtpRtcpTransportCc, SendsFeedbackWithoutVideoMarkerPacket)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<TransportCcSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, /*feedback_interval_ms=*/20);
	ASSERT_TRUE(rtp_rtcp->Start());

	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeNonMarkerVideoTwccData(10, 500, 90000));
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeNonMarkerVideoTwccData(11, 501, 90000));

	ASSERT_GE(sink->_feedbacks.size(), 1u);
	EXPECT_EQ(sink->_feedbacks.back()->GetBaseSequenceNumber(), 500);
	EXPECT_EQ(sink->_feedbacks.back()->GetPacketStatusCount(), 2);

	rtp_rtcp->Stop();
}

// Padding-only RTX bandwidth probes must be acknowledged via TWCC feedback when due.
TEST(RtpRtcpTransportCc, FlushesFeedbackOnRtxPaddingProbes)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<TransportCcSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	rtp_rtcp->RegisterRtxStream(kRtxSsrc, kMediaSsrc, kRtxPt, kMediaPt);
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, /*feedback_interval_ms=*/20);
	ASSERT_TRUE(rtp_rtcp->Start());

	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxProbeData(1, 700));
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxProbeData(2, 701));

	ASSERT_GE(sink->_feedbacks.size(), 1u);
	EXPECT_EQ(sink->_feedbacks.back()->GetBaseSequenceNumber(), 700);
	EXPECT_EQ(sink->_feedbacks.back()->GetPacketStatusCount(), 2);

	rtp_rtcp->Stop();
}

// Even when NACK/RTX is disabled (the default), discarding an incomplete video frame
// must notify the observer so WebRTCStream can send a rate-limited PLI.
TEST(RtpRtcpFrameDiscarded, NotifiesObserverWithoutNackEnabled)
{
	auto observer = std::make_shared<DiscardTrackingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	ASSERT_TRUE(rtp_rtcp->Start());

	// Frame 1: incomplete (FU-A start only, marker/end lost)
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeNonMarkerVideoTwccData(10, 10, 90000));
	// Frame 2: complete single-NAL delta frame (non-IDR type 1 -> keyframe_arriving=false)
	{
		RtpPacket p2;
		p2.SetPayloadType(kMediaPt);
		p2.SetMarker(true);
		p2.SetSequenceNumber(12);
		p2.SetSsrc(kMediaSsrc);
		p2.SetTimestamp(93000);
		const uint8_t p_nal[] = {0x41, 0x9A, 0x00, 0x10};
		p2.SetPayload(p_nal, sizeof(p_nal));
		rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, p2.GetData());
	}

	ASSERT_EQ(observer->_discarded_tracks.size(), 1u);
	EXPECT_EQ(observer->_discarded_tracks[0].first, kVideoTrack);
	EXPECT_FALSE(observer->_discarded_tracks[0].second);

	rtp_rtcp->Stop();
}

// Malformed RTP extensions (1-byte element overflowing extension block, or 2-byte header/length OOB)
// must be rejected by RtpPacket::Parse and dropped by RtpRtcp before TWCC/RTX accounting.
TEST(RtpPacketMalformedExtension, RejectsMalformedOneAndTwoByteExtensions)
{
	// 1-byte header (0xBEDE), length = 1 word (4 bytes), element header = (id=5 << 4) | (len-1 = 15 -> 16 bytes > 3 remaining)
	const uint8_t bad_one_byte[] = {
		0x90, 0x60, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x01,
		0x11, 0x11, 0x11, 0x11,
		0xBE, 0xDE, 0x00, 0x01,
		0x5F, 0x00, 0x01, 0x00
	};
	RtpPacket p1(std::make_shared<ov::Data>(bad_one_byte, sizeof(bad_one_byte)));
	EXPECT_FALSE(p1.IsAvailable());

	// 2-byte header (0x1000), length = 1 word (4 bytes), 3 zero padding bytes + 1 trailing non-zero byte (no room for 2-byte header)
	const uint8_t bad_two_byte_hdr[] = {
		0x90, 0x60, 0x00, 0x02,
		0x00, 0x00, 0x00, 0x02,
		0x11, 0x11, 0x11, 0x11,
		0x10, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x05
	};
	RtpPacket p2(std::make_shared<ov::Data>(bad_two_byte_hdr, sizeof(bad_two_byte_hdr)));
	EXPECT_FALSE(p2.IsAvailable());

	// 2-byte header (0x1000), length = 1 word (4 bytes), element id=5 len=10 (> 2 remaining)
	const uint8_t bad_two_byte_len[] = {
		0x90, 0x60, 0x00, 0x03,
		0x00, 0x00, 0x00, 0x03,
		0x11, 0x11, 0x11, 0x11,
		0x10, 0x00, 0x00, 0x01,
		0x05, 0x0A, 0x00, 0x00
	};
	RtpPacket p3(std::make_shared<ov::Data>(bad_two_byte_len, sizeof(bad_two_byte_len)));
	EXPECT_FALSE(p3.IsAvailable());

	// RtpRtcp must drop malformed packets before TWCC bookkeeping
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<TransportCcSink>();
	rtp_rtcp->RegisterNextNode(sink);
	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, 0);
	ASSERT_TRUE(rtp_rtcp->Start());

	EXPECT_FALSE(rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, std::make_shared<ov::Data>(bad_one_byte, sizeof(bad_one_byte))));
	EXPECT_TRUE(sink->_feedbacks.empty());
	rtp_rtcp->Stop();
}

// Without a=rtcp-rsize, standalone TWCC feedback must be wrapped in a compound RTCP packet (empty RR + TWCC).
// With a=rtcp-rsize enabled, standalone TWCC feedback is sent directly.
TEST(RtpRtcpTransportCc, CompoundRrWhenRtcpRsizeDisabledAndStandaloneWhenEnabled)
{
	auto run_case = [](bool rtcp_rsize) {
		auto observer = std::make_shared<CountingObserver>();
		auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
		auto sink = std::make_shared<TransportCcSink>();
		rtp_rtcp->RegisterNextNode(sink);

		RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
		video_id.ssrc = kMediaSsrc;
		EXPECT_TRUE(rtp_rtcp->AddRtpReceiver(
			MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
			video_id));
		rtp_rtcp->SetRtcpReducedSize(rtcp_rsize);
		rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, 0);
		EXPECT_TRUE(rtp_rtcp->Start());

		rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeNonMarkerVideoTwccData(1, 100, 90000));
		rtp_rtcp->Stop();
		return sink;
	};

	auto compound_sink = run_case(false);
	ASSERT_EQ(compound_sink->_feedbacks.size(), 1u);
	ASSERT_EQ(compound_sink->_rtcp_packet_shapes.size(), 1u);
	ASSERT_EQ(compound_sink->_rtcp_packet_shapes[0].size(), 2u);
	EXPECT_EQ(compound_sink->_rtcp_packet_shapes[0][0], RtcpPacketType::RR);
	EXPECT_EQ(compound_sink->_rtcp_packet_shapes[0][1], RtcpPacketType::RTPFB);

	auto rsize_sink = run_case(true);
	ASSERT_EQ(rsize_sink->_feedbacks.size(), 1u);
	ASSERT_EQ(rsize_sink->_rtcp_packet_shapes.size(), 1u);
	ASSERT_EQ(rsize_sink->_rtcp_packet_shapes[0].size(), 1u);
	EXPECT_EQ(rsize_sink->_rtcp_packet_shapes[0][0], RtcpPacketType::RTPFB);
}

// OnPeriodicTick flushes pending TWCC feedback and idle non-NACK video deadlines even with no further RTP.
TEST(RtpRtcpTransportCc, PeriodicTickFlushesPendingTwccAndIdleVideoDiscard)
{
	auto observer = std::make_shared<DiscardTrackingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<TransportCcSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	ASSERT_TRUE(rtp_rtcp->SetNonNackJitterBufferDeadlines(kVideoTrack, /*non_nack_hold_ms=*/25, /*reorder_window_ms=*/15));
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, /*feedback_interval_ms=*/25);
	ASSERT_TRUE(rtp_rtcp->Start());

	// Single incomplete video packet arrives, then video goes completely idle.
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeNonMarkerVideoTwccData(10, 800, 90000));
	EXPECT_TRUE(sink->_feedbacks.empty());
	EXPECT_TRUE(observer->_discarded_tracks.empty());

	std::this_thread::sleep_for(std::chrono::milliseconds(40));
	rtp_rtcp->OnPeriodicTick();

	ASSERT_EQ(sink->_feedbacks.size(), 1u);
	EXPECT_EQ(sink->_feedbacks[0]->GetBaseSequenceNumber(), 800);
	ASSERT_EQ(observer->_discarded_tracks.size(), 1u);
	EXPECT_EQ(observer->_discarded_tracks[0].first, kVideoTrack);
	EXPECT_FALSE(observer->_discarded_tracks[0].second);

	rtp_rtcp->Stop();
}

// Early RTX packet arriving before primary media is seen is dropped for media delivery
// yet still accounted for in TWCC feedback.
TEST(RtpRtcpTransportCc, EarlyRtxBeforePrimaryMediaStillAccountedForInTwcc)
{
	auto observer = std::make_shared<CountingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);
	auto sink = std::make_shared<TransportCcSink>();
	rtp_rtcp->RegisterNextNode(sink);

	RtpRtcp::RtpTrackIdentifier video_id(kVideoTrack);
	video_id.ssrc = kMediaSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(
		MakeTrack(kVideoTrack, cmn::MediaType::Video, cmn::MediaCodecId::H264, 90000, cmn::BitstreamFormat::H264_RTP_RFC_6184),
		video_id));
	// Register RTX PT dynamically (simulcast style, without RegisterRtxStream)
	rtp_rtcp->RegisterRtxPayloadType(kRtxPt, kMediaPt);
	rtp_rtcp->EnableTransportCcFeedback(kTwccExtId, 0);
	ASSERT_TRUE(rtp_rtcp->Start());

	// Early RTX packet arrives before any primary media packet on kMediaSsrc
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeRtxData(1, 55, 90000));
	EXPECT_EQ(observer->_frames.load(), 0);
	ASSERT_EQ(sink->_feedbacks.size(), 1u);
	EXPECT_EQ(sink->_feedbacks[0]->GetBaseSequenceNumber(), 55);
	EXPECT_EQ(sink->_feedbacks[0]->GetPacketStatusCount(), 1);

	rtp_rtcp->Stop();
}
