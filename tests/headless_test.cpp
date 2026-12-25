// Loads the built plugin into a real libobs (no user interface) and drives it
// against the fake phone in tests/fake_phone.py.
//
// The Browser and Media sources of OBS are not in the Linux test image,
// so this program registers stand-ins with the same ids. They record the
// settings they are created with, and say they have a picture only a while
// after they are created. Everything else is the real libobs: the plugin
// source, its private children, the active-child handling, the video thread
// that ticks the source and the audio thread that mixes it. NDI is the plugin's
// own code on the stand-in NDI library of tests/fake_ndi.cpp.
//
// usage: headless_test <plugin.so> <plugin data dir> <fake phone port> <dir of the stand-in NDI library>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/decision.hpp"
#include "../src/http.hpp"
#include "fake_ndi.hpp"

// Xlib defines macros such as Bool and None, so it comes after our own headers.
#include <obs-nix-platform.h>
#include <obs.h>
#include <obs-frontend-api.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <X11/Xlib.h>

using mcam::now_ms;

extern "C" {
void fake_fire_event(int event); // tests/fake_frontend.cpp
void fake_set_preview(obs_source_t *scene);
size_t fake_event_callbacks(void);
}

static int g_pass = 0, g_fail = 0;
static void note(const char *fmt, ...)
{
	if (!*fmt)
		return;
	va_list args;
	va_start(args, fmt);
	std::vprintf(fmt, args);
	va_end(args);
}
#define CHECK(cond, ...)                                                          \
	do {                                                                      \
		if (cond) {                                                       \
			g_pass++;                                                 \
		} else {                                                          \
			g_fail++;                                                 \
			std::printf("FAIL line %d: %s  ", __LINE__, #cond);       \
			note("" __VA_ARGS__);                              \
			std::printf("\n");                                        \
		}                                                                 \
	} while (0)

static void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}

// ------------------------------------------------------------------ stand-ins

struct Event {
	int64_t t;
	bool created;
	std::string id;
	std::string json;
};
static std::mutex g_mx;
static std::vector<Event> g_events;

struct Stub {
	obs_source_t *src = nullptr;
	std::string id;
	int64_t born = 0;
	int ready_after_ms = 0;
	int width = 0, height = 0;
	std::atomic<bool> run{true};
	std::thread audio;
};

static const char *stub_name(void *) { return "stub"; }

static void *stub_create(obs_data_t *settings, obs_source_t *source)
{
	auto *s = new Stub;
	s->src = source;
	s->id = obs_source_get_id(source);
	s->born = now_ms();
	if (s->id == "browser_source") {
		s->width = (int)obs_data_get_int(settings, "width");
		s->height = (int)obs_data_get_int(settings, "height");
	} else {
		s->ready_after_ms = s->id == "ffmpeg_source" ? 1500 : 300;
	}
	{
		std::lock_guard<std::mutex> lk(g_mx);
		g_events.push_back({s->born, true, s->id, obs_data_get_json(settings)});
	}
	s->audio = std::thread([s] {
		std::vector<float> l(480, 0.25f), r(480, 0.25f);
		uint64_t ts = os_gettime_ns();
		while (s->run) {
			obs_source_audio a = {};
			a.data[0] = (const uint8_t *)l.data();
			a.data[1] = (const uint8_t *)r.data();
			a.frames = 480;
			a.speakers = SPEAKERS_STEREO;
			a.format = AUDIO_FORMAT_FLOAT_PLANAR;
			a.samples_per_sec = 48000;
			a.timestamp = ts;
			obs_source_output_audio(s->src, &a);
			ts += 10000000;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	});
	return s;
}

static void stub_destroy(void *data)
{
	auto *s = (Stub *)data;
	s->run = false;
	s->audio.join();
	{
		std::lock_guard<std::mutex> lk(g_mx);
		g_events.push_back({now_ms(), false, s->id, ""});
	}
	delete s;
}

static uint32_t stub_size(void *data, bool w)
{
	auto *s = (Stub *)data;
	if (s->id == "browser_source")
		return (uint32_t)(w ? s->width : s->height);
	if (now_ms() - s->born < s->ready_after_ms)
		return 0;
	return w ? 1280 : 720;
}
static uint32_t stub_w(void *d) { return stub_size(d, true); }
static uint32_t stub_h(void *d) { return stub_size(d, false); }

static void register_stub(const char *id)
{
	obs_source_info info = {};
	info.id = id;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = stub_name;
	info.create = stub_create;
	info.destroy = stub_destroy;
	info.get_width = stub_w;
	info.get_height = stub_h;
	info.video_render = [](void *, gs_effect_t *) {};
	obs_register_source(&info);
}

static int count_events(const char *id, bool created)
{
	std::lock_guard<std::mutex> lk(g_mx);
	int n = 0;
	for (auto &e : g_events) {
		if (e.id == id && e.created == created)
			n++;
	}
	return n;
}
static int alive(const char *id) { return count_events(id, true) - count_events(id, false); }
static int alive_all() { return alive("browser_source") + alive("ffmpeg_source") + fake_ndi_receiver_count(); }
static size_t mark()
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_events.size();
}
// first event after `from` of this kind, or nullptr
static bool find_event(size_t from, const char *id, bool created, Event &out)
{
	std::lock_guard<std::mutex> lk(g_mx);
	for (size_t i = from; i < g_events.size(); i++) {
		if (g_events[i].id == id && g_events[i].created == created) {
			out = g_events[i];
			return true;
		}
	}
	return false;
}
static int64_t event_index(size_t from, const char *id, bool created)
{
	std::lock_guard<std::mutex> lk(g_mx);
	for (size_t i = from; i < g_events.size(); i++) {
		if (g_events[i].id == id && g_events[i].created == created)
			return (int64_t)i;
	}
	return -1;
}

static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	int64_t end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		if (f())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return f();
}

// ------------------------------------------------------------------ an NDI camera

// Sends picture and sound to whoever receives this NDI source, 30 times a second.
struct NdiCamera {
	explicit NdiCamera(const char *name)
		: thread([this, name] {
			  while (run) {
				  FakeNdiVideoSpec v;
				  v.xres = 1280;
				  v.yres = 720;
				  fake_ndi_push_video_to_source(name, &v);
				  FakeNdiAudioSpec a;
				  a.no_samples = 1600;
				  a.level = 0.25f;
				  fake_ndi_push_audio_to_source(name, &a);
				  std::this_thread::sleep_for(std::chrono::milliseconds(33));
			  }
		  })
	{
	}
	~NdiCamera()
	{
		run = false;
		thread.join();
	}
	std::atomic<bool> run{true};
	std::thread thread;
};

// -------------------------------------------------------------------- audio

static std::atomic<float> g_peak{0};
static void raw_audio(void *, size_t, struct audio_data *d)
{
	if (!d->data[0])
		return;
	const float *p = (const float *)d->data[0];
	float peak = g_peak;
	for (uint32_t i = 0; i < d->frames; i++)
		peak = std::fmax(peak, std::fabs(p[i]));
	g_peak = peak;
}

// -------------------------------------------------------------- fake phone

static int g_phone_port = 0;

