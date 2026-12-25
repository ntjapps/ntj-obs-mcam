// The few socket calls that Windows, Linux and macOS do differently. For .cpp files only: it brings in the system headers.
#pragma once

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

#ifdef _WIN32
using sock_t = SOCKET;
static const sock_t kBadSock = INVALID_SOCKET;

inline void ensure_net()
{
	static const bool once = [] {
		WSADATA d;
		return WSAStartup(MAKEWORD(2, 2), &d) == 0;
	}();
	(void)once;
}
inline void close_sock(sock_t s) { closesocket(s); }
inline void no_sigpipe(sock_t) {}
inline int send_flags() { return 0; }
inline int last_net_error() { return WSAGetLastError(); }
inline bool set_nonblocking(sock_t s)
{
	u_long mode = 1;
	return ioctlsocket(s, FIONBIO, &mode) == 0;
}
inline bool would_block()
{
	int e = WSAGetLastError();
	return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
}
#else
using sock_t = int;
static const sock_t kBadSock = -1;

inline void ensure_net() {}
inline void close_sock(sock_t s) { close(s); }
// Sending to a peer that has gone gives an error, not the signal SIGPIPE, which ends a program that does not expect it. macOS
// has an option of the socket for that, Linux a flag for each send.
#ifdef __APPLE__
inline void no_sigpipe(sock_t s)
{
	const int on = 1;
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
}
inline int send_flags() { return 0; }
#else
inline void no_sigpipe(sock_t) {}
inline int send_flags() { return MSG_NOSIGNAL; }
#endif
inline int last_net_error() { return errno; }
inline bool set_nonblocking(sock_t s)
{
	int fl = fcntl(s, F_GETFL, 0);
	return fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
}
inline bool would_block()
{
	return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS || errno == EINTR;
}
#endif

// True when something can be read or written, or the connection has failed; looks once with a time of 0.
#ifdef _WIN32
// select() because WSAPoll reports a refused connect late on older Windows. A refused connect shows only in the last set.
inline bool wait_socket(sock_t s, bool write, int ms)
{
	fd_set set, failed;
	FD_ZERO(&set);
	FD_ZERO(&failed);
	FD_SET(s, &set);
	FD_SET(s, &failed);
	timeval tv;
	tv.tv_sec = ms / 1000;
	tv.tv_usec = (ms % 1000) * 1000;
	return select(0, write ? nullptr : &set, write ? &set : nullptr, &failed, &tv) > 0;
}
#else
inline bool wait_socket(sock_t s, bool write, int ms)
{
	pollfd p;
	p.fd = s;
	p.events = write ? POLLOUT : POLLIN;
	p.revents = 0;
	return poll(&p, 1, ms) > 0;
}
#endif

// The other side is there, but nobody listens at that port.
inline bool is_refused(int error)
{
#ifdef _WIN32
	return error == WSAECONNREFUSED;
#else
	return error == ECONNREFUSED;
#endif
}

// No way to the other side. On macOS that is also the answer to a program that may not use the local network.
inline bool is_no_route(int error)
{
#ifdef _WIN32
	return error == WSAEHOSTUNREACH || error == WSAENETUNREACH;
#else
	return error == EHOSTUNREACH || error == ENETUNREACH;
#endif
}

} // namespace mcam
