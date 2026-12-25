// Tests of the network picture without libobs: the address, the handshake, frames, messages, limits, texts, the PNG
// reader, and the client against tests/fake_sender.hpp.
//
//   net_picture_test [<file of tests/make_png_cases.py>]
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <sys/resource.h>

#include "../src/doctor_section.hpp"
#include "../src/netpicture/client.hpp"
#include "check.hpp"
#include "fake_sender.hpp"

using namespace ntj::net;

static const uint8_t *bytes(const std::string &s)
{
	return reinterpret_cast<const uint8_t *>(s.data());
}
static bool contains(const std::string &s, const std::string &part)
{
	return s.find(part) != std::string::npos;
}
static void sleep_ms(int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	for (int i = 0; i < timeout_ms / 5; i++) {
		if (f())
			return true;
		sleep_ms(5);
	}
	return f();
}

// ------------------------------------------------------------------------------------------------- address

static void test_address()
{
	const Address a = parse_picture_address("  ws://192.168.1.20:8088/obs/abc/live \n");
	CHECK(a.ok() && a.ip && a.port == 8088);
	CHECK_STR(a.host, "192.168.1.20");
	CHECK_STR(a.path, "/obs/abc/live");
	CHECK_STR(a.authority(a.host), "192.168.1.20:8088");
	CHECK(!contains(a.place(), "abc"));
	CHECK_STR(parse_picture_address("WS://10.0.0.1/x?y=1").authority("10.0.0.1"), "10.0.0.1:80");
	CHECK_STR(parse_picture_address("10.0.0.1:81/x").path, "/x");
	CHECK_STR(parse_picture_address("http://10.0.0.1:81/x").path, "/x");
	CHECK(parse_picture_address("ws://studio-pc:8088/x").ok() && !parse_picture_address("ws://studio-pc:8088/x").ip);
	const Address six = parse_picture_address("ws://[::1]/x");
	CHECK(six.ok() && six.ipv6);
	CHECK_STR(six.authority(six.host), "[::1]:80");
	CHECK(parse_picture_address(" ").problem == AddressProblem::Empty);
	CHECK(parse_picture_address("wss://10.0.0.1/x").problem == AddressProblem::Encrypted);
	CHECK(parse_picture_address("https://10.0.0.1/x").problem == AddressProblem::Encrypted);
	for (const char *bad : {"ws://", "ws:///x", "ws://10.0.0.1", "ws://10.0.0.1:8088/", "ws://10.0.0.1:0/x", "ws://10.0.0.1:99999/x",
				"ws://a@10.0.0.1/x", "ftp://10.0.0.1/x", "ws://10.0.0.1/a b", "ws://10.0.0.1/a\r\nHost: b", "ws://10.0.0.1/x#y",
				"ws://10.0.0.1/\xC3\xA4", "ws://10.0.0.1?x", "ws://[::1/x", "ws://ws://10.0.0.1/x"})
		CHECK(parse_picture_address(bad).problem == AddressProblem::Unusable);
	CHECK(!parse_picture_address("ws://10.0.0.1/" + std::string(2000, 'a')).ok());
}

// ------------------------------------------------------------------------------------------------- handshake

