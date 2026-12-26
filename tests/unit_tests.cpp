// Unit tests of everything that needs no libobs.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "../src/decision.hpp"
#include "../src/doctor/estimate.hpp"
#include "../src/doctor/section.hpp"
#include "../src/doctor_section.hpp"
#include "../src/http.hpp"
#include "../src/poller.hpp"
#include "check.hpp"

using namespace mcam;

void test_discovery(); // discovery_tests.cpp

// ---------------------------------------------------------------- helpers

static RawStatus good_raw(const char *protocol = "webrtc")
{
	RawStatus r;
	r.app = RawValue::string("ntj-mcam");
	r.api = RawValue::integer(1);
	r.name = RawValue::string("Cam 1");
	r.live = RawValue::boolean(true);
	r.protocol = RawValue::string(protocol);
	r.width = RawValue::integer(1280);
	r.height = RawValue::integer(720);
	r.srt = RawValue::object();
	r.srt_latency_ms = RawValue::integer(120);
	r.srt_to_you = RawValue::boolean(true);
	r.ndi = RawValue::object();
	r.ndi_source = RawValue::string("PIXEL-8 (NTJ MCam)");
	return r;
}

static PhoneStatus status_of(Protocol p, bool live = true)
{
	PhoneStatus s;
	s.live = live;
	s.protocol = p;
	s.width = 1280;
	s.height = 720;
	s.srt_latency_ms = 120;
	s.srt_to_you = true;
	s.ndi_source = "PIXEL-8 (NTJ MCam)";
	return s;
}

static Observation seen(const PhoneStatus &s, int64_t at)
{
	Observation o;
	o.last_ok = s;
	o.last_ok_ms = at;
	return o;
}

static const Setting *find(const ChildSpec &c, const char *key)
{
	for (const Setting &s : c.settings) {
		if (s.key == key)
			return &s;
	}
	return nullptr;
}

static Settings cfg(const char *addr = "192.168.1.20", int srt = 9999)
{
	Settings s;
	s.address = addr;
	s.srt_port = srt;
	return s;
}

// ------------------------------------------------------------------ address

static void test_address()
{
	auto a = parse_address("192.168.1.20");
	CHECK(a && a->host == "192.168.1.20" && a->port == 8080);
	a = parse_address("  pixel-8.local:9090 ");
	CHECK(a && a->host == "pixel-8.local" && a->port == 9090);
	CHECK_STR(a->authority(), "pixel-8.local:9090");
	a = parse_address("[fe80::1]:8081");
	CHECK(a && a->ipv6 && a->host == "fe80::1" && a->port == 8081);
	CHECK_STR(a->authority(), "[fe80::1]:8081");
	a = parse_address("[::1]");
	CHECK(a && a->port == 8080);

	const char *bad[] = {"",
			     "   ",
			     "host/path",
			     "host?x=1",
			     "http://host",
			     "host:0",
			     "host:65536",
			     "host:80a",
			     "host:",
			     "ho st",
			     "host\r\nX: y",
			     "host#frag",
			     "user@host",
			     "::1",
			     "[::1",
			     "[::1]x",
			     "[zz::1]",
			     "-host",
			     "host-",
			     "a..b",
			     ".host",
			     "host:80:90",
			     "h\xc3\xb6st",
			     "ho_st"};
	for (const char *b : bad) {
		CHECK(!parse_address(b));
	}
	CHECK(!parse_address(std::string(254, 'a')));
	CHECK(!parse_address(std::string(64, 'a') + ".com"));
	CHECK(!parse_address(std::string("a\0b", 3)));

	// the phone wants an IP address in the Host header
	CHECK(parse_address("192.168.1.20")->is_ip());
	CHECK(parse_address("[fe80::1]")->is_ip());
	CHECK(!parse_address("pixel-8.local")->is_ip());
	CHECK(!parse_address("localhost")->is_ip());
	CHECK(!parse_address("1.2.3")->is_ip());
	CHECK(!parse_address("1.2.3.4.5")->is_ip());
	CHECK(!parse_address("256.1.1.1")->is_ip());
	CHECK(!parse_address("1.2.3.4a")->is_ip());
	CHECK(!parse_address("1234.1.1.1")->is_ip());
}

// --------------------------------------------------------------- validation

static void test_validation()
{
	ValidationResult v = validate_status(good_raw());
	CHECK(v.failure == Failure::None && v.status.live && v.status.protocol == Protocol::WebRtc);
	CHECK_EQ(v.status.width, 1280);

	v = validate_status(good_raw("srt"));
	CHECK(v.failure == Failure::None && v.status.srt_latency_ms == 120 && v.status.srt_to_you);

	v = validate_status(good_raw("ndi"));
	CHECK(v.failure == Failure::None && v.status.ndi_source == "PIXEL-8 (NTJ MCam)");

	{ // other app, no app, app of the wrong type
		RawStatus r = good_raw();
		r.app = RawValue::string("other");
		CHECK(validate_status(r).failure == Failure::NotMcam);
		r.app = RawValue();
		CHECK(validate_status(r).failure == Failure::NotMcam);
		r.app = RawValue::integer(1);
		CHECK(validate_status(r).failure == Failure::NotMcam);
	}
	{ // api
		RawStatus r = good_raw();
		r.api = RawValue::integer(2);
		CHECK(validate_status(r).failure == Failure::WrongApi);
		r.api = RawValue::string("1");
		CHECK(validate_status(r).failure == Failure::WrongApi);
		r.api = RawValue::real(1.0);
		CHECK(validate_status(r).failure == Failure::WrongApi);
		r.api = RawValue();
		CHECK(validate_status(r).failure == Failure::WrongApi);
	}
	{ // protocol
		RawStatus r = good_raw();
		r.protocol = RawValue::string("rtmp");
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.protocol = RawValue::string("WebRTC");
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.protocol = RawValue::integer(1);
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.protocol = RawValue();
		CHECK(validate_status(r).failure == Failure::Invalid);
	}
	{ // live
		RawStatus r = good_raw();
		r.live = RawValue::string("true");
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.live = RawValue::integer(1);
		CHECK(validate_status(r).failure == Failure::Invalid);
	}
	{ // codec: these five and nothing else, never an error
		const struct { const char *code; Codec codec; } known[] = {
			{"h265", Codec::H265}, {"h264", Codec::H264}, {"vp8", Codec::Vp8}, {"vp9", Codec::Vp9}, {"av1", Codec::Av1}};
		for (const auto &k : known) {
			for (const char *protocol : {"webrtc", "srt", "ndi"}) {
				RawStatus r = good_raw(protocol);
				r.codec = RawValue::string(k.code);
				v = validate_status(r);
				CHECK(v.failure == Failure::None && v.status.codec == k.codec);
			}
		}
		const RawValue odd[] = {RawValue(), RawValue::null(), RawValue::object(), RawValue::integer(265), RawValue::real(1.5),
					RawValue::boolean(true), RawValue::string(""), RawValue::string("H265"), RawValue::string("h265 "),
					RawValue::string("hevc"), RawValue::string("<b>h265</b>"), RawValue::string(std::string("h265\0x", 6)),
					RawValue::string(std::string(100000, 'h'))};
		for (const RawValue &o : odd) {
			RawStatus r = good_raw();
			r.codec = o;
			v = validate_status(r);
			CHECK(v.failure == Failure::None && v.status.live && v.status.codec == Codec::None);
		}
		RawStatus off = good_raw(); // nothing is sent, so nothing is in use
		off.live = RawValue::boolean(false);
		off.codec = RawValue::string("h265");
		CHECK(validate_status(off).status.codec == Codec::None);
	}
	{ // sizes
		const int64_t bad[] = {0, -1, 7681, 100000, 9223372036854775807LL};
		for (int64_t b : bad) {
			RawStatus r = good_raw();
			r.width = RawValue::integer(b);
			CHECK(validate_status(r).failure == Failure::Invalid);
			r = good_raw();
			r.height = RawValue::integer(b);
			CHECK(validate_status(r).failure == Failure::Invalid);
		}
		RawStatus r = good_raw();
		r.width = RawValue::integer(7680);
		r.height = RawValue::integer(1);
		CHECK(validate_status(r).failure == Failure::None);
		r.width = RawValue::real(1280.0);
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.width = RawValue::string("1280");
		CHECK(validate_status(r).failure == Failure::Invalid);
	}
	{ // latency
		RawStatus r = good_raw("srt");
		r.srt_latency_ms = RawValue::integer(0);
		CHECK(validate_status(r).failure == Failure::None);
		r.srt_latency_ms = RawValue::integer(10000);
		CHECK(validate_status(r).failure == Failure::None);
		r.srt_latency_ms = RawValue::integer(10001);
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.srt_latency_ms = RawValue::integer(-1);
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.srt_latency_ms = RawValue();
		CHECK(validate_status(r).failure == Failure::Invalid);
		r = good_raw("srt");
		r.srt = RawValue();
		CHECK(validate_status(r).failure == Failure::Invalid);
		r = good_raw("srt");
		r.srt_to_you = RawValue::integer(1);
		CHECK(validate_status(r).failure == Failure::Invalid);
	}
	{ // an SRT block that is wrong does not matter for WebRTC
		RawStatus r = good_raw("webrtc");
		r.srt = RawValue();
		r.srt_latency_ms = RawValue::integer(-5);
		CHECK(validate_status(r).failure == Failure::None);
	}
	{ // ndi source
		RawStatus r = good_raw("ndi");
		r.ndi_source = RawValue::null();
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.ndi_source = RawValue::object(); // libobs reads JSON null as an empty object
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.ndi_source = RawValue::string("");
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.ndi_source = RawValue::string("a\nb");
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.ndi_source = RawValue::string(std::string(257, 'x'));
		CHECK(validate_status(r).failure == Failure::Invalid);
		r.ndi_source = RawValue::string(std::string(256, 'x'));
		CHECK(validate_status(r).failure == Failure::None);
		r = good_raw("ndi");
		r.ndi = RawValue();
		CHECK(validate_status(r).failure == Failure::Invalid);
		// not live: the source name is not needed
		r = good_raw("ndi");
		r.live = RawValue::boolean(false);
		r.ndi_source = RawValue::null();
		CHECK(validate_status(r).failure == Failure::None);
	}
}

