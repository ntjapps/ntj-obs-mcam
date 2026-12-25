// The doctor in a real libobs without a user interface.
//
//   * The plugin ntj-obs-mcam is loaded as a module: it registers its section, and it may add the menu entry.
//   * "vertical" is played by this program, which carries its own copy of the doctor module like a plugin would. Its
//     section is made by the test.
//   * "capture" is a bare pair of procedures that the test makes say anything, also nonsense.
//   * The frontend of OBS is a stand-in (tests/fake_frontend.cpp) that keeps the menu entries and "opens" the window.
//     The test then reads the properties of the window source and presses its buttons, as OBS's window would.
//
// scenario "tie": both offer the same version, so NTJ MCam (first in the order) owns the menu entry and serves the window.
// scenario "newer": the test's copy offers the next version and owns it.
//
// usage: doctor_headless_test <plugin.so> <plugin data dir> <tie|newer> <obs-x264.so> <obs-x264 data dir>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/doctor/collect.hpp"
#include "../src/doctor/doctor.hpp"
#include "../src/doctor/measure.hpp"
#include "../src/doctor/section.hpp"

// Xlib defines macros such as Bool and None, so it comes after our own headers.
#include <obs-nix-platform.h>
#include <obs.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <X11/Xlib.h>
#undef None // Xlib defines it, and the doctor has an Encoder::None
#undef Status
#undef Bool

using namespace ntj::doctor;

extern "C" {
size_t fake_menu_count(void);
const char *fake_menu_name(size_t i);
void fake_menu_click(size_t i);
obs_source_t *fake_window_source(void);
void fake_close_window(void);
int fake_windows_opened(void);
void fake_set_streaming(bool on);
void fake_set_recording(bool on);
void fake_set_profile(const char *dir, const char *mode, const char *encoder_id);
}

// The plugin has other entries in the menu too, so a test names the one it means.
static size_t menu_entries(const std::string &name)
{
	size_t n = 0;
	for (size_t i = 0; i < fake_menu_count(); i++)
		n += name == fake_menu_name(i);
	return n;
}

static void menu_click(const std::string &name)
{
	for (size_t i = 0; i < fake_menu_count(); i++) {
		if (name == fake_menu_name(i)) {
			fake_menu_click(i);
			return;
		}
	}
}

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string &what)
{
	if (ok) {
		g_pass++;
	} else {
		g_fail++;
		std::printf("FAIL  %s\n", what.c_str());
		std::fflush(stdout);
	}
}
#define CHECK(cond) check((cond), std::string("line ") + std::to_string(__LINE__) + ": " #cond)
#define CHECKM(cond, msg) check((cond), std::string("line ") + std::to_string(__LINE__) + ": " #cond "  " + (msg))

static void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}

static int64_t now_ms()
{
	return static_cast<int64_t>(os_gettime_ns() / 1000000);
}

static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	int64_t end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		if (f())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(25));
	}
	return f();
}

static bool contains(const std::string &hay, const std::string &needle)
{
	return hay.find(needle) != std::string::npos;
}

// ------------------------------------------------------------------ the log

static std::mutex g_log_mx;
static std::vector<std::string> g_doctor_log;
static void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[4096];
	vsnprintf(buf, sizeof(buf), fmt, args);
	std::string line = buf;
	if (contains(line, "[ntj-doctor]") || contains(line, "[ntj-obs-mcam]")) {
		std::lock_guard<std::mutex> lk(g_log_mx);
		g_doctor_log.push_back(line);
	}
	if (level <= LOG_WARNING)
		std::printf("    [obs] %s\n", buf);
}

// ------------------------------------------------------------------ the sections of the others

static std::mutex g_mx;
static std::string g_capture_json;
static bool g_capture_silent = false;
static std::atomic<bool> g_vertical_active{false};
static std::string g_tmp;

static void capture_offer(void *, calldata_t *cd)
{
	calldata_set_int(cd, "version", 1);
}
static void capture_section(void *, calldata_t *cd)
{
	std::lock_guard<std::mutex> lk(g_mx);
	if (!g_capture_silent)
		calldata_set_string(cd, "json", g_capture_json.c_str());
}

static const char *kBaitKey = "live_123456789_abcdefghijklmnop";
static const char *kBaitHost = "live.example.com";
static const char *kBaitIp = "192.168.0.7";

static std::string vertical_json()
{
	Section s;
	s.plugin = "vertical";
	s.plugin_version = "0.2.0";
	s.state = g_vertical_active ? "Live, 2 destinations." : "Not live, 2 destinations are set up.";
	Workload e;
	e.kind = Kind::Encode;
	e.label = "Vertical picture";
	e.width = 320;
	e.height = 180;
	e.fps = 30;
	e.encoder = Encoder::X264;
	e.preset = "ultrafast";
	e.bitrate_kbps = 1000;
	e.active = g_vertical_active;
	s.workloads.push_back(e);
	Workload c;
	c.kind = Kind::Compose;
	c.label = "Cut from the program";
	c.width = 320;
	c.height = 180;
	c.fps = 30;
	c.active = g_vertical_active;
	s.workloads.push_back(c);
	s.network_up_kbps = 2000;
	s.disk_path = g_tmp + "/rec";
	if (g_vertical_active)
		s.measured_cpu_cores = 0.1;
	s.notes.push_back({Level::Ok, "One encoder serves both destinations."});
	s.notes.push_back({Level::Advice, std::string("Sending to rtmp://") + kBaitHost + "/app/" + kBaitKey + " from " + kBaitIp});
	return section_to_json(s);
}

