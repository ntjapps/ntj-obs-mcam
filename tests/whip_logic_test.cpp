// Tests of the decisions and texts of "Send program by WHIP" (src/whip/logic.*), of what it uses of the HTTP client, and of
// what the doctor is told about it. No libobs, no network except 127.0.0.1.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "check.hpp"
#include "doctor_section.hpp"
#include "http.hpp"
#include "whip/logic.hpp"

using namespace ntj::whip;

namespace {

bool contains(const std::string &s, const std::string &part)
{
	return s.find(part) != std::string::npos;
}

void test_address()
{
	Address a = parse_address("  192.168.1.20:8080/whip/main \n");
	CHECK(a.ok && !a.https);
	CHECK_STR(a.url, "http://192.168.1.20:8080/whip/main");
	CHECK_STR(a.host, "192.168.1.20");
	CHECK_EQ(a.port, 8080);
	CHECK_STR(a.authority, "192.168.1.20:8080");
	CHECK_STR(a.path, "/whip/main");

	a = parse_address("HTTPS://media.example/live?x=1#part");
	CHECK(a.ok && a.https);
	CHECK_EQ(a.port, 443);
	CHECK_STR(a.url, "https://media.example/live?x=1");
	CHECK_STR(a.path, "/live?x=1");

	a = parse_address("http://[fd00::12]:81");
	CHECK(a.ok);
	CHECK_STR(a.host, "fd00::12");
	CHECK_EQ(a.port, 81);
	CHECK_STR(a.path, "/");
	CHECK_STR(a.url, "http://[fd00::12]:81/");

	a = parse_address("pc?key=1");
	CHECK(a.ok);
	CHECK_EQ(a.port, 80);
	CHECK_STR(a.path, "/?key=1");

	CHECK(!parse_address("").ok);
	CHECK_STR(parse_address("   ").error, ""); // nothing typed is not a mistake
	for (const char *wrong : {"rtmp://pc/live", "http://", "http:///whip", "http://pc:/x", "http://pc:0/x", "http://pc:65536/x",
				  "http://pc:80a/x", "http://pc:123456/x", "http://user:pw@pc/x", "http://my pc/x", "http://[fd00::1/x",
				  "http://[fd00::1]80/x", "http://pc/\"x", "http://pc/\xC3\xA9", "http://fd00::1/x"}) {
		const Address w = parse_address(wrong);
		CHECK(!w.ok && !w.error.empty());
		CHECK(w.url.empty());
		CHECK_STR(clean_address(wrong), wrong); // it stays in the field to be corrected
	}
	CHECK(!parse_address("http://pc/" + std::string(2000, 'a')).ok);
	CHECK_STR(clean_address(" pc:8080/x "), "http://pc:8080/x");
}

void test_token()
{
	CHECK_STR(clean_token("  abc123 "), "abc123");
	CHECK_STR(clean_token("Bearer abc123"), "abc123");
	CHECK_STR(clean_token("bearer   abc123"), "abc123");
	CHECK_STR(clean_token("abc\r\nX-Other: 1"), "abcX-Other:1"); // no second header can be made with it
	CHECK_STR(clean_token("a\xC3\xA9" "b"), "ab");
	CHECK_EQ(clean_token(std::string(5000, 'a')).size(), 1000u);
	CHECK_STR(clean_token(""), "");
}

void test_settings()
{
	Settings d;
	CHECK(!d.enabled && !d.start_with_obs && d.mbps == 10 && d.encoder == EncoderChoice::Card);
	Settings s;
	s.mbps = 0;
	CHECK_EQ(sanitize(s).mbps, kMinMbps);
	s.mbps = 1000;
	CHECK_EQ(sanitize(s).mbps, kMaxMbps);
	s.address = "pc:1/x";
	s.token = "Bearer t";
	s = sanitize(s);
	CHECK_STR(s.address, "http://pc:1/x");
	CHECK_STR(s.token, "t");
	Settings o = s;
	o.enabled = o.start_with_obs = true;
	CHECK(same_connection(s, o)); // the switches alone need no new connection
	o.token = "u";
	CHECK(!same_connection(s, o));
	o = s;
	o.mbps--;
	CHECK(!same_connection(s, o));
	o = s;
	o.encoder = EncoderChoice::X264;
	CHECK(!same_connection(s, o));
	o = s;
	o.address += "y";
	CHECK(!same_connection(s, o));
}

template <class V, class T> bool has(const V &list, const std::string &key, const T &value)
{
	for (const auto &v : list)
		if (v.first == key)
			return v.second == value;
	return false;
}

void test_encoders()
{
	const std::vector<std::string> all = {"obs_x264", "ffmpeg_vaapi_tex", "obs_qsv11_v2", "h264_texture_amf", "obs_nvenc_h264_tex",
					      "obs_nvenc_h264_soft", "com.apple.videotoolbox.videoencoder.h264",
					      "com.apple.videotoolbox.videoencoder.ave.avc"};
	const auto card = encoder_candidates(all, EncoderChoice::Card);
	CHECK_EQ(card.size(), 5u);
	if (card.size() == 5) {
		CHECK_STR(card[0].id, "obs_nvenc_h264_tex");
		CHECK_STR(card[1].id, "h264_texture_amf");
		CHECK_STR(card[2].id, "obs_qsv11_v2");
		CHECK_STR(card[3].id, "com.apple.videotoolbox.videoencoder.ave.avc"); // not Apple's encoder in software
		CHECK_STR(card[4].id, "ffmpeg_vaapi_tex");
	}
	for (const EncoderKind &k : card)
		CHECK(k.id != "obs_x264" && k.doctor != ntj::doctor::Encoder::X264); // never by itself
	CHECK(encoder_candidates({"obs_x264"}, EncoderChoice::Card).empty());
	const auto cpu = encoder_candidates(all, EncoderChoice::X264);
	CHECK(cpu.size() == 1 && cpu[0].id == "obs_x264");
	CHECK(encoder_candidates({}, EncoderChoice::X264).empty());

	std::vector<EncoderKind> kinds = card;
	kinds.insert(kinds.end(), cpu.begin(), cpu.end());
	for (const EncoderKind &k : kinds) {
		const EncoderSettings s = encoder_settings(k, 12);
		CHECK(has(s.strings, "rate_control", "CBR"));
		CHECK(has(s.ints, "bitrate", 12000LL));
		CHECK(has(s.ints, "keyint_sec", 1LL));
		CHECK(has(s.ints, "bf", 0LL));
		CHECK(has(s.bools, "repeat_headers", true));
		// The name of the profile, but its number for VAAPI, and never both.
		const bool vaapi = k.id == "ffmpeg_vaapi_tex";
		CHECK(has(s.strings, "profile", "high") == !vaapi);
		CHECK(has(s.ints, "profile", 100LL) == vaapi);
		CHECK_EQ(std::count_if(s.strings.begin(), s.strings.end(), [](const auto &v) { return v.first == "profile"; }), vaapi ? 0 : 1);
	}
	CHECK(has(encoder_settings(card[0], 10).strings, "tune", "ull"));
	CHECK(has(encoder_settings(card[0], 10).bools, "lookahead", false));
	CHECK(has(encoder_settings(card[1], 10).strings, "ffmpeg_opts", "LowLatencyInternal=true"));
	CHECK(has(encoder_settings(card[2], 10).strings, "latency", "ultra-low"));
	CHECK(has(encoder_settings(card[3], 10).bools, "bframes", false));
	CHECK(has(encoder_settings(cpu[0], 10).strings, "tune", "zerolatency"));
	CHECK(has(encoder_settings(cpu[0], 0).ints, "bitrate", 1000LL));
}

void test_tries()
{
	CHECK(failure_from_status(401) == Failure::Unauthorized);
	CHECK(failure_from_status(403) == Failure::Forbidden);
	CHECK(failure_from_status(404) == Failure::NotFound);
	CHECK(failure_from_status(409) == Failure::Busy);
	CHECK(failure_from_status(503) == Failure::TooMany);
	// The question has no real offer, so what the server says about the offer means nothing.
	for (int status : {200, 201, 400, 415, 422, 500})
		CHECK(failure_from_status(status) == Failure::Refused);

	int last = 0;
	for (int n = 1; n <= 7; n++) {
		CHECK(retry_pause_ms(n) > last);
		last = retry_pause_ms(n);
	}
	CHECK_EQ(retry_pause_ms(1), 2000);
	CHECK_EQ(last, 30000);
	CHECK_EQ(retry_pause_ms(1000000), 30000);
	CHECK_EQ(retry_pause_ms(0), 2000);

	CHECK(gives_up(Failure::Unauthorized, false, 1));
	CHECK(gives_up(Failure::Forbidden, false, 1));
	for (Failure f : {Failure::Unreachable, Failure::NoAnswer, Failure::NotFound, Failure::Busy, Failure::TooMany, Failure::Refused,
			  Failure::NoPicture, Failure::Lost, Failure::NoEncoder, Failure::Internal})
		CHECK(!gives_up(f, false, 1000));
	CHECK(!gives_up(Failure::Refused, true, 2));
	CHECK(gives_up(Failure::Refused, true, 3));
	CHECK(!gives_up(Failure::Unreachable, true, 1000));
	CHECK(!gives_up(Failure::NotAllowed, true, 1000)); // it goes on by itself after "Allow"

	// With https only refusals in a row count, not the failures before them.
	const auto fails = [](Tries &t, Failure f) { return t.failed(f, true, false, 0); };
	Tries t;
	CHECK(!fails(t, Failure::Unreachable) && !fails(t, Failure::Unreachable) && !fails(t, Failure::NoAnswer));
	CHECK(!fails(t, Failure::Refused));
	CHECK_EQ(t.pause_ms(), retry_pause_ms(4)); // the pauses grow with every failure
	CHECK(!fails(t, Failure::Refused));
	CHECK(!fails(t, Failure::Unreachable)); // begins again
	CHECK(!fails(t, Failure::Refused) && !fails(t, Failure::Refused));
	CHECK(fails(t, Failure::Refused));
	// The server took these settings once: it still holds the old connection, and the token is not wrong.
	t = Tries();
	CHECK(!t.failed(Failure::Lost, true, true, kSteadyMs));
	CHECK_EQ(t.pause_ms(), retry_pause_ms(1));
	for (int i = 0; i < 20; i++)
		CHECK(!fails(t, Failure::Refused));
	CHECK(t.failed(Failure::Unauthorized, false, false, 0));
	// A long time of sending makes the pauses short again, a short one does not.
	CHECK(!t.failed(Failure::Lost, false, true, kSteadyMs));
	CHECK_EQ(t.pause_ms(), retry_pause_ms(1));
	CHECK(!t.failed(Failure::Lost, false, true, 1000));
	CHECK_EQ(t.pause_ms(), retry_pause_ms(2));
}

void test_texts()
{
	StateInput in;
	in.address_ok = false;
	CHECK_STR(build_state_text(in).headline, "Off. Type the server address first.");
	in.enabled = true;
	CHECK_STR(build_state_text(in).headline, "Type the server address first.");
	CHECK(build_state_text(in).tone == Tone::Warning);
	in.address_error = "The port in the server address is not a number.";
	CHECK_STR(build_state_text(in).headline, in.address_error);
	in.obs_has_whip = false;
	CHECK(contains(build_state_text(in).headline, "This OBS cannot send by WHIP"));
	CHECK(build_state_text(in).tone == Tone::Bad);

	in = StateInput();
	CHECK_STR(build_state_text(in).headline, "Off.");
	in.enabled = true;
	CHECK_STR(build_state_text(in).headline, "Connecting...");
	in.phase = Phase::Accepted;
	CHECK(contains(build_state_text(in).headline, "accepted"));
	in.nothing_passes = true;
	CHECK(contains(build_state_text(in).headline, "firewall") && contains(build_state_text(in).headline, "UDP"));
	in.nothing_passes = false;

	in.phase = Phase::Sending;
	in.encoder = "NVENC";
	in.height = 1080;
	in.fps = 60000.0 / 1001;
	in.mbps = 10.04;
	CHECK_STR(build_state_text(in).headline, "Sending 1080p60, 10 Mbps, encoder NVENC. No pictures lost on this PC.");
	CHECK(build_state_text(in).tone == Tone::Normal);
	in.lost = 1;
	CHECK(contains(build_state_text(in).headline, "1 picture lost"));
	in.lost = 12;
	in.mbps = 0.8;
	CHECK(contains(build_state_text(in).headline, "0.8 Mbps") && contains(build_state_text(in).headline, "12 pictures lost"));
	CHECK(build_state_text(in).tone == Tone::Warning);

	// Every failure has its own sentence, says what happens next, and none is empty.
	std::vector<std::string> seen;
	for (Failure f : {Failure::Unreachable, Failure::NotAllowed, Failure::NoAnswer, Failure::Unauthorized, Failure::Forbidden,
			  Failure::NotFound, Failure::Busy, Failure::TooMany, Failure::Refused, Failure::NoPicture, Failure::Lost, Failure::NoEncoder,
			  Failure::Internal}) {
		StateInput w;
		w.enabled = true;
		w.failure = f;
		w.phase = Phase::Waiting;
		w.retry_in_s = 5;
		std::string s = build_state_text(w).headline;
		CHECK(contains(s, "It is tried again after 5 s."));
		w.retry_in_s = 0; // OBS is still ending the connection
		CHECK(contains(build_state_text(w).headline, "It is tried again in a moment."));
		CHECK(std::find(seen.begin(), seen.end(), s) == seen.end());
		seen.push_back(s);
		w.phase = Phase::Stopped;
		s = build_state_text(w).headline;
		CHECK(contains(s, "not tried again until you change a setting"));
		CHECK(build_state_text(w).tone == Tone::Bad);
	}
	in = StateInput();
	in.enabled = true;
	in.phase = Phase::Waiting;
	in.failure = Failure::NoEncoder;
	in.detail = "Too many sessions";
	CHECK(contains(build_state_text(in).headline, "graphics card") && contains(build_state_text(in).headline, "if you choose it"));
	CHECK(build_state_text(in).notes.size() == 1 && contains(build_state_text(in).notes[0], "Too many sessions"));
	in.choice = EncoderChoice::X264;
	CHECK(!contains(build_state_text(in).headline, "graphics card"));
	in.failure = Failure::Refused;
	CHECK(!contains(build_state_text(in).headline, "token"));
	in.https = true;
	CHECK(contains(build_state_text(in).headline, "token may be wrong"));
}

#ifndef _WIN32
void test_http()
{
	const std::atomic<bool> never{false}, stopped{true};
	const int fd = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a;
	std::memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t len = sizeof(a);
	CHECK(bind(fd, reinterpret_cast<sockaddr *>(&a), len) == 0);
	CHECK(getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) == 0);
	const int port = ntohs(a.sin_port);
	bool no_route = true;
	CHECK(!mcam::tcp_reachable("127.0.0.1", port, 1000, never, no_route) && !no_route); // nobody listens yet
	CHECK(listen(fd, 4) == 0);
	CHECK(mcam::tcp_reachable("127.0.0.1", port, 1000, never, no_route) && !no_route);
	CHECK(!mcam::tcp_reachable("127.0.0.1", port, 1000, stopped, no_route));

