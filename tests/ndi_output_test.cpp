// Tests of the NDI output (src/ndi/output.cpp) in a real libobs without a user interface, with the stand-in NDI
// library of tests/fake_ndi.cpp and the stand-in frontend of tests/fake_frontend.cpp.
//
//   ndi_output_test <folder of the stand-in runtime (libndi.so.6)>
//
// The test plays OBS's window: it runs the tasks that the plugin queues for the user interface thread (on this
// thread, while it waits), and it sends the frontend's events. Pictures come from an own source that draws a grey
// of a known level; sound from the same source at a known level.
#include <cstddef>
#include <cstdint>
#include <obs.h>
#include <obs-hotkey.h>
#include <obs-nix-platform.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <obs-frontend-api.h>

#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fake_ndi.hpp"
#include "ndi/output.hpp"
#include "ndi/output_logic.hpp"
#include "ndi/runtime.hpp"

// Xlib defines macros such as None, so it comes after our own headers.
#include <X11/Xlib.h>

// ---- the stand-in frontend, what tests/fake_frontend.cpp has -----------------------------------------------------
extern "C" {
size_t fake_menu_count(void);
const char *fake_menu_name(size_t i);
void fake_menu_click(size_t i);
obs_source_t *fake_window_source(void);
void fake_close_window(void);
int fake_windows_opened(void);
}

// ---- what the output offers for tests (src/ndi/output.cpp). The layout must match the struct there. ---------------
namespace ntj::ndi {
struct OutputDebug {
	uint64_t video_cb_calls, video_copies, audio_cb_calls, audio_blocks, audio_dropped, attaches, detaches, sent, dropped;
	uint64_t video_cb_max_ns;
	int threads_alive;
	bool attached;
	int64_t video_lag_ns, audio_lag_ns; // INT64_MIN = not measured
	int sound_behind_ms;
};
OutputDebug output_debug();
} // namespace ntj::ndi

using namespace ntj::ndi;

// ---- what the frontend would answer; this test is the frontend ---------------------------------------------------
static std::mutex g_cb_mx;
static std::vector<std::pair<obs_frontend_event_cb, void *>> g_event_cbs;
static std::vector<std::pair<obs_frontend_save_cb, void *>> g_save_cbs;

extern "C" {
void obs_frontend_add_event_callback(obs_frontend_event_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_cb_mx);
	g_event_cbs.emplace_back(cb, data);
}
void obs_frontend_remove_event_callback(obs_frontend_event_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_cb_mx);
	for (size_t i = 0; i < g_event_cbs.size(); i++)
		if (g_event_cbs[i].first == cb && g_event_cbs[i].second == data) {
			g_event_cbs.erase(g_event_cbs.begin() + (long)i);
			return;
		}
}
void obs_frontend_add_save_callback(obs_frontend_save_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_cb_mx);
	g_save_cbs.emplace_back(cb, data);
}
void obs_frontend_remove_save_callback(obs_frontend_save_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_cb_mx);
	for (size_t i = 0; i < g_save_cbs.size(); i++)
		if (g_save_cbs[i].first == cb && g_save_cbs[i].second == data) {
			g_save_cbs.erase(g_save_cbs.begin() + (long)i);
			return;
		}
}
}

static void fire(enum obs_frontend_event e)
{
	std::vector<std::pair<obs_frontend_event_cb, void *>> copy;
	{
		std::lock_guard<std::mutex> lk(g_cb_mx);
		copy = g_event_cbs;
	}
	for (auto &c : copy)
		c.first(e, c.second);
}

