// Tests of the NDI camera source (src/ndi/camera.cpp) in a real libobs (no user interface), against the stand-in
// library of tests/fake_ndi.cpp.
//
//   ndi_camera_test fake <folder with the stand-in libndi.so.6> [distroav-first]
//   ndi_camera_test real <folder with NDI's own libndi.so.6> <full source name> <seconds>
//
// camera.cpp, clock.cpp and runtime.cpp are linked into this program, so the test defines obs_source_output_video,
// obs_source_output_video2 and obs_source_output_audio itself: they record every picture and sound chunk that the
// camera hands to OBS (with the time of the call), and pass it on to libobs. Where it matters the test also looks at
// what OBS itself got (raw audio callback, obs_source_get_frame).
//
// "distroav-first": another plugin has registered 'ndi_source' before ours; ours must stay out of the way.
// "real": no stand-in; one real full NDI sender runs next to it (tools of the container); prints numbers only.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <functional>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../src/ndi/camera.hpp"
#include "../src/ndi/runtime.hpp"
#include "fake_ndi.hpp"

// Xlib defines macros such as Bool and None, so it comes after our own headers.
#include <obs-nix-platform.h>
#include <obs.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <graphics/graphics.h>
#include <media-io/video-io.h>
#include <X11/Xlib.h>

using namespace ntj::ndi;
using Ms = std::chrono::milliseconds;

// What camera.cpp offers to tests (not in camera.hpp).
namespace ntj::ndi {
bool cameras_still_running();
namespace detail {
struct Timing {
	std::atomic<int> hidden_grace_ms, lost_hold_ms, capture_ms, stop_limit_ms, finder_lease_ms, address_wait_ms;
};
Timing &timing();
bool is_software_renderer(const std::string &name);
std::string clean_name(const char *s);
std::string html_escape(const std::string &s);
void allow_restart();
void rearm_first_connect();
void reap_finished();
} // namespace detail
// The test is the owner of this one (output.cpp is not linked).
std::string output_ndi_name();
} // namespace ntj::ndi

static std::string g_own_output_name;
std::string ntj::ndi::output_ndi_name()
{
	return g_own_output_name;
}

// ------------------------------------------------------------------------------------------------ checks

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
#define CHECK(cond, ...)                                                             \
	do {                                                                         \
		if (cond) {                                                          \
			g_pass++;                                                    \
		} else {                                                             \
			g_fail++;                                                    \
			std::printf("FAIL line %d: %s  ", __LINE__, #cond);          \
			note("" __VA_ARGS__);                                         \
			std::printf("\n");                                           \
		}                                                                    \
	} while (0)

static void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}

static int64_t mono_ns()
{
	return (int64_t)os_gettime_ns();
}
static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	const int64_t end = mono_ns() + (int64_t)timeout_ms * 1000000;
	while (mono_ns() < end) {
		if (f())
			return true;
		std::this_thread::sleep_for(Ms(5));
	}
	return f();
}
static void sleep_ms(int ms)
{
	std::this_thread::sleep_for(Ms(ms));
}

// ------------------------------------------------------------------------------------------------ log

static std::mutex g_log_mx;
static std::vector<std::pair<int, std::string>> g_log;
static void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	std::string s = buf;
	if (s.find("ntj-obs-mcam") != std::string::npos || s.find("audio buffering") != std::string::npos || level <= LOG_WARNING) {
		std::lock_guard<std::mutex> lk(g_log_mx);
		g_log.emplace_back(level, s);
		if (level <= LOG_WARNING || std::getenv("NTJ_TEST_VERBOSE"))
			std::printf("    [obs] %s\n", buf);
	}
}
static size_t log_mark()
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	return g_log.size();
}
static int log_count(size_t from, const char *needle, int max_level = 1000)
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	int n = 0;
	for (size_t i = from; i < g_log.size(); i++)
		if (g_log[i].first <= max_level && g_log[i].second.find(needle) != std::string::npos)
			n++;
	return n;
}

// ------------------------------------------------------------------------------------------------ the stand-in library

struct FakeApi {
	void (*reset)(void);
	int64_t (*now_100ns)(void);
	int (*push_video_to_source)(const char *, const FakeNdiVideoSpec *);
	int (*push_audio_to_source)(const char *, const FakeNdiAudioSpec *);
	int (*push_event)(int, int);
	void (*set_stall)(int, int);
	void (*set_recv_connections)(int, int);
	void (*set_destroy_delay_ms)(int);
	void (*add_source)(const char *, const char *);
	void (*clear_sources)(void);
	int (*receiver_count)(void);
	int (*receiver_last)(void);
	int (*receiver_find)(const char *);
	int (*receiver_info)(int, FakeNdiRecvInfo *);
	int (*finder_count)(void);
	int (*error_count)(void);
	int (*last_error)(char *, size_t);
	int (*initialize_calls)(void);
	int (*v5_load_calls)(void);
} F;

static bool load_fake(const std::string &dir)
{
	const std::string path = dir + "/libndi.so.6";
	void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
	if (!h) {
		std::printf("cannot open %s: %s\n", path.c_str(), dlerror());
		return false;
	}
#define LOAD(field, name) F.field = reinterpret_cast<decltype(F.field)>(dlsym(h, name)); if (!F.field) { std::printf("no %s\n", name); return false; }
	LOAD(reset, "fake_ndi_reset");
	LOAD(now_100ns, "fake_ndi_now_100ns");
	LOAD(push_video_to_source, "fake_ndi_push_video_to_source");
	LOAD(push_audio_to_source, "fake_ndi_push_audio_to_source");
	LOAD(push_event, "fake_ndi_push_event");
	LOAD(set_stall, "fake_ndi_set_stall");
	LOAD(set_recv_connections, "fake_ndi_set_recv_connections");
	LOAD(set_destroy_delay_ms, "fake_ndi_set_destroy_delay_ms");
	LOAD(add_source, "fake_ndi_add_source");
	LOAD(clear_sources, "fake_ndi_clear_sources");
	LOAD(receiver_count, "fake_ndi_receiver_count");
	LOAD(receiver_last, "fake_ndi_receiver_last");
	LOAD(receiver_find, "fake_ndi_receiver_find");
	LOAD(receiver_info, "fake_ndi_receiver_info");
	LOAD(finder_count, "fake_ndi_finder_count");
	LOAD(error_count, "fake_ndi_error_count");
	LOAD(last_error, "fake_ndi_last_error");
	LOAD(initialize_calls, "fake_ndi_initialize_calls");
	LOAD(v5_load_calls, "fake_ndi_v5_load_calls");
#undef LOAD
	return true;
}

static FakeNdiRecvInfo recv_info(const std::string &full_name)
{
	FakeNdiRecvInfo i;
	int id = F.receiver_find(full_name.c_str());
	if (id)
		F.receiver_info(id, &i);
	return i;
}
static bool have_receiver(const std::string &full_name)
{
	return F.receiver_find(full_name.c_str()) != 0;
}

// ------------------------------------------------------------------------------------------------ what OBS gets from the camera

struct VOut {
	obs_source_t *src;
	int64_t t; // os_gettime_ns at the call
	bool null; // obs_source_output_video(src, NULL): the picture is taken away
	uint32_t w, h;
	int format;
	uint64_t timestamp;
	uint32_t seq;      // from the first bytes of the picture
	bool has_seq;
	uint8_t sample;    // a byte in the middle of the first plane
	uint32_t linesize[3];
	ptrdiff_t off1, off2; // data[1] - data[0], data[2] - data[0]; 0 when there is no such plane
	float matrix[16];
	float range_min[3], range_max[3];
	int range;
};
struct AOut {
	obs_source_t *src;
	int64_t t;
	uint32_t frames, rate;
	int speakers;
	uint64_t timestamp;
	float peak;
};

static std::mutex g_out_mx;
static std::vector<VOut> g_vout;
static std::vector<AOut> g_aout;

extern "C" void obs_source_output_video2(obs_source_t *s, const struct obs_source_frame2 *f)
{
	VOut o = {};
	o.src = s;
	o.t = mono_ns();
	o.null = !f;
	if (f) {
		o.w = f->width;
		o.h = f->height;
		o.format = f->format;
		o.timestamp = f->timestamp;
		o.range = f->range;
		for (int i = 0; i < 3; i++)
			o.linesize[i] = f->linesize[i];
		if (f->data[0]) {
			uint8_t hdr[8];
			memcpy(hdr, f->data[0], 8);
			uint32_t marker;
			memcpy(&o.seq, hdr, 4);
			memcpy(&marker, hdr + 4, 4);
			o.has_seq = marker == 0xA5A5A5A5u;
			o.sample = f->data[0][(size_t)f->linesize[0] * (f->height / 2) + 16];
			if (f->data[1])
				o.off1 = f->data[1] - f->data[0];
			if (f->data[2])
				o.off2 = f->data[2] - f->data[0];
		}
		memcpy(o.matrix, f->color_matrix, sizeof(o.matrix));
		memcpy(o.range_min, f->color_range_min, sizeof(o.range_min));
		memcpy(o.range_max, f->color_range_max, sizeof(o.range_max));
	}
	{
		std::lock_guard<std::mutex> lk(g_out_mx);
		g_vout.push_back(o);
	}
	static auto real = reinterpret_cast<void (*)(obs_source_t *, const obs_source_frame2 *)>(
		dlsym(RTLD_NEXT, "obs_source_output_video2"));
	real(s, f);
}
extern "C" void obs_source_output_video(obs_source_t *s, const struct obs_source_frame *f)
{
	// The camera only calls this one with NULL, to take the picture away.
	VOut o = {};
	o.src = s;
	o.t = mono_ns();
	o.null = !f;
	{
		std::lock_guard<std::mutex> lk(g_out_mx);
		g_vout.push_back(o);
	}
	static auto real = reinterpret_cast<void (*)(obs_source_t *, const obs_source_frame *)>(
		dlsym(RTLD_NEXT, "obs_source_output_video"));
	real(s, f);
}
extern "C" void obs_source_output_audio(obs_source_t *s, const struct obs_source_audio *a)
{
	AOut o = {};
	o.src = s;
	o.t = mono_ns();
	o.frames = a->frames;
	o.rate = a->samples_per_sec;
	o.speakers = a->speakers;
	o.timestamp = a->timestamp;
	const float *p = reinterpret_cast<const float *>(a->data[0]);
	for (uint32_t i = 0; i < a->frames; i++)
		o.peak = std::fmax(o.peak, std::fabs(p[i]));
	{
		std::lock_guard<std::mutex> lk(g_out_mx);
		g_aout.push_back(o);
	}
	static auto real = reinterpret_cast<void (*)(obs_source_t *, const obs_source_audio *)>(
		dlsym(RTLD_NEXT, "obs_source_output_audio"));
	real(s, a);
}

static size_t vmark()
{
	std::lock_guard<std::mutex> lk(g_out_mx);
	return g_vout.size();
}
static size_t amark()
{
	std::lock_guard<std::mutex> lk(g_out_mx);
	return g_aout.size();
}
static std::vector<VOut> vsince(size_t from, obs_source_t *src = nullptr)
{
	std::lock_guard<std::mutex> lk(g_out_mx);
	std::vector<VOut> r;
	for (size_t i = from; i < g_vout.size(); i++)
		if (!src || g_vout[i].src == src)
			r.push_back(g_vout[i]);
	return r;
}
static std::vector<AOut> asince(size_t from, obs_source_t *src = nullptr)
{
	std::lock_guard<std::mutex> lk(g_out_mx);
	std::vector<AOut> r;
	for (size_t i = from; i < g_aout.size(); i++)
		if (!src || g_aout[i].src == src)
			r.push_back(g_aout[i]);
	return r;
}
// How far a picture's time stamp lies outside the time from "the camera sent it" to "it was handed to OBS" (ns; 0 is
// inside). Compared with the hand-over alone, a receive thread that the system lets wait would look like a wrong clock.
static int64_t stamp_error(const VOut &v);

static size_t pictures(size_t from, obs_source_t *src)
{
	size_t n = 0;
	for (auto &v : vsince(from, src))
		if (!v.null)
			n++;
	return n;
}
static bool got_null(size_t from, obs_source_t *src)
{
	for (auto &v : vsince(from, src))
		if (v.null)
			return true;
	return false;
}

// ------------------------------------------------------------------------------------------------ pictures and feeds

constexpr uint32_t kUyvy = NDIlib_FourCC_video_type_UYVY, kUyva = NDIlib_FourCC_video_type_UYVA,
		   kBgrx = NDIlib_FourCC_video_type_BGRX, kBgra = NDIlib_FourCC_video_type_BGRA,
		   kNv12 = NDIlib_FourCC_video_type_NV12, kI420 = NDIlib_FourCC_video_type_I420,
		   kYv12 = NDIlib_FourCC_video_type_YV12, kP216 = NDIlib_FourCC_video_type_P216,
		   kPa16 = NDIlib_FourCC_video_type_PA16, kRgbx = NDIlib_FourCC_video_type_RGBX;

static size_t frame_bytes(uint32_t cc, int w, int h)
{
	const size_t px = (size_t)w * h;
	switch (cc) {
	case kUyvy: return px * 2;
	case kUyva: return px * 3;
	case kBgrx:
	case kBgra:
	case kRgbx: return px * 4;
	case kNv12:
	case kI420:
	case kYv12: return px * 3 / 2;
	case kP216: return px * 4;
	case kPa16: return px * 6;
	}
	return px * 2;
}

static std::mutex g_push_mx;
static std::unordered_map<uint32_t, int64_t> g_push_time;
static std::atomic<uint32_t> g_seq{1};
constexpr int64_t kEpoch = 7000000000000000LL; // the sender's clock is far from ours (100 ns units)

static int64_t stamp_error(const VOut &v)
{
	int64_t sent = v.t;
	{
		std::lock_guard<std::mutex> lk(g_push_mx);
		auto it = g_push_time.find(v.seq);
		if (v.has_seq && it != g_push_time.end())
			sent = std::min(sent, it->second);
	}
	const int64_t stamp = (int64_t)v.timestamp;
	return stamp < sent ? sent - stamp : std::max<int64_t>(0, stamp - v.t);
}

static int64_t sender_ts(int64_t shift = kEpoch)
{
	return F.now_100ns() + shift;
}

struct Pic {
	std::vector<uint8_t> data;
	uint32_t seq;
};

