// An own OBS source that receives one NDI camera (see camera.hpp). One receive thread per source; the NDI library
// is only ever called from that thread and from the finder thread, never from OBS's video or user interface thread.
#include "camera.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <graphics/graphics.h>
#include <media-io/video-io.h>
#include <obs.h>
#include <util/platform.h>

#include "clock.hpp"
#include "output.hpp"
#include "runtime.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#endif

#if __has_include("version.hpp")
#include "version.hpp"
#endif
#ifndef NTJ_OBS_MCAM_VERSION
#define NTJ_OBS_MCAM_VERSION "0"
#endif

#define LOG_PREFIX "[ntj-obs-mcam] "

namespace ntj::ndi {

// Settings of this source; the first three are in camera.hpp.
static constexpr char kFormat[] = "ntj_format";         // 0 automatic, 1 UYVY, 2 BGRX
static constexpr char kColorSpace[] = "ntj_colorspace"; // 0 automatic, 1 BT.601, 2 BT.709, 3 BT.2020
static constexpr char kSmooth[] = "ntj_smooth";         // bool: buffered, instead of the lowest delay
static constexpr char kGain[] = "ntj_gain_db";
static constexpr char kHardware[] = "ntj_hw_decode";
static constexpr char kAudioOn[] = "ndi_audio"; // DistroAV's 'Enable audio'; a missing key means on
static constexpr char kLastWidth[] = "ntj_last_cx"; // the size of the last picture, so that a scene item keeps its place
static constexpr char kLastHeight[] = "ntj_last_cy";

enum Format { kFormatAuto = 0, kFormatUyvy = 1, kFormatBgrx = 2 };

namespace detail {

struct Timing {
	std::atomic<int> hidden_grace_ms{10000}; // not showing for this long: disconnect
	std::atomic<int> lost_hold_ms{4000};     // no picture for this long: an empty picture
	std::atomic<int> capture_ms{100};        // timeout of one capture call
	std::atomic<int> stop_limit_ms{3000};    // stop_all_cameras waits this long for all together
	std::atomic<int> finder_lease_ms{30000}; // the finder runs this long after a properties window or Refresh
	std::atomic<int> address_wait_ms{700};   // start window of the process: connections that begin in it wait this long for their address
};
Timing &timing()
{
	static Timing t;
	return t;
}

static std::string lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	return s;
}

// OBS draws in software on this "graphics card": its colour conversion is then the largest cost.
bool is_software_renderer(const std::string &name)
{
	const std::string l = lower(name);
	if (l.find("basic render driver") != std::string::npos || l.find("software rasterizer") != std::string::npos)
		return true;
	std::string token;
	auto is_soft = [](const std::string &t) {
		return t == "warp" || t == "llvmpipe" || t == "softpipe" || t == "swrast";
	};
	for (char c : l + " ") {
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			token += c;
		} else {
			if (is_soft(token))
				return true;
			token.clear();
		}
	}
	return false;
}

// Names come from the network or from a scene file: no control characters, no characters that reorder the text,
// valid UTF-8, at most 255 bytes.
std::string clean_name(const char *s)
{
	std::string out;
	if (!s)
		return out;
	const unsigned char *p = reinterpret_cast<const unsigned char *>(s);
	while (*p && out.size() < 255) {
		uint32_t cp;
		int len;
		if (*p < 0x80) {
			cp = *p;
			len = 1;
		} else if ((*p & 0xE0) == 0xC0) {
			cp = *p & 0x1F;
			len = 2;
		} else if ((*p & 0xF0) == 0xE0) {
			cp = *p & 0x0F;
			len = 3;
		} else if ((*p & 0xF8) == 0xF0) {
			cp = *p & 0x07;
			len = 4;
		} else {
			p++; // a stray byte
			continue;
		}
		bool ok = true;
		for (int i = 1; i < len; i++) {
			if ((p[i] & 0xC0) != 0x80) {
				ok = false;
				break;
			}
			cp = (cp << 6) | (p[i] & 0x3F);
		}
		if (!ok) {
			p++;
			continue;
		}
		const char *start = reinterpret_cast<const char *>(p);
		p += len;
		static const uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
		if (len > 1 && cp < kMin[len])
			continue; // longer than needed
		if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
			continue;
		if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
			continue;
		if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) ||
		    cp == 0xFEFF)
			continue;
		if (out.size() + static_cast<size_t>(len) > 255)
			break;
		out.append(start, static_cast<size_t>(len));
	}
	return out;
}

std::string html_escape(const std::string &s)
{
	std::string o;
	for (char c : s) {
		switch (c) {
		case '&': o += "&amp;"; break;
		case '<': o += "&lt;"; break;
		case '>': o += "&gt;"; break;
		case '"': o += "&quot;"; break;
		case '\'': o += "&#39;"; break;
		default: o += c;
		}
	}
	return o;
}

} // namespace detail

namespace {

using detail::timing;

// ------------------------------------------------------------------------------------------------- time, names

int64_t now_ns()
{
	return static_cast<int64_t>(os_gettime_ns());
}

void set_current_thread_name(const char *name)
{
#ifdef _WIN32
	using Fn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
	HMODULE k = GetModuleHandleW(L"kernel32.dll");
	Fn fn = k ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(k, "SetThreadDescription"))) : nullptr;
	if (fn) {
		wchar_t w[32] = {};
		for (size_t i = 0; i + 1 < 32 && name[i]; i++)
			w[i] = static_cast<wchar_t>(static_cast<unsigned char>(name[i]));
		fn(GetCurrentThread(), w);
	}
#elif defined(__APPLE__)
	pthread_setname_np(name); // only a thread itself can do it
#else
	pthread_setname_np(pthread_self(), name);
#endif
}

// A thread of ours that is still running when the module goes cannot be stopped. Keep the module's code in memory then.
void pin_module()
{
#ifdef _WIN32
	HMODULE h = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			   reinterpret_cast<LPCWSTR>(reinterpret_cast<void *>(&pin_module)), &h);
#else
	Dl_info info;
	if (dladdr(reinterpret_cast<void *>(&pin_module), &info) && info.dli_fname)
		dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE); // fails for a program, which needs no pin
#endif
}

// ------------------------------------------------------------------------------------------------- state

enum class State : int {
	Starting,
	NoRuntime,
	NoName,
	Hidden,
	Connecting,
	Receiving,
	Lost,
	NoPicture, // connected, but no pictures (and not a lost connection)
	Skipped,   // the camera sends something that cannot be shown
	Failed,
	Stopped,
};

struct Settings {
	std::string name;
	bool keep_ready = false;
	int format = kFormatAuto;
	int colorspace = 0;
	bool smooth = false;
	bool audio = true;
	float gain_db = 0.0f;
	bool hardware = false;
};

std::string fourcc_text(uint32_t cc)
{
	std::string s;
	for (int i = 0; i < 4; i++) {
		char c = static_cast<char>((cc >> (8 * i)) & 0xFF);
		s += ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? c : '?';
	}
	return s;
}

struct Cam {
	explicit Cam(int n) : number(n) {}

	const int number;

	// What OBS gave us. `src` is only used with out_mx held, and is set to null in destroy().
	std::mutex out_mx;
	obs_source_t *src = nullptr;
	obs_source_t *owner = nullptr; // the same, set once before the thread starts; only for calls that OBS makes on a live source

