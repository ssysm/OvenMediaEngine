//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#include "whep_server.h"

#include <modules/address/address_utilities.h>
#include <modules/ice/ice_port.h>
#include <orchestrator/orchestrator.h>

#include "whep_private.h"

namespace
{
	const std::vector<http::Method> ENDPOINT_METHODS = {http::Method::Options, http::Method::Post};
	const std::vector<http::Method> SESSION_METHODS	 = {http::Method::Options, http::Method::Patch, http::Method::Delete};
	const std::vector<http::Method> ALL_METHODS		 = {http::Method::Options, http::Method::Post, http::Method::Patch, http::Method::Delete};
}  // namespace

WhepServer::WhepServer(const cfg::bind::cmm::Webrtc &webrtc_bind_cfg)
	: _webrtc_bind_cfg(webrtc_bind_cfg)
{
}

bool WhepServer::IsContentType(const ov::String &content_type, const char *expected)
{
	// "application/sdp", "application/sdp; charset=utf-8", "Application/SDP"
	auto parts = content_type.Split(";");
	if (parts.empty())
	{
		return false;
	}

	auto media_type = parts[0].Trim().LowerCaseString();
	return media_type == ov::String(expected).LowerCaseString();
}

ov::String WhepServer::FindSdpAttribute(const ov::String &sdp, const char *attribute)
{
	auto prefix = ov::String::FormatString("a=%s:", attribute);

	for (auto line : sdp.Split("\n"))
	{
		line = line.Trim();
		if (line.HasPrefix(prefix))
		{
			return line.Substring(prefix.GetLength()).Trim();
		}
	}

	return "";
}

bool WhepServer::PrepareForTCPRelay()
{
	// For internal TURN/TCP relay configuration
	const auto &ice_candidates_config = _webrtc_bind_cfg.GetIceCandidates();
	_tcp_force						  = ice_candidates_config.IsTcpRelayForce();
	_default_transport				  = ice_candidates_config.GetDefaultTransport().UpperCaseString();

	bool is_tcp_relay_configured	  = false;
	const auto &tcp_relay_list		  = ice_candidates_config.GetTcpRelayList(&is_tcp_relay_configured);

	if (is_tcp_relay_configured == false)
	{
		return true;
	}

	for (auto &tcp_relay : tcp_relay_list)
	{
		// <TcpRelay>IP:Port</TcpRelay>
		// <TcpRelay>*:Port</TcpRelay>
		// <TcpRelay>[::]:Port</TcpRelay>
		// <TcpRelay>${PublicIP}:Port</TcpRelay>
		_tcp_relay_address = ov::SocketAddress::ParseAddress(tcp_relay);
		if (_tcp_relay_address.HasPortList() == false)
		{
			logte("Invalid TCP relay address: %s (The TCP relay address must be in <IP>:<Port> format)", tcp_relay.CStr());
			return false;
		}

		auto address_utilities = ov::AddressUtilities::GetInstance();

		std::vector<TurnIP> ip_list;
		std::vector<ov::String> url_list;

		auto &tcp_relay_host = _tcp_relay_address.host;
		if (tcp_relay_host == OV_SOCKET_WILDCARD_IPV4)
		{
			ip_list = TurnIP::FromIPList(ov::SocketFamily::Inet, address_utilities->GetIPv4List());
		}
		else if (tcp_relay_host == OV_SOCKET_WILDCARD_IPV6)
		{
			ip_list = TurnIP::FromIPList(ov::SocketFamily::Inet6, address_utilities->GetIPv6List(ice_candidates_config.GetEnableLinkLocalAddress()));
		}
		else if (tcp_relay_host == OV_ICE_PORT_PUBLIC_IP)
		{
			const auto public_ip_list = address_utilities->GetMappedAddressList();

			if (public_ip_list.empty() == false)
			{
				for (const auto &public_ip : public_ip_list)
				{
					ip_list.emplace_back(public_ip);
				}
			}
			else
			{
				logtw(OV_ICE_PORT_PUBLIC_IP " is specified on TCP relay, but failed to obtain public IP. Falling back to all local IPv4 addresses: %s", tcp_relay.CStr());
				ip_list = TurnIP::FromIPList(ov::SocketFamily::Inet, address_utilities->GetIPv4List());
			}
		}
		else
		{
			url_list.emplace_back(ov::String::FormatString("turn:%s?transport=tcp", tcp_relay.CStr()));
		}

		for (const auto &ip : ip_list)
		{
			_tcp_relay_address.EachPort([&](const ov::String &host, const uint16_t port) -> bool {
				if (ip.family == ov::SocketFamily::Inet6)
				{
					url_list.emplace_back(ov::String::FormatString("turn:[%s]:%d?transport=tcp", ip.ip.CStr(), port));
				}
				else
				{
					url_list.emplace_back(ov::String::FormatString("turn:%s:%d?transport=tcp", ip.ip.CStr(), port));
				}
				return true;
			});
		}

		for (const auto &url : url_list)
		{
			_link_headers.emplace(GetIceServerLinkValue(url, DEFAULT_RELAY_USERNAME, DEFAULT_RELAY_KEY));
		}
	}

	return true;
}

