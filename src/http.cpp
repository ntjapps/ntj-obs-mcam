#include "http.hpp"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mcam {

// ------------------------------------------------------------------- parsing

static bool iequals_prefix(const std::string &line, const char *name, size_t &value_pos)
{
	size_t n = std::strlen(name);
	if (line.size() < n + 1)
		return false;
	for (size_t i = 0; i < n; i++) {
		char a = line[i];
		char b = name[i];
		if (a >= 'A' && a <= 'Z')
			a = static_cast<char>(a - 'A' + 'a');
		if (a != b)
			return false;
	}
	if (line[n] != ':')
		return false;
	value_pos = n + 1;
	return true;
}

static std::string trim(const std::string &s)
{
	size_t b = 0, e = s.size();
	while (b < e && (s[b] == ' ' || s[b] == '\t'))
		b++;
	while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t'))
		e--;
	return s.substr(b, e - b);
}

HeadParse parse_response_head(const std::string &buf, ResponseHead &out)
{
	size_t end = buf.find("\r\n\r\n");
	if (end == std::string::npos)
		return buf.size() > kMaxHeadSize ? HeadParse::Bad : HeadParse::NeedMore;
	if (end + 4 > kMaxHeadSize)
		return HeadParse::Bad;

	ResponseHead h;
	h.head_size = end + 4;

	size_t line_end = buf.find("\r\n");
	std::string status_line = buf.substr(0, line_end);
	if (status_line.size() < 12 || (status_line.compare(0, 9, "HTTP/1.1 ") != 0 && status_line.compare(0, 9, "HTTP/1.0 ") != 0))
		return HeadParse::Bad;
	for (int i = 9; i < 12; i++) {
		if (status_line[i] < '0' || status_line[i] > '9')
			return HeadParse::Bad;
	}
	if (status_line.size() > 12 && status_line[12] != ' ')
		return HeadParse::Bad;
	h.status = (status_line[9] - '0') * 100 + (status_line[10] - '0') * 10 + (status_line[11] - '0');

	size_t pos = line_end + 2;
	while (pos < end + 2) {
		size_t next = buf.find("\r\n", pos);
		if (next == std::string::npos || next > end)
			break;
		std::string line = buf.substr(pos, next - pos);
		pos = next + 2;
		if (line.empty())
			break;

		size_t vp = 0;
		if (iequals_prefix(line, "transfer-encoding", vp))
			return HeadParse::Bad;
		if (iequals_prefix(line, "content-length", vp)) {
			std::string v = trim(line.substr(vp));
			if (v.empty() || v.size() > 12)
				return HeadParse::Bad;
			size_t len = 0;
			for (char c : v) {
				if (c < '0' || c > '9')
					return HeadParse::Bad;
				len = len * 10 + static_cast<size_t>(c - '0');
			}
			if (h.has_length && h.content_length != len)
				return HeadParse::Bad;
			h.has_length = true;
			h.content_length = len;
		}
	}

	out = h;
	return HeadParse::Ok;
}

// ------------------------------------------------------------------- sockets

#ifdef _WIN32
using sock_t = SOCKET;
static const sock_t kBadSock = INVALID_SOCKET;

static void ensure_net()
{
	static const bool once = [] {
		WSADATA d;
		return WSAStartup(MAKEWORD(2, 2), &d) == 0;
	}();
	(void)once;
}
static void close_sock(sock_t s) { closesocket(s); }
static bool set_nonblocking(sock_t s)
{
	u_long mode = 1;
	return ioctlsocket(s, FIONBIO, &mode) == 0;
}
static bool would_block()
{
	int e = WSAGetLastError();
	return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
}
// select() because WSAPoll reports a refused connect late on older Windows.
static bool wait_slice(sock_t s, bool write, int ms)
{
	fd_set set, err;
	FD_ZERO(&set);
	FD_ZERO(&err);
	FD_SET(s, &set);
	FD_SET(s, &err);
	timeval tv;
	tv.tv_sec = ms / 1000;
	tv.tv_usec = (ms % 1000) * 1000;
	int r = write ? select(0, nullptr, &set, &err, &tv) : select(0, &set, nullptr, &err, &tv);
	return r > 0;
}
static int send_flags() { return 0; }
#else
using sock_t = int;
static const sock_t kBadSock = -1;

