// Part of unit_tests: the mDNS packets and the search for phones, on the loopback only.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "../src/discovery.hpp"
#include "../src/mdns.hpp"
#include "check.hpp"

using namespace mcam;

static const char *kIdA = "5f0c6f7e9a3b4c1d8e2f7a6b5c4d3e2f";
static const char *kIdB = "00000000000000000000000000000b0b";
static const std::string kServiceWire = std::string("\x09_ntj-mcam") + "\x04_tcp" + "\x05local" + std::string(1, '\0');
constexpr uint32_t kSource = 0xc0a80118; // 192.168.1.24

// ---------------------------------------------------------------- a writer of packets

static std::string be16(unsigned v)
{
	return {static_cast<char>(v >> 8), static_cast<char>(v & 255)};
}
static std::string be32(uint32_t v)
{
	return be16(v >> 16) + be16(v & 0xffff);
}
static std::string label(const std::string &s)
{
	return std::string(1, static_cast<char>(s.size())) + s;
}
static std::string instance_wire(const std::string &name)
{
	return label(name) + kServiceWire;
}
static std::string rec(const std::string &name, int type, uint32_t ttl, const std::string &data, unsigned cls = 0x8001)
{
	return name + be16(static_cast<unsigned>(type)) + be16(cls) + be32(ttl) + be16(static_cast<unsigned>(data.size())) + data;
}
static std::string ptr(const std::string &name, uint32_t ttl = 120)
{
	return rec(kServiceWire, 12, ttl, instance_wire(name), 1);
}
static std::string srv(const std::string &name, int port, uint32_t ttl = 120, const std::string &host = "phone")
{
	return rec(instance_wire(name), 33, ttl, be32(0) + be16(static_cast<unsigned>(port)) + label(host) + label("local") + std::string(1, '\0'));
}
static std::string txt_of(const std::string &name, const std::vector<std::string> &items, uint32_t ttl = 120)
{
	std::string data;
	for (const std::string &i : items)
		data += label(i);
	return rec(instance_wire(name), 16, ttl, data);
}
static std::string txt(const std::string &name, const std::string &id)
{
	return txt_of(name, {"api=1", "id=" + id});
}
static std::string a(uint32_t ip, const std::string &host = "phone")
{
	return rec(label(host) + label("local") + std::string(1, '\0'), 1, 120, be32(ip));
}
static std::string packet(const std::vector<std::string> &records, size_t in_answer = 1, unsigned flags = 0x8400)
{
	const size_t n = std::min(in_answer, records.size());
	std::string p = be16(0) + be16(flags) + be16(0) + be16(static_cast<unsigned>(n)) + be16(0) +
			be16(static_cast<unsigned>(records.size() - n));
	for (const std::string &r : records)
		p += r;
	return p;
}
static std::vector<MdnsAnnouncement> parse(const std::string &p, uint32_t source = kSource)
{
	return parse_mdns(reinterpret_cast<const uint8_t *>(p.data()), p.size(), source);
}

// ---------------------------------------------------------------- packets

static void test_question()
{
	const std::string q = mdns_query();
	CHECK_STR(q, be16(0) + be16(0) + be16(1) + be16(0) + be16(0) + be16(0) + kServiceWire + be16(12) + be16(0x8001));
	CHECK(parse(q).empty()); // our own question comes back from the group
}