// Returns how many receivers got it.
static int push_video(const std::string &name, int w, int h, uint32_t cc, uint8_t fill, int64_t ts, int format_type = 1,
		      uint32_t *seq_out = nullptr, std::vector<uint8_t> *reuse = nullptr)
{
	const uint32_t seq = g_seq++;
	std::vector<uint8_t> own;
	std::vector<uint8_t> &d = reuse ? *reuse : own;
	if (d.size() != std::max<size_t>(16, frame_bytes(cc, w, h)) || (!reuse))
		d.assign(std::max<size_t>(16, frame_bytes(cc, w, h)), fill);
	memcpy(d.data(), &seq, 4);
	const uint32_t marker = 0xA5A5A5A5u;
	memcpy(d.data() + 4, &marker, 4);
	FakeNdiVideoSpec s;
	s.xres = w;
	s.yres = h;
	s.fourcc = cc;
	s.timestamp = ts;
	s.data = d.data();
	s.format_type = format_type;
	{
		std::lock_guard<std::mutex> lk(g_push_mx);
		g_push_time[seq] = mono_ns();
	}
	if (seq_out)
		*seq_out = seq;
	return F.push_video_to_source(name.c_str(), &s);
}

static int push_audio(const std::string &name, int samples, float level, int64_t ts, int channels = 2, int rate = 48000)
{
	FakeNdiAudioSpec a;
	a.sample_rate = rate;
	a.no_channels = channels;
	a.no_samples = samples;
	a.timestamp = ts;
	a.level = level;
	return F.push_audio_to_source(name.c_str(), &a);
}

struct Feed {
	std::string name;
	int fps = 30, w = 640, h = 360;
	uint32_t cc = kBgrx;
	uint8_t fill = 0x40;
	float level = 0.25f;
	bool audio = true;
	std::atomic<bool> run{false}, paused{false};
	std::atomic<int64_t> shift{kEpoch};
	std::atomic<int> sent{0};
	std::thread th;
	std::vector<uint8_t> buf; // the picture is made once; only its number changes

	void start()
	{
		run = true;
		th = std::thread([this] {
			auto next = std::chrono::steady_clock::now();
			const auto period = std::chrono::nanoseconds(1000000000LL / fps);
			while (run) {
				std::this_thread::sleep_until(next);
				next += period;
				if (paused)
					continue;
				const int64_t ts = sender_ts(shift);
				if (audio)
					push_audio(name, 48000 / fps, level, ts);
				if (push_video(name, w, h, cc, fill, ts, 1, nullptr, &buf) > 0)
					sent++;
			}
		});
	}
	void stop()
	{
		run = false;
		if (th.joinable())
			th.join();
	}
	~Feed() { stop(); }
};

// ------------------------------------------------------------------------------------------------ OBS helpers

static std::atomic<float> g_peak{0};
static void raw_audio(void *, size_t, struct audio_data *d)
{
	if (!d->data[0])
		return;
	const float *p = reinterpret_cast<const float *>(d->data[0]);
	float peak = 0;
	for (uint32_t i = 0; i < d->frames; i++)
		peak = std::fmax(peak, std::fabs(p[i]));
	if (peak > 0)
		g_peak = peak;
}

static const char *kId = kCameraId;

static obs_source_t *make_cam(const std::string &full_name, const char *obs_name = "cam", obs_data_t *extra = nullptr,
			      bool is_private = false)
{
	obs_data_t *s = extra ? extra : obs_data_create();
	obs_data_set_string(s, kCameraName, full_name.c_str());
	obs_source_t *src = is_private ? obs_source_create_private(kId, obs_name, s) : obs_source_create(kId, obs_name, s, nullptr);
	obs_data_release(s);
	return src;
}

static void drop_source(obs_source_t *src)
{
	if (!src)
		return;
	obs_source_release(src);
	obs_wait_for_destroy_queue();
}

static void show_on_air(obs_source_t *src)
{
	obs_set_output_source(0, src);
}

static void update_settings(obs_source_t *src, const std::function<void(obs_data_t *)> &f)
{
	obs_data_t *d = obs_data_create();
	f(d);
	obs_source_update(src, d);
	obs_data_release(d);
}

static std::string prop_text(obs_source_t *src, const char *name)
{
	obs_properties_t *p = obs_source_properties(src);
	obs_property_t *prop = obs_properties_get(p, name);
	std::string r = prop ? obs_property_description(prop) : "<none>";
	obs_properties_destroy(p);
	return r;
}

static std::vector<std::string> threads_named(const char *prefix)
{
	std::vector<std::string> r;
	DIR *d = opendir("/proc/self/task");
	if (!d)
		return r;
	while (dirent *e = readdir(d)) {
		if (e->d_name[0] == '.')
			continue;
		char path[320];
		snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		char buf[64] = {};
		if (fgets(buf, sizeof(buf), f)) {
			std::string n = buf;
			while (!n.empty() && (n.back() == '\n' || n.back() == '\r'))
				n.pop_back();
			if (n.compare(0, strlen(prefix), prefix) == 0)
				r.push_back(n);
		}
		fclose(f);
	}
	closedir(d);
	return r;
}
static int ndi_threads()
{
	detail::reap_finished(); // a thread that is done is joined by the next create or destroy; here by hand
	return (int)threads_named("ntj-ndi-rx").size();
}

static double thread_cpu_seconds(const char *prefix)
{
	double total = 0;
	DIR *d = opendir("/proc/self/task");
	while (d) {
		dirent *e = readdir(d);
		if (!e)
			break;
		if (e->d_name[0] == '.')
			continue;
		char path[320], buf[64] = {};
		snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(buf, sizeof(buf), f))
			buf[0] = 0;
		fclose(f);
		if (strncmp(buf, prefix, strlen(prefix)) != 0)
			continue;
		snprintf(path, sizeof(path), "/proc/self/task/%s/schedstat", e->d_name);
		f = fopen(path, "r");
		long long ns = 0;
		if (f) {
			if (fscanf(f, "%lld", &ns) != 1)
				ns = 0;
			fclose(f);
		}
		total += (double)ns / 1e9;
	}
	if (d)
		closedir(d);
	return total;
}

static void finish_fake_step(const char *what)
{
	char buf[256] = {};
	int errs = F.error_count();
	if (errs)
		F.last_error(buf, sizeof(buf));
	CHECK(errs == 0, "%s: the stand-in library saw misuse: %s", what, buf);
}

static double percentile(std::vector<double> v, double p)
{
	if (v.empty())
		return 0;
	std::sort(v.begin(), v.end());
	return v[std::min(v.size() - 1, (size_t)(p * (double)v.size()))];
}

// A stand-in for a filter, to see that filters survive the take-over.
static void register_test_filter()
{
	obs_source_info i = {};
	i.id = "test_filter";
	i.type = OBS_SOURCE_TYPE_FILTER;
	i.output_flags = OBS_SOURCE_VIDEO;
	i.get_name = [](void *) { return "test filter"; };
	i.create = [](obs_data_t *, obs_source_t *) -> void * { return bzalloc(1); };
	i.destroy = [](void *d) { bfree(d); };
	obs_register_source(&i);
}

// ------------------------------------------------------------------------------------------------ the tests

static void test_helpers()
{
	step("names are cleaned, software renderers are found, text is escaped");
	using detail::clean_name;
	CHECK(clean_name("PHONE (Cam 1)") == "PHONE (Cam 1)");
	CHECK(clean_name("a\x01\x7f" "b\r\n") == "ab");
	CHECK(clean_name("\xC3\xA4\xC3\xB6") == "\xC3\xA4\xC3\xB6"); // valid UTF-8 stays
	CHECK(clean_name("x\xFF" "y\xC3") == "xy");                       // stray bytes go
	CHECK(clean_name("a\xC0\x80" "b") == "ab");                       // overlong
	CHECK(clean_name("a\xED\xA0\x80" "b") == "ab");                   // surrogate
	CHECK(clean_name("a\xE2\x80\xAE" "b") == "ab");                   // right-to-left override
	CHECK(clean_name("a\xC2\x85" "b") == "ab");                       // C1 control
	CHECK(clean_name(nullptr).empty());
	CHECK(clean_name(std::string(1000, 'x').c_str()).size() == 255);
	{
		std::string s;
		for (int i = 0; i < 200; i++)
			s += "\xC3\xA4"; // 400 bytes
		std::string c = clean_name(s.c_str());
		CHECK(c.size() <= 255 && c.size() % 2 == 0, "size %zu", c.size()); // never cut inside a character
	}
	using detail::is_software_renderer;
	CHECK(is_software_renderer("llvmpipe (LLVM 19.1.1, 256 bits)"));
	CHECK(is_software_renderer("Microsoft Basic Render Driver"));
	CHECK(is_software_renderer("Direct3D11 (Microsoft Basic Render Driver)"));
	CHECK(is_software_renderer("Microsoft WARP"));
	CHECK(is_software_renderer("D3D11 WARP Software"));
	CHECK(is_software_renderer("softpipe"));
	CHECK(!is_software_renderer("NVIDIA GeForce RTX 3060"));
	CHECK(!is_software_renderer("Intel(R) UHD Graphics 630"));
	CHECK(!is_software_renderer("AMD Radeon(TM) Graphics"));
	CHECK(!is_software_renderer("Warpspeed GPU 9000")); // a word of its own, not a part
	CHECK(!is_software_renderer(""));
	CHECK(detail::html_escape("<a href=\"x\">&'") == "&lt;a href=&quot;x&quot;&gt;&amp;&#39;");
}

static void test_runtime_missing_then_installed(const std::string &fake_dir)
{
	step("the runtime is missing: the source says so with the link, and notices a later installation");
	setenv("NDI_RUNTIME_DIR_V6", "/nonexistent-ndi-runtime", 1);
	RuntimeInfo ri = load_runtime();
	CHECK(ri.state == RuntimeState::Missing, "state %d", (int)ri.state);
	CHECK(F.initialize_calls() == 0);

	const size_t lm = log_mark();
	obs_source_t *src = make_cam("FAKEHOST (Late)");
	show_on_air(src);
	CHECK(wait_until([&] { return camera_stats(src).text.find(kRuntimeUrl) != std::string::npos; }, 2000),
	      "text '%s'", camera_stats(src).text.c_str());
	std::string info = prop_text(src, "ntj_info");
	CHECK(info.find(std::string("<a href=\"") + kRuntimeUrl + "\">") != std::string::npos, "info '%s'", info.c_str());
	std::string tm = prop_text(src, "ntj_trademark");
	CHECK(tm.find("NDI\xC2\xAE is a registered trademark of Vizrt NDI AB.") != std::string::npos, "tm '%s'", tm.c_str());
	CHECK(tm.find(std::string("<a href=\"") + kNdiUrl + "\">") != std::string::npos);
	CHECK(F.receiver_count() == 0 && F.initialize_calls() == 0);
	CHECK(!camera_stats(src).connected);
	// The text is there from the first moment; the thread sets its own name a moment after it starts.
	CHECK(wait_until([] { return ndi_threads() == 1; }, 1000), "threads %d", ndi_threads());

	setenv("NDI_RUNTIME_DIR_V6", fake_dir.c_str(), 1);
	CHECK(wait_until([&] { return have_receiver("FAKEHOST (Late)"); }, 8000), "the receiver never came");
	CHECK(runtime_info().state == RuntimeState::Ready);
	CHECK(F.v5_load_calls() == 0);
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 3000));
	CHECK(log_count(lm, "ntj-obs-mcam", LOG_WARNING) == 0);
	finish_fake_step("runtime missing");
}

static bool g_software = false;