static std::string good_capture_json()
{
	Section s;
	s.plugin = "capture";
	s.plugin_version = "0.3.1";
	s.state = "Recording 2 cameras.";
	Workload e;
	e.kind = Kind::Encode;
	e.label = "Camera 1";
	e.width = 320;
	e.height = 180;
	e.fps = 30;
	e.encoder = Encoder::X264;
	e.preset = "ultrafast";
	e.bitrate_kbps = 1000;
	s.workloads.push_back(e);
	s.disk_kb_per_s = 500;
	s.disk_path = g_tmp + "/capture";
	s.notes.push_back({Level::Warning, "The capture disk is slow."});
	return section_to_json(s);
}

static void set_capture(const std::string &json, bool silent = false)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_capture_json = json;
	g_capture_silent = silent;
}

// ------------------------------------------------------------------ the window

static void dump(obs_properties_t *props, std::string &out)
{
	for (obs_property_t *p = obs_properties_first(props); p; obs_property_next(&p)) {
		const char *desc = obs_property_description(p);
		if (obs_property_get_type(p) == OBS_PROPERTY_GROUP) {
			out += std::string("## ") + (desc ? desc : "") + "\n";
			dump(obs_property_group_content(p), out);
		} else {
			out += std::string(desc ? desc : "") + "\n";
		}
	}
}

// OBS's properties window keeps one obs_properties_t and draws it again after a button was pressed. It asks the source
// for new properties only when the source sends "update_properties". This stand-in does the same, so that a text
// that the plugin changes in a button's callback is seen here only if the plugin also asks for the reload.
static obs_source_t *g_view_source = nullptr;
static obs_properties_t *g_view_props = nullptr;
static std::atomic<bool> g_reload{false};
static std::vector<obs_source_t *> g_connected;

static void on_update_properties(void *, calldata_t *cd)
{
	void *src = nullptr;
	calldata_get_ptr(cd, "source", &src);
	if (src == g_view_source)
		g_reload = true;
}

static void drop_view()
{
	if (g_view_props)
		obs_properties_destroy(g_view_props);
	g_view_props = nullptr;
	g_view_source = nullptr;
	g_connected.clear();
}

static obs_properties_t *view_of(obs_source_t *w)
{
	if (w != g_view_source) {
		if (g_view_props)
			obs_properties_destroy(g_view_props);
		g_view_props = nullptr;
		g_view_source = w;
		if (std::find(g_connected.begin(), g_connected.end(), w) == g_connected.end()) {
			signal_handler_connect(obs_source_get_signal_handler(w), "update_properties", on_update_properties, nullptr);
			g_connected.push_back(w);
		}
	}
	if (!g_view_props || g_reload.exchange(false)) {
		if (g_view_props)
			obs_properties_destroy(g_view_props);
		g_view_props = obs_source_properties(w);
	}
	return g_view_props;
}

static std::string window_text(obs_source_t *w)
{
	std::string out;
	dump(view_of(w), out);
	return out;
}

