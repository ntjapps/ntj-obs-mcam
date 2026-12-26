// A sender of network pictures (docs/network-picture.md) for the tests, on 127.0.0.1. It does what it is told, also
// what no good sender does. POSIX sockets, one connection at a time.
#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/net.hpp"
#include "../src/netpicture/png.hpp"
#include "../src/netpicture/protocol.hpp"

struct Rgba {
	uint8_t r = 0, g = 0, b = 0, a = 0; // straight alpha
	bool operator==(const Rgba &o) const { return r == o.r && g == o.g && b == o.b && a == o.a; }
};

inline void put_be32(std::string &s, uint32_t v)
{
	for (int i = 3; i >= 0; i--)
		s += static_cast<char>(v >> (8 * i));
}

inline std::string png_chunk(const std::string &type, const std::string &body)
{
	std::string s;
	put_be32(s, static_cast<uint32_t>(body.size()));
	const std::string checked = type + body;
	s += checked;
	put_be32(s, ntj::net::crc32(reinterpret_cast<const uint8_t *>(checked.data()), checked.size()));
	return s;
}

inline std::string png_head(uint32_t w, uint32_t h, int depth = 8, int color = 6, int interlace = 0)
{
	std::string s;
	put_be32(s, w);
	put_be32(s, h);
	s += static_cast<char>(depth);
	s += static_cast<char>(color);
	s += std::string(2, '\0');
	s += static_cast<char>(interlace);
	return png_chunk("IHDR", s);
}

inline const std::string kPngSignature("\x89PNG\r\n\x1a\n", 8);

// Without compression, so that the test needs no library. Compressed ones come from tests/make_png_cases.py.
inline std::string stored_zlib(const std::string &raw)
{
	std::string s("\x78\x01", 2);
	size_t pos = 0;
	do {
		const size_t n = std::min<size_t>(65535, raw.size() - pos);
		s += static_cast<char>(pos + n == raw.size());
		s += static_cast<char>(n);
		s += static_cast<char>(n >> 8);
		s += static_cast<char>(~n);
		s += static_cast<char>(~n >> 8);
		s.append(raw, pos, n);
		pos += n;
	} while (pos < raw.size());
	return s + std::string(4, '\0'); // the check sum is not looked at
}

inline std::string make_png(uint32_t w, uint32_t h, const std::function<Rgba(uint32_t, uint32_t)> &pixel)
{
	std::string raw;
	for (uint32_t y = 0; y < h; y++) {
		raw += '\0';
		for (uint32_t x = 0; x < w; x++) {
			const Rgba p = pixel(x, y);
			raw.append({static_cast<char>(p.r), static_cast<char>(p.g), static_cast<char>(p.b), static_cast<char>(p.a)});
		}
	}
	return kPngSignature + png_head(w, h) + png_chunk("IDAT", stored_zlib(raw)) + png_chunk("IEND", "");
}

inline std::string picture_message(uint32_t number, bool whole, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const std::string &png,
				   uint32_t version = 1)
{
	std::string s = "RVPW";
	const auto le16 = [&](uint32_t v) {
		s += static_cast<char>(v);
		s += static_cast<char>(v >> 8);
	};
	le16(version);
	le16(whole ? 1 : 0);
	le16(number);
	le16(number >> 16);
	for (uint32_t v : {x, y, w, h})
		le16(v);
	return s + png;
}

inline std::string server_frame(int op, const std::string &payload, bool fin = true)
{
	std::string s;
	s += static_cast<char>((fin ? 0x80 : 0) | op);
	if (payload.size() < 126) {
		s += static_cast<char>(payload.size());
	} else if (payload.size() < 65536) {
		s += static_cast<char>(126);
		s += static_cast<char>(payload.size() >> 8);
		s += static_cast<char>(payload.size());
	} else {
		s += static_cast<char>(127);
		put_be32(s, 0);
		put_be32(s, static_cast<uint32_t>(payload.size()));
	}
	return s + payload;
}

class FakeSender {
public:
	enum class Mode {
		Good,
		NoAnswer,  // takes the connection and says nothing
		WrongKey,  // an answer to another key
		Nonsense,  // no HTTP
		HangUp,    // closes without an answer
	};
	std::atomic<Mode> mode{Mode::Good};
	std::atomic<int> refuse{0};         // answer with this HTTP status
	std::atomic<bool> signs{true};      // "alive" and a ping, five times a second
	std::atomic<int> connections{0};    // that were taken
	std::atomic<int> receivers{0};      // that were let in
	std::atomic<int> pongs{0};
	std::atomic<bool> connected{false};
	std::atomic<bool> unmasked{false}; // the receiver broke the rules