static void ensure_net() {}
static void close_sock(sock_t s) { close(s); }
static bool set_nonblocking(sock_t s)
{
	int fl = fcntl(s, F_GETFL, 0);
	return fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
}
static bool would_block()
{
	return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS || errno == EINTR;
}
static bool wait_slice(sock_t s, bool write, int ms)
{
	pollfd p;
	p.fd = s;
	p.events = write ? POLLOUT : POLLIN;
	p.revents = 0;
	return poll(&p, 1, ms) > 0;
}
static int send_flags()
{
#ifdef MSG_NOSIGNAL
	return MSG_NOSIGNAL;
#else
	return 0;
#endif
}
#endif

using Clock = std::chrono::steady_clock;

static int64_t ms_until(Clock::time_point t)
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(t - Clock::now()).count();
}

// Waits up to `timeout_ms`, but never past `deadline`, and looks at `stop` every 50 ms.
// Returns 1 when ready, 0 on timeout, -1 when stopped.
static int wait_ready(sock_t s, bool write, int timeout_ms, Clock::time_point deadline, const std::atomic<bool> &stop)
{
	auto limit = Clock::now() + std::chrono::milliseconds(timeout_ms);
	if (deadline < limit)
		limit = deadline;
	for (;;) {
		if (stop.load())
			return -1;
		int64_t left = ms_until(limit);
		if (left <= 0)
			return 0;
		int slice = left < 50 ? static_cast<int>(left) : 50;
		if (wait_slice(s, write, slice))
			return 1;
	}
}

std::optional<std::string> resolve_ipv4(const std::string &host)
{
	ensure_net();
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *list = nullptr;
	if (getaddrinfo(host.c_str(), nullptr, &hints, &list) != 0 || !list)
		return std::nullopt;
	std::optional<std::string> out;
	for (addrinfo *ai = list; ai; ai = ai->ai_next) {
		if (ai->ai_family != AF_INET)
			continue;
		char text[64];
		const sockaddr_in *sin = reinterpret_cast<const sockaddr_in *>(ai->ai_addr);
		if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text))) {
			out = std::string(text);
			break;
		}
	}
	freeaddrinfo(list);
	return out;
}

static sock_t connect_to(const std::string &host, int port, const HttpLimits &lim, Clock::time_point deadline,
			 const std::atomic<bool> &stop, std::string &error)
{
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *list = nullptr;
	std::string port_text = std::to_string(port);
	if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &list) != 0 || !list) {
		error = "cannot resolve address";
		return kBadSock;
	}

	auto connect_deadline = Clock::now() + std::chrono::milliseconds(lim.connect_timeout_ms);
	if (deadline < connect_deadline)
		connect_deadline = deadline;

	sock_t result = kBadSock;
	error = "cannot connect";
	for (addrinfo *ai = list; ai && result == kBadSock; ai = ai->ai_next) {
		if (stop.load()) {
			error = "stopped";
			break;
		}
		sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s == kBadSock)
			continue;
		if (!set_nonblocking(s)) {
			close_sock(s);
			continue;
		}
		int rc = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
		bool connected = rc == 0;
		if (rc != 0 && would_block()) {
			int w = wait_ready(s, true, lim.connect_timeout_ms, connect_deadline, stop);
			if (w == 1) {
				int err = 0;
#ifdef _WIN32
				int len = sizeof(err);
				getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&err), &len);
#else
				socklen_t len = sizeof(err);
				getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
