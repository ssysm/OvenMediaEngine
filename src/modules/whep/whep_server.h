//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//  Implements the HTTP side of WHEP (draft-ietf-wish-whep):
//  the endpoint (POST an SDP offer, 201 Created with the SDP answer and the session URL),
//  the session URL (PATCH for trickle ICE, DELETE to tear down) and CORS preflight (OPTIONS).
//
//==============================================================================
#pragma once

#include <modules/http/http.h>

#include "whep_interceptor.h"
#include "whep_observer.h"

class WhepServer : public ov::EnableSharedFromThis<WhepServer>
{
public:
	static constexpr const char *QUERY_DIRECTION_VALUE = "whep";
	static constexpr const char *CONTENT_TYPE_SDP	   = "application/sdp";
	static constexpr const char *CONTENT_TYPE_SDPFRAG  = "application/trickle-ice-sdpfrag";

	WhepServer(const cfg::bind::cmm::Webrtc &webrtc_bind_cfg);

	bool Start(
		const std::shared_ptr<WhepObserver> &observer,
		const char *server_name, const char *server_short_name,
		const std::vector<ov::String> &ip_list,
		bool is_port_configured, uint16_t port,
		bool is_tls_port_configured, uint16_t tls_port,
		int worker_count);
	bool Stop();

	bool InsertCertificate(const std::shared_ptr<const info::Certificate> &certificate);
	bool RemoveCertificate(const std::shared_ptr<const info::Certificate> &certificate);

	void SetCors(const info::VHostAppName &vhost_app_name, const cfg::cmn::CrossDomains &cross_domain_cfg);

	// Helpers exposed for unit tests

	// Whether the Content-Type header value names `expected` (ignoring case and parameters such as charset)
	static bool IsContentType(const ov::String &content_type, const char *expected);
	// Returns the value of `a=<attribute>:` in an SDP (fragment), or an empty string
	static ov::String FindSdpAttribute(const ov::String &sdp, const char *attribute);

protected:
	struct TurnIP
	{
		ov::SocketFamily family;
		ov::String ip;

		TurnIP(const ov::SocketAddress &address)
			: family(address.GetFamily()),
			  ip(address.GetIpAddress())
		{
		}

		TurnIP(const ov::SocketFamily family, const ov::String &ip)
			: family(family),
			  ip(ip)
		{
		}

		static std::vector<TurnIP> FromIPList(const ov::SocketFamily family, const std::vector<ov::String> &ip_list)
		{
			std::vector<TurnIP> turn_ip_list;

			for (const auto &ip : ip_list)
			{
				turn_ip_list.emplace_back(TurnIP(family, ip));
			}

			return turn_ip_list;
		}
	};

	bool PrepareForTCPRelay();
	bool PrepareForExternalIceServer();

private:
	std::shared_ptr<WhepInterceptor> CreateInterceptor();
	ov::String GetIceServerLinkValue(const ov::String &URL, const ov::String &username, const ov::String &credential);

	// Sets CORS headers for the application the request URL names; returns false if no application matches
	bool SetupCors(const std::shared_ptr<const http::svr::HttpRequest> &request,
				   const std::shared_ptr<http::svr::HttpResponse> &response,
				   const std::vector<http::Method> &allowed_methods);
	void SetupCors(const ov::String &vhost_name, const ov::String &app_name,
				   const std::shared_ptr<const http::svr::HttpRequest> &request,
				   const std::shared_ptr<http::svr::HttpResponse> &response,
				   const std::vector<http::Method> &allowed_methods);

	void SetErrorResponse(const std::shared_ptr<http::svr::HttpResponse> &response, http::StatusCode status_code, const ov::String &message);

	const cfg::bind::cmm::Webrtc _webrtc_bind_cfg;

	// Accessed only via `std::atomic_load`/`std::atomic_store`: `Stop()` writes `nullptr`
	// while interceptor lambdas read from HTTP worker threads
	std::shared_ptr<WhepObserver> _observer;

	ov::RecursiveMutex _http_server_list_mutex;
	std::vector<std::shared_ptr<http::svr::HttpServer>> _http_server_list OV_GUARDED_BY(_http_server_list_mutex);
	std::vector<std::shared_ptr<http::svr::HttpsServer>> _https_server_list OV_GUARDED_BY(_http_server_list_mutex);

	// Certificates inserted before `Start()` created the HTTPS servers are replayed there (see WhipServer)
	std::map<ov::String, std::shared_ptr<const info::Certificate>> _certificate_map OV_GUARDED_BY(_http_server_list_mutex);

	// Written once in `Start()` before the interceptor can see a request that reaches the handlers
	std::set<ov::String> _link_headers;
	bool _tcp_force = false;
	ov::String _default_transport{"UDPTCP"};

	http::CorsManager _cors_manager;

	ov::SocketAddress::Address _tcp_relay_address;
};