	std::atomic<bool> showing{false};
	std::atomic<bool> active{false};
	std::atomic<int> preview{-1}; // camera_set_preview; -1: never called
	std::atomic<int64_t> hidden_since{0};
	std::atomic<int64_t> props_until{0}; // a properties window was opened lately: refresh its list when cameras come

	std::mutex mx; // settings and wake-up
	std::condition_variable cv;
	bool wake = false;
	Settings settings;
	uint32_t gen = 1; // 1: the source has not read its settings yet

	std::atomic<bool> stop{false};
	std::atomic<bool> finished{false};
	std::atomic<bool> has_thread{false}; // `th` is started and not joined yet
	std::thread th;

	// g_mx held (or the thread was never shared)
	void join()
	{
		if (th.joinable())
			th.join();
		has_thread = false;
	}

	std::atomic<int> state{static_cast<int>(State::Starting)};
	std::atomic<uint32_t> skipped_fourcc{0};
	std::atomic<uint32_t> width{0}, height{0};
	std::atomic<uint32_t> known_w{0}, known_h{0}; // the size that get_width() tells; the last picture's, also when it is gone
	std::atomic<int> fps_x10{0};
	std::atomic<uint64_t> received{0}, dropped{0}, ndi_dropped{0};
	std::atomic<int> format_used{0}; // for the text: 1 UYVY, 2 BGRX, 3 other

	void poke()
	{
		{
			std::lock_guard<std::mutex> lk(mx);
			wake = true;
		}
		cv.notify_one();
	}
	void wait(int ms)
	{
		std::unique_lock<std::mutex> lk(mx);
		cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return wake || stop.load(); });
		wake = false;
	}
	void request_stop()
	{
		stop = true;
		poke();
	}
};

std::mutex g_mx; // the lists below
// Never destroyed: a Cam owns a std::thread, and a thread that is still joinable when the static objects are
// destroyed at the end of the process makes ~thread call std::terminate. A stuck thread would do that to OBS.
auto &g_cams = *new std::unordered_map<obs_source_t *, std::shared_ptr<Cam>>;
auto &g_retired = *new std::vector<std::shared_ptr<Cam>>; // sources that are gone; their thread may still be running
auto &g_leaked = *new std::vector<std::shared_ptr<Cam>>;  // threads that did not stop within the limit
std::atomic<bool> g_stopping{false};
std::atomic<int64_t> g_start_deadline{0}; // end of the start window of this process; 0: no connection has begun yet
std::atomic<int> g_counter{0};

struct Handle {
	std::shared_ptr<Cam> cam;
};

// Joins the threads that are done. g_mx held.
void reap_locked()
{
	for (auto it = g_retired.begin(); it != g_retired.end();) {
		if ((*it)->finished) {
			(*it)->join();
			it = g_retired.erase(it);
		} else {
			++it;
		}
	}
	for (auto it = g_leaked.begin(); it != g_leaked.end();) {
		if ((*it)->finished) {
			(*it)->join();
			it = g_leaked.erase(it);
		} else {
			++it;
		}
	}
}

// ------------------------------------------------------------------------------------------------- the finder

struct Finder {
	std::mutex mx;
	std::condition_variable cv;
	std::vector<std::string> names;
	std::map<std::string, std::string> urls; // name -> address, as the library lists them now
	int64_t lease_until = 0;
	bool running = false; // a thread is there and has not decided to stop
	std::thread th;
	std::atomic<bool> stop{false};
	std::atomic<bool> finished{true};
	std::atomic<int> runs{0};
	std::atomic<int> shown_runtime{-1}; // the RuntimeState that a properties window was last drawn with

	void poke();
	std::vector<std::string> snapshot()
	{
		std::lock_guard<std::mutex> lk(mx);
		return names;
	}
	bool lists(const std::string &name)
	{
		std::lock_guard<std::mutex> lk(mx);
		return std::find(names.begin(), names.end(), name) != names.end();
	}
	std::string address_of(const std::string &name)
	{
		std::lock_guard<std::mutex> lk(mx);
		auto it = urls.find(name);
		return it == urls.end() ? std::string() : it->second;
	}
	void request_stop()
	{
		stop = true;
		cv.notify_all();
	}
	void run();
};

Finder &finder()
{
	static Finder *f = new Finder; // lives until the process ends: a stuck thread may still use it
	return *f;
}


int64_t finder_lease_ns()
{
	return static_cast<int64_t>(timing().finder_lease_ms) * 1000000LL;
}

void notify_properties();

void Finder::run()
{
	set_current_thread_name("ntj-ndi-find");
	try {
		const NDIlib_v5 *ndi = nullptr;
		NDIlib_find_instance_t inst = nullptr;
		std::vector<std::string> last;
		bool first = true;
		for (;;) {
			{
				std::unique_lock<std::mutex> lk(mx);
				if (stop || now_ns() > lease_until) {
					running = false;
					break;
				}
			}
			if (!ndi) {
				RuntimeInfo ri = runtime_info();
				if (ri.state != RuntimeState::Ready)
					ri = load_runtime();
				// A window that was drawn before the runtime was tried (or before it was installed) says
				// something else now.
				const int st = static_cast<int>(ri.state);
				if (shown_runtime.exchange(st) != st)
					notify_properties();
				ndi = ri.state == RuntimeState::Ready ? api() : nullptr;
				if (!ndi) {
					std::unique_lock<std::mutex> lk(mx);
					cv.wait_for(lk, std::chrono::milliseconds(1000), [&] { return stop.load(); });
					continue;
				}
			}
			if (!inst) {
				NDIlib_find_create_t cfg;
				cfg.show_local_sources = true;
				cfg.p_groups = nullptr;
				cfg.p_extra_ips = nullptr;
				inst = ndi->find_create_v2(&cfg);
				if (!inst) {
					std::unique_lock<std::mutex> lk(mx);
					cv.wait_for(lk, std::chrono::milliseconds(1000), [&] { return stop.load(); });
					continue;
				}
			}
			bool changed = ndi->find_wait_for_sources(inst, 500);
			if (!changed && !first)
				continue;
			first = false;
			uint32_t n = 0;
			const NDIlib_source_t *list = ndi->find_get_current_sources(inst, &n);
			std::vector<std::string> now;
			std::map<std::string, std::string> now_urls;
			for (uint32_t i = 0; list && i < n && now.size() < 512; i++) {
				std::string name = detail::clean_name(list[i].p_ndi_name);
				if (name.empty())
					continue;
				now.push_back(name);
				if (list[i].p_url_address && *list[i].p_url_address && std::strlen(list[i].p_url_address) < 256)
					now_urls[name] = list[i].p_url_address;
			}
			std::sort(now.begin(), now.end());
			now.erase(std::unique(now.begin(), now.end()), now.end());
			{
				std::lock_guard<std::mutex> lk(mx);
				urls = std::move(now_urls);
			}
			if (now != last) {
				last = now;
				{
					std::lock_guard<std::mutex> lk(mx);
					names = now;
				}
				notify_properties();
			}
		}
		if (inst)
			ndi->find_destroy(inst);
	} catch (...) {
		std::lock_guard<std::mutex> lk(mx);
		running = false;
	}
	{
		std::lock_guard<std::mutex> lk(mx);
		urls.clear(); // an address that nobody keeps up to date is not used
	}
	finished = true;
}