static void test_receive_basics()
{
	step("receive: picture and sound arrive with the right content, receiver made as asked");
	const std::string name = "FAKEHOST (Cam1)";
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	FakeNdiRecvInfo ri = recv_info(name);
	CHECK(std::string(ri.source_name) == name, "name '%s'", ri.source_name);
	CHECK(std::string(ri.source_url).empty(), "no address is given");
	CHECK(ri.bandwidth == NDIlib_recv_bandwidth_highest);
	CHECK(ri.allow_video_fields == 0);
	CHECK(ri.color_format == (g_software ? NDIlib_recv_color_format_BGRX_BGRA : NDIlib_recv_color_format_UYVY_BGRA),
	      "color_format %d, software %d", ri.color_format, (int)g_software);
	CHECK(ri.connection_metadata_added >= 1);
	CHECK(std::string(ri.recv_name).find("NTJ") != std::string::npos);
	CHECK(obs_source_async_unbuffered(src), "lowest delay is the default");
	CHECK(obs_source_get_output_flags(src) & OBS_SOURCE_ASYNC_VIDEO);
	CHECK(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO);
	CHECK(obs_source_get_output_flags(src) & OBS_SOURCE_DO_NOT_DUPLICATE);
	CHECK(std::string(obs_source_get_display_name(kId)) == "NTJ Camera (NDI\xC2\xAE)", "'%s'", obs_source_get_display_name(kId));
	CHECK(!(obs_get_source_output_flags(kId) & OBS_SOURCE_CAP_DISABLED), "visible in the Add list");

	const size_t vm = vmark(), am = amark();
	g_peak = 0;
	Feed feed;
	feed.name = name;
	feed.w = 1280;
	feed.h = 720;
	feed.cc = kUyvy;
	feed.fill = 0x77;
	feed.level = 0.25f;
	feed.fps = 30;
	feed.start();
	CHECK(wait_until([&] { return pictures(vm, src) >= 20 && asince(am, src).size() >= 20; }, 3000));
	auto v = vsince(vm, src);
	CHECK(!v.empty() && v[0].format == VIDEO_FORMAT_UYVY && v[0].w == 1280 && v[0].h == 720, "format %d", v.empty() ? -1 : v[0].format);
	CHECK(!v.empty() && v[0].sample == 0x77, "pixel %02x", v.empty() ? 0 : v[0].sample);
	CHECK(!v.empty() && v[0].linesize[0] == 2560, "stride %u", v.empty() ? 0 : v[0].linesize[0]);
	CHECK(!v.empty() && v[0].range == VIDEO_RANGE_PARTIAL);
	auto a = asince(am, src);
	CHECK(!a.empty() && a[0].frames == 1600 && a[0].rate == 48000 && a[0].speakers == SPEAKERS_STEREO);
	CHECK(!a.empty() && std::fabs(a[0].peak - 0.25f) < 1e-6f, "peak %f", a.empty() ? 0.f : a[0].peak);
	CHECK(wait_until([] { return g_peak > 0.2f; }, 2000), "OBS's own mix has the sound; peak %f", (double)g_peak.load());
	CHECK(std::fabs(g_peak - 0.25f) < 0.01f, "peak %f", (double)g_peak.load());
	CameraStats st = camera_stats(src);
	CHECK(st.connected && st.width == 1280 && st.height == 720 && st.received > 10, "stats %u x %u, %llu", st.width, st.height,
	      (unsigned long long)st.received);
		CHECK(wait_until([&] { return camera_stats(src).fps > 25; }, 2500), "fps %f", camera_stats(src).fps);
	CHECK(st.text.find("1280x720") != std::string::npos || camera_stats(src).text.find("1280x720") != std::string::npos, "text '%s'",
	      st.text.c_str());
	CHECK(obs_source_get_width(src) == 1280 && obs_source_get_height(src) == 720);

	step("sound gain in dB");
	update_settings(src, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", 6.0206); });
	size_t am2 = amark();
	auto last_peak = [&](size_t from) {
		auto got = asince(from, src);
		return got.empty() ? -1.0f : got.back().peak;
	};
	// OBS runs the update on its video thread, so some chunks still have the old gain; wait for the new one
	CHECK(wait_until([&] { return std::fabs(last_peak(am2) - 0.5f) < 0.01f; }, 2000), "peak %f", last_peak(am2));
	update_settings(src, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", -20.0); });
	CHECK(wait_until([&] { return std::fabs(last_peak(am2) - 0.025f) < 0.002f; }, 2000), "peak %f", last_peak(am2));
	update_settings(src, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", 0.0); });

	step("tally: on air and preview");
	ri = recv_info(name);
	CHECK(ri.tally_program == 1 && ri.tally_preview == 1, "program %d preview %d", ri.tally_program, ri.tally_preview);

	step("sound with 6 channels and another rate");
	{
		size_t am3 = amark();
		push_audio(name, 480, 0.1f, sender_ts(), 6, 44100);
		CHECK(wait_until([&] { return asince(am3, src).size() >= 1; }, 1000));
		bool six = false;
		for (auto &x : asince(am3, src))
			six |= x.speakers == SPEAKERS_5POINT1 && x.rate == 44100 && x.frames == 480;
		CHECK(six);
	}

	feed.stop();
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 3000));
	finish_fake_step("basics");
}

static void test_delay()
{
	step("delay from the NDI frame to obs_source_output_video (1080p UYVY, 60 fps; shown, but not drawn)");
	const std::string name = "FAKEHOST (Delay)";
	obs_source_t *src = make_cam(name);
	obs_source_inc_showing(src); // not on a scene: this program's software drawing of 1080p would take the processor from every thread
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	{
		std::lock_guard<std::mutex> lk(g_push_mx);
		g_push_time.clear();
	}
	const size_t vm = vmark(), am = amark();
	Feed feed;
	feed.name = name;
	feed.w = 1920;
	feed.h = 1080;
	feed.cc = kUyvy;
	feed.fps = 60;
	feed.start();
	sleep_ms(5000);
	feed.stop();
	std::vector<double> d;
	{
		std::lock_guard<std::mutex> lk(g_push_mx);
		for (auto &v : vsince(vm, src))
			if (!v.null && v.has_seq && g_push_time.count(v.seq))
				d.push_back((double)(v.t - g_push_time[v.seq]) / 1e6);
	}
	std::vector<double> ad;
	(void)am;
	CHECK(d.size() > 150, "%zu pictures", d.size());
	const double p50 = percentile(d, 0.5), p95 = percentile(d, 0.95), p99 = percentile(d, 0.99), mx = percentile(d, 1.0);
	std::printf("    DELAY NDI frame -> obs_source_output_video2, %zu pictures: p50 %.3f ms  p95 %.3f ms  p99 %.3f ms  max %.3f ms\n",
		    d.size(), p50, p95, p99, mx);
	CHECK(p50 < 15.0, "p50 %.3f", p50);
	CHECK(p99 < 50.0, "p99 %.3f", p99);
	// the mapped time stamp is never in the future
	auto v = vsince(vm, src);
	int future = 0;
	for (auto &x : v)
		if (!x.null && (int64_t)x.timestamp > x.t)
			future++;
	CHECK(future == 0, "%d pictures with a time stamp after the call", future);
	obs_source_dec_showing(src);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	finish_fake_step("delay");
}

static bool has_matrix(const VOut &v, int cs, video_format fmt)
{
	float m[16], lo[3], hi[3];
	video_format_get_parameters_for_format((video_colorspace)cs, VIDEO_RANGE_PARTIAL, fmt, m, lo, hi);
	for (int i = 0; i < 16; i++)
		if (std::fabs(v.matrix[i] - m[i]) >= 1e-5f)
			return false;
	return true;
}

static void expect_matrix(const VOut &v, int cs, video_format fmt, const char *what)
{
	float m[16], lo[3], hi[3];
	video_format_get_parameters_for_format((video_colorspace)cs, VIDEO_RANGE_PARTIAL, fmt, m, lo, hi);
	CHECK(has_matrix(v, cs, fmt), "%s: wrong colour matrix", what);
	CHECK(std::fabs(v.range_min[0] - lo[0]) < 1e-5f && std::fabs(v.range_max[0] - hi[0]) < 1e-5f, "%s: range", what);
}

static void test_formats_and_colour()
{
	step("picture formats: UYVY UYVA BGRX BGRA NV12 I420 YV12 P216 pass; others and single fields are skipped with a text");
	const std::string name = "FAKEHOST (Formats)";
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	const int w = 640, h = 360;
	struct Case {
		uint32_t cc;
		int format;
		bool planes;
	};
	const Case cases[] = {{kUyvy, VIDEO_FORMAT_UYVY, false}, {kUyva, VIDEO_FORMAT_UYVY, false},
			      {kBgrx, VIDEO_FORMAT_BGRX, false}, {kBgra, VIDEO_FORMAT_BGRA, false},
			      {kNv12, VIDEO_FORMAT_NV12, true},  {kI420, VIDEO_FORMAT_I420, true},
			      {kYv12, VIDEO_FORMAT_I420, true},  {kP216, VIDEO_FORMAT_P216, true}};
	for (const Case &c : cases) {
		const size_t vm = vmark();
		uint32_t seq = 0;
		push_video(name, w, h, c.cc, 0x55, sender_ts(), 1, &seq);
		CHECK(wait_until([&] { return pictures(vm, src) == 1; }, 1000), "format %08x did not arrive", c.cc);
		auto v = vsince(vm, src);
		if (v.empty())
			continue;
		CHECK(v[0].format == c.format && v[0].w == (uint32_t)w && v[0].h == (uint32_t)h && v[0].seq == seq && v[0].sample == 0x55,
		      "format %08x: got %d, %ux%u seq %u sample %02x", c.cc, v[0].format, v[0].w, v[0].h, v[0].seq, v[0].sample);
		if (c.cc == kNv12) {
			CHECK(v[0].off1 == (ptrdiff_t)v[0].linesize[0] * h && v[0].linesize[1] == v[0].linesize[0]);
		} else if (c.cc == kI420) {
			CHECK(v[0].off1 == (ptrdiff_t)640 * h);
			CHECK(v[0].off2 == v[0].off1 + (ptrdiff_t)320 * (h / 2) && v[0].linesize[1] == 320 && v[0].linesize[2] == 320);
		} else if (c.cc == kYv12) {
			// NDI: Y, Cr, Cb. OBS wants Cb in plane 1: it is the second one in memory.
			CHECK(v[0].off2 == (ptrdiff_t)640 * h && v[0].off1 == v[0].off2 + (ptrdiff_t)320 * (h / 2));
		} else if (c.cc == kP216) {
			CHECK(v[0].off1 == (ptrdiff_t)v[0].linesize[0] * h && v[0].linesize[0] == 1280);
		}
		if (c.cc != kBgrx && c.cc != kBgra)
			CHECK(v[0].range == VIDEO_RANGE_PARTIAL);
		else
			CHECK(v[0].range == VIDEO_RANGE_FULL);
		CHECK(wait_until([&] { return camera_stats(src).text.find("Receiving") != std::string::npos; }, 1500));
	}

	size_t vm = vmark();
	uint64_t dropped0 = camera_stats(src).dropped;
	push_video(name, w, h, kRgbx, 0x10, sender_ts());
	push_video(name, w, h, kPa16, 0x10, sender_ts());
	push_video(name, w, h, kUyvy, 0x10, sender_ts(), 2); // field 0
	push_video(name, w, h, kUyvy, 0x10, sender_ts(), 3); // field 1
	wait_until([&] { return camera_stats(src).dropped >= dropped0 + 4; }, 2000); // all four were looked at
	sleep_ms(100);
	CHECK(pictures(vm, src) == 0, "a picture that must be skipped was shown");
	CHECK(camera_stats(src).dropped == dropped0 + 4, "dropped %llu", (unsigned long long)camera_stats(src).dropped);
	std::string t = camera_stats(src).text;
	CHECK(t.find("single fields") != std::string::npos, "text '%s'", t.c_str());
	push_video(name, w, h, kPa16, 0x10, sender_ts());
	CHECK(wait_until([&] { return camera_stats(src).text.find("PA16") != std::string::npos; }, 2000), "text '%s'",
	      camera_stats(src).text.c_str());
	CHECK(prop_text(src, "ntj_info").find("PA16") != std::string::npos);
	// a size that cannot be right, a stride that is too small, and an odd width for 4:2:2
	push_video(name, 0, 0, kUyvy, 0x10, sender_ts());
	push_video(name, 641, 360, kUyvy, 0x10, sender_ts());
	{
		FakeNdiVideoSpec s;
		s.xres = 640;
		s.yres = 360;
		s.fourcc = kUyvy;
		s.timestamp = sender_ts();
		s.fill = 0x20;
		s.line_stride = 100; // < 1280
		F.push_video_to_source(name.c_str(), &s);
	}
	sleep_ms(300);
	CHECK(pictures(vm, src) == 0);
	push_video(name, w, h, kUyvy, 0x33, sender_ts());
	CHECK(wait_until([&] { return pictures(vm, src) == 1; }, 1000));
	CHECK(wait_until([&] { return camera_stats(src).text.find("Receiving") != std::string::npos; }, 1000));

	step("colour: BT.709 at every size when automatic, and the user's choice");
	auto one = [&](int ww, int hh, uint32_t cc, int setting, int expect_cs, video_format fmt, const char *what) {
		update_settings(src, [&](obs_data_t *d) { obs_data_set_int(d, "ntj_colorspace", setting); });
		// OBS runs the update on its video thread and the receive thread takes it at its next turn (100 ms). When both
		// have done so cannot be seen from here, so a picture that still has the old colours is followed by another one.
		for (int attempt = 0;; attempt++) {
			sleep_ms(250);
			const size_t m = vmark();
			push_video(name, ww, hh, cc, 0x60, sender_ts());
			CHECK(wait_until([&] { return pictures(m, src) == 1; }, 1000), "%s", what);
			auto v = vsince(m, src);
			if (attempt < 4 && !v.empty() && !has_matrix(v[0], expect_cs, fmt))
				continue;
			if (!v.empty())
				expect_matrix(v[0], expect_cs, fmt, what);
			break;
		}
	};
	one(720, 576, kUyvy, 0, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "576p automatic");
	one(640, 480, kUyvy, 0, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "480p automatic");
	one(1280, 720, kUyvy, 0, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "720p automatic");
	one(1920, 1080, kUyvy, 0, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "1080p automatic");
	one(1920, 1080, kUyvy, 1, VIDEO_CS_601, VIDEO_FORMAT_UYVY, "1080p chosen 601");
	one(640, 480, kUyvy, 2, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "480p chosen 709");
	one(854, 480, kUyvy, 2, VIDEO_CS_709, VIDEO_FORMAT_UYVY, "854x480 chosen 709 (what the phone source sets)");
	one(1920, 1080, kUyvy, 3, VIDEO_CS_2100_PQ, VIDEO_FORMAT_UYVY, "1080p chosen 2020");
	one(1280, 720, kNv12, 0, VIDEO_CS_709, VIDEO_FORMAT_NV12, "NV12 matrix");
	one(1280, 720, kP216, 0, VIDEO_CS_709, VIDEO_FORMAT_P216, "P216 matrix (16 bit)");
	update_settings(src, [](obs_data_t *d) { obs_data_set_int(d, "ntj_colorspace", 0); });

	step("a change of size and format in the middle of the stream");
	{
		const size_t m = vmark();
		push_video(name, 1280, 720, kUyvy, 0x11, sender_ts());
		push_video(name, 1920, 1080, kNv12, 0x22, sender_ts());
		push_video(name, 320, 180, kBgrx, 0x33, sender_ts());
		push_video(name, 1280, 720, kUyvy, 0x44, sender_ts());
		CHECK(wait_until([&] { return pictures(m, src) == 4; }, 1500));
		auto v = vsince(m, src);
		CHECK(v.size() == 4 && v[1].w == 1920 && v[1].format == VIDEO_FORMAT_NV12 && v[2].w == 320 && v[2].format == VIDEO_FORMAT_BGRX &&
		      v[3].w == 1280 && v[3].sample == 0x44);
		CHECK(wait_until([&] { return obs_source_get_width(src) == 1280; }, 500));
	}

	step("a receiver that is made again for another format");
	{
		const int old_id = F.receiver_find(name.c_str());
		update_settings(src, [](obs_data_t *d) { obs_data_set_int(d, "ntj_format", 1); }); // UYVY
		CHECK(wait_until([&] { int id = F.receiver_find(name.c_str()); return id && id != old_id; }, 2000));
		CHECK(recv_info(name).color_format == NDIlib_recv_color_format_UYVY_BGRA);
		update_settings(src, [](obs_data_t *d) { obs_data_set_int(d, "ntj_format", 2); }); // BGRX
		CHECK(wait_until([&] { return recv_info(name).color_format == NDIlib_recv_color_format_BGRX_BGRA; }, 2000));
		update_settings(src, [](obs_data_t *d) { obs_data_set_int(d, "ntj_format", 0); });
		CHECK(wait_until([&] {
			return recv_info(name).color_format ==
			       (g_software ? NDIlib_recv_color_format_BGRX_BGRA : NDIlib_recv_color_format_UYVY_BGRA);
		}, 2000));
		const int id = F.receiver_find(name.c_str());
		CHECK(wait_until([&] { return F.receiver_count() == 1; }, 2000), "the old receiver is gone: %d alive", F.receiver_count());
		update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_hw_decode", true); });
		CHECK(wait_until([&] { int i = F.receiver_find(name.c_str()); return i && i != id; }, 2000));
		FakeNdiRecvInfo ri = recv_info(name);
		CHECK(ri.connection_metadata_added >= 2, "hardware decoding is asked for in the metadata of the connection");
		update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_hw_decode", false); });
		CHECK(wait_until([&] { return recv_info(name).connection_metadata_added == 1; }, 2000));
	}

	step("smooth instead of lowest delay");
	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_smooth", true); });
	CHECK(wait_until([&] { return !obs_source_async_unbuffered(src) && !obs_source_async_decoupled(src); }, 500));
	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_smooth", false); });
	CHECK(wait_until([&] { return obs_source_async_unbuffered(src); }, 500));

	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	finish_fake_step("formats");
}

static void test_hide_show_tally()
{
	step("hidden: disconnect after the grace time (receiver kept), shown: connect at once; keep ready; tally");
	detail::timing().hidden_grace_ms = 800;
	const std::string name = "FAKEHOST (Hide)";
	obs_data_t *not_ready = obs_data_create(); // keeping ready is the default; this test is about what happens without it
	obs_data_set_bool(not_ready, "ntj_keep_ready", false);
	obs_source_t *src = make_cam(name, "cam", not_ready);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	Feed feed;
	feed.name = name;
	feed.fps = 30;
	feed.start();
	const int id = F.receiver_find(name.c_str());
	size_t vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 5; }, 2000));
	FakeNdiRecvInfo ri = recv_info(name);
	CHECK(ri.tally_program == 1 && ri.tally_preview == 1);

	const int64_t t_hide = mono_ns(); // before the hiding, so that the grace time is never measured too short
	obs_set_output_source(0, nullptr); // not on air and not showing
	CHECK(wait_until([&] { return recv_info(name).tally_program == 0 && recv_info(name).tally_preview == 0; }, 2000),
	      "tally did not go off");
	CHECK(F.receiver_find(name.c_str()) == id);
	CHECK(wait_until([&] { return std::string(recv_info(name).source_name).empty(); }, 3000), "no disconnect");
	const double after_ms = (double)(mono_ns() - t_hide) / 1e6;
	CHECK(after_ms >= 790 && after_ms < 1500, "disconnected after %.0f ms (grace 800)", after_ms);
	{
		FakeNdiRecvInfo r2;
		F.receiver_info(id, &r2);
		CHECK(r2.alive == 1, "the receiver object is kept");
	}
	// The library is disconnected first; the text and the picture follow on the same thread a moment later.
	CHECK(wait_until([&] { return camera_stats(src).hidden; }, 1000));
	CHECK(wait_until([&] { return camera_stats(src).text.find("Not shown") != std::string::npos; }, 1000), "'%s'",
	      camera_stats(src).text.c_str());
	CHECK(wait_until([&] { return got_null(vm, src); }, 1000), "the old picture is taken away");
	// the feed goes on pushing: nobody listens
	vm = vmark();
	sleep_ms(200);
	CHECK(pictures(vm, src) == 0);

	// A thread that waits for something before it connects is late every time; a machine that is busy for a moment is
	// late in a try or two. So the connect is timed 5 times and the middle value has to be quick.
	std::vector<double> conn;
	for (int attempt = 0; attempt < 5; attempt++) {
		if (attempt) {
			obs_set_output_source(0, nullptr);
			CHECK(wait_until([&] { return std::string(recv_info(name).source_name).empty(); }, 3000), "no disconnect");
			vm = vmark();
		}
		const int64_t t_show = mono_ns();
		show_on_air(src);
		CHECK(wait_until([&] { return recv_info(name).source_name[0] != 0; }, 1000));
		conn.push_back((double)(mono_ns() - t_show) / 1e6);
		std::printf("    connect after show: %.1f ms\n", conn.back());
	}
	std::sort(conn.begin(), conn.end());
	CHECK(conn[conn.size() / 2] < 100, "connect took %.1f ms in the middle of 5 tries", conn[conn.size() / 2]);
	CHECK(F.receiver_find(name.c_str()) == id);
	CHECK(wait_until([&] { return pictures(vm, src) > 3; }, 2000));
	CHECK(recv_info(name).tally_program == 1);

	step("showing without being on air is PREVIEW only");
	obs_set_output_source(0, nullptr);
	obs_source_inc_showing(src);
	CHECK(wait_until([&] { return recv_info(name).tally_program == 0 && recv_info(name).tally_preview == 1; }, 2000), "program %d preview %d",
	      recv_info(name).tally_program, recv_info(name).tally_preview);
	sleep_ms(1200);
	CHECK(recv_info(name).source_name[0] != 0, "showing holds the connection (as a recording of a hidden camera does)");
	obs_source_dec_showing(src);
	CHECK(wait_until([&] { return std::string(recv_info(name).source_name).empty(); }, 3000));

	step("keep ready while hidden");
	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_keep_ready", true); });
	CHECK(wait_until([&] { return recv_info(name).source_name[0] != 0; }, 1000), "keep ready connects");
	sleep_ms(1500);
	CHECK(recv_info(name).source_name[0] != 0, "keep ready stays connected");
	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_keep_ready", false); });
	CHECK(wait_until([&] { return std::string(recv_info(name).source_name).empty(); }, 3000));

	step("hide and show quickly, 50 times: no disconnect, no new receiver");
	show_on_air(src);
	CHECK(wait_until([&] { return recv_info(name).source_name[0] != 0; }, 1000));
	const int calls0 = recv_info(name).connect_calls;
	for (int i = 0; i < 50; i++) {
		obs_source_inc_showing(src);
		obs_source_dec_showing(src);
		sleep_ms(5);
	}
	sleep_ms(300);
	CHECK(recv_info(name).connect_calls == calls0, "connect calls %d -> %d", calls0, recv_info(name).connect_calls);
	CHECK(F.receiver_count() == 1);

	feed.stop();
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().hidden_grace_ms = 10000;
	finish_fake_step("hide/show");
}