	// The question after a refusal: the token goes along as a header line of its own.
	std::string request;
	std::thread server([&] {
		close(accept(fd, nullptr, nullptr)); // the one of tcp_reachable
		const int c = accept(fd, nullptr, nullptr);
		char buf[2048];
		const ssize_t n = recv(c, buf, sizeof(buf), 0);
		request.assign(buf, n > 0 ? static_cast<size_t>(n) : 0);
		const char answer[] = "HTTP/1.1 409 Conflict\r\nContent-Length: 0\r\n\r\n";
		CHECK(send(c, answer, sizeof(answer) - 1, 0) > 0);
		close(c);
	});
	const mcam::HttpResult r = mcam::http_post("127.0.0.1", port, "pc:1", "/whip/x", "application/sdp", "v=0\r\n", mcam::HttpLimits(),
						   never, "Authorization: Bearer abc\r\n");
	server.join();
	close(fd);
	CHECK(r.ok && failure_from_status(r.status) == Failure::Busy);
	CHECK(contains(request, "POST /whip/x HTTP/1.1\r\n") && contains(request, "\r\nContent-Type: application/sdp\r\n"));
	CHECK(contains(request, "\r\nAuthorization: Bearer abc\r\n") && contains(request, "\r\n\r\nv=0\r\n"));
}
#endif

