// Small HTTP/1.1 client over plain sockets. No libobs calls in here.
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>

namespace mcam {

struct ResponseHead {
	int status = 0;
	bool has_length = false;
	size_t content_length = 0;
	size_t head_size = 0; // bytes up to and including the empty line
};

enum class HeadParse { NeedMore, Ok, Bad };

constexpr size_t kMaxHeadSize = 8192;

// Looks at what has been received so far. Chunked bodies, a Content-Length that
// is not a plain number and two different Content-Length headers are Bad.
HeadParse parse_response_head(const std::string &buf, ResponseHead &out);

// First IPv4 address of a host name, as text; nullopt when there is none.
// Blocks until the system resolver answers and cannot be interrupted.
std::optional<std::string> resolve_ipv4(const std::string &host);

struct HttpLimits {
	int connect_timeout_ms = 1000;
	int read_timeout_ms = 1000;
	int total_timeout_ms = 3000;
	size_t max_response = 64 * 1024; // head and body together
};

struct HttpResult {
	bool ok = false; // an answer with a readable head and a complete body arrived
	bool no_route = false; // the system has no way to that address, or does not let this program use it
	int status = 0;
	std::string body;
	std::string error;
};

// connect_host has no brackets. host_header is what goes into "Host:".
// Returns early when `stop` becomes true. extra_headers are whole lines, each with its line end.
HttpResult http_post(const std::string &connect_host, int port, const std::string &host_header,
		     const std::string &path, const std::string &content_type, const std::string &body,
		     const HttpLimits &limits, const std::atomic<bool> &stop, const std::string &extra_headers = std::string());

// True when something accepts a TCP connection there. The connection is closed again at once; nothing is sent.
// no_route as in HttpResult.
bool tcp_reachable(const std::string &connect_host, int port, int timeout_ms, const std::atomic<bool> &stop, bool &no_route);

} // namespace mcam
