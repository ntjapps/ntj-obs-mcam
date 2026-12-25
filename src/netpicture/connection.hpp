// One TCP connection that never waits long without looking whether it is still wanted. No libobs calls in here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace ntj::net {

// True when the caller is to stop waiting. Asked about every 100 ms, from the calling thread.
using Interrupted = std::function<bool()>;

class Connection {
public:
	Connection() = default;
	~Connection() { close(); }
	Connection(const Connection &) = delete;
	Connection &operator=(const Connection &) = delete;

	// NoRoute: the system has no way there, or does not let this program use it.
	enum class Opened { Yes, Refused, NoRoute, NoAnswer, Interrupted };
	// numeric_host: an IPv4 or IPv6 address without brackets, so that nothing has to be looked up.
	Opened open(const std::string &numeric_host, int port, int timeout_ms, const Interrupted &interrupted);
	void close();

	enum class Ready { Yes, No, Interrupted };
	// Waits until something can be read, or the other side has closed. Looks once even with a time of 0.
	Ready wait_readable(int timeout_ms, const Interrupted &interrupted);
	// Bytes read; 0: nothing there after all; -1: closed or broken.
	int read(uint8_t *to, size_t size);
	bool send_all(const std::string &data, int timeout_ms, const Interrupted &interrupted);

private:
	Ready wait(bool write, int timeout_ms, const Interrupted &interrupted);

	intptr_t socket_ = -1; // the same value as Windows' INVALID_SOCKET
};

} // namespace ntj::net
