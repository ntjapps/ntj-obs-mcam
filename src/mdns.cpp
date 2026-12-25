#include "mdns.hpp"

#include <algorithm>

#include "decision.hpp"

namespace mcam {

namespace {

constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypePtr = 12;
constexpr uint16_t kTypeTxt = 16;
constexpr uint16_t kTypeSrv = 33;
constexpr uint16_t kClassIn = 1;
constexpr uint16_t kTopBit = 0x8000; // "answer by unicast" in a question, "forget the older ones" in an answer
constexpr size_t kHeaderSize = 12;
constexpr size_t kMaxName = 254; // without the empty label at the end

// A name as it is on the wire, without the end: a length byte before every label. So a dot inside a label is no
// special case.
const std::string kService = std::string("\x09_ntj-mcam") + "\x04_tcp" + "\x05local";

struct Name {
	std::string key; // lower case
	std::string first; // the first label as it was sent
};

char lower(char c)
{
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

struct Reader {
	const uint8_t *data;
	size_t size;
	size_t pos = 0;

	bool u16(uint16_t &out)
	{
		if (size - pos < 2)
			return false;
		out = static_cast<uint16_t>(data[pos] << 8 | data[pos + 1]);
		pos += 2;
		return true;
	}
	bool u32(uint32_t &out)
	{
		uint16_t hi, lo;
		if (!u16(hi) || !u16(lo))
			return false;
		out = static_cast<uint32_t>(hi) << 16 | lo;
		return true;
	}
	bool name(Name &out)
	{
		out = Name();
		size_t p = pos;
		size_t before = pos; // a pointer must go further back every time, so there can be no loop
		bool jumped = false;
		for (;;) {
			if (p >= size)
				return false;
			const size_t len = data[p];
			if ((len & 0xc0) == 0xc0) {
				if (size - p < 2)
					return false;
				const size_t target = (len & 0x3f) << 8 | data[p + 1];
				if (target >= before)
					return false;
				if (!jumped)
					pos = p + 2;
				jumped = true;
				before = p = target;
				continue;
			}
			if (len & 0xc0)
				return false;
			if (len == 0) {
				if (!jumped)
					pos = p + 1;
				return true;
			}
			if (size - p < 1 + len || out.key.size() + 1 + len > kMaxName)
				return false;
			const std::string label(reinterpret_cast<const char *>(data) + p + 1, len);
			if (out.key.empty())
				out.first = label;
			out.key += static_cast<char>(len);
			for (char c : label)
				out.key += lower(c);
			p += 1 + len;
		}
	}
};

// <instance>._ntj-mcam._tcp.local
bool is_instance(const Name &n)
{
	const size_t head = 1 + n.first.size();
	return !n.first.empty() && n.key.size() == head + kService.size() && n.key.compare(head, std::string::npos, kService) == 0;
}

struct Entry {
	std::string key;
	std::string label;
	bool here = false; // a pointer or an SRV record that is valid
	bool leaving = false; // one with a lifetime of 0
	bool has_txt = false;
	std::string id, api;
	int port = 0;
	std::string target;
};

struct Address {
	std::string host;
	uint32_t ip;
};

// "key=value" strings with a length byte. The first one of a key counts.
bool read_txt(const uint8_t *data, size_t size, Entry &e)
{
	bool has_id = false, has_api = false;
	for (size_t p = 0; p < size;) {
		const size_t len = data[p++];
		if (size - p < len)
			return false;
		const std::string s(reinterpret_cast<const char *>(data) + p, len);
		p += len;
		const size_t eq = s.find('=');
		if (eq == std::string::npos)
			continue;
		std::string key = s.substr(0, eq);
		std::transform(key.begin(), key.end(), key.begin(), lower);
		if (key == "id" && !has_id) {
			has_id = true;
			e.id = s.substr(eq + 1);
		} else if (key == "api" && !has_api) {
			has_api = true;
			e.api = s.substr(eq + 1);
		}
	}
	return true;
}

void put16(std::string &s, uint16_t v)
{
	s += static_cast<char>(v >> 8);
	s += static_cast<char>(v & 0xff);
}

bool loopback(uint32_t ip)
{
	return ip >> 24 == 127;
}

uint32_t choose_ip(const std::vector<Address> &addresses, const std::string &host, uint32_t source)
{
	uint32_t first = 0;
	for (const Address &a : addresses) {
		if (a.host != host)
			continue;
		if (a.ip == source)
			return usable_ipv4(source) ? source : 0;
		// "This PC itself" makes sense from this PC only.
		if (!first && usable_ipv4(a.ip) && (!loopback(a.ip) || loopback(source)))
			first = a.ip;
	}
	if (first)
		return first;
	return usable_ipv4(source) ? source : 0;
}

} // namespace

std::string mdns_query()
{
	std::string q;
	for (uint16_t v : {0, 0, 1, 0, 0, 0}) // id, flags, then the four counts: one question
		put16(q, v);
	q += kService;
	q += '\0';
	put16(q, kTypePtr);
	put16(q, kClassIn | kTopBit);
	return q;
}

std::vector<MdnsAnnouncement> parse_mdns(const uint8_t *data, size_t size, uint32_t source)
{
	const std::vector<MdnsAnnouncement> nothing;
	if (!data || size < kHeaderSize || size > kMaxMdnsPacket)
		return nothing;
	Reader r{data, size};
	uint16_t id, flags, questions, answers, authority, additional;
	if (!r.u16(id) || !r.u16(flags) || !r.u16(questions) || !r.u16(answers) || !r.u16(authority) || !r.u16(additional))
		return nothing;
	// An answer (top bit) with operation 0 and result 0.
	if ((flags & 0xf80f) != 0x8000)
		return nothing;
	const int records = answers + authority + additional;
	if (questions > kMaxMdnsRecords || records > kMaxMdnsRecords)
		return nothing;

	Name name;
	for (int i = 0; i < questions; i++) {
		uint16_t type, cls;
		if (!r.name(name) || !r.u16(type) || !r.u16(cls))
			return nothing;
	}

	std::vector<Entry> entries;
	std::vector<Address> addresses;
	auto entry_of = [&](const Name &n) -> Entry * {
		for (Entry &e : entries) {
			if (e.key == n.key)
				return &e;
		}
		if (entries.size() >= kMaxMdnsInstances)
			return nullptr;
		entries.emplace_back();
		entries.back().key = n.key;
		entries.back().label = n.first;
		return &entries.back();
	};

	for (int i = 0; i < records; i++) {
		uint16_t type, cls, length;
		uint32_t ttl;
		if (!r.name(name) || !r.u16(type) || !r.u16(cls) || !r.u32(ttl) || !r.u16(length) || size - r.pos < length)
			return nothing;
		Reader rd{data, size, r.pos};
		const size_t end = r.pos + length;
		r.pos = end;
		if ((cls & ~kTopBit) != kClassIn)
			continue;
		const bool live = ttl != 0;

		if (type == kTypePtr && name.key == kService) {
			Name instance;
			if (!rd.name(instance) || rd.pos != end)
				return nothing;
			Entry *e = is_instance(instance) ? entry_of(instance) : nullptr;
			if (e)
				(live ? e->here : e->leaving) = true;
		} else if (type == kTypeSrv && is_instance(name)) {
			uint16_t priority, weight, port;
			Name target;
			if (!rd.u16(priority) || !rd.u16(weight) || !rd.u16(port) || !rd.name(target) || rd.pos != end)
				return nothing;
			Entry *e = entry_of(name);
			if (!e)
				continue;
			(live ? e->here : e->leaving) = true;
			if (live && !e->port) {
				e->port = port;
				e->target = target.key;
			}
		} else if (type == kTypeTxt && is_instance(name)) {
			Entry *e = live ? entry_of(name) : nullptr;
			if (!e || e->has_txt)
				continue;
			e->has_txt = true;
			if (!read_txt(data + rd.pos, length, *e))
				return nothing;
		} else if (type == kTypeA && live) {
			uint32_t ip;
			if (length != 4 || !rd.u32(ip))
				return nothing;
			addresses.push_back({name.key, ip});
		}
	}

	std::vector<MdnsAnnouncement> out;
	for (const Entry &e : entries) {
		MdnsAnnouncement a;
		a.instance = e.key;
		a.name = display_name(e.label);
		a.goodbye = e.leaving && !e.here;
		if (!a.goodbye) {
			if (e.has_txt && (e.api != std::to_string(kApiVersion) || !valid_phone_id(e.id)))
				continue;
			a.id = e.id;
			a.port = e.port;
			a.ip = choose_ip(addresses, e.target, source);
		}
		out.push_back(std::move(a));
	}
	return out;
}

bool usable_ipv4(uint32_t ip)
{
	return ip >> 24 == 10 || ip >> 20 == (172u << 4 | 1) || ip >> 16 == (192u << 8 | 168) || ip >> 16 == (169u << 8 | 254) ||
	       loopback(ip);
}

std::string ipv4_text(uint32_t ip)
{
	return std::to_string(ip >> 24) + "." + std::to_string(ip >> 16 & 255) + "." + std::to_string(ip >> 8 & 255) + "." +
	       std::to_string(ip & 255);
}

// Some systems send "\032" for a space and "\." for a dot, as in the text form of DNS names.
static std::string unescape(const std::string &s)
{
	auto digit = [&](size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9'; };
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '\\' && digit(i + 1) && digit(i + 2) && digit(i + 3)) {
			const int v = (s[i + 1] - '0') * 100 + (s[i + 2] - '0') * 10 + (s[i + 3] - '0');
			if (v <= 255) {
				out += static_cast<char>(v);
				i += 3;
				continue;
			}
		}
		if (s[i] == '\\' && i + 1 < s.size() && (s[i + 1] == '.' || s[i + 1] == '\\'))
			i++;
		out += s[i];
	}
	return out;
}

std::string display_name(const std::string &raw)
{
	const std::string s = unescape(raw);
	std::string out;
	for (size_t i = 0; i < s.size();) {
		const unsigned char c = static_cast<unsigned char>(s[i]);
		size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
		uint32_t cp = len == 1 ? c : len ? c & (0x7fu >> len) : 0;
		bool ok = len && s.size() - i >= len;
		for (size_t k = 1; ok && k < len; k++) {
			const unsigned char next = static_cast<unsigned char>(s[i + k]);
			ok = (next & 0xc0) == 0x80;
			cp = cp << 6 | (next & 0x3f);
		}
		static const uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
		if (!ok || cp < smallest[len] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
			i++;
			continue;
		}
		// Characters that turn the direction of the text or break the line would let a name pose as something else.
		const bool hidden = cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || (cp >= 0x200b && cp <= 0x200f) ||
				    (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff;
		if (cp == '<' || cp == '>')
			out += cp == '<' ? '(' : ')'; // OBS shows the status as rich text
		else if (!hidden)
			out.append(s, i, len);
		i += len;
	}
	const size_t b = out.find_first_not_of(' ');
	if (b == std::string::npos)
		return std::string();
	return out.substr(b, out.find_last_not_of(' ') - b + 1);
}

} // namespace mcam
