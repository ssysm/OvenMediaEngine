//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include "webrtc_resilience_metrics.h"

namespace mon::openmetrics
{
	namespace
	{
		void AddRtxDroppedSamples(OpenMetricsBuilder &builder,
								  const std::string &family_name,
								  const std::vector<Label> &base_labels,
								  const WebRtcResilienceSnapshot &snapshot)
		{
			auto l_superseded = base_labels;
			l_superseded.push_back({"reason", "superseded"});
			builder.AddCounter(family_name, l_superseded, snapshot.rtx_dropped_superseded);

			auto l_budget = base_labels;
			l_budget.push_back({"reason", "budget"});
			builder.AddCounter(family_name, l_budget, snapshot.rtx_dropped_budget);

			auto l_miss = base_labels;
			l_miss.push_back({"reason", "miss"});
			builder.AddCounter(family_name, l_miss, snapshot.rtx_dropped_miss);
		}
	}  // namespace

	void DeclareWebRtcStreamResilienceFamilies(OpenMetricsBuilder &builder)
	{
		builder.DeclareFamily("ome_stream_webrtc_rtx_sent_packets", MetricType::Counter, "packets",
							  "WebRTC RTX retransmission packets sent for this stream.");
		builder.DeclareFamily("ome_stream_webrtc_rtx_dropped_requests", MetricType::Counter, "",
							  "WebRTC RTX retransmission requests dropped for this stream, by reason.");
		builder.DeclareFamily("ome_stream_webrtc_ulpfec_sent_packets", MetricType::Counter, "packets",
							  "WebRTC ULPFEC parity packets sent for this stream.");
		builder.DeclareFamily("ome_stream_webrtc_shed_video_frames", MetricType::Counter, "frames",
							  "WebRTC video frames shed due to congestion for this stream.");
		builder.DeclareFamily("ome_stream_webrtc_send_queue_dropped_packets", MetricType::Counter, "packets",
							  "WebRTC packets dropped due to session send-queue overflow for this stream.");
	}

	void AppendWebRtcStreamResilienceSamples(OpenMetricsBuilder &builder,
											 const std::vector<Label> &stream_labels,
											 const WebRtcResilienceSnapshot &snapshot)
	{
		builder.AddCounter("ome_stream_webrtc_rtx_sent_packets", stream_labels, snapshot.rtx_sent_packets);
		AddRtxDroppedSamples(builder, "ome_stream_webrtc_rtx_dropped_requests", stream_labels, snapshot);
		builder.AddCounter("ome_stream_webrtc_ulpfec_sent_packets", stream_labels, snapshot.ulpfec_sent_packets);
		builder.AddCounter("ome_stream_webrtc_shed_video_frames", stream_labels, snapshot.shed_video_frames);
		builder.AddCounter("ome_stream_webrtc_send_queue_dropped_packets", stream_labels, snapshot.send_queue_dropped_packets);
	}

	void DeclareWebRtcSessionResilienceFamilies(OpenMetricsBuilder &builder)
	{
		builder.DeclareFamily("ome_session_webrtc_rtx_sent_packets", MetricType::Counter, "packets",
							  "WebRTC RTX retransmission packets sent to this session.");
		builder.DeclareFamily("ome_session_webrtc_rtx_dropped_requests", MetricType::Counter, "",
							  "WebRTC RTX retransmission requests dropped for this session, by reason.");
		builder.DeclareFamily("ome_session_webrtc_ulpfec_sent_packets", MetricType::Counter, "packets",
							  "WebRTC ULPFEC parity packets sent to this session.");
		builder.DeclareFamily("ome_session_webrtc_shed_video_frames", MetricType::Counter, "frames",
							  "WebRTC video frames shed due to congestion for this session.");
		builder.DeclareFamily("ome_session_webrtc_send_queue_dropped_packets", MetricType::Counter, "packets",
							  "WebRTC packets dropped due to send-queue overflow for this session.");
		builder.DeclareFamily("ome_session_webrtc_playout_delay_min_seconds", MetricType::Gauge, "seconds",
							  "Current adaptive minimum playout delay hint in seconds for this WebRTC session when active.");
	}

	void AppendWebRtcSessionResilienceSamples(OpenMetricsBuilder &builder,
											  const std::vector<Label> &session_labels,
											  const WebRtcResilienceSnapshot &snapshot)
	{
		builder.AddCounter("ome_session_webrtc_rtx_sent_packets", session_labels, snapshot.rtx_sent_packets);
		AddRtxDroppedSamples(builder, "ome_session_webrtc_rtx_dropped_requests", session_labels, snapshot);
		builder.AddCounter("ome_session_webrtc_ulpfec_sent_packets", session_labels, snapshot.ulpfec_sent_packets);
		builder.AddCounter("ome_session_webrtc_shed_video_frames", session_labels, snapshot.shed_video_frames);
		builder.AddCounter("ome_session_webrtc_send_queue_dropped_packets", session_labels, snapshot.send_queue_dropped_packets);
		if (snapshot.adaptive_playout_delay_min_ms.has_value())
		{
			builder.AddGauge("ome_session_webrtc_playout_delay_min_seconds",
							 session_labels,
							 static_cast<double>(snapshot.adaptive_playout_delay_min_ms.value()) / 1000.0);
		}
	}
}  // namespace mon::openmetrics