void test_doctor()
{
	using namespace ntj::doctor;
	mcam::DoctorWhip w;
	w.width = 1920;
	w.height = 1080;
	w.fps = 30;
	w.mbps = 10;
	auto section = [&] { return mcam::build_doctor_section({}, "0.1.0", mcam::DoctorNdi(), w); };
	CHECK(section().workloads.empty() && section().notes.empty()); // off: nothing to say
	w.on = true;
	Section s = section();
	CHECK(s.workloads.empty()); // the card's encoder is not known before the first connection
	CHECK(s.notes.size() == 1 && contains(s.notes[0].text, "10 Mbps in your local network"));
	CHECK(s.network_up_kbps && *s.network_up_kbps == 0); // it is not the internet upload

	w.sending = true;
	w.encoder = Encoder::Nvenc;
	s = section();
	CHECK_EQ(s.workloads.size(), 1u);
	if (!s.workloads.empty()) {
		const Workload &l = s.workloads[0];
		CHECK(l.kind == Kind::Encode && l.encoder == Encoder::Nvenc && l.active && l.no_fallback);
		CHECK(l.width == 1920 && l.height == 1080 && l.fps == 30 && l.bitrate_kbps == 10000 && l.bframes == 0);
	}
	const ParseResult back = parse_section(section_to_json(s), "mcam");
	CHECK(back.ok && back.problems.empty() && back.section.workloads.size() == 1 && back.section.notes.size() == 1);

	w.encoder = Encoder::None; // VAAPI or VideoToolbox: never counted as x264, but the doctor says that it is there
	s = section();
	CHECK(s.workloads.empty());
	CHECK(s.notes.size() == 2 && contains(s.notes[0].text, "does not know"));

	w.on_card = false;
	w.sending = false;
	w.encoder = Encoder::None;
	s = section();
	CHECK(s.workloads.size() == 1 && s.workloads[0].encoder == Encoder::X264 && s.workloads[0].preset == "veryfast" &&
	      !s.workloads[0].active);
}

} // namespace

int main()
{
	test_address();
	test_token();
	test_settings();
	test_encoders();
	test_tries();
	test_texts();
#ifndef _WIN32
	test_http();
#endif
	test_doctor();
	std::printf("whip_logic_test: %d passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