void Finder::poke()
{
	std::lock_guard<std::mutex> lk(mx);
	lease_until = now_ns() + finder_lease_ns();
	if (running || g_stopping)
		return;
	if (th.joinable()) {
		if (!finished)
			return; // the old thread is just ending; the next poke starts a new one
		th.join();
	}
	stop = false;
	finished = false;
	running = true;
	runs++;
	try {
		th = std::thread([this] { run(); });
	} catch (...) {
		running = false;
		finished = true;
	}
}

// Tells the properties windows of our sources that the list of cameras changed.
void notify_properties()
{
	std::vector<obs_source_t *> refs;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		const int64_t now = now_ns();
		for (auto &kv : g_cams) {
			if (kv.second->props_until > now) {
				obs_source_t *r = obs_source_get_ref(kv.first);
				if (r)
					refs.push_back(r);
			}
		}
	}
	for (obs_source_t *r : refs) {
		obs_source_update_properties(r);
		obs_source_release(r);
	}
}

// ------------------------------------------------------------------------------------------------- picture formats

std::atomic<int> g_software_renderer{0}; // 0 not known, 1 no, 2 yes
std::mutex g_renderer_mx;

bool software_renderer()
{
	int v = g_software_renderer;
	if (v)
		return v == 2;
	std::lock_guard<std::mutex> lk(g_renderer_mx);
	v = g_software_renderer;
	if (v)
		return v == 2;
	std::string name;
	obs_enter_graphics();
	const char *dev = gs_get_device_name();
	const char *ren = gs_get_renderer();
	if (dev)
		name += dev;
	name += " ";
	if (ren)
		name += ren;
	obs_leave_graphics();
	const bool soft = detail::is_software_renderer(name);
	g_software_renderer = soft ? 2 : 1;
	blog(LOG_INFO, LOG_PREFIX "NDI cameras: OBS draws with %s, asking NDI for %s", soft ? "the processor" : "a graphics card",
	     soft ? "BGRX" : "UYVY");
	return soft;
}

int effective_format(int setting)
{
	if (setting == kFormatUyvy || setting == kFormatBgrx)
		return setting;
	return software_renderer() ? kFormatBgrx : kFormatUyvy;
}

struct Matrix {
	int cs = -1;
	int format = -1;
	float matrix[16] = {};
	float range_min[3] = {};
	float range_max[3] = {};
};

enum class Skip { None, BadSize, Format, Fields };

// Fills `out` from an NDI picture without copying pixels. The pointers stay valid until the NDI frame is freed.
Skip make_frame(const NDIlib_video_frame_v2_t &v, int color_setting, Matrix &cache, obs_source_frame2 &out)
{
	memset(&out, 0, sizeof(out));
	if (v.xres <= 0 || v.yres <= 0 || v.xres > 16384 || v.yres > 16384 || !v.p_data)
		return Skip::BadSize;
	if (v.frame_format_type == NDIlib_frame_format_type_field_0 || v.frame_format_type == NDIlib_frame_format_type_field_1)
		return Skip::Fields;

	const uint32_t w = static_cast<uint32_t>(v.xres), h = static_cast<uint32_t>(v.yres);
	const uint32_t stride = v.line_stride_in_bytes > 0 ? static_cast<uint32_t>(v.line_stride_in_bytes) : 0;
	uint8_t *p = v.p_data;
	bool yuv = true;
	uint32_t min_stride = 0;

	switch (v.FourCC) {
	case NDIlib_FourCC_video_type_UYVY:
	case NDIlib_FourCC_video_type_UYVA: // the alpha plane after the picture is left out
		if (w & 1)
			return Skip::BadSize;
		out.format = VIDEO_FORMAT_UYVY;
		min_stride = w * 2;
		out.data[0] = p;
		out.linesize[0] = stride;
		break;
	case NDIlib_FourCC_video_type_BGRX:
	case NDIlib_FourCC_video_type_BGRA:
		yuv = false;
		out.format = v.FourCC == NDIlib_FourCC_video_type_BGRX ? VIDEO_FORMAT_BGRX : VIDEO_FORMAT_BGRA;
		min_stride = w * 4;
		out.data[0] = p;
		out.linesize[0] = stride;
		break;
	case NDIlib_FourCC_video_type_NV12:
		out.format = VIDEO_FORMAT_NV12;
		min_stride = w;
		out.data[0] = p;
		out.linesize[0] = stride;
		out.data[1] = p + static_cast<size_t>(stride) * h;
		out.linesize[1] = stride;
		break;
	case NDIlib_FourCC_video_type_I420:
	case NDIlib_FourCC_video_type_YV12: {
		out.format = VIDEO_FORMAT_I420;
		min_stride = w;
		const uint32_t cs = stride / 2;
		uint8_t *first = p + static_cast<size_t>(stride) * h;
		uint8_t *second = first + static_cast<size_t>(cs) * ((h + 1) / 2);
		out.data[0] = p;
		out.linesize[0] = stride;
		out.data[1] = v.FourCC == NDIlib_FourCC_video_type_I420 ? first : second; // YV12: Cr first
		out.data[2] = v.FourCC == NDIlib_FourCC_video_type_I420 ? second : first;
		out.linesize[1] = out.linesize[2] = cs;
		break;
	}
	case NDIlib_FourCC_video_type_P216:
		if (w & 1)
			return Skip::BadSize;
		out.format = VIDEO_FORMAT_P216;
		min_stride = w * 2;
		out.data[0] = p;
		out.linesize[0] = stride;
		out.data[1] = p + static_cast<size_t>(stride) * h;
		out.linesize[1] = stride;
		break;
	default:
		return Skip::Format;
	}
	if (stride < min_stride)
		return Skip::BadSize;

	out.width = w;
	out.height = h;
	out.range = yuv ? VIDEO_RANGE_PARTIAL : VIDEO_RANGE_FULL;

	// Limited range always. NDI's own library converts with BT.709 at every size (measured with the real library),
	// so "automatic" is BT.709 also for SD; BT.601 stays as a manual choice.
	int cs = color_setting;
	if (cs == 0)
		cs = 2;
	if (cache.cs != cs || cache.format != out.format) {
		const video_colorspace vcs = cs == 1 ? VIDEO_CS_601 : (cs == 3 ? VIDEO_CS_2100_PQ : VIDEO_CS_709);
		if (!video_format_get_parameters_for_format(vcs, static_cast<video_range_type>(out.range),
							    static_cast<video_format>(out.format), cache.matrix,
							    cache.range_min, cache.range_max))
			return Skip::Format;
		cache.cs = cs;
		cache.format = out.format;
	}
	memcpy(out.color_matrix, cache.matrix, sizeof(out.color_matrix));
	memcpy(out.color_range_min, cache.range_min, sizeof(out.color_range_min));
	memcpy(out.color_range_max, cache.range_max, sizeof(out.color_range_max));
	return Skip::None;
}

speaker_layout speakers_for(int channels)
{
	switch (channels) {
	case 1: return SPEAKERS_MONO;
	case 2: return SPEAKERS_STEREO;
	case 3: return SPEAKERS_2POINT1;
	case 4: return SPEAKERS_4POINT0;
	case 5: return SPEAKERS_4POINT1;
	case 6:
	case 7: return SPEAKERS_5POINT1;
	default: return SPEAKERS_7POINT1;
	}
}
int used_channels(int channels)
{
	return channels == 7 ? 6 : std::min(channels, 8);
}