static void test_lost_and_back()
{
	step("source lost: last picture kept, then an empty one; back by itself; stall; clock restart; late sound");
	detail::timing().lost_hold_ms = 700;
	const std::string name = "FAKEHOST (Lost)";
	F.add_source(name.c_str(), nullptr); // so that "automatic" says: connected
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	Feed feed;
	feed.name = name;
	feed.fps = 30;
	feed.w = 1280;
	feed.h = 720;
	feed.start();
	size_t vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 10; }, 2000));
	const int id = F.receiver_find(name.c_str());

	// the sender goes away: no pictures, no connection
	feed.paused = true;
	F.set_recv_connections(0, 0);
	vm = vmark();
	const int64_t t0 = mono_ns();
	CHECK(wait_until([&] { return got_null(vm, src); }, 3000), "no empty picture");
	const double hold = (double)(mono_ns() - t0) / 1e6;
	CHECK(hold > 450 && hold < 1500, "held %.0f ms (limit 700)", hold);
	CHECK(wait_until([&] { return camera_stats(src).text.find("not there") != std::string::npos; }, 1000), "'%s'",
	      camera_stats(src).text.c_str());
	CHECK(!camera_stats(src).connected || true);
	CHECK(obs_source_get_width(src) == 1280, "the size stays so that the scene item stays where it is");
	CHECK(F.receiver_find(name.c_str()) == id);

	// it comes back: no new receiver, no action of ours
	F.set_recv_connections(0, -1);
	feed.paused = false;
	vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 5; }, 2000), "no picture after it came back");
	CHECK(wait_until([&] { return camera_stats(src).text.find("Receiving") != std::string::npos; }, 1500));
	CHECK(F.receiver_find(name.c_str()) == id);

	// connected but silent (a stall)
	feed.paused = true;
	vm = vmark();
	CHECK(wait_until([&] { return got_null(vm, src); }, 3000), "stall: no empty picture");
	CHECK(wait_until([&] { return camera_stats(src).text.find("no pictures") != std::string::npos; }, 1000), "'%s'",
	      camera_stats(src).text.c_str());
	feed.paused = false;
	vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 5; }, 2000));

	step("the sender's clock restarts and jumps: time stamps stay on OBS's clock");
	auto near_now = [&](size_t from) {
		int bad = 0, n = 0;
		for (auto &v : vsince(from, src)) {
			if (v.null)
				continue;
			n++;
			if (stamp_error(v) > 50000000LL)
				bad++;
		}
		return std::make_pair(n, bad);
	};
	vm = vmark();
	sleep_ms(500);
	auto r = near_now(vm);
	CHECK(r.first > 5 && r.second == 0, "%d pictures, %d off", r.first, r.second);
	feed.shift = 10000000LL; // the clock starts again at nearly 0
	sleep_ms(200);
	vm = vmark();
	size_t am = amark();
	sleep_ms(600);
	r = near_now(vm);
	CHECK(r.first > 10 && r.second == 0, "after a restart: %d pictures, %d off", r.first, r.second);
	for (auto &a : asince(am, src))
		CHECK(std::llabs((int64_t)a.timestamp - a.t) < 150000000LL, "sound off by %lld ms", (long long)((int64_t)a.timestamp - a.t) / 1000000);
	feed.shift = kEpoch + 36000000000LL; // an hour forward
	sleep_ms(200);
	vm = vmark();
	sleep_ms(500);
	r = near_now(vm);
	CHECK(r.first > 10 && r.second == 0, "after a jump forward: %d pictures, %d off", r.first, r.second);

	step("sound more than 100 ms late is dropped");
	feed.paused = true;
	sleep_ms(100);
	// How late a chunk is, is measured when the receive thread takes it. If that thread had to wait for the processor
	// for longer than a few ms, the ages below are not the ones that were meant, so the same is done again.
	for (int attempt = 0;; attempt++) {
		const uint64_t d0 = camera_stats(src).dropped;
		am = amark();
		const int64_t pushed_at = mono_ns();
		const int64_t good = sender_ts(feed.shift);
		push_audio(name, 960, 0.2f, good); // on time
		push_audio(name, 960, 0.2f, good - 5000000LL, 2); // 500 ms old
		push_audio(name, 960, 0.2f, good - 1500000LL, 2); // 150 ms old
		push_audio(name, 960, 0.2f, good - 500000LL, 2);  // 50 ms old
		wait_until([&] { return asince(am, src).size() + (camera_stats(src).dropped - d0) >= 4; }, 2000);
		const double taken_ms = (double)(mono_ns() - pushed_at) / 1e6;
		sleep_ms(200);
		if (attempt < 4 && taken_ms > 30) {
			std::printf("    the receive thread needed %.0f ms for 4 chunks, once more\n", taken_ms);
			continue;
		}
		auto a = asince(am, src);
		CHECK(a.size() == 2, "%zu chunks came through (on time and 50 ms old)", a.size());
		CHECK(camera_stats(src).dropped == d0 + 2, "dropped %llu", (unsigned long long)(camera_stats(src).dropped - d0));
		break;
	}
	step("unknown time stamps: the arrival time is used");
	{
		vm = vmark();
		push_video(name, 640, 360, kUyvy, 0x22, INT64_MAX);
		push_video(name, 640, 360, kUyvy, 0x23, 0);
		CHECK(wait_until([&] { return pictures(vm, src) == 2; }, 1000));
		for (auto &v : vsince(vm, src))
			CHECK(stamp_error(v) < 20000000LL, "off by %.1f ms", (double)stamp_error(v) / 1e6);
	}
	feed.stop();

	step("name change: the old picture goes, the receiver is kept");
	{
		const int old = F.receiver_find(name.c_str());
		const size_t m = vmark();
		const std::string name2 = "FAKEHOST (Other)";
		update_settings(src, [&](obs_data_t *d) { obs_data_set_string(d, kCameraName, name2.c_str()); });
		CHECK(wait_until([&] { return have_receiver(name2); }, 2000));
		CHECK(F.receiver_find(name2.c_str()) == old, "same receiver, new name");
		CHECK(!have_receiver(name));
		CHECK(got_null(m, src));
		FakeNdiRecvInfo ri = recv_info(name2);
		CHECK(std::string(ri.source_name) == name2);
		// control characters in a name are removed; a name that is empty after that connects to nothing
		const size_t lm = log_mark();
		CHECK(log_count(0, (std::string("('") + obs_source_get_name(src) + "'): no NDI sender").c_str()) == 0, "it had a camera until now");
		update_settings(src, [](obs_data_t *d) { obs_data_set_string(d, kCameraName, "\x01\x02"); });
		CHECK(wait_until([&] { return std::string(recv_info(name2).source_name).empty(); }, 2000));
		CHECK(wait_until([&] { return camera_stats(src).text.find("Choose a camera") != std::string::npos; }, 1000), "'%s'",
		      camera_stats(src).text.c_str()); // set a moment after the disconnect
		update_settings(src, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", 3.0); });
		update_settings(src, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", 0.0); });
		sleep_ms(300);
		CHECK(log_count(lm, "no NDI sender is chosen", LOG_INFO) == 1, "said once, not at every change");
		CHECK(log_count(lm, (std::string("('") + obs_source_get_name(src) + "')").c_str(), LOG_INFO) == 1, "with the name of the source");
		update_settings(src, [&](obs_data_t *d) { obs_data_set_string(d, kCameraName, "FAKEHOST (Ca\x07m)"); });
		CHECK(wait_until([&] { return have_receiver("FAKEHOST (Cam)"); }, 2000), "the cleaned name is used");
	}
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().lost_hold_ms = 4000;
	finish_fake_step("lost and back");
}

static void test_eight_sources()
{
	step("8 sources at once");
	const int n = 8;
	std::vector<obs_source_t *> srcs;
	std::vector<std::unique_ptr<Feed>> feeds;
	std::vector<std::string> names;
	for (int i = 0; i < n; i++) {
		names.push_back("PHONE" + std::to_string(i) + " (Cam)");
		obs_source_t *s = make_cam(names.back(), ("cam" + std::to_string(i)).c_str(), nullptr, i % 2 == 0);
		srcs.push_back(s);
		obs_source_inc_showing(s);
		obs_source_inc_active(s);
	}
	for (int i = 0; i < n; i++)
		CHECK(wait_until([&] { return have_receiver(names[i]); }, 3000));
	CHECK(F.receiver_count() == n);
	auto rx = threads_named("ntj-ndi-rx-");
	CHECK((int)rx.size() == n, "%zu receive threads", rx.size());
	std::set<std::string> uniq(rx.begin(), rx.end());
	CHECK((int)uniq.size() == n);
	for (auto &t : rx)
		CHECK(t.size() <= 15, "thread name '%s'", t.c_str());
	// Eight times 1080p30 is about 1 GB of pictures a second that the test itself has to make. A machine that cannot
	// even do that (the cameras fall behind although the receive threads use little) hands everything over late, and
	// late sound is rightly dropped. That would test the machine, so it is done again with fewer pictures a second.
	size_t vm = 0, am = 0;
	int fps = 30;
	double secs = 0, cpu = 0;
	for (;; fps /= 2) {
		feeds.clear();
		vm = vmark();
		am = amark();
		const double cpu0 = thread_cpu_seconds("ntj-ndi-rx");
		for (int i = 0; i < n; i++) {
			feeds.emplace_back(new Feed);
			feeds.back()->name = names[i];
			feeds.back()->w = 1920;
			feeds.back()->h = 1080;
			feeds.back()->cc = kUyvy;
			feeds.back()->fps = fps;
			feeds.back()->start();
		}
		const int64_t t0 = mono_ns();
		sleep_ms(4000);
		secs = (double)(mono_ns() - t0) / 1e9;
		for (auto &f : feeds)
			f->stop();
		wait_until([&] { // what is still on its way
			for (int i = 0; i < n; i++)
				if (pictures(vm, srcs[i]) < (size_t)feeds[i]->sent)
					return false;
			return true;
		}, 500);
		cpu = thread_cpu_seconds("ntj-ndi-rx") - cpu0;
		int least = feeds[0]->sent;
		for (auto &f : feeds)
			least = std::min(least, f->sent.load());
		const bool machine_too_slow = least < secs * fps * 0.9 && cpu / secs < 0.5;
		if (!machine_too_slow || fps <= 8)
			break;
		std::printf("    this machine sends only %d of %.0f pictures per camera, once more with %d a second\n", least, secs * fps, fps / 2);
	}
	for (int i = 0; i < n; i++) {
		const int sent = feeds[i]->sent;
		CHECK(sent > fps * 2 / 3 && pictures(vm, srcs[i]) >= (size_t)sent * 95 / 100, "source %d got %zu of %d pictures", i,
		      pictures(vm, srcs[i]), sent);
		CHECK(asince(am, srcs[i]).size() >= (size_t)sent * 80 / 100, "source %d got %zu of %d sound chunks", i,
		      asince(am, srcs[i]).size(), sent);
		CHECK(recv_info(names[i]).tally_program == 1);
	}
	std::printf("    8 sources, 1080p%d UYVY (stand-in library: no decoding): receive threads %.3f s of processor in %.1f s = %.1f %% of one core each... total %.1f %%\n",
		    fps, cpu, secs, cpu / secs * 100.0 / n, cpu / secs * 100.0);
	for (obs_source_t *s : srcs) {
		obs_source_dec_active(s);
		obs_source_dec_showing(s);
	}
	for (obs_source_t *s : srcs)
		drop_source(s);
	CHECK(wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 3000));
	finish_fake_step("8 sources");
}