bool WhepServer::PrepareForExternalIceServer()
{
	auto &ice_servers_config = _webrtc_bind_cfg.GetIceServers();
	if (ice_servers_config.IsParsed() == false)
	{
		return true;
	}

	for (auto ice_server_config : ice_servers_config.GetIceServerList())
	{
		auto &url_list = ice_server_config.GetUrls().GetUrlList();
		if (url_list.size() == 0)
		{
			logtw("There is no URL list in ICE Servers");
			continue;
		}

		for (auto url : url_list)
		{
			auto address = ov::String::FormatString("turn:%s?transport=tcp", url.CStr());
			_link_headers.emplace(GetIceServerLinkValue(address, ice_server_config.GetUserName(), ice_server_config.GetCredential()));
		}
	}

	return true;
}

bool WhepServer::Start(
	const std::shared_ptr<WhepObserver> &observer,
	const char *server_name, const char *server_short_name,
	const std::vector<ov::String> &ip_list,
	bool is_port_configured, uint16_t port,
	bool is_tls_port_configured, uint16_t tls_port,
	int worker_count)
{
	{
		ov::LockGuard lock_guard{_http_server_list_mutex};
		if ((_http_server_list.empty() == false) || (_https_server_list.empty() == false))
		{
			OV_ASSERT(false, "%s is already running (%zu, %zu)",
					  server_name,
					  _http_server_list.size(),
					  _https_server_list.size());
			return false;
		}
	}

	// Prepare the Link headers before any listener can hand a request to the interceptor
	if ((PrepareForTCPRelay() && PrepareForExternalIceServer()) == false)
	{
		logte("Could not prepare TCP relay for %s", server_name);
		return false;
	}

	auto interceptor = CreateInterceptor();
	if (interceptor == nullptr)
	{
		logte("Could not create interceptor");
		return false;
	}

	std::atomic_store(&_observer, observer);

	auto http_server_manager = http::svr::HttpServerManager::GetInstance();

	std::vector<std::shared_ptr<http::svr::HttpServer>> http_server_list;
	std::vector<std::shared_ptr<http::svr::HttpsServer>> https_server_list;

	if (http_server_manager->CreateServers(
			server_name, server_short_name,
			&http_server_list, &https_server_list,
			ip_list,
			is_port_configured, port,
			is_tls_port_configured, tls_port,
			nullptr, false,
			[&](const ov::SocketAddress &address, bool is_https, const std::shared_ptr<http::svr::HttpServer> &http_server) {
				http_server->AddInterceptor(interceptor);
			},
			worker_count))
	{
		ov::LockGuard lock_guard{_http_server_list_mutex};
		_http_server_list  = std::move(http_server_list);
		_https_server_list = std::move(https_server_list);

		for (const auto &[cert_name, cert] : _certificate_map)
		{
			for (auto &https_server : _https_server_list)
			{
				auto error = https_server->InsertCertificate(cert);
				if (error != nullptr)
				{
					logte("Could not apply cached certificate '%s' to %p: %s",
						  cert_name.CStr(), https_server.get(), error->What());
				}
			}
		}

		return true;
	}

	std::atomic_store(&_observer, std::shared_ptr<WhepObserver>());

	http_server_manager->ReleaseServers(&http_server_list);
	http_server_manager->ReleaseServers(&https_server_list);

	return false;
}

bool WhepServer::Stop()
{
	std::atomic_store(&_observer, std::shared_ptr<WhepObserver>());

	return true;
}

bool WhepServer::InsertCertificate(const std::shared_ptr<const info::Certificate> &certificate)
{
	if (certificate == nullptr)
	{
		return true;
	}

	// Lock order: this mutex (outer) -> `HttpsServer::_https_certificate_map_mutex` (inner)
	ov::LockGuard lock_guard{_http_server_list_mutex};

	_certificate_map[certificate->GetName()] = certificate;

	for (auto &https_server : _https_server_list)
	{
		auto error = https_server->InsertCertificate(certificate);
		if (error != nullptr)
		{
			logte("Could not append certificate to %p: %s", https_server.get(), error->What());
			return false;
		}
	}

	return true;
}

