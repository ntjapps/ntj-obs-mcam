#include "phone_client.hpp"

#include "http.hpp"

namespace mcam {

FetchResult fetch_receiver(const Settings &settings, const PhoneAddress &address, const std::atomic<bool> &stop)
{
	FetchResult out;
	out.failure = Failure::Unreachable;

	HttpResult http = http_post(address.host, address.port, address.authority(), "/api/receiver",
				    "application/json", receiver_body(settings), HttpLimits(), stop);
	if (!http.ok) {
		out.error = http.error;
#ifdef __APPLE__
		if (http.no_route)
			out.failure = Failure::NotAllowed;
#endif
		return out;
	}
	if (http.status != 200) {
		out.failure = Failure::Refused;
		out.error = "HTTP status " + std::to_string(http.status);
		return out;
	}

	ValidationResult v = parse_status_json(http.body);
	expect_phone(v, settings.phone_id);
	out.failure = v.failure;
	out.status = v.status;
	if (v.failure != Failure::None)
		out.error = v.failure == Failure::OtherPhone ? "the id is not that of the chosen phone" : "answer refused";
	return out;
}

} // namespace mcam
