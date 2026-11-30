//==============================================================================
//
//  OvenMediaEngine
//
//  WHEP (WebRTC-HTTP Egress Protocol) support - ssysm fork
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <modules/http/server/http_server.h>
#include <modules/sdp/session_description.h>

// Receives the WHEP requests that WhepServer parsed and validated.
//
// A WHEP session is addressed by an opaque session id the observer issues in `OnWhepOffer()`;
// the server then puts it in the `Location` header and passes it back in `OnWhepPatch()` and `OnWhepDelete()`.
class WhepObserver : public ov::EnableSharedFromThis<WhepObserver>
{
public:
	struct Answer
	{
		Answer() = default;

		Answer(http::StatusCode status_code, const ov::String &error_message = "")
			: status_code(status_code),
			  error_message(error_message)
		{
		}

		// 201 Created (offer), 204 No Content (patch) or 200 OK (delete) if successful
		http::StatusCode status_code = http::StatusCode::InternalServerError;
		ov::String error_message;

		ov::String session_id;
		ov::String entity_tag;
		std::shared_ptr<const SessionDescription> sdp;

		// Used to set up CORS and request timing labels
		ov::String vhost_name;
		ov::String app_name;
		ov::String stream_name;
		uint32_t stream_id = 0;
	};

	// The client sent an SDP offer (POST)
	virtual Answer OnWhepOffer(const std::shared_ptr<const http::svr::HttpRequest> &request,
							   const std::shared_ptr<const SessionDescription> &offer_sdp) = 0;

	// The client sent a trickle ICE or ICE restart request (PATCH, application/trickle-ice-sdpfrag)
	// `ice_ufrag` is the ice-ufrag of the SDP fragment, empty if the fragment has none
	virtual Answer OnWhepPatch(const std::shared_ptr<const http::svr::HttpRequest> &request,
							   const ov::String &session_id,
							   const ov::String &if_match,
							   const ov::String &ice_ufrag) = 0;

	// The client tore down the session (DELETE)
	virtual Answer OnWhepDelete(const std::shared_ptr<const http::svr::HttpRequest> &request,
								const ov::String &session_id) = 0;
};