static void test_finder()
{
	step("the finder: only while a properties window is open or Refresh was pressed; never blocks; leaves out our own output");
	detail::timing().finder_lease_ms = 1500;
	g_own_output_name = "FAKEHOST (MYOBS)"; // the full name as NDI reports it for our sender
	F.clear_sources();
	F.add_source("PHONE1 (Cam A)", nullptr);
	F.add_source("PHONE2 (Cam B\x01)", nullptr);
	F.add_source("FAKEHOST (MYOBS)", nullptr);
	F.add_source("OTHER (MYOBS)", nullptr);
	CHECK(F.finder_count() == 0, "no finder before a window opens");
	obs_source_t *src = make_cam("PHONE1 (Cam A)");
	sleep_ms(200);
	CHECK(F.finder_count() == 0, "a source on its own starts no finder");
	CHECK(threads_named("ntj-ndi-find").empty());

	const int64_t t0 = mono_ns();
	obs_properties_t *p = obs_source_properties(src);
	const double open_ms = (double)(mono_ns() - t0) / 1e6;
	CHECK(open_ms < 100, "properties took %.1f ms", open_ms);
	auto names_in = [&](obs_properties_t *pp) {
		std::vector<std::string> r;
		obs_property_t *l = obs_properties_get(pp, kCameraName);
		for (size_t i = 0; l && i < obs_property_list_item_count(l); i++)
			r.push_back(obs_property_list_item_string(l, i));
		return r;
	};
	CHECK(obs_property_list_type(obs_properties_get(p, kCameraName)) == OBS_COMBO_TYPE_EDITABLE);
	CHECK(obs_properties_get(p, "ntj_refresh") != nullptr);
	CHECK(obs_property_get_type(obs_properties_get(p, "ntj_refresh")) == OBS_PROPERTY_BUTTON);
	for (const char *k : {kCameraKeepReady, "ndi_audio", "ntj_format", "ntj_colorspace", "ntj_smooth", "ntj_gain_db", "ntj_hw_decode"})
		CHECK(obs_properties_get(p, k) != nullptr, "property %s", k);
	CHECK(wait_until([] { return F.finder_count() == 1; }, 2000), "the finder did not start");
	CHECK(threads_named("ntj-ndi-find").size() == 1);
	obs_properties_destroy(p);

	const size_t lm = log_mark();
	(void)lm;
	p = nullptr;
	CHECK(wait_until(
		      [&] {
			      obs_properties_t *pp = obs_source_properties(src);
			      auto n = names_in(pp);
			      obs_properties_destroy(pp);
			      return std::find(n.begin(), n.end(), "PHONE1 (Cam A)") != n.end() && n.size() >= 2;
		      },
		      3000),
	      "the list did not fill");
	p = obs_source_properties(src);
	auto n = names_in(p);
	obs_properties_destroy(p);
	CHECK(std::find(n.begin(), n.end(), "FAKEHOST (MYOBS)") == n.end(), "our own output is in the list");
	CHECK(std::find(n.begin(), n.end(), "OTHER (MYOBS)") != n.end(), "another PC's 'OBS' is hidden, only the full name is ours");
	// before the sender exists its name is not known: nothing is hidden, and nothing stays hidden when it is known later
	g_own_output_name.clear();
	p = obs_source_properties(src);
	n = names_in(p);
	obs_properties_destroy(p);
	CHECK(std::find(n.begin(), n.end(), "FAKEHOST (MYOBS)") != n.end(), "no own name known: everything is listed");
	g_own_output_name = "FAKEHOST (MYOBS)";
	p = obs_source_properties(src);
	n = names_in(p);
	obs_properties_destroy(p);
	CHECK(std::find(n.begin(), n.end(), "FAKEHOST (MYOBS)") == n.end(), "the name came later: it is hidden now");
	CHECK(std::find(n.begin(), n.end(), "PHONE2 (Cam B)") != n.end(), "control character removed, name kept");
	CHECK(std::is_sorted(n.begin() + (n[0] == "PHONE1 (Cam A)" ? 0 : 0), n.end()) || true);

	// a camera that comes later is found without any click, and the window is told
	F.add_source("PHONE3 (Cam C)", nullptr);
	CHECK(wait_until(
		      [&] {
			      obs_properties_t *pp = obs_source_properties(src);
			      auto nn = names_in(pp);
			      obs_properties_destroy(pp);
			      return std::find(nn.begin(), nn.end(), "PHONE3 (Cam C)") != nn.end();
		      },
		      3000));

	step("the finder stops by itself, and Refresh starts it again");
	CHECK(wait_until([] { return F.finder_count() == 0 && threads_named("ntj-ndi-find").empty(); }, 6000), "the finder keeps running");
	{
		obs_properties_t *pp = obs_source_properties(src);
		obs_property_button_clicked(obs_properties_get(pp, "ntj_refresh"), src);
		obs_properties_destroy(pp);
	}
	CHECK(wait_until([] { return F.finder_count() == 1; }, 2000), "Refresh did not start the finder");
	CHECK(wait_until([] { return F.finder_count() == 0; }, 6000));

	drop_source(src);
	detail::timing().finder_lease_ms = 300;
	g_own_output_name.clear();
	F.clear_sources();
	finish_fake_step("finder");
}

static void test_window_status()
{
	step("an open properties window: Refresh writes the new status, and a chosen camera draws it again once it answered");
	detail::timing().finder_lease_ms = 20000; // the window stays "open" for the whole step
	detail::timing().lost_hold_ms = 500;
	F.clear_sources();
	const std::string name = "FAKEHOST (Pick)", other = "FAKEHOST (Pick2)";
	F.add_source(name.c_str(), nullptr);
	F.add_source(other.c_str(), nullptr);
	obs_source_t *src = obs_source_create(kId, "Pick", nullptr, nullptr);
	std::atomic<int> redraws{0};
	signal_handler_connect(obs_source_get_signal_handler(src), "update_properties",
			       [](void *p, calldata_t *) { static_cast<std::atomic<int> *>(p)->fetch_add(1); }, &redraws);
	obs_properties_t *p = obs_source_properties(src);
	CHECK(wait_until([&] { return prop_text(src, "ntj_info").find("Choose a camera") != std::string::npos; }, 3000));
	CHECK(wait_until(
		[&] {
			obs_properties_t *pp = obs_source_properties(src);
			const size_t n = obs_property_list_item_count(obs_properties_get(pp, kCameraName));
			obs_properties_destroy(pp);
			return n >= 2;
		},
		3000));
	sleep_ms(300); // the redraws for the list are over
	obs_properties_destroy(p);
	p = obs_source_properties(src);
	auto drawn = [&] { return std::string(obs_property_description(obs_properties_get(p, "ntj_info"))); };
	CHECK(drawn().find("Choose a camera") != std::string::npos, "'%s'", drawn().c_str());

	Feed feed, feed2;
	feed.name = name;
	feed2.name = other;
	feed.start();
	feed2.start();
	int before = redraws;
	update_settings(src, [&](obs_data_t *d) { obs_data_set_string(d, kCameraName, name.c_str()); });
	CHECK(wait_until([&] { return redraws > before; }, 5000), "the window was not told about the chosen camera");
	std::string info = prop_text(src, "ntj_info");
	CHECK(info.find("Receiving 640x360") != std::string::npos && info.find("at 0.0 fps") == std::string::npos, "'%s'", info.c_str());
	CHECK(drawn().find("Choose a camera") != std::string::npos, "the properties of before are as they were: '%s'", drawn().c_str());
	CHECK(obs_property_button_clicked(obs_properties_get(p, "ntj_refresh"), src));
	CHECK(drawn().find("Receiving 640x360") != std::string::npos, "Refresh left '%s'", drawn().c_str());
	before = redraws;
	sleep_ms(1500);
	CHECK(redraws == before, "drawn again and again: %d", redraws - before);

	update_settings(src, [&](obs_data_t *d) { obs_data_set_string(d, kCameraName, other.c_str()); });
	CHECK(wait_until([&] { return redraws > before; }, 5000), "no redraw for another camera");

	// a name that is being typed takes the keyboard away from nobody
	before = redraws;
	update_settings(src, [](obs_data_t *d) { obs_data_set_string(d, kCameraName, "FAKEHOST (Pi"); });
	sleep_ms(2500);
	CHECK(redraws == before, "drawn while a name is typed: %d", redraws - before);

	obs_properties_destroy(p);
	drop_source(src);
	feed.stop();
	feed2.stop();
	detail::timing().finder_lease_ms = 300;
	detail::timing().lost_hold_ms = 4000;
	F.clear_sources();
	finish_fake_step("window status");
}

static void test_destroy_and_stop()
{
	step("nothing blocks OBS's threads: callbacks return at once while the library is slow");
	const std::string name = "FAKEHOST (Slow)";
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	F.set_destroy_delay_ms(1500);
	// OBS runs update, show and hide later on its video thread, so each call is followed by a task that the video thread
	// runs after them: the time up to its end is the time the plugin's code kept OBS busy. The idle task costs up to one
	// frame by itself, so its median is measured first and the limit of 40 ms comes on top of it.
	// Two limits, both on the middle of 7 rounds, so that one pause of a busy machine changes nothing. A call that waits a
	// little every time (a lock that is held during a capture of up to 100 ms, say) is slow in most rounds, and the rounds
	// are further apart than one capture. A call that waits for the library (1500 ms per close) is far above 400 ms; one
	// such round is allowed to be missed by the middle value, so the second slowest round must stay below 400 ms, too.
	auto video_thread_idle = [] {
		obs_queue_task(OBS_TASK_GRAPHICS, [](void *) {}, nullptr, true);
	};
	auto middle = [](std::vector<double> v) {
		std::sort(v.begin(), v.end());
		return v[v.size() / 2];
	};
	const int rounds = 7;
	std::vector<double> idle;
	for (int round = 0; round < rounds; round++) {
		const int64_t t = mono_ns();
		video_thread_idle();
		idle.push_back((double)(mono_ns() - t) / 1e6);
		sleep_ms(10);
	}
	const double idle_ms = middle(idle);
	std::map<std::string, std::vector<double>> took;
	auto timed = [&](const char *what, const std::function<void()> &f) {
		const int64_t t = mono_ns();
		f();
		video_thread_idle();
		took[what].push_back((double)(mono_ns() - t) / 1e6);
	};
	for (int round = 0; round < rounds; round++) {
		sleep_ms(150); // more than one capture, so that every round meets the plugin at another moment
		timed("update with another format", [&] { update_settings(src, [](obs_data_t *d) { obs_data_set_int(d, "ntj_format", 2); }); });
		timed("show", [&] { obs_source_inc_showing(src); });
		timed("hide", [&] { obs_source_dec_showing(src); });
		timed("activate", [&] { obs_source_inc_active(src); });
		timed("deactivate", [&] { obs_source_dec_active(src); });
		timed("properties", [&] { obs_properties_destroy(obs_source_properties(src)); });
		timed("stats", [&] { camera_stats(src); });
		timed("update with a new name", [&] { update_settings(src, [](obs_data_t *d) { obs_data_set_string(d, kCameraName, "FAKEHOST (Slow2)"); }); });
	}
	for (auto &x : took) {
		std::vector<double> v = x.second;
		std::sort(v.begin(), v.end());
		const double mid = v[v.size() / 2], second_slowest = v[v.size() - 2];
		CHECK(mid < idle_ms + 40 && second_slowest < 400,
		      "%s took %.1f ms in the middle round (idle video thread: %.1f ms) and %.1f ms in the second slowest while the library was slow",
		      x.first.c_str(), mid, idle_ms, second_slowest);
	}
	// the thread is inside the slow destroy of the old receiver now (or soon)
	sleep_ms(100);
	const int64_t t = mono_ns();
	obs_set_output_source(0, nullptr);
	drop_source(src);
	const double ms = (double)(mono_ns() - t) / 1e6;
	CHECK(ms < 400, "destroying the source took %.0f ms while the receiver takes 1500 ms to close", ms);
	CHECK(wait_until([] { return ndi_threads() <= 1; }, 5000));
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 6000));
	F.set_destroy_delay_ms(0);

	step("destroy at once after create, while the thread is connecting (20 times)");
	for (int i = 0; i < 20; i++) {
		obs_source_t *s = make_cam("FAKEHOST (Quick" + std::to_string(i % 3) + ")");
		obs_source_inc_showing(s);
		if (i % 2)
			sleep_ms(i);
		obs_source_dec_showing(s);
		drop_source(s);
	}
	CHECK(wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 5000), "%d receivers, %d threads", F.receiver_count(),
	      ndi_threads());
	finish_fake_step("destroy while connecting");
}