static void test_phone_name()
{
	RawStatus r = good_raw();
	CHECK_STR(validate_status(r).status.name, "Cam 1");
	r.name = RawValue::string("Kamera Jos\xc3\xa9");
	CHECK_STR(validate_status(r).status.name, "Kamera Jos\xc3\xa9");
	// OBS would show this as a picture or a link
	r.name = RawValue::string("<b>Cam</b>");
	CHECK_STR(validate_status(r).status.name, "(b)Cam(/b)");
	// one that cannot be shown is left out, the phone still works
	for (const RawValue &bad : {RawValue(), RawValue::null(), RawValue::integer(1), RawValue::string(""),
				    RawValue::string("a\nb"), RawValue::string(std::string(201, 'x'))}) {
		r.name = bad;
		CHECK(validate_status(r).failure == Failure::None);
		CHECK_STR(validate_status(r).status.name, "");
	}
}

// ----------------------------------------------------------------- decision

static void test_chosen_phone()
{
	const std::string id = "5f0c6f7e9a3b4c1d8e2f7a6b5c4d3e2f";
	const std::string other = "00000000000000000000000000000b0b";
	CHECK(valid_phone_id(id));
	CHECK(!valid_phone_id("") && !valid_phone_id(id + "0") && !valid_phone_id(id.substr(1)) && !valid_phone_id("5F" + id.substr(2)));

	RawStatus raw = good_raw();
	CHECK_STR(validate_status(raw).status.id, ""); // an app from before the discovery
	for (const RawValue &bad : {RawValue::string("nonsense"), RawValue::integer(5), RawValue::null()}) {
		raw.id = bad;
		ValidationResult v = validate_status(raw);
		CHECK(v.failure == Failure::None && v.status.id.empty());
		expect_phone(v, "");
		CHECK(v.failure == Failure::None);
		expect_phone(v, id);
		CHECK(v.failure == Failure::OtherPhone);
	}
	raw.id = RawValue::string(id);
	ValidationResult v = validate_status(raw);
	CHECK_STR(v.status.id, id);
	expect_phone(v, id);
	CHECK(v.failure == Failure::None && v.status.live);
	expect_phone(v, other);
	CHECK(v.failure == Failure::OtherPhone && !v.status.live && v.status.id.empty());
	v.failure = Failure::Invalid; // the first reason stays
	expect_phone(v, id);
	CHECK(v.failure == Failure::Invalid);

	Settings s = cfg();
	s.tally = Tally::Program;
	CHECK_STR(receiver_body(s), "{\"srtPort\":9999,\"tally\":\"program\"}");
	s.phone_id = id;
	CHECK_STR(receiver_body(s), "{\"srtPort\":9999,\"tally\":\"program\",\"phone\":\"" + id + "\"}");
	s.phone_id = "\",\"x\":\"";
	CHECK_STR(receiver_body(s), "{\"srtPort\":9999,\"tally\":\"program\"}");

	const Availability all;
	s.phone_id = id;
	PhoneStatus st = status_of(Protocol::WebRtc);
	st.id = id;
	Decision d = decide(s, seen(st, 1000), 1100, all);
	CHECK(d.child.has_value());
	st.id = other;
	d = decide(s, seen(st, 1000), 1100, all);
	CHECK(!d.child && d.phone_name.empty());
	CHECK_STR(d.status, "Another phone has this address now, looking for the chosen phone");
	s.phone_name = "Cam 1";
	Observation o;
	o.last_failure = Failure::OtherPhone;
	CHECK_STR(decide(s, o, 1000, all).status, "Another phone has this address now, looking for Cam 1");
	CHECK(must_search(s, o, 1000));
	o.last_failure = Failure::Unreachable;
	CHECK_STR(decide(s, o, 1000, all).status, "Phone not reachable, looking for Cam 1");
	CHECK(must_search(s, o, 1000));
	o = Observation();
	CHECK(!must_search(s, o, 1000)); // at a start the last address is asked first
	st.id = id;
	o = seen(st, 1000);
	o.last_failure = Failure::Unreachable;
	CHECK(!must_search(s, o, 1000 + kSearchAfterMs)); // one lost answer
	CHECK(must_search(s, o, 1001 + kSearchAfterMs));
	s.address.clear();
	CHECK_STR(decide(s, Observation(), 1000, all).status, "Looking for Cam 1");
	CHECK(must_search(s, Observation(), 1000));
	s = cfg(); // typed: never
	o.last_failure = Failure::Unreachable;
	CHECK(!must_search(s, o, 100000));
	CHECK_STR(decide(s, Observation(), 1000, all).status, "Phone not reachable");
}

static void test_address_turn()
{
	const std::vector<std::string> heard = {"c", "b", "a"}; // only the one heard first is right
	AddressTurn turn;
	std::string at = "old";
	std::string order;
	for (int i = 0; i < 9; i++) {
		at = turn.next(heard, "old", at);
		order += at + " ";
	}
	CHECK_STR(order, "c b a old c b a old c ");
	CHECK_STR(turn.next({"new", "c", "b", "a"}, "old", at), "new"); // one that comes later does not have to wait
	turn.answered();
	CHECK_STR(turn.next(heard, "c", "a"), "c");
	CHECK_STR(turn.next({"b"}, "", "b"), ""); // no other one
	CHECK_STR(turn.next({}, "a", "a"), "");
	CHECK_STR(turn.next({}, "", ""), "");
	CHECK_STR(turn.next({}, "a", ""), "a");
	CHECK_STR(turn.next({}, "a", "gone"), "a"); // back to where it was, when nothing is heard any more
}