// ------------------------------------------------------------------------------------------------- the receive thread

struct Runner {
	Cam &c;
	const NDIlib_v5 *ndi = nullptr;
	NDIlib_recv_instance_t rx = nullptr;
	Clock clock;
	Matrix matrix;

	Settings cur;
	uint32_t seen_gen = 0;

	int rx_format = -1;
	bool rx_hardware = false;
	std::string conn_name;
	bool is_connected = false; // recv_connect() was called with a name
	bool tally_known = false;
	NDIlib_tally_t tally_set;

	int64_t connected_at = 0;
	int64_t last_video = 0;
	int64_t last_peer_check = 0;
	int64_t last_stats = 0;
	int64_t last_runtime_try = 0;
	int64_t error_since = 0; // capture has returned "error" without a break since then
	uint64_t frames_in_window = 0;
	bool picture_present = false;
	bool lost = false;
	int64_t lost_since = 0;
	int peers = 0;
	std::string asked_name; // the camera that was chosen last
	bool tell_window = false; // an open properties window has not been told how that camera answered

	explicit Runner(Cam &cam) : c(cam) {}

	// The status text of a properties window is made when the window is drawn, so it is drawn again once a newly
	// chosen camera has answered. Only once, and not for a name that is just being typed: a new drawing takes the
	// keyboard away from the box.
	void tell_window_when_settled(int64_t now)
	{
		if (!tell_window)
			return;
		const State s = static_cast<State>(c.state.load());
		if (s == State::Connecting)
			return;
		if (s == State::Receiving ? now - connected_at < 2000000000LL : !finder().lists(conn_name))
			return; // the frame rate is counted in the second second
		tell_window = false;
		if (c.props_until <= now)
			return;
		obs_source_t *ref = nullptr;
		{
			std::lock_guard<std::mutex> lk(c.out_mx);
			if (c.src)
				ref = obs_source_get_ref(c.src);
		}
		if (ref) {
			obs_source_update_properties(ref);
			obs_source_release(ref);
		}
	}

	void set_state(State s) { c.state = static_cast<int>(s); }

	void output_video(const obs_source_frame2 &f)
	{
		std::lock_guard<std::mutex> lk(c.out_mx);
		if (c.src)
			obs_source_output_video2(c.src, &f);
	}

	void clear_picture()
	{
		if (!picture_present)
			return;
		picture_present = false;
		std::lock_guard<std::mutex> lk(c.out_mx);
		if (c.src)
			obs_source_output_video(c.src, nullptr);
		c.width = c.height = 0;
		c.fps_x10 = 0;
	}

	// Only the atomics here: OBS's settings object has no lock, so camera_save() writes the size to it, on OBS's own
	// thread, when the scene collection is saved.
	void remember_size(uint32_t w, uint32_t h)
	{
		c.known_w = w;
		c.known_h = h;
	}

	bool ensure_runtime()
	{
		if (ndi)
			return true;
		RuntimeInfo ri = runtime_info();
		const int64_t now = now_ns();
		if (ri.state != RuntimeState::Ready && now - last_runtime_try > 2000000000LL) {
			last_runtime_try = now;
			ri = load_runtime();
		}
		ndi = ri.state == RuntimeState::Ready ? api() : nullptr;
		return ndi != nullptr;
	}

	void destroy_receiver()
	{
		if (rx && ndi)
			ndi->recv_destroy(rx);
		rx = nullptr;
		is_connected = false;
		conn_name.clear();
		tally_known = false;
		rx_format = -1;
	}

	bool create_receiver(int format, bool hardware)
	{
		NDIlib_recv_create_v3_t cfg;
		cfg.source_to_connect_to.p_ndi_name = nullptr;
		cfg.source_to_connect_to.p_url_address = nullptr;
		cfg.color_format = format == kFormatBgrx ? NDIlib_recv_color_format_BGRX_BGRA : NDIlib_recv_color_format_UYVY_BGRA;
		cfg.bandwidth = NDIlib_recv_bandwidth_highest;
		cfg.allow_video_fields = false; // NDI de-interlaces; a single field is never shown
		cfg.p_ndi_recv_name = "NTJ OBS Camera";
		rx = ndi->recv_create_v3(&cfg);
		if (!rx)
			return false;
		rx_format = format;
		rx_hardware = hardware;
		add_metadata(hardware);
		return true;
	}

	void add_metadata(bool hardware)
	{
		std::string product = "<ndi_product long_name=\"NTJ OBS MCam\" short_name=\"NTJ MCam\" manufacturer=\"NTJ\" "
				      "version=\"" NTJ_OBS_MCAM_VERSION "\" session=\"obs\" model_name=\"ntj-obs-mcam\" serial=\"\"/>";
		NDIlib_metadata_frame_t m;
		m.length = 0; // a text that ends with a zero
		m.timecode = 0;
		m.p_data = &product[0];
		ndi->recv_add_connection_metadata(rx, &m);
		if (hardware) {
			std::string hw = "<ndi_video_codec type=\"hardware\"/>";
			m.p_data = &hw[0];
			ndi->recv_add_connection_metadata(rx, &m);
		}
	}

	// The first receiver of a process that connects by name alone needs about 4 s (measured with NDI's real library);
	// with the name and the address that the finder lists it needs under 100 ms. So the first connection starts the
	// finder and opens one start window for the process (address_wait_ms). Every connection that begins in the window
	// waits until its own address is listed or the window ends, so cameras that start together (OBS start) are all
	// connected with their address. Later connections do not wait. Only an address that is listed now is used: an
	// address where another camera answers would win over the name. Without a result the connection is by name.
	std::string address_for(const std::string &name)
	{
		Finder &f = finder();
		std::string a = f.address_of(name);
		if (!a.empty())
			return a;
		const int wait_ms = timing().address_wait_ms;
		if (wait_ms <= 0)
			return a;
		int64_t until = g_start_deadline.load();
		const int64_t t = now_ns();
		if (until == 0) {
			int64_t expected = 0;
			const int64_t mine = t + static_cast<int64_t>(wait_ms) * 1000000LL;
			if (g_start_deadline.compare_exchange_strong(expected, mine))
				until = mine;
			else
				until = expected;
		}
		if (t >= until)
			return a;
		f.poke();
		while (!c.stop && now_ns() < until) {
			c.wait(25);
			a = f.address_of(name);
			if (!a.empty())
				return a;
			std::lock_guard<std::mutex> lk(c.mx);
			if (seen_gen != c.gen)
				break; // the settings changed: the main loop decides again
		}
		return std::string();
	}

	void connect_to(const std::string &name)
	{
		set_state(State::Connecting);
		const std::string address = address_for(name);
		NDIlib_source_t s;
		s.p_ndi_name = name.c_str();
		s.p_url_address = address.empty() ? nullptr : address.c_str();
		conn_name = name;
		ndi->recv_connect(rx, &s);
		is_connected = true;
		clock.reset();
		connected_at = now_ns();
		last_video = 0;
		lost = false;
		lost_since = 0;
		peers = 0;
		frames_in_window = 0;
		last_stats = connected_at;
		set_state(State::Connecting);
		blog(LOG_INFO, LOG_PREFIX "NDI camera #%d: connecting", c.number);
		blog(LOG_DEBUG, LOG_PREFIX "NDI camera #%d: name '%s'", c.number, name.c_str());
	}