	// Called on the sender's thread, right after a receiver was let in.
	void on_receiver(std::function<void()> f)
	{
		std::lock_guard<std::mutex> lk(m_);
		on_receiver_ = std::move(f);
	}

	FakeSender() { listen_again(); }
	// At the same address as another one, for a second receiver: whoever has none yet takes the next.
	explicit FakeSender(const FakeSender &beside) : listener_(::dup(beside.listener_)), port_(beside.port_), thread_([this] { serve(); }) {}
	~FakeSender() { stop_listening(); }

	int port() const { return port_; }
	std::string address(const std::string &path = "/any/kept-to-itself/live") const
	{
		return "ws://127.0.0.1:" + std::to_string(port_) + path;
	}

	void stop_listening()
	{
		stop_ = true;
		if (thread_.joinable())
			thread_.join();
		if (listener_ >= 0)
			::close(listener_);
		listener_ = -1;
	}
	// On the same port as before.
	bool listen_again()
	{
		listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
		const int on = 1;
		setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
		sockaddr_in a = {};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(static_cast<uint16_t>(port_));
		if (bind(listener_, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || listen(listener_, 8) != 0 ||
		    fcntl(listener_, F_SETFL, O_NONBLOCK) != 0) // two may wait for the same receiver
			return false;
		socklen_t n = sizeof(a);
		getsockname(listener_, reinterpret_cast<sockaddr *>(&a), &n);
		port_ = ntohs(a.sin_port);
		stop_ = false;
		thread_ = std::thread([this] { serve(); });
		return true;
	}

	bool send_raw(const std::string &bytes)
	{
		std::lock_guard<std::mutex> lk(send_mx_);
		size_t sent = 0;
		while (connected && sent < bytes.size()) {
			const auto n = ::send(peer_, bytes.data() + sent, bytes.size() - sent, mcam::send_flags() | MSG_DONTWAIT);
			if (n > 0) {
				sent += static_cast<size_t>(n);
			} else {
				pollfd p = {peer_, POLLOUT, 0};
				if (poll(&p, 1, 3000) <= 0 || (p.revents & (POLLERR | POLLHUP)))
					return false;
			}
		}
		return sent == bytes.size();
	}
	bool text(const std::string &t) { return send_raw(server_frame(1, t)); }
	bool hello(uint32_t w, uint32_t h)
	{
		return text("{\"hello\":1,\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) + "}");
	}
	bool picture(uint32_t number, bool whole, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const std::function<Rgba(uint32_t, uint32_t)> &p)
	{
		return send_raw(server_frame(2, picture_message(number, whole, x, y, w, h, make_png(w, h, p))));
	}
	bool filled(uint32_t number, bool whole, uint32_t x, uint32_t y, uint32_t w, uint32_t h, Rgba c)
	{
		return picture(number, whole, x, y, w, h, [c](uint32_t, uint32_t) { return c; });
	}
	// Without a goodbye.
	void drop() { drop_ = true; }

	std::string request()
	{
		std::lock_guard<std::mutex> lk(m_);
		return request_;
	}
	std::vector<std::string> said()
	{
		std::lock_guard<std::mutex> lk(m_);
		return said_;
	}
	bool was_shown(uint32_t number)
	{
		for (const std::string &s : said())
			if (s == "{\"shown\":" + std::to_string(number) + "}")
				return true;
		return false;
	}

private:
	void serve()
	{
		while (!stop_) {
			pollfd p = {listener_, POLLIN, 0};
			if (poll(&p, 1, 20) <= 0)
				continue;
			const int peer = accept(listener_, nullptr, nullptr);
			if (peer < 0)
				continue;
			mcam::no_sigpipe(peer);
			connections++;
			drop_ = false;
			talk(peer);
			{
				std::lock_guard<std::mutex> lk(send_mx_);
				connected = false;
				::close(peer);
			}
		}
	}

	bool wait_for(int peer)
	{
		pollfd p = {peer, POLLIN, 0};
		return poll(&p, 1, 10) > 0;
	}

	void talk(int peer)
	{
		std::string head;
		while (head.find("\r\n\r\n") == std::string::npos) {
			if (stop_ || drop_)
				return;
			char c[1024];
			if (!wait_for(peer))
				continue;
			const auto n = recv(peer, c, sizeof(c), 0);
			if (n <= 0)
				return;
			head.append(c, static_cast<size_t>(n));
		}
		{
			std::lock_guard<std::mutex> lk(m_);
			request_ = head;
			said_.clear();
		}
		std::string answer;
		if (mode == Mode::HangUp)
			return;
		if (mode == Mode::NoAnswer) {
			while (!stop_ && !drop_ && !closed(peer))
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return;
		}
		if (mode == Mode::Nonsense) {
			answer = "220 mail.example ESMTP\r\n\r\n";
		} else if (refuse) {
			answer = "HTTP/1.1 " + std::to_string(refuse) + " No\r\ncontent-length: 0\r\n\r\n";
		} else {
			const std::string name = "Sec-WebSocket-Key: ";
			const size_t at = head.find(name) + name.size();
			const std::string key = mode == Mode::WrongKey ? "x" : head.substr(at, head.find("\r\n", at) - at);
			answer = "HTTP/1.1 101 Switching Protocols\r\nconnection: upgrade\r\nupgrade: websocket\r\nsec-websocket-accept: " +
				 ntj::net::accept_for(key) + "\r\n\r\n";
		}
		if (::send(peer, answer.data(), answer.size(), mcam::send_flags()) != static_cast<ssize_t>(answer.size()) || refuse ||
		    mode == Mode::Nonsense)
			return;
		peer_ = peer;
		connected = true;
		std::function<void()> greet;
		{
			std::lock_guard<std::mutex> lk(m_);
			greet = on_receiver_;
		}
		if (greet)
			greet();
		receivers++;
		std::string in;
		int alive = 0;
		auto next = std::chrono::steady_clock::now();
		while (!stop_ && !drop_) {
			if (signs && std::chrono::steady_clock::now() >= next) {
				next = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
				if (!send_raw(server_frame(1, "{\"alive\":" + std::to_string(++alive) + "}") + server_frame(9, "")))
					return;
			}
			if (!wait_for(peer))
				continue;
			char c[4096];
			const auto n = recv(peer, c, sizeof(c), 0);
			if (n <= 0)
				return;
			in.append(c, static_cast<size_t>(n));
			while (take_frame(in)) {
			}
		}
	}

	bool closed(int peer)
	{
		char c;
		return wait_for(peer) && recv(peer, &c, 1, MSG_PEEK) <= 0;
	}

	bool take_frame(std::string &in)
	{
		if (in.size() < 6)
			return false;
		const int op = in[0] & 15;
		size_t length = in[1] & 127, at = 2;
		if (!(in[1] & 0x80))
			unmasked = true;
		if (length == 126) {
			length = static_cast<size_t>(static_cast<uint8_t>(in[2]) << 8 | static_cast<uint8_t>(in[3]));
			at = 4;
		}
		if (in.size() < at + 4 + length)
			return false;
		std::string payload = in.substr(at + 4, length);
		for (size_t i = 0; i < length; i++)
			payload[i] = static_cast<char>(payload[i] ^ in[at + (i & 3)]);
		in.erase(0, at + 4 + length);
		if (op == 10)
			pongs++;
		if (op == 1) {
			std::lock_guard<std::mutex> lk(m_);
			said_.push_back(payload);
		}
		return true;
	}

	int listener_ = -1;
	std::atomic<int> peer_{-1};
	int port_ = 0;
	std::atomic<bool> stop_{false}, drop_{false};
	std::mutex m_, send_mx_;
	std::string request_;
	std::function<void()> on_receiver_;
	std::vector<std::string> said_;
	std::thread thread_; // last, for it uses the others
};

// The start of a deflate block that ends at once: 10 bits, `count` times, and never the last one.
inline std::string empty_blocks(size_t count)
{
	std::string s;
	uint32_t held = 0;
	int bits = 0;
	for (size_t i = 0; i < count; i++) {
		held |= 2u << bits; // not the last, fixed codes, end of the block
		for (bits += 10; bits >= 8; bits -= 8, held >>= 8)
			s += static_cast<char>(held);
	}
	return bits ? s + static_cast<char>(held) : s;
}
