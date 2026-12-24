// Tests of the decisions of the NDI output (src/ndi/output_logic.*). No libobs, no NDI.
#include <cstdio>
#include <string>

#include "check.hpp"
#include "ndi/output_logic.hpp"

using namespace ntj::ndi;

namespace {

bool contains(const std::string &s, const std::string &part)
{
	return s.find(part) != std::string::npos;
}

void test_names()
{
	CHECK_STR(clean_ndi_name("OBS"), "OBS");
	CHECK_STR(clean_ndi_name(""), "OBS");
	CHECK_STR(clean_ndi_name("   "), "OBS");
	CHECK_STR(clean_ndi_name("  Stage   left  "), "Stage left");
	CHECK_STR(clean_ndi_name("Main (live)"), "Main live");
	CHECK_STR(clean_ndi_name("a/b\\c:d*e?f\"g<h>i|j"), "abcdefghij");
	CHECK_STR(clean_ndi_name("tab\there\nnew\x01line"), "tabherenewline");
	CHECK_STR(clean_ndi_name("()"), "OBS"); // nothing is left
	CHECK_STR(clean_ndi_name("Gereja \xC3\xA9"), "Gereja \xC3\xA9"); // UTF-8 stays
	CHECK_STR(clean_ndi_name("bad\xFF" "byte"), "badbyte");
	CHECK_STR(clean_ndi_name("cut\xE2\x82"), "cut");           // a sequence that ends too early
	CHECK_STR(clean_ndi_name("\xC0\x80zero"), "zero");         // overlong
	CHECK_STR(clean_ndi_name("\xED\xA0\x80x"), "x");           // a surrogate
	std::string long_name(100, 'a');
	CHECK_EQ(clean_ndi_name(long_name).size(), kMaxNameChars);
	// 40 two-byte characters fit, the 41st does not; no character is cut in half
	std::string wide;
	for (int i = 0; i < 60; i++)
		wide += "\xC3\xA9";
	CHECK_EQ(clean_ndi_name(wide).size(), kMaxNameChars * 2);
	CHECK_STR(clean_ndi_name(std::string(kMaxNameChars - 1, 'a') + " b"), std::string(kMaxNameChars - 1, 'a'));
	CHECK_STR(clean_ndi_name("a\xC2\x85" "b"), "ab"); // U+0085 is a control character
}

void test_sanitize()
{
	OutputSettings s;
	s.fps = 25;
	s.name = " x ";
	OutputSettings c = sanitize(s);
	CHECK_EQ(c.fps, 30);
	CHECK_STR(c.name, "x");
	s.fps = 60;
	CHECK_EQ(sanitize(s).fps, 60);
	s.fps = 1000;
	CHECK_EQ(sanitize(s).fps, 60);
	s.fps = -5;
	CHECK_EQ(sanitize(s).fps, 30);
	OutputSettings d;
	CHECK(!d.enabled && !d.start_with_obs && d.fps == 30 && !d.half_size && !d.boost_20db);
	CHECK_STR(d.name, "OBS");
}

void test_divisor_and_rate()
{
	CHECK_EQ(frame_divisor(60, 1, 30), 2u);
	CHECK_EQ(frame_divisor(60, 1, 60), 1u);
	CHECK_EQ(frame_divisor(30, 1, 30), 1u);
	CHECK_EQ(frame_divisor(30, 1, 60), 1u); // OBS has no more than 30
	CHECK_EQ(frame_divisor(120, 1, 30), 4u);
	CHECK_EQ(frame_divisor(120, 1, 60), 2u);
	CHECK_EQ(frame_divisor(60000, 1001, 30), 2u); // 59.94
	CHECK_EQ(frame_divisor(30000, 1001, 30), 1u);
	CHECK_EQ(frame_divisor(25, 1, 30), 1u);
	CHECK_EQ(frame_divisor(24, 1, 30), 1u);
	CHECK_EQ(frame_divisor(144, 1, 60), 2u);
	CHECK_EQ(frame_divisor(0, 1, 30), 1u);
	CHECK_EQ(frame_divisor(60, 0, 30), 1u);
	CHECK_EQ(frame_divisor(60, 1, 0), 1u);

	Rate r = send_rate(60, 1, 2);
	CHECK(r.num == 60 && r.den == 2);
	CHECK(r.fps() > 29.99 && r.fps() < 30.01);
	r = send_rate(60000, 1001, 2);
	CHECK(r.num == 60000 && r.den == 2002);
	r = send_rate(0, 0, 3);
	CHECK(r.num == 30 && r.den == 1);
	r = send_rate(60, 1, 0);
	CHECK(r.num == 60 && r.den == 1);
}

void test_size()
{
	CHECK(send_size(1920, 1080, false) == (Size{1920, 1080}));
	CHECK(send_size(1920, 1080, true) == (Size{1280, 720}));
	CHECK(send_size(1280, 720, true) == (Size{1280, 720}));
	CHECK(send_size(1024, 576, true) == (Size{1024, 576})); // already smaller
	CHECK(send_size(2560, 1440, true) == (Size{1280, 720}));
	CHECK(send_size(3840, 2160, true) == (Size{1280, 720}));
	CHECK(send_size(1920, 1200, true) == (Size{1152, 720})); // 16:10
	CHECK(send_size(1000, 1001, true).w % 2 == 0);          // always even
	CHECK(send_size(0, 1080, true) == (Size{0, 1080}));
}

void test_layout()
{
	PlaneLayout l = plane_layout(PixelFormat::Nv12, 1920, 1080);
	CHECK_EQ(l.planes, 2);
	CHECK_EQ(l.row_bytes[0], 1920u);
	CHECK_EQ(l.rows[0], 1080u);
	CHECK_EQ(l.row_bytes[1], 1920u);
	CHECK_EQ(l.rows[1], 540u);
	CHECK_EQ(l.offset[1], 1920u * 1080u);
	CHECK_EQ(l.total, 1920u * 1080u * 3 / 2);

	l = plane_layout(PixelFormat::I420, 1920, 1080);
	CHECK_EQ(l.planes, 3);
	CHECK_EQ(l.row_bytes[1], 960u);
	CHECK_EQ(l.rows[2], 540u);
	CHECK_EQ(l.offset[1], 1920u * 1080u);
	CHECK_EQ(l.offset[2], 1920u * 1080u + 960u * 540u);
	CHECK_EQ(l.total, 1920u * 1080u * 3 / 2);

	l = plane_layout(PixelFormat::Bgra, 1280, 720);
	CHECK_EQ(l.planes, 1);
	CHECK_EQ(l.row_bytes[0], 5120u);
	CHECK_EQ(l.total, 5120u * 720u);

	l = plane_layout(PixelFormat::Nv12, 5, 3); // odd sizes round the chroma up
	CHECK_EQ(l.row_bytes[1], 6u);
	CHECK_EQ(l.rows[1], 2u);
	CHECK_EQ(l.total, 15u + 12u);

	l = plane_layout(PixelFormat::Unsupported, 1920, 1080);
	CHECK_EQ(l.planes, 0);
	CHECK_EQ(l.total, 0u);

	CHECK_STR(pixel_format_name(PixelFormat::Nv12), "NV12");
	CHECK_STR(pixel_format_name(PixelFormat::I420), "I420");
	CHECK_STR(pixel_format_name(PixelFormat::Bgra), "BGRA");
	CHECK_STR(pixel_format_name(PixelFormat::Unsupported), "");
}

void test_network()
{
	// the measured figures, one receiver
	CHECK_EQ(network_kbps(1920, 1080, 60, 1), 137000u);
	CHECK_EQ(network_kbps(1920, 1080, 30, 1), 113000u);
	CHECK_EQ(network_kbps(1280, 720, 60, 1), 103000u);
	CHECK_EQ(network_kbps(1280, 720, 30, 1), 75000u);
	// receivers add up
	CHECK_EQ(network_kbps(1920, 1080, 30, 2), 226000u);
	CHECK_EQ(network_kbps(1920, 1080, 30, 3), 339000u);
	CHECK_EQ(network_kbps(1920, 1080, 30, 0), 0u);
	CHECK_EQ(network_kbps(1920, 1080, 30, -1), 0u);
	CHECK_EQ(network_kbps(0, 0, 30, 1), 0u);
	CHECK_EQ(network_kbps(1920, 1080, 0, 1), 0u);
	// in between and beyond: monotonic
	uint32_t a = network_kbps(1920, 1080, 45, 1);
	CHECK(a > 113000u && a < 137000u);
	uint32_t b = network_kbps(1600, 900, 30, 1);
	CHECK(b > 75000u && b < 113000u);
	CHECK(network_kbps(3840, 2160, 30, 1) > 113000u);
	CHECK(network_kbps(640, 360, 30, 1) < 75000u);
	CHECK(network_kbps(640, 360, 30, 1) > 0u);
	CHECK(network_kbps(1920, 1080, 24, 1) < 113000u);
	CHECK(network_kbps(1920, 1080, 24, 1) > 0u);
	CHECK(network_kbps(1920, 1080, 120, 1) > 137000u);
}

void test_gain()
{
	CHECK(audio_gain(false) == 1.0f);
	CHECK(audio_gain(true) == 10.0f);
}

Situation base()
{
	Situation s;
	s.enabled = true;
	s.sender_ready = true;
	return s;
}

void test_sound_behind()
{
	const int64_t ms = 1000000;
	CHECK(sound_behind_ms(30 * ms, 5 * ms) == 0);    // one block of sound later: normal
	CHECK(sound_behind_ms(64 * ms, 5 * ms) == 0);    // 59 ms: below the limit
	CHECK(sound_behind_ms(65 * ms, 5 * ms) == 60);   // 60 ms
	CHECK(sound_behind_ms(305 * ms, 5 * ms) == 300);
	CHECK(sound_behind_ms(307 * ms, 5 * ms) == 300); // steps of 10
	CHECK(sound_behind_ms(310 * ms, 5 * ms) == 310); // rounded to the nearest 10
	CHECK(sound_behind_ms(5 * ms, 305 * ms) == 0);   // sound ahead of the picture: nothing to say
	CHECK(sound_behind_ms(0, 0) == 0);
	CHECK(sound_behind_ms(900000 * ms, 0) == 5000);  // capped
}

void test_decide()
{
	// nobody watches: nothing is attached
	CHECK(decide_action(base()) == Action::None);
	Situation s = base();
	s.receivers = 1;
	CHECK(decide_action(s) == Action::Attach);
	// the first receiver attaches only when everything is there
	s = base();
	s.receivers = 2;
	s.enabled = false;
	CHECK(decide_action(s) == Action::None);
	s = base();
	s.receivers = 1;
	s.sender_ready = false;
	CHECK(decide_action(s) == Action::None);
	s = base();
	s.receivers = 1;
	s.blocked = true;
	CHECK(decide_action(s) == Action::None);
	s = base();
	s.receivers = 1;
	s.format_ok = false;
	CHECK(decide_action(s) == Action::None);

	// attached and watched: stay
	s = base();
	s.attached = true;
	s.receivers = 1;
	CHECK(decide_action(s) == Action::None);
	// receiver gone: stay for 10 s, then go
	s.receivers = 0;
	s.ms_without_receiver = 0;
	CHECK(decide_action(s) == Action::None);
	s.ms_without_receiver = kIdleDetachMs - 1;
	CHECK(decide_action(s) == Action::None);
	s.ms_without_receiver = kIdleDetachMs;
	CHECK(decide_action(s) == Action::Detach);
	CHECK_EQ(kIdleDetachMs, 10000);
	// a receiver that comes back in time keeps it
	s.receivers = 1;
	s.ms_without_receiver = 9000;
	CHECK(decide_action(s) == Action::None);

	// switched off, no source, or OBS changes its profile: off at once, whatever the receivers do
	s = base();
	s.attached = true;
	s.receivers = 3;
	s.enabled = false;
	CHECK(decide_action(s) == Action::Detach);
	s = base();
	s.attached = true;
	s.receivers = 3;
	s.sender_ready = false;
	CHECK(decide_action(s) == Action::Detach);
	s = base();
	s.attached = true;
	s.receivers = 3;
	s.blocked = true;
	CHECK(decide_action(s) == Action::Detach);
	// other settings (rate, size): off, to be attached again with the new ones
	s = base();
	s.attached = true;
	s.receivers = 1;
	s.config_changed = true;
	CHECK(decide_action(s) == Action::Detach);
	// not attached, so config_changed means nothing
	s = base();
	s.receivers = 1;
	s.config_changed = true;
	CHECK(decide_action(s) == Action::Attach);
	// not attached and off: nothing to do
	s = base();
	s.enabled = false;
	CHECK(decide_action(s) == Action::None);
}

void test_labels()
{
	CHECK_STR(resolution_label(1080, 30), "1080p30");
	CHECK_STR(resolution_label(1080, 29.97), "1080p30");
	CHECK_STR(resolution_label(720, 59.94), "720p60");
	CHECK_STR(resolution_label(720, 60), "720p60");
	CHECK_STR(sending_text({1920, 1080}, 30), "Sending 1080p30, about 113 Mbps for each receiver");
	CHECK_STR(sending_text({1920, 1080}, 60), "Sending 1080p60, about 137 Mbps for each receiver");
	CHECK_STR(sending_text({1280, 720}, 60), "Sending 720p60, about 103 Mbps for each receiver");
	CHECK_STR(sending_text({1280, 720}, 30), "Sending 720p30, about 75 Mbps for each receiver");
}

StateInput ready_input()
{
	StateInput in;
	in.enabled = true;
	in.runtime = RuntimeKind::Ready;
	in.size = {1920, 1080};
	in.fps = 30;
	return in;
}

bool has_note(const StateText &t, const std::string &part)
{
	for (const std::string &n : t.notes)
		if (contains(n, part))
			return true;
	return false;
}

void test_state_text()
{
	// off
	StateInput in = ready_input();
	in.enabled = false;
	StateText t = build_state_text(in);
	CHECK(contains(t.headline, "Off"));
	CHECK(t.tone == Tone::Normal);
	CHECK(!t.runtime_link);
	CHECK(has_note(t, "network cable"));
	CHECK(has_note(t, "locks its video settings"));

	// off, and the runtime is missing: the link is there, but the headline stays calm
	in.runtime = RuntimeKind::Missing;
	t = build_state_text(in);
	CHECK(contains(t.headline, "Off"));
	CHECK(t.runtime_link);
	CHECK(has_note(t, "not installed"));

	// ready, nobody is watching
	in = ready_input();
	t = build_state_text(in);
	CHECK_STR(t.headline, "Ready, nobody is watching");
	CHECK(has_note(t, "Each receiver takes about 113 Mbps at 1080p30"));
	CHECK(has_note(t, "network cable"));
	CHECK(has_note(t, "locks its video settings"));
	CHECK(!t.runtime_link);

	// attached but nobody there yet: still "ready"
	in.sending = true;
	CHECK_STR(build_state_text(in).headline, "Ready, nobody is watching");

	// sending
	in.receivers = 1;
	t = build_state_text(in);
	CHECK_STR(t.headline, "Sending 1080p30, about 113 Mbps for each receiver");
	CHECK(t.tone == Tone::Normal);
	in.receivers = 3;
	CHECK_STR(build_state_text(in).headline, "Sending 1080p30, about 113 Mbps for each receiver"); // the count of receivers does not show

	// wrong colour format
	in = ready_input();
	in.format_ok = false;
	in.format_name = "I444";
	t = build_state_text(in);
	CHECK(contains(t.headline, "Set Color Format to NV12"));
	CHECK(contains(t.headline, "I444"));
	CHECK(t.tone == Tone::Bad);
	in.format_name.clear();
	CHECK(contains(build_state_text(in).headline, "Set Color Format to NV12"));

	// runtime problems: the runtime's own text, or ours, and the link
	in = ready_input();
	in.runtime = RuntimeKind::Missing;
	in.runtime_text = "NDI Runtime is not installed.";
	t = build_state_text(in);
	CHECK_STR(t.headline, "NDI Runtime is not installed.");
	CHECK(t.tone == Tone::Bad);
	CHECK(t.runtime_link);
	in.runtime_text.clear();
	CHECK(contains(build_state_text(in).headline, "not installed"));
	in.runtime = RuntimeKind::TooOld;
	CHECK(contains(build_state_text(in).headline, "too old"));
	in.runtime = RuntimeKind::CannotLoad;
	CHECK(contains(build_state_text(in).headline, "cannot be loaded"));
	// the runtime text wins over the format text
	in.format_ok = false;
	CHECK(!contains(build_state_text(in).headline, "Color Format"));

	// starting
	in = ready_input();
	in.starting = true;
	CHECK(contains(build_state_text(in).headline, "Starting"));

	// the NDI source could not be made: red, says it tries again; the runtime text still wins, "off" wins
	in = ready_input();
	in.failed = true;
	t = build_state_text(in);
	CHECK(contains(t.headline, "could not be started"));
	CHECK(contains(t.headline, "Trying again"));
	CHECK(t.tone == Tone::Bad);
	in.enabled = false;
	CHECK(contains(build_state_text(in).headline, "Off"));
	in = ready_input();
	in.failed = true;
	in.runtime = RuntimeKind::Missing;
	in.runtime_text = "NDI Runtime is not installed.";
	CHECK_STR(build_state_text(in).headline, "NDI Runtime is not installed.");

	// sound behind the picture: a note only while sending and only when it is set
	in = ready_input();
	in.receivers = 1;
	in.sending = true;
	CHECK(!has_note(build_state_text(in), "behind the picture"));
	in.sound_behind_ms = 300;
	CHECK(has_note(build_state_text(in), "about 300 ms behind the picture"));
	in.sending = false;
	CHECK(!has_note(build_state_text(in), "behind the picture"));

	// dropped pictures and colour range
	in = ready_input();
	in.dropped = 1;
	CHECK(has_note(build_state_text(in), "1 picture."));
	in.dropped = 12;
	CHECK(has_note(build_state_text(in), "12 pictures."));
	in.dropped = 0;
	in.full_range = true;
	CHECK(has_note(build_state_text(in), "full colour range"));
	// an old runtime: advice and the link
	in = ready_input();
	in.advise_update = true;
	t = build_state_text(in);
	CHECK(has_note(t, "older than 6.4"));
	CHECK(t.runtime_link);

	// nothing private in any text: no address, no path, no host name
	in = ready_input();
	in.receivers = 2;
	in.sending = true;
	in.dropped = 3;
	in.full_range = true;
	in.advise_update = true;
	t = build_state_text(in);
	std::string all = t.headline;
	for (const std::string &n : t.notes)
		all += " " + n;
	CHECK(!contains(all, "192.168"));
	CHECK(!contains(all, "C:\\"));
	CHECK(!contains(all, "http"));
}

} // namespace

int main()
{
	test_names();
	test_sanitize();
	test_divisor_and_rate();
	test_size();
	test_layout();
	test_network();
	test_gain();
	test_sound_behind();
	test_decide();
	test_labels();
	test_state_text();
	std::printf("ndi_output_logic_test: %d passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
