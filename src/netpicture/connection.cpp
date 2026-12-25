#include "connection.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "net.hpp"

#ifndef _WIN32
#include <netinet/tcp.h>
#endif

namespace ntj::net {

namespace {

constexpr int kSliceMs = 100;

mcam::sock_t of(intptr_t socket)
{
	return static_cast<mcam::sock_t>(socket);
}

} // namespace

void Connection::close()
{
	if (socket_ != -1)
		mcam::close_sock(of(socket_));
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
		if (mcam::wait_socket(of(socket_), write, static_cast<int>(std::clamp<int64_t>(left, 0, kSliceMs))))
			return Ready::Yes;
		if (left <= 0)
			return Ready::No;
	}
}

Connection::Opened Connection::open(const std::string &numeric_host, int port, int timeout_ms, const Interrupted &interrupted)
{
	close();
	mcam::ensure_net();
	addrinfo hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICHOST;
	addrinfo *found = nullptr;
	if (getaddrinfo(numeric_host.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found)
		return Opened::NoAnswer;
	socket_ = static_cast<intptr_t>(::socket(found->ai_family, found->ai_socktype, found->ai_protocol));
	Opened result = Opened::NoAnswer;
	if (socket_ != -1 && mcam::set_nonblocking(of(socket_))) {
		const mcam::sock_t s = of(socket_);
		mcam::no_sigpipe(s);
		const int on = 1;
		// The short answers to pictures and pings go out at once.
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof(on));
		int error = 0;
		if (connect(s, found->ai_addr, static_cast<socklen_t>(found->ai_addrlen)) != 0) {
			error = mcam::last_net_error();
			if (mcam::would_block()) {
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
		else if (mcam::is_refused(error))
			result = Opened::Refused;
		else if (mcam::is_no_route(error))
			result = Opened::NoRoute;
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
	const auto n = recv(of(socket_), reinterpret_cast<char *>(to), static_cast<int>(size), 0);
	if (n > 0)
		return static_cast<int>(n);
	return n < 0 && mcam::would_block() ? 0 : -1;
}

bool Connection::send_all(const std::string &data, int timeout_ms, const Interrupted &interrupted)
{
	size_t sent = 0;
	while (sent < data.size()) {
		const auto n = send(of(socket_), data.data() + sent, static_cast<int>(data.size() - sent), mcam::send_flags());
		if (n > 0)
			sent += static_cast<size_t>(n);
		else if (n == 0 || !mcam::would_block() || wait(true, timeout_ms, interrupted) != Ready::Yes)
			return false;
	}
	return true;
}

} // namespace ntj::net