// The fake phone plays several; `number` counts from 0, and each has the next port.
static std::string phone_post(const char *path, const std::string &body, int number = 0)
{
	static std::atomic<bool> never{false};
	mcam::HttpResult r = mcam::http_post("127.0.0.1", g_phone_port + number, "127.0.0.1", path, "application/json", body,
					     mcam::HttpLimits(), never);
	return r.ok ? r.body : std::string();
}
static void phone(const std::string &json, int number = 0)
{
	// The fake phone is a process of its own: right after its start, or on a busy machine, it may not answer in time.
	// A setting that got lost would make later checks fail for no reason. Setting the same thing twice is harmless.
	bool answered = wait_until([&] { return !phone_post("/__set", json, number).empty(); }, 15000);
	CHECK(answered, "the fake phone does not answer");
}

static obs_data_t *phone_log(int number = 0)
{
	// http_post only posts, so the fake phone serves its log on POST too
	std::string body = phone_post("/__log", "{}", number);
	return obs_data_create_from_json(body.c_str());
}

// -------------------------------------------------------------------- misc

static std::string status_of(obs_source_t *s)
{
	obs_properties_t *p = obs_source_properties(s);
	obs_property_t *prop = obs_properties_get(p, "status");
	std::string r = prop ? obs_property_description(prop) : "";
	obs_properties_destroy(p);
	return r;
}

// Presses a button in the properties and returns the status shown afterwards.
static std::string click(obs_source_t *s, const char *button)
{
	obs_properties_t *p = obs_source_properties(s);
	obs_property_button_clicked(obs_properties_get(p, button), s);
	std::string r = obs_property_description(obs_properties_get(p, "status"));
	obs_properties_destroy(p);
	return r;
}

static void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	if (level <= LOG_WARNING || std::string(buf).find("ntj-obs-mcam") != std::string::npos)
		std::printf("    [obs] %s\n", buf);
}

static std::string setting(const std::string &json, const char *key)
{
	obs_data_t *d = obs_data_create_from_json(json.c_str());
	std::string v = obs_data_get_string(d, key);
	obs_data_release(d);
	return v;
}
static int64_t setting_int(const std::string &json, const char *key)
{
	obs_data_t *d = obs_data_create_from_json(json.c_str());
	int64_t v = obs_data_get_int(d, key);
	obs_data_release(d);
	return v;
}
static bool setting_bool(const std::string &json, const char *key)
{
	obs_data_t *d = obs_data_create_from_json(json.c_str());
	bool v = obs_data_get_bool(d, key);
	obs_data_release(d);
	return v;
}

// ------------------------------------------------------------- the list of phones

static size_t logged(const char *what, int number = 0)
{
	obs_data_t *log = phone_log(number);
	obs_data_array_t *arr = obs_data_get_array(log, what);
	const size_t n = obs_data_array_count(arr);
	obs_data_array_release(arr);
	obs_data_release(log);
	return n;
}

// The entries of the list "Phone": value and label.
static std::vector<std::pair<std::string, std::string>> phone_list(obs_source_t *s, bool *address_visible = nullptr)
{
	obs_properties_t *p = obs_source_properties(s);
	obs_property_t *list = obs_properties_get(p, "phone_id");
	std::vector<std::pair<std::string, std::string>> out;
	for (size_t i = 0; i < obs_property_list_item_count(list); i++)
		out.emplace_back(obs_property_list_item_string(list, i), obs_property_list_item_name(list, i));
	if (address_visible)
		*address_visible = obs_property_visible(obs_properties_get(p, "host"));
	obs_properties_destroy(p);
	return out;
}
static std::string label_of(obs_source_t *s, const std::string &id)
{
	for (auto &e : phone_list(s)) {
		if (e.first == id)
			return e.second;
	}
	return "";
}

static void choose(obs_source_t *s, const std::string &id)
{
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "phone_id", id.c_str());
	obs_source_update(s, settings);
	obs_data_release(settings);
}

static std::string saved(obs_source_t *s)
{
	obs_source_save(s);
	obs_data_t *settings = obs_source_get_settings(s);
	std::string json = obs_data_get_json(settings);
	obs_data_release(settings);
	return json;
}

static obs_source_t *source_from(const std::string &json, const char *name)
{
	obs_data_t *settings = obs_data_create_from_json(json.c_str());
	obs_source_t *s = obs_source_create("ntj_mcam_source", name, settings, nullptr);
	obs_data_release(settings);
	return s;
}

static std::string last_url(size_t from)
{
	std::string url;
	std::lock_guard<std::mutex> lk(g_mx);
	for (size_t i = from; i < g_events.size(); i++) {
		if (g_events[i].created && g_events[i].id == "browser_source")
			url = setting(g_events[i].json, "url");
	}
	return url;
}

// A browser source that was made for this fake phone after `from`.
static bool shown_since(size_t from, int number)
{
	const std::string url = "http://127.0.0.1:" + std::to_string(g_phone_port + number) + "/";
	std::lock_guard<std::mutex> lk(g_mx);
	return std::any_of(g_events.begin() + (long)from, g_events.end(), [&](const Event &e) { return e.created && setting(e.json, "url") == url; });
}

static const char *kId0 = "000000000000000000000000fa4e0000";
static const char *kId1 = "000000000000000000000000fa4e0001";
static const char *kId2 = "000000000000000000000000fa4e0002";

static std::string address(int number)
{
	return "127.0.0.1:" + std::to_string(g_phone_port + number);
}
static std::string known(const char *id, const std::string &at, const char *name)
{
	return std::string("{\"phone_id\":\"") + id + "\",\"phone_known_id\":\"" + id + "\",\"phone_known_address\":\"" + at +
	       "\",\"phone_known_name\":\"" + name + "\"}";
}

// Before anything has opened a settings window or lost a phone.
static void test_no_search_without_need()
{
	step("a scene with a typed address, and one with a chosen phone that is where it was: no search");
	const size_t m = mark();
	obs_source_t *typed = source_from("{\"host\":\"" + address(1) + "\",\"srt_port\":9999}", "Typed");
	obs_source_t *chosen = source_from(known(kId2, address(2), "Old name"), "Chosen");
	CHECK(wait_until([] { return alive("browser_source") == 2; }, 4000));
	CHECK(shown_since(m, 1) && shown_since(m, 2));
	const std::string json = saved(typed);
	CHECK(json == "{\"host\":\"" + address(1) + "\",\"srt_port\":9999}", "an old scene was changed: %s", json.c_str());
	CHECK(wait_until([&] { return setting(saved(chosen), "phone_known_name") == "Fake Phone 3"; }, 2000));
	CHECK(setting(saved(chosen), "phone_known_address") == address(2) && setting(saved(chosen), "phone_id") == kId2);
	std::this_thread::sleep_for(std::chrono::milliseconds(1500));
	phone("{\"mode\":\"close\"}", 1); // a typed phone that is gone is not looked for either
	std::this_thread::sleep_for(std::chrono::milliseconds(4000));
	CHECK(logged("mdns") == 0, "%zu questions were sent", logged("mdns"));
	phone("{\"mode\":\"normal\"}", 1);
	{
		obs_data_t *log = phone_log(2);
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		obs_data_t *item = obs_data_array_item(arr, 0);
		CHECK(std::string(obs_data_get_string(item, "phone")) == kId2);
		obs_data_release(item);
		obs_data_array_release(arr);
		obs_data_release(log);
	}
	CHECK(logged("other", 1) == 0 && logged("other", 2) == 0);
	obs_source_release(typed);
	obs_source_release(chosen);
	CHECK(wait_until([] { return alive_all() == 0; }, 3000));
}