static void test_handshake()
{
	const auto digest = sha1("abc");
	CHECK(digest[0] == 0xA9 && digest[1] == 0x99 && digest[19] == 0x9D);
	CHECK(sha1(std::string(1000, 'a')) != sha1(std::string(1001, 'a')));
	CHECK_STR(base64(bytes("Man"), 3), "TWFu");
	CHECK_STR(base64(bytes("Ma"), 2), "TWE=");
	CHECK_STR(base64(bytes("M"), 1), "TQ==");
	const std::string key = "dGhlIHNhbXBsZSBub25jZQ=="; // the example of RFC 6455
	CHECK_STR(accept_for(key), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
	const std::string request = upgrade_request("/x/live", "10.0.0.1:8088", key);
	CHECK(request.rfind("GET /x/live HTTP/1.1\r\nHost: 10.0.0.1:8088\r\n", 0) == 0);
	CHECK(!contains(request, "Origin") && contains(request, "Sec-WebSocket-Version: 13\r\n"));
	CHECK(request.substr(request.size() - 4) == "\r\n\r\n");

	const std::string start = "HTTP/1.1 101 Switching Protocols\r\n", accept = "Sec-WebSocket-Accept: " + accept_for(key) + "\r\n";
	CHECK(is_upgrade(start + "UPGRADE: WebSocket\r\nConnection: keep-alive, Upgrade\r\n" + accept + "\r\n", key));
	CHECK(!is_upgrade(start + "Connection: Upgrade\r\n" + accept + "\r\n", key));
	CHECK(!is_upgrade(start + "Upgrade: websocket\r\n" + accept + "\r\n", key));
	CHECK(!is_upgrade(start + "Upgrade: websocket\r\nConnection: Upgrade\r\n\r\n", key));
	CHECK(!is_upgrade(start + "Upgrade: websocket\r\nConnection: Upgrade\r\n" + accept + "\r\n", "other"));
	CHECK(!is_upgrade(start + "Upgrade: websocket\r\nConnection: Upgrade\r\n" + accept + "Sec-WebSocket-Extensions: x\r\n\r\n", key));
	CHECK(!is_upgrade("HTTP/1.1 101", key));
}

// ------------------------------------------------------------------------------------------------- frames

struct Read {
	FrameReader::Got end = FrameReader::Got::More;
	std::vector<std::pair<Op, std::string>> messages;
};
static Read read_all(const std::string &in, size_t step, size_t max_binary = 1000000)
{
	Read r;
	FrameReader reader;
	reader.set_max_binary(max_binary);
	for (size_t at = 0; at < in.size(); at += step) {
		const uint8_t *data = bytes(in) + at;
		size_t size = std::min(step, in.size() - at);
		while (size) {
			r.end = reader.read(data, size);
			if (r.end == FrameReader::Got::Broken || r.end == FrameReader::Got::TooLarge)
				return r;
			if (r.end == FrameReader::Got::Message)
				r.messages.push_back({reader.op(), std::string(reader.payload().begin(), reader.payload().end())});
		}
	}
	return r;
}

static void test_frames()
{
	const std::string big(70000, 'b'), medium(300, 'm');
	// A message in parts, with a ping in between, as a slow sender does it.
	const std::string all = server_frame(1, "one") + server_frame(2, big) + server_frame(1, "", true) + server_frame(2, medium, false) +
				server_frame(9, "ping") + server_frame(0, "", false) + server_frame(0, "end") + server_frame(8, "");
	for (size_t step : {size_t(1), size_t(7), size_t(4096), all.size()}) {
		const Read r = read_all(all, step);
		CHECK(r.end == FrameReader::Got::Message);
		CHECK_EQ(r.messages.size(), size_t(6));
		if (r.messages.size() != 6)
			continue;
		CHECK(r.messages[0].first == Op::Text && r.messages[0].second == "one");
		CHECK(r.messages[1].first == Op::Binary && r.messages[1].second == big);
		CHECK(r.messages[2].second.empty());
		CHECK(r.messages[3].first == Op::Ping && r.messages[3].second == "ping");
		CHECK(r.messages[4].first == Op::Binary && r.messages[4].second == medium + "end");
		CHECK(r.messages[5].first == Op::Close);
	}
	const auto ends = [](const std::string &s) { return read_all(s, 3, 1000).end; };
	CHECK(ends(server_frame(2, std::string(1000, 'x'))) == FrameReader::Got::Message);
	CHECK(ends(server_frame(2, std::string(1001, 'x'))) == FrameReader::Got::TooLarge);
	CHECK(ends(server_frame(2, std::string(600, 'x'), false) + server_frame(0, std::string(600, 'x'))) == FrameReader::Got::TooLarge);
	CHECK(ends(server_frame(1, std::string(kMaxText + 1, 'x'))) == FrameReader::Got::TooLarge);
	// Announced, not sent: refused at the head, before any memory is taken.
	CHECK(ends(std::string("\x82\x7F\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 10)) == FrameReader::Got::TooLarge);
	CHECK(ends("\x82\x7F") == FrameReader::Got::More);
	CHECK(ends(server_frame(0, "x")) == FrameReader::Got::Broken);                           // goes on with nothing
	CHECK(ends(server_frame(1, "x", false) + server_frame(1, "x")) == FrameReader::Got::Broken); // a new one inside
	CHECK(ends(server_frame(3, "x")) == FrameReader::Got::Broken);
	CHECK(ends(server_frame(11, "x")) == FrameReader::Got::Broken);
	CHECK(ends(server_frame(9, "x", false)) == FrameReader::Got::Broken);
	CHECK(ends(server_frame(9, std::string(126, 'x'))) == FrameReader::Got::Broken);
	CHECK(ends(std::string("\xC1\x01x", 3)) == FrameReader::Got::Broken);        // an extension
	CHECK(ends(std::string("\x81\x81" "aaaa" "x", 7)) == FrameReader::Got::Broken); // masked

	const std::string f = client_frame(Op::Text, "abcde", 0x04030201);
	CHECK(f == std::string("\x81\x85\x01\x02\x03\x04", 6) + "\x60\x60\x60\x60\x64");
	CHECK_EQ(client_frame(Op::Binary, std::string(300, 'x'), 1).size(), size_t(308));

	std::mt19937 rnd(5);
	for (int i = 0; i < 20000; i++) {
		std::string s(1 + rnd() % 60, '\0');
		for (char &c : s)
			c = static_cast<char>(rnd());
		read_all(s, 1 + rnd() % 9, 100);
	}
}

// ------------------------------------------------------------------------------------------------- messages

static void test_messages()
{
	Hello h;
	const auto text = [&](const std::string &s) { return read_text(bytes(s), s.size(), h); };
	CHECK(text("{\"hello\":1,\"width\":1920,\"height\":1080,\"new\":[1]}") == TextKind::Hello);
	CHECK(h.width == 1920 && h.height == 1080);
	CHECK(text("{\"hello\":1,\"width\":4096,\"height\":2304}") == TextKind::Hello);
	CHECK(text("{\"hello\":2}") == TextKind::Newer);
	for (const char *other : {"{\"alive\":5}", "{}", "[]", "7", "", "nonsense", "{\"hello\"", "\xFF\xFE"})
		CHECK(text(other) == TextKind::Other);
	CHECK(text(std::string(5000, '[')) == TextKind::Other);
	for (const char *bad : {"{\"hello\":1}", "{\"hello\":1,\"width\":0,\"height\":5}", "{\"hello\":1,\"width\":-5,\"height\":5}",
				"{\"hello\":1,\"width\":4097,\"height\":5}", "{\"hello\":1,\"width\":4096,\"height\":2305}",
				"{\"hello\":1,\"width\":1.5,\"height\":5}", "{\"hello\":1,\"width\":\"5\",\"height\":5}",
				"{\"hello\":1,\"width\":1e300,\"height\":5}", "{\"hello\":\"1\",\"width\":5,\"height\":5}", "{\"hello\":0}"})
		CHECK(text(bad) == TextKind::Bad);

	h = {100, 50};
	PictureHead p;
	const auto head = [&](const std::string &s) { return read_picture_head(bytes(s), s.size(), h, p); };
	CHECK(head(picture_message(0x01020304, true, 1, 2, 99, 48, "x")) == PictureKind::Picture);
	CHECK(p.whole && p.number == 0x01020304 && p.x == 1 && p.y == 2 && p.width == 99 && p.height == 48);
	std::string flags = picture_message(1, false, 0, 0, 1, 1, "x");
	flags[7] = '\x40'; // a flag that is not known yet
	CHECK(head(flags) == PictureKind::Picture && !p.whole);
	CHECK(head(picture_message(1, true, 0, 0, 1, 1, "x", 2)) == PictureKind::Newer);
	CHECK(head("RVPX and more than twenty bytes") == PictureKind::Other);
	CHECK(head("RVP") == PictureKind::Other && head("") == PictureKind::Other);
	CHECK(head("RVPW") == PictureKind::Bad);
	CHECK(head(picture_message(1, true, 0, 0, 1, 1, "")) == PictureKind::Bad);
	CHECK(head(picture_message(1, true, 0, 0, 1, 1, "x", 0)) == PictureKind::Bad);
	for (const auto &r : std::vector<std::vector<uint32_t>>{{0, 0, 0, 1}, {0, 0, 1, 0}, {1, 0, 100, 1}, {0, 1, 1, 50}, {65535, 65535, 65535, 65535}})
		CHECK(head(picture_message(1, true, r[0], r[1], r[2], r[3], "x")) == PictureKind::Bad);
	h = {};
	CHECK(head(picture_message(1, true, 0, 0, 1, 1, "x")) == PictureKind::Bad);

	CHECK(max_picture_message({1920, 1080}) > 1920 * 1080 * 4 + 1080 + 1000);
	CHECK(max_picture_message({4096, 2304}) < 45000000);
	CHECK_STR(greeting(1920, 1080), "{\"page\":1,\"width\":1920,\"height\":1080,\"h264\":false}");
	CHECK_STR(shown(4294967295u), "{\"shown\":4294967295}");
}

static void test_texts()
{
	Status s;
	s.place = "192.168.1.20:8088";
	s.width = 1920;
	s.height = 1080;
	for (int i = 0; i <= static_cast<int>(State::Newer); i++) {
		s.state = static_cast<State>(i);
		CHECK(status_text(s).size() > 15);
	}
	CHECK(contains(status_text(s), "tried again by itself"));
	s.state = State::NotAllowed; // only on macOS
	CHECK(contains(status_text(s), s.place) && contains(status_text(s), "Local Network") && is_problem(s.state));
	s.state = State::Connecting;
	CHECK_STR(status_text(s), "Connecting to 192.168.1.20:8088 ...");
	s.place.clear();
	CHECK_STR(status_text(s), "Connecting ...");
	s.place = "192.168.1.20:8088";
	s.state = State::Receiving;
	CHECK_STR(status_text(s), "Receiving 1920x1080. Nothing changes now.");
	s.rate = 29.96;
	s.kbps = 3540;
	CHECK_STR(status_text(s), "Receiving 1920x1080, 30 pictures a second, 3.5 Mbit/s.");
	s.rate = 0.5;
	s.kbps = 80;
	CHECK_STR(status_text(s), "Receiving 1920x1080, 0.5 pictures a second, 80 kbit/s.");
	s.slow_network = true;
	CHECK(contains(status_text(s), "Too slow") && contains(status_text(s), "cable"));
	s.slow_network = false;
	s.slow_pc = true;
	CHECK(contains(status_text(s), "Too slow: this PC"));
	s.state = State::RefusedOther;
	s.http = 421;
	CHECK(contains(status_text(s), "421"));
	CHECK(is_problem(State::WrongAddress) && !is_problem(State::Waiting) && !is_problem(State::NoAddress));
	int before = 0;
	for (int i = 1; i <= 6; i++) {
		CHECK(pause_ms(i) > before);
		before = pause_ms(i);
	}
	CHECK_EQ(pause_ms(1000), 10000);
}

// ------------------------------------------------------------------------------------------------- PNG

static bool decode(std::string png, uint32_t w, uint32_t h, std::vector<uint8_t> &out)
{
	return decode_png(reinterpret_cast<uint8_t *>(png.data()), png.size(), w, h, out);
}

static uint8_t times(unsigned c, unsigned a)
{
	return static_cast<uint8_t>((c * a + 127) / 255);
}

static void test_png(const char *cases)
{
	CHECK_EQ(crc32(bytes("123456789"), 9), 0xCBF43926u);
	std::vector<uint8_t> out;
	const Rgba half{200, 100, 50, 128};
	const auto pixel = [&](uint32_t x, uint32_t) { return x ? half : Rgba{255, 0, 7, 255}; };
	const std::string png = make_png(2, 2, pixel);
	CHECK(decode(png, 2, 2, out));
	CHECK(out == std::vector<uint8_t>({255, 0, 7, 255, 100, 50, 25, 128, 255, 0, 7, 255, 100, 50, 25, 128}));

	const std::string data = png_chunk("IDAT", stored_zlib(std::string(9, '\0'))), end = png_chunk("IEND", "");
	const std::string start = kPngSignature + png_head(2, 1);
	CHECK(decode(start + data + end, 2, 1, out));
	CHECK(!decode(start + data + end, 1, 2, out));
	CHECK(!decode(start + data, 2, 1, out));
	CHECK(!decode(start + end, 2, 1, out));
	CHECK(!decode(data + end, 2, 1, out));
	CHECK(!decode(kPngSignature + data + end, 2, 1, out));
	CHECK(!decode(start + png_head(2, 1) + data + end, 2, 1, out));
	CHECK(!decode(start + png_chunk("NEWX", "x") + data + end, 2, 1, out)); // must be understood
	CHECK(decode(start + png_chunk("newX", "x") + data + end, 2, 1, out));
	CHECK(!decode(start + data + png_chunk("newX", "") + data + end, 2, 1, out));
	CHECK(!decode(kPngSignature + png_head(2, 1, 16) + data + end, 2, 1, out));
	CHECK(!decode(kPngSignature + png_head(2, 1, 8, 3) + data + end, 2, 1, out));
	CHECK(!decode(kPngSignature + png_head(2, 1, 8, 6, 1) + data + end, 2, 1, out));
	std::string damaged = start + data + end;
	damaged[50] = static_cast<char>(damaged[50] ^ 1);
	CHECK(!decode(damaged, 2, 1, out)); // the check sum of the chunk
	for (size_t n = 0; n < png.size(); n++)
		CHECK(!decode(png.substr(0, n), 2, 2, out));

	// Blocks without content cost time and no output: a few are fine, a message full of them is not.
	{
		std::string rows("\x78\x01", 2); // from a packer that ends its blocks after each row, and with two empty ones
		const uint32_t tall = 4096;
		for (uint32_t y = 0; y < tall; y++) {
			rows += std::string("\x00\x05\x00\xFA\xFF\x00", 6) + std::string("\x01\x02\x03\xFF", 4);
			rows += std::string("\x02\x00\x00\x00\xFF\xFF", 6);
		}
		rows += std::string("\x01\x00\x00\xFF\xFF", 5);
		CHECK(decode(kPngSignature + png_head(1, tall) + png_chunk("IDAT", rows) + end, 1, tall, out));
		CHECK(out.size() == tall * 4 && out[tall * 4 - 2] == 3);

		const std::string bomb = kPngSignature + png_head(4096, 2304) + png_chunk("IDAT", "\x78\x01" + empty_blocks(30000000)) + end;
		const auto begin = std::chrono::steady_clock::now();
		CHECK(!decode(bomb, 4096, 2304, out));
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
		std::printf("a message of %zu bytes that is full of empty blocks was refused after %ld ms\n", bomb.size(), static_cast<long>(ms));
		CHECK(ms < 5000); // it was minutes
	}
	// It stops when it is asked to.
	{
		std::string copy = png;
		int asked = 0;
		uint8_t *const at = reinterpret_cast<uint8_t *>(copy.data());
		CHECK(!decode_png(at, copy.size(), 2, 2, out, [&] { return ++asked == 1; }) && asked == 1);
		copy = png;
		asked = 0;
		CHECK(!decode_png(at, copy.size(), 2, 2, out, [&] { return ++asked == 2; }) && asked == 2);
		copy = png;
		CHECK(decode_png(at, copy.size(), 2, 2, out, [] { return false; }));
	}

#ifdef NET_PICTURE_CASES
	if (!cases)
		cases = NET_PICTURE_CASES;
#endif
	if (!cases) {
		std::printf("no file of compressed pictures was given; those are not tested\n");
		return;
	}
	FILE *f = std::fopen(cases, "rb");
	CHECK(f != nullptr);
	if (!f)
		return;
	uint32_t c[4];
	int good = 0, refused = 0, any = 0;
	while (std::fread(c, 4, 4, f) == 4) {
		std::string p(c[3], '\0');
		CHECK_EQ(std::fread(p.data(), 1, p.size(), f), p.size());
		const bool ok = decode(p, c[1], c[2], out);
		if (c[0] == 1) {
			std::string pixels(static_cast<size_t>(c[1]) * c[2] * 4, '\0');
			CHECK_EQ(std::fread(pixels.data(), 1, pixels.size(), f), pixels.size());
			for (size_t i = 0; i < pixels.size(); i += 4)
				for (size_t k = 0; k < 3; k++)
					pixels[i + k] = static_cast<char>(times(static_cast<uint8_t>(pixels[i + k]), static_cast<uint8_t>(pixels[i + 3])));
			CHECK(ok && out.size() == pixels.size() && std::memcmp(out.data(), pixels.data(), pixels.size()) == 0);
			good++;
		} else {
			CHECK(!ok || c[0] == 2);
			(c[0] == 2 ? any : refused)++;
		}
	}
	std::fclose(f);
	std::printf("PNG: %d good, %d refused, %d damaged at random\n", good, refused, any);
	CHECK(good >= 70 && refused > 10 && any > 1000);
}

// ------------------------------------------------------------------------------------------------- client

static State state(const Client &c)
{
	return c.status().state;
}
static bool take(Client &c, Part &p)
{
	return wait_until([&] { return c.take(p); }, 3000);
}

// What the doctor hears of words that change and fade, and of moving pictures.
static void test_steady()
{
	struct Seen {
		size_t workloads;
		std::string notes;
		double fps;
	};
	// `pictures` a second of w x h, each time for `on` ms, then nothing until `every` ms are over; for two minutes.
	const auto doctor = [](uint32_t w, uint32_t h, int pictures, int on, int every, size_t size) {
		Steady steady;
		for (int64_t start = 12345; start < 12345 + 120000; start += every)
			for (int i = 0; i * 1000 / pictures < on; i++)
				steady.add(start + i * 1000 / pictures, size, static_cast<uint64_t>(w) * h);
		mcam::DoctorPicture p;
		p.connected = true;
		p.width = 1920;
		p.height = 1080;
		p.pixels_per_second = steady.pixels_per_second();
		p.kbps = steady.kbps();
		const auto s = mcam::build_doctor_section({}, "0.1.0", {}, {}, {p});
		return Seen{s.workloads.size(), s.notes.empty() ? "" : s.notes[0].text, s.workloads.empty() ? 0 : s.workloads[0].fps};
	};
	CHECK_EQ(doctor(1400, 250, 30, 500, 5000, 50000).workloads, size_t(0));   // two lines that fade in
	CHECK_EQ(doctor(1400, 250, 30, 500, 1000, 5000).workloads, size_t(1));    // the same without a rest is moving
	CHECK_EQ(doctor(1920, 1080, 30, 1000, 5000, 300000).workloads, size_t(0)); // whole pages, a second long
	CHECK_EQ(doctor(1920, 1080, 1, 1000, 1000, 100000).workloads, size_t(0));  // a page each second
	CHECK_EQ(doctor(1920, 1080, 30, 9000, 60000, 300000).workloads, size_t(0));
	const Seen film = doctor(1920, 1080, 30, 1000, 1000, 100000);
	CHECK(film.workloads == 1 && std::fabs(film.fps - 30) < 0.5 && contains(film.notes, "up to 24 Mbps"));
	CHECK_EQ(doctor(1920, 1080, 1, 1, 1500, 8000000).workloads, size_t(1)); // few, but large ones, one after the other
	CHECK(Steady().kbps() == 0 && Steady().pixels_per_second() == 0);
}

// A picture that waits is not yet what is shown: until it is taken, the caller still has the one from before.
static void test_client_old_picture()
{
	FakeSender sender, other;
	const auto sends = [](FakeSender &s, uint8_t grey) {
		s.on_receiver([&s, grey] {
			s.hello(16, 9);
			s.filled(1, true, 0, 0, 16, 9, {grey, grey, grey, 255});
		});
	};
	sends(sender, 1);
	Client client;
	Part part;
	client.set_address(sender.address());
	CHECK(take(client, part) && client.visible() && !client.waiting());

	const auto waits_unseen = [&](uint8_t grey) {
		CHECK(!client.visible());
		CHECK(wait_until([&] { return client.waiting(); }, 12000));
		sleep_ms(100);
		CHECK(!client.visible());
		CHECK(client.take(part) && part.pixels[0] == grey && client.visible());
	};
	// The sender was away for longer than a picture may stay.
	sender.stop_listening();
	CHECK(wait_until([&] { return !client.visible(); }, 3500));
	sends(sender, 2);
	CHECK(sender.listen_again());
	waits_unseen(2);
	// Another address, and the whole picture asked for anew.
	sends(other, 3);
	client.set_address(other.address());
	waits_unseen(3);
	client.ask_for_whole();
	waits_unseen(3);
	// A short break: the old picture stays until the new one is taken.
	sends(other, 4);
	other.drop();
	CHECK(wait_until([&] { return client.waiting(); }, 3000));
	CHECK(client.visible() && client.take(part) && part.pixels[0] == 4 && client.visible());
	// Nobody takes it: the old one does not stay for that.
	other.drop();
	CHECK(wait_until([&] { return client.waiting(); }, 3000));
	sleep_ms(kSilenceMs);
	CHECK(!client.visible() && client.take(part) && client.visible());
}

static void test_client()
{
	FakeSender sender;
	Client client;
	Part part;
	CHECK(state(client) == State::NoAddress);
	client.set_address("ws://127.0.0.1");
	CHECK(wait_until([&] { return state(client) == State::BadAddress; }, 1000));
	client.set_address(sender.address());

	// Connected, but no picture yet; then a whole one and a part.
	CHECK(wait_until([&] { return sender.receivers == 1; }, 3000));
	CHECK(contains(sender.request(), "GET /any/kept-to-itself/live HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(sender.port()) + "\r\n"));
	CHECK(sender.hello(8, 4));
	CHECK(wait_until([&] { return state(client) == State::Waiting; }, 1000));
	CHECK(wait_until([&] { return !sender.said().empty(); }, 1000));
	CHECK(contains(sender.said().at(0), "\"page\":1") && contains(sender.said().at(0), "\"h264\":false"));
	CHECK(sender.filled(1, true, 0, 0, 8, 4, {10, 20, 30, 255}));
	CHECK(sender.filled(2, false, 2, 1, 3, 2, {200, 100, 0, 128}));
	CHECK(sender.text("{\"something\":\"new\"}") && sender.send_raw(server_frame(2, "NEWS of another kind"))); // ignored
	sleep_ms(200);
	CHECK(!sender.was_shown(1)); // nobody has taken it, so nothing more is unpacked
	CHECK(take(client, part));
	CHECK(part.whole && part.picture_width == 8 && part.width == 8 && part.height == 4 && part.pixels.size() == 128);
	CHECK(take(client, part));
	CHECK(!part.whole && part.x == 2 && part.y == 1 && part.width == 3 && part.height == 2);
	CHECK(part.pixels.size() == 24 && part.pixels[0] == times(200, 128) && part.pixels[3] == 128);
	CHECK(wait_until([&] { return sender.was_shown(1) && sender.was_shown(2); }, 1000));
	CHECK(state(client) == State::Receiving && client.visible());
	CHECK(client.status().rate > 0 && client.load().kbps >= 0 && client.load().connected);
	CHECK(wait_until([&] { return sender.pongs > 2; }, 2000));

	// A whole picture of which only a part is sent clears the rest.
	CHECK(sender.filled(3, true, 1, 1, 1, 1, {255, 255, 255, 255}));
	CHECK(take(client, part));
	CHECK(part.whole && part.width == 8 && part.height == 4 && part.pixels[0] == 0 && part.pixels[(8 + 1) * 4] == 255 &&
	      part.pixels[(8 + 2) * 4 + 3] == 0);

	// Another size takes the old picture away.
	CHECK(sender.hello(16, 9));
	CHECK(wait_until([&] { return !client.visible() && state(client) == State::Waiting; }, 1000));
	uint32_t w, h;
	client.size(w, h);
	CHECK(w == 16 && h == 9);
	CHECK(sender.filled(4, true, 0, 0, 16, 9, {1, 2, 3, 255}) && take(client, part) && client.visible());

	// A broken connection: the picture stays while the next one is made, and there is no need to clear it.
	sender.on_receiver([&] {
		sender.hello(16, 9);
		sender.filled(5, true, 0, 0, 16, 9, {4, 5, 6, 255});
	});
	sender.drop();
	CHECK(wait_until([&] { return !sender.connected; }, 1000));
	CHECK(client.visible());
	CHECK(take(client, part));
	CHECK(part.pixels[0] == 4 && client.visible() && sender.receivers == 2);
	CHECK(state(client) == State::Receiving);

	// Another connection without a picture: the old one goes, although data comes.
	sender.on_receiver([&] { sender.hello(16, 9); });
	sender.drop();
	CHECK(wait_until([&] { return sender.receivers == 3; }, 3000));
	CHECK(client.visible());
	CHECK(wait_until([&] { return !client.visible(); }, 3500));
	CHECK(sender.connected && state(client) == State::Waiting);

	// Silence, and a message that comes a few bytes at a time, which is none.
	CHECK(sender.filled(6, true, 0, 0, 16, 9, {7, 8, 9, 255}) && take(client, part));
	sender.signs = false;
	sleep_ms(300);
	const std::string slow = server_frame(2, picture_message(7, false, 0, 0, 16, 9, make_png(16, 9, [](uint32_t, uint32_t) { return Rgba{9, 9, 9, 255}; })));
	for (size_t i = 0; i < 9; i++) {
		CHECK(sender.send_raw(slow.substr(i * slow.size() / 9, (i + 1) * slow.size() / 9 - i * slow.size() / 9)));
		sleep_ms(500);
		CHECK(client.visible());
	}
	CHECK(take(client, part) && part.pixels[0] == 9);
	CHECK(client.status().slow_network);
	const int before = sender.receivers;
	sender.on_receiver(nullptr);
	CHECK(wait_until([&] { return !client.visible(); }, 3300));
	CHECK(wait_until([&] { return sender.receivers > before; }, 3000)); // connected again by itself

	// Another address takes the picture away at once.
	sender.signs = true;
	CHECK(sender.hello(16, 9) && sender.filled(8, true, 0, 0, 16, 9, {7, 8, 9, 255}) && take(client, part) && client.visible());
	client.set_address("");
	CHECK(!client.visible());
	CHECK(wait_until([&] { return state(client) == State::NoAddress && !sender.connected; }, 1000));
	CHECK(!sender.unmasked);
}

// What each kind of refusal or damage is called, and that the client goes on afterwards.
static void test_client_trouble()
{
	FakeSender sender;
	Part part;
	const auto becomes = [&](State wanted, const char *what) {
		Client client;
		client.set_address(sender.address());
		const bool ok = wait_until([&] {
			client.take(part);
			return state(client) == wanted;
		}, 7000);
		if (!ok)
			std::printf("%s: '%s'\n", what, status_text(client.status()).c_str());
		CHECK(ok);
		// It tries again.
		const int before = sender.connections;
		if (ok && sender.port() && wanted != State::NobodyListens)
			CHECK(wait_until([&] { return sender.connections > before; }, 4000));
	};
	for (const auto &[http, wanted] : std::vector<std::pair<int, State>>{
		     {404, State::WrongAddress}, {503, State::Full}, {403, State::RefusedOther}, {421, State::RefusedOther}, {200, State::RefusedOther}}) {
		sender.refuse = http;
		becomes(wanted, "HTTP answer");
	}
	sender.refuse = 0;
	sender.mode = FakeSender::Mode::HangUp;
	becomes(State::Lost, "hangs up");
	sender.mode = FakeSender::Mode::Nonsense;
	becomes(State::NotASender, "nonsense");
	sender.mode = FakeSender::Mode::WrongKey;
	becomes(State::NotASender, "wrong key");
	sender.mode = FakeSender::Mode::NoAnswer;
	becomes(State::NotASender, "no answer");
	sender.mode = FakeSender::Mode::Good;

	const std::string one = make_png(4, 4, [](uint32_t, uint32_t) { return Rgba{1, 1, 1, 255}; });
	const auto after_hello = [&](State wanted, const char *what, const std::string &raw) {
		sender.on_receiver([&sender, raw] {
			sender.hello(4, 4);
			sender.send_raw(raw);
		});
		becomes(wanted, what);
	};
	after_hello(State::Damaged, "a part before a whole picture", server_frame(2, picture_message(1, false, 0, 0, 4, 4, one)));
	after_hello(State::Damaged, "outside", server_frame(2, picture_message(1, true, 1, 0, 4, 4, one)));
	after_hello(State::Damaged, "other size inside", server_frame(2, picture_message(1, true, 0, 0, 3, 4, one)));
	after_hello(State::Damaged, "no PNG", server_frame(2, picture_message(1, true, 0, 0, 4, 4, "not a PNG")));
	after_hello(State::Damaged, "too large", std::string("\x82\x7F\x00\x00\x00\x00\x40\x00\x00\x00", 10));
	after_hello(State::Damaged, "a bad size", server_frame(1, "{\"hello\":1,\"width\":100000,\"height\":1}"));
	after_hello(State::Damaged, "a masked frame", std::string("\x81\x81" "aaaa" "x", 7));
	after_hello(State::Newer, "a newer picture", server_frame(2, picture_message(1, true, 0, 0, 4, 4, one, 9)));
	after_hello(State::Newer, "a newer hello", server_frame(1, "{\"hello\":3}"));
	after_hello(State::SwitchedOff, "a goodbye", server_frame(8, ""));
	sender.on_receiver([&] { sender.send_raw(server_frame(2, picture_message(1, true, 0, 0, 4, 4, one))); });
	becomes(State::NotASender, "a picture before the size");
	sender.on_receiver(nullptr);
	becomes(State::NotASender, "signs of life, but no size");
	sender.signs = false;
	becomes(State::Silent, "says nothing");
	sender.stop_listening();
	becomes(State::NobodyListens, "nobody listens");
}

static void test_client_leaves_quickly()
{
	const auto ended_in = [](Client &c) {
		const auto begin = std::chrono::steady_clock::now();
		CHECK(c.stop());
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
	};
	{
		// An address that nobody has (reserved for documents): the connection hangs, or the system knows no way there.
		Client c;
		c.set_address("ws://192.0.2.1:8088/x");
		sleep_ms(300);
		CHECK(ended_in(c) < 500);
	}
	FakeSender sender;
	sender.mode = FakeSender::Mode::NoAnswer;
	{
		Client c;
		c.set_address(sender.address());
		CHECK(wait_until([&] { return sender.connections == 1; }, 2000));
		CHECK(ended_in(c) < 500);
	}
	sender.mode = FakeSender::Mode::Good;
	{
		// While a hostile picture is unpacked, or was just refused.
		const std::string bomb = server_frame(2, picture_message(1, true, 0, 0, 4096, 2304,
			kPngSignature + png_head(4096, 2304) + png_chunk("IDAT", "\x78\x01" + empty_blocks(30000000)) + png_chunk("IEND", "")));
		sender.on_receiver([&] {
			sender.hello(4096, 2304);
			sender.send_raw(bomb);
		});
		Client c;
		c.set_address(sender.address());
		CHECK(wait_until([&] { return sender.receivers == 1; }, 5000)); // all of it is on its way
		sleep_ms(50);
		CHECK(ended_in(c) < 1500);
	}
	sender.on_receiver([&] {
		sender.hello(4, 4);
		sender.filled(1, true, 0, 0, 4, 4, {});
	});
	{
		Client c; // with a picture that nobody takes
		c.set_address(sender.address());
		CHECK(wait_until([&] { return state(c) == State::Receiving; }, 3000));
		CHECK(ended_in(c) < 500);
	}
	{
		Client c; // while an address is typed, only the last one is tried
		c.set_address(sender.address());
		CHECK(wait_until([&] { return state(c) == State::Receiving; }, 3000));
		const int before = sender.connections;
		for (int i = 0; i < 5; i++) {
			c.set_address(sender.address("/typed/" + std::string(static_cast<size_t>(i), 'x')));
			sleep_ms(60);
		}
		CHECK(!c.visible());
		CHECK(wait_until([&] { return state(c) == State::Receiving; }, 3000));
		CHECK_EQ(sender.connections - before, 1);
		CHECK(contains(sender.request(), "/typed/xxxx "));
	}
	// A picture that stands still takes no processor time worth mentioning.
	{
		Client c;
		Part p;
		c.set_address(sender.address());
		CHECK(take(c, p));
		const auto cpu = [] {
			rusage u;
			getrusage(RUSAGE_SELF, &u);
			return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000;
		};
		const auto begin = cpu();
		sleep_ms(2000);
		const auto used = cpu() - begin; // the sender of the test, which looks 100 times a second, is in it
		std::printf("standing still for 2 s: %ld ms of processor time, with the sender\n", static_cast<long>(used));
		CHECK(used < 200);
	}
}

int main(int argc, char **argv)
{
	test_address();
	test_handshake();
	test_frames();
	test_messages();
	test_texts();
	test_png(argc > 1 ? argv[1] : nullptr);
	test_steady();
	test_client();
	test_client_old_picture();
	test_client_trouble();
	test_client_leaves_quickly();
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