static void test_decide()
{
	Availability all;
	const int64_t t0 = 100000;

	{ // the phone's name, live or not, but not of a phone that is gone
		PhoneStatus named = status_of(Protocol::Ndi, false);
		named.name = "Cam 1";
		CHECK_STR(decide(cfg(), seen(named, t0), t0, all).phone_name, "Cam 1");
		CHECK_STR(decide(cfg(), seen(named, t0), t0 + 6000, all).phone_name, "");
	}

	{ // address and port problems
		Decision d = decide(cfg(""), Observation(), t0, all);
		CHECK_STR(d.status, "Choose the phone in the list, or type its address (the Bildfunk app shows it at the top left)");
		CHECK(!d.child);
		d = decide(cfg("bad host"), Observation(), t0, all);
		CHECK_STR(d.status, "Phone address is not valid");
		d = decide(cfg("1.2.3.4", 0), seen(status_of(Protocol::Srt), t0), t0, all);
		CHECK_STR(d.status, "SRT port is not valid");
		CHECK(!d.child);
	}
	{ // nothing heard yet, and each kind of failure
		Decision d = decide(cfg(), Observation(), t0, all);
		CHECK_STR(d.status, "Phone not reachable");
		Observation o;
		o.last_failure = Failure::NotMcam;
		CHECK_STR(decide(cfg(), o, t0, all).status, "Not a Bildfunk phone");
		o.last_failure = Failure::WrongApi;
		CHECK_STR(decide(cfg(), o, t0, all).status, "Phone uses another API version");
		o.last_failure = Failure::Invalid;
		CHECK_STR(decide(cfg(), o, t0, all).status, "Phone sent invalid data");
		o.last_failure = Failure::Refused;
		CHECK_STR(decide(cfg(), o, t0, all).status, "Phone refused the request");
		o.last_failure = Failure::Unresolved;
		CHECK_STR(decide(cfg(), o, t0, all).status, "Cannot find the phone address");
	}
	{ // not live
		Decision d = decide(cfg(), seen(status_of(Protocol::WebRtc, false), t0), t0 + 10, all);
		CHECK_STR(d.status, "Phone is not live");
		CHECK(!d.child);
		CHECK_EQ(d.width, 1280);
	}
	{ // webrtc
		Decision d = decide(cfg("192.168.1.20:8090"), seen(status_of(Protocol::WebRtc), t0), t0, all);
		CHECK_STR(d.status, "WebRTC, 1280 x 720");
		CHECK(d.child.has_value());
		CHECK_STR(d.child->source_id, "browser_source");
		CHECK_STR(find(*d.child, "url")->str, "http://192.168.1.20:8090/");
		CHECK_EQ(find(*d.child, "width")->num, 1280);
		CHECK_EQ(find(*d.child, "height")->num, 720);
		CHECK_EQ(find(*d.child, "shutdown")->num, 0);
		CHECK_EQ(find(*d.child, "restart_when_active")->num, 0);
		// a typed name: nothing is shown until it is resolved, then the IP address is used
		Observation named = seen(status_of(Protocol::WebRtc), t0);
		Decision nd = decide(cfg("pixel-8.local:8090"), named, t0, all);
		CHECK(!nd.child);
		CHECK_STR(nd.status, "Cannot find the phone address");
		named.resolved_ip = "192.168.1.77";
		nd = decide(cfg("pixel-8.local:8090"), named, t0, all);
		CHECK_STR(find(*nd.child, "url")->str, "http://192.168.1.77:8090/");
		// an IP address is used as typed even if something was resolved
		nd = decide(cfg("192.168.1.20"), named, t0, all);
		CHECK_STR(find(*nd.child, "url")->str, "http://192.168.1.20:8080/");
		Decision v6 = decide(cfg("[fe80::1]"), seen(status_of(Protocol::WebRtc), t0), t0, all);
		CHECK_STR(find(*v6.child, "url")->str, "http://[fe80::1]:8080/");
	}
	{ // the codec: only of a picture that this PC gets, and it changes nothing else
		PhoneStatus st = status_of(Protocol::WebRtc);
		CHECK(decide(cfg(), seen(st, t0), t0, all).codec == Codec::None);
		const ChildSpec before = *decide(cfg(), seen(st, t0), t0, all).child;
		st.codec = Codec::H265;
		Decision d = decide(cfg(), seen(st, t0), t0, all);
		CHECK(d.codec == Codec::H265 && *d.child == before);
		CHECK_STR(d.status, "WebRTC, 1280 x 720");
		CHECK(decide(cfg(), seen(st, t0), t0 + 6000, all).codec == Codec::None);
		Availability no_browser;
		no_browser.browser = false;
		CHECK(decide(cfg(), seen(st, t0), t0, no_browser).codec == Codec::None);
		st.protocol = Protocol::Srt;
		CHECK(decide(cfg(), seen(st, t0), t0, all).codec == Codec::H265);
		st.srt_to_you = false;
		CHECK(decide(cfg(), seen(st, t0), t0, all).codec == Codec::None);

		CHECK_STR(codec_label(Codec::None), "");
		CHECK_STR(codec_name(Codec::Av1), "AV1");
		CHECK_STR(codec_label(Codec::Vp9), codec_label(Codec::Vp8).replace(codec_label(Codec::Vp8).find("VP8"), 3, "VP9"));
		CHECK_STR(status_with_codec("Tom & Ann: SRT", Codec::None), "Tom & Ann: SRT");
		CHECK_STR(status_with_codec("Tom & Ann: SRT", Codec::H264),
			  "Tom &amp; Ann: SRT&nbsp; <span style=\"background-color:#1a5a9e;color:#ffffff;font-weight:bold\">&nbsp;H.264&nbsp;</span>");
		CHECK(codec_label(Codec::H265).find("background-color:#1b6e2e") != std::string::npos);
	}
	{ // srt
		Decision d = decide(cfg("1.2.3.4", 10000), seen(status_of(Protocol::Srt), t0), t0, all);
		CHECK_STR(d.status, "SRT, 1280 x 720, 120 ms");
		CHECK_STR(d.child->source_id, "ffmpeg_source");
		CHECK_STR(find(*d.child, "input")->str, "srt://0.0.0.0:10000?mode=listener&latency=120000");
		CHECK_STR(find(*d.child, "input_format")->str, "mpegts");
		CHECK_EQ(find(*d.child, "is_local_file")->num, 0);
		CHECK_EQ(find(*d.child, "restart_on_activate")->num, 0);
		CHECK_EQ(find(*d.child, "close_when_inactive")->num, 0);
		CHECK_EQ(find(*d.child, "buffering_mb")->num, 1);
		CHECK_EQ(find(*d.child, "reconnect_delay_sec")->num, 1);

		PhoneStatus other = status_of(Protocol::Srt);
		other.srt_to_you = false;
		d = decide(cfg(), seen(other, t0), t0, all);
		CHECK_STR(d.status, "SRT is sent to another PC");
		CHECK(!d.child);

		PhoneStatus zero = status_of(Protocol::Srt);
		zero.srt_latency_ms = 0;
		d = decide(cfg(), seen(zero, t0), t0, all);
		CHECK_STR(find(*d.child, "input")->str, "srt://0.0.0.0:9999?mode=listener&latency=0");
		PhoneStatus big = status_of(Protocol::Srt);
		big.srt_latency_ms = 10000;
		d = decide(cfg(), seen(big, t0), t0, all);
		CHECK_STR(find(*d.child, "input")->str, "srt://0.0.0.0:9999?mode=listener&latency=10000000");
	}
	{ // ndi
		Decision d = decide(cfg(), seen(status_of(Protocol::Ndi), t0), t0, all);
		CHECK_STR(d.status, "NDI, 1280 x 720");
		CHECK_STR(d.child->source_id, "ntj_ndi_source");
		CHECK_STR(find(*d.child, "ndi_source_name")->str, "PIXEL-8 (NTJ MCam)");
		CHECK_EQ(find(*d.child, "ntj_keep_ready")->num, 1);
		CHECK_EQ(find(*d.child, "ntj_colorspace")->num, 2); // the phone app sends BT.709 at every size
	}
	{ // missing source types
		Availability none;
		none.browser = none.media = none.ndi = false;
		Decision d = decide(cfg(), seen(status_of(Protocol::Ndi), t0), t0, none);
		CHECK_STR(d.status, "NDI is not available");
		CHECK(!d.child);
		none.ndi_text = "NDI needs the runtime.";
		d = decide(cfg(), seen(status_of(Protocol::Ndi), t0), t0, none);
		CHECK_STR(d.status, "NDI needs the runtime.");
		CHECK(!d.child);
		d = decide(cfg(), seen(status_of(Protocol::WebRtc), t0), t0, none);
		CHECK_STR(d.status, "Browser Source is not available");
		CHECK(!d.child);
		d = decide(cfg(), seen(status_of(Protocol::Srt), t0), t0, none);
		CHECK_STR(d.status, "Media Source is not available");
		CHECK(!d.child);
	}
	{ // macOS does not let OBS use the local network
		Observation o;
		o.last_failure = Failure::NotAllowed;
		Decision d = decide(cfg(), o, t0, all);
		CHECK_STR(d.status, "Phone not reachable (allow OBS in System Settings, Privacy & Security, Local Network)");
		CHECK(!d.child);
	}
	{ // gone after 5 seconds without an answer, not before
		Observation o = seen(status_of(Protocol::WebRtc), t0);
		o.last_failure = Failure::Unreachable;
		CHECK(decide(cfg(), o, t0 + 4999, all).child.has_value());
		CHECK(decide(cfg(), o, t0 + 5000, all).child.has_value());
		Decision d = decide(cfg(), o, t0 + 5001, all);
		CHECK(!d.child);
		CHECK_STR(d.status, "Phone not reachable");
		o.last_failure = Failure::Invalid;
		CHECK_STR(decide(cfg(), o, t0 + 6000, all).status, "Phone sent invalid data");
	}
}

static void test_child_equality()
{
	Availability all;
	Decision a = decide(cfg(), seen(status_of(Protocol::WebRtc), 0), 0, all);
	Decision b = decide(cfg(), seen(status_of(Protocol::WebRtc), 50), 50, all);
	CHECK(*a.child == *b.child); // a later poll alone changes nothing

	PhoneStatus bigger = status_of(Protocol::WebRtc);
	bigger.width = 1920;
	bigger.height = 1080;
	CHECK(!(*a.child == *decide(cfg(), seen(bigger, 0), 0, all).child));
	CHECK(!(*a.child == *decide(cfg("10.0.0.2"), seen(status_of(Protocol::WebRtc), 0), 0, all).child));

	// SRT: size is not part of the child, port and latency are
	Decision s1 = decide(cfg("1.2.3.4", 9999), seen(status_of(Protocol::Srt), 0), 0, all);
	PhoneStatus srt_big = status_of(Protocol::Srt);
	srt_big.width = 1920;
	srt_big.height = 1080;
	CHECK(*s1.child == *decide(cfg("1.2.3.4", 9999), seen(srt_big, 0), 0, all).child);
	CHECK(!(*s1.child == *decide(cfg("1.2.3.4", 9998), seen(status_of(Protocol::Srt), 0), 0, all).child));
	PhoneStatus lat = status_of(Protocol::Srt);
	lat.srt_latency_ms = 200;
	CHECK(!(*s1.child == *decide(cfg("1.2.3.4", 9999), seen(lat, 0), 0, all).child));

	Decision n1 = decide(cfg(), seen(status_of(Protocol::Ndi), 0), 0, all);
	PhoneStatus renamed = status_of(Protocol::Ndi);
	renamed.ndi_source = "OTHER (NTJ MCam)";
	CHECK(!(*n1.child == *decide(cfg(), seen(renamed, 0), 0, all).child));
}