bool WhepServer::RemoveCertificate(const std::shared_ptr<const info::Certificate> &certificate)
{
	if (certificate == nullptr)
	{
		return true;
	}

	ov::LockGuard lock_guard{_http_server_list_mutex};

	_certificate_map.erase(certificate->GetName());

	for (auto &https_server : _https_server_list)
	{
		auto error = https_server->RemoveCertificate(certificate);
		if (error != nullptr)
		{
			logte("Could not remove certificate from %p: %s", https_server.get(), error->What());
			return false;
		}
	}

	return true;
}

void WhepServer::SetCors(const info::VHostAppName &vhost_app_name, const cfg::cmn::CrossDomains &cross_domain_cfg)
{
	_cors_manager.SetCrossDomains(vhost_app_name, cross_domain_cfg);
}

ov::String WhepServer::GetIceServerLinkValue(const ov::String &URL, const ov::String &username, const ov::String &credential)
{
	// <turn:turn.example.net?transport=tcp>; rel="ice-server"; username="user"; credential="myPassword"; credential-type="password"
	return ov::String::FormatString("<%s>; rel=\"ice-server\"; username=\"%s\"; credential=\"%s\"; credential-type=\"password\"", URL.CStr(), username.CStr(), credential.CStr());
}

bool WhepServer::SetupCors(const std::shared_ptr<const http::svr::HttpRequest> &request,
						   const std::shared_ptr<http::svr::HttpResponse> &response,
						   const std::vector<http::Method> &allowed_methods)
{
	auto request_url = request->GetParsedUri();
	if (request_url == nullptr)
	{
		return false;
	}

	auto vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(request_url->Host(), request_url->App());
	if (vhost_app_name.IsValid() == false)
	{
		return false;
	}

	_cors_manager.SetupHttpCorsHeader(vhost_app_name, request, response, allowed_methods);
	return true;
}

void WhepServer::SetupCors(const ov::String &vhost_name, const ov::String &app_name,
						   const std::shared_ptr<const http::svr::HttpRequest> &request,
						   const std::shared_ptr<http::svr::HttpResponse> &response,
						   const std::vector<http::Method> &allowed_methods)
{
	auto vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationName(vhost_name, app_name);
	if (vhost_app_name.IsValid())
	{
		_cors_manager.SetupHttpCorsHeader(vhost_app_name, request, response, allowed_methods);
	}
}

void WhepServer::SetErrorResponse(const std::shared_ptr<http::svr::HttpResponse> &response, http::StatusCode status_code, const ov::String &message)
{
	response->SetStatusCode(status_code);

	if (message.IsEmpty() == false)
	{
		response->SetHeader("Content-Type", "text/plain");
		response->AppendString(message);
	}
}