static void test_answers()
{
	const std::vector<std::string> all = {ptr("Cam 1"), srv("Cam 1", 8080), txt("Cam 1", kIdA), a(kSource)};
	std::vector<size_t> order = {0, 1, 2, 3};
	do { // any order, in the answers or behind them
		std::vector<std::string> records;
		for (size_t i : order)
			records.push_back(all[i]);
		for (size_t in_answer : {1u, 4u}) {
			auto r = parse(packet(records, in_answer));
			CHECK_EQ(r.size(), static_cast<size_t>(1));
			CHECK(r.size() == 1 && r[0].name == "Cam 1" && r[0].id == kIdA && r[0].port == 8080 && r[0].ip == kSource && !r[0].goodbye);
		}
	} while (std::next_permutation(order.begin(), order.end()));

	// the case of the letters in a name says nothing
	std::string upper = kServiceWire;
	std::transform(upper.begin(), upper.end(), upper.begin(), [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; });
	auto r = parse(packet({rec(upper, 12, 120, label("cAM 1") + upper, 1), srv("Cam 1", 8080), txt("CAM 1", kIdA)}));
	CHECK(r.size() == 1 && r[0].id == kIdA && r[0].port == 8080);
	CHECK(r.size() == 1 && r[0].name == "cAM 1"); // shown as it was sent first

	// names that point back into the packet
	const std::string head = packet({"", "", ""}).substr(0, 12);
	std::string p = head + ptr("Cam 1");
	const size_t instance_at = 12 + kServiceWire.size() + 10;
	const std::string to_instance = be16(static_cast<unsigned>(0xc000 | instance_at));
	p += rec(to_instance, 33, 120, be32(0) + be16(9000) + label("phone") + be16(0xc000 | (12 + 10 + 5)));
	p += rec(to_instance, 16, 120, label("id=" + std::string(kIdA)) + label("api=1"));
	r = parse(p);
	CHECK(r.size() == 1 && r[0].id == kIdA && r[0].port == 9000 && r[0].name == "Cam 1");

	// two phones in one packet, other services and other record types next to them
	r = parse(packet({ptr("A"), ptr("B"), srv("A", 8080, 120, "pa"), srv("B", 8081, 120, "pb"), txt("A", kIdA), txt("B", kIdB),
			  a(0xc0a80102, "pb"), a(0xc0a80101, "pa"), rec(instance_wire("A"), 47, 120, "whatever"),
			  rec(label("x") + label("_http") + label("_tcp") + label("local") + std::string(1, '\0'), 33, 120, "odd"),
			  rec(kServiceWire, 12, 120, label("_http") + label("_tcp") + label("local") + std::string(1, '\0'), 1)}));
	CHECK_EQ(r.size(), static_cast<size_t>(2));
	CHECK(r.size() == 2 && r[0].id == kIdA && r[0].ip == 0xc0a80101 && r[1].id == kIdB && r[1].ip == 0xc0a80102 && r[1].port == 8081);
	CHECK(parse(packet({rec(kServiceWire, 12, 120, instance_wire("A"), 3)})).empty()); // another class

	// not an answer, or one that reports an error
	const std::vector<std::string> good = {ptr("Cam 1"), srv("Cam 1", 8080), txt("Cam 1", kIdA)};
	CHECK(parse(packet(good, 1, 0x0000)).empty());
	CHECK(parse(packet(good, 1, 0x8403)).empty());
	CHECK(parse(packet(good, 1, 0xa400)).empty());
	CHECK(parse_mdns(nullptr, 0, kSource).empty());
}

static void test_parts_and_goodbye()
{
	auto r = parse(packet({ptr("Cam 1", 0)}));
	CHECK(r.size() == 1 && r[0].goodbye && r[0].id.empty());
	r = parse(packet({ptr("Cam 1", 0), srv("Cam 1", 8080, 0), txt_of("Cam 1", {"api=1"}, 0)}));
	CHECK(r.size() == 1 && r[0].goodbye);
	// the old port goes and the new one comes in the same packet
	r = parse(packet({srv("Cam 1", 8080, 0), srv("Cam 1", 8090)}));
	CHECK(r.size() == 1 && !r[0].goodbye && r[0].port == 8090 && r[0].id.empty());
	r = parse(packet({ptr("Cam 1")}));
	CHECK(r.size() == 1 && !r[0].goodbye && r[0].port == 0 && r[0].id.empty());
}

