#include "protocol.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "decision.hpp"
#include "doctor/json.hpp"

namespace ntj::net {

namespace json = ntj::doctor::json;

namespace {

std::string lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	return s;
}

std::string trim(const std::string &s)
{
	size_t b = 0, e = s.size();
	while (b < e && static_cast<unsigned char>(s[b]) <= ' ')
		b++;
	while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ')
		e--;
	return s.substr(b, e - b);
}

Address problem(AddressProblem p)
{
	Address a;
	a.problem = p;
	return a;
}

} // namespace

// ------------------------------------------------------------------------------------------------- the address

std::string Address::authority(const std::string &numeric_host) const
{
	return (ipv6 ? "[" + numeric_host + "]" : numeric_host) + ":" + std::to_string(port);
}

Address parse_picture_address(const std::string &text)
{
	std::string t = trim(text);
	if (t.empty())
		return problem(AddressProblem::Empty);
	if (t.size() > kMaxAddress)
		return problem(AddressProblem::Unusable);
	for (char c : t)
		if (c <= ' ' || c > '~' || c == '#' || c == '\\' || c == '"' || c == '<' || c == '>')
			return problem(AddressProblem::Unusable);
	if (const size_t scheme = t.find("://"); scheme != std::string::npos) {
		const std::string s = lower(t.substr(0, scheme));
		if (s == "wss" || s == "https")
			return problem(AddressProblem::Encrypted);
		if (s != "ws" && s != "http")
			return problem(AddressProblem::Unusable);
		t.erase(0, scheme + 3);
	}
	const size_t slash = t.find_first_of("/?");
	if (slash == std::string::npos || t[slash] == '?' || slash + 1 == t.size())
		return problem(AddressProblem::Unusable); // a sender always has something behind the address
	std::string where = t.substr(0, slash);
	const size_t colon = where.rfind(':');
	if (colon == std::string::npos || (!where.empty() && where.back() == ']'))
		where += ":" + std::to_string(kDefaultPort);
	const auto parsed = mcam::parse_address(where);
	if (!parsed)
		return problem(AddressProblem::Unusable);
	Address a;
	a.problem = AddressProblem::None;
	a.host = parsed->host;
	a.ip = parsed->is_ip();
	a.ipv6 = parsed->ipv6;
	a.port = parsed->port;
	a.path = t.substr(slash);
	return a;
}

// ------------------------------------------------------------------------------------------------- the handshake

std::array<uint8_t, 20> sha1(const std::string &data)
{
	const auto rol = [](uint32_t v, int n) { return v << n | v >> (32 - n); };
	std::string m = data;
	m += static_cast<char>(0x80);
	while (m.size() % 64 != 56)
		m += '\0';
	const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
	for (int i = 7; i >= 0; i--)
		m += static_cast<char>(bits >> (8 * i));
	uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
	for (size_t block = 0; block < m.size(); block += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; i++) {
			w[i] = 0;
			for (int k = 0; k < 4; k++)
				w[i] = w[i] << 8 | static_cast<uint8_t>(m[block + static_cast<size_t>(i * 4 + k)]);
		}
		for (int i = 16; i < 80; i++)
			w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; i++) {
			const uint32_t f = i < 20 ? (b & c) | (~b & d) : i >= 40 && i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
			const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
			const uint32_t next = rol(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol(b, 30);
			b = a;
			a = next;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
	}
	std::array<uint8_t, 20> out{};
	for (size_t i = 0; i < 20; i++)
		out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
	return out;
}

std::string base64(const uint8_t *data, size_t size)
{
	static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	for (size_t i = 0; i < size; i += 3) {
		const size_t n = std::min<size_t>(3, size - i);
		const uint32_t v = static_cast<uint32_t>(data[i] << 16) | static_cast<uint32_t>(n > 1 ? data[i + 1] << 8 : 0) |
				   (n > 2 ? data[i + 2] : 0u);
		out += kDigits[v >> 18];
		out += kDigits[v >> 12 & 63];
		out += n > 1 ? kDigits[v >> 6 & 63] : '=';
		out += n > 2 ? kDigits[v & 63] : '=';
	}
	return out;
}