static std::atomic<int> g_redraws{0};

static void test_phone_list()
{
	for (int i = 0; i < 3; i++)
		phone("{\"mode\":\"normal\",\"live\":true,\"protocol\":\"webrtc\"}", i);

	step("no mDNS at all: the list has only the entry for a typed address, and that works");
	obs_source_t *s = source_from("{\"srt_port\":9999}", "List");
	bool visible = false;
	auto list = phone_list(s, &visible);
	CHECK(list.size() == 1 && list[0].first.empty() && list[0].second == "Type the address by hand");
	CHECK(visible, "the address cannot be typed");
	CHECK(wait_until([&] { return status_of(s) == "Choose the phone in the list, or type its address (the Bildfunk app shows it at the top left)"; }, 2000),
	      "status '%s'", status_of(s).c_str());
	CHECK(wait_until([] { return logged("mdns") >= 2; }, 5000), "nobody asked for phones");
	CHECK(phone_list(s).size() == 1);
	size_t m = mark();
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "host", address(0).c_str());
	obs_source_update(s, settings);
	obs_data_release(settings);
	CHECK(wait_until([&] { return shown_since(m, 0); }, 4000));

	step("phones come: the open window is told, and two with one name differ by their address");
	signal_handler_connect(obs_source_get_signal_handler(s), "update_properties", [](void *, calldata_t *) { g_redraws++; }, nullptr);
	phone("{\"mdns\":true,\"name\":\"Cam\"}", 1);
	phone("{\"mdns\":true,\"name\":\"Cam\"}", 2);
	{
		obs_properties_t *p = obs_source_properties(s);
		obs_property_button_clicked(obs_properties_get(p, "search"), s);
		obs_properties_destroy(p);
	}
	CHECK(wait_until([] { return g_redraws >= 1; }, 3000), "the window was not told");
	list = phone_list(s);
	CHECK(list.size() == 3 && list[1].first == kId1 && list[1].second == "Cam (" + address(1) + ")" && list[2].first == kId2 &&
	      list[2].second == "Cam (" + address(2) + ")", "%zu entries", list.size());

	step("choose a found phone");
	m = mark();
	choose(s, kId2);
	CHECK(wait_until([&] { return last_url(m) == "http://" + address(2) + "/"; }, 4000), "url %s", last_url(m).c_str());
	CHECK(wait_until([&] { return status_of(s) == "Cam: WebRTC, 1280 x 720"; }, 3000), "status '%s'", status_of(s).c_str());
	phone_list(s, &visible);
	CHECK(!visible, "the address is still asked for");
	CHECK(setting(saved(s), "phone_known_address") == address(2) && setting(saved(s), "host") == address(0));
	{ // the window follows the choice before OBS has applied it
		obs_properties_t *p = obs_source_properties(s);
		obs_data_t *typed = obs_data_create();
		obs_data_set_string(typed, "phone_id", "");
		CHECK(obs_property_modified(obs_properties_get(p, "phone_id"), typed));
		CHECK(obs_property_visible(obs_properties_get(p, "host")));
		CHECK(!obs_property_modified(obs_properties_get(p, "phone_id"), typed));
		obs_data_release(typed);
		obs_properties_destroy(p);
	}

	step("the phone moves to another port, and another phone gets its old address: never shown, and not on air");
	obs_set_output_source(0, s);
	CHECK(wait_until([&] {
		obs_data_t *log = phone_log(2);
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		obs_data_t *item = obs_data_array_item(arr, obs_data_array_count(arr) - 1);
		const bool on_air = std::string(obs_data_get_string(item, "tally")) == "program";
		obs_data_release(item);
		obs_data_array_release(arr);
		obs_data_release(log);
		return on_air;
	}, 3000));
	phone("{\"mdns\":\"goodbye\",\"mode\":\"close\"}", 1);
	// A second source means the phone that comes to the old address. It is not on air, and must not be told so.
	obs_source_t *other = source_from("{\"host\":\"" + address(2) + "\",\"srt_port\":9999}", "Other");
	CHECK(wait_until([] { return alive("browser_source") == 2; }, 4000));
	m = mark();
	const size_t receivers = logged("receiver", 2);
	phone(std::string("{\"mdns\":false,\"name\":\"Stranger\",\"id\":\"") + kId1 + "\"}", 2);
	CHECK(wait_until([&] { return status_of(s) == "Another phone has this address now, looking for Cam"; }, 3000), "status '%s'", status_of(s).c_str());
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 2000), "the picture of the other phone is still there");
	std::this_thread::sleep_for(std::chrono::milliseconds(2500));
	CHECK(!shown_since(m, 2), "the other phone was shown");
	CHECK(logged("other", 2) >= 2, "it was not told which phone is meant");
	{
		obs_data_t *log = phone_log(2);
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		const size_t n = obs_data_array_count(arr);
		bool off = n > receivers + 2;
		for (size_t i = receivers + 2; i < n; i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			off = off && std::string(obs_data_get_string(item, "tally")) == "off";
			obs_data_release(item);
		}
		CHECK(off, "the other phone was told that it is on air");
		obs_data_array_release(arr);
		obs_data_release(log);
	}
	phone(std::string("{\"mode\":\"normal\",\"mdns\":true,\"name\":\"Cam\",\"id\":\"") + kId2 + "\"}", 1); // here it is again
	CHECK(wait_until([&] { return shown_since(m, 1); }, 14000), "not found at its new address");
	CHECK(wait_until([&] { return status_of(s) == "Cam: WebRTC, 1280 x 720"; }, 3000), "status '%s'", status_of(s).c_str());
	CHECK(setting(saved(s), "phone_known_address") == address(1), "%s", saved(s).c_str());
	CHECK(!shown_since(m, 2));
	obs_source_release(other);

	step("the tally of two sources that mean one phone, one chosen and one typed, is still one");
	{
		obs_source_t *twin = source_from("{\"host\":\"" + address(1) + "\",\"srt_port\":9999}", "Twin");
		CHECK(wait_until([] { return alive("browser_source") == 2; }, 4000));
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		const size_t before = logged("receiver", 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(2500));
		obs_data_t *log = phone_log(1);
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		bool program = obs_data_array_count(arr) >= before + 4;
		for (size_t i = before; i < obs_data_array_count(arr); i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			program = program && std::string(obs_data_get_string(item, "tally")) == "program";
			obs_data_release(item);
		}
		CHECK(program, "the two sources contradict each other");
		obs_data_array_release(arr);
		obs_data_release(log);
		obs_source_release(twin);
	}

	step("the list names the codec of a phone whose picture comes");
	CHECK(label_of(s, kId2) == "Cam (" + address(1) + ")", "'%s'", label_of(s, kId2).c_str());
	phone("{\"codec\":\"h265\"}", 1);
	CHECK(wait_until([&] { return label_of(s, kId2) == "Cam (" + address(1) + "), H.265"; }, 3000), "'%s'", label_of(s, kId2).c_str());
	phone("{\"codec\":null}", 1);
	CHECK(wait_until([&] { return label_of(s, kId2) == "Cam (" + address(1) + ")"; }, 3000), "'%s'", label_of(s, kId2).c_str());

	step("a phone that says goodbye and vanishes stays in the list, marked");
	const int redraws = g_redraws;
	phone("{\"mdns\":\"goodbye\",\"mode\":\"close\"}", 1);
	CHECK(wait_until([&] { return g_redraws > redraws; }, 5000), "the window was not told");
	CHECK(wait_until([&] { return label_of(s, kId2) == "Cam (" + address(1) + ") (not found now)"; }, 8000), "'%s'", label_of(s, kId2).c_str());
	CHECK(wait_until([&] { return status_of(s) == "Phone not reachable, looking for Cam"; }, 3000), "status '%s'", status_of(s).c_str());
	CHECK(wait_until([] { return alive("browser_source") == 0; }, 3000));

	step("a start with that phone at an address that it no longer has");
	const std::string scene = saved(s);
	obs_set_output_source(0, nullptr);
	obs_source_release(s);
	m = mark();
	phone(std::string("{\"mdns\":true,\"name\":\"Cam\",\"id\":\"") + kId2 + "\"}", 2);
	s = source_from(scene, "List");
	CHECK(wait_until([&] { return shown_since(m, 2); }, 14000), "not found after a start");
	CHECK(setting(saved(s), "phone_known_address") == address(2));

	step("two wrong addresses are announced for the phone, always later than the right one");
	phone("{\"decoys\":[\"127.0.0.2\",\"127.0.0.3\"]}", 2);
	{
		const size_t asked = logged("mdns");
		obs_properties_t *p = obs_source_properties(s);
		obs_property_button_clicked(obs_properties_get(p, "search"), s);
		obs_properties_destroy(p);
		CHECK(wait_until([&] { return logged("mdns") > asked; }, 3000));
		std::this_thread::sleep_for(std::chrono::milliseconds(800)); // they are heard before the source looks for the phone
	}
	obs_source_release(s);
	m = mark();
	s = source_from(known(kId2, address(1), "Cam"), "List"); // nothing answers at its last address
	CHECK(wait_until([&] { return status_of(s) == "Phone not reachable, looking for Cam"; }, 4000), "status '%s'", status_of(s).c_str());
	std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // at a wrong address now
	CHECK(setting(saved(s), "phone_known_address") == address(1), "an address was saved where nobody has answered: %s", saved(s).c_str());
	CHECK(wait_until([&] { return shown_since(m, 2); }, 20000), "the right address was not tried");
	CHECK(setting(saved(s), "phone_known_address") == address(2));

	step("the phone goes and comes back where it was, and only the wrong addresses are announced");
	phone("{\"mdns\":\"goodbye\",\"mode\":\"close\"}", 2);
	CHECK(wait_until([] { return alive("browser_source") == 0; }, 8000));
	std::this_thread::sleep_for(std::chrono::milliseconds(2000));
	m = mark();
	phone("{\"mode\":\"normal\"}", 2);
	CHECK(wait_until([&] { return shown_since(m, 2); }, 20000), "its last address was not tried again");
	phone("{\"decoys\":[],\"mdns\":true}", 2);

	step("back to a typed address, which was kept");
	{
		obs_data_t *typed = obs_data_create();
		obs_data_set_string(typed, "host", address(0).c_str());
		obs_source_update(s, typed);
		obs_data_release(typed);
	}
	m = mark();
	choose(s, "");
	CHECK(wait_until([&] { return shown_since(m, 0); }, 4000));
	phone_list(s, &visible);
	CHECK(visible);

	step("the window is left alone while an address is typed; \"Search again\" shows what came meanwhile");
	{
		signal_handler_connect(obs_source_get_signal_handler(s), "update_properties", [](void *, calldata_t *) { g_redraws++; }, nullptr);
		obs_properties_t *p = obs_source_properties(s);
		obs_property_t *list = obs_properties_get(p, "phone_id");
		CHECK(wait_until([&] { return label_of(s, kId2) == "Cam (" + address(2) + ")"; }, 14000));
		std::this_thread::sleep_for(std::chrono::milliseconds(3500)); // the last redraw for that is over
		obs_data_t *typed = obs_data_create();
		obs_data_set_string(typed, "host", "127.0.");
		obs_source_update(s, typed);
		obs_data_release(typed);
		std::this_thread::sleep_for(std::chrono::milliseconds(300)); // not status_of(): that opens a new window
		const int before = g_redraws;
		phone("{\"mdns\":true,\"name\":\"Late\"}");
		const size_t asked = logged("mdns");
		CHECK(wait_until([&] { return logged("mdns") > asked; }, 14000));
		std::this_thread::sleep_for(std::chrono::milliseconds(3500));
		CHECK(g_redraws == before, "drawn anew while an address was typed");
		CHECK(obs_property_button_clicked(obs_properties_get(p, "search"), s));
		bool late = false;
		for (size_t i = 0; i < obs_property_list_item_count(list); i++)
			late = late || std::string(obs_property_list_item_string(list, i)) == kId0;
		CHECK(late, "what came meanwhile is not shown");
		phone("{\"name\":\"Later\"}");
		CHECK(wait_until([&] { return g_redraws > before; }, 14000), "the window was not told");
		obs_properties_destroy(p);
		phone("{\"mdns\":\"goodbye\"}");
	}
	obs_source_release(s);

	step("an answer without an id is not the chosen phone");
	m = mark();
	phone("{\"id\":null}");
	s = source_from(known(kId0, address(0), "Cam <0>"), "List");
	CHECK(wait_until([&] { return status_of(s) == "Another phone has this address now, looking for Cam (0)"; }, 3000), "status '%s'", status_of(s).c_str());
	CHECK(!shown_since(m, 0));
	obs_source_release(s);
	CHECK(wait_until([] { return alive_all() == 0; }, 3000));
}