static void test_wrong_values()
{
	auto with_txt = [](const std::vector<std::string> &items) {
		return parse(packet({ptr("C"), srv("C", 8080), txt_of("C", items)}));
	};
	const std::string id = std::string("id=") + kIdA;
	CHECK_EQ(with_txt({id, "api=1"}).size(), static_cast<size_t>(1));
	CHECK_EQ(with_txt({"", "x", "ID=" + std::string(kIdA), "API=1", "api=2"}).size(), static_cast<size_t>(1)); // the first counts
	CHECK(with_txt({id}).empty());
	CHECK(with_txt({"api=1"}).empty());
	CHECK(with_txt({id, "api=2"}).empty());
	CHECK(with_txt({id, "api=01"}).empty());
	CHECK(with_txt({id, "api"}).empty());
	CHECK(with_txt({"id=5F0C6F7E9A3B4C1D8E2F7A6B5C4D3E2F", "api=1"}).empty());
	CHECK(with_txt({id + "0", "api=1"}).empty());
	CHECK(with_txt({id.substr(0, 34), "api=1"}).empty());
	CHECK(with_txt({"id=5f0c6f7e9a3b4c1d8e2f7a6b5c4d3e2\"", "api=1"}).empty());
	CHECK(with_txt({std::string("id=5f0c6f7e9a3b4c1d8e2f7a6b5c4d3e2\0", 35), "api=1"}).empty());

	auto r = parse(packet({ptr("C"), srv("C", 0), txt("C", kIdA)}));
	CHECK(r.size() == 1 && r[0].port == 0); // a part without a port gives no address
	r = parse(packet({ptr("C"), srv("C", 65535), txt("C", kIdA)}));
	CHECK(r.size() == 1 && r[0].port == 65535);
}

static void test_choice_of_the_address()
{
	auto ip = [](const std::vector<uint32_t> &records, uint32_t source) {
		std::vector<std::string> all = {ptr("C"), srv("C", 8080), txt("C", kIdA), a(0x0a0a0a0a, "somebody-else")};
		for (uint32_t r : records)
			all.push_back(a(r));
		auto out = parse(packet(all), source);
		return out.size() == 1 ? out[0].ip : 0xffffffffu;
	};
	CHECK_EQ(ip({}, kSource), kSource);
	CHECK_EQ(ip({0x0a000001, kSource}, kSource), kSource);
	CHECK_EQ(ip({0x0a000001, 0x0a000002}, kSource), 0x0a000001u); // passed on by a router
	CHECK_EQ(ip({0x08080808, 0x0a000002}, kSource), 0x0a000002u);
	CHECK_EQ(ip({0x08080808}, kSource), kSource);
	CHECK_EQ(ip({0x7f000001}, kSource), kSource); // nobody sends this PC to itself
	CHECK_EQ(ip({}, 0x7f000001), 0x7f000001u);
	CHECK_EQ(ip({}, 0x08080808), 0u);
	CHECK_EQ(ip({0x08080808}, 0x08080808), 0u);

	for (uint32_t good : {0x0a000001u, 0xac100001u, 0xac1fffffu, 0xc0a80001u, 0xa9fe0101u, 0x7f000001u})
		CHECK(usable_ipv4(good));
	for (uint32_t bad : {0u, 0x08080808u, 0xac0f0001u, 0xac200001u, 0xc0a90001u, 0xa9ff0001u, 0xe00000fbu, 0xffffffffu, 0x64400001u})
		CHECK(!usable_ipv4(bad));
	CHECK_STR(ipv4_text(kSource), "192.168.1.24");
	CHECK_STR(ipv4_text(0xff000a01), "255.0.10.1");
}

static void test_display_name()
{
	CHECK_STR(display_name("Kamera Jos\xc3\xa9 \xf0\x9f\x93\xb7"), "Kamera Jos\xc3\xa9 \xf0\x9f\x93\xb7");
	CHECK_STR(display_name("Cam.1 a\\b"), "Cam.1 a\\b");
	CHECK_STR(display_name("Cam\\0321\\.5 \\\\ \\999"), "Cam 1.5 \\ \\999");
	CHECK_STR(display_name("<b>Cam</b>"), "(b)Cam(/b)");
	CHECK_STR(display_name(std::string("a\0b\nc\x7f\\010d", 11)), "abcd");
	CHECK_STR(display_name("a\xc2\x85" "b\xe2\x80\xae" "c\xef\xbb\xbf"), "abc"); // hidden and turning characters
	CHECK_STR(display_name("a\xff\xc3"), "a"); // cut in the middle of a character
	CHECK_STR(display_name("\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80 x"), "x"); // too long, half a pair, beyond the end
	CHECK_STR(display_name("  \x01 "), "");
	auto r = parse(packet({ptr("a.b\x01"), srv("a.b\x01", 1), txt("a.b\x01", kIdA)}));
	CHECK(r.size() == 1 && r[0].name == "a.b" && r[0].id == kIdA);
}