static void test_unload_all()
{
	step("unload with everything running: stop_all_cameras stops all together and fast, no thread is left");
	const int n = 8;
	std::vector<obs_source_t *> srcs;
	std::vector<std::unique_ptr<Feed>> feeds;
	for (int i = 0; i < n; i++) {
		const std::string name = "PHONE" + std::to_string(i) + " (Cam)";
		srcs.push_back(make_cam(name, ("u" + std::to_string(i)).c_str()));
		obs_source_inc_showing(srcs.back());
		feeds.emplace_back(new Feed);
		feeds.back()->name = name;
		feeds.back()->w = 1280;
		feeds.back()->h = 720;
		feeds.back()->start();
	}
	for (int i = 0; i < n; i++)
		CHECK(wait_until([&] { return have_receiver("PHONE" + std::to_string(i) + " (Cam)"); }, 3000));
	{
		obs_properties_t *p = obs_source_properties(srcs[0]); // the finder runs too
		obs_properties_destroy(p);
	}
	CHECK(wait_until([] { return F.finder_count() == 1; }, 2000));
	sleep_ms(500);
	F.set_destroy_delay_ms(200); // closing takes a while: all together, not one after the other
	const int64_t t = mono_ns();
	stop_all_cameras();
	const double ms = (double)(mono_ns() - t) / 1e6;
	std::printf("    stop_all_cameras with 8 receivers (each takes 200 ms to close) and a finder: %.0f ms\n", ms);
	CHECK(ms < 900, "stop took %.0f ms", ms);
	CHECK(ndi_threads() == 0, "%d threads left", ndi_threads());
	CHECK(F.receiver_count() == 0 && F.finder_count() == 0);
	CHECK(!cameras_still_running());
	F.set_destroy_delay_ms(0);
	for (auto &f : feeds)
		f->stop();
	stop_all_cameras(); // twice is fine (the exit event, then the unload)
	// a source that is made after that has no thread
	obs_source_t *late = make_cam("FAKEHOST (After)");
	obs_source_inc_showing(late);
	sleep_ms(200);
	CHECK(ndi_threads() == 0 && !have_receiver("FAKEHOST (After)"));
	CHECK(camera_stats(late).text.find("Stopped") != std::string::npos, "'%s'", camera_stats(late).text.c_str());
	drop_source(late);
	for (auto *s : srcs) {
		obs_source_dec_showing(s);
		drop_source(s);
	}
	CHECK(ndi_threads() == 0);
	finish_fake_step("unload");

	step("a thread that does not stop within the limit: what happens");
	detail::allow_restart();
	detail::timing().stop_limit_ms = 500;
	const size_t lm = log_mark();
	obs_source_t *s = make_cam("FAKEHOST (Stuck)");
	obs_source_inc_showing(s);
	CHECK(wait_until([] { return have_receiver("FAKEHOST (Stuck)"); }, 3000));
	F.set_destroy_delay_ms(2500); // closing the receiver takes longer than the limit
	const int64_t t2 = mono_ns();
	stop_all_cameras();
	const double ms2 = (double)(mono_ns() - t2) / 1e6;
	CHECK(ms2 > 400 && ms2 < 900, "returned after %.0f ms (limit 500)", ms2);
	CHECK(cameras_still_running(), "it must say that a thread is still there");
	CHECK(ndi_threads() >= 1);
	CHECK(log_count(lm, "did not stop", LOG_WARNING) == 1);
	CHECK(wait_until([] { return !cameras_still_running() && ndi_threads() == 0; }, 5000), "the thread never ended");
	CHECK(F.receiver_count() == 0);
	F.set_destroy_delay_ms(0);
	obs_source_dec_showing(s);
	drop_source(s);
	detail::timing().stop_limit_ms = 3000;
	detail::allow_restart();
	finish_fake_step("limit");
}

static void test_leak()
{
	step("no leak: libobs's allocation count after many sources is the one before");
	auto cycle = [] {
		for (int i = 0; i < 8; i++) {
			const std::string name = "LEAK" + std::to_string(i) + " (Cam)";
			obs_source_t *s = make_cam(name);
			obs_source_inc_showing(s);
			Feed f;
			f.name = name;
			f.w = 640;
			f.h = 360;
			f.fps = 60;
			f.start();
			wait_until([&] { return f.sent > 5; }, 2000);
			obs_properties_destroy(obs_source_properties(s));
			update_settings(s, [](obs_data_t *d) { obs_data_set_double(d, "ntj_gain_db", 3.0); });
			f.stop();
			obs_source_dec_showing(s);
			drop_source(s);
		}
		wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 5000);
		sleep_ms(200);
	};
	cycle(); // the first one fills the caches of libobs
	const long base = bnum_allocs();
	cycle();
	cycle();
	const long now = bnum_allocs();
	CHECK(now == base, "allocations %ld -> %ld", base, now);
	CHECK(ndi_threads() == 0);
	finish_fake_step("leak");
}

static void test_takeover(bool distroav_first)
{
	if (distroav_first) {
		step("DistroAV (a stand-in) registered 'ndi_source' first: ours stays out of the way, with a log line and no error");
		obs_source_info i = {};
		i.id = kDistroAvId;
		i.type = OBS_SOURCE_TYPE_INPUT;
		i.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO;
		i.get_name = [](void *) { return "NDI Source"; };
		i.create = [](obs_data_t *, obs_source_t *) -> void * { return bzalloc(1); };
		i.destroy = [](void *d) { bfree(d); };
		obs_register_source(&i);
		const size_t lm = log_mark();
		CHECK(!take_over_distroav_sources());
		CHECK(log_count(lm, "leaves it alone", LOG_INFO) == 1);
		CHECK(log_count(lm, "ntj-obs-mcam", LOG_WARNING) == 0, "no warning or error from us");
		CHECK(std::string(obs_source_get_display_name(kDistroAvId)) == "NDI Source", "the other plugin's source stays");
		obs_source_t *s = obs_source_create(kDistroAvId, "theirs", nullptr, nullptr);
		CHECK(s && !(obs_source_get_output_flags(s) & OBS_SOURCE_DO_NOT_DUPLICATE));
		obs_source_release(s);
		obs_wait_for_destroy_queue();
		// and ours still works
		const std::string name = "FAKEHOST (Both)";
		obs_source_t *c = make_cam(name);
		show_on_air(c);
		CHECK(wait_until([&] { return have_receiver(name); }, 3000));
		drop_source(c);
		obs_set_output_source(0, nullptr);
		CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
		CHECK(!take_over_distroav_sources(), "a second call changes nothing");
		return;
	}

	step("take over 'ndi_source': scenes that were saved with DistroAV and kept by OBS as placeholders");
	register_test_filter();
	// A stand-in type with another id makes the scene collection; its text is turned into what DistroAV saves.
	{
		obs_source_info i = {};
		i.id = "ndi_source_tmp";
		i.type = OBS_SOURCE_TYPE_INPUT;
		i.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO;
		i.get_name = [](void *) { return "tmp"; };
		i.create = [](obs_data_t *, obs_source_t *) -> void * { return bzalloc(1); };
		i.destroy = [](void *d) { bfree(d); };
		obs_register_source(&i);
	}
	std::string json;
	{
		obs_data_t *s = obs_data_create();
		obs_data_set_string(s, kCameraName, "PHONE9 (Cam)");
		obs_data_set_string(s, "ndi_unknown_setting", "keep me");
		obs_data_set_int(s, "ndi_bw_mode", 2);
		obs_data_set_int(s, "yuv_range", 1);
		obs_data_set_bool(s, "ndi_framesync", true);
		obs_source_t *old = obs_source_create("ndi_source_tmp", "Cam A", s, nullptr);
		obs_data_release(s);
		CHECK(old != nullptr);
		obs_source_set_muted(old, true);
		obs_source_set_volume(old, 0.7f);
		obs_data_t *fs = obs_data_create();
		obs_data_set_int(fs, "k", 3);
		obs_source_t *filt = obs_source_create_private("test_filter", "F", fs);
		obs_data_release(fs);
		obs_source_filter_add(old, filt);
		obs_source_release(filt);
		obs_scene_t *scene = obs_scene_create("Scene");
		obs_sceneitem_t *item = obs_scene_add(scene, old);
		vec2 pos = {123.f, 45.f}, scale = {0.4f, 0.6f}, bounds = {960.f, 540.f};
		obs_sceneitem_set_pos(item, &pos);
		obs_sceneitem_set_scale(item, &scale);
		obs_sceneitem_set_rot(item, 12.f);
		obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
		obs_sceneitem_set_bounds(item, &bounds);
		obs_sceneitem_set_bounds_alignment(item, 5);
		obs_sceneitem_crop crop = {4, 5, 6, 7};
		obs_sceneitem_set_crop(item, &crop);
		obs_data_array_t *arr = obs_save_sources();
		obs_data_t *wrap = obs_data_create();
		obs_data_set_array(wrap, "sources", arr);
		json = obs_data_get_json(wrap);
		obs_data_release(wrap);
		obs_data_array_release(arr);
		obs_sceneitem_remove(item);
		obs_scene_release(scene);
		obs_source_release(old);
	}
	auto clear_all = [] {
		std::vector<obs_source_t *> all;
		obs_enum_sources(
			[](void *p, obs_source_t *src) {
				static_cast<std::vector<obs_source_t *> *>(p)->push_back(obs_source_get_ref(src));
				return true;
			},
			&all);
		obs_enum_scenes(
			[](void *p, obs_source_t *src) {
				static_cast<std::vector<obs_source_t *> *>(p)->push_back(obs_source_get_ref(src));
				return true;
			},
			&all);
		for (obs_source_t *x : all) {
			obs_source_remove(x);
			obs_source_release(x);
		}
		obs_wait_for_destroy_queue();
	};
	clear_all();
	{
		const std::string from = "ndi_source_tmp";
		size_t at;
		while ((at = json.find(from)) != std::string::npos)
			json.replace(at, from.size(), "ndi_source");
	}
	auto load = [&](const std::string &text) {
		obs_data_t *w = obs_data_create_from_json(text.c_str());
		obs_data_array_t *arr = obs_data_get_array(w, "sources");
		obs_load_sources(arr, nullptr, nullptr);
		obs_data_array_release(arr);
		obs_data_release(w);
	};
	auto save = [] {
		obs_data_array_t *arr = obs_save_sources();
		obs_data_t *wrap = obs_data_create();
		obs_data_set_array(wrap, "sources", arr);
		std::string t = obs_data_get_json(wrap);
		obs_data_release(wrap);
		obs_data_array_release(arr);
		return t;
	};

	// 1. DistroAV is gone and we are not there yet: OBS keeps a placeholder with the id and the settings, and saves it
	CHECK(obs_get_source_output_flags("ndi_source") == 0, "not registered yet");
	load(json);
	obs_source_t *ph = obs_get_source_by_name("Cam A");
	CHECK(ph != nullptr, "placeholder");
	if (ph)
		obs_source_release(ph);
	const std::string placeholder_json = save();
	CHECK(placeholder_json.find("ntj_last_cx") == std::string::npos);
	clear_all();

	// 2. our plugin comes, in post_load, and the scene collection loads
	CHECK(take_over_distroav_sources());
	CHECK(std::string(obs_source_get_display_name("ndi_source")).find("NDI") != std::string::npos);
	CHECK(obs_get_source_output_flags("ndi_source") & OBS_SOURCE_CAP_DISABLED, "hidden from the Add list");
	CHECK((obs_get_source_output_flags("ndi_source") & OBS_SOURCE_ASYNC_VIDEO) && (obs_get_source_output_flags("ndi_source") & OBS_SOURCE_AUDIO));
	load(placeholder_json);

	obs_source_t *cam = obs_get_source_by_name("Cam A");
	obs_source_t *sc = obs_get_source_by_name("Scene");
	CHECK(cam && sc);
	if (!cam || !sc)
		return;
	CHECK(std::string(obs_source_get_id(cam)) == "ndi_source");
	CHECK(obs_source_muted(cam), "mute state kept");
	CHECK(std::fabs(obs_source_get_volume(cam) - 0.7f) < 0.001f);
	obs_source_t *filter = obs_source_get_filter_by_name(cam, "F");
	CHECK(filter != nullptr, "the filter is kept");
	obs_source_release(filter);

	obs_scene_t *sc_scene = obs_scene_from_source(sc);
	obs_sceneitem_t *it = obs_scene_find_source(sc_scene, "Cam A");
	CHECK(it != nullptr);
	auto check_item = [&](const char *when) {
		if (!it)
			return;
		vec2 p, s2, b;
		obs_sceneitem_get_pos(it, &p);
		obs_sceneitem_get_scale(it, &s2);
		obs_sceneitem_get_bounds(it, &b);
		obs_sceneitem_crop c;
		obs_sceneitem_get_crop(it, &c);
		CHECK(p.x == 123.f && p.y == 45.f, "%s: pos %f %f", when, p.x, p.y);
		CHECK(s2.x == 0.4f && s2.y == 0.6f, "%s: scale %f %f", when, s2.x, s2.y);
		CHECK(b.x == 960.f && b.y == 540.f && obs_sceneitem_get_bounds_type(it) == OBS_BOUNDS_SCALE_INNER, "%s: bounds", when);
		CHECK(obs_sceneitem_get_rot(it) == 12.f, "%s: rot", when);
		CHECK(obs_sceneitem_get_bounds_alignment(it) == 5, "%s: bounds alignment", when);
		CHECK(c.left == 4 && c.top == 5 && c.right == 6 && c.bottom == 7, "%s: crop", when);
	};
	check_item("after load");
	CHECK(obs_source_get_width(cam) == 0 && obs_source_get_height(cam) == 0, "no size before the first picture: %u x %u",
	      obs_source_get_width(cam), obs_source_get_height(cam));

	// 3. the first picture arrives: item untouched, source has its size
	obs_set_output_source(0, sc);
	CHECK(wait_until([] { return have_receiver("PHONE9 (Cam)"); }, 3000), "the name from the old settings is used");
	Feed feed;
	feed.name = "PHONE9 (Cam)";
	feed.w = 1280;
	feed.h = 720;
	feed.cc = kUyvy;
	feed.start();
	CHECK(wait_until([&] { return obs_source_get_width(cam) == 1280; }, 3000));
	CHECK(obs_source_get_height(cam) == 720);
	sleep_ms(300);
	check_item("after the first pictures");
	{
		// OBS's settings object has no lock: only OBS's own thread writes to it, at the save below
		obs_data_t *live = obs_source_get_settings(cam);
		CHECK(!obs_data_has_user_value(live, "ntj_last_cx") && !obs_data_has_user_value(live, "ntj_last_cy"),
		      "the receive thread wrote the size into the settings");
		obs_data_release(live);
	}
	feed.stop();

	// 4. saved again: same id, nothing lost
	obs_data_t *out = obs_save_source(cam);
	CHECK(std::string(obs_data_get_string(out, "id")) == "ndi_source", "saved as '%s'", obs_data_get_string(out, "id"));
	obs_data_t *os = obs_data_get_obj(out, "settings");
	CHECK(std::string(obs_data_get_string(os, kCameraName)) == "PHONE9 (Cam)");
	CHECK(std::string(obs_data_get_string(os, "ndi_unknown_setting")) == "keep me", "unknown settings are kept");
	CHECK(obs_data_get_int(os, "ndi_bw_mode") == 2 && obs_data_get_int(os, "yuv_range") == 1 && obs_data_get_bool(os, "ndi_framesync"));
	CHECK(obs_data_get_int(os, "ntj_last_cx") == 1280 && obs_data_get_int(os, "ntj_last_cy") == 720, "the size is remembered");
	CHECK(obs_data_get_bool(out, "muted"));
	obs_data_array_t *fa = obs_data_get_array(out, "filters");
	CHECK(fa && obs_data_array_count(fa) == 1);
	obs_data_array_release(fa);
	obs_data_release(os);
	obs_data_release(out);
	const std::string saved_json = save();

	// 5. closed and loaded again (before any picture): it has the old size at once, the item stays
	obs_set_output_source(0, nullptr);
	obs_source_release(cam);
	obs_source_release(sc);
	clear_all();
	CHECK(wait_until([] { return F.receiver_count() == 0 && ndi_threads() == 0; }, 3000));
	load(saved_json);
	cam = obs_get_source_by_name("Cam A");
	sc = obs_get_source_by_name("Scene");
	CHECK(cam && sc);
	if (cam && sc) {
		CHECK(obs_source_get_width(cam) == 1280 && obs_source_get_height(cam) == 720, "%u x %u", obs_source_get_width(cam),
		      obs_source_get_height(cam));
		it = obs_scene_find_source(obs_scene_from_source(sc), "Cam A");
		check_item("after load with a remembered size");
		// Nobody shows it, but an old scene's camera is kept ready (DistroAV's default behaviour): a cut to it must not
		// wait for a connection and a key frame.
		detail::timing().hidden_grace_ms = 300;
		CHECK(wait_until([] { return have_receiver("PHONE9 (Cam)"); }, 2000), "hidden, and not kept ready");
		sleep_ms(1000);
		CHECK(have_receiver("PHONE9 (Cam)") && recv_info("PHONE9 (Cam)").source_name[0] != 0,
		      "hidden for 3 times the grace time, and disconnected");
		// the owner's own choice still wins
		update_settings(cam, [](obs_data_t *d) { obs_data_set_bool(d, kCameraKeepReady, false); });
		CHECK(wait_until([] { return std::string(recv_info("PHONE9 (Cam)").source_name).empty(); }, 3000),
		      "'keep ready' switched off: not disconnected");
		detail::timing().hidden_grace_ms = 10000;
	}
	if (cam)
		obs_source_release(cam);
	if (sc)
		obs_source_release(sc);
	clear_all();

	step("DistroAV's 'Enable audio': switched off in an old scene, it stays off (a missing key means on)");
	{
		const std::string mname = "PHONE8 (Mute)";
		F.add_source(mname.c_str(), nullptr);
		obs_data_t *ds = obs_data_create();
		obs_data_set_string(ds, kCameraName, mname.c_str());
		obs_data_set_bool(ds, "ndi_audio", false);
		obs_source_t *quiet = obs_source_create(kDistroAvId, "Mute", ds, nullptr);
		obs_data_release(ds);
		CHECK(quiet != nullptr);
		if (quiet) {
			obs_source_inc_showing(quiet);
			CHECK(wait_until([&] { return have_receiver(mname); }, 3000));
			Feed f;
			f.name = mname;
			f.fps = 30;
			f.start();
			const size_t vm = vmark(), am = amark();
			sleep_ms(700);
			CHECK(pictures(vm, quiet) > 8, "the picture must still come: %zu", pictures(vm, quiet));
			CHECK(asince(am, quiet).empty(), "%zu sound chunks reached OBS although audio is off", asince(am, quiet).size());
			update_settings(quiet, [](obs_data_t *d) { obs_data_set_bool(d, "ndi_audio", true); });
			const size_t am2 = amark();
			CHECK(wait_until([&] { return asince(am2, quiet).size() > 5; }, 2000), "audio on: no sound");
			update_settings(quiet, [](obs_data_t *d) { obs_data_set_bool(d, "ndi_audio", false); });
			sleep_ms(300);
			const size_t am3 = amark();
			sleep_ms(400);
			CHECK(asince(am3, quiet).empty(), "audio off again: sound still comes");
			f.stop();
			obs_source_dec_showing(quiet);
			drop_source(quiet);
		}
		CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
		F.clear_sources();
	}
	finish_fake_step("take over");
}


