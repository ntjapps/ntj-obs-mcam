#include "connection.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace ntj::net {

namespace {

constexpr int kSliceMs = 100;

#ifdef _WIN32
using Socket = SOCKET;
void ensure_net()
{
	static const bool once = [] {
		WSADATA d;
		return WSAStartup(MAKEWORD(2, 2), &d) == 0;
	}();
	(void)once;
}
bool set_nonblocking(Socket s)
{
	u_long mode = 1;
	return ioctlsocket(s, FIONBIO, &mode) == 0;
}
int last_error() { return WSAGetLastError(); }
bool would_block(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR; }
bool is_refusal(int e) { return e == WSAECONNREFUSED; }
bool wait_once(Socket s, bool write, int ms)
{
	fd_set set, failed;
	FD_ZERO(&set);
	FD_ZERO(&failed);
	FD_SET(s, &set);
	FD_SET(s, &failed); // a connection that is refused shows only here
	timeval tv = {ms / 1000, (ms % 1000) * 1000};
	return select(0, write ? nullptr : &set, write ? &set : nullptr, &failed, &tv) > 0;
}
#else
using Socket = int;
void ensure_net() {}
int closesocket(Socket s) { return ::close(s); }
bool set_nonblocking(Socket s)
{
	const int flags = fcntl(s, F_GETFL, 0);
	return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
int last_error() { return errno; }
bool would_block(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS || e == EINTR; }
bool is_refusal(int e) { return e == ECONNREFUSED; }
bool wait_once(Socket s, bool write, int ms)
{
	pollfd p = {s, static_cast<short>(write ? POLLOUT : POLLIN), 0};
	return poll(&p, 1, ms) > 0;
}
#endif

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL; // a connection that is gone must not end the program
#else
constexpr int kSendFlags = 0;
#endif

} // namespace

void Connection::close()
{
	if (socket_ != -1)
		closesocket(static_cast<Socket>(socket_));
	socket_ = -1;
}

Connection::Ready Connection::wait(bool write, int timeout_ms, const Interrupted &interrupted)
{
	using Clock = std::chrono::steady_clock;
	const auto until = Clock::now() + std::chrono::milliseconds(timeout_ms);
	for (;;) {
		if (interrupted())
			return Ready::Interrupted;
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
		if (wait_once(static_cast<Socket>(socket_), write, static_cast<int>(std::clamp<int64_t>(left, 0, kSliceMs))))
			return Ready::Yes;
		if (left <= 0)
			return Ready::No;
	}
}

Connection::Opened Connection::open(const std::string &numeric_host, int port, int timeout_ms, const Interrupted &interrupted)
{
	close();
	ensure_net();
	addrinfo hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICHOST;
	addrinfo *found = nullptr;
	if (getaddrinfo(numeric_host.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found)
		return Opened::NoAnswer;
	socket_ = static_cast<intptr_t>(::socket(found->ai_family, found->ai_socktype, found->ai_protocol));
	Opened result = Opened::NoAnswer;
	if (socket_ != -1 && set_nonblocking(static_cast<Socket>(socket_))) {
		const Socket s = static_cast<Socket>(socket_);
		const int on = 1;
		// The short answers to pictures and pings go out at once.
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof(on));
#ifdef SO_NOSIGPIPE
		setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
		int error = 0;
		if (connect(s, found->ai_addr, static_cast<socklen_t>(found->ai_addrlen)) != 0) {
			error = last_error();
			if (would_block(error)) {
				const Ready r = wait(true, timeout_ms, interrupted);
				if (r == Ready::Interrupted)
					result = Opened::Interrupted;
				socklen_t length = sizeof(error);
				error = -1;
				if (r == Ready::Yes &&
				    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &length) != 0)
					error = -1;
			}
		}
		if (error == 0)
			result = Opened::Yes;
		else if (is_refusal(error))
			result = Opened::Refused;
	}
	freeaddrinfo(found);
	if (result != Opened::Yes)
		close();
	return result;
}

Connection::Ready Connection::wait_readable(int timeout_ms, const Interrupted &interrupted)
{
	return wait(false, timeout_ms, interrupted);
}

int Connection::read(uint8_t *to, size_t size)
{
	const auto n = recv(static_cast<Socket>(socket_), reinterpret_cast<char *>(to), static_cast<int>(size), 0);
	if (n > 0)
		return static_cast<int>(n);
	return n < 0 && would_block(last_error()) ? 0 : -1;
}

bool Connection::send_all(const std::string &data, int timeout_ms, const Interrupted &interrupted)
{
	size_t sent = 0;
	while (sent < data.size()) {
		const auto n = send(static_cast<Socket>(socket_), data.data() + sent, static_cast<int>(data.size() - sent), kSendFlags);
		if (n > 0)
			sent += static_cast<size_t>(n);
		else if (n == 0 || !would_block(last_error()) || wait(true, timeout_ms, interrupted) != Ready::Yes)
			return false;
	}
	return true;
}

} // namespace ntj::net