std::string accept_for(const std::string &key)
{
	const auto digest = sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
	return base64(digest.data(), digest.size());
}

std::string upgrade_request(const std::string &path, const std::string &authority, const std::string &key)
{
	return "GET " + path + " HTTP/1.1\r\nHost: " + authority +
	       "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
	       "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: ntj-obs-mcam\r\n\r\n";
}

bool is_upgrade(const std::string &head, const std::string &key)
{
	bool upgrade = false, connection = false, accepted = false;
	size_t pos = head.find("\r\n");
	while (pos != std::string::npos) {
		pos += 2;
		const size_t end = head.find("\r\n", pos);
		if (end == std::string::npos || end == pos)
			break;
		const std::string line = head.substr(pos, end - pos);
		pos = end;
		const size_t colon = line.find(':');
		if (colon == std::string::npos)
			return false;
		const std::string name = lower(line.substr(0, colon)), value = trim(line.substr(colon + 1));
		if (name == "upgrade")
			upgrade = lower(value) == "websocket";
		else if (name == "connection")
			connection = lower(value).find("upgrade") != std::string::npos;
		else if (name == "sec-websocket-accept")
			accepted = value == accept_for(key);
		else if (name == "sec-websocket-extensions" || name == "sec-websocket-protocol")
			return false; // none was asked for
	}
	return upgrade && connection && accepted;
}

// ------------------------------------------------------------------------------------------------- frames

std::string client_frame(Op op, const std::string &payload, uint32_t mask)
{
	std::string f;
	f += static_cast<char>(0x80 | static_cast<uint8_t>(op));
	if (payload.size() < 126) {
		f += static_cast<char>(0x80 | payload.size());
	} else {
		f += static_cast<char>(0x80 | 126);
		f += static_cast<char>(payload.size() >> 8);
		f += static_cast<char>(payload.size());
	}
	char m[4];
	for (int i = 0; i < 4; i++)
		f += m[i] = static_cast<char>(mask >> (8 * i));
	for (size_t i = 0; i < payload.size(); i++)
		f += static_cast<char>(payload[i] ^ m[i & 3]);
	return f;
}

FrameReader::Got FrameReader::head_done()
{
	const uint8_t op = head_[0] & 15;
	const int length7 = head_[1] & 127;
	fin_ = head_[0] & 0x80;
	left_ = 0;
	if (length7 < 126) {
		left_ = static_cast<uint64_t>(length7);
	} else {
		for (int i = 2; i < (length7 == 126 ? 4 : 10); i++)
			left_ = left_ << 8 | head_[i];
	}
	control_ = op >= 8;
	if (control_) {
		if ((op != 8 && op != 9 && op != 10) || !fin_ || left_ > 125)
			return Got::Broken;
		control_op_ = static_cast<Op>(op);
		control_data_.clear();
	} else {
		if (op > 2 || (op == 0) != in_message_)
			return Got::Broken;
		if (op != 0) {
			message_op_ = static_cast<Op>(op);
			in_message_ = true;
		}
		const size_t limit = message_op_ == Op::Text ? kMaxText : max_binary_;
		if (left_ > limit || message_.size() + left_ > limit)
			return Got::TooLarge;
	}
	in_payload_ = true;
	head_have_ = 0;
	return Got::More;
}