int main(int argc, char **argv)
{
	if (argc != 5) {
		std::printf("usage: headless_test <plugin.so> <plugin data dir> <fake phone port> <dir of the stand-in NDI library>\n");
		return 2;
	}
	const char *plugin_path = argv[1];
	const char *plugin_data = argv[2];
	g_phone_port = std::atoi(argv[3]);
	const std::string phone_addr = "127.0.0.1:" + std::to_string(g_phone_port);

	setenv("NDI_RUNTIME_DIR_V6", "/nonexistent", 1); // NDI is not installed at first
	setenv("NTJ_MCAM_DISCOVERY", phone_addr.c_str(), 1); // ask the fake phone, not the network
	base_set_log_handler(log_handler, nullptr);
	step("start libobs with video and audio");
	CHECK(obs_startup("en-US", nullptr, nullptr));

	Display *dpy = XOpenDisplay(nullptr);
	CHECK(dpy != nullptr, "no X display");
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
	int vr = obs_reset_video(&ovi);
	CHECK(vr == OBS_VIDEO_SUCCESS, "obs_reset_video returned %d", vr);
	if (vr != OBS_VIDEO_SUCCESS) {
		std::printf("cannot start the video thread; the switching test cannot run\n");
		return 1;
	}
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	CHECK(obs_reset_audio(&oai));
	obs_add_raw_audio_callback(0, nullptr, raw_audio, nullptr);

	register_stub("browser_source");
	register_stub("ffmpeg_source");

	step("load the plugin");
	obs_module_t *module = nullptr;
	int mr = obs_open_module(&module, plugin_path, plugin_data);
	CHECK(mr == MODULE_SUCCESS, "obs_open_module returned %d", mr);
	if (mr != MODULE_SUCCESS)
		return 1;
	CHECK(obs_init_module(module));
	CHECK(obs_get_source_output_flags("ndi_source") == 0);
	obs_post_load_modules();
	CHECK(obs_get_source_output_flags("ndi_source") != 0, "scenes made with DistroAV are not taken over");
	CHECK(std::string(obs_source_get_display_name("ntj_mcam_source") ? obs_source_get_display_name("ntj_mcam_source") : "") ==
	      "Bildfunk Phone");

	test_no_search_without_need();
	const size_t m0 = mark();
	phone("{\"mode\":\"normal\",\"live\":true,\"protocol\":\"webrtc\",\"width\":1280,\"height\":720}");

	step("create the source");
	const int64_t polling_since = now_ms();
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "host", phone_addr.c_str());
	obs_data_set_int(settings, "srt_port", 9999);
	obs_source_t *src = obs_source_create("ntj_mcam_source", "mcam", settings, nullptr);
	obs_data_release(settings);
	CHECK(src != nullptr);
	obs_set_output_source(0, src);

	step("WebRTC: a Browser Source with the phone's address");
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));
	{
		Event e;
		CHECK(find_event(m0, "browser_source", true, e));
		CHECK(setting(e.json, "url") == "http://" + phone_addr + "/", "url was %s", setting(e.json, "url").c_str());
		CHECK(setting_int(e.json, "width") == 1280 && setting_int(e.json, "height") == 720);
		CHECK(!setting_bool(e.json, "shutdown") && !setting_bool(e.json, "restart_when_active"));
		CHECK(setting_bool(e.json, "reroute_audio"));
	}
	CHECK(alive("ffmpeg_source") == 0 && fake_ndi_receiver_count() == 0);
	CHECK(fake_ndi_initialized() == 0, "the NDI library was loaded although nobody uses NDI");
	CHECK(wait_until([&] { return status_of(src) == "Fake Phone: WebRTC, 1280 x 720"; }, 2000), "status '%s'", status_of(src).c_str());

	step("the codec of the phone is a coloured label, and only while the phone names one that is known");
	{
		static std::atomic<int> redraws{0};
		signal_handler_connect(obs_source_get_signal_handler(src), "update_properties", [](void *, calldata_t *) { redraws++; }, nullptr);
		const std::string plain = "Fake Phone: WebRTC, 1280 x 720";
		auto labelled = [&](const char *color, const char *name) {
			return plain + "&nbsp; <span style=\"background-color:" + color + ";color:#ffffff;font-weight:bold\">&nbsp;" + name + "&nbsp;</span>";
		};
		const std::string green = labelled("#1b6e2e", "H.265"), blue = labelled("#1a5a9e", "H.264"), grey = labelled("#4a5058", "VP8");
		const int browsers = alive("browser_source");
		phone("{\"codec\":\"h265\"}");
		CHECK(wait_until([&] { return status_of(src) == green; }, 3000), "status '%s'", status_of(src).c_str());
		CHECK(redraws >= 1, "the open window was not told about the codec");
		phone("{\"codec\":\"h264\"}");
		CHECK(wait_until([&] { return status_of(src) == blue; }, 3000), "status '%s'", status_of(src).c_str());
		phone("{\"codec\":\"vp8\"}");
		CHECK(wait_until([&] { return status_of(src) == grey; }, 3000), "status '%s'", status_of(src).c_str());
		for (const char *odd : {"\"H.265\"", "\"<b>h265</b>\"", "\"\"", "265", "true", "null", "{\"h265\":1}", "[\"h265\"]"}) {
			phone("{\"codec\":\"h264\"}");
			CHECK(wait_until([&] { return status_of(src) == blue; }, 3000), "status '%s'", status_of(src).c_str());
			phone((std::string("{\"codec\":") + odd + "}").c_str());
			CHECK(wait_until([&] { return status_of(src) == plain; }, 3000), "codec %s: status '%s'", odd, status_of(src).c_str());
		}
		CHECK(alive("browser_source") == browsers, "a codec must not touch the picture");
	}

	step("the source takes the name of the phone, unless OBS already has it");
	CHECK(click(src, "use_name") == "Fake Phone: WebRTC, 1280 x 720");
	CHECK(std::string(obs_source_get_name(src)) == "Fake Phone", "name '%s'", obs_source_get_name(src));
	CHECK(click(src, "use_name") == "Fake Phone: WebRTC, 1280 x 720");
	{
		obs_source_t *second = obs_source_create("ntj_mcam_source", "Second", nullptr, nullptr);
		obs_source_set_name(src, "First");
		obs_source_set_name(second, "Fake Phone");
		CHECK(click(src, "use_name").find("already has") != std::string::npos);
		CHECK(std::string(obs_source_get_name(src)) == "First", "name '%s'", obs_source_get_name(src));
		obs_source_release(second);
	}

	step("audio of the child comes out of the plugin source");
	CHECK(wait_until([] { return g_peak > 0.2f; }, 4000), "peak %f", (double)g_peak.load());

	step("the phone sees one request a second with the SRT port");
	std::this_thread::sleep_for(std::chrono::milliseconds(4000));
	{
		obs_data_t *log = phone_log();
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		size_t n = obs_data_array_count(arr);
		// Not more than one a second for as long as the source exists, however long the steps before this one took,
		// and one more when the source went on air.
		const int64_t ms = now_ms() - polling_since;
		CHECK(n >= 4 && (int64_t)n <= ms / 1000 + 2, "%zu requests in %lld ms", n, (long long)ms);
		bool all_ok = n > 0;
		std::vector<double> gaps;
		double last = 0;
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			if (obs_data_get_int(item, "srtPort") != 9999 ||
			    std::string(obs_data_get_string(item, "contentType")) != "application/json" ||
			    std::string(obs_data_get_string(item, "host")) != phone_addr)
				all_ok = false;
			const double t = obs_data_get_double(item, "t");
			if (i > 0)
				gaps.push_back(t - last);
			last = t;
			obs_data_release(item);
		}
		CHECK(all_ok, "a request had a wrong srtPort, Content-Type or Host");
		// The gap in the middle of the sorted ones: one late wake-up of either process does not move it, an average it does.
		std::sort(gaps.begin(), gaps.end());
		const double middle = gaps.empty() ? 0 : gaps[gaps.size() / 2];
		CHECK(middle > 0.95 && middle < 1.1, "usual gap %.3f s", middle);
		obs_data_array_release(arr);
		obs_data_array_t *ref = obs_data_get_array(log, "refused");
		CHECK(obs_data_array_count(ref) == 0, "the phone refused %zu requests", obs_data_array_count(ref));
		obs_data_array_release(ref);
		obs_data_release(log);
	}

	step("tally: the phone is told at once whether it is on air or in the preview");
	{
		auto told = [] {
			obs_data_t *log = phone_log();
			obs_data_array_t *arr = obs_data_get_array(log, "receiver");
			const size_t n = obs_data_array_count(arr);
			obs_data_t *item = n ? obs_data_array_item(arr, n - 1) : nullptr;
			std::string v = item ? obs_data_get_string(item, "tally") : "";
			obs_data_release(item);
			obs_data_array_release(arr);
			obs_data_release(log);
			return v;
		};
		auto becomes = [&](const char *want) { return wait_until([&] { return told() == want; }, 3000); };
		CHECK(becomes("program"), "told '%s'", told().c_str());

		obs_scene_t *scene = obs_scene_create_private("Next");
		obs_source_t *scene_src = obs_scene_get_source(scene);
		obs_sceneitem_t *item = obs_scene_add(scene, src);
		fake_set_preview(scene_src);
		fake_fire_event(OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED);
		obs_source_inc_showing(scene_src); // what the preview does
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		CHECK(told() == "program", "in the program and in the preview: told '%s'", told().c_str());
		obs_set_output_source(0, nullptr);
		CHECK(becomes("preview"), "told '%s'", told().c_str());

		// A recording or the multiview also shows the source; that is not PREVIEW.
		obs_source_inc_showing(src);
		obs_sceneitem_set_visible(item, false);
		CHECK(becomes("off"), "hidden in the preview: told '%s'", told().c_str());
		obs_sceneitem_set_visible(item, true);
		CHECK(becomes("preview"), "told '%s'", told().c_str());

		// Inside another scene, which is in a group.
		obs_scene_t *outer = obs_scene_create_private("Outer");
		obs_sceneitem_t *nested = obs_scene_add(outer, scene_src);
		obs_sceneitem_t *group = obs_scene_insert_group(outer, "Group", &nested, 1);
		CHECK(group != nullptr);
		fake_set_preview(obs_scene_get_source(outer));
		fake_fire_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
		obs_sceneitem_set_visible(group, false);
		CHECK(becomes("off"), "in a hidden group: told '%s'", told().c_str());
		obs_sceneitem_set_visible(group, true);
		CHECK(becomes("preview"), "in a group: told '%s'", told().c_str());
		fake_set_preview(nullptr);
		fake_fire_event(OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED);
		CHECK(becomes("off"), "without Studio Mode: told '%s'", told().c_str());
		obs_source_dec_showing(src);
		obs_scene_release(outer);

		// The same phone in a second source, there typed as a name.
		obs_data_t *same = obs_data_create();
		obs_data_set_string(same, "host", ("localhost:" + std::to_string(g_phone_port)).c_str());
		obs_data_set_int(same, "srt_port", 9999);
		obs_source_t *twin = obs_source_create("ntj_mcam_source", "Twin", same, nullptr);
		obs_data_release(same);
		obs_set_output_source(0, twin);
		CHECK(becomes("program"), "told '%s'", told().c_str());
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		bool steady = true;
		for (int i = 0; i < 25; i++) {
			steady = steady && told() == "program";
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		CHECK(steady, "two sources with the same phone contradict each other");
		obs_set_output_source(0, src);
		obs_source_release(twin);
		CHECK(wait_until([] { return alive("browser_source") == 1; }, 3000));

		obs_source_dec_showing(scene_src);
		obs_scene_release(scene);
		CHECK(becomes("program"), "told '%s'", told().c_str());
		CHECK(wait_until([&] { return status_of(src) == "Fake Phone: WebRTC, 1280 x 720"; }, 2000), "status '%s'", status_of(src).c_str());
	}

	step("switch to SRT: the Browser Source stays until the new picture is there");
	size_t m = mark();
	phone("{\"protocol\":\"srt\",\"srt\":{\"latencyMs\":200,\"toYou\":true}}");
	CHECK(wait_until([&] { return alive("ffmpeg_source") == 1; }, 3500));
	Event created, gone;
	CHECK(find_event(m, "ffmpeg_source", true, created));
	CHECK(setting(created.json, "input") == "srt://0.0.0.0:9999?mode=listener&latency=200000", "input %s",
	      setting(created.json, "input").c_str());
	CHECK(setting(created.json, "input_format") == "mpegts");
	CHECK(!setting_bool(created.json, "restart_on_activate") && !setting_bool(created.json, "close_when_inactive"));
	CHECK(!setting_bool(created.json, "is_local_file") && setting_int(created.json, "buffering_mb") == 1);
	CHECK(alive("browser_source") == 1, "old child went too early");
	std::this_thread::sleep_for(std::chrono::milliseconds(800));
	CHECK(alive("browser_source") == 1, "old child went before the new one had a picture");
	CHECK(wait_until([] { return alive("browser_source") == 0; }, 3000));
	CHECK(find_event(m, "browser_source", false, gone));
	CHECK(gone.t - created.t >= 1400 && gone.t - created.t <= 2400, "overlap %lld ms", (long long)(gone.t - created.t));
	CHECK(wait_until([&] { return status_of(src) == "Fake Phone: SRT, 1280 x 720, 200 ms"; }, 2000), "status '%s'", status_of(src).c_str());
	g_peak = 0;
	CHECK(wait_until([] { return g_peak > 0.2f; }, 3000), "no audio after the switch");

	step("a changed SRT port: the old listener is closed before the new one opens");
	m = mark();
	settings = obs_data_create();
	obs_data_set_string(settings, "host", phone_addr.c_str());
	obs_data_set_int(settings, "srt_port", 10000);
	obs_source_update(src, settings);
	obs_data_release(settings);
	CHECK(wait_until([&] { return event_index(m, "ffmpeg_source", true) >= 0; }, 3000));
	{
		int64_t d = event_index(m, "ffmpeg_source", false);
		int64_t c = event_index(m, "ffmpeg_source", true);
		CHECK(d >= 0 && c >= 0 && d < c, "destroy at %lld, create at %lld", (long long)d, (long long)c);
		Event e;
		find_event(m, "ffmpeg_source", true, e);
		CHECK(setting(e.json, "input") == "srt://0.0.0.0:10000?mode=listener&latency=200000");
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(1500));
	{
		obs_data_t *log = phone_log();
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		size_t n = obs_data_array_count(arr);
		obs_data_t *item = obs_data_array_item(arr, n - 1);
		CHECK(obs_data_get_int(item, "srtPort") == 10000, "phone saw port %lld", (long long)obs_data_get_int(item, "srtPort"));
		obs_data_release(item);
		obs_data_array_release(arr);
		obs_data_release(log);
	}
	CHECK(alive("ffmpeg_source") == 1);
	settings = obs_data_create();
	obs_data_set_string(settings, "host", phone_addr.c_str());
	obs_data_set_int(settings, "srt_port", 9999);
	obs_source_update(src, settings);
	obs_data_release(settings);
	CHECK(wait_until([&] { return alive("ffmpeg_source") == 1 && count_events("ffmpeg_source", true) == 3; }, 3000));

	step("NDI without the NDI runtime: nothing is shown and the status says what to install");
	const char *ndi_phone = "FAKE-PHONE (NTJ MCam)";
	phone("{\"protocol\":\"ndi\",\"ndi\":{\"source\":\"FAKE-PHONE (NTJ MCam)\"}}");
	CHECK(wait_until([&] {
		      return status_of(src) == "Fake Phone: NDI needs the free NDI 6 Runtime. On Linux it is part of the free NDI SDK for Linux; the README of this plugin says how to "
				"install it. Download: https://ndi.video/for-developers/ndi-sdk/, then restart OBS.";
	      }, 3000), "status '%s'", status_of(src).c_str());
	CHECK(wait_until([] { return alive_all() == 0; }, 3000));

	step("the runtime is installed while OBS runs: the plugin receives by itself");
	fake_ndi_add_source(ndi_phone, nullptr);
	setenv("NDI_RUNTIME_DIR_V6", argv[4], 1);
	CHECK(wait_until([&] { return fake_ndi_receiver_find(ndi_phone) != 0; }, 14000), "no receiver for the phone");
	CHECK(fake_ndi_receiver_count() == 1, "%d receivers", fake_ndi_receiver_count());
	CHECK(wait_until([&] { return status_of(src) == "Fake Phone: NDI, 1280 x 720"; }, 2000), "status '%s'", status_of(src).c_str());

	step("the phone answers, but its NDI picture does not come");
	CHECK(wait_until([&] { return status_of(src).find("No picture comes. Allow OBS in the firewall of this computer") != std::string::npos; }, 8000),
	      "status '%s'", status_of(src).c_str());
	{
		g_peak = 0;
		NdiCamera camera(ndi_phone);
		CHECK(wait_until([&] { return status_of(src) == "Fake Phone: NDI, 1280 x 720"; }, 3000), "status '%s'", status_of(src).c_str());
		CHECK(wait_until([] { return g_peak > 0.2f; }, 4000), "no sound from the NDI camera, peak %f", (double)g_peak.load());

		step("NDI's own tally says the same: shown by something else is not PREVIEW");
		{
			auto tally = [&] {
				FakeNdiRecvInfo ri = {};
				fake_ndi_receiver_info(fake_ndi_receiver_find(ndi_phone), &ri);
				return ri.tally_program * 2 + ri.tally_preview;
			};
			CHECK(wait_until([&] { return tally() == 3; }, 2000), "on air: %d", tally());
			obs_source_inc_showing(src);
			obs_set_output_source(0, nullptr);
			CHECK(wait_until([&] { return tally() == 0; }, 2000), "only shown: %d", tally());
			obs_set_output_source(0, src);
			obs_source_dec_showing(src);
			CHECK(wait_until([&] { return tally() == 3; }, 2000), "on air again: %d", tally());
		}

		step("from NDI to SRT and back: the old picture stays until the new one is there");
		m = mark();
		phone("{\"protocol\":\"srt\",\"srt\":{\"toYou\":true}}");
		CHECK(wait_until([] { return alive("ffmpeg_source") == 1; }, 3500));
		CHECK(fake_ndi_receiver_count() == 1, "the NDI child went too early");
		CHECK(wait_until([] { return fake_ndi_receiver_count() == 0; }, 4000));
		phone("{\"protocol\":\"ndi\"}");
		CHECK(wait_until([&] { return fake_ndi_receiver_find(ndi_phone) != 0; }, 3500));
		CHECK(wait_until([] { return alive("ffmpeg_source") == 0; }, 3500));
		CHECK(wait_until([&] { return status_of(src) == "Fake Phone: NDI, 1280 x 720"; }, 2000), "status '%s'", status_of(src).c_str());

		step("the phone still says it is live, but its NDI picture stops: the status says so");
		camera.run = false; // the thread stops pushing; it is joined at the end of this block
		CHECK(wait_until([&] { return status_of(src).find("The picture has stopped") != std::string::npos; }, 20000), "status '%s'",
		      status_of(src).c_str());
		CHECK(status_of(src).find("No picture comes") == std::string::npos, "status '%s'", status_of(src).c_str());
		{
			NdiCamera again(ndi_phone);
			CHECK(wait_until([&] { return status_of(src) == "Fake Phone: NDI, 1280 x 720"; }, 6000), "status '%s'", status_of(src).c_str());
		}
	}

	step("a source of a scene made with DistroAV");
	{
		const char *other = "OTHER-PC (Camera)";
		fake_ndi_add_source(other, nullptr);
		settings = obs_data_create();
		obs_data_set_string(settings, "ndi_source_name", other);
		obs_data_set_int(settings, "ndi_bw_mode", 0);
		obs_source_t *old = obs_source_create("ndi_source", "Old camera", settings, nullptr);
		obs_data_release(settings);
		CHECK(old != nullptr);
		obs_source_inc_showing(old);
		CHECK(wait_until([&] { return fake_ndi_receiver_find(other) != 0; }, 3000));
		{
			NdiCamera camera(other);
			CHECK(wait_until([&] { return obs_source_get_width(old) == 1280 && obs_source_get_height(old) == 720; }, 3000));
		}
		obs_source_dec_showing(old);
		obs_source_release(old);
		CHECK(wait_until([&] { return fake_ndi_receiver_find(other) == 0; }, 3000));
	}

	step("SRT sent to another PC: nothing is shown");
	phone("{\"protocol\":\"srt\",\"srt\":{\"toYou\":false}}");
	CHECK(wait_until([&] { return status_of(src) == "Fake Phone: SRT is sent to another PC"; }, 3000), "status '%s'", status_of(src).c_str());
	CHECK(wait_until([] { return alive_all() == 0; }, 3000));
	phone("{\"srt\":{\"toYou\":true}}");
	CHECK(wait_until([] { return alive("ffmpeg_source") == 1; }, 3000));

	step("not live: nothing is shown, then live again");
	phone("{\"live\":false,\"protocol\":\"webrtc\"}");
	CHECK(wait_until([&] { return status_of(src) == "Fake Phone: Phone is not live"; }, 3000), "status '%s'", status_of(src).c_str());
	CHECK(wait_until([] { return alive_all() == 0; }, 1000));
	phone("{\"live\":true}");
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 3500));

	step("one lost answer does not blank the picture");
	int created_before = count_events("browser_source", true);
	int gone_before = count_events("browser_source", false);
	phone("{\"mode\":\"close\"}");
	std::this_thread::sleep_for(std::chrono::milliseconds(1800));
	phone("{\"mode\":\"normal\"}");
	std::this_thread::sleep_for(std::chrono::milliseconds(6000));
	CHECK(alive("browser_source") == 1);
	CHECK(count_events("browser_source", true) == created_before && count_events("browser_source", false) == gone_before,
	      "the child was recreated");

	step("a silent phone: still shown after 3 s, gone after 5 s");
	{
		int64_t t0 = now_ms();
		phone("{\"mode\":\"silent\"}");
		std::this_thread::sleep_for(std::chrono::milliseconds(3000));
		CHECK(alive("browser_source") == 1, "gone too early");
		CHECK(wait_until([] { return alive("browser_source") == 0; }, 4000));
		int64_t dt = now_ms() - t0;
		CHECK(dt >= 3500 && dt <= 6300, "gone after %lld ms", (long long)dt);
		CHECK(wait_until([&] { return status_of(src) == "Phone not reachable"; }, 1500), "status '%s'", status_of(src).c_str());
	}
	phone("{\"mode\":\"normal\"}");
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));

	step("a phone that closes the connection");
	phone("{\"mode\":\"close\"}");
	CHECK(wait_until([] { return alive("browser_source") == 0; }, 7000));
	CHECK(wait_until([&] { return status_of(src) == "Phone not reachable"; }, 1500));
	phone("{\"mode\":\"normal\"}");
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));

	step("answers that are wrong in some way");
	struct Case {
		const char *mode;
		const char *status;
	};
	const Case cases[] = {{"wrong_app", "Not a Bildfunk phone"},
			      {"wrong_api", "Phone uses another API version"},
			      {"html", "Phone sent invalid data"},
			      {"bad_json", "Phone sent invalid data"},
			      {"huge", "Phone not reachable"},
			      {"forbidden", "Phone refused the request"}};
	for (const Case &c : cases) {
		phone(std::string("{\"mode\":\"") + c.mode + "\"}");
		CHECK(wait_until([] { return alive("browser_source") == 0; }, 7000), "mode %s: child still there", c.mode);
		CHECK(wait_until([&] { return status_of(src) == c.status; }, 3000), "mode %s: status '%s'", c.mode,
		      status_of(src).c_str());
	}
	phone("{\"mode\":\"normal\"}");
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));

	step("a typed name is resolved: the phone sees an IP address and the Browser Source gets it too");
	{
		obs_data_t *log0 = phone_log();
		obs_data_array_t *r0 = obs_data_get_array(log0, "refused");
		size_t refused_before = obs_data_array_count(r0);
		obs_data_array_release(r0);
		obs_data_release(log0);
		size_t m2 = mark();
		// an update with the same values must not disturb anything
		settings = obs_data_create();
		obs_data_set_string(settings, "host", phone_addr.c_str());
		obs_data_set_int(settings, "srt_port", 9999);
		obs_source_update(src, settings);
		obs_data_release(settings);
		std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		CHECK(alive("browser_source") == 1 && event_index(m2, "browser_source", true) < 0 &&
		      event_index(m2, "browser_source", false) < 0, "a no-op update recreated the child");
		settings = obs_data_create();
		obs_data_set_string(settings, "host", ("localhost:" + std::to_string(g_phone_port)).c_str());
		obs_data_set_int(settings, "srt_port", 9999);
		obs_source_update(src, settings);
		obs_data_release(settings);
		CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));
		std::this_thread::sleep_for(std::chrono::milliseconds(2500));
		CHECK(alive("browser_source") == 1);
		{
			Event e;
			CHECK(find_event(m2, "browser_source", true, e));
			CHECK(setting(e.json, "url") == "http://" + phone_addr + "/", "url %s", setting(e.json, "url").c_str());
		}
		CHECK(status_of(src) == "Fake Phone: WebRTC, 1280 x 720", "status '%s'", status_of(src).c_str());
		obs_data_t *log1 = phone_log();
		obs_data_array_t *r1 = obs_data_get_array(log1, "refused");
		CHECK(obs_data_array_count(r1) == refused_before, "the phone refused a request with a name in Host");
		obs_data_array_t *rec = obs_data_get_array(log1, "receiver");
		obs_data_t *last = obs_data_array_item(rec, obs_data_array_count(rec) - 1);
		CHECK(std::string(obs_data_get_string(last, "host")) == "127.0.0.1:" + std::to_string(g_phone_port), "Host was %s",
		      obs_data_get_string(last, "host"));
		obs_data_release(last);
		obs_data_array_release(rec);
		obs_data_array_release(r1);
		obs_data_release(log1);
	}

	step("a wrong phone address");
	settings = obs_data_create();
	obs_data_set_string(settings, "host", "bad host/path");
	obs_data_set_int(settings, "srt_port", 9999);
	obs_source_update(src, settings);
	obs_data_release(settings);
	CHECK(wait_until([&] { return status_of(src) == "Phone address is not valid"; }, 2000), "status '%s'", status_of(src).c_str());
	CHECK(wait_until([] { return alive_all() == 0; }, 2000));
	settings = obs_data_create();
	obs_data_set_string(settings, "host", phone_addr.c_str());
	obs_data_set_int(settings, "srt_port", 9999);
	obs_source_update(src, settings);
	obs_data_release(settings);
	CHECK(wait_until([] { return alive("browser_source") == 1; }, 4000));

	step("removing the source ends the thread at once, even in the middle of a request");
	phone("{\"mode\":\"silent\"}");
	std::this_thread::sleep_for(std::chrono::milliseconds(1300));
	size_t calls_before;
	{
		obs_data_t *log = phone_log();
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		calls_before = obs_data_array_count(arr);
		obs_data_array_release(arr);
		obs_data_release(log);
	}
	int64_t t0 = now_ms();
	obs_set_output_source(0, nullptr);
	obs_source_release(src);
	int64_t took = now_ms() - t0;
	CHECK(took < 500, "destroy took %lld ms", (long long)took);
	CHECK(wait_until([] { return alive_all() == 0; }, 2000), "children left: %d", alive_all());
	std::this_thread::sleep_for(std::chrono::milliseconds(2500));
	{
		obs_data_t *log = phone_log();
		obs_data_array_t *arr = obs_data_get_array(log, "receiver");
		size_t n = obs_data_array_count(arr);
		CHECK(n <= calls_before + 1, "the phone was asked again after the source was gone (%zu -> %zu)", calls_before, n);
		obs_data_array_release(arr);
		obs_data_release(log);
	}

	test_phone_list();

	step("OBS closes");
	const int64_t closing = now_ms();
	fake_fire_event(OBS_FRONTEND_EVENT_EXIT);
	CHECK(now_ms() - closing < 1000, "closing took %lld ms", (long long)(now_ms() - closing));
	CHECK(fake_ndi_receiver_count() == 0);
	CHECK(fake_ndi_initialized() == 1); // until the plugin is unloaded

	step("shut libobs down");
	obs_remove_raw_audio_callback(0, raw_audio, nullptr);
	obs_shutdown();
	long leaks = bnum_allocs();
	CHECK(leaks == 0, "libobs reports %ld leaked allocations", leaks);
	CHECK(fake_ndi_initialized() == 1, "the NDI library is left open on purpose at unload (no destroy)");
	char ndi_error[256] = "";
	fake_ndi_last_error(ndi_error, sizeof(ndi_error));
	CHECK(fake_ndi_error_count() == 0, "wrong use of the NDI library: %s", ndi_error);
	CHECK(fake_event_callbacks() == 0, "%zu callbacks of the plugin are left in OBS's window", fake_event_callbacks());
	XCloseDisplay(dpy);

	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