	void disconnect()
	{
		if (rx && ndi && is_connected)
			ndi->recv_connect(rx, nullptr);
		is_connected = false;
		conn_name.clear();
		tally_known = false;
		clear_picture();
		blog(LOG_INFO, LOG_PREFIX "NDI camera #%d: disconnected, nobody shows it", c.number);
	}

	void update_tally()
	{
		NDIlib_tally_t t;
		t.on_program = c.active;
		const int preview = c.preview;
		t.on_preview = preview < 0 ? c.showing.load() : preview != 0;
		if (tally_known && t.on_program == tally_set.on_program && t.on_preview == tally_set.on_preview)
			return;
		ndi->recv_set_tally(rx, &t);
		tally_set = t;
		tally_known = true;
	}

	void on_video(NDIlib_video_frame_v2_t &v, int64_t arrival)
	{
		obs_source_frame2 f;
		const Skip skip = make_frame(v, cur.colorspace, matrix, f);
		if (skip != Skip::None) {
			c.dropped++;
			if (skip == Skip::Format) {
				c.skipped_fourcc = static_cast<uint32_t>(v.FourCC);
				set_state(State::Skipped);
			} else if (skip == Skip::Fields) {
				c.skipped_fourcc = 0;
				set_state(State::Skipped);
			}
			return;
		}
		f.timestamp = clock.map(Clock::Kind::Video, v.timestamp, static_cast<uint64_t>(arrival));
		output_video(f);
		picture_present = true;
		last_video = arrival;
		lost = false;
		lost_since = 0;
		frames_in_window++;
		c.received++;
		c.width = f.width;
		c.height = f.height;
		c.format_used = f.format == VIDEO_FORMAT_UYVY ? 1 : (f.format == VIDEO_FORMAT_BGRX || f.format == VIDEO_FORMAT_BGRA ? 2 : 3);
		remember_size(f.width, f.height);
		if (c.state != static_cast<int>(State::Receiving))
			set_state(State::Receiving);
	}

	void on_audio(NDIlib_audio_frame_v3_t &a, int64_t arrival)
	{
		if (a.FourCC != NDIlib_FourCC_audio_type_FLTP || !a.p_data || a.no_samples <= 0 || a.no_channels <= 0 ||
		    a.sample_rate < 8000 || a.sample_rate > 384000 || a.no_samples > a.sample_rate * 4 ||
		    a.channel_stride_in_bytes < a.no_samples * 4) {
			c.dropped++;
			return;
		}
		if (!cur.audio)
			return; // switched off (also in a scene made with DistroAV): nothing reaches the mix
		const uint64_t mapped = clock.map(Clock::Kind::Audio, a.timestamp, static_cast<uint64_t>(arrival));
		const uint64_t now = os_gettime_ns();
		if (Clock::audio_too_late(mapped, now)) {
			c.dropped++;
			return;
		}
		const int ch = used_channels(a.no_channels);
		obs_source_audio out;
		memset(&out, 0, sizeof(out));
		const float gain = cur.gain_db == 0.0f ? 1.0f : std::pow(10.0f, cur.gain_db / 20.0f);
		for (int i = 0; i < ch; i++) {
			uint8_t *plane = a.p_data + static_cast<size_t>(i) * static_cast<size_t>(a.channel_stride_in_bytes);
			if (gain != 1.0f) { // in place: the buffer is ours until it is freed
				float *s = reinterpret_cast<float *>(plane);
				for (int k = 0; k < a.no_samples; k++)
					s[k] *= gain;
			}
			out.data[i] = plane;
		}
		out.frames = static_cast<uint32_t>(a.no_samples);
		out.speakers = speakers_for(a.no_channels);
		out.format = AUDIO_FORMAT_FLOAT_PLANAR;
		out.samples_per_sec = static_cast<uint32_t>(a.sample_rate);
		// Lowest delay: OBS plays continuous unbuffered sound at its arrival time. A chunk that carries an older stamp
		// (after a stall, up to the 100 ms limit) would start before OBS's mix window, and OBS then raises the audio
		// delay of the whole program for good. Smooth mode keeps the sender's stamps: its buffer is meant for them.
		out.timestamp = cur.smooth ? mapped : os_gettime_ns();
		{
			std::lock_guard<std::mutex> lk(c.out_mx);
			if (c.src)
				obs_source_output_audio(c.src, &out);
		}
	}

	// "error" is how the library says that the connection is lost, which it repairs by itself (it reconnects). So the
	// receiver and the last picture stay, and housekeeping() holds that picture for lost_hold_ms like for any other
	// loss. Only errors that never stop for that long (the picture is gone by then) get a new receiver; the next one
	// needs the same time again, so that this cannot turn into a loop of new receivers.
	void on_capture_error(int64_t now)
	{
		if (!error_since)
			error_since = now;
		if (now - error_since >= static_cast<int64_t>(timing().lost_hold_ms) * 1000000LL) {
			clear_picture();
			destroy_receiver();
			set_state(State::Lost);
			error_since = 0;
			return;
		}
		c.wait(50); // do not spin when the library answers at once
	}

	// Once in a while: connection count, the lost state, the numbers for the user.
	void housekeeping(int64_t now)
	{
		if (now - last_peer_check >= 250000000LL) {
			last_peer_check = now;
			peers = ndi->recv_get_no_connections(rx);
			const int64_t since = last_video ? last_video : connected_at;
			const int64_t quiet = now - since;
			if (peers == 0 && !lost) {
				lost = true;
				lost_since = now;
			}
			if (peers > 0)
				lost = false;
			if (quiet >= static_cast<int64_t>(timing().lost_hold_ms) * 1000000LL) {
				clear_picture();
				if (peers == 0)
					set_state(State::Lost);
				else if (c.state != static_cast<int>(State::Skipped))
					set_state(State::NoPicture);
			}
		}
		if (now - last_stats >= 1000000000LL) {
			const double dt = static_cast<double>(now - last_stats) / 1e9;
			c.fps_x10 = static_cast<int>(static_cast<double>(frames_in_window) / dt * 10.0 + 0.5);
			frames_in_window = 0;
			last_stats = now;
			NDIlib_recv_performance_t total, dropped; // their constructors set them to zero
			ndi->recv_get_performance(rx, &total, &dropped);
			c.ndi_dropped = static_cast<uint64_t>(dropped.video_frames + dropped.audio_frames);
			if (c.state == static_cast<int>(State::Receiving) && c.fps_x10 == 0 && !picture_present)
				set_state(State::NoPicture);
			tell_window_when_settled(now);
		}
	}