FrameReader::Got FrameReader::read(const uint8_t *&data, size_t &size)
{
	if (done_) {
		done_ = false;
		if (message_.capacity() > 256 * 1024)
			message_ = std::vector<uint8_t>(); // a picture that stands still keeps no memory
		message_.clear();
	}
	for (;;) {
		while (!in_payload_) {
			size_t need = 2;
			if (head_have_ >= 2) {
				// No extension was agreed on, and a server does not mask.
				if ((head_[0] & 0x70) || (head_[1] & 0x80))
					return Got::Broken;
				const int l = head_[1] & 127;
				need = l == 126 ? 4 : l == 127 ? 10 : 2;
			}
			if (head_have_ >= 2 && head_have_ == need) {
				if (const Got g = head_done(); g != Got::More)
					return g;
				break;
			}
			if (!size)
				return Got::More;
			head_[head_have_++] = *data++;
			size--;
		}
		std::vector<uint8_t> &to = control_ ? control_data_ : message_;
		const size_t n = static_cast<size_t>(std::min<uint64_t>(left_, size));
		if (n)
			to.insert(to.end(), data, data + n);
		data += n;
		size -= n;
		left_ -= n;
		if (left_)
			return Got::More;
		in_payload_ = false;
		if (control_)
			return Got::Message;
		if (fin_) {
			in_message_ = false;
			done_ = true;
			return Got::Message;
		}
	}
}

// ------------------------------------------------------------------------------------------------- the messages

TextKind read_text(const uint8_t *data, size_t size, Hello &hello)
{
	json::Value v;
	std::string error;
	if (size > kMaxText || !json::parse(std::string(reinterpret_cast<const char *>(data), size), v, error) ||
	    !v.is(json::Value::Type::Object))
		return TextKind::Other;
	const json::Value *h = v.get("hello");
	if (!h)
		return TextKind::Other;
	const auto whole_number = [](const json::Value *n) { return n && n->is(json::Value::Type::Number) && n->is_int; };
	if (!whole_number(h) || h->num < 1)
		return TextKind::Bad;
	if (h->num != 1)
		return TextKind::Newer;
	const json::Value *w = v.get("width"), *ht = v.get("height");
	if (!whole_number(w) || !whole_number(ht) || w->num < 1 || w->num > kMaxSide || ht->num < 1 || ht->num > kMaxSide ||
	    w->num * ht->num > static_cast<double>(kMaxPixels))
		return TextKind::Bad;
	hello.width = static_cast<uint32_t>(w->num);
	hello.height = static_cast<uint32_t>(ht->num);
	return TextKind::Hello;
}

PictureKind read_picture_head(const uint8_t *data, size_t size, const Hello &hello, PictureHead &head)
{
	if (size < 4 || std::memcmp(data, "RVPW", 4) != 0)
		return PictureKind::Other;
	if (size < 6)
		return PictureKind::Bad;
	const auto le16 = [&](size_t at) { return static_cast<uint32_t>(data[at] | data[at + 1] << 8); };
	if (le16(4) > 1)
		return PictureKind::Newer;
	if (le16(4) != 1 || size <= kPictureHead)
		return PictureKind::Bad;
	head.whole = le16(6) & 1;
	head.number = le16(8) | le16(10) << 16;
	head.x = le16(12);
	head.y = le16(14);
	head.width = le16(16);
	head.height = le16(18);
	if (!head.width || !head.height || head.x + head.width > hello.width || head.y + head.height > hello.height)
		return PictureKind::Bad;
	return PictureKind::Picture;
}

size_t max_picture_message(const Hello &hello)
{
	const size_t raw = static_cast<size_t>(hello.width) * hello.height * 4;
	return raw + raw / 8 + 64 * 1024;
}

std::string greeting(uint32_t width, uint32_t height)
{
	return "{\"page\":1,\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) + ",\"h264\":false}";
}

std::string shown(uint32_t number)
{
	return "{\"shown\":" + std::to_string(number) + "}";
}

// ------------------------------------------------------------------------------------------------- the load

void Steady::add(int64_t now_ms, size_t bytes, uint64_t pixels)
{
	const int64_t number = now_ms / kPieceMs;
	if (number_ < 0 || number - number_ > kPieces) { // the first, or after a long rest
		done_ = {};
		now_ = {};
		number_ = number;
	}
	for (; number_ < number; number_++) {
		done_[static_cast<size_t>(number_ % kPieces)] = now_;
		now_ = {};
		Piece least = done_[0];
		for (const Piece &p : done_) {
			least.bytes = std::min(least.bytes, p.bytes);
			least.pixels = std::min(least.pixels, p.pixels);
		}
		bytes_ = std::max(bytes_, least.bytes);
		pixels_ = std::max(pixels_, least.pixels);
	}
	now_.bytes += static_cast<double>(bytes);
	now_.pixels += static_cast<double>(pixels);
}

