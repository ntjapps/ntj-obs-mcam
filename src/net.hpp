// The few socket calls that Winsock and Linux do differently. For .cpp files only: it brings in the system headers.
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

} // namespace mcam