	void run()
	{
		const int64_t park_ms = 60000;
		while (!c.stop) {
			{
				std::lock_guard<std::mutex> lk(c.mx);
				if (seen_gen != c.gen) {
					cur = c.settings;
					seen_gen = c.gen;
				}
			}
			if (cur.name != asked_name) {
				asked_name = cur.name;
				tell_window = !cur.name.empty();
			}
			const int64_t now = now_ns();
			const bool show = c.showing;
			const int64_t hidden_for = now - c.hidden_since;
			const int64_t grace = static_cast<int64_t>(timing().hidden_grace_ms) * 1000000LL;
			const bool wanted = !cur.name.empty() && (show || cur.keep_ready || (is_connected && hidden_for < grace));

			if (!wanted) {
				if (is_connected)
					disconnect();
				set_state(cur.name.empty() ? State::NoName : State::Hidden);
				c.wait(static_cast<int>(park_ms));
				continue;
			}
			if (!ensure_runtime()) {
				set_state(State::NoRuntime);
				c.wait(2000);
				continue;
			}
			const int want_format = effective_format(cur.format);
			if (rx && (rx_format != want_format || rx_hardware != cur.hardware)) {
				clear_picture();
				destroy_receiver();
			}
			if (!rx && !create_receiver(want_format, cur.hardware)) {
				set_state(State::Failed);
				c.wait(1000);
				continue;
			}
			if (!is_connected || conn_name != cur.name) {
				if (is_connected)
					clear_picture(); // another camera: not the old picture
				connect_to(cur.name);
			}
			update_tally();

			NDIlib_video_frame_v2_t v;
			NDIlib_audio_frame_v3_t a;
			NDIlib_metadata_frame_t m;
			const NDIlib_frame_type_e ft = ndi->recv_capture_v3(rx, &v, &a, &m, static_cast<uint32_t>(timing().capture_ms));
			const int64_t arrival = now_ns();
			switch (ft) {
			case NDIlib_frame_type_video:
				on_video(v, arrival);
				ndi->recv_free_video_v2(rx, &v);
				break;
			case NDIlib_frame_type_audio:
				on_audio(a, arrival);
				ndi->recv_free_audio_v3(rx, &a);
				break;
			case NDIlib_frame_type_metadata:
				ndi->recv_free_metadata(rx, &m);
				break;
			case NDIlib_frame_type_error:
				on_capture_error(arrival);
				break;
			default:
				break;
			}
			if (ft != NDIlib_frame_type_error)
				error_since = 0;
			if (rx)
				housekeeping(arrival);
		}
		if (rx) {
			destroy_receiver();
		}
		set_state(State::Stopped);
	}
};

void thread_main(Cam *c)
{
	char name[32];
	snprintf(name, sizeof(name), "ntj-ndi-rx-%u", static_cast<unsigned>(c->number) % 10000u); // 15 characters at most
	set_current_thread_name(name);
	try {
		Runner r(*c);
		r.run();
	} catch (const std::exception &e) {
		blog(LOG_WARNING, LOG_PREFIX "NDI camera #%d: stopped by an error (%s)", c->number, e.what());
	} catch (...) {
		blog(LOG_WARNING, LOG_PREFIX "NDI camera #%d: stopped by an error", c->number);
	}
	c->finished = true;
}

// ------------------------------------------------------------------------------------------------- the OBS source

void read_settings(Cam &c, obs_data_t *s)
{
	Settings n;
	n.name = detail::clean_name(obs_data_get_string(s, kCameraName));
	n.keep_ready = obs_data_get_bool(s, kCameraKeepReady);
	n.format = static_cast<int>(obs_data_get_int(s, kFormat));
	n.colorspace = static_cast<int>(obs_data_get_int(s, kColorSpace));
	n.smooth = obs_data_get_bool(s, kSmooth);
	n.audio = obs_data_get_bool(s, kAudioOn);
	n.gain_db = std::max(-60.0f, std::min(60.0f, static_cast<float>(obs_data_get_double(s, kGain))));
	n.hardware = obs_data_get_bool(s, kHardware);
	if (n.format < 0 || n.format > 2)
		n.format = kFormatAuto;
	if (n.colorspace < 0 || n.colorspace > 3)
		n.colorspace = 0;
	const uint32_t w = static_cast<uint32_t>(std::max<int64_t>(0, std::min<int64_t>(16384, obs_data_get_int(s, kLastWidth))));
	const uint32_t h = static_cast<uint32_t>(std::max<int64_t>(0, std::min<int64_t>(16384, obs_data_get_int(s, kLastHeight))));
	if (!c.width && w && h && (!c.known_w || !c.known_h)) {
		c.known_w = w;
		c.known_h = h;
	}
	bool now_without = false;
	{
		std::lock_guard<std::mutex> lk(c.mx);
		now_without = n.name.empty() && (c.gen == 1 || !c.settings.name.empty());
		c.settings = n;
		c.gen++;
	}
	if (now_without) { // once, not at every change of another setting
		const char *source_name = obs_source_get_name(c.owner);
		blog(LOG_INFO, LOG_PREFIX "NDI camera #%d ('%s'): no NDI sender is chosen. Choose one in the source's properties, under \"Camera\"", c.number,
		     source_name ? source_name : "");
	}
	c.poke();
}

const char *camera_name(void *)
{
	return "NTJ Camera (NDI\xC2\xAE)";
}
const char *takeover_name(void *)
{
	return "NDI\xC2\xAE Source (taken over by NTJ Camera)";
}

void *camera_create(obs_data_t *settings, obs_source_t *source)
{
	try {
		auto *h = new Handle;
		h->cam = std::make_shared<Cam>(g_counter.fetch_add(1) + 1);
		Cam &c = *h->cam;
		c.src = source;
		c.owner = source;
		c.hidden_since = now_ns();
		read_settings(c, settings);
		const bool smooth = c.settings.smooth;
		obs_source_set_async_unbuffered(source, !smooth);
		obs_source_set_async_decoupled(source, !smooth);
		{
			std::lock_guard<std::mutex> lk(g_mx);
			reap_locked();
			g_cams[source] = h->cam;
			if (!g_stopping) {
				try {
					c.th = std::thread(thread_main, &c);
					c.has_thread = true;
				} catch (...) {
					c.finished = true;
					blog(LOG_WARNING, LOG_PREFIX "NDI camera #%d: cannot start its thread", c.number);
				}
			} else {
				c.finished = true;
				c.state = static_cast<int>(State::Stopped);
			}
		}
		return h;
	} catch (...) {
		return nullptr;
	}
}

void camera_destroy(void *data)
{
	auto *h = static_cast<Handle *>(data);
	if (!h)
		return;
	try {
		std::shared_ptr<Cam> cam = h->cam;
		cam->request_stop();
		{
			// From here on the thread never touches the source again.
			std::lock_guard<std::mutex> lk(cam->out_mx);
			cam->src = nullptr;
		}
		std::lock_guard<std::mutex> lk(g_mx);
		for (auto it = g_cams.begin(); it != g_cams.end(); ++it) {
			if (it->second == cam) {
				g_cams.erase(it);
				break;
			}
		}
		if (cam->has_thread)
			g_retired.push_back(cam); // joined by whoever sees that it is done
		reap_locked();
	} catch (...) {
	}
	delete h;
}

void camera_update(void *data, obs_data_t *settings)
{
	auto *h = static_cast<Handle *>(data);
	if (!h)
		return;
	try {
		Cam &c = *h->cam;
		read_settings(c, settings);
		obs_source_t *src = c.owner;
		if (src) { // update() is called by OBS on a source that is alive
			obs_source_set_async_unbuffered(src, !c.settings.smooth);
			obs_source_set_async_decoupled(src, !c.settings.smooth);
		}
	} catch (...) {
	}
}