// A press, as the window does it: the callback runs on the properties that are shown, and when it says true the
// window only draws them again. What the plugin must do for new text is to send "update_properties"; that is waited
// for here (the window gets it as a queued call) and then the text is read from the new properties.
static bool press(obs_source_t *w, const char *button)
{
	obs_properties_t *props = view_of(w);
	obs_property_t *p = obs_properties_get(props, button);
	bool ok = p && obs_property_button_clicked(p, w);
	if (ok) {
		int64_t end = now_ms() + 1000;
		while (!g_reload && now_ms() < end)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return ok;
}

static std::string button_label(obs_source_t *w, const char *button)
{
	obs_property_t *p = obs_properties_get(view_of(w), button);
	return p ? obs_property_description(p) : "";
}

static std::string first_line_of(const std::string &text)
{
	return text.substr(0, text.find('\n'));
}

// ------------------------------------------------------------------ what a process has

static std::vector<std::string> thread_names()
{
	std::vector<std::string> names;
	if (DIR *d = opendir("/proc/self/task")) {
		while (dirent *e = readdir(d)) {
			if (e->d_name[0] == '.')
				continue;
			std::ifstream f(std::string("/proc/self/task/") + e->d_name + "/comm");
			std::string name;
			std::getline(f, name);
			names.push_back(name);
		}
		closedir(d);
	}
	return names;
}

static size_t thread_count()
{
	return thread_names().size();
}

static size_t threads_named(const std::string &part)
{
	size_t n = 0;
	for (const std::string &t : thread_names()) {
		if (contains(t, part))
			n++;
	}
	return n;
}

static size_t outputs_now()
{
	size_t n = 0;
	obs_enum_outputs([](void *p, obs_output_t *) { (*static_cast<size_t *>(p))++; return true; }, &n);
	return n;
}
static size_t encoders_now()
{
	size_t n = 0;
	obs_enum_encoders([](void *p, obs_encoder_t *) { (*static_cast<size_t *>(p))++; return true; }, &n);
	return n;
}

static std::string read_file(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

// ------------------------------------------------------------------ main

int main(int argc, char **argv)
{
	if (argc != 6) {
		std::printf("usage: doctor_headless_test <plugin.so> <plugin data dir> <tie|newer> <obs-x264.so> <x264 data dir>\n");
		return 2;
	}
	const std::string plugin_path = argv[1], plugin_data = argv[2], scenario = argv[3];
	const bool newer = scenario == "newer";
	const std::string owner = newer ? "vertical" : "mcam";

	char tmpl[] = "/tmp/doctor-test-XXXXXX";
	g_tmp = mkdtemp(tmpl);
	setenv("XDG_CONFIG_HOME", (g_tmp + "/config").c_str(), 1);
	// As a portable OBS: its folder for plugin settings is not the one in the user's profile.
	const std::string module_config = g_tmp + "/portable/plugin_config";
	const std::string store = module_config + "/ntj-doctor/measurements.json";

	base_set_log_handler(log_handler, nullptr);
	step("start libobs with video and audio");
	CHECK(obs_startup("en-US", module_config.c_str(), nullptr));
	Display *dpy = XOpenDisplay(nullptr);
	CHECK(dpy != nullptr);
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(dpy);
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = 30;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = 640;
	ovi.base_height = ovi.output_height = 360;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	CHECK(obs_reset_video(&ovi) == OBS_VIDEO_SUCCESS);
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	CHECK(obs_reset_audio(&oai));

	step("load x264 (OBS's own encoder) and the plugin");
	obs_module_t *x264 = nullptr;
	CHECK(obs_open_module(&x264, argv[4], argv[5]) == MODULE_SUCCESS);
	CHECK(x264 && obs_init_module(x264));
	obs_module_t *module = nullptr;
	CHECK(obs_open_module(&module, plugin_path.c_str(), plugin_data.c_str()) == MODULE_SUCCESS);
	CHECK(module && obs_init_module(module));

	step("the others register their sections; nothing runs while the window is closed");
	set_capture(good_capture_json());
	proc_handler_t *ph = obs_get_proc_handler();
	proc_handler_add(ph, "void ntj_doctor_offer_capture(out int version)", capture_offer, nullptr);
	proc_handler_add(ph, "void ntj_doctor_section_capture(out string json)", capture_section, nullptr);
	Provider vertical;
	vertical.plugin = "vertical";
	vertical.version = newer ? kVersion + 1 : kVersion;
	vertical.section = vertical_json;
	CHECK(register_provider(vertical));
	CHECK(!register_provider(vertical)); // twice is refused
	Provider stranger;
	stranger.plugin = "stranger";
	stranger.section = [] { return std::string(); };
	CHECK(!register_provider(stranger));
	// The output type of the test is registered now, while the modules load, and not later by the measuring thread:
	// libobs adds to its list of output types without a lock.
	{
		int types = 0;
		const char *oid;
		for (size_t i = 0; obs_enum_output_types(i, &oid); i++) {
			if (std::strncmp(oid, "ntj_doctor_null_output_", 23) == 0)
				types++;
		}
		CHECKM(types >= 2, std::to_string(types)); // one in each copy of the module
	}
	measure_timing().baseline_ms = 400;
	if (newer) {
		measure_timing().config_ms = 900;
		measure_timing().trial_ms = 600;
	}

	size_t threads_before = thread_count();
	obs_post_load_modules(); // the plugin's module function
	post_load();             // the test's copy
	CHECK(menu_entries("NTJ Doctor") == 1);
	CHECK(menu_entries("NTJ NDI output") == 1);
	CHECK(thread_count() == threads_before);
	CHECK(threads_named("ntj-doctor") == 0);
	CHECK(fake_windows_opened() == 0);

	step("a phone source that cannot be reached, for the section of NTJ MCam");
	obs_data_t *sd = obs_data_create();
	obs_data_set_string(sd, "host", "127.0.0.1:9");
	obs_source_t *phone_src = obs_source_create("ntj_mcam_source", "doctor test phone", sd, nullptr);
	obs_data_release(sd);
	CHECK(phone_src != nullptr);
	std::this_thread::sleep_for(std::chrono::milliseconds(1500));
	threads_before = thread_count();

	step("the menu entry opens the window, served by the owner");
	menu_click("NTJ Doctor");
	CHECK(fake_windows_opened() == 1);
	obs_source_t *win = fake_window_source();
	CHECK(win != nullptr);
	if (!win)
		return 1;
	CHECKM(std::string(obs_source_get_id(win)) == "ntj_doctor_window_" + owner, obs_source_get_id(win));
	std::string text = window_text(win);
	std::string verdict = first_line_of(text);
	CHECKM(verdict == "Fine" || verdict == "Fine as far as it is known" || verdict == "Tight" || verdict == "Too much for this PC",
	       verdict);
	for (const char *part : {"## This PC", "Processor: ", "Processor use now: ", "Memory: ", "Graphics: ", "## OBS", "Version: ",
				 "Canvas 640x360, output 640x360, 30 frames per second", "## Available",
				 "x264 (processor): ready", "Intel Quick Sync: this OBS cannot use it here",
				 "NDI cameras: possible, with the free NDI 6 Runtime", "## Plugins", "NTJ MCam: installed, version ",
				 "NTJ Vertical: installed, version 0.2.0", "NTJ Capture: installed, version 0.3.1", "## Impact of NTJ MCam",
				 "No phone can be reached.",
				 "Phone 1 cannot be reached now. For its load 1280x720 at 30 frames per second is assumed.",
				 "Phone 1 (WebRTC, off now)", "## In total",
				 "## Impact of NTJ Vertical", "Not live, 2 destinations are set up.", "Vertical picture (1 encoder x264 (processor) ultrafast, 320x180 at 30 fps, 1.0 Mbps)",
				 "a rough estimate", "Upload: 2.0 Mbps", "## Impact of NTJ Capture", "Recording 2 cameras.",
				 "The capture disk is slow.", "Disk: 1.8 GB per hour on /"}) {
		CHECKM(contains(text, part), std::string("missing: ") + part + "\n" + text);
	}
	CHECK(contains(text, "Camera 1 (1 encoder x264 (processor) ultrafast"));
	// a recording to disk does not use the internet line: the capture plugin does not say, and nothing is guessed
	{
		std::string cap = text.substr(text.find("## Impact of NTJ Capture"));
		CHECK(!contains(cap, "Upload: 1.0 Mbps"));
		CHECK(contains(cap, "Upload: this plugin does not say how much it sends"));
	}
	CHECK(!contains(text, "obs_x264") && !contains(text, "obs_qsv11")); // no internal ids in the window
	CHECK(threads_named("ntj-doctor") == 0); // opening the window starts nothing

	step("the report file box is empty when the window opens (OBS would show a default path, with the user name)");
	{
		obs_data_t *s = obs_source_get_settings(win);
		CHECK(std::string(obs_data_get_string(s, "report_file")).empty());
		CHECK(!contains(obs_data_get_json(s), g_tmp));
		obs_data_release(s);
		obs_property_t *p = obs_properties_get(view_of(win), "report_file");
		CHECK(p != nullptr);
		CHECK(p && contains(obs_property_description(p), "empty: the doctor's own folder"));
	}

	step("nothing private reaches the window");
	for (const char *secret : {kBaitHost, kBaitKey, kBaitIp, "doctor-test-", "<"})
		CHECKM(!contains(text, secret), std::string("leaked: ") + secret);

	step("what others give is checked: nonsense, too much, another name, nothing");
	struct Case {
		const char *name;
		std::string json;
		bool silent;
		const char *expect;
		const char *absent;
	};
	std::string huge = "{\"plugin\":\"capture\",\"contract\":1,\"state\":\"" + std::string(200000, 'x') + "\"}";
	std::string evil = "{\"plugin\":\"capture\",\"contract\":1,\"state\":\"<b>bold</b> state\",\"future\":[[[[[1]]]]],"
			   "\"workloads\":[{\"kind\":\"encode\",\"label\":\"<i>x</i>\",\"width\":1e30,\"height\":-4,\"fps\":\"fast\"}],"
			   "\"notes\":[";
	for (int i = 0; i < 50; i++)
		evil += std::string(i ? "," : "") + "{\"level\":\"advice\",\"text\":\"note-" + std::to_string(i) + "\"}";
	evil += "]}";
	std::vector<Case> cases = {
		{"not JSON", "this is not json", false, "NTJ Capture: installed, but it needs an update", "Recording 2 cameras"},
		{"too big", huge, false, "NTJ Capture: installed, but it needs an update", "xxxxxxxx"},
		{"another plugin's name", vertical_json(), false, "NTJ Capture: installed, but it needs an update", ""},
		{"no contract", "{\"plugin\":\"capture\"}", false, "NTJ Capture: installed, but it needs an update", ""},
		{"no answer at all", "", true, "NTJ Capture: installed, but it needs an update", ""},
		{"a list instead of an object", "[1,2,3]", false, "NTJ Capture: installed, but it needs an update", ""},
		{"hostile but readable", evil, false, "(b)bold(/b) state", "note-12"},
	};
	for (const Case &c : cases) {
		set_capture(c.json, c.silent);
		CHECKM(press(win, "check_again"), c.name);
		std::string t = window_text(win);
		CHECKM(contains(t, c.expect), std::string(c.name) + ": missing '" + c.expect + "'");
		if (*c.absent)
			CHECKM(!contains(t, c.absent), std::string(c.name) + ": shows '" + c.absent + "'");
		CHECKM(!contains(t, "<"), std::string(c.name) + ": markup got through");
		CHECKM(contains(t, "## Impact of NTJ Vertical") && contains(t, "## Impact of NTJ MCam"),
		       std::string(c.name) + ": the other sections are gone");
		CHECKM(contains(t, "note-11") == (c.json == evil), c.name);
		std::string v = first_line_of(t);
		CHECKM(v == "Fine" || v == "Fine as far as it is known" || v == "Tight" || v == "Too much for this PC", v);
	}
	set_capture(good_capture_json());
	CHECK(press(win, "check_again"));
	CHECK(contains(window_text(win), "Impact of NTJ Capture"));

	step("the stream encoder of Advanced output: the preset and bitrate are read from streamEncoder.json of the profile");
	{
		const std::string profile_dir = g_tmp + "/profile";
		mkdir(profile_dir.c_str(), 0700);
		auto write_encoder_file = [&](const std::string &json) {
			std::ofstream f(profile_dir + "/streamEncoder.json", std::ios::binary);
			f << json;
		};
		auto refresh = [&] {
			CHECK(press(win, "check_again"));
			return window_text(win);
		};
		write_encoder_file(std::string("{\"bitrate\":4500,\"preset\":\"medium\",\"rate_control\":\"CBR\",\"key\":\"") + kBaitKey +
				   "\",\"server\":\"rtmp://" + kBaitHost + "/app\"}");
		fake_set_profile(profile_dir.c_str(), "Advanced", "obs_x264");
		std::string adv = refresh();
		CHECKM(contains(adv, "Stream encoder: x264, preset medium"), adv);
		CHECKM(contains(adv, "## Impact of OBS stream") && contains(adv, "OBS stream (1 encoder x264 (processor) medium, 640x360 at 30 fps, 4.5 Mbps)"), adv);
		CHECK(contains(adv, "Upload: 4.5 Mbps"));
		CHECK(!contains(adv, "preset of the OBS stream could not be read"));
		for (const char *secret : {kBaitKey, kBaitHost, profile_dir.c_str()})
			CHECKM(!contains(adv, secret), std::string("leaked: ") + secret);
		// a file without a preset: said, and veryfast is what is counted
		write_encoder_file("{\"bitrate\":2500}");
		adv = refresh();
		CHECKM(contains(adv, "Stream encoder: x264, preset not known (veryfast is assumed)"), adv);
		CHECK(contains(adv, "The x264 preset of the OBS stream could not be read, so veryfast is assumed."));
		CHECK(contains(adv, "OBS stream (1 encoder x264 (processor), 640x360 at 30 fps, 2.5 Mbps)"));
		CHECK(first_line_of(adv) == "Fine as far as it is known" || first_line_of(adv) == "Tight" || first_line_of(adv) == "Too much for this PC");
		// no file at all
		unlink((profile_dir + "/streamEncoder.json").c_str());
		adv = refresh();
		CHECK(contains(adv, "preset not known (veryfast is assumed)"));
		// an encoder that the doctor does not map is said, not left out in silence
		fake_set_profile(profile_dir.c_str(), "Advanced", "ffmpeg_svt_av1");
		adv = refresh();
		CHECKM(contains(adv, "The stream of OBS itself is not counted because its encoder, ffmpeg_svt_av1, is one that the doctor does not know."), adv);
		CHECK(!contains(adv, "## Impact of OBS stream"));
		// Advanced mode does not fall back: a hardware encoder that this OBS lacks stops the stream, and the window says so
		fake_set_profile(profile_dir.c_str(), "Advanced", "obs_qsv11_v2");
		adv = refresh();
		// the reason is listed whatever else the machine is busy with; which one the advice is about depends on the
		// processor load of the PC the test runs on (the unit tests check the advice)
		CHECKM(contains(adv, "Reason: OBS is set to stream with Intel Quick Sync, which is not available on this PC, so the stream will not start"), adv);
		CHECK(first_line_of(adv) == "Too much for this PC");
		CHECK(!contains(adv, "## Impact of OBS stream") && !contains(adv, "x264 veryfast"));
		// Simple mode swaps it for x264 when OBS loads the profile, so it is not called a stop there
		fake_set_profile(profile_dir.c_str(), "Simple", "obs_qsv11");
		adv = refresh();
		CHECK(!contains(adv, "the stream will not start"));
		// Simple mode keeps its preset in the profile, as before
		fake_set_profile(profile_dir.c_str(), "Simple", "x264_lowcpu");
		adv = refresh();
		CHECKM(contains(adv, "Stream encoder: x264, preset ultrafast"), adv);
		fake_set_profile("", "Simple", "");
		adv = refresh();
		CHECK(contains(adv, "Stream encoder: not known"));
		CHECK(!contains(adv, "## Impact of OBS stream"));
		unlink((profile_dir + "/basic.ini").c_str());
		rmdir(profile_dir.c_str());
	}

	step("measuring is refused when it must be");
	g_vertical_active = true;
	CHECK(press(win, "measure"));
	text = window_text(win);
	CHECKM(contains(text, "NTJ Vertical is working. Stop it first."), text);
	CHECK(threads_named("ntj-doctor") == 0);
	CHECK(contains(text, "Measure this PC"));
	CHECK(contains(text, "Measured while it runs: ")); // what the plugin measures on itself
	g_vertical_active = false;
	fake_set_streaming(true);
	CHECK(press(win, "measure"));
	CHECK(contains(window_text(win), "OBS is streaming. Stop the stream first."));
	fake_set_streaming(false);
	fake_set_recording(true);
	CHECK(press(win, "measure"));
	CHECK(contains(window_text(win), "OBS is recording. Stop the recording first."));
	fake_set_recording(false);
	CHECK(threads_named("ntj-doctor") == 0);
	CHECK(!std::ifstream(store).good());

	// What a measurement must leave behind: nothing.
	step("measuring: a real measurement of a small size");
	size_t outputs_before = outputs_now(), encoders_before = encoders_now();
	threads_before = thread_count();
	int64_t t0 = now_ms();
	CHECK(press(win, "measure"));
	text = window_text(win);
	CHECKM(contains(text, "Measuring, about "), text);
	CHECK(button_label(win, "measure") == "Cancel measuring");
	CHECK(wait_until([&] { return threads_named("ntj-doctor-meas") >= 1; }, 1000));
	CHECK(wait_until([&] { return contains(window_text(win), "Done in "); }, 30000));
	int64_t took = now_ms() - t0;
	CHECKM(took < 20500, std::to_string(took) + " ms");
	printf("    measuring took %lld ms\n", static_cast<long long>(took));
	text = window_text(win);
	CHECK(button_label(win, "measure") == "Measure this PC");
	printf("----- window text after a measurement -----\n%s----- end of window text -----\n", text.c_str());
	CHECK(!contains(text, "Measuring, about "));
	CHECKM(contains(text, "x264 (processor) ultrafast 320x180 at 30 fps: works, ") ||
		       contains(text, "x264 (processor) ultrafast 320x180 at 30 fps: works; its processor time is too small"),
	       text);
	CHECKM(contains(text, "measured on this PC"), text); // the figure of the workload now comes from the measurement
	CHECK(!contains(text, "does not work"));
	CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));
	CHECK(wait_until([&] { return thread_count() == threads_before; }, 3000));
	CHECK(outputs_now() == outputs_before);
	CHECK(encoders_now() == encoders_before);
	std::string saved = read_file(store);
	CHECKM(contains(saved, "\"encoder\":\"x264\"") && contains(saved, "\"preset\":\"ultrafast\"") && contains(saved, "\"width\":320"), saved);
	CHECK(!contains(saved, g_tmp));
	CHECK(!std::ifstream(g_tmp + "/config/obs-studio/plugin_config/ntj-doctor/measurements.json").good()); // portable

	step("the measurement is kept for this processor and this OBS version: a new window knows it at once");
	obs_source_t *again = nullptr;
	menu_click("NTJ Doctor");
	again = fake_window_source();
	CHECK(again != nullptr && again != win);
	if (again) {
		CHECK(contains(window_text(again), "measured on this PC"));
		obs_source_release(again);
	}
	obs_source_release(win); // the old window was closed by opening the new one; this is our own reference
	drop_view();
	win = fake_window_source();
	CHECK(win != nullptr);
	if (!win)
		return 1;

	step("measuring can be cancelled, and nothing is kept from it");
	std::string before_cancel = read_file(store);
	CHECK(press(win, "measure"));
	CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of "); }, 3000));
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	t0 = now_ms();
	CHECK(press(win, "measure")); // the same button, now "Cancel measuring"
	CHECK(wait_until([&] { return contains(window_text(win), "Cancelled. Nothing was kept."); }, 4000));
	took = now_ms() - t0;
	CHECKM(took < 2500, std::to_string(took) + " ms to cancel");
	CHECK(button_label(win, "measure") == "Measure this PC");
	CHECK(read_file(store) == before_cancel);
	CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));
	CHECK(wait_until([&] { return outputs_now() == outputs_before && encoders_now() == encoders_before; }, 3000));
	CHECK(wait_until([&] { return thread_count() == threads_before; }, 3000));

	step("measuring stops by itself when OBS starts to stream meanwhile, and keeps nothing");
	{
		std::string before = read_file(store);
		CHECK(press(win, "measure"));
		CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of "); }, 3000));
		fake_set_streaming(true);
		bool stopped = wait_until(
			[&] { return contains(window_text(win), "Stopped because OBS started streaming or recording. Nothing was kept."); },
			5000);
		CHECK(stopped);
		fake_set_streaming(false);
		CHECK(read_file(store) == before);
		CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));
		CHECK(button_label(win, "measure") == "Measure this PC");
		CHECK(wait_until([&] { return outputs_now() == outputs_before && encoders_now() == encoders_before; }, 3000));
	}

	step("measuring stops by itself when a plugin starts working meanwhile, and keeps nothing");
	{
		// a second setting, so that the measurement has more than one step and the window is drawn between them
		Section two = parse_section(good_capture_json(), "capture").section;
		Workload extra = two.workloads[0];
		extra.preset = "superfast";
		extra.label = "Camera 2";
		two.workloads.push_back(extra);
		set_capture(section_to_json(two));
		CHECK(press(win, "check_again"));
		std::string before = read_file(store);
		CHECK(press(win, "measure"));
		CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of 2"); }, 3000));
		int64_t started = now_ms();
		g_vertical_active = true;
		bool stopped = wait_until(
			[&] { return contains(window_text(win), "Stopped because NTJ Vertical started working. Nothing was kept."); }, 8000);
		CHECK(stopped);
		printf("    stopped %lld ms after the plugin started\n", static_cast<long long>(now_ms() - started));
		CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));
		g_vertical_active = false;
		CHECK(read_file(store) == before);
		CHECK(button_label(win, "measure") == "Measure this PC");
		CHECK(wait_until([&] { return outputs_now() == outputs_before && encoders_now() == encoders_before; }, 3000));
		set_capture(good_capture_json());
		CHECK(press(win, "check_again"));
	}

	step("cameras that are received do not stop a measurement; it says so, and stops when one comes or goes");
	{
		Section cameras = parse_section(good_capture_json(), "capture").section;
		Workload extra = cameras.workloads[0];
		extra.preset = "superfast"; // two steps, so that the window is drawn between them
		extra.label = "Camera 2";
		cameras.workloads.push_back(extra);
		Workload rx;
		rx.kind = Kind::Receive;
		rx.label = "Camera that is kept ready";
		rx.width = 1280;
		rx.height = 720;
		rx.fps = 30;
		rx.active = true;
		cameras.workloads.push_back(rx);
		set_capture(section_to_json(cameras));
		CHECK(press(win, "check_again"));
		CHECK(press(win, "measure"));
		CHECKM(contains(window_text(win), "Measuring, about "), window_text(win));
		CHECK(wait_until([&] { return contains(window_text(win), "Done in "); }, 30000));
		CHECKM(contains(window_text(win), "NTJ Capture was receiving cameras meanwhile."), window_text(win));
		CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));

		std::string before = read_file(store);
		CHECK(press(win, "measure"));
		CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of 2"); }, 3000));
		cameras.workloads.back().count = 2;
		set_capture(section_to_json(cameras));
		CHECK(wait_until(
			[&] {
				return contains(window_text(win),
						"Stopped because a camera started or stopped being received. Nothing was kept.");
			},
			8000));
		CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 3000));
		CHECK(read_file(store) == before);
		CHECK(wait_until([&] { return outputs_now() == outputs_before && encoders_now() == encoders_before; }, 3000));
		set_capture(good_capture_json());
		CHECK(press(win, "check_again"));
	}

	step("pressing Measure twice does not start two");
	CHECK(press(win, "measure"));
	CHECK(wait_until([&] { return threads_named("ntj-doctor-meas") >= 1; }, 1000));
	CHECK(press(win, "measure")); // cancels
	CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 4000));

	step("the report has nothing private");
	std::string report_file = g_tmp + "/report.txt";
	obs_data_t *rs = obs_data_create();
	obs_data_set_string(rs, "report_file", report_file.c_str());
	obs_source_update(win, rs);
	obs_data_release(rs);
	CHECK(press(win, "save_report"));
	std::string report = read_file(report_file);
	CHECK(contains(report, "NTJ Doctor report"));
	CHECK(contains(report, "Impact of NTJ Vertical"));
	CHECK(contains(report, "Disk: "));
	for (const char *secret : {kBaitHost, kBaitKey, kBaitIp, "doctor-test-", g_tmp.c_str()})
		CHECKM(!contains(report, secret), std::string("the report shows ") + secret);
	CHECK(contains(window_text(win), "Report saved as report.txt."));
	CHECK(contains(window_text(win), "the names that you gave to cameras, phones and stream destinations"));
	CHECK(!contains(window_text(win), g_tmp));
	// a place that cannot be written
	rs = obs_data_create();
	obs_data_set_string(rs, "report_file", "/proc/does/not/exist/report.txt");
	obs_source_update(win, rs);
	obs_data_release(rs);
	CHECK(press(win, "save_report"));
	CHECK(contains(window_text(win), "The report could not be saved."));

	step("the log has nothing private either");
	{
		std::lock_guard<std::mutex> lk(g_log_mx);
		CHECK(!g_doctor_log.empty());
		for (const std::string &l : g_doctor_log) {
			for (const char *secret : {kBaitHost, kBaitKey, kBaitIp, "doctor-test-", "/proc/does"})
				CHECKM(!contains(l, secret), "the log shows " + std::string(secret) + ": " + l);
		}
	}

	step("the processor reading is fresh: one from long ago is not used for 'now'");
	{
		CpuUseSampler sampler;
		sampler.use_percent();
		std::this_thread::sleep_for(std::chrono::milliseconds(2300));
		int64_t b = now_ms();
		double use = sampler.use_percent();
		int64_t fresh = now_ms() - b;
		CHECKM(fresh >= 200, std::to_string(fresh) + " ms: no new pair of readings"); // two readings 250 ms apart
		CHECK(use >= 0 && use <= 100);
		// 200 of the 250 ms are over, so about 50 are left. A sampler that began again would take the full 250, and
		// the limit lies between the two with room for a late wake-up.
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		int64_t c = now_ms();
		sampler.use_percent(); // the last reading is young: only the rest of the 250 ms is waited
		CHECKM(now_ms() - c < 200, std::to_string(now_ms() - c) + " ms");
	}

	step("measure_one on its own: failures say why, and leave nothing behind");
	{
		std::atomic<bool> no{false}, yes{true};
		size_t o0 = outputs_now(), e0 = encoders_now(), t_0 = thread_count();
		MeasureConfig c;
		c.encoder = Encoder::X264;
		c.preset = "ultrafast";
		c.width = 320;
		c.height = 180;
		c.fps = 30;
		Measurement m = measure_one(c, 700, 0, no);
		CHECK(m.works);
		CHECK(m.core_ms_per_frame == -1 || (m.core_ms_per_frame >= 0 && m.core_ms_per_frame < 500));
		printf("    x264 ultrafast 320x180: %.2f ms of processor time per picture\n", m.core_ms_per_frame);
		m = measure_one(c, 700, 0, yes);
		CHECK(!m.works && m.reason == "cancelled");
		MeasureConfig n = c;
		// NVENC is never tried: OBS crashes when obs_nvenc_h264_soft gets a video that is not one of its mixes
		n.encoder = Encoder::Nvenc;
		m = measure_one(n, 700, 0, no);
		CHECK(!m.works && contains(m.reason, "cannot be tried from here"));
		n.encoder = Encoder::QuickSync;
		m = measure_one(n, 700, 0, no);
		CHECK(!m.works && m.reason == "this OBS does not have the encoder");
		MeasureConfig hostile = c;
		hostile.width = 16384;
		hostile.height = 16384;
		m = measure_one(hostile, 700, 0, no);
		CHECK(!m.works && contains(m.reason, "not one that can be tried"));
		n.encoder = Encoder::None;
		m = measure_one(n, 700, 0, no);
		CHECK(!m.works && !m.reason.empty());
		MeasureConfig tiny = c;
		tiny.width = 8;
		m = measure_one(tiny, 700, 0, no);
		CHECK(!m.works && contains(m.reason, "not one that can be tried"));
		MeasureConfig odd = c;
		odd.width = 321; // an odd size is made even
		odd.height = 181;
		m = measure_one(odd, 500, 0, no);
		CHECK(m.works);
		// cancelled from another thread in the middle
		std::atomic<bool> stop{false};
		std::thread canceller([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			stop = true;
		});
		int64_t s0 = now_ms();
		m = measure_one(c, 5000, 0, stop);
		int64_t d = now_ms() - s0;
		canceller.join();
		CHECK(!m.works && m.reason == "cancelled");
		CHECKM(d < 1500, std::to_string(d) + " ms");
		// the figure follows the work: 4 times the pixels cost more than a 16th of them
		double idle0 = idle_core_ns_per_s(800, no);
		MeasureConfig big = c;
		big.width = 1280;
		big.height = 720;
		Measurement mb = measure_one(big, 900, idle0, no);
		MeasureConfig small = c;
		small.width = 160;
		small.height = 90;
		Measurement ms = measure_one(small, 900, idle0, no);
		CHECK(mb.works && ms.works);
		CHECKM(mb.core_ms_per_frame >= ms.core_ms_per_frame, std::to_string(mb.core_ms_per_frame) + " vs " +
									     std::to_string(ms.core_ms_per_frame));
		printf("    720p: %.2f ms, 160x90: %.2f ms per picture\n", mb.core_ms_per_frame, ms.core_ms_per_frame);
		// Why a measurement at a small size must not be scaled up by the pixels: a picture has a cost of its own that
		// does not shrink with its size, so the milliseconds per megapixel are far higher at 320x180 than at 1280x720.
		// This prints the figures (veryfast, idle load taken off).
		for (int w : {160, 320, 640, 1280}) {
			MeasureConfig sweep = c;
			sweep.preset = "veryfast";
			sweep.width = w;
			sweep.height = w * 9 / 16;
			Measurement sm = measure_one(sweep, 1200, idle0, no);
			CHECK(sm.works);
			double mp = static_cast<double>(w) * (w * 9 / 16) / 1e6;
			printf("    veryfast %4dx%-4d: %6.2f ms per picture, %6.1f ms per megapixel (the table says 13)\n", w, w * 9 / 16,
			       sm.core_ms_per_frame, sm.core_ms_per_frame / mp);
		}
		CHECK(outputs_now() == o0 && encoders_now() == e0);
		CHECK(wait_until([&] { return thread_count() == t_0; }, 3000));
		double idle = idle_core_ns_per_s(300, no);
		CHECK(idle >= 0);
	}

	step("a Measurer on its own: progress, a second start is refused, destroying it in the middle");
	{
		Model m;
		EncoderInfo ei;
		ei.encoder = Encoder::X264;
		ei.obs_id = "obs_x264";
		ei.registered = true;
		m.encoders.push_back(ei);
		SectionEntry se;
		se.plugin = "vertical";
		se.ok = parse_section(vertical_json(), "vertical").ok;
		se.section = parse_section(vertical_json(), "vertical").section;
		m.sections.push_back(se);
		Timing fast;
		fast.baseline_ms = 200;
		fast.config_ms = 500;
		fast.trial_ms = 400;
		MeasurePlan plan = plan_measurement(m, fast);
		CHECK(plan.configs.size() == 1);
		MeasureConfig second = plan.configs[0];
		second.preset = "superfast";
		second.label = "second";
		plan.configs.push_back(second);

		std::atomic<int> changes{0}, results_calls{0};
		std::atomic<size_t> result_count{0};
		size_t t_0 = thread_count();
		{
			Measurer mr;
			std::string why;
			CHECK(mr.progress().state == Measurer::Progress::State::Idle);
			CHECK(mr.start(plan, [&] { changes++; }, [&](const std::vector<Measurement> &r) { result_count = r.size(); results_calls++; }, why));
			CHECK(mr.running());
			CHECK(!mr.start(plan, nullptr, nullptr, why) && contains(why, "already running"));
			CHECK(wait_until([&] { return !mr.running(); }, 10000));
			Measurer::Progress p = mr.progress();
			CHECK(p.state == Measurer::Progress::State::Finished);
			CHECK(p.results.size() == 2 && p.steps == 2);
			CHECK(results_calls == 1 && result_count == 2);
			CHECK(changes >= 3);
			// it can run again
			CHECK(mr.start(plan, nullptr, nullptr, why));
			mr.cancel();
			CHECK(wait_until([&] { return !mr.running(); }, 5000));
			CHECK(mr.progress().state == Measurer::Progress::State::Cancelled);
			CHECK(mr.progress().results.empty());
			CHECK(results_calls == 1); // not told about a cancelled run
			MeasurePlan empty;
			CHECK(!mr.start(empty, nullptr, nullptr, why) && contains(why, "nothing to measure"));
		}
		{
			// destroyed in the middle of a step
			int64_t s0 = now_ms();
			{
				Measurer mr;
				std::string why;
				CHECK(mr.start(plan, [&] { changes++; }, [&](const std::vector<Measurement> &) { results_calls++; }, why));
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
			}
			int64_t d = now_ms() - s0;
			CHECKM(d < 2500, std::to_string(d) + " ms");
			CHECK(results_calls == 1);
		}
		CHECK(wait_until([&] { return thread_count() == t_0; }, 3000));
		CHECK(outputs_now() == outputs_before && encoders_now() == encoders_before);
	}

	step("closing the window in the middle of a measurement");
	{
		CHECK(press(win, "check_again"));
		std::string stored = read_file(store);
		CHECK(press(win, "measure"));
		CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of "); }, 3000));
		std::this_thread::sleep_for(std::chrono::milliseconds(400));
		CHECK(threads_named("ntj-doctor-meas") >= 1);
		int64_t c0 = now_ms();
		drop_view();
		obs_source_release(win); // our own reference
		win = nullptr;
		fake_close_window(); // the window's: the source ends now, with the thread running
		obs_wait_for_destroy_queue();
		int64_t d = now_ms() - c0;
		CHECKM(d < 3000, std::to_string(d) + " ms to close");
		CHECK(wait_until([&] { return threads_named("ntj-doctor") == 0; }, 4000));
		CHECK(read_file(store) == stored); // nothing from the unfinished run
		CHECK(wait_until([&] { return outputs_now() == outputs_before && encoders_now() == encoders_before; }, 3000));
		CHECK(wait_until([&] { return thread_count() == threads_before; }, 3000));
	}

	step("the window opens again after that");
	menu_click("NTJ Doctor");
	win = fake_window_source();
	CHECK(win && contains(window_text(win), "## This PC"));

	step("closing OBS in the middle of a measurement");
	CHECK(press(win, "measure"));
	CHECK(wait_until([&] { return contains(window_text(win), "Step 1 of "); }, 3000));
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	CHECK(threads_named("ntj-doctor-meas") >= 1);
	std::string stored = read_file(store);
	int64_t c0 = now_ms();
	drop_view();
	obs_source_release(win);
	fake_close_window();
	obs_source_release(phone_src);
	if (newer)
		unload(); // the plugin's module does this itself from obs_module_unload
	obs_shutdown();
	int64_t d = now_ms() - c0;
	CHECKM(d < 8000, std::to_string(d) + " ms to shut down");
	CHECK(threads_named("ntj-doctor") == 0);
	CHECK(read_file(store) == stored);
	long leaks = bnum_allocs();
	CHECKM(leaks == 0, std::to_string(leaks) + " leaked allocations");
	XCloseDisplay(dpy);

	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