static void test_broken_packets()
{
	const std::string good = packet({ptr("Cam 1"), srv("Cam 1", 8080), txt("Cam 1", kIdA), a(kSource)});
	CHECK_EQ(parse(good).size(), static_cast<size_t>(1));
	for (size_t n = 0; n < good.size(); n++) {
		const std::vector<uint8_t> part(good.begin(), good.begin() + static_cast<long>(n)); // of its own size, so that a tool sees a read behind it
		CHECK(parse_mdns(part.data(), part.size(), kSource).empty());
	}

	const std::string head = packet({""}).substr(0, 12);
	CHECK(parse(head + rec(be16(0xc00c), 12, 120, instance_wire("A"), 1)).empty()); // points at itself
	CHECK(parse(head + rec(label("a") + be16(0xc00c), 12, 120, instance_wire("A"), 1)).empty()); // around in a circle
	CHECK(parse(head + rec(be16(0xc0ff), 12, 120, instance_wire("A"), 1)).empty()); // forward
	CHECK(parse(head + rec(std::string("\x40") + "a", 12, 120, instance_wire("A"), 1)).empty()); // a label type that is not used
	std::string longest;
	for (int i = 0; i < 5; i++)
		longest += label(std::string(63, 'x'));
	CHECK(parse(head + rec(longest + std::string(1, '\0'), 12, 120, instance_wire("A"), 1)).empty());
	CHECK(parse(head + rec(kServiceWire, 12, 120, instance_wire("A") + "x", 1)).empty()); // bytes behind the name
	CHECK(parse(packet({srv("A", 1), rec(label("h") + std::string(1, '\0'), 1, 120, "123")})).empty()); // an A record of 3 bytes
	CHECK(parse(packet({rec(instance_wire("A"), 16, 120, "\x09" "abc")})).empty()); // a string longer than its record
	CHECK(parse(head.substr(0, 4) + be16(0) + be16(0xffff) + be16(0) + be16(0) + ptr("A")).empty());
	CHECK(parse(head.substr(0, 4) + be16(0xffff) + be16(1) + be16(0) + be16(0) + ptr("A")).empty());
	CHECK(parse(good + std::string(kMaxMdnsPacket, 'x')).empty());

	std::vector<std::string> many;
	for (int i = 0; i < 100; i++)
		many.push_back(ptr("Cam " + std::to_string(i)));
	CHECK_EQ(parse(packet(many)).size(), kMaxMdnsInstances);
	for (int i = 0; i < 200; i++)
		many.push_back(a(1));
	CHECK(parse(packet(many)).empty());

	// Whatever comes: no crash, no endless loop, and nothing that breaks the rules.
	std::mt19937 rnd(20261225);
	bool clean = true;
	size_t understood = 0;
	auto feed = [&](const std::vector<uint8_t> &p) {
		for (const MdnsAnnouncement &m : parse_mdns(p.data(), p.size(), kSource)) {
			understood++;
			clean = clean && (m.id.empty() || m.id.size() == 32) && m.port >= 0 && m.port <= 65535 && (m.goodbye || usable_ipv4(m.ip)) &&
				std::none_of(m.name.begin(), m.name.end(), [](char c) { return (c >= 0 && c < 0x20) || c == '<'; });
		}
	};
	for (int i = 0; i < 100000; i++) {
		std::vector<uint8_t> p(good.begin(), good.end());
		for (unsigned k = 0; k < 1 + rnd() % 4; k++)
			p[rnd() % p.size()] = static_cast<uint8_t>(rnd());
		if (rnd() % 4 == 0)
			p.resize(rnd() % p.size());
		feed(p);
	}
	for (int i = 0; i < 100000; i++) {
		std::vector<uint8_t> p(rnd() % 200);
		for (uint8_t &b : p)
			b = static_cast<uint8_t>(rnd());
		if (p.size() > 12) { // so that it gets behind the head
			const std::string h = packet({"", "", ""}).substr(0, 12);
			std::copy(h.begin(), h.end(), p.begin());
		}
		feed(p);
	}
	CHECK(clean);
	CHECK(understood > 1000);
}