void camera_save(void *data, obs_data_t *settings)
{
	auto *h = static_cast<Handle *>(data);
	if (!h || !settings)
		return;
	const uint32_t w = h->cam->known_w, ht = h->cam->known_h;
	if (w && ht) {
		obs_data_set_int(settings, kLastWidth, w);
		obs_data_set_int(settings, kLastHeight, ht);
	}
}

void camera_defaults(void *, obs_data_t *s)
{
	obs_data_set_default_string(s, kCameraName, "");
	// A cut to a camera that nobody shows must not wait for a connection and a key frame: on air first. Switching it
	// off saves network and processor. Scenes made with DistroAV ('ndi_source') get the same default.
	obs_data_set_default_bool(s, kCameraKeepReady, true);
	obs_data_set_default_bool(s, kAudioOn, true);
	obs_data_set_default_int(s, kFormat, kFormatAuto);
	obs_data_set_default_int(s, kColorSpace, 0);
	obs_data_set_default_bool(s, kSmooth, false);
	obs_data_set_default_double(s, kGain, 0.0);
	obs_data_set_default_bool(s, kHardware, false);
}

void camera_show(void *data)
{
	if (auto *h = static_cast<Handle *>(data)) {
		h->cam->showing = true;
		h->cam->poke();
	}
}
void camera_hide(void *data)
{
	if (auto *h = static_cast<Handle *>(data)) {
		h->cam->hidden_since = now_ns();
		h->cam->showing = false;
		h->cam->poke();
	}
}
void camera_activate(void *data)
{
	if (auto *h = static_cast<Handle *>(data)) {
		h->cam->active = true;
		h->cam->poke();
	}
}
void camera_deactivate(void *data)
{
	if (auto *h = static_cast<Handle *>(data)) {
		h->cam->active = false;
		h->cam->poke();
	}
}
uint32_t camera_width(void *data)
{
	auto *h = static_cast<Handle *>(data);
	return h ? h->cam->known_w.load() : 0;
}
uint32_t camera_height(void *data)
{
	auto *h = static_cast<Handle *>(data);
	return h ? h->cam->known_h.load() : 0;
}

std::string state_text(const Cam &c, std::string *html_extra)
{
	const RuntimeInfo ri = runtime_info();
	State st = static_cast<State>(c.state.load());
	if (st != State::Stopped && (ri.state == RuntimeState::Missing || ri.state == RuntimeState::TooOld ||
				     ri.state == RuntimeState::CannotLoad))
		st = State::NoRuntime; // whatever else the camera is doing, this is what the user has to fix
	if (st != State::Stopped && st != State::NoRuntime && ri.state == RuntimeState::NotTried)
		return "Looking for the NDI Runtime..."; // nothing has loaded it yet; the window is told when that is done
	switch (st) {
	case State::NoRuntime: {
		std::string t = ri.text.empty() ? std::string("The NDI runtime is not installed. Download: ") + kRuntimeUrl : ri.text;
		if (html_extra)
			*html_extra = std::string("<a href=\"") + kRuntimeUrl + "\">" + kRuntimeUrl + "</a>";
		return t; // it has the address where a download helps
	}
	case State::NoName:
		return "Choose a camera.";
	case State::Hidden:
		return "Not shown: disconnected to save work. It connects at once when shown.";
	case State::Connecting:
		return "Connecting to the camera...";
	case State::Receiving: {
		char b[96];
		const int f = c.format_used;
		snprintf(b, sizeof(b), "Receiving %ux%u at %.1f fps (%s)", c.width.load(), c.height.load(), c.fps_x10.load() / 10.0,
			 f == 1 ? "UYVY" : (f == 2 ? "BGRX" : "other"));
		return b;
	}
	case State::Lost:
		return "The camera is not there. Waiting for it to come back.";
	case State::NoPicture:
		return "Connected, but the camera sends no pictures.";
	case State::Skipped: {
		const uint32_t cc = c.skipped_fourcc;
		return cc ? "The camera sends a picture format that cannot be shown (" + fourcc_text(cc) + ")."
			  : "The camera sends single fields; they are not shown.";
	}
	case State::Failed:
		return "Could not start receiving.";
	case State::Stopped:
		return "Stopped.";
	default:
		return "Starting...";
	}
}

// Writes what the camera does now into the text under the settings.
void show_status(obs_property_t *info, const Handle *h)
{
	std::string html_extra;
	std::string text = h ? state_text(*h->cam, &html_extra) : std::string();
	std::string html = detail::html_escape(text);
	if (!html_extra.empty()) {
		// the address is in the text already; make it a link
		const std::string plain = detail::html_escape(kRuntimeUrl);
		const size_t at = html.rfind(plain);
		if (at != std::string::npos)
			html.replace(at, plain.size(), html_extra);
	}
	obs_property_set_description(info, html.c_str());
	const RuntimeState rs = runtime_info().state;
	const State st = h ? static_cast<State>(h->cam->state.load()) : State::Starting;
	const bool no_runtime = rs == RuntimeState::Missing || rs == RuntimeState::TooOld || rs == RuntimeState::CannotLoad;
	obs_property_text_set_info_type(info, no_runtime || st == State::Failed || st == State::Lost ? OBS_TEXT_INFO_WARNING
												     : OBS_TEXT_INFO_NORMAL);
}

bool refresh_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	try {
		auto *h = static_cast<Handle *>(data);
		if (h)
			h->cam->props_until = now_ns() + finder_lease_ns();
		finder().poke();
		if (obs_property_t *info = obs_properties_get(props, "ntj_info"))
			show_status(info, h);
	} catch (...) {
	}
	return true; // show the list as it is now; it updates itself when cameras are found
}

// A camera chosen in a window that has been open for a while: the receive thread tells this window how it answered.
bool camera_picked(void *data, obs_properties_t *, obs_property_t *, obs_data_t *)
{
	if (auto *h = static_cast<Handle *>(data))
		h->cam->props_until = now_ns() + finder_lease_ns();
	return false;
}