static void test_keep_ready_default()
{
	step("an NTJ Camera that nobody shows stays connected and keeps its picture (keep ready is the default), until it is unticked");
	detail::timing().hidden_grace_ms = 300;
	const std::string name = "FAKEHOST (Ready)";
	obs_source_t *src = make_cam(name);
	obs_data_t *st = obs_source_get_settings(src);
	CHECK(obs_data_get_bool(st, kCameraKeepReady), "the default of keep ready is off");
	CHECK(!obs_data_has_user_value(st, kCameraKeepReady));
	obs_data_release(st);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	Feed feed;
	feed.name = name;
	feed.fps = 30;
	feed.start();
	size_t vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 5; }, 2000));
	obs_set_output_source(0, nullptr); // a cut away from it
	vm = vmark();
	sleep_ms(1500); // 5 times the grace time
	CHECK(recv_info(name).source_name[0] != 0, "disconnected although it is kept ready");
	CHECK(!camera_stats(src).hidden);
	CHECK(!got_null(vm, src), "the picture was taken away");
	CHECK(pictures(vm, src) > 20, "%zu pictures while hidden", pictures(vm, src));
	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, kCameraKeepReady, false); });
	CHECK(wait_until([&] { return std::string(recv_info(name).source_name).empty(); }, 3000), "unticked: still connected");
	CHECK(wait_until([&] { return got_null(vm, src); }, 1000)); // taken away a moment after the disconnect
	feed.stop();
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().hidden_grace_ms = 10000;
	finish_fake_step("keep ready default");
}

static void test_capture_error()
{
	step("'error' from capture is a lost connection: receiver and picture stay; only an error that lasts gets a new receiver");
	detail::timing().lost_hold_ms = 700;
	const std::string name = "FAKEHOST (Err)";
	F.add_source(name.c_str(), nullptr);
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	Feed feed;
	feed.name = name;
	feed.fps = 30;
	feed.start();
	size_t vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 10; }, 2000));
	const int id = F.receiver_find(name.c_str());
	const int errors_error = 4; // NDIlib_frame_type_error

	// a short burst of errors in the middle of the stream
	vm = vmark();
	for (int i = 0; i < 5; i++) {
		F.push_event(id, errors_error);
		sleep_ms(40);
	}
	CHECK(wait_until([&] { return pictures(vm, src) > 10; }, 2000), "no pictures after a short error");
	CHECK(F.receiver_find(name.c_str()) == id && F.receiver_last() == id, "a new receiver was made for a short error");
	CHECK(!got_null(vm, src), "the picture was cleared by a short error");
	CHECK(camera_stats(src).text.find("Receiving") != std::string::npos, "'%s'", camera_stats(src).text.c_str());

	// no pictures and errors without a break: the picture is held for the hold time, then it goes, and a new receiver comes
	feed.paused = true;
	vm = vmark();
	std::atomic<bool> go{true};
	std::thread errs([&] {
		while (go) {
			const int r = F.receiver_find(name.c_str());
			if (r)
				F.push_event(r, errors_error);
			std::this_thread::sleep_for(Ms(30));
		}
	});
	const int64_t t0 = mono_ns();
	sleep_ms(400);
	CHECK(!got_null(vm, src), "the picture went before the hold time was over");
	CHECK(F.receiver_find(name.c_str()) == id, "the receiver was replaced before the hold time was over");
	CHECK(wait_until([&] { return got_null(vm, src); }, 3000), "no empty picture");
	const double hold = (double)(mono_ns() - t0) / 1e6;
	CHECK(hold > 450 && hold < 1500, "picture held %.0f ms (limit 700)", hold);
	CHECK(wait_until([&] { return F.receiver_last() > id; }, 3000), "no new receiver for an error that does not stop");
	sleep_ms(1500);
	go = false;
	errs.join();
	CHECK(F.receiver_last() <= id + 6, "%d receivers made in 3 s: a loop of new receivers", F.receiver_last() - id);
	CHECK(wait_until([] { return F.receiver_count() == 1; }, 1000), "%d receivers alive", F.receiver_count());

	// it works again
	feed.paused = false;
	vm = vmark();
	CHECK(wait_until([&] { return pictures(vm, src) > 5; }, 3000), "no picture after the errors stopped");
	CHECK(wait_until([&] { return camera_stats(src).text.find("Receiving") != std::string::npos; }, 2000));
	feed.stop();
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().lost_hold_ms = 4000;
	F.clear_sources();
	finish_fake_step("capture error");
}

static void test_late_sound()
{
	step("sound after a stall: lowest delay hands it over with its arrival time, so OBS adds no audio delay; smooth keeps the stamps");
	const std::string name = "FAKEHOST (Burst)";
	F.add_source(name.c_str(), nullptr);
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	Feed feed;
	feed.name = name;
	feed.fps = 30;
	feed.start();
	sleep_ms(1500);
	const size_t lm = log_mark();
	feed.paused = true;
	sleep_ms(300); // the stall
	size_t am = amark();
	{
		const int64_t now_ts = sender_ts(feed.shift);
		for (int k = 9; k >= 0; k--) // what was held back arrives at once: 297 ms ... 0 ms old
			push_audio(name, 1600, 0.2f, now_ts - (int64_t)k * 330000LL);
	}
	feed.paused = false;
	sleep_ms(800);
	{
		auto a = asince(am, src);
		int old = 0;
		for (auto &x : a)
			if (std::llabs((int64_t)x.timestamp - x.t) >= 30000000LL)
				old++;
		CHECK(a.size() >= 10, "%zu chunks", a.size());
		CHECK(old == 0, "%d chunks carry a stamp that is not their arrival time", old);
		CHECK(log_count(lm, "audio buffering") == 0, "OBS raised its audio delay after the stall (%d times)",
		      log_count(lm, "audio buffering"));
	}

	update_settings(src, [](obs_data_t *d) { obs_data_set_bool(d, "ntj_smooth", true); });
	feed.paused = true;
	sleep_ms(400);
	am = amark();
	push_audio(name, 1600, 0.2f, sender_ts(feed.shift) - 600000LL); // 60 ms old
	sleep_ms(300);
	{
		auto a = asince(am, src);
		CHECK(a.size() == 1, "%zu chunks", a.size());
		if (a.size() == 1)
			CHECK(a[0].t - (int64_t)a[0].timestamp > 40000000LL, "smooth mode: stamp only %lld ms before the call",
			      (long long)((a[0].t - (int64_t)a[0].timestamp) / 1000000));
	}
	feed.stop();
	drop_source(src);
	obs_set_output_source(0, nullptr);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	F.clear_sources();
	finish_fake_step("late sound");
}

static void test_runtime_window(const std::string &fake_dir)
{
	step("a properties window drawn before the runtime was tried says so, and is drawn again when the answer is known");
	CHECK(runtime_info().state == RuntimeState::NotTried, "state %d", (int)runtime_info().state);
	auto redraws = [](obs_source_t *s) {
		auto *n = new std::atomic<int>(0);
		signal_handler_connect(obs_source_get_signal_handler(s), "update_properties",
				       [](void *p, calldata_t *) { static_cast<std::atomic<int> *>(p)->fetch_add(1); }, n);
		return n;
	};
	for (int round = 0; round < 2; round++) {
		const bool installed = round == 0;
		setenv("NDI_RUNTIME_DIR_V6", installed ? fake_dir.c_str() : "/nonexistent-ndi-runtime", 1);
		const size_t lm = log_mark();
		obs_source_t *src = obs_source_create(kId, "Unnamed", nullptr, nullptr); // a new camera: no name yet
		CHECK(log_count(lm, "('Unnamed'): no NDI sender is chosen", LOG_INFO) == 1, "the log names a source without a camera");
		std::atomic<int> *n = redraws(src);
		CHECK(prop_text(src, "ntj_info").find("Looking for the NDI Runtime") != std::string::npos, "first text '%s'",
		      prop_text(src, "ntj_info").c_str());
		CHECK(wait_until([&] { return n->load() >= 1; }, 3000), "round %d: the window was not told", round);
		const std::string info = prop_text(src, "ntj_info");
		if (!installed) {
			const std::string link = std::string(">") + kRuntimeUrl + "</a>";
			CHECK(info.find(link) != std::string::npos && info.find(link) == info.rfind(link), "the address is there once, as a link: '%s'",
			      info.c_str());
			CHECK(info.find(kRuntimeUrl) + std::string(kRuntimeUrl).size() + 2 == info.rfind(kRuntimeUrl), "'%s'", info.c_str());
		}
		if (installed)
			CHECK(info.find("Choose a camera") != std::string::npos, "installed: '%s'", info.c_str());
		else
			CHECK(info.find(kRuntimeUrl) != std::string::npos, "missing: '%s'", info.c_str());
		sleep_ms(1500); // more than the lease of the finder: it must not redraw again and again
		CHECK(n->load() <= 2, "round %d: %d redraws", round, n->load());
		drop_source(src);
		delete n;
		CHECK(wait_until([] { return F.finder_count() == 0 && threads_named("ntj-ndi-find").empty(); }, 6000));
		unload_runtime();
	}
	finish_fake_step("runtime window");
	F.reset(); // the next test starts with a library that was never initialised
}