// ---- checks ------------------------------------------------------------------------------------------------------
static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string &what)
{
	if (ok) {
		g_pass++;
	} else {
		g_fail++;
		std::printf("FAIL %s\n", what.c_str());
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

static void log_handler(int level, const char *fmt, va_list args, void *)
{
	if (level > LOG_WARNING && !std::getenv("NDI_TEST_VERBOSE"))
		return;
	char buf[2048];
	std::vsnprintf(buf, sizeof buf, fmt, args);
	if (std::strstr(buf, "ntj-ndi-output") || level <= LOG_WARNING)
		std::printf("    [obs %d] %s\n", level, buf);
}

static int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- a thread that starts faster than the code that starts it ------------------------------------------------------
// While g_start_pause_ms is not 0, the thread that starts another one sleeps right after the start, as a busy PC may
// do to it. libstdc++ finds this function before the one of the C library.
static thread_local int g_start_pause_ms = 0;
static std::atomic<int> g_paused_starts{0};

extern "C" int pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) __THROWNL
{
	using Create = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
	static const Create real = (Create)dlsym(RTLD_NEXT, "pthread_create");
	const int r = real(t, attr, fn, arg);
	if (g_start_pause_ms > 0) {
		g_paused_starts++;
		usleep((useconds_t)g_start_pause_ms * 1000);
	}
	return r;
}

// ---- the user interface thread is this one -------------------------------------------------------------------------
struct UiTask {
	obs_task_t task;
	void *param;
};
static std::mutex g_ui_mx;
static std::deque<UiTask> g_ui;
static std::atomic<int> g_ui_run{0};

static void ui_handler(obs_task_t task, void *param, bool wait)
{
	if (wait) {
		task(param);
		return;
	}
	std::lock_guard<std::mutex> lk(g_ui_mx);
	g_ui.push_back({task, param});
}

static void pump()
{
	for (;;) {
		UiTask t;
		{
			std::lock_guard<std::mutex> lk(g_ui_mx);
			if (g_ui.empty())
				return;
			t = g_ui.front();
			g_ui.pop_front();
		}
		g_ui_run++;
		t.task(t.param);
	}
}

static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	const int64_t until = now_ms() + timeout_ms;
	for (;;) {
		pump();
		if (f())
			return true;
		if (now_ms() >= until)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
}

static void sleep_pumping(int ms)
{
	wait_until([] { return false; }, ms);
}

// ---- threads -------------------------------------------------------------------------------------------------------
static size_t threads_named(const std::string &part)
{
	size_t n = 0;
	for (const auto &e : std::filesystem::directory_iterator("/proc/self/task")) {
		std::ifstream f(e.path() / "comm");
		std::string name;
		std::getline(f, name);
		if (name.find(part) != std::string::npos)
			n++;
	}
	return n;
}

// ---- the picture and sound source of the test ----------------------------------------------------------------------
struct Feeder {
	obs_source_t *src = nullptr;
	std::atomic<bool> run{true};
	std::atomic<int> w{640}, h{360};
	std::atomic<int> level{128};  // grey of the picture, 0..255
	std::atomic<bool> ramp{false}; // the level changes with every picture
	std::atomic<float> alevel{0.25f};
	std::atomic<bool> with_audio{true};
	std::thread video, audio;
};
static Feeder *g_feeder = nullptr;

static const char *feeder_name(void *) { return "ntj test source"; }
static void *feeder_create(obs_data_t *, obs_source_t *source)
{
	auto *f = new Feeder;
	g_feeder = f;
	f->src = source;
	f->video = std::thread([f] {
		std::vector<uint8_t> buf;
		uint64_t n = 0;
		int64_t next = now_ms();
		while (f->run) {
			const int w = f->w, h = f->h;
			buf.resize((size_t)w * h * 4);
			int v = f->level;
			if (f->ramp)
				v = 40 + (int)(n * 7 % 180);
			for (size_t i = 0; i < buf.size(); i += 4) {
				buf[i] = buf[i + 1] = buf[i + 2] = (uint8_t)v;
				buf[i + 3] = 255;
			}
			obs_source_frame fr = {};
			fr.data[0] = buf.data();
			fr.linesize[0] = (uint32_t)w * 4;
			fr.width = (uint32_t)w;
			fr.height = (uint32_t)h;
			fr.format = VIDEO_FORMAT_BGRA;
			fr.full_range = true;
			fr.timestamp = os_gettime_ns();
			obs_source_output_video(f->src, &fr);
			n++;
			next += 16;
			int64_t d = next - now_ms();
			if (d > 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(d));
			else
				next = now_ms();
		}
	});
	f->audio = std::thread([f] {
		std::vector<float> l(480), r(480);
		uint64_t ts = os_gettime_ns();
		while (f->run) {
			if (f->with_audio) {
				std::fill(l.begin(), l.end(), f->alevel.load());
				std::fill(r.begin(), r.end(), f->alevel.load());
				obs_source_audio a = {};
				a.data[0] = (const uint8_t *)l.data();
				a.data[1] = (const uint8_t *)r.data();
				a.frames = 480;
				a.speakers = SPEAKERS_STEREO;
				a.format = AUDIO_FORMAT_FLOAT_PLANAR;
				a.samples_per_sec = 48000;
				a.timestamp = ts;
				obs_source_output_audio(f->src, &a);
			}
			ts += 10000000;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	});
	return f;
}
static void feeder_destroy(void *data)
{
	auto *f = (Feeder *)data;
	f->run = false;
	f->video.join();
	f->audio.join();
	delete f;
}

static void register_feeder()
{
	obs_source_info info = {};
	info.id = "ntj_test_av";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO;
	info.get_name = feeder_name;
	info.create = feeder_create;
	info.destroy = feeder_destroy;
	obs_register_source(&info);
}

// ---- OBS's video as a profile change sets it -----------------------------------------------------------------------
static obs_video_info make_ovi(uint32_t w, uint32_t h, uint32_t fps, video_format fmt)
{
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = fps;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = w;
	ovi.base_height = ovi.output_height = h;
	ovi.output_format = fmt;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	return ovi;
}

static void set_picture_size(int w, int h)
{
	g_feeder->w = w;
	g_feeder->h = h;
}

// What OBS does for a profile change: tell, reset the video, tell again.
static int change_video(uint32_t w, uint32_t h, uint32_t fps, video_format fmt, bool tell = true)
{
	if (tell)
		fire(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
	obs_video_info before = {};
	const bool had = obs_get_video_info(&before);
	obs_video_info ovi = make_ovi(w, h, fps, fmt);
	// Large enough for both sizes until OBS has changed, or the first frames of a larger canvas are partly empty.
	if (had) {
		const uint32_t bw = std::max(before.base_width, w), bh = std::max(before.base_height, h);
		set_picture_size((int)bw, (int)bh);
		for (int i = 0; i < 400 && (obs_source_get_width(g_feeder->src) != bw || obs_source_get_height(g_feeder->src) != bh); i++)
			os_sleep_ms(5); // until OBS draws it
	}
	int r = obs_reset_video(&ovi);
	if (r != OBS_VIDEO_SUCCESS && had)
		set_picture_size((int)before.base_width, (int)before.base_height);
	if (r == OBS_VIDEO_SUCCESS)
		set_picture_size((int)w, (int)h);
	if (tell)
		fire(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
	return r;
}

// ---- reading the fake --------------------------------------------------------------------------------------------
static int sender_id(const char *name)
{
	return fake_ndi_sender_find(name);
}

static FakeNdiSendInfo sinfo(int id)
{
	FakeNdiSendInfo i;
	fake_ndi_sender_info(id, &i);
	return i;
}

// OBS's alpha is 0 where nothing is drawn, so the picture goes out as BGRX (alpha ignored), never as BGRA.
static const uint32_t kBgrx = 0x58524742u, kBgra = 0x41524742u;

struct Pic {
	bool ok = false;
	FakeNdiSentVideo v;
	double y = 0;       // mean luma (or grey) in the middle half of the picture
	double chroma = 0;  // mean distance of U and V from 128 (0 for BGRA)
};

static Pic newest_picture(int sid)
{
	Pic p;
	if (!fake_ndi_sender_video(sid, -1, &p.v))
		return p;
	std::vector<uint8_t> data((size_t)p.v.xres * p.v.yres * 4 + 64);
	int64_t n = fake_ndi_sender_video_data(sid, p.v.index, data.data(), data.size());
	if (n <= 0)
		return p;
	const int w = p.v.xres, h = p.v.yres;
	double sum = 0;
	long count = 0;
	if (p.v.fourcc == kBgrx) {
		for (int j = h / 4; j < h * 3 / 4; j++)
			for (int i = w / 4; i < w * 3 / 4; i++) {
				const uint8_t *px = &data[(size_t)j * p.v.line_stride + (size_t)i * 4];
				sum += (px[0] + px[1] + px[2]) / 3.0;
				count++;
			}
		p.y = count ? sum / count : 0;
		p.ok = count > 0;
		return p;
	}
	for (int j = h / 4; j < h * 3 / 4; j++)
		for (int i = w / 4; i < w * 3 / 4; i++) {
			sum += data[(size_t)j * p.v.line_stride + i];
			count++;
		}
	p.y = count ? sum / count : 0;
	const bool nv12 = p.v.fourcc == 0x3231564Eu;
	double dev = 0;
	long cc = 0;
	const uint8_t *uv = data.data() + (size_t)p.v.line_stride * h;
	for (int j = h / 8; j < h * 3 / 8; j++)
		for (int i = w / 4; i < w / 2; i++) {
			if (nv12) {
				dev += std::abs(uv[(size_t)j * p.v.line_stride + (size_t)i * 2] - 128);
				dev += std::abs(uv[(size_t)j * p.v.line_stride + (size_t)i * 2 + 1] - 128);
			} else {
				dev += std::abs(uv[(size_t)j * (p.v.line_stride / 2) + i] - 128);
			}
			cc += nv12 ? 2 : 1;
		}
	p.chroma = cc ? dev / cc : 0;
	p.ok = count > 0;
	return p;
}

static double limited(int grey)
{
	return 16 + 219.0 * grey / 255.0;
}

struct AudioPeek {
	bool ok = false;
	FakeNdiSentAudio a;
	double mean = 0;
};
static AudioPeek newest_audio(int sid)
{
	AudioPeek p;
	if (!fake_ndi_sender_audio(sid, -1, &p.a))
		return p;
	std::vector<uint8_t> data((size_t)p.a.no_channels * p.a.no_samples * 4 + 64);
	int64_t n = fake_ndi_sender_audio_data(sid, p.a.index, data.data(), data.size());
	if (n <= 0)
		return p;
	const float *f = (const float *)data.data();
	double sum = 0;
	for (int i = 0; i < p.a.no_samples; i++)
		sum += f[i];
	p.mean = sum / p.a.no_samples;
	p.ok = true;
	return p;
}

// ---- the window ----------------------------------------------------------------------------------------------------
static std::string prop_text(obs_source_t *win, const char *name)
{
	obs_properties_t *props = obs_source_properties(win);
	std::string out;
	if (obs_property_t *p = obs_properties_get(props, name)) {
		const char *d = obs_property_description(p);
		out = d ? d : "";
	}
	obs_properties_destroy(props);
	return out;
}

static std::string all_text(obs_source_t *win)
{
	obs_properties_t *props = obs_source_properties(win);
	std::string out;
	for (obs_property_t *p = obs_properties_first(props); p; obs_property_next(&p)) {
		const char *d = obs_property_description(p);
		if (d)
			out += std::string(d) + "\n";
	}
	obs_properties_destroy(props);
	return out;
}

static bool contains(const std::string &s, const std::string &part)
{
	return s.find(part) != std::string::npos;
}

// Changes one setting in the window as the properties view does: edit the settings, then update the source.
template <class F> static void edit_window(obs_source_t *win, F f)
{
	obs_data_t *d = obs_source_get_settings(win);
	f(d);
	obs_source_update(win, d);
	obs_data_release(d);
}

static std::atomic<int> g_update_signals{0};
static std::mutex g_drawn_mx;
static std::string g_drawn; // the headline at the last time that a window was asked to draw again
static std::string drawn()
{
	std::lock_guard<std::mutex> lk(g_drawn_mx);
	return g_drawn;
}

static void on_update_properties(void *, calldata_t *)
{
	// Like OBS, which draws a window on the user interface thread: only there is the video never reset meanwhile.
	obs_queue_task(
		OBS_TASK_UI,
		[](void *) {
			const std::string text = output_stats().text;
			std::lock_guard<std::mutex> lk(g_drawn_mx);
			g_drawn = text;
		},
		nullptr, false);
	g_update_signals++;
}

// ---- counts over a time, judged by what OBS gave in that time and not by the clock: the PC may be busy ---------------
// The longest that one picture callback may take. Waiting for a picture in NDI's hands would take about 87 ms (120 ms
// for each picture in the step with the slow NDI, less the 33 ms until OBS brings the next one).
static constexpr uint64_t kCallbackMaxNs = 60000000;

// OBS brings us the wanted share of its frames, and each one is sent or counted as dropped (three may be on their way).
static void check_share(const OutputDebug &c0, const OutputDebug &c1, int64_t sent, uint32_t obs_frames, double lo, double hi,
			double least_sent)
{
	const int64_t got = (int64_t)(c1.video_cb_calls - c0.video_cb_calls), dropped = (int64_t)(c1.dropped - c0.dropped);
	const double share = (double)got / (double)obs_frames;
	const std::string what = std::to_string(obs_frames) + " frames of OBS, " + std::to_string(got) + " to us, " +
				 std::to_string(sent) + " sent, " + std::to_string(dropped) + " dropped";
	CHECKM(share > lo && share < hi, what);
	CHECKM(std::llabs(sent + dropped - got) <= 6, what);
	CHECKM((double)sent > (double)got * least_sent, what);
}

// Every block of sound that OBS brings goes out; a few may be on their way at either end.
static void check_sound(const OutputDebug &c0, const OutputDebug &c1, int64_t sent, int64_t ms)
{
	const int64_t got = (int64_t)(c1.audio_cb_calls - c0.audio_cb_calls);
	const std::string what = std::to_string(got) + " blocks of sound to us, " + std::to_string(sent) + " sent";
	CHECKM(got >= 10 && std::llabs(got - sent) <= 10, what);
	// 1024 samples at 48 kHz: 47 blocks a second. Twice as many would be a callback that is registered twice.
	CHECKM(got < 47 * ms / 1000 * 3 / 2 + 10, what);
	CHECKM(c1.audio_dropped == c0.audio_dropped, what);
}

// ---- the table of the library, with a check around every picture ---------------------------------------------------
static decltype(NDIlib_v5::send_send_video_v2) g_real_send_video = nullptr;
static std::atomic<int> g_sends{0}, g_touched{0};
static std::atomic<int> g_in_send{0}, g_overlap{0};
static std::atomic<int> g_video_delay_us{0}; // only for pictures: the stand-in's own delay holds sound back too

static uint64_t sum_bytes(const NDIlib_video_frame_v2_t *f)
{
	uint64_t s = 1469598103934665603ull;
	const size_t rows = f->FourCC == NDIlib_FourCC_video_type_BGRX ? (size_t)f->yres : (size_t)f->yres * 3 / 2;
	const size_t n = (size_t)f->line_stride_in_bytes * rows;
	for (size_t i = 0; i < n; i += 61)
		s = (s ^ f->p_data[i]) * 1099511628211ull;
	return s;
}

static void checked_send_video(NDIlib_send_instance_t inst, const NDIlib_video_frame_v2_t *f)
{
	if (g_in_send++ > 0)
		g_overlap++; // only one picture is in NDI's hands at a time
	const uint64_t before = sum_bytes(f);
	g_real_send_video(inst, f);
	if (g_video_delay_us > 0)
		std::this_thread::sleep_for(std::chrono::microseconds(g_video_delay_us.load()));
	if (sum_bytes(f) != before)
		g_touched++; // somebody wrote into the picture while NDI had it
	g_sends++;
	g_in_send--;
}

static bool patch_send_table()
{
	NDIlib_v5 *t = const_cast<NDIlib_v5 *>(ntj::ndi::api());
	if (!t || !t->send_send_video_v2)
		return false;
	if (g_real_send_video)
		return true;
	const long page = sysconf(_SC_PAGESIZE);
	uintptr_t start = (uintptr_t)t & ~(uintptr_t)(page - 1);
	size_t len = ((uintptr_t)t + sizeof(NDIlib_v5) - start + (size_t)page - 1) & ~(size_t)(page - 1);
	if (mprotect((void *)start, len, PROT_READ | PROT_WRITE) != 0)
		return false;
	g_real_send_video = t->send_send_video_v2;
	t->send_send_video_v2 = checked_send_video;
	return true;
}

// ---- the files -------------------------------------------------------------------------------------------------------
static std::string g_tmp;

static std::string read_file(const std::string &p)
{
	std::ifstream f(p);
	return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static obs_hotkey_id find_hotkey(const char *name)
{
	struct Q {
		const char *name;
		obs_hotkey_id id;
	} q = {name, OBS_INVALID_HOTKEY_ID};
	obs_enum_hotkeys(
		[](void *p, size_t id, obs_hotkey_t *k) {
			auto *q = (Q *)p;
			if (std::strcmp(obs_hotkey_get_name(k), q->name) == 0)
				q->id = id;
			return true;
		},
		&q);
	return q.id;
}

static uint32_t obs_skipped()
{
	return video_output_get_skipped_frames(obs_get_video());
}
static uint32_t obs_total()
{
	return video_output_get_total_frames(obs_get_video());
}

// ---- main ----------------------------------------------------------------------------------------------------------
static void on_crash(int sig)
{
	void *frames[40];
	int n = backtrace(frames, 40);
	std::fprintf(stderr, "CRASH signal %d\n", sig);
	backtrace_symbols_fd(frames, n, 2);
	_exit(99);
}

int main(int argc, char **argv)
{
	signal(SIGSEGV, on_crash);
	signal(SIGABRT, on_crash);
	if (argc < 2 || argc > 3) {
		std::printf("usage: ndi_output_test <folder of the stand-in runtime> [slow]\n");
		return 2;
	}
	const std::string fake_dir = argv[1];
	const bool slow = argc == 3 && std::string(argv[2]) == "slow";
	char tmpl[] = "/tmp/ndi-output-test-XXXXXX";
	g_tmp = mkdtemp(tmpl);
	setenv("XDG_CONFIG_HOME", (g_tmp + "/config").c_str(), 1);
	// OBS gives the module this folder (obs_module_config_path), here as a portable OBS would: not the one in the profile.
	const std::string xdg_folder = g_tmp + "/config/obs-studio/plugin_config/ntj-obs-mcam";
	const std::string folder = g_tmp + "/portable/config/obs-studio/plugin_config/ntj-obs-mcam";
	const std::string settings_json = folder + "/ndi_output.json";
	const std::string empty_dir = g_tmp + "/no-runtime-here";
	std::filesystem::create_directories(empty_dir);
	std::filesystem::create_directories(folder);
	std::filesystem::create_directories(xdg_folder);

	// What an earlier session of OBS has left: sending is to start with OBS, under a name that needs cleaning.
	{
		std::ofstream f(settings_json);
		f << "{\"start_with_obs\": true, \"name\": \"  Boot   Name (x) \", \"fps\": 30}";
	}
	setenv("NDI_RUNTIME_DIR_V6", empty_dir.c_str(), 1);

	base_set_log_handler(log_handler, nullptr);
	step("start libobs with video and audio");
	CHECK(obs_startup("en-US", nullptr, nullptr));
	obs_set_ui_task_handler(ui_handler);
	Display *dpy = XOpenDisplay(nullptr);
	CHECK(dpy != nullptr);
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(dpy);
	obs_video_info ovi = make_ovi(640, 360, 60, VIDEO_FORMAT_NV12);
	CHECK(obs_reset_video(&ovi) == OBS_VIDEO_SUCCESS);
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	CHECK(obs_reset_audio(&oai));

	register_feeder();
	obs_source_t *feeder_src = obs_source_create("ntj_test_av", "feeder", nullptr, nullptr);
	obs_set_output_source(0, feeder_src);
	CHECK(g_feeder != nullptr);
	set_picture_size(640, 360);

	const size_t threads_ndi_before = threads_named("ntj-ndi");
	CHECK(threads_ndi_before == 0);
	const long allocs_before = bnum_allocs();
	(void)allocs_before;

	if (slow) {
		// The library takes seven seconds to destroy the source: closing OBS must not wait for it.
		step("slow destroy: EXIT returns within the limit, the thread that is left ends by itself");
		setenv("NDI_RUNTIME_DIR_V6", fake_dir.c_str(), 1);
		fake_ndi_reset();
		fake_ndi_set_watchers(0, 0);
		register_output(); // without a folder from OBS: the one in the profile
		output_post_load();
		fake_menu_click(0);
		obs_source_t *w = fake_window_source();
		edit_window(w, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", true); });
		CHECK(wait_until([] { return fake_ndi_sender_count() == 1; }, 4000));
		CHECK(std::filesystem::exists(xdg_folder + "/ndi_output.json"));
		const int s1 = fake_ndi_sender_last();
		fake_ndi_set_watchers(s1, 1);
		CHECK(wait_until([] { return output_debug().attached; }, 4000));
		CHECK(wait_until([&] { return sinfo(s1).video_frames > 3; }, 3000));
		fake_ndi_set_destroy_delay_ms(7000);
		const int64_t c0 = now_ms();
		fire(OBS_FRONTEND_EVENT_EXIT);
		const int64_t took = now_ms() - c0;
		std::printf("    EXIT took %lld ms (the library needs 7000)\n", (long long)took);
		CHECK(took >= 3500 && took < 6500);
		CHECK(!obs_video_active());
		CHECK(threads_named("ntj-ndi-tx") == 0);
		CHECK(wait_until([] { return threads_named("ntj-ndi") == 0; }, 6000));
		CHECK(fake_ndi_sender_count() == 0);
		fake_close_window();
		obs_source_release(w);
		g_feeder->run = false; // its threads must not call OBS while OBS shuts down
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	obs_set_output_source(0, nullptr);
		obs_source_release(feeder_src);
		obs_shutdown();
		long leaks = bnum_allocs();
		CHECK(leaks == 0);
		XCloseDisplay(dpy);
		std::filesystem::remove_all(g_tmp);
		std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
		return g_fail ? 1 : 0;
	}

	step("the module loads: settings are read, the window type and the menu entry exist, nothing runs");
	register_output(folder + "/"); // as obs_module_config_path("") gives it
	output_post_load();
	CHECK(fake_menu_count() == 1 && std::string(fake_menu_name(0)) == "NTJ NDI output");
	CHECK(output_ndi_name().empty()); // off
	CHECK(threads_named("ntj-ndi") == 0);
	CHECK(!output_stats().enabled);
	CHECK(output_stats().text.find("Off") != std::string::npos);
	CHECK(find_hotkey("ntj_ndi_output.toggle") != OBS_INVALID_HOTKEY_ID);
	CHECK(!obs_video_active());

	step("start with OBS, runtime missing: its text, the link, no source, no thread left");
	fire(OBS_FRONTEND_EVENT_FINISHED_LOADING);
	CHECK(wait_until([] { return output_stats().text.find("NDI 6 Runtime") != std::string::npos; }, 4000));
	CHECK(output_stats().enabled);
	CHECK(contains(output_stats().text, kRuntimeUrl));
	CHECK(wait_until([] { return threads_named("ntj-ndi-watch") == 0; }, 2000));
	CHECK(fake_ndi_initialize_calls() == 0);
	fake_menu_click(0);
	obs_source_t *win = fake_window_source();
	CHECK(win != nullptr);
	CHECK(contains(prop_text(win, "state"), "NDI 6 Runtime"));
	{
		obs_properties_t *props = obs_source_properties(win);
		obs_property_t *link = obs_properties_get(props, "runtime_link");
		CHECK(link && obs_property_get_type(link) == OBS_PROPERTY_BUTTON);
		CHECK(link && obs_property_button_type(link) == OBS_BUTTON_URL);
		CHECK(link && std::string(obs_property_button_url(link)) == kRuntimeUrl);
		obs_property_t *nd = obs_properties_get(props, "ndi_link");
		CHECK(nd && std::string(obs_property_button_url(nd)) == kNdiUrl);
		obs_properties_destroy(props);
	}
	CHECK(contains(prop_text(win, "trademark"), kTrademark));
	CHECK(contains(all_text(win), "network cable"));
	CHECK(contains(all_text(win), "locks its video settings"));
	{
		// every text of the window: nothing private
		std::string t = all_text(win);
		CHECK(!contains(t, g_tmp));
		CHECK(!contains(t, "/home/"));
	}
	signal_handler_connect(obs_source_get_signal_handler(win), "update_properties", on_update_properties, nullptr);

	step("the runtime gets installed; opening the window notices it, the NDI source is made under a clean name");
	setenv("NDI_RUNTIME_DIR_V6", fake_dir.c_str(), 1);
	fake_ndi_reset();
	fake_ndi_set_watchers(0, 0);
	fake_close_window();
	obs_source_release(win);
	fake_menu_click(0);
	win = fake_window_source();
	signal_handler_connect(obs_source_get_signal_handler(win), "update_properties", on_update_properties, nullptr);
	CHECK(wait_until([] { return sender_id("Boot Name x") != 0; }, 4000));
	int sid = sender_id("Boot Name x");
	CHECK(sid != 0);
	{
		FakeNdiSendInfo i = sinfo(sid);
		CHECK(i.clock_video == 0 && i.clock_audio == 0);
		CHECK(i.groups[0] == 0);
	}
	// the name that the camera list hides is the full one, as NDI reports it for the source
	CHECK(wait_until([&] { return output_ndi_name() == sinfo(sid).full_name; }, 3000));
	CHECK(output_ndi_name() == std::string(FAKE_NDI_HOST) + " (Boot Name x)");
	CHECK(fake_ndi_error_count() == 0);
	CHECK(patch_send_table());
	fake_ndi_set_sender_data_keep(4);
	CHECK(wait_until([&] { return contains(prop_text(win, "state"), "Ready, nobody is watching"); }, 3000));

	step("nobody watches: no callback, no copy, no sending thread, no picture");
	sleep_pumping(800);
	{
		OutputDebug d = output_debug();
		CHECK(d.video_cb_calls == 0 && d.video_copies == 0 && d.audio_cb_calls == 0 && d.attaches == 0);
		CHECK(!d.attached && !obs_video_active());
		CHECK(threads_named("ntj-ndi-tx") == 0);
		CHECK(threads_named("ntj-ndi-watch") == 1);
		FakeNdiSendInfo i = sinfo(sid);
		CHECK(i.video_frames == 0 && i.audio_frames == 0);
	}

	step("typing a name: no redraw, no new NDI source, the field keeps what was typed");
	int last_before = fake_ndi_sender_last();
	auto type_name = [&](const char *t) { edit_window(win, [t](obs_data_t *d) { obs_data_set_string(d, "name", t); }); };
	{
		sleep_pumping(300); // what the start has asked to draw again is done
		const int up0 = g_update_signals;
		type_name("T");
		sleep_pumping(150);
		type_name("Te:st");
		sleep_pumping(150);
		type_name("Test Out "); // the space at the end is part of what is being typed
		sleep_pumping(1500);    // far longer than the pause that used to apply a half-typed name
		CHECK(fake_ndi_sender_last() == last_before);
		CHECK(sender_id("Boot Name x") == sid && sender_id("Test Out") == 0);
		CHECK(g_update_signals == up0); // the window was not asked to draw again: that would take the keyboard focus
		CHECK(read_file(settings_json).find("Test Out") == std::string::npos); // nothing was saved
		// another setting changes while the name is half typed: that window is drawn again once per change (its
		// headline depends on the settings), the receivers and the watch thread do not draw it, and the name stays
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "start_with_obs", false); });
		CHECK(g_update_signals == up0 + 1);
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "start_with_obs", true); });
		CHECK(g_update_signals == up0 + 2);
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "start_with_obs", true); }); // no change: no redraw
		sleep_pumping(500);
		CHECK(g_update_signals == up0 + 2);
		// "enabled" ticked off and on again with the name still pending: the headline follows after each redraw. The old
		// source takes its time to go, so the new one is still starting when the window is drawn.
		fake_ndi_set_destroy_delay_ms(600);
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", false); });
		CHECK(g_update_signals == up0 + 3);
		CHECK(contains(prop_text(win, "state"), "Off."));
		{
			obs_data_t *dd = obs_source_get_settings(win);
			CHECK(std::string(obs_data_get_string(dd, "name")) == "Test Out "); // the typed text stayed
			obs_data_release(dd);
		}
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", true); });
		CHECK(g_update_signals >= up0 + 4);
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "Ready, nobody is watching"); }, 4000));
		CHECKM(wait_until([&] { return contains(drawn(), "Ready, nobody is watching"); }, 3000), "the window still shows: " + drawn());
		fake_ndi_set_destroy_delay_ms(0);
		CHECK(sender_id("Boot Name x") != 0 || wait_until([] { return sender_id("Boot Name x") != 0; }, 4000));
		sid = sender_id("Boot Name x");
		sleep_pumping(300);
		last_before = fake_ndi_sender_last(); // switching off and on made a new NDI source: count from here
		CHECK(g_update_signals <= up0 + 5);   // once more for the end of the start, and nothing else drew this window
		// a redraw that is asked for shows the name as typed, with its space, not the cleaned one
		obs_properties_t *props = obs_source_properties(win);
		obs_data_t *d = obs_source_get_settings(win);
		CHECK(std::string(obs_data_get_string(d, "name")) == "Test Out ");
		obs_data_release(d);
		obs_property_t *btn = obs_properties_get(props, "use_name");
		CHECK(btn && obs_property_get_type(btn) == OBS_PROPERTY_BUTTON);
		CHECK(fake_ndi_sender_last() == last_before);
		// the button applies it: one new NDI source. NDI cannot make it at first and says so, then it is tried again.
		fake_ndi_set_send_create_failures(1);
		CHECK(btn && obs_property_button_clicked(btn, nullptr)); // true: draw the window again
		obs_properties_destroy(props);
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "could not be started"); }, 3000));
		CHECK(contains(output_stats().text, "Trying again"));
		CHECK(sender_id("Test Out") == 0 && sender_id("Boot Name x") == 0);
		CHECK(output_ndi_name().empty());
		CHECK(wait_until([] { return sender_id("Test Out") != 0; }, 6000));
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "Ready, nobody is watching"); }, 3000));
		sleep_pumping(300);
		CHECK(fake_ndi_sender_last() == last_before + 1);
		CHECK(fake_ndi_sender_count() == 1);
		CHECK(output_ndi_name() == std::string(FAKE_NDI_HOST) + " (Test Out)");
		sid = sender_id("Test Out");
		CHECK(read_file(settings_json).find("Test Out") != std::string::npos);
		// the field shows the applied (clean) name now
		d = obs_source_get_settings(win);
		props = obs_source_properties(win);
		obs_properties_destroy(props);
		CHECK(std::string(obs_data_get_string(d, "name")) == "Test Out");
		obs_data_release(d);
	}

	step("closing the window applies the name, Cancel does not");
	{
		const int made = fake_ndi_sender_last();
		type_name("Cancelled");
		sleep_pumping(200);
		type_name("Test Out"); // what OBS does for Cancel: the old settings go back, then the window closes
		fake_close_window();
		obs_source_release(win);
		sleep_pumping(700);
		CHECK(fake_ndi_sender_last() == made && sender_id("Test Out") == sid);
		fake_menu_click(0);
		win = fake_window_source();
		signal_handler_connect(obs_source_get_signal_handler(win), "update_properties", on_update_properties, nullptr);
		type_name("Closed Name");
		sleep_pumping(1000);
		CHECK(fake_ndi_sender_last() == made);
		fake_close_window();
		obs_source_release(win); // OK without the button
		CHECK(wait_until([] { return sender_id("Closed Name") != 0; }, 4000));
		sleep_pumping(300);
		CHECK(fake_ndi_sender_last() == made + 1 && fake_ndi_sender_count() == 1 && sender_id("Test Out") == 0);
		CHECK(wait_until([&] { return output_ndi_name() == std::string(FAKE_NDI_HOST) + " (Closed Name)"; }, 3000));
		// and back to the name that the rest of the test uses
		fake_menu_click(0);
		win = fake_window_source();
		signal_handler_connect(obs_source_get_signal_handler(win), "update_properties", on_update_properties, nullptr);
		type_name("Test Out");
		obs_properties_t *props = obs_source_properties(win);
		CHECK(obs_property_button_clicked(obs_properties_get(props, "use_name"), nullptr));
		obs_properties_destroy(props);
		CHECK(wait_until([] { return sender_id("Test Out") != 0; }, 4000));
		sleep_pumping(300);
		CHECK(fake_ndi_sender_count() == 1 && sender_id("Closed Name") == 0);
		sid = sender_id("Test Out");
	}

	step("off and on at once: the new source waits until the old one of the same name is gone");
	{
		fake_ndi_set_destroy_delay_ms(400);
		const int old_id = sid;
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", false); });
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", true); });
		int most = 0;
		const int64_t until = now_ms() + 2500;
		while (now_ms() < until) {
			pump();
			most = std::max(most, fake_ndi_sender_count());
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		CHECKM(most <= 1, "two NDI sources of one name at once: " + std::to_string(most));
		CHECKM(fake_ndi_duplicate_creates() == 0, "a source was made under a name that NDI still had");
		CHECK(wait_until([&] { return fake_ndi_sender_last() != old_id && fake_ndi_sender_count() == 1; }, 4000));
		CHECK(sinfo(old_id).alive == 0);
		fake_ndi_set_destroy_delay_ms(0);
		sid = fake_ndi_sender_last();
		CHECK(wait_until([&] { return output_ndi_name() == sinfo(sid).full_name; }, 3000));
		CHECK(fake_ndi_error_count() == 0);
	}

	step("the source's thread is faster than the code that starts it: the window still gets from Starting to Ready");
	{
		int good = 0;
		std::string text;
		for (; good < 5; good++) {
			edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", false); });
			CHECK(wait_until([] { return fake_ndi_sender_count() == 0; }, 4000)); // nothing holds the new thread back
			const int paused = g_paused_starts;
			g_start_pause_ms = 50;
			edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", true); });
			g_start_pause_ms = 0;
			CHECK(g_paused_starts == paused + 1);
			if (!wait_until([] { return !output_ndi_name().empty(); }, 4000) ||
			    !wait_until([&] { return contains(text = output_stats().text, "Ready, nobody is watching"); }, 4000))
				break;
		}
		CHECKM(good == 5, "start " + std::to_string(good) + " stays at: " + text);
		CHECK(wait_until([] { return fake_ndi_sender_count() == 1; }, 4000));
		sid = fake_ndi_sender_last();
		CHECK(output_ndi_name() == sinfo(sid).full_name);
		CHECK(fake_ndi_error_count() == 0);
	}

	step("settings are kept in the module's config folder, with the clean name");
	{
		obs_data_t *d = obs_data_create_from_json_file(settings_json.c_str());
		CHECK(d != nullptr);
		if (d) {
			CHECK(std::string(obs_data_get_string(d, "name")) == "Test Out");
			CHECK(obs_data_get_int(d, "fps") == 30);
			CHECK(obs_data_get_bool(d, "start_with_obs"));
			CHECK(!obs_data_get_bool(d, "half_size"));
			obs_data_release(d);
		}
	}

	step("the first receiver: callbacks attach, 30 of 60 pictures, OBS's format, the window shows it by itself");
	g_feeder->level = 200;
	g_feeder->alevel = 0.25f;
	const int updates_before = g_update_signals;
	fake_ndi_set_watchers(sid, 1);
	CHECK(wait_until([] { return output_debug().attached; }, 3000));
	CHECK(obs_video_active());
	CHECK(wait_until([&] { return sinfo(sid).video_frames >= 5 && sinfo(sid).audio_frames >= 5; }, 3000));
	CHECK(wait_until([&] { return g_update_signals > updates_before; }, 2000));
	CHECK(wait_until([&] { return contains(prop_text(win, "state"), "Sending 360p30, about "); }, 3000));
	{
		const int64_t f0 = sinfo(sid).video_frames, a0 = sinfo(sid).audio_frames;
		const uint32_t t0 = obs_total();
		const OutputDebug c0 = output_debug();
		const int64_t s0 = now_ms();
		sleep_pumping(2000);
		const int64_t f1 = sinfo(sid).video_frames, a1 = sinfo(sid).audio_frames;
		const uint32_t t1 = obs_total();
		const OutputDebug c1 = output_debug();
		const double ratio = (double)(f1 - f0) / (double)(t1 - t0);
		std::printf("    NDI pictures %lld of OBS's %u frames (ratio %.2f), sound blocks %lld in 2 s\n", (long long)(f1 - f0),
			    t1 - t0, ratio, (long long)(a1 - a0));
		check_share(c0, c1, f1 - f0, t1 - t0, 0.42, 0.58, 0.75);
		// All the sound that OBS gives goes out. How much that is in two seconds is up to OBS, not to us: on a busy PC it
		// holds sound back.
		check_sound(c0, c1, a1 - a0, now_ms() - s0);
		Pic p = newest_picture(sid);
		CHECK(p.ok);
		CHECK(p.v.xres == 640 && p.v.yres == 360);
		CHECK(p.v.fourcc == 0x3231564Eu); // NV12 as OBS has it
		CHECK(p.v.frame_rate_n == 60 && p.v.frame_rate_d == 2);
		CHECK(p.v.stride_ok && p.v.line_stride == 640);
		CHECK(p.v.format_type == 1);
		CHECKM(std::fabs(p.y - limited(200)) < 6, "luma " + std::to_string(p.y) + " wanted " + std::to_string(limited(200)));
		CHECKM(p.chroma < 4, "chroma " + std::to_string(p.chroma));
		CHECK(wait_until([&] { AudioPeek a = newest_audio(sid); return a.ok && std::fabs(a.mean - 0.25) < 0.01; }, 4000));
		AudioPeek ap = newest_audio(sid);
		CHECK(ap.ok);
		CHECK(ap.a.kind == 3 && ap.a.no_channels == 2 && ap.a.sample_rate == 48000);
		CHECK(ap.a.no_samples > 0 && ap.a.no_samples <= 1024);
		CHECK(ap.a.channel_stride_in_bytes == ap.a.no_samples * 4);
		CHECKM(std::fabs(ap.mean - 0.25) < 0.01, "sound level " + std::to_string(ap.mean));
		// picture and sound carry OBS's time on one clock
		const int64_t now100 = (int64_t)(os_gettime_ns() / 100);
		CHECKM(std::llabs(now100 - p.v.timecode) < 20000000, "video time code off by " + std::to_string((now100 - p.v.timecode) / 10000) + " ms");
		CHECKM(std::llabs(now100 - ap.a.timecode) < 20000000, "audio time code off by " + std::to_string((now100 - ap.a.timecode) / 10000) + " ms");
		CHECK(std::llabs(ap.a.timecode - p.v.timecode) < 20000000); // OBS itself holds sound back by up to a second on a busy PC
		// the gap between sound and picture is measured on arrival
		const OutputDebug dl = output_debug();
		std::printf("    time stamp age on arrival: pictures %lld us, sound %lld us, sound behind %d ms\n",
			    (long long)(dl.video_lag_ns / 1000), (long long)(dl.audio_lag_ns / 1000), dl.sound_behind_ms);
		CHECK(dl.video_lag_ns != INT64_MIN && dl.audio_lag_ns != INT64_MIN);
		// the time codes of the pictures go up by 1/30 s, or by a multiple where a busy PC left pictures out. The one
		// before is asked for by its number: "the last but one" could be a newer picture by the second call.
		int single = 0, odd = 0;
		int64_t odd_step = 0;
		FakeNdiSentVideo v1, v2;
		CHECK(fake_ndi_sender_video(sid, -1, &v2) && v2.index >= 30);
		for (int i = 0; i < 30 && fake_ndi_sender_video(sid, v2.index - 1, &v1); i++, v2 = v1) {
			const int64_t step100 = v2.timecode - v1.timecode;
			const int64_t rest = std::llabs(step100 - (step100 + 166667) / 333333 * 333333);
			if (step100 < 300000 || rest > 33333) {
				odd++;
				odd_step = step100;
			} else if (step100 < 380000) {
				single++;
			}
		}
		CHECKM(odd == 0, "a step of " + std::to_string(odd_step));
		CHECKM(single >= 5, "only " + std::to_string(single) + " of 30 steps are 1/30 s");
		OutputDebug d = output_debug();
		CHECK(d.attaches == 1 && d.threads_alive == 3 + 1); // watch, two senders, the window's thread
		CHECK(threads_named("ntj-ndi-tx") == 2 && threads_named("ntj-ndi-tx-snd") == 1);
		CHECKM(d.video_cb_max_ns < kCallbackMaxNs, "the callback took " + std::to_string(d.video_cb_max_ns / 1000) + " us at most");
		const OutputStats st = output_stats();
		CHECK(st.enabled && st.sending && st.receivers == 1 && st.width == 640 && st.height == 360);
		CHECK(std::fabs(st.fps - 30) < 0.01);
		CHECK(st.network_kbps > 0 && st.sent > 0);
	}
	CHECK(fake_ndi_error_count() == 0);
	CHECK(g_touched == 0 && g_overlap == 0);

	step("the picture follows the source");
	g_feeder->level = 60;
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && std::fabs(p.y - limited(60)) < 6; }, 3000));
	g_feeder->level = 200;

	step("60 pictures a second: settings apply without restarting OBS");
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "fps", 60); });
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.frame_rate_n == 60 && p.v.frame_rate_d == 1; }, 3000));
	{
		sleep_pumping(500);
		const int64_t f0 = sinfo(sid).video_frames;
		const uint32_t t0 = obs_total();
		const OutputDebug c0 = output_debug();
		sleep_pumping(2000);
		const int64_t f1 = sinfo(sid).video_frames;
		const uint32_t t1 = obs_total();
		const OutputDebug c1 = output_debug();
		std::printf("    NDI pictures per OBS frame at 60: %.2f\n", (double)(f1 - f0) / (double)(t1 - t0));
		// The sending thread gives way to OBS: with one busy core a third of the 60 pictures was left out.
		check_share(c0, c1, f1 - f0, t1 - t0, 0.85, 1.05, 0.5);
		CHECK(output_debug().attaches == 2);
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "360p60"); }, 2000));
	}
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "fps", 30); });
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.frame_rate_d == 2; }, 3000));

	step("sound: +20 dB is ten times, back to as in OBS");
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "sound_mode", 1); });
	CHECK(wait_until([&] { AudioPeek a = newest_audio(sid); return a.ok && std::fabs(a.mean - 2.5) < 0.1; }, 3000));
	CHECK(output_debug().attaches == 3); // the level needs no new attach
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "sound_mode", 0); });
	CHECK(wait_until([&] { AudioPeek a = newest_audio(sid); return a.ok && std::fabs(a.mean - 0.25) < 0.01; }, 3000));
	CHECK(output_debug().attaches == 3);

	step("a slow NDI drops pictures and never delays OBS, sound goes on");
	g_video_delay_us = 120000; // 120 ms for every picture
	g_feeder->ramp = true;
	{
		sleep_pumping(300);
		const uint32_t sk0 = obs_skipped();
		const uint32_t tt0 = obs_total();
		const FakeNdiSendInfo i0 = sinfo(sid);
		const OutputDebug d0 = output_debug();
		const int64_t s0 = now_ms();
		sleep_pumping(3000);
		const FakeNdiSendInfo i1 = sinfo(sid);
		const OutputDebug d1 = output_debug();
		const uint32_t sk1 = obs_skipped();
		const uint32_t tt1 = obs_total();
		const double per_s = (double)(i1.video_frames - i0.video_frames) / 3.0;
		std::printf("    slow NDI: %.1f pictures a second sent, %llu dropped, OBS skipped %u of %u frames, sound blocks %lld, callback max %llu us\n",
			    per_s, (unsigned long long)(d1.dropped - d0.dropped), sk1 - sk0, tt1 - tt0,
			    (long long)(i1.audio_frames - i0.audio_frames), (unsigned long long)(d1.video_cb_max_ns / 1000));
		CHECK(per_s > 5 && per_s < 10);
		CHECK(d1.dropped - d0.dropped > 20);
		// A callback that waited for the picture in NDI's hands would cost OBS most of its frames; a few are the PC's.
		CHECKM(sk1 - sk0 <= (tt1 - tt0) / 10, "OBS skipped " + std::to_string(sk1 - sk0) + " frames");
		CHECK(tt1 - tt0 > 60);
		check_sound(d0, d1, i1.audio_frames - i0.audio_frames, now_ms() - s0); // sound is not held up by the picture
		CHECK(d1.audio_dropped == d0.audio_dropped);
		CHECKM(d1.video_cb_max_ns < kCallbackMaxNs, "the callback took " + std::to_string(d1.video_cb_max_ns / 1000) + " us");
		CHECKM(g_touched == 0, "a picture was changed while NDI had it: " + std::to_string(g_touched.load()));
		CHECK(g_overlap == 0);
		CHECK(g_sends > 20);
	}
	g_video_delay_us = 0;
	g_feeder->ramp = false;
	g_feeder->level = 200;
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && std::fabs(p.y - limited(200)) < 6; }, 3000));
	CHECK(fake_ndi_error_count() == 0);

	step("OBS locks its video while the callbacks are on: a plain reset is refused");
	{
		obs_video_info other = make_ovi(800, 450, 60, VIDEO_FORMAT_NV12);
		CHECK(obs_reset_video(&other) != OBS_VIDEO_SUCCESS);
	}

	step("a receiver goes and comes back within ten seconds: nothing changes");
	fake_ndi_set_watchers(sid, 0);
	sleep_pumping(1500);
	CHECK(output_debug().attached && output_debug().detaches == 2);
	fake_ndi_set_watchers(sid, 1);
	sleep_pumping(800);
	CHECK(output_debug().attached && output_debug().attaches == 3 && output_debug().detaches == 2);

	step("profile change with another size: callbacks are off when the handler returns, attached again with the new size");
	{
		const uint64_t att = output_debug().attaches;
		fire(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
		CHECK(!obs_video_active());           // gone before the handler returned
		CHECK(!output_debug().attached);
		obs_video_info other = make_ovi(800, 450, 60, VIDEO_FORMAT_NV12);
		CHECK(obs_reset_video(&other) == OBS_VIDEO_SUCCESS);
		set_picture_size(800, 450);
		sleep_pumping(700); // the receiver is still there, but OBS is changing: nothing attaches
		CHECK(!output_debug().attached && !obs_video_active());
		fire(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		CHECK(wait_until([] { return output_debug().attached; }, 3000));
		CHECK(output_debug().attaches == att + 1);
		CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.xres == 800 && p.v.yres == 450; }, 3000));
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "450p30"); }, 3000));
		Pic p = newest_picture(sid);
		CHECK(p.v.line_stride == 800);
		CHECK(std::fabs(p.y - limited(200)) < 6);
		// the same for the scene collection
		fire(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING);
		CHECK(!obs_video_active() && !output_debug().attached);
		fire(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
		CHECK(wait_until([] { return output_debug().attached; }, 3000));
	}

	step("other colour formats: I420 and BGRA go out as they are, the rest gets the advice");
	CHECK(change_video(640, 360, 60, VIDEO_FORMAT_I420) == OBS_VIDEO_SUCCESS);
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.fourcc == 0x30323449u && p.v.xres == 640; }, 3000));
	{
		Pic p = newest_picture(sid);
		CHECKM(std::fabs(p.y - limited(200)) < 6 && p.chroma < 4, "I420 luma " + std::to_string(p.y));
		CHECK(p.v.line_stride == 640);
	}
	CHECK(change_video(640, 360, 60, VIDEO_FORMAT_BGRA) == OBS_VIDEO_SUCCESS);
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.fourcc == kBgrx && p.v.xres == 640; }, 3000));
	{
		Pic p = newest_picture(sid);
		CHECK(p.v.fourcc != kBgra);
		CHECKM(std::fabs(p.y - 200) < 8, "BGRX grey " + std::to_string(p.y));
		CHECK(p.v.line_stride == 640 * 4);
	}
	{
		const uint64_t att = output_debug().attaches;
		CHECK(change_video(640, 360, 60, VIDEO_FORMAT_I444) == OBS_VIDEO_SUCCESS);
		const int64_t frames = sinfo(sid).video_frames; // the callbacks are off: at most what was still waiting follows
		sleep_pumping(2500);
		CHECK(!output_debug().attached && !obs_video_active());
		CHECK(output_debug().attaches == att);
		CHECKM(sinfo(sid).video_frames <= frames + 2, "pictures went out in a format that is not supported");
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "Set Color Format to NV12"); }, 3000));
		CHECK(contains(output_stats().text, "Set Color Format to NV12"));
		// OBS is set right again: the next look attaches
		CHECK(change_video(640, 360, 60, VIDEO_FORMAT_NV12) == OBS_VIDEO_SUCCESS);
		CHECK(wait_until([] { return output_debug().attached; }, 5000));
		CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.fourcc == 0x3231564Eu; }, 3000));
	}

	step("1280x720: scaled on our own thread, the full size is not sent");
	CHECK(change_video(1280, 800, 60, VIDEO_FORMAT_NV12) == OBS_VIDEO_SUCCESS);
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.xres == 1280 && p.v.yres == 800; }, 4000));
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "size_mode", 1); });
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.xres == 1152 && p.v.yres == 720; }, 4000));
	{
		Pic p = newest_picture(sid);
		CHECK(p.v.line_stride == 1152 && p.v.fourcc == 0x3231564Eu);
		CHECKM(std::fabs(p.y - limited(200)) < 6 && p.chroma < 4, "scaled luma " + std::to_string(p.y));
		CHECK(wait_until([&] { return contains(prop_text(win, "state"), "720p30"); }, 3000));
		obs_properties_t *props = obs_source_properties(win);
		obs_property_t *sz = obs_properties_get(props, "size_mode");
		bool text_ok = false;
		for (size_t i = 0; sz && i < obs_property_list_item_count(sz); i++)
			if (contains(obs_property_list_item_name(sz, i), "less network, not less processor"))
				text_ok = true;
		CHECK(text_ok);
		obs_properties_destroy(props);
	}
	edit_window(win, [](obs_data_t *d) { obs_data_set_int(d, "size_mode", 0); });
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.xres == 1280; }, 4000));
	CHECK(change_video(640, 360, 60, VIDEO_FORMAT_NV12) == OBS_VIDEO_SUCCESS);
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && p.v.xres == 640 && output_debug().attached; }, 4000));

	step("on and off fast, by window and by hotkey: ends in the state asked for, nothing stays behind");
	{
		const obs_hotkey_id hk = find_hotkey("ntj_ndi_output.toggle");
		obs_hotkey_enable_callback_rerouting(true);
		for (int i = 0; i < 40; i++) {
			edit_window(win, [i](obs_data_t *d) { obs_data_set_bool(d, "enabled", i % 2 == 1); });
			if (i % 5 == 0)
				sleep_pumping(3);
		}
		// 40 changes, the last one is "on"
		CHECK(wait_until([] { return output_stats().enabled; }, 2000));
		sleep_pumping(500);
		CHECK(output_stats().enabled);
		for (int i = 0; i < 3; i++) {
			obs_hotkey_trigger_routed_callback(hk, true);
			obs_hotkey_trigger_routed_callback(hk, false);
		}
		CHECK(wait_until([] { return !output_stats().enabled; }, 3000)); // three presses: off
		CHECK(wait_until([] { return fake_ndi_sender_count() == 0 && !obs_video_active(); }, 6000));
		CHECK(wait_until([] { return threads_named("ntj-ndi-watch") == 0 && threads_named("ntj-ndi-tx") == 0; }, 6000));
		CHECK(output_ndi_name().empty());
		obs_hotkey_trigger_routed_callback(hk, true);
		CHECK(wait_until([] { return output_stats().enabled; }, 3000));
		CHECK(wait_until([] { return fake_ndi_sender_count() == 1; }, 4000));
		sid = fake_ndi_sender_last();
		fake_ndi_set_watchers(sid, 1);
		CHECK(wait_until([] { return output_debug().attached; }, 4000));
		CHECK(fake_ndi_error_count() == 0);
		CHECK(wait_until([&] { return sinfo(sid).video_frames > 3; }, 3000));
		// the hotkey keeps its binding in the scene collection's data
		obs_data_t *sd = obs_data_create();
		{
			std::vector<std::pair<obs_frontend_save_cb, void *>> cbs;
			{
				std::lock_guard<std::mutex> lk(g_cb_mx);
				cbs = g_save_cbs;
			}
			CHECK(cbs.size() == 1);
			for (auto &c : cbs)
				c.first(sd, true, c.second);
		}
		CHECK(obs_data_has_user_value(sd, "ntj_ndi_output_hotkey"));
		obs_data_release(sd);

		// Loading a scene collection from before this plugin (no entry) keeps the key; an empty list removes it.
		auto bindings = [&] {
			obs_data_array_t *a = obs_hotkey_save(hk);
			const size_t n = obs_data_array_count(a);
			obs_data_array_release(a);
			return n;
		};
		auto load_collection = [&](obs_data_t *data) {
			std::vector<std::pair<obs_frontend_save_cb, void *>> cbs;
			{
				std::lock_guard<std::mutex> lk(g_cb_mx);
				cbs = g_save_cbs;
			}
			for (auto &c : cbs)
				c.first(data, false, c.second);
		};
		obs_key_combination_t combo = {0, OBS_KEY_F9};
		obs_hotkey_load_bindings(hk, &combo, 1);
		CHECK(bindings() == 1);
		obs_data_t *old_collection = obs_data_create();
		load_collection(old_collection);
		CHECK(bindings() == 1);
		obs_data_array_t *none = obs_data_array_create();
		obs_data_set_array(old_collection, "ntj_ndi_output_hotkey", none);
		obs_data_array_release(none);
		load_collection(old_collection);
		CHECK(bindings() == 0);
		obs_data_release(old_collection);
	}

	step("nobody watches for ten seconds: the callbacks go, one black picture is the last");
	{
		sid = fake_ndi_sender_last();
		g_feeder->level = 200;
		CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && std::fabs(p.y - limited(200)) < 6; }, 3000));
		fake_ndi_set_watchers(sid, 0);
		const int64_t t0 = now_ms();
		CHECK(!wait_until([] { return !output_debug().attached; }, 9000));
		CHECK(wait_until([] { return !output_debug().attached; }, 3000));
		const int64_t gone = now_ms() - t0;
		std::printf("    callbacks taken off OBS %lld ms after the last receiver\n", (long long)gone);
		CHECK(gone >= 9500 && gone < 12500); // counted from the last look that saw a receiver, a little before t0
		CHECK(!obs_video_active());
		CHECK(wait_until([] { return threads_named("ntj-ndi-tx") == 0; }, 3000));
		CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && std::fabs(p.y - 16) < 1.5 && p.chroma < 1.5; }, 2000));
		const int64_t frames = sinfo(sid).video_frames;
		const uint64_t cb = output_debug().video_cb_calls;
		sleep_pumping(700);
		CHECK(sinfo(sid).video_frames == frames);
		CHECK(output_debug().video_cb_calls == cb);
		CHECK(contains(prop_text(win, "state"), "Ready, nobody is watching"));
	}

	step("a new receiver finds a working source again");
	fake_ndi_set_watchers(sid, 1);
	CHECK(wait_until([] { return output_debug().attached; }, 3000));
	CHECK(wait_until([&] { Pic p = newest_picture(sid); return p.ok && std::fabs(p.y - limited(200)) < 6; }, 3000));

	step("closing OBS while it sends: callbacks off, threads ended, then the NDI source is destroyed");
	{
		const int64_t c0 = now_ms();
		fire(OBS_FRONTEND_EVENT_EXIT);
		const int64_t took = now_ms() - c0;
		std::printf("    EXIT took %lld ms\n", (long long)took);
		CHECK(took < 3000);
		CHECK(!obs_video_active());
		CHECK(fake_ndi_sender_count() == 0);
		CHECK(threads_named("ntj-ndi") == 0);
		CHECK(output_debug().threads_alive == 0);
		CHECK(fake_ndi_error_count() == 0);
		CHECK(output_ndi_name().empty());
		FakeNdiSendInfo i = sinfo(sid);
		CHECK(i.alive == 0);
		// nothing of it runs any more: no task, no event, no hotkey starts it again
		const int made = fake_ndi_sender_last();
		const obs_hotkey_id hk = find_hotkey("ntj_ndi_output.toggle");
		CHECK(hk == OBS_INVALID_HOTKEY_ID);
		fire(OBS_FRONTEND_EVENT_FINISHED_LOADING);
		edit_window(win, [](obs_data_t *d) { obs_data_set_bool(d, "enabled", true); });
		sleep_pumping(500);
		CHECK(fake_ndi_sender_last() == made && fake_ndi_sender_count() == 0 && !obs_video_active());
		shut_down_output(); // obs_module_unload comes after EXIT
	}
	fake_close_window();
	obs_source_release(win);

	step("shut libobs down, nothing leaks");
	g_feeder->run = false; // its threads must not call OBS while OBS shuts down
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	obs_set_output_source(0, nullptr);
	obs_source_release(feeder_src);
	obs_shutdown();
	CHECK(threads_named("ntj-ndi") == 0);
	long leaks = bnum_allocs();
	CHECK(leaks == 0);
	if (leaks)
		std::printf("    %ld leaked allocations\n", leaks);
	XCloseDisplay(dpy);
	std::filesystem::remove_all(g_tmp);

	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