// ------------------------------------------------------------------------------------------------- the state in words

int pause_ms(int failures)
{
	static constexpr int kPauses[] = {500, 1000, 2000, 4000, 7000, 10000};
	return kPauses[std::clamp(failures, 1, 6) - 1];
}

bool is_problem(State s)
{
	return s != State::NoAddress && s != State::Connecting && s != State::Waiting && s != State::Receiving;
}

std::string status_text(const Status &s)
{
	const std::string again = " It is tried again by itself.";
	const std::string size = std::to_string(s.width) + "x" + std::to_string(s.height);
	switch (s.state) {
	case State::NoAddress:
		return "Paste the address that the sending program shows. It starts with ws://";
	case State::BadAddress:
		return "This is not a complete address. Copy it again in the sending program. It looks like "
		       "ws://192.168.1.20:8088/...";
	case State::Encrypted:
		return "Addresses with wss:// or https:// are not supported. Copy one that starts with ws://";
	case State::Connecting:
		return s.place.empty() ? "Connecting ..." : "Connecting to " + s.place + " ...";
	case State::Waiting:
		return "Connected to " + s.place + ". It has sent no picture yet.";
	case State::Receiving: {
		std::string t = "Receiving " + size;
		if (s.rate < 0.1) {
			t += ". Nothing changes now.";
		} else {
			const long tenths = std::lround(s.rate * 10);
			t += ", " + std::to_string(tenths / 10) + (s.rate < 9.95 ? "." + std::to_string(tenths % 10) : "") + " pictures a second, ";
			t += s.kbps < 1000 ? std::to_string(s.kbps) + " kbit/s."
					   : std::to_string(s.kbps / 1000) + "." + std::to_string(s.kbps / 100 % 10) + " Mbit/s.";
		}
		if (s.slow_network)
			t += " Too slow: the pictures take long to arrive. Use a network cable, or make less move in the sending program.";
		else if (s.slow_pc)
			t += " Too slow: this PC takes long to unpack the pictures. Make the picture smaller, or make less move in "
			     "the sending program.";
		return t;
	}
	case State::NoName:
		return "The network does not know the name in the address. Use the numbers instead, as in 192.168.1.20." + again;
	case State::NoAnswer:
		return "The other computer (" + s.place + ") does not answer. Is it on, in the same network, and does its firewall "
							  "allow the sending program?" + again;
	case State::NotAllowed:
		return "The other computer (" + s.place + ") cannot be reached. Allow OBS in System Settings under Privacy & Security, "
							  "Local Network. If it is allowed there, see that the other computer is on and in "
							  "the same network." + again;
	case State::NobodyListens:
		return "The other computer is there, but nothing answers at " + s.place +
		       ". Start the sending program and switch its output on, and compare the number after the colon." + again;
	case State::WrongAddress:
		return "The address is wrong, or it was withdrawn: the output was switched off or got a new address. Copy the "
		       "address again in the sending program." + again;
	case State::Full:
		return "The sending program has no room for another receiver. Close one that is not needed." + again;
	case State::RefusedOther:
		return "The sending program refused (answer " + std::to_string(s.http) +
		       "). Copy the address again, with the numbers it shows." + again;
	case State::NotASender:
		return "Something answers at " + s.place + ", but it does not send pictures in the way this source reads. Compare the "
							   "address." + again;
	case State::SwitchedOff:
		return "The sending program ended the connection. Its output may be switched off or have a new address." + again;
	case State::Lost:
		return "The connection to " + s.place + " was lost." + again;
	case State::Silent:
		return "Nothing has come from " + s.place + " for 3 seconds, so nothing is shown. Look at the network and the other "
							    "computer." + again;
	case State::Damaged:
		return "The sending program sent something that cannot be read." + again;
	case State::Newer:
		return "The sending program is newer than this plugin. Update the plugin." + again;
	}
	return "";
}

} // namespace ntj::net