#endif
				connected = err == 0;
			} else if (w < 0) {
				error = "stopped";
			} else {
				error = "connect timed out";
			}
		}
		if (connected)
			result = s;
		else
			close_sock(s);
	}
	freeaddrinfo(list);
	return result;
}

HttpResult http_post(const std::string &connect_host, int port, const std::string &host_header,
		     const std::string &path, const std::string &content_type, const std::string &body,
		     const HttpLimits &lim, const std::atomic<bool> &stop, const std::string &extra_headers)
{
	HttpResult res;
	ensure_net();
	auto deadline = Clock::now() + std::chrono::milliseconds(lim.total_timeout_ms);

	sock_t s = connect_to(connect_host, port, lim, deadline, stop, res.error);
	if (s == kBadSock)
		return res;

	std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + host_header + "\r\nContent-Type: " + content_type +
			  "\r\nContent-Length: " + std::to_string(body.size()) +
			  "\r\n" + extra_headers + "Accept: application/json\r\nUser-Agent: ntj-obs-mcam\r\nConnection: close\r\n\r\n" + body;

	size_t sent = 0;
	while (sent < req.size()) {
		int w = wait_ready(s, true, lim.read_timeout_ms, deadline, stop);
		if (w != 1) {
			res.error = w < 0 ? "stopped" : "send timed out";
			close_sock(s);
			return res;
		}
		int n = static_cast<int>(send(s, req.data() + sent, static_cast<int>(req.size() - sent), send_flags()));
		if (n > 0) {
			sent += static_cast<size_t>(n);
		} else if (n == 0 || !would_block()) {
			res.error = "send failed";
			close_sock(s);
			return res;
		}
	}

	std::string buf;
	ResponseHead head;
	bool have_head = false;
	bool done = false;
	char chunk[4096];
	while (!done) {
		int w = wait_ready(s, false, lim.read_timeout_ms, deadline, stop);
		if (w != 1) {
			res.error = w < 0 ? "stopped" : "read timed out";
			close_sock(s);
			return res;
		}
		int n = static_cast<int>(recv(s, chunk, sizeof(chunk), 0));
		if (n < 0) {
			if (would_block())
				continue;
			res.error = "read failed";
			close_sock(s);
			return res;
		}
		if (n == 0) {
			if (!have_head) {
				res.error = "connection closed before the answer";
				close_sock(s);
				return res;
			}
			if (head.has_length && buf.size() < head.head_size + head.content_length) {
				res.error = "answer cut short";
				close_sock(s);
				return res;
			}
			done = true;
			break;
		}
		buf.append(chunk, static_cast<size_t>(n));
		if (buf.size() > lim.max_response) {
			res.error = "answer too large";
			close_sock(s);
			return res;
		}
		if (!have_head) {
			HeadParse p = parse_response_head(buf, head);
			if (p == HeadParse::Bad) {
				res.error = "bad answer head";
				close_sock(s);
				return res;
			}
			if (p == HeadParse::Ok) {
				have_head = true;
				if (head.has_length && head.head_size + head.content_length > lim.max_response) {
					res.error = "answer too large";
					close_sock(s);
					return res;
				}
			}
		}
		if (have_head && head.has_length && buf.size() >= head.head_size + head.content_length)
			done = true;
	}
	close_sock(s);

	res.ok = true;
	res.status = head.status;
	size_t len = head.has_length ? head.content_length : buf.size() - head.head_size;
	res.body = buf.substr(head.head_size, len);
	return res;
}

bool tcp_reachable(const std::string &connect_host, int port, int timeout_ms, const std::atomic<bool> &stop)
{
	ensure_net();
	HttpLimits lim;
	lim.connect_timeout_ms = timeout_ms;
	std::string error;
	sock_t s = connect_to(connect_host, port, lim, Clock::now() + std::chrono::milliseconds(timeout_ms), stop, error);
	if (s == kBadSock)
		return false;
	close_sock(s);
	return true;
}

} // namespace mcam