// ---------------------------------------------------------------- the search

#ifndef _WIN32

static std::string whole(const std::string &name, const std::string &id, int port)
{
	return packet({ptr(name), srv(name, port), txt(name, id)});
}

static bool eventually(const std::function<bool()> &f, int timeout_ms = 10000)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (!f()) {
		if (std::chrono::steady_clock::now() >= end)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return true;
}
static void pause_ms(int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// Plays the phones: answers every question with the packets that are set.
struct Responder {
	int fd;
	int port = 0;
	std::atomic<bool> run{true};
	std::atomic<int> questions{0};
	std::mutex m;
	std::vector<std::string> answers;
	sockaddr_in asker = {};
	std::thread thread;

	explicit Responder(const char *ip = "127.0.0.1", int fixed_port = 0)
	{
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		sockaddr_in own = {};
		own.sin_family = AF_INET;
		own.sin_port = htons(static_cast<uint16_t>(fixed_port));
		inet_pton(AF_INET, ip, &own.sin_addr);
		CHECK(bind(fd, reinterpret_cast<sockaddr *>(&own), sizeof(own)) == 0);
		socklen_t len = sizeof(own);
		getsockname(fd, reinterpret_cast<sockaddr *>(&own), &len);
		port = ntohs(own.sin_port);
		thread = std::thread([this] {
			while (run) {
				pollfd p = {fd, POLLIN, 0};
				if (poll(&p, 1, 20) <= 0)
					continue;
				char buf[2000];
				sockaddr_in from = {};
				socklen_t n = sizeof(from);
				const ssize_t got = recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &n);
				if (got < 0 || std::string(buf, static_cast<size_t>(got)) != mdns_query())
					continue;
				std::lock_guard<std::mutex> lk(m);
				asker = from;
				questions++;
				for (const std::string &a : answers)
					send_to(a, from);
			}
		});
	}
	~Responder()
	{
		run = false;
		thread.join();
		close(fd);
	}
	void send_to(const std::string &p, const sockaddr_in &to)
	{
		sendto(fd, p.data(), p.size(), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
	}
	void set(const std::vector<std::string> &a)
	{
		std::lock_guard<std::mutex> lk(m);
		answers = a;
	}
	void tell(const std::string &p) // without being asked
	{
		std::lock_guard<std::mutex> lk(m);
		send_to(p, asker);
	}
};

static DiscoveryOptions quick(const Responder &r)
{
	DiscoveryOptions o;
	o.group = "127.0.0.1";
	o.port = r.port;
	o.adapters = [] { return std::vector<std::string>{"127.0.0.1"}; };
	o.first_gaps_ms = {100, 100};
	o.gap_ms = 200;
	o.forget_after_ms = 1000;
	o.round_ms = 500;
	o.tell_after_ms = 20;
	o.tell_gap_ms = 50;
	o.settle_ms = 300;
	return o;
}

static void test_search()
{
	Responder net;
	std::atomic<int> changes{0};
	Discovery d(quick(net));
	d.on_change([&] { changes++; });

	pause_ms(300);
	CHECK_EQ(net.questions.load(), 0); // nobody asked for it
	CHECK(!d.running());

	net.set({whole("Cam", kIdB, 8081), whole("Cam", kIdA, 8080), "garbage", packet({ptr("Old app"), srv("Old app", 8080)})});
	d.lease(60000);
	CHECK(eventually([&] { return d.phones().size() == 2; }));
	auto list = d.phones();
	const std::string home = "127.0.0.1:";
	CHECK(list.size() == 2 && list[0] == (FoundPhone{kIdA, "Cam", home + "8080"}) && list[1] == (FoundPhone{kIdB, "Cam", home + "8081"}));
	CHECK(eventually([&] { return net.questions >= 4; }));
	pause_ms(100);
	const int calm = changes;
	pause_ms(600);
	CHECK_EQ(changes.load(), calm); // hearing the same again is no news

	// only the port has changed, and only that is told
	net.set({whole("Cam", kIdB, 8081)});
	net.tell(packet({srv("Other", 1234)}));
	net.tell(whole("Solo", kIdA, 8080));
	net.tell(packet({srv("Solo", 8090)}));
	CHECK(eventually([&] { auto f = d.find(kIdA); return f.size() == 1 && f[0].address == home + "8090"; }));
	CHECK(eventually([&] { return changes > calm; }));
	// a goodbye takes it away at once
	const auto before = std::chrono::steady_clock::now();
	net.tell(packet({ptr("Solo", 0)}));
	CHECK(eventually([&] { return d.find(kIdA).empty(); }));
	CHECK(std::chrono::steady_clock::now() - before < std::chrono::milliseconds(800));
	CHECK_EQ(d.phones().size(), static_cast<size_t>(1));
	// one that vanishes without a word is forgotten after a while
	net.set({});
	CHECK(eventually([&] { return d.phones().empty(); }, 5000));
	CHECK(eventually([&] { return changes > calm + 1; }));

	const auto t0 = std::chrono::steady_clock::now();
	CHECK(d.stop());
	CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
	CHECK(!d.running());
	const int asked = net.questions;
	d.lease(60000); // not after a stop
	d.search_again(60000);
	pause_ms(300);
	CHECK(!d.running());
	CHECK_EQ(net.questions.load(), asked);
	CHECK(d.stop());
}

static void test_lease_ends()
{
	Responder net;
	net.set({whole("Cam", kIdA, 8080)});
	std::atomic<int> changes{0};
	Discovery d(quick(net));
	d.on_change([&] { changes++; });
	d.lease(400);
	d.lease(10); // a shorter one takes nothing away
	CHECK(eventually([&] { return d.find(kIdA).size() == 1; }));
	CHECK(eventually([&] { return !d.running(); }, 3000));
	const int asked = net.questions;
	CHECK(asked >= 2);
	pause_ms(500);
	CHECK_EQ(net.questions.load(), asked); // nothing is sent without a lease
	CHECK(eventually([&] { return d.phones().empty(); }, 3000)); // and an old address is not used
	d.lease(5000);
	CHECK(eventually([&] { return net.questions > asked; }));
	CHECK(eventually([&] { return changes == 2; })); // a window that has shown an empty list hears about it
	CHECK_EQ(d.phones().size(), static_cast<size_t>(1));
	const uint64_t rounds = d.rounds();
	d.search_again(5000);
	CHECK(eventually([&] { return d.rounds() > rounds; }));
	// many threads at once, as the sources and a window do
	std::vector<std::thread> threads;
	for (int i = 0; i < 4; i++) {
		threads.emplace_back([&] {
			for (int k = 0; k < 200; k++) {
				d.lease(1);
				d.phones();
				d.find(kIdA);
				if (k % 20 == 0)
					pause_ms(5);
			}
		});
	}
	for (std::thread &t : threads)
		t.join();
}

static void test_moves_and_two_networks()
{
	Responder net;
	Discovery d(quick(net));
	auto at = [](uint32_t ip, int port) { return packet({ptr("C"), srv("C", port), txt("C", kIdA), a(ip)}); };
	net.set({at(0xc0a80102, 8080), at(0x0a000002, 8080)});
	d.lease(60000);
	CHECK(eventually([&] { return d.find(kIdA).size() == 2; }));
	const std::string shown = d.phones().at(0).address;
	bool steady = true;
	for (int i = 0; i < 30; i++) {
		steady = steady && d.phones().size() == 1 && d.phones()[0].address == shown;
		pause_ms(20);
	}
	CHECK(steady); // on two networks the list does not change all the time
	net.set({at(0xc0a80103, 8080)});
	CHECK(eventually([&] { auto f = d.find(kIdA); return !f.empty() && f[0].address == "192.168.1.3:8080"; }));
	// where it was before is no address to try any more, and the list follows
	CHECK(eventually([&] { auto f = d.find(kIdA); return f.size() == 1 && f[0].address == "192.168.1.3:8080"; }));
	CHECK(eventually([&] { return d.phones().size() == 1 && d.phones()[0].address == "192.168.1.3:8080"; }));
}

static void test_limits_and_adapters()
{
	Responder net;
	DiscoveryOptions o = quick(net);
	o.max_phones = 3;
	std::atomic<int> state{0};
	// A second address of this computer. All of 127.* is there on Linux; macOS has only the first, so it takes that of a network.
	std::string second = "127.0.0.2";
#ifdef __APPLE__
	const std::vector<std::string> networks = local_adapters();
	CHECK(!networks.empty()); // this test needs a computer with a network
	if (!networks.empty())
		second = networks[0];
#endif
	o.adapters = [&]() -> std::vector<std::string> {
		if (state == 0)
			return {};
		if (state == 1)
			return {"192.0.2.77", "nonsense", "127.0.0.1", "127.0.0.1"}; // two that cannot be used
		return {second};
	};
	std::vector<std::string> many;
	for (int i = 0; i < 10; i++)
		many.push_back(whole("Cam " + std::to_string(i), std::string(31, 'a') + std::to_string(i), 8080 + i));
	net.set(many);
	Discovery d(o);
	d.lease(60000);
	CHECK(eventually([&] { return d.rounds() >= 3; }));
	CHECK_EQ(net.questions.load(), 0);
	state = 1; // an adapter comes
	CHECK(eventually([&] { return d.phones().size() == 3; }));
	pause_ms(300);
	CHECK_EQ(d.phones().size(), static_cast<size_t>(3));
	state = 2; // and is replaced by another one
	CHECK(eventually([&] {
		std::lock_guard<std::mutex> lk(net.m);
		return net.asker.sin_addr.s_addr == inet_addr(second.c_str());
	}));
	{ // a network that takes no questions: the port is closed
		DiscoveryOptions closed = quick(net);
		closed.port = 1;
		Discovery nobody(closed);
		nobody.lease(60000);
		CHECK(eventually([&] { return nobody.rounds() >= 4; }));
		CHECK(nobody.running() && nobody.phones().empty());
	}
	for (const std::string &ip : local_adapters())
		CHECK(inet_addr(ip.c_str()) != INADDR_NONE && ip.compare(0, 4, "127.") != 0);
}

static void test_wanted_when_full()
{
	Responder net;
	DiscoveryOptions o = quick(net);
	std::vector<std::string> all;
	for (size_t i = 0; i < o.max_phones; i++) {
		const std::string n = std::to_string(100 + i);
		all.push_back(whole("Fake " + n, std::string(29, 'a') + n, 8080));
	}
	all.push_back(whole("Cam", kIdA, 8080));
	net.set(all);
	Discovery d(o);
	d.lease(60000);
	CHECK(eventually([&] { return d.phones().size() == o.max_phones; }));
	pause_ms(300);
	CHECK(d.find(kIdA).empty());
	d.lease(1000, kIdA);
	CHECK(eventually([&] { return d.find(kIdA).size() == 1; }));
	CHECK_EQ(d.phones().size(), o.max_phones + 1);
	net.set({all.begin(), all.end() - 1});
	CHECK(eventually([&] { return d.find(kIdA).empty(); }));
	net.set(all);
	pause_ms(500);
	CHECK(d.find(kIdA).empty()); // nobody wants it any more
}

// Real multicast, but only on the loopback: the question reaches the group, and so does what a phone tells everybody.
static void test_multicast()
{
	const char *group = "224.0.0.251";
	Responder own; // only to get a free port and to send from
	const int fd = socket(AF_INET, SOCK_DGRAM, 0);
	const int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
	const int port = own.port + 1 > 65535 ? own.port - 1 : own.port + 1;
	sockaddr_in to = {};
	to.sin_family = AF_INET;
	to.sin_port = htons(static_cast<uint16_t>(port));
	inet_pton(AF_INET, group, &to.sin_addr);
	ip_mreq mr = {};
	mr.imr_multiaddr = to.sin_addr;
	mr.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
	const bool usable = bind(fd, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == 0 &&
			    setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)) == 0 &&
			    setsockopt(own.fd, IPPROTO_IP, IP_MULTICAST_IF, &mr.imr_interface, sizeof(mr.imr_interface)) == 0;
	if (!usable) {
		std::printf("no multicast on the loopback here, that test is left out\n");
		close(fd);
		return;
	}
	DiscoveryOptions o = quick(own);
	o.group = group;
	o.port = port;
	Discovery d(o);
	d.lease(60000);
	pollfd p = {fd, POLLIN, 0};
	CHECK(poll(&p, 1, 3000) == 1);
	char buf[2000];
	const ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
	CHECK(n > 0 && std::string(buf, static_cast<size_t>(n)) == mdns_query());
	const std::string hello = whole("Cam", kIdA, 8080);
	// Not asked, so only the shared port can hear it. Sent from an ordinary address, as a phone does: a socket that is bound to the
	// group would give macOS the group as the sender.
	CHECK(eventually([&] {
		sendto(own.fd, hello.data(), hello.size(), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
		return d.find(kIdA).size() == 1;
	}));
	bool heard = false; // and the system gives it to every program on the port
	while (!heard && poll(&p, 1, 1000) == 1) {
		const ssize_t got = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
		heard = got > 0 && std::string(buf, static_cast<size_t>(got)) == hello;
	}
	CHECK(heard);
	close(fd);
}

static void test_refused()
{
	Responder net;
	{
		Discovery d(quick(net));
		CHECK(!d.refused());
		d.lease(60000);
		CHECK(eventually([&] { return d.rounds() >= 2; }));
		CHECK(!d.refused());
	}
	DiscoveryOptions o = quick(net);
	o.group = "255.255.255.255"; // the system lets nothing out to there without being asked for it first
	Discovery d(o);
	d.lease(60000);
	CHECK(eventually([&] { return d.refused(); }));
	CHECK(eventually([&] { return d.rounds() >= 3; })); // and it goes on trying
	CHECK(d.refused());
	DiscoveryOptions none = quick(net);
	none.adapters = [] { return std::vector<std::string>{}; };
	Discovery nowhere(none);
	nowhere.lease(60000);
	CHECK(eventually([&] { return nowhere.rounds() >= 2; }));
	CHECK(!nowhere.refused()); // no network is something else
}

static void test_stop_with_a_stuck_system()
{
	Responder net;
	DiscoveryOptions o = quick(net);
	auto release = std::make_shared<std::atomic<bool>>(false);
	auto inside = std::make_shared<std::atomic<bool>>(false);
	o.adapters = [release, inside] {
		*inside = true;
		while (!*release)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return std::vector<std::string>{};
	};
	{
		Discovery d(o);
		d.lease(60000);
		CHECK(eventually([&] { return inside->load(); }));
		const auto t0 = std::chrono::steady_clock::now();
		d.lease(60000); // the video thread does this, and must not wait for the system
		d.phones();
		CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100));
		CHECK(!d.stop(200));
	}
	*release = true;
	pause_ms(200); // the loose thread ends by itself
}
#endif

void test_discovery()
{
	test_question();
	test_answers();
	test_parts_and_goodbye();
	test_wrong_values();
	test_choice_of_the_address();
	test_display_name();
	test_broken_packets();
#ifndef _WIN32
	test_search();
	test_lease_ends();
	test_moves_and_two_networks();
	test_limits_and_adapters();
	test_wanted_when_full();
	test_multicast();
	test_refused();
	test_stop_with_a_stuck_system();
#endif
}