static void test_child_ready()
{
	CHECK(!child_ready(Protocol::Srt, 0, 0, 10000));
	CHECK(child_ready(Protocol::Srt, 1280, 720, 0));
	CHECK(child_ready(Protocol::Ndi, 1280, 720, 0));
	CHECK(!child_ready(Protocol::WebRtc, 1280, 720, kWebRtcSettleMs - 1));
	CHECK(child_ready(Protocol::WebRtc, 1280, 720, kWebRtcSettleMs));
	CHECK(!child_ready(Protocol::WebRtc, 0, 720, 10000));
}

// ----------------------------------------------------------------- switcher

static ChildSpec spec(Protocol p, const char *id, const char *key, const char *value)
{
	ChildSpec c;
	c.protocol = p;
	c.source_id = id;
	c.settings.push_back(Setting::string(key, value));
	return c;
}

static void test_switcher()
{
	const ChildSpec web = spec(Protocol::WebRtc, "browser_source", "url", "http://a/");
	const ChildSpec srt = spec(Protocol::Srt, "ffmpeg_source", "input", "srt://0.0.0.0:9999");
	const ChildSpec srt2 = spec(Protocol::Srt, "ffmpeg_source", "input", "srt://0.0.0.0:10000");
	const ChildSpec ndi = spec(Protocol::Ndi, "ntj_ndi_source", "ndi_source_name", "X");

	{ // first child goes on screen at once
		Switcher sw;
		SwitchOps o = sw.tick(web, 0, false);
		CHECK(o.create && o.promote && !o.drop_current && !o.drop_pending);
		CHECK(o.spec == web);
		CHECK(sw.current() && !sw.pending());
		o = sw.tick(web, 100, false);
		CHECK(!o.create && !o.promote && !o.drop_current && !o.drop_pending);
	}
	{ // old child stays until the new one is ready
		Switcher sw;
		sw.tick(web, 0, false);
		SwitchOps o = sw.tick(ndi, 1000, false);
		CHECK(o.create && !o.promote && !o.drop_current);
		CHECK(sw.current() && *sw.current() == web);
		CHECK(sw.pending() && *sw.pending() == ndi);
		o = sw.tick(ndi, 2000, false);
		CHECK(!o.create && !o.promote);
		o = sw.tick(ndi, 2500, true);
		CHECK(o.promote && !o.create);
		CHECK(*sw.current() == ndi && !sw.pending());
	}
	{ // at most 5 seconds
		Switcher sw;
		sw.tick(web, 0, false);
		sw.tick(ndi, 1000, false);
		SwitchOps o = sw.tick(ndi, 5999, false);
		CHECK(!o.promote);
		o = sw.tick(ndi, 6000, false);
		CHECK(o.promote);
		CHECK(*sw.current() == ndi);
	}
	{ // the wish changes while waiting
		Switcher sw;
		sw.tick(web, 0, false);
		sw.tick(ndi, 1000, false);
		SwitchOps o = sw.tick(srt, 1500, false);
		CHECK(o.drop_pending && o.create && !o.promote && !o.drop_current);
		CHECK(*sw.current() == web && *sw.pending() == srt);
		// back to the one on screen: the pending one goes, nothing is created
		o = sw.tick(web, 1600, false);
		CHECK(o.drop_pending && !o.create && !o.promote);
		CHECK(*sw.current() == web && !sw.pending());
	}
	{ // nothing wanted: everything goes at once
		Switcher sw;
		sw.tick(web, 0, false);
		sw.tick(ndi, 1000, false);
		SwitchOps o = sw.tick(std::nullopt, 1100, false);
		CHECK(o.drop_pending && o.drop_current && !o.create);
		CHECK(!sw.current() && !sw.pending());
		o = sw.tick(std::nullopt, 1200, false);
		CHECK(!o.drop_pending && !o.drop_current);
	}
	{ // two SRT listeners cannot share a port: old one goes first, no overlap
		Switcher sw;
		sw.tick(srt, 0, false);
		SwitchOps o = sw.tick(srt2, 1000, false);
		CHECK(o.drop_current && o.create && o.promote);
		CHECK(*sw.current() == srt2 && !sw.pending());
	}
	{ // SRT after something else may overlap
		Switcher sw;
		sw.tick(web, 0, false);
		SwitchOps o = sw.tick(srt, 1000, false);
		CHECK(!o.drop_current && o.create && !o.promote);
	}
	{ // creation fails: no retry for 5 seconds, then again
		Switcher sw;
		SwitchOps o = sw.tick(ndi, 0, false);
		CHECK(o.create && o.promote);
		sw.creation_failed(0);
		CHECK(!sw.current() && !sw.pending());
		o = sw.tick(ndi, 100, false);
		CHECK(!o.create);
		o = sw.tick(ndi, 4999, false);
		CHECK(!o.create);
		o = sw.tick(ndi, 5000, false);
		CHECK(o.create);
	}
	{ // creation of a pending child fails: the old child stays
		Switcher sw;
		sw.tick(web, 0, false);
		SwitchOps o = sw.tick(ndi, 1000, false);
		CHECK(o.create && !o.promote);
		sw.creation_failed(1000);
		CHECK(sw.current() && *sw.current() == web && !sw.pending());
		o = sw.tick(web, 1100, false);
		CHECK(!o.create && !o.drop_current);
	}
	{ // a failure does not block a different wish
		Switcher sw;
		sw.tick(ndi, 0, false);
		sw.creation_failed(0);
		SwitchOps o = sw.tick(web, 10, false);
		CHECK(o.create);
	}
}

// ------------------------------------------------------------- http parsing

static void test_http_parse()
{
	ResponseHead h;
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Le", h) == HeadParse::NeedMore);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\nhello", h) == HeadParse::Ok);
	CHECK(h.status == 200 && h.has_length && h.content_length == 12);
	CHECK_EQ(h.head_size, std::strlen("HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n"));
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\ncontent-length:   7 \r\n\r\n", h) == HeadParse::Ok && h.content_length == 7);
	CHECK(parse_response_head("HTTP/1.0 404 Not Found\r\nConnection: close\r\n\r\n", h) == HeadParse::Ok);
	CHECK(h.status == 404 && !h.has_length);
	CHECK(parse_response_head("HTTP/1.1 200\r\nContent-Length: 1\r\n\r\n", h) == HeadParse::Ok);

	CHECK(parse_response_head("HTTP/2 200 OK\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("garbage garbage garbage\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 2x0 OK\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n", h) == HeadParse::Bad);
	CHECK(parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\n", h) == HeadParse::Ok);
	CHECK(parse_response_head(std::string("HTTP/1.1 200 OK\r\nX: ") + std::string(9000, 'a'), h) == HeadParse::Bad);
	CHECK(parse_response_head(std::string("HTTP/1.1 200 OK\r\nX: ") + std::string(9000, 'a') + "\r\n\r\n", h) == HeadParse::Bad);
}

// ------------------------------------------------------- http client + poller

#ifndef _WIN32
// A throw-away server on 127.0.0.1 for one connection per test.
struct TestServer {
	int fd = -1;
	int port = 0;
	std::thread thread;
	std::string received;

	template <typename Fn> explicit TestServer(Fn handler)
	{
		fd = socket(AF_INET, SOCK_STREAM, 0);
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		sockaddr_in a;
		std::memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = 0;
		bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a));
		listen(fd, 4);
		socklen_t len = sizeof(a);
		getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len);
		port = ntohs(a.sin_port);
		thread = std::thread([this, handler] {
			int c = accept(fd, nullptr, nullptr);
			if (c < 0)
				return;
			char buf[4096];
			ssize_t n = recv(c, buf, sizeof(buf), 0); // the whole small request arrives at once
			if (n > 0)
				received.assign(buf, static_cast<size_t>(n));
			handler(c);
			close(c);
		});
	}
	~TestServer()
	{
		shutdown(fd, SHUT_RDWR); // wakes accept() if nobody connected
		thread.join();
		close(fd);
	}
};

#ifdef __APPLE__
constexpr int kNoSignal = 0; // there it is an option of the socket
#else
constexpr int kNoSignal = MSG_NOSIGNAL;
#endif

static void send_all(int c, const std::string &s)
{
#ifdef __APPLE__
	const int on = 1;
	setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
	size_t off = 0;
	while (off < s.size()) {
		ssize_t n = send(c, s.data() + off, s.size() - off, kNoSignal);
		if (n <= 0)
			return;
		off += static_cast<size_t>(n);
	}
}

static HttpResult post(int port, const HttpLimits &lim, const std::atomic<bool> &stop, double *seconds = nullptr)
{
	auto t0 = std::chrono::steady_clock::now();
	HttpResult r = http_post("127.0.0.1", port, "127.0.0.1:" + std::to_string(port), "/api/receiver", "application/json",
				 "{\"srtPort\":9999}", lim, stop);
	if (seconds)
		*seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	return r;
}
#endif