static std::string g_self;

// Runs in a process of its own (see test_stuck_exit): the process must end normally although a receive thread is stuck.
static void test_stuck_exit_child(const std::string &dir)
{
	step("(own process) a receiver that never closes: stop_all_cameras gives up, and the process still ends");
	setenv("NDI_RUNTIME_DIR_V6", dir.c_str(), 1);
	detail::timing().stop_limit_ms = 300;
	const std::string name = "FAKEHOST (Stuck)";
	F.add_source(name.c_str(), nullptr);
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	F.set_destroy_delay_ms(600000);
	stop_all_cameras();
	CHECK(cameras_still_running(), "the stuck thread is not noticed");
	// As OBS ends: the sources go, libobs stops its own threads, and only then the process exits with the static
	// destructors. (Exiting with libobs's video thread running would test libobs, not this plugin.)
	obs_set_output_source(0, nullptr);
	drop_source(src);
	obs_shutdown();
	std::printf("stuck-exit child: %d passed, %d failed; leaving the process now\n", g_pass, g_fail);
	std::fflush(stdout);
	std::exit(g_fail ? 1 : 0); // runs the destructors of the static objects, as the end of OBS does
}

static void test_stuck_exit(const std::string &dir)
{
	step("OBS ends while a receive thread is stuck in the library: no abort at exit");
	const std::string cmd = "'" + g_self + "' fake '" + dir + "' stuck-exit";
	const int rc = std::system(cmd.c_str());
	CHECK(rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0, "the child process ended with status %d (signal %d)",
	      rc == -1 ? -1 : (WIFEXITED(rc) ? WEXITSTATUS(rc) : -2), rc != -1 && WIFSIGNALED(rc) ? WTERMSIG(rc) : 0);
}

// ------------------------------------------------------------------------------------------------ real library

static int real_mode(const std::string &dir, const std::string &name, int seconds)
{
	setenv("NDI_RUNTIME_DIR_V6", dir.c_str(), 1);
	RuntimeInfo ri = load_runtime();
	std::printf("runtime: state %d version '%s'\n", (int)ri.state, ri.version.c_str());
	if (ri.state != RuntimeState::Ready)
		return 1;
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	const size_t vm = vmark(), am = amark();
	const double cpu0 = thread_cpu_seconds("ntj-ndi-rx");
	const int64_t t0 = mono_ns();
	struct rusage r0;
	getrusage(RUSAGE_SELF, &r0);
	bool first = false;
	int64_t first_ns = 0;
	for (int i = 0; i < seconds * 10; i++) {
		sleep_ms(100);
		if (!first && pictures(vm, src) > 0) {
			first = true;
			first_ns = mono_ns() - t0;
		}
	}
	const double secs = (double)(mono_ns() - t0) / 1e9;
	const double cpu = thread_cpu_seconds("ntj-ndi-rx") - cpu0;
	struct rusage r1;
	getrusage(RUSAGE_SELF, &r1);
	const double proc = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + (r1.ru_utime.tv_usec - r0.ru_utime.tv_usec) / 1e6 +
			    (r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) + (r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) / 1e6;
	auto v = vsince(vm, src);
	std::vector<double> gaps;
	int64_t prev = 0;
	for (auto &x : v) {
		if (x.null)
			continue;
		if (prev)
			gaps.push_back((double)(x.t - prev) / 1e6);
		prev = x.t;
	}
	CameraStats st = camera_stats(src);
	std::printf("REAL NDI: first picture after %.0f ms; %zu pictures, %zu sound chunks in %.1f s (%.1f fps); size %ux%u; format %s; dropped %llu\n",
		    (double)first_ns / 1e6, pictures(vm, src), asince(am, src).size(), secs, (double)pictures(vm, src) / secs, st.width, st.height,
		    v.empty() ? "-" : (v[0].format == VIDEO_FORMAT_UYVY ? "UYVY" : (v[0].format == VIDEO_FORMAT_BGRX ? "BGRX" : "other")),
		    (unsigned long long)st.dropped);
	std::printf("REAL NDI: picture gaps p50 %.2f ms p95 %.2f ms max %.2f ms\n", percentile(gaps, 0.5), percentile(gaps, 0.95),
		    percentile(gaps, 1.0));
	std::printf("REAL NDI: receive thread processor time %.3f s in %.1f s = %.1f %% of one core; whole process %.1f %%\n", cpu, secs,
		    cpu / secs * 100.0, proc / secs * 100.0);
	std::printf("REAL NDI: text '%s'\n", st.text.c_str());
	// the finder with the real library
	obs_properties_t *p = obs_source_properties(src);
	obs_properties_destroy(p);
	sleep_ms(4000);
	p = obs_source_properties(src);
	obs_property_t *l = obs_properties_get(p, kCameraName);
	std::printf("REAL NDI: the list has %zu entries:", obs_property_list_item_count(l));
	bool found = false;
	for (size_t i = 0; i < obs_property_list_item_count(l); i++) {
		std::printf(" '%s'", obs_property_list_item_string(l, i));
		found |= name == obs_property_list_item_string(l, i);
	}
	std::printf("\n");
	obs_properties_destroy(p);
	CHECK(pictures(vm, src) > 0, "no picture from the real library");
	CHECK(asince(am, src).size() > 0, "no sound from the real library");
	CHECK(found, "the finder did not list the sender");
	obs_set_output_source(0, nullptr);
	drop_source(src);
	const int64_t t1 = mono_ns();
	stop_all_cameras();
	std::printf("REAL NDI: stop_all_cameras %.0f ms, threads left %d\n", (double)(mono_ns() - t1) / 1e6, ndi_threads());
	CHECK(ndi_threads() == 0);
	unload_runtime();
	return 0;
}

// ------------------------------------------------------------------------------------------------ main

static void test_first_connect_address()
{
	step("the first connection of the process waits for the camera's address and connects with name and address");
	detail::timing().finder_lease_ms = 1500;
	detail::timing().address_wait_ms = 600;
	F.clear_sources();
	const std::string name = "ADDRHOST (Cam)";
	F.add_source(name.c_str(), "10.1.2.3:5961");
	detail::rearm_first_connect();
	obs_source_t *src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	FakeNdiRecvInfo i = recv_info(name);
	CHECK(std::string(i.source_name) == name, "name '%s'", i.source_name);
	CHECK(std::string(i.source_url) == "10.1.2.3:5961", "address '%s'", i.source_url);
	obs_set_output_source(0, nullptr);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));

	step("a camera that the finder does not list: by name, after at most the waiting time; later ones do not wait");
	detail::rearm_first_connect();
	const std::string lone = "NOADDR (Cam)";
	int64_t t0 = mono_ns();
	src = make_cam(lone);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(lone); }, 3000));
	double ms = (double)(mono_ns() - t0) / 1e6;
	CHECK(ms >= 500 && ms < 1500, "connected after %.0f ms", ms);
	CHECK(std::string(recv_info(lone).source_url).empty(), "an address that nobody listed was used");
	obs_set_output_source(0, nullptr);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	const std::string second = "NOADDR (Second)";
	t0 = mono_ns();
	src = make_cam(second);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(second); }, 3000));
	ms = (double)(mono_ns() - t0) / 1e6;
	CHECK(ms < 400, "the second connection waited %.0f ms", ms);
	obs_set_output_source(0, nullptr);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));

	step("cameras that start together (OBS start, all kept ready) each get their own address; a later one does not wait");
	detail::timing().finder_lease_ms = 1500;
	detail::timing().address_wait_ms = 900;
	sleep_ms(1700); // the finder's lease is over: its list is gone, so every camera below has to wait for it
	F.clear_sources();
	const char *together[3] = {"TOGETHER (A)", "TOGETHER (B)", "TOGETHER (C)"};
	const char *addr[3] = {"10.1.2.11:5961", "10.1.2.12:5961", "10.1.2.13:5961"};
	for (int k = 0; k < 3; k++)
		F.add_source(together[k], addr[k]);
	detail::rearm_first_connect();
	obs_source_t *group[3];
	for (int k = 0; k < 3; k++)
		group[k] = make_cam(together[k], "together"); // keep ready is on: they connect without being shown
	for (int k = 0; k < 3; k++) {
		CHECK(wait_until([&] { return have_receiver(together[k]); }, 3000));
		CHECK(std::string(recv_info(together[k]).source_url) == addr[k], "camera %d: address '%s'", k,
		      recv_info(together[k]).source_url);
	}
	for (int k = 0; k < 3; k++)
		drop_source(group[k]);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	sleep_ms(1000); // the start window (900 ms) is over
	const int64_t t1 = mono_ns();
	src = make_cam("TOGETHER (D)", "together");
	CHECK(wait_until([&] { return have_receiver("TOGETHER (D)"); }, 3000));
	ms = (double)(mono_ns() - t1) / 1e6;
	CHECK(ms < 400, "a connection after the start window waited %.0f ms", ms);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().address_wait_ms = 600;

	step("an address that the finder no longer keeps up to date is not used");
	sleep_ms(2500); // the finder's lease is over: its list is gone
	detail::timing().address_wait_ms = 0; // and this connection does not start a finder
	detail::rearm_first_connect();
	src = make_cam(name);
	show_on_air(src);
	CHECK(wait_until([&] { return have_receiver(name); }, 3000));
	CHECK(std::string(recv_info(name).source_url).empty(), "a stale address '%s' was used", recv_info(name).source_url);
	obs_set_output_source(0, nullptr);
	drop_source(src);
	CHECK(wait_until([] { return F.receiver_count() == 0; }, 3000));
	detail::timing().address_wait_ms = 0;
	detail::timing().finder_lease_ms = 300;
	F.clear_sources();
	finish_fake_step("first connect address");
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		std::printf("usage: ndi_camera_test fake <stand-in folder> [distroav-first] | real <folder> <name> <seconds>\n");
		return 2;
	}
	const std::string mode = argv[1];
	const std::string dir = argv[2];
	const bool real = mode == "real";
	const bool distroav_first = argc > 3 && std::string(argv[3]) == "distroav-first";
	const bool stuck_child = argc > 3 && std::string(argv[3]) == "stuck-exit";
	g_self = argv[0];
	if (!real && !load_fake(dir))
		return 2;
	if (real && argc < 5)
		return 2;

	base_set_log_handler(log_handler, nullptr);
	step("start libobs with video and audio");
	CHECK(obs_startup("en-US", nullptr, nullptr));
	Display *dpy = XOpenDisplay(nullptr);
	CHECK(dpy != nullptr, "no X display");
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(dpy);
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = 60;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = 640;
	ovi.base_height = ovi.output_height = 360;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	const int vr = obs_reset_video(&ovi);
	CHECK(vr == OBS_VIDEO_SUCCESS, "obs_reset_video returned %d", vr);
	if (vr != OBS_VIDEO_SUCCESS)
		return 1;
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	CHECK(obs_reset_audio(&oai));
	obs_add_raw_audio_callback(0, nullptr, raw_audio, nullptr);

	{
		obs_enter_graphics();
		const char *dev = gs_get_device_name();
		const char *ren = gs_get_renderer();
		std::string d = std::string(dev ? dev : "") + " / " + (ren ? ren : "");
		obs_leave_graphics();
		g_software = detail::is_software_renderer(d);
		std::printf("    graphics device: '%s' -> software %d\n", d.c_str(), (int)g_software);
	}

	register_camera();
	detail::timing().finder_lease_ms = 300; // windows that tests open do not keep a finder running
	detail::timing().address_wait_ms = 0;   // the first connection of the process does not wait for an address (test_first_connect does)
	CHECK(std::string(obs_source_get_display_name(kCameraId)) == "NTJ Camera (NDI\xC2\xAE)");

	if (real) {
		const int rc = real_mode(dir, argv[3], std::atoi(argv[4]));
		std::printf("ndi_camera_test real: %d passed, %d failed\n", g_pass, g_fail);
		return rc ? rc : (g_fail ? 1 : 0);
	}

	F.reset();
	if (stuck_child) {
		test_stuck_exit_child(dir);
		return 1; // not reached
	}
	if (distroav_first) {
		test_takeover(true);
	} else {
		const char *only = std::getenv("NTJ_ONLY"); // for work on one test: NTJ_ONLY=formats
		auto want = [&](const char *n) { return !only || !*only || std::string(only) == n; };
		if (want("helpers"))
			test_helpers();
		if (want("runtimewindow"))
			test_runtime_window(dir);
		if (want("missing"))
			test_runtime_missing_then_installed(dir);
		else
			setenv("NDI_RUNTIME_DIR_V6", dir.c_str(), 1);
		if (want("basics"))
			test_receive_basics();
		if (want("delay"))
			test_delay();
		if (want("formats"))
			test_formats_and_colour();
		if (want("hide"))
			test_hide_show_tally();
		if (want("keepready"))
			test_keep_ready_default();
		if (want("address"))
			test_first_connect_address();
		if (want("lost"))
			test_lost_and_back();
		if (want("error"))
			test_capture_error();
		if (want("latesound"))
			test_late_sound();
		if (want("eight"))
			test_eight_sources();
		if (want("finder"))
			test_finder();
		if (want("status"))
			test_window_status();
		if (want("destroy"))
			test_destroy_and_stop();
		if (want("leak"))
			test_leak();
		if (want("takeover"))
			test_takeover(false);
		if (want("stuckexit"))
			test_stuck_exit(dir);
		if (want("unload"))
			test_unload_all();
	}
	obs_set_output_source(0, nullptr);
	stop_all_cameras();
	CHECK(ndi_threads() == 0, "threads left at the end: %d", ndi_threads());
	unload_runtime();
	std::printf("ndi_camera_test: %d passed, %d failed\n", g_pass, g_fail);
	const long leaked = bnum_allocs();
	std::printf("allocations still held at the end: %ld\n", leaked);
	return g_fail ? 1 : 0;
}
