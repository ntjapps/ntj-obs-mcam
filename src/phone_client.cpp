#include "phone_client.hpp"

#include "http.hpp"

namespace mcam {

FetchResult fetch_receiver(const Settings &settings, const PhoneAddress &address, const std::atomic<bool> &stop)
{
	FetchResult out;
	out.failure = Failure::Unreachable;

	std::string body = "{\"srtPort\":" + std::to_string(settings.srt_port) + ",\"tally\":\"" +
			   tally_code(settings.tally) + "\"}";
	HttpResult http = http_post(address.host, address.port, address.authority(), "/api/receiver",
				    "application/json", body, HttpLimits(), stop);
	if (!http.ok) {
		out.error = http.error;
		return out;
	}
	if (http.status != 200) {
		out.failure = Failure::Refused;
		out.error = "HTTP status " + std::to_string(http.status);
		return out;
	}

	ValidationResult v = parse_status_json(http.body);
	out.failure = v.failure;
	out.status = v.status;
	if (v.failure != Failure::None)
		out.error = "answer refused";
	return out;
}

} // namespace mcam
