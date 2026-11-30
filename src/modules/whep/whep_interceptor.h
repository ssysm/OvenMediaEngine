//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#pragma once

#include <modules/http/server/http_default_interceptor.h>

// Handles the requests to the WHEP endpoint and the WHEP session URLs:
//
//   POST    http(s)://<host>:<port>/<app>/<stream>[/<playlist>]?direction=whep   (endpoint)
//   PATCH   http(s)://<host>:<port>/<app>/<stream>/<session id>?direction=whep   (session)
//   DELETE  http(s)://<host>:<port>/<app>/<stream>/<session id>?direction=whep   (session)
//   OPTIONS any of the above
//
// It shares the port with the WebRTC signalling server, which only takes WebSocket upgrades
class WhepInterceptor : public http::svr::DefaultInterceptor
{
protected:
	bool IsInterceptorForRequest(const std::shared_ptr<const http::svr::HttpExchange> &exchange) override
	{
		auto request = exchange->GetRequest();
		auto uri	 = request->GetParsedUri();
		if (uri == nullptr)
		{
			return false;
		}

		switch (request->GetMethod())
		{
			case http::Method::Post:
			case http::Method::Delete:
			case http::Method::Patch:
			case http::Method::Options:
				return uri->GetQueryValue("direction") == "whep";

			default:
				return false;
		}
	}

	bool IsCacheable() const override
	{
		return false;
	}
};