obs_properties_t *camera_properties(void *data, void *)
{
	obs_properties_t *props = obs_properties_create();
	try {
		auto *h = static_cast<Handle *>(data);
		std::string current;
		if (h) {
			h->cam->props_until = now_ns() + finder_lease_ns();
			std::lock_guard<std::mutex> lk(h->cam->mx);
			current = h->cam->settings.name;
		}
		const RuntimeState rs = runtime_info().state;
		finder().shown_runtime = static_cast<int>(rs);
		std::vector<std::string> names = finder().snapshot();
		// Our own output is not a camera. Its full name ("PC (OBS)", as NDI reports it) is only known once the sender
		// exists, so this is done here, with what is known now, and not once in the finder.
		const std::string own = output_ndi_name();
		if (!own.empty())
			names.erase(std::remove(names.begin(), names.end(), own), names.end());

		obs_property_t *list = obs_properties_add_list(props, kCameraName, "Camera", OBS_COMBO_TYPE_EDITABLE,
							       OBS_COMBO_FORMAT_STRING);
		if (!current.empty() && std::find(names.begin(), names.end(), current) == names.end())
			obs_property_list_add_string(list, current.c_str(), current.c_str());
		for (const std::string &n : names)
			obs_property_list_add_string(list, n.c_str(), n.c_str());
		obs_property_set_modified_callback2(list, camera_picked, data);
		obs_properties_add_button2(props, "ntj_refresh", "Refresh list", refresh_clicked, data);

		obs_properties_add_bool(props, kCameraKeepReady, "Keep ready while hidden (a cut to it shows at once; uses network and processor, untick on a slow PC)");

		obs_properties_add_bool(props, kAudioOn, "Play the sound of this camera");

		obs_property_t *fmt = obs_properties_add_list(props, kFormat, "Picture format", OBS_COMBO_TYPE_LIST,
							      OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(fmt, "Automatic", kFormatAuto);
		obs_property_list_add_int(fmt, "UYVY (fast)", kFormatUyvy);
		obs_property_list_add_int(fmt, "BGRX (for OBS without a graphics card)", kFormatBgrx);

		obs_property_t *cs = obs_properties_add_list(props, kColorSpace, "Colour", OBS_COMBO_TYPE_LIST,
							     OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(cs, "Automatic", 0);
		obs_property_list_add_int(cs, "BT.601", 1);
		obs_property_list_add_int(cs, "BT.709", 2);
		obs_property_list_add_int(cs, "BT.2020", 3);

		obs_properties_add_bool(props, kSmooth, "Smooth instead of lowest delay (the sound can run ahead of the picture)");
		obs_property_t *gain = obs_properties_add_float_slider(props, kGain, "Sound gain", -30.0, 30.0, 0.5);
		obs_property_float_set_suffix(gain, " dB");
		obs_properties_add_bool(props, kHardware, "Ask for hardware decoding");

		obs_property_t *info = obs_properties_add_text(props, "ntj_info", "", OBS_TEXT_INFO);
		show_status(info, h);
		obs_property_text_set_info_word_wrap(info, true);

		std::string tm = detail::html_escape(kTrademark) + " <a href=\"" + kNdiUrl + "\">" + kNdiUrl + "</a>";
		obs_property_t *t = obs_properties_add_text(props, "ntj_trademark", tm.c_str(), OBS_TEXT_INFO);
		obs_property_text_set_info_word_wrap(t, true);
		finder().poke(); // last: the text above was made before the finder could load the runtime
	} catch (...) {
	}
	return props;
}

void register_info(const char *id, const char *(*get_name)(void *), bool hidden)
{
	obs_source_info info;
	memset(&info, 0, sizeof(info));
	info.id = id;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	if (hidden)
		info.output_flags |= OBS_SOURCE_CAP_DISABLED;
	info.get_name = get_name;
	info.create = camera_create;
	info.destroy = camera_destroy;
	info.update = camera_update;
	info.save = camera_save;
	info.get_defaults2 = camera_defaults;
	info.get_properties2 = camera_properties;
	info.get_width = camera_width;
	info.get_height = camera_height;
	info.show = camera_show;
	info.hide = camera_hide;
	info.activate = camera_activate;
	info.deactivate = camera_deactivate;
	info.icon_type = OBS_ICON_TYPE_CAMERA;
	obs_register_source(&info);
}

} // namespace

// ------------------------------------------------------------------------------------------------- the interface

void register_camera()
{
	try {
		register_info(kCameraId, camera_name, false);
	} catch (...) {
	}
}

bool take_over_distroav_sources()
{
	try {
		if (obs_get_source_output_flags(kDistroAvId) != 0) {
			blog(LOG_INFO, LOG_PREFIX "another plugin provides '%s'; NTJ Camera leaves it alone", kDistroAvId);
			return false;
		}
		register_info(kDistroAvId, takeover_name, true);
		blog(LOG_INFO, LOG_PREFIX "sources of the type '%s' are handled by NTJ Camera", kDistroAvId);
		return true;
	} catch (...) {
		return false;
	}
}

namespace detail {
// For tests: cameras may be created with threads again after stop_all_cameras().
void allow_restart()
{
	g_stopping = false;
}
// For tests: the next connection opens the start window of the process again.
void rearm_first_connect()
{
	g_start_deadline = 0;
}
// Joins the threads of sources that are gone (done by every create and destroy, too).
void reap_finished()
{
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
}
} // namespace detail

void stop_all_cameras()
{
	try {
		g_stopping = true;
		std::vector<std::shared_ptr<Cam>> all;
		{
			std::lock_guard<std::mutex> lk(g_mx);
			for (auto &kv : g_cams)
				all.push_back(kv.second);
			for (auto &c : g_retired)
				all.push_back(c);
			for (auto &c : g_leaked)
				all.push_back(c);
		}
		for (auto &c : all)
			c->request_stop();
		Finder &f = finder();
		f.request_stop();

		const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(timing().stop_limit_ms.load());
		auto all_done = [&] {
			for (auto &c : all)
				if (c->has_thread && !c->finished)
					return false;
			return f.finished.load();
		};
		while (!all_done() && std::chrono::steady_clock::now() < limit)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));

		int stuck = 0;
		{
			std::lock_guard<std::mutex> lk(g_mx);
			for (auto &c : all) {
				if (!c->has_thread)
					continue;
				if (c->finished) {
					c->join();
				} else {
					stuck++;
					if (std::find(g_leaked.begin(), g_leaked.end(), c) == g_leaked.end())
						g_leaked.push_back(c);
				}
			}
			g_retired.erase(std::remove_if(g_retired.begin(), g_retired.end(),
						       [](const std::shared_ptr<Cam> &c) { return !c->has_thread; }),
					g_retired.end());
		}
		{
			std::lock_guard<std::mutex> lk(f.mx);
			if (f.th.joinable()) {
				if (f.finished) {
					f.th.join();
				} else {
					stuck++;
				}
			}
		}
		if (stuck) {
			// A thread sits in a call of the NDI library that does not return. It cannot be stopped from outside, and
			// OBS is about to unload this module. Keep the module in memory so that the thread does not run into
			// unloaded code, and tell the caller (cameras_still_running()) not to unload the NDI library either.
			blog(LOG_WARNING, LOG_PREFIX "%d NDI thread(s) did not stop within %d ms; keeping the plugin loaded until they do",
			     stuck, timing().stop_limit_ms.load());
			pin_module();
		}
	} catch (...) {
	}
}

bool cameras_still_running()
{
	std::lock_guard<std::mutex> lk(g_mx);
	for (auto &c : g_leaked)
		if (!c->finished)
			return true;
	Finder &f = finder();
	std::lock_guard<std::mutex> fl(f.mx);
	return f.th.joinable() && !f.finished;
}

void camera_set_preview(obs_source_t *source, bool preview)
{
	std::lock_guard<std::mutex> lk(g_mx);
	auto it = g_cams.find(source);
	if (it != g_cams.end())
		it->second->preview = preview ? 1 : 0;
}

CameraStats camera_stats(obs_source_t *source)
{
	CameraStats s;
	try {
		if (!source)
			return s;
		std::shared_ptr<Cam> cam;
		{
			std::lock_guard<std::mutex> lk(g_mx);
			auto it = g_cams.find(source);
			if (it == g_cams.end())
				return s;
			cam = it->second;
		}
		const State st = static_cast<State>(cam->state.load());
		s.connected = st == State::Receiving || st == State::Connecting || st == State::NoPicture;
		s.hidden = st == State::Hidden;
		s.width = cam->width;
		s.height = cam->height;
		s.fps = cam->fps_x10 / 10.0;
		s.received = cam->received;
		s.dropped = cam->dropped + cam->ndi_dropped;
		s.text = state_text(*cam, nullptr);
	} catch (...) {
	}
	return s;
}

} // namespace ntj::ndi