// Waits for something that another thread does. How long that takes is up to the machine, so the limit is generous.
static bool eventually(const std::function<bool()> &f, int timeout_ms = 10000)
{
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (!f()) {
		if (std::chrono::steady_clock::now() >= end)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return true;
}

#ifndef _WIN32
static void test_http_client()
{
	std::atomic<bool> never{false};
	HttpLimits lim;

	{ // a normal answer, and the request that the server sees
		std::string server_saw;
		TestServer srv([](int c) {
			send_all(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\nConnection: close\r\n\r\n{\"ok\":true}");
		});
		HttpResult r = post(srv.port, lim, never);
		CHECK(r.ok && r.status == 200);
		CHECK_STR(r.body, "{\"ok\":true}");
		srv.thread.join();
		srv.thread = std::thread([] {});
		CHECK(srv.received.find("POST /api/receiver HTTP/1.1\r\n") == 0);
		CHECK(srv.received.find("Host: 127.0.0.1:" + std::to_string(srv.port) + "\r\n") != std::string::npos);
		CHECK(srv.received.find("Content-Type: application/json\r\n") != std::string::npos);
		CHECK(srv.received.find("Content-Length: 16\r\n") != std::string::npos);
		CHECK(srv.received.find("Connection: close\r\n") != std::string::npos);
		CHECK(srv.received.size() >= 16 && srv.received.substr(srv.received.size() - 16) == "{\"srtPort\":9999}");
	}
	{ // no Content-Length: body runs to the end of the connection
		TestServer srv([](int c) { send_all(c, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nabc"); });
		HttpResult r = post(srv.port, lim, never);
		CHECK(r.ok && r.body == "abc");
	}
	{ // HTTP status other than 200 is reported
		TestServer srv([](int c) { send_all(c, "HTTP/1.1 415 Unsupported Media Type\r\nContent-Length: 0\r\n\r\n"); });
		HttpResult r = post(srv.port, lim, never);
		CHECK(r.ok && r.status == 415);
	}
	{ // body larger than the cap, announced
		TestServer srv([](int c) {
			send_all(c, "HTTP/1.1 200 OK\r\nContent-Length: 70000\r\n\r\n");
			send_all(c, std::string(70000, 'x'));
		});
		HttpResult r = post(srv.port, lim, never);
		CHECK(!r.ok);
		CHECK_STR(r.error, "answer too large");
	}
	{ // body larger than the cap, not announced
		TestServer srv([](int c) {
			send_all(c, "HTTP/1.1 200 OK\r\n\r\n");
			for (int i = 0; i < 40; i++)
				send_all(c, std::string(4096, 'x'));
		});
		HttpResult r = post(srv.port, lim, never);
		CHECK(!r.ok);
		CHECK_STR(r.error, "answer too large");
	}
	{ // answer cut short
		TestServer srv([](int c) { send_all(c, "HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\nshort"); });
		HttpResult r = post(srv.port, lim, never);
		CHECK(!r.ok);
	}
	{ // chunked is refused
		TestServer srv([](int c) { send_all(c, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"); });
		CHECK(!post(srv.port, lim, never).ok);
	}
	{ // not HTTP at all
		TestServer srv([](int c) { send_all(c, "SSH-2.0-OpenSSH_9.6\r\n\r\n"); });
		CHECK(!post(srv.port, lim, never).ok);
	}
	{ // a server that says nothing: read timeout
		std::atomic<bool> release{false};
		TestServer srv([&release](int) {
			for (int i = 0; i < 100 && !release; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
		});
		HttpLimits quick;
		quick.read_timeout_ms = 300;
		double secs = 0;
		HttpResult r = post(srv.port, quick, never, &secs);
		release = true;
		CHECK(!r.ok);
		CHECK_STR(r.error, "read timed out");
		// not before the 0.3 s, and well before the server hangs up by itself (5 s) or the usual limit (1 s)
		CHECK(secs > 0.25 && secs < 0.95);
	}
	{ // a server that dribbles bytes: the total time limit holds
		std::atomic<bool> release{false};
		TestServer srv([&release](int c) {
			send_all(c, "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n");
			for (int i = 0; i < 100 && !release; i++) {
				send_all(c, "x");
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		});
		HttpLimits quick;
		quick.read_timeout_ms = 300;
		quick.total_timeout_ms = 700;
		double secs = 0;
		HttpResult r = post(srv.port, quick, never, &secs);
		release = true;
		CHECK(!r.ok);
		CHECK(secs < 1.2);
	}
	{ // stop flag ends a wait at once
		std::atomic<bool> release{false};
		std::atomic<bool> stop{false};
		TestServer srv([&release](int) {
			for (int i = 0; i < 100 && !release; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
		});
		std::chrono::steady_clock::time_point stopped_at;
		std::thread t([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			stopped_at = std::chrono::steady_clock::now();
			stop = true;
		});
		HttpResult r = post(srv.port, lim, stop);
		auto returned_at = std::chrono::steady_clock::now();
		t.join();
		// counted from the moment of the stop, not from the start of the request: the sleep above can take longer
		double secs = std::chrono::duration<double>(returned_at - stopped_at).count();
		release = true;
		CHECK(!r.ok);
		CHECK_STR(r.error, "stopped");
		CHECK(secs < 0.3);
	}
	{ // the phone goes while the request is being sent: an error, and no signal that would end OBS
		TestServer srv([](int) {});
		HttpResult r = http_post("127.0.0.1", srv.port, "127.0.0.1", "/", "application/json", std::string(30000000, 'x'), lim, never);
		CHECK(!r.ok && !r.no_route);
	}
	{ // nothing listens on the port
		int probe = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in a;
		std::memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bind(probe, reinterpret_cast<sockaddr *>(&a), sizeof(a));
		socklen_t len = sizeof(a);
		getsockname(probe, reinterpret_cast<sockaddr *>(&a), &len);
		int port = ntohs(a.sin_port);
		close(probe);
		double secs = 0;
		HttpResult r = post(port, lim, never, &secs);
		CHECK(!r.ok);
		CHECK(secs < 1.0);
	}
	{ // an address that never answers (TEST-NET-1): connect timeout
		HttpLimits quick;
		quick.connect_timeout_ms = 400;
		HttpResult r = http_post("192.0.2.1", 8080, "192.0.2.1:8080", "/", "application/json", "{}", quick, never);
		CHECK(!r.ok);
	}
}
#endif

static void test_poller()
{
	using clock = std::chrono::steady_clock;
	{ // polls about once a second, keeps the last good answer
		std::atomic<int> calls{0};
		std::vector<double> times;
		auto t0 = clock::now();
		std::mutex m;
		Poller p([&](const Settings &, const PhoneAddress &, const std::atomic<bool> &) {
			std::lock_guard<std::mutex> lk(m);
			times.push_back(std::chrono::duration<double>(clock::now() - t0).count());
			calls++;
			FetchResult r;
			if (calls == 2) {
				r.failure = Failure::Unreachable;
				r.error = "boom";
			} else {
				r.status = status_of(Protocol::Srt);
			}
			return r;
		});
		p.set_settings(cfg("127.0.0.1"));
		CHECK(eventually([&] { return calls >= 4; }));
		Snapshot s = p.snapshot();
		CHECK(s.obs.last_ok.has_value());
		CHECK(s.obs.last_ok && s.obs.last_ok->protocol == Protocol::Srt);
		std::lock_guard<std::mutex> lk(m);
		// Never faster than once a second: poll number i begins at least i seconds after the first. This holds on a
		// slow machine too. One late wake-up makes one gap longer, so the shortest gap says what the poller does.
		double shortest = 100;
		for (size_t i = 1; i < times.size(); i++) {
			CHECK(times[i] > static_cast<double>(i) - 0.001);
			shortest = std::min(shortest, times[i] - times[i - 1]);
		}
		CHECK(times.size() >= 4 && shortest < 1.2);
	}
	{ // a failed poll keeps the previous answer and records the failure
		std::atomic<int> calls{0};
		Poller p([&](const Settings &, const PhoneAddress &, const std::atomic<bool> &) {
			FetchResult r;
			if (calls++ == 0)
				r.status = status_of(Protocol::Ndi);
			else
				r.failure = Failure::Invalid;
			return r;
		});
		p.set_settings(cfg("127.0.0.1"));
		CHECK(eventually([&] { return p.snapshot().obs.last_failure == Failure::Invalid; }));
		Snapshot s = p.snapshot();
		CHECK(s.obs.last_ok && s.obs.last_ok->protocol == Protocol::Ndi);
		CHECK(s.obs.last_failure == Failure::Invalid);
	}
	{ // a typed name is resolved first and the fetch gets the IP address
		std::mutex m;
		std::string seen_host;
		std::atomic<int> ip_lookups{0};
		std::atomic<bool> resolvable{false};
		Poller p(
			[&](const Settings &, const PhoneAddress &a, const std::atomic<bool> &) {
				std::lock_guard<std::mutex> lk(m);
				seen_host = a.host;
				FetchResult r;
				r.status = status_of(Protocol::WebRtc);
				return r;
			},
			[&](const std::string &name) -> std::optional<std::string> {
				if (name == "10.9.9.9")
					ip_lookups++;
				if (name == "pixel.local" && resolvable)
					return std::string("10.1.2.3");
				return std::nullopt;
			});
		p.set_settings(cfg("pixel.local"));
		CHECK(eventually([&] { return p.snapshot().obs.last_failure == Failure::Unresolved; }));
		Snapshot s = p.snapshot();
		CHECK(s.obs.last_failure == Failure::Unresolved && !s.obs.last_ok && s.obs.resolved_ip.empty());
		resolvable = true;
		// A changed address is asked at once, not at the next second of the poll rhythm. The poll that just ended began
		// a few milliseconds ago, so a poller that waits for its next second answers only after about 1000 ms. A slow
		// machine can delay one try, so a few tries are made and one prompt answer is enough: a poller that waits
		// answers late in every try.
		bool prompt = false;
		for (int attempt = 0; attempt < 5 && !prompt; attempt++) {
			const auto t = clock::now();
			const std::string typed = "pixel.local:808" + std::to_string(attempt);
			p.set_settings(cfg(typed.c_str()));
			CHECK(eventually([&] { return p.snapshot().obs.last_ok.has_value(); }));
			prompt = clock::now() - t < std::chrono::milliseconds(700);
		}
		CHECK(prompt); // a changed address was not asked again at once
		s = p.snapshot();
		CHECK(s.obs.last_ok.has_value() && s.obs.resolved_ip == "10.1.2.3");
		{
			std::lock_guard<std::mutex> lk(m);
			CHECK_STR(seen_host, "10.1.2.3");
		}
		// an IP address is not looked up
		p.set_settings(cfg("10.9.9.9"));
		CHECK(eventually([&] { return p.snapshot().obs.last_ok.has_value(); }));
		CHECK_EQ(ip_lookups.load(), 0);
		{
			std::lock_guard<std::mutex> lk(m);
			CHECK_STR(seen_host, "10.9.9.9");
		}
	}
	{ // no polling without a valid address
		std::atomic<int> calls{0};
		Poller p([&](const Settings &, const PhoneAddress &, const std::atomic<bool> &) {
			calls++;
			return FetchResult();
		});
		p.set_settings(cfg("not valid"));
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK_EQ(calls.load(), 0);
		p.set_settings(cfg("127.0.0.1", 0));
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK_EQ(calls.load(), 0);
	}
	{ // new settings: old knowledge is dropped, an answer in flight is discarded
		// The test decides when each of the two answers comes, so no speed of the machine changes the order.
		std::atomic<bool> old_asked{false}, new_asked{false}, answer_old{false}, answer_new{false};
		Poller p([&](const Settings &s, const PhoneAddress &, const std::atomic<bool> &stop) {
			const bool old = s.address == "10.0.0.1";
			(old ? old_asked : new_asked) = true;
			while (!(old ? answer_old : answer_new) && !stop)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			FetchResult r;
			r.status = status_of(old ? Protocol::WebRtc : Protocol::Srt);
			return r;
		});
		p.set_settings(cfg("10.0.0.1"));
		CHECK(eventually([&] { return old_asked.load(); }));
		p.set_settings(cfg("10.0.0.2"));
		CHECK(!p.snapshot().obs.last_ok);
		answer_old = true;
		// The new address is asked only after the slow answer of 10.0.0.1 was dealt with; it must not count.
		CHECK(eventually([&] { return new_asked.load(); }));
		CHECK_STR(p.snapshot().settings.address, "10.0.0.2");
		CHECK(!p.snapshot().obs.last_ok);
		answer_new = true;
		CHECK(eventually([&] { return p.snapshot().obs.last_ok.has_value(); }));
		Snapshot fresh = p.snapshot();
		CHECK(fresh.obs.last_ok && fresh.obs.last_ok->protocol == Protocol::Srt); // from 10.0.0.2
	}
	{ // another chosen phone is like another address; another phone at the address ends the picture at once
		std::atomic<int> answer{0};
		Poller p([&](const Settings &s, const PhoneAddress &, const std::atomic<bool> &) {
			FetchResult r;
			r.status = status_of(Protocol::Srt);
			r.status.id = s.phone_id;
			if (answer == 1)
				r.failure = Failure::OtherPhone;
			return r;
		});
		Settings s = cfg("127.0.0.1");
		s.phone_id = "a";
		p.set_settings(s);
		CHECK(eventually([&] { return p.snapshot().obs.last_ok.has_value(); }));
		s.phone_name = "Cam 1"; // no reason to ask again
		p.set_settings(s);
		CHECK(p.snapshot().obs.last_ok.has_value());
		s.phone_id = "b";
		p.set_settings(s);
		Snapshot snap = p.snapshot();
		CHECK(!snap.obs.last_ok || snap.obs.last_ok->id == "b");
		CHECK(eventually([&] { auto o = p.snapshot().obs.last_ok; return o && o->id == "b"; }));
		answer = 1;
		CHECK(eventually([&] { return p.snapshot().obs.last_failure == Failure::OtherPhone; }));
		CHECK(!p.snapshot().obs.last_ok);
	}
	{ // a new tally is told at once and forgets nothing about the phone; new settings keep it
		std::mutex m;
		std::vector<Tally> told;
		Poller p([&](const Settings &s, const PhoneAddress &, const std::atomic<bool> &) {
			std::lock_guard<std::mutex> lk(m);
			told.push_back(s.tally);
			FetchResult r;
			r.status = status_of(Protocol::WebRtc);
			return r;
		});
		auto last = [&] {
			std::lock_guard<std::mutex> lk(m);
			return told.empty() ? Tally::Off : told.back();
		};
		p.set_settings(cfg("127.0.0.1"));
		CHECK(eventually([&] { return p.snapshot().obs.last_ok.has_value(); }));
		bool prompt = false; // as above: one prompt try of a few is enough
		Tally next = Tally::Program;
		for (int attempt = 0; attempt < 5 && !prompt; attempt++) {
			const auto t = clock::now();
			p.set_tally(next);
			CHECK(p.snapshot().obs.last_ok.has_value());
			CHECK(eventually([&] { return last() == next; }));
			prompt = clock::now() - t < std::chrono::milliseconds(500);
			next = next == Tally::Program ? Tally::Preview : Tally::Program;
		}
		CHECK(prompt);
		p.set_tally(Tally::Program);
		CHECK(eventually([&] { return last() == Tally::Program; }));
		size_t before;
		{
			std::lock_guard<std::mutex> lk(m);
			before = told.size();
		}
		p.set_settings(cfg("127.0.0.2"));
		CHECK(eventually([&] {
			std::lock_guard<std::mutex> lk(m);
			return told.size() > before;
		}));
		CHECK(last() == Tally::Program);
		CHECK_STR(tally_code(Tally::Off), "off");
		CHECK_STR(tally_code(Tally::Preview), "preview");
		CHECK_STR(tally_code(Tally::Program), "program");
	}
	{ // stop ends the thread promptly when the fetch honours the flag
		Poller p([](const Settings &, const PhoneAddress &, const std::atomic<bool> &stop) {
			for (int i = 0; i < 1000 && !stop; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return FetchResult();
		});
		p.set_settings(cfg("127.0.0.1"));
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		auto t0 = clock::now();
		bool ended = p.stop();
		double secs = std::chrono::duration<double>(clock::now() - t0).count();
		CHECK(ended);
		CHECK(secs < 0.3);
		CHECK(p.stop()); // twice is fine
	}
	{ // stop while waiting between two polls
		Poller p([](const Settings &, const PhoneAddress &, const std::atomic<bool> &) { return FetchResult(); });
		p.set_settings(cfg("127.0.0.1"));
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		auto t0 = clock::now();
		CHECK(p.stop());
		CHECK(std::chrono::duration<double>(clock::now() - t0).count() < 0.2);
	}
	{ // a fetch that ignores the flag is let go after the wait, without a crash
		auto release = std::make_shared<std::atomic<bool>>(false);
		{
			Poller p([release](const Settings &, const PhoneAddress &, const std::atomic<bool> &) {
				while (!*release)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				return FetchResult();
			});
			p.set_settings(cfg("127.0.0.1"));
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			auto t0 = clock::now(); // only the stop is timed, not the start of the thread and the sleep
			CHECK(!p.stop(300));
			CHECK(std::chrono::duration<double>(clock::now() - t0).count() < 0.8);
		}
		*release = true;
		std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the loose thread ends by itself
	}
	{ // destroying without ever setting anything
		Poller p([](const Settings &, const PhoneAddress &, const std::atomic<bool> &) { return FetchResult(); });
	}
}

// ----------------------------------------------------------- the section for the doctor

static DoctorPhone phone_for_doctor(Protocol p, int w, int h, int fps, bool live = true)
{
	DoctorPhone d;
	d.configured = true;
	d.reachable = true;
	d.live = live;
	d.name = "Cam 1";
	d.protocol = p;
	d.width = w;
	d.height = h;
	d.fps = fps;
	return d;
}

static std::string all_notes(const ntj::doctor::Section &s)
{
	std::string out;
	for (const auto &n : s.notes)
		out += n.text + "\n";
	return out;
}

static bool has(const std::string &hay, const std::string &needle)
{
	return hay.find(needle) != std::string::npos;
}

static void test_fps_of_the_phone()
{
	RawStatus r = good_raw();
	r.fps = RawValue::integer(30);
	CHECK_EQ(validate_status(r).status.fps, 30);
	r.fps = RawValue::integer(60);
	CHECK_EQ(validate_status(r).status.fps, 60);
	// an odd or missing frame rate is no reason to refuse the phone
	for (RawValue odd : {RawValue(), RawValue::integer(0), RawValue::integer(-5), RawValue::integer(241), RawValue::real(29.97),
			     RawValue::string("30"), RawValue::boolean(true), RawValue::null()}) {
		r.fps = odd;
		ValidationResult v = validate_status(r);
		CHECK(v.failure == Failure::None);
		CHECK_EQ(v.status.fps, 0);
	}
}

static std::string warnings(const ntj::doctor::Section &s)
{
	std::string out;
	for (const auto &n : s.notes)
		if (n.level == ntj::doctor::Level::Warning)
			out += n.text + "\n";
	return out;
}

// What the doctor gets is what was built: no note is too long and cut.
static bool arrives_whole(const ntj::doctor::Section &s)
{
	ntj::doctor::ParseResult p = ntj::doctor::parse_section(ntj::doctor::section_to_json(s), "mcam");
	if (!p.ok || !p.problems.empty() || p.section.notes.size() != s.notes.size())
		return false;
	for (size_t i = 0; i < s.notes.size(); i++)
		if (p.section.notes[i].text != s.notes[i].text)
			return false;
	return true;
}

static void test_doctor_full_ndi()
{
	const DoctorPhone ndi = phone_for_doctor(Protocol::Ndi, 1920, 1080, 30);
	const DoctorPhone srt = phone_for_doctor(Protocol::Srt, 1920, 1080, 30);

	// the measured figures of full NDI for the phone's size and rate
	CHECK(build_doctor_section({phone_for_doctor(Protocol::Ndi, 1280, 720, 30)}, "0.1.2").network_down_kbps == 75000);
	CHECK(build_doctor_section({phone_for_doctor(Protocol::Ndi, 1280, 720, 0)}, "0.1.2").network_down_kbps == 75000);
	CHECK(build_doctor_section({phone_for_doctor(Protocol::Ndi, 1080, 1920, 30)}, "0.1.2").network_down_kbps == 113000);
	ntj::doctor::Section s = build_doctor_section({phone_for_doctor(Protocol::Ndi, 1920, 1080, 60)}, "0.1.2");
	CHECK(s.network_down_kbps == 137000);
	CHECK(has(all_notes(s), "30 is enough for most shows and takes about half the processor time."));

	// receiving costs the processor the same, whatever the kind of video
	ntj::doctor::Context ctx;
	ctx.cores = 4;
	const double ndi_cpu = ntj::doctor::impact_of(build_doctor_section({ndi}, "0.1.2"), ctx).cpu_percent;
	CHECK(ndi_cpu > 0);
	CHECK(ndi_cpu == ntj::doctor::impact_of(build_doctor_section({srt}, "0.1.2"), ctx).cpu_percent);

	// a phone that is off now and was on NDI is planned as full NDI too
	DoctorPhone off = ndi;
	off.reachable = false;
	s = build_doctor_section({off}, "0.1.2");
	CHECK(s.network_down_kbps == 113000);
	CHECK(has(all_notes(s), "counted as full NDI"));
	DoctorNdi missing;
	missing.runtime = NdiRuntime::Missing;
	CHECK(has(warnings(build_doctor_section({off}, "0.1.2", missing)), "NDI 6 Runtime is not installed"));

	// four phones fit on a gigabit port, and full NDI alone does not set off the Wi-Fi warning of WebRTC and SRT
	s = build_doctor_section({ndi, ndi, ndi, ndi}, "0.1.2");
	CHECK(s.network_down_kbps == 452000);
	CHECK(warnings(s).empty());
	CHECK(s.notes.size() == 1 && arrives_whole(s));

	// above 700 Mbps the gigabit port is too small: from the seventh phone at 1080p30
	std::vector<DoctorPhone> many(6, ndi);
	CHECK(warnings(build_doctor_section(many, "0.1.2")).empty());
	many.push_back(ndi);
	s = build_doctor_section(many, "0.1.2");
	CHECK(s.network_down_kbps == 791000);
	CHECK(has(warnings(s), "The phones send about 791 Mbps together. Plan with at most about 700 Mbps on a gigabit port"));
	CHECK(arrives_whole(s));

	// mixed: the total has both, the Wi-Fi warning counts WebRTC and SRT only
	s = build_doctor_section({ndi, srt, srt}, "0.1.2");
	CHECK(s.network_down_kbps == 133000);
	CHECK(warnings(s).empty());
	CHECK(has(all_notes(s), "WebRTC and SRT from a phone") && has(all_notes(s), "counted as full NDI"));
	s = build_doctor_section({ndi, srt, srt, srt}, "0.1.2");
	CHECK(s.network_down_kbps == 143000);
	CHECK(has(warnings(s), "The phones on WebRTC and SRT send about 30 Mbps together."));
	CHECK(arrives_whole(s));

	// a phone that names a codec with NDI sends compressed NDI
	DoctorPhone hx = ndi;
	hx.codec = hx.shown_codec = Codec::H265;
	s = build_doctor_section({hx}, "0.1.2");
	CHECK_STR(s.workloads[0].label, "Cam 1 (NDI, H.265)");
	CHECK(s.network_down_kbps == 10000);
	CHECK(has(all_notes(s), "WebRTC, SRT and compressed NDI from a phone") && !has(all_notes(s), "counted as full NDI"));
	CHECK(arrives_whole(s));
	DoctorNdi no_runtime;
	no_runtime.runtime = NdiRuntime::Missing;
	CHECK(has(all_notes(build_doctor_section({hx}, "0.1.2", no_runtime)), "the free NDI 6 Runtime is not installed"));

	// when its picture does not come, no codec is named, but it still counts as compressed NDI
	hx.shown_codec = Codec::None;
	s = build_doctor_section({hx}, "0.1.2", no_runtime);
	CHECK_STR(s.workloads[0].label, "Cam 1 (NDI)");
	CHECK(s.network_down_kbps == 10000);

	// the same for SRT that goes to another PC
	DoctorPhone elsewhere = srt;
	elsewhere.codec = Codec::H265;
	s = build_doctor_section({elsewhere}, "0.1.2");
	CHECK_STR(s.workloads[0].label, "Cam 1 (SRT)");
	elsewhere.shown_codec = Codec::H265;
	CHECK_STR(build_doctor_section({elsewhere}, "0.1.2").workloads[0].label, "Cam 1 (SRT, H.265)");
}

static void test_doctor_section()
{
	CHECK_EQ(phone_bitrate_kbps(1920, 1080, 30), 10000);
	CHECK_EQ(phone_bitrate_kbps(1280, 720, 30), 6000);
	CHECK_EQ(phone_bitrate_kbps(854, 480, 30), 3000);
	CHECK_EQ(phone_bitrate_kbps(1920, 1080, 60), 15000);
	CHECK_EQ(phone_bitrate_kbps(3840, 2160, 120), 15000);
	CHECK(phone_bitrate_kbps(7680, 4320, 240) <= 20000);

	// no source at all, and a source without an address
	ntj::doctor::Section s = build_doctor_section({}, "0.1.2");
	CHECK_STR(s.plugin, "mcam");
	CHECK_STR(s.plugin_version, "0.1.2");
	CHECK_EQ(s.contract, ntj::doctor::kContract);
	CHECK_STR(s.state, "There is no phone source in OBS.");
	CHECK(s.workloads.empty() && s.network_down_kbps == 0);
	DoctorPhone unset;
	s = build_doctor_section({unset}, "0.1.2");
	CHECK_STR(s.state, "No phone source has an address yet.");
	CHECK(s.workloads.empty());

	// a phone that cannot be reached is still counted, as planned load with its last known picture
	DoctorPhone gone = phone_for_doctor(Protocol::Srt, 1920, 1080, 30);
	gone.reachable = false;
	s = build_doctor_section({gone}, "0.1.2");
	CHECK_STR(s.state, "No phone can be reached.");
	CHECK_EQ(s.workloads.size(), static_cast<size_t>(1));
	CHECK(!s.workloads[0].active && s.workloads[0].width == 1920 && s.workloads[0].height == 1080);
	CHECK_STR(s.workloads[0].label, "Cam 1 (SRT, off now)");
	CHECK(s.network_down_kbps == 10000);
	CHECK(has(all_notes(s), "Cam 1 cannot be reached now. For its load 1920x1080 at 30 frames per second is assumed."));
	// with nothing known about it, 1280x720 at 30 is assumed and said
	DoctorPhone unknown = gone;
	unknown.width = unknown.height = unknown.fps = 0;
	s = build_doctor_section({unknown}, "0.1.2");
	CHECK(s.workloads.size() == 1 && s.workloads[0].width == 1280 && s.workloads[0].height == 720 && s.workloads[0].fps == 30);
	CHECK(has(all_notes(s), "1280x720 at 30 frames per second is assumed"));

	// WebRTC and SRT: about 10 Mbps at 1080p30
	s = build_doctor_section({phone_for_doctor(Protocol::Srt, 1920, 1080, 30)}, "0.1.2");
	CHECK_STR(s.state, "1 phone reached, 1 live.");
	CHECK_EQ(s.workloads.size(), static_cast<size_t>(1));
	CHECK(s.workloads[0].kind == ntj::doctor::Kind::Receive && s.workloads[0].active);
	CHECK_STR(s.workloads[0].label, "Cam 1 (SRT)");
	CHECK(s.workloads[0].width == 1920 && s.workloads[0].height == 1080 && s.workloads[0].fps == 30);
	CHECK(s.network_down_kbps == 10000);
	CHECK(s.network_up_kbps == 0);
	CHECK(has(all_notes(s), "WebRTC and SRT"));
	CHECK(!has(all_notes(s), "Full NDI"));
	CHECK(s.notes.size() == 1 && s.notes[0].level == ntj::doctor::Level::Ok);

	// NDI counts as full NDI, the app's default
	DoctorPhone ndi = phone_for_doctor(Protocol::Ndi, 1920, 1080, 30, false);
	s = build_doctor_section({ndi}, "0.1.2");
	CHECK_STR(s.state, "1 phone reached, 0 live.");
	CHECK(!s.workloads[0].active);
	CHECK(s.network_down_kbps == 113000);
	CHECK_EQ(s.workloads[0].bitrate_kbps, 113000);
	CHECK(s.notes.size() == 1 && s.notes[0].level == ntj::doctor::Level::Advice);
	CHECK(has(all_notes(s), "counted as full NDI, the app's default: it needs a gigabit cable and is too much for most Wi-Fi."));
	CHECK(has(all_notes(s), "With \"Full NDI\" turned off in the app it is about a tenth of that."));
	CHECK(!has(all_notes(s), "WebRTC and SRT"));

	// an unknown frame rate is assumed and said; 60 frames per second gets advice
	DoctorPhone nofps = phone_for_doctor(Protocol::WebRtc, 1280, 720, 0);
	s = build_doctor_section({nofps}, "0.1.2");
	CHECK(s.workloads[0].fps == 30 && s.network_down_kbps == 6000);
	CHECK(has(all_notes(s), "did not say its frame rate"));
	s = build_doctor_section({phone_for_doctor(Protocol::WebRtc, 1920, 1080, 60)}, "0.1.2");
	CHECK(s.network_down_kbps == 15000);
	CHECK(has(all_notes(s), "sends 60 frames per second"));

	// several phones: unnamed ones are numbered, many phones together are a warning
	DoctorPhone a = phone_for_doctor(Protocol::Srt, 1920, 1080, 30);
	DoctorPhone b = a, c = a;
	b.name.clear();
	std::vector<DoctorPhone> three = {a, b, c};
	s = build_doctor_section(three, "0.1.2");
	CHECK_STR(s.state, "3 phones reached, 3 live.");
	CHECK_STR(s.workloads[1].label, "Phone 2 (SRT)");
	CHECK(s.network_down_kbps == 30000);
	bool warned = false;
	for (const auto &n : s.notes)
		warned = warned || (n.level == ntj::doctor::Level::Warning && has(n.text, "30 Mbps"));
	CHECK(warned);
	s = build_doctor_section({a, a}, "0.1.2");
	for (const auto &n : s.notes)
		CHECK(n.level != ntj::doctor::Level::Warning);

	test_doctor_full_ndi();

	// NDI: nothing is said while nobody uses it, even when the runtime is missing
	DoctorNdi none;
	none.runtime = NdiRuntime::Missing;
	s = build_doctor_section({phone_for_doctor(Protocol::Srt, 1920, 1080, 30)}, "0.1.2", none);
	CHECK(s.workloads.size() == 1 && !has(all_notes(s), "NDI"));
	// a phone with NDI and no runtime is a warning
	s = build_doctor_section({ndi}, "0.1.2", none);
	CHECK(has(all_notes(s), "the free NDI 6 Runtime is not installed"));
	CHECK(s.notes.back().level == ntj::doctor::Level::Warning);
	// cameras of the same size are one line; one that is not connected costs nothing
	DoctorNdi many;
	many.runtime = NdiRuntime::Ready;
	DoctorCamera cam;
	cam.connected = true;
	cam.width = 1920;
	cam.height = 1080;
	cam.fps = 29.97;
	DoctorCamera small = cam, away = cam;
	small.width = 1280;
	small.height = 720;
	away.connected = false;
	many.cameras = {cam, small, cam, away};
	s = build_doctor_section({}, "0.1.2", many);
	CHECK_EQ(s.workloads.size(), static_cast<size_t>(2));
	CHECK(s.workloads[0].count == 2 && s.workloads[0].width == 1920 && s.workloads[0].active);
	CHECK(s.workloads[1].count == 1 && s.workloads[1].width == 1280);
	CHECK(has(all_notes(s), "is not known"));
	// the output is planned while nobody watches, and its load is not the upload to the internet
	DoctorNdi out;
	out.runtime = NdiRuntime::UpdateAdvised;
	out.output_on = true;
	out.output_width = 1920;
	out.output_height = 1080;
	out.output_fps = 30;
	out.output_kbps = 113000;
	s = build_doctor_section({}, "0.1.2", out);
	CHECK(s.workloads.size() == 1 && s.workloads[0].kind == ntj::doctor::Kind::Send && !s.workloads[0].active);
	CHECK(has(all_notes(s), "about 113 Mbps in your local network for each receiver"));
	CHECK(has(all_notes(s), "Version 6.4 or later is best."));
	CHECK(s.network_up_kbps == 0);
	out.output_receivers = 1;
	s = build_doctor_section({}, "0.1.2", out);
	CHECK(s.workloads[0].active);
	{ // nothing is cut or refused on the way to the doctor
		ntj::doctor::ParseResult p = ntj::doctor::parse_section(ntj::doctor::section_to_json(s), "mcam");
		CHECK(p.ok && p.problems.empty() && p.section.notes.size() == s.notes.size());
		for (size_t i = 0; i < s.notes.size() && i < p.section.notes.size(); i++)
			CHECK_STR(p.section.notes[i].text, s.notes[i].text);
		CHECK(p.section.workloads.size() == 1 && p.section.workloads[0].kind == ntj::doctor::Kind::Send);
	}

	// what the doctor receives is what was built, and says nothing about an address
	s = build_doctor_section(three, "0.1.2");
	std::string json = ntj::doctor::section_to_json(s);
	ntj::doctor::ParseResult r = ntj::doctor::parse_section(json, "mcam");
	CHECK(r.ok && r.problems.empty());
	CHECK_EQ(r.section.workloads.size(), static_cast<size_t>(3));
	CHECK_STR(r.section.state, s.state);
	CHECK(json.find("192.") == std::string::npos && json.find("host") == std::string::npos);
}

static void test_doctor_pictures()
{
	// Words that stand still or change now and then cost next to nothing, and are not counted.
	DoctorPicture p;
	p.connected = true;
	p.width = 1920;
	p.height = 1080;
	p.pixels_per_second = 1920 * 1080;
	p.kbps = 2500;
	const auto with = [](const std::vector<DoctorPicture> &all) { return build_doctor_section({}, "0.1.0", DoctorNdi(), DoctorWhip(), all); };
	CHECK(with({p, p, p}).workloads.empty() && with({p}).network_down_kbps == 0 && with({p}).notes.empty());

	// Moving pictures: with what went on, in whole pictures.
	p.pixels_per_second = 1920.0 * 1080 * 10;
	p.kbps = 30000;
	const ntj::doctor::Section s = with({p});
	CHECK_EQ(s.workloads.size(), static_cast<size_t>(1));
	CHECK(s.workloads[0].kind == ntj::doctor::Kind::Receive && s.workloads[0].fps == 10 && !s.workloads[0].active);
	CHECK(s.network_down_kbps == 30000);
	CHECK(has(all_notes(s), "up to 30 Mbps so far"));
	CHECK(with({p, p}).network_down_kbps == 60000);
	// It comes on top of a phone.
	CHECK(build_doctor_section({phone_for_doctor(Protocol::Srt, 1920, 1080, 30)}, "0.1.0", DoctorNdi(), DoctorWhip(), {p}).network_down_kbps == 40000);

	// Many small changes that hardly take any network.
	p.kbps = 100;
	CHECK(has(all_notes(with({p})), "took less than 1 Mbps so far"));

	p.connected = false;
	CHECK(with({p}).workloads.empty());
	p.connected = true;
	p.width = 0; // it never told its size
	CHECK(with({p}).workloads.empty());
}

int main()
{
	test_fps_of_the_phone();
	test_doctor_section();
	test_doctor_pictures();
	test_address();
	test_validation();
	test_phone_name();
	test_chosen_phone();
	test_address_turn();
	test_decide();
	test_child_equality();
	test_child_ready();
	test_switcher();
	test_http_parse();
#ifndef _WIN32
	test_http_client();
#endif
	test_poller();
	test_discovery();

	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