std::shared_ptr<WhepInterceptor> WhepServer::CreateInterceptor()
{
	auto interceptor = std::make_shared<WhepInterceptor>();
	interceptor->SetTimingHandler(http::svr::HttpTimingHandler::Whep);

	// OPTIONS - CORS preflight, and advertises what the endpoint/session accepts
	interceptor->Register(http::Method::Options, R"([\s\S]*)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
		if (auto timing = exchange->GetTimingContext(); timing != nullptr)
		{
			timing->SetKind(http::svr::HttpTimingKind::Preflight);
		}

		auto request  = exchange->GetRequest();
		auto response = exchange->GetResponse();

		logtd("WHEP Requested: %s", request->ToString().CStr());

		if (SetupCors(request, response, ALL_METHODS) == false)
		{
			SetErrorResponse(response, http::StatusCode::NotFound, "Could not find the application");
			return http::svr::NextHandler::DoNotCall;
		}

		response->SetStatusCode(http::StatusCode::NoContent);
		response->SetHeader("Access-Control-Allow-Private-Network", "true");
		response->SetHeader("Accept-Post", CONTENT_TYPE_SDP);
		response->SetHeader("Accept-Patch", CONTENT_TYPE_SDPFRAG);

		return http::svr::NextHandler::DoNotCall;
	});

	// POST - SDP offer to the WHEP endpoint
	interceptor->Register(http::Method::Post, R"([\s\S]*)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
		if (auto timing = exchange->GetTimingContext(); timing != nullptr)
		{
			timing->SetKind(http::svr::HttpTimingKind::Offer);
		}

		auto request  = exchange->GetRequest();
		auto response = exchange->GetResponse();

		logti("WHEP Requested: %s", request->ToString().CStr());

		// Set before any error so browsers can read the error status
		SetupCors(request, response, ENDPOINT_METHODS);

		auto observer = std::atomic_load(&_observer);
		if (observer == nullptr)
		{
			logte("Internal Server Error - Observer is not set");
			SetErrorResponse(response, http::StatusCode::InternalServerError, "");
			return http::svr::NextHandler::DoNotCall;
		}

		if (IsContentType(request->GetHeader("Content-Type"), CONTENT_TYPE_SDP) == false)
		{
			logtw("Content-Type is not application/sdp: %s", request->GetHeader("Content-Type").CStr());
			SetErrorResponse(response, http::StatusCode::UnsupportedMediaType, "Content-Type must be application/sdp");
			return http::svr::NextHandler::DoNotCall;
		}

		auto requested_url = request->GetParsedUri();
		if (requested_url == nullptr || requested_url->App().IsEmpty() || requested_url->Stream().IsEmpty())
		{
			logte("Invalid WHEP endpoint URL: %s", request->GetUri().CStr());
			SetErrorResponse(response, http::StatusCode::BadRequest, "Invalid URL: /<app>/<stream>[/<playlist>]?direction=whep is expected");
			return http::svr::NextHandler::DoNotCall;
		}

		auto data = request->GetRequestBody();
		if (data == nullptr || data->GetLength() == 0)
		{
			logte("Could not get request body");
			SetErrorResponse(response, http::StatusCode::BadRequest, "SDP offer is empty");
			return http::svr::NextHandler::DoNotCall;
		}

		logtd("WHEP SDP Offer: %s", data->ToString().CStr());

		auto offer_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
		if (offer_sdp->FromString(data->ToString()) == false)
		{
			logte("Could not parse SDP: %s", data->ToString().CStr());
			SetErrorResponse(response, http::StatusCode::BadRequest, "Could not parse the SDP offer");
			return http::svr::NextHandler::DoNotCall;
		}

		auto answer = observer->OnWhepOffer(request, offer_sdp);

		if (answer.stream_id != 0)
		{
			if (auto timing = exchange->GetTimingContext(); timing != nullptr)
			{
				auto label = ov::String::FormatString("%s/%s/%s", answer.vhost_name.CStr(), answer.app_name.CStr(), answer.stream_name.CStr());
				timing->SetStream(answer.stream_id, label.CStr());
			}
		}

		if (answer.status_code != http::StatusCode::Created || answer.sdp == nullptr)
		{
			SetErrorResponse(response, answer.status_code, answer.error_message);
			logti("WHEP Response: %s", response->ToString().CStr());
			return http::svr::NextHandler::DoNotCall;
		}

		response->SetStatusCode(http::StatusCode::Created);

		// The application may differ from the one in the request URL (AdmissionWebhooks redirect)
		SetupCors(answer.vhost_name, answer.app_name, request, response, ENDPOINT_METHODS);

		// Scripts in browsers can only read the headers listed here in a cross-origin response
		response->AddHeader("Access-Control-Expose-Headers", "Location, Link, ETag");

		response->SetHeader("Content-Type", CONTENT_TYPE_SDP);
		if (answer.entity_tag.IsEmpty() == false)
		{
			response->SetHeader("ETag", ov::String::FormatString("\"%s\"", answer.entity_tag.CStr()));
		}

		// The WHEP session URL
		response->SetHeader("Location", ov::String::FormatString("/%s/%s/%s?direction=%s",
																 requested_url->App().CStr(), requested_url->Stream().CStr(),
																 answer.session_id.CStr(), QUERY_DIRECTION_VALUE));

		// TURN servers, sent with the same policy as the iceServers of the WebRTC signalling:
		// when the transport is relay/all, or TcpRelayForce is set
		auto transport_param = requested_url->GetQueryValue("transport").UpperCaseString();
		if (transport_param.IsEmpty())
		{
			transport_param = _default_transport;
		}

		if ((_link_headers.empty() == false) &&
			(_tcp_force || transport_param == "RELAY" || transport_param == "ALL"))
		{
			for (const auto &ice_server : _link_headers)
			{
				response->AddHeader("Link", ice_server);
			}
		}

		response->AppendString(answer.sdp->ToString());

		logti("WHEP Response: %s", response->ToString().CStr());
		logtd("WHEP SDP Answer: %s", answer.sdp->ToString().CStr());

		return http::svr::NextHandler::DoNotCall;
	});

	// DELETE - tears down the WHEP session
	interceptor->Register(http::Method::Delete, R"([\s\S]*)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
		if (auto timing = exchange->GetTimingContext(); timing != nullptr)
		{
			timing->SetKind(http::svr::HttpTimingKind::Teardown);
		}

		auto request  = exchange->GetRequest();
		auto response = exchange->GetResponse();

		logti("WHEP Requested: %s", request->ToString().CStr());

		SetupCors(request, response, SESSION_METHODS);

		auto observer = std::atomic_load(&_observer);
		if (observer == nullptr)
		{
			logte("Internal Server Error - Observer is not set");
			SetErrorResponse(response, http::StatusCode::InternalServerError, "");
			return http::svr::NextHandler::DoNotCall;
		}

		auto session_url = request->GetParsedUri();
		if (session_url == nullptr || session_url->File().IsEmpty())
		{
			logte("Could not get the session id from url: %s", request->GetUri().CStr());
			SetErrorResponse(response, http::StatusCode::BadRequest, "Invalid WHEP session URL");
			return http::svr::NextHandler::DoNotCall;
		}

		auto answer = observer->OnWhepDelete(request, session_url->File());
		if (answer.status_code != http::StatusCode::OK)
		{
			SetErrorResponse(response, answer.status_code, answer.error_message);
			return http::svr::NextHandler::DoNotCall;
		}

		SetupCors(answer.vhost_name, answer.app_name, request, response, SESSION_METHODS);
		response->SetStatusCode(http::StatusCode::OK);

		return http::svr::NextHandler::DoNotCall;
	});

	// PATCH - trickle ICE / ICE restart
	interceptor->Register(http::Method::Patch, R"([\s\S]*)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
		if (auto timing = exchange->GetTimingContext(); timing != nullptr)
		{
			timing->SetKind(http::svr::HttpTimingKind::Ice);
		}

		auto request  = exchange->GetRequest();
		auto response = exchange->GetResponse();

		logtd("WHEP Requested: %s", request->ToString().CStr());

		SetupCors(request, response, SESSION_METHODS);

		auto observer = std::atomic_load(&_observer);
		if (observer == nullptr)
		{
			logte("Internal Server Error - Observer is not set");
			SetErrorResponse(response, http::StatusCode::InternalServerError, "");
			return http::svr::NextHandler::DoNotCall;
		}

		if (IsContentType(request->GetHeader("Content-Type"), CONTENT_TYPE_SDPFRAG) == false)
		{
			logtw("Content-Type is not application/trickle-ice-sdpfrag: %s", request->GetHeader("Content-Type").CStr());
			SetErrorResponse(response, http::StatusCode::UnsupportedMediaType, "Content-Type must be application/trickle-ice-sdpfrag");
			return http::svr::NextHandler::DoNotCall;
		}

		auto session_url = request->GetParsedUri();
		if (session_url == nullptr || session_url->File().IsEmpty())
		{
			logte("Could not get the session id from url: %s", request->GetUri().CStr());
			SetErrorResponse(response, http::StatusCode::BadRequest, "Invalid WHEP session URL");
			return http::svr::NextHandler::DoNotCall;
		}

		ov::String sdpfrag;
		if (auto data = request->GetRequestBody(); data != nullptr)
		{
			sdpfrag = data->ToString();
		}

		logtd("WHEP PATCH: %s", sdpfrag.CStr());

		// The ETag is sent quoted; compare the bare value
		auto if_match = request->GetHeader("If-Match").Trim();
		if (if_match.GetLength() >= 2 && if_match.HasPrefix("\"") && if_match.HasSuffix("\""))
		{
			if_match = if_match.Substring(1, if_match.GetLength() - 2);
		}

		auto answer = observer->OnWhepPatch(request, session_url->File(), if_match, FindSdpAttribute(sdpfrag, "ice-ufrag"));

		if (answer.stream_id != 0)
		{
			if (auto timing = exchange->GetTimingContext(); timing != nullptr)
			{
				auto label = ov::String::FormatString("%s/%s/%s", answer.vhost_name.CStr(), answer.app_name.CStr(), answer.stream_name.CStr());
				timing->SetStream(answer.stream_id, label.CStr());
			}
		}

		if (answer.status_code != http::StatusCode::NoContent)
		{
			SetErrorResponse(response, answer.status_code, answer.error_message);
			return http::svr::NextHandler::DoNotCall;
		}

		SetupCors(answer.vhost_name, answer.app_name, request, response, SESSION_METHODS);
		response->SetStatusCode(http::StatusCode::NoContent);

		return http::svr::NextHandler::DoNotCall;
	});

	return interceptor;
}
