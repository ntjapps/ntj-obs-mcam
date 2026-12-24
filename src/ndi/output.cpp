// Sends OBS's program picture and sound as one NDI source. See output.hpp and docs.
//
// Who does what
//   UI thread        attaches and removes the callbacks, starts and retires the other threads, applies settings.
//                    It never calls NDI and never waits for NDI: a thread that is still ending is reaped later.
//   OBS video thread our raw video callback: copies one picture into a buffer made before, never waits, never
//                    calls NDI.
//   OBS audio thread our raw audio callback: copies one block into a small ring.
//   ntj-ndi-watch    loads the runtime, makes the NDI source (again every few seconds when NDI says no), waits in
//                    send_get_no_connections, asks the UI thread to attach or remove the callbacks, destroys the
//                    source at the end.
//   ntj-ndi-tx       sends the newest picture, synchronously, scaling first when asked. Below normal priority while it
//                    works without a lock, normal while it holds or waits for one (OBS's video thread takes the same lock).
//   ntj-ndi-tx-snd   sends the sound, independent of the picture.
//   ntj-ndi-ui       asks open settings windows to draw again.
//
// The NDI name is typed in the window and applied only by its button or when the window closes: a new NDI source for
// a half-typed name would cut every receiver.
//
// Locks: g.ctl is the control lock (UI thread, events, hotkey tasks, settings). No callback and no sending thread
// ever takes it, so it may be held while callbacks are removed. A session's own locks are held for a few
// instructions, never while NDI is called and never while a callback is added or removed.
#include "output.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <media-io/video-scaler.h>
#include <obs.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "doctor/text.hpp"
#include "output_logic.hpp"
#include "runtime.hpp"

// util/threading.h is not usable with mingw; this one function is all that is needed from it.
extern "C" void os_set_thread_name(const char *name);

namespace ntj::ndi {

namespace {

constexpr const char *kLog = "[ntj-ndi-output]";
constexpr const char *kWindowId = "ntj_ndi_output_window";
constexpr int kBuffers = 3;           // one being sent, one waiting, one being filled
constexpr int kAudioSlots = 16;       // about 340 ms of sound
constexpr size_t kAudioMaxFrames = 2048; // OBS gives blocks of 1024
constexpr int kMaxChannels = 8;
constexpr int kWatchWaitMs = 250;     // send_get_no_connections waits this long
constexpr int kMinLoopMs = 20;        // a library that returns at once must not make this a busy loop
constexpr int kWorkerStopMs = 1500;   // how long a sending thread may take to end
constexpr int kSenderStopMs = 4000;   // how long the NDI source may take to go away
constexpr int kCreateRetryMs = 3000;  // NDI could not make the source: try again after this
constexpr int kNameWaitMs = 3000;     // an older source of the same name may take this long to go away
constexpr int kRetryMs = 2000;

int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

// The sending thread works below normal priority, but never while it holds a lock that OBS's video thread takes. On
// Linux a thread cannot raise itself again, so there it stays lowered (the build for Linux is only for tests).
void set_tx_priority(bool low)
{
#ifdef _WIN32
	SetThreadPriority(GetCurrentThread(), low ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL);
#else
	if (low)
		setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 5);
#endif
}

// ------------------------------------------------------------ threads with a limit on every wait

std::atomic<int> g_threads_alive{0};
// A sender that was deliberately not destroyed (a send call did not come back): NDI's own threads still use the library.
std::atomic<bool> g_sender_left{false};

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

struct Worker {
	std::thread th;
	std::atomic<bool> done{false};
};

// The thread's name is set by the thread itself; a thread that cannot start is reported as nullptr.
Worker *start_worker(const char *name, std::function<void()> fn)
{
	auto *w = new Worker;
	try {
		g_threads_alive++;
		w->th = std::thread([w, name, fn = std::move(fn)] {
			os_set_thread_name(name);
			try {
				fn();
			} catch (...) {
			}
			g_threads_alive--;
			w->done = true;
		});
	} catch (...) {
		g_threads_alive--;
		delete w;
		return nullptr;
	}
	return w;
}

bool worker_done(Worker *w)
{
	return !w || w->done.load();
}

// Waits at most `ms` for the thread to end. A thread that does not end is let go and its Worker is never freed.
bool join_worker(Worker *w, int ms)
{
	if (!w)
		return true;
	const int64_t until = now_ms() + ms;
	while (!w->done && now_ms() < until)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	if (!w->done) {
		w->th.detach();
		pin_module();
		return false;
	}
	w->th.join();
	delete w;
	return true;
}

// ------------------------------------------------------------ the NDI source

enum SenderState { kStarting = 0, kRunning = 1, kFailed = 2, kGone = 3 };

struct Sender {
	std::string name;
	const NDIlib_v5 *N = nullptr;
	std::atomic<NDIlib_send_instance_t> inst{nullptr};
	std::atomic<int> state{kStarting};
	std::atomic<int> receivers{0};
	std::atomic<int64_t> last_rx_ms{0};
	std::atomic<int> users{0}; // sending threads that may still call NDI
	std::atomic<bool> stop{false};
	std::atomic<int64_t> next_retry_ms{0};
	std::atomic<bool> current{true}; // is the one that the mirrors in Global describe
	std::mutex mx;
	std::condition_variable cv;
	Worker *worker = nullptr;
};

// ------------------------------------------------------------ an attached session

struct Plan {
	PixelFormat fmt = PixelFormat::Unsupported;
	std::string fmt_name;
	Size obs, out;
	uint32_t divisor = 1;
	Rate rate;
	bool half = false;
	int fps = 30;
	bool full_range = false;
	uint32_t channels = 2, sample_rate = 48000;
	video_scale_info src_info = {};

	bool same_as(const Plan &o) const
	{
		return fmt == o.fmt && obs == o.obs && out == o.out && divisor == o.divisor && rate.num == o.rate.num &&
		       rate.den == o.rate.den && channels == o.channels && sample_rate == o.sample_rate;
	}
};

enum BufState { kFree = 0, kFilling = 1, kWaiting = 2, kSending = 3 };

struct AudioSlot {
	uint32_t frames = 0;
	uint64_t ts = 0;
	std::vector<float> data; // channels blocks of `frames`, one after the other
};

struct Session {
	Plan plan;
	Sender *snd = nullptr;
	PlaneLayout src_layout, out_layout;

	// picture
	std::mutex vmx;
	std::condition_variable vcv;
	std::vector<uint8_t> buf[kBuffers];
	int state[kBuffers] = {kFree, kFree, kFree};
	uint64_t ts[kBuffers] = {0, 0, 0};
	int waiting = -1;
	bool vstop = false;
	std::atomic<bool> send_black{false};

	// sound
	std::mutex amx;
	std::condition_variable acv;
	AudioSlot slots[kAudioSlots];
	int ahead = 0, acount = 0;
	bool astop = false;

	Worker *vworker = nullptr, *aworker = nullptr;
};

// ------------------------------------------------------------ the settings window

constexpr int64_t kLagUnset = INT64_MIN;

// What a window knows besides OBS's settings object: the name as typed, which is not applied yet.
struct Window {
	obs_source_t *source = nullptr;    // not owned
	obs_weak_source_t *weak = nullptr; // the one in Global::windows
	std::mutex mx;
	std::string typed;                 // under mx, as typed, with its spaces
	std::atomic<bool> name_pending{false}; // typed is not the name that is applied
	std::atomic<int> waits_from{-1};       // with a pending name: the start state that was drawn last, -1: none is awaited
};

struct WindowRef {
	obs_weak_source_t *weak;
	Window *w;
};

// ------------------------------------------------------------ global state

struct Global {
	std::mutex ctl;
	OutputSettings cfg; // under ctl
	Sender *sender = nullptr;
	Session *sess = nullptr;
	std::vector<Session *> retired_sessions;
	std::vector<Sender *> retired_senders;
	bool blocked = false;
	bool loaded_event = false;
	bool registered = false, post_loaded = false;
	bool event_cb_added = false, save_cb_added = false;
	obs_hotkey_id hotkey = OBS_INVALID_HOTKEY_ID;

	// what other threads may read without a lock
	std::atomic<bool> closing{false};
	std::atomic<bool> enabled{false};
	std::atomic<bool> attached{false};
	std::atomic<bool> blocked_a{false};
	std::atomic<int> cfg_fps{30};
	std::atomic<int> sender_state{-1}; // of the current NDI source, -1 = none
	std::atomic<int> receivers{0};
	std::atomic<bool> cfg_half{false};
	std::atomic<float> gain{1.0f};
	std::atomic<uint32_t> out_w{0}, out_h{0}, out_fps_milli{0};
	std::atomic<uint64_t> sent{0}, dropped{0};
	std::atomic<uint64_t> video_cb_calls{0}, video_copies{0}, audio_cb_calls{0}, audio_blocks{0}, audio_dropped{0};
	std::atomic<uint64_t> attaches{0}, detaches{0};
	std::atomic<uint64_t> video_cb_max_ns{0};
	std::atomic<bool> start_failed{false}; // the sending threads could not be started
	std::atomic<int> sound_behind_ms{0};
	std::atomic<int64_t> v_lag_ns{kLagUnset}, a_lag_ns{kLagUnset}; // averages, see sound_behind_ms()
	std::atomic<bool> task_pending{false};
	std::atomic<int64_t> task_queued_ms{0};

	std::mutex pub; // the settings as the window shows them, and the name that is on the air
	OutputSettings shown;
	std::string active_full; // the name NDI gave our source ("PC (OBS)"), "" while there is none

	// the thread that tells windows to draw again
	std::mutex pmx;
	std::condition_variable pcv;
	bool want_poke = false, pstop = false;
	Worker *poker = nullptr;

	std::mutex wmx; // open windows
	std::vector<WindowRef> windows;
};

Global &G()
{
	static Global *g = new Global; // never freed: tasks and callbacks may still come after the last use
	return *g;
}

// ------------------------------------------------------------ settings on disk

// The folder OBS gives this module (it follows OBS's portable mode); "" until register_output() has been told.
std::string g_config_folder;

std::string settings_folder()
{
	if (!g_config_folder.empty())
		return g_config_folder;
	char *base = os_get_config_path_ptr("obs-studio/plugin_config/ntj-obs-mcam");
	if (!base)
		return std::string();
	std::string p = base;
	bfree(base);
	return p;
}

std::string settings_file()
{
	std::string f = settings_folder();
	return f.empty() ? f : f + "/ndi_output.json";
}

OutputSettings load_settings()
{
	OutputSettings s;
	const std::string file = settings_file();
	if (file.empty())
		return s;
	obs_data_t *d = obs_data_create_from_json_file_safe(file.c_str(), "bak");
	if (!d)
		return s;
	s.start_with_obs = obs_data_has_user_value(d, "start_with_obs") ? obs_data_get_bool(d, "start_with_obs") : false;
	if (obs_data_has_user_value(d, "name"))
		s.name = obs_data_get_string(d, "name");
	if (obs_data_has_user_value(d, "fps"))
		s.fps = static_cast<int>(obs_data_get_int(d, "fps"));
	s.half_size = obs_data_get_bool(d, "half_size");
	s.boost_20db = obs_data_get_bool(d, "boost_20db");
	obs_data_release(d);
	return sanitize(s);
}

void save_settings(const OutputSettings &s)
{
	const std::string folder = settings_folder();
	if (folder.empty())
		return;
	os_mkdirs(folder.c_str());
	obs_data_t *d = obs_data_create();
	obs_data_set_bool(d, "start_with_obs", s.start_with_obs);
	obs_data_set_string(d, "name", s.name.c_str());
	obs_data_set_int(d, "fps", s.fps);
	obs_data_set_bool(d, "half_size", s.half_size);
	obs_data_set_bool(d, "boost_20db", s.boost_20db);
	const std::string file = settings_file();
	if (!obs_data_save_json_safe(d, file.c_str(), "tmp", "bak"))
		blog(LOG_WARNING, "%s the settings could not be saved", kLog);
	obs_data_release(d);
}

// ------------------------------------------------------------ small helpers

void publish_locked(Global &g)
{
	g.enabled = g.cfg.enabled;
	g.cfg_fps = g.cfg.fps;
	g.cfg_half = g.cfg.half_size;
	g.gain = audio_gain(g.cfg.boost_20db);
	std::lock_guard<std::mutex> lk(g.pub);
	g.shown = g.cfg;
}

void request_refresh()
{
	Global &g = G();
	{
		std::lock_guard<std::mutex> lk(g.pmx);
		g.want_poke = true;
	}
	g.pcv.notify_one();
}

void poke_windows()
{
	Global &g = G();
	std::vector<obs_source_t *> open;
	{
		std::lock_guard<std::mutex> lk(g.wmx);
		// A window with a name that is being typed is left alone: drawing it again takes the keyboard focus away.
		// Except when the output was switched on in it: how that start went is shown, or it would say "Starting" on.
		const int state = g.sender_state;
		for (const WindowRef &r : g.windows) {
			if (r.w->name_pending) {
				const int from = r.w->waits_from;
				if (from == -1 || from == state)
					continue;
				r.w->waits_from = state == kFailed ? kFailed : -1; // a failed start is tried again
			}
			if (obs_source_t *s = obs_weak_source_get_source(r.weak))
				open.push_back(s);
		}
	}
	for (obs_source_t *s : open) {
		obs_source_update_properties(s);
		obs_source_release(s); // the window may end here, on this thread
	}
}

void queue_ui(void (*fn)(void *), void *param = nullptr)
{
	obs_queue_task(OBS_TASK_UI, fn, param, false);
}

// ------------------------------------------------------------ the plan: what OBS has now, what is wanted

bool make_plan(const OutputSettings &cfg, Plan &p)
{
	obs_video_info ovi;
	if (!obs_get_video() || !obs_get_video_info(&ovi))
		return false;
	switch (ovi.output_format) {
	case VIDEO_FORMAT_NV12:
		p.fmt = PixelFormat::Nv12;
		break;
	case VIDEO_FORMAT_I420:
		p.fmt = PixelFormat::I420;
		break;
	case VIDEO_FORMAT_BGRA:
		p.fmt = PixelFormat::Bgra;
		break;
	default:
		p.fmt = PixelFormat::Unsupported;
		break;
	}
	p.fmt_name = get_video_format_name(ovi.output_format);
	p.obs = {ovi.output_width, ovi.output_height};
	p.half = cfg.half_size;
	p.fps = cfg.fps;
	p.out = send_size(p.obs.w, p.obs.h, cfg.half_size);
	p.divisor = frame_divisor(ovi.fps_num, ovi.fps_den, cfg.fps);
	p.rate = send_rate(ovi.fps_num, ovi.fps_den, p.divisor);
	p.full_range = ovi.range == VIDEO_RANGE_FULL;
	p.src_info.format = ovi.output_format;
	p.src_info.width = p.obs.w;
	p.src_info.height = p.obs.h;
	p.src_info.range = ovi.range;
	p.src_info.colorspace = ovi.colorspace;
	if (audio_t *a = obs_get_audio()) {
		p.channels = static_cast<uint32_t>(std::min<size_t>(audio_output_get_channels(a), kMaxChannels));
		p.sample_rate = audio_output_get_sample_rate(a);
	}
	return p.obs.w > 0 && p.obs.h > 0;
}

NDIlib_FourCC_video_type_e fourcc_of(PixelFormat f)
{
	switch (f) {
	case PixelFormat::I420:
		return NDIlib_FourCC_video_type_I420;
	case PixelFormat::Bgra:
		return NDIlib_FourCC_video_type_BGRX; // OBS's alpha is 0 where no source draws: that must show as black
	default:
		return NDIlib_FourCC_video_type_NV12;
	}
}

// ------------------------------------------------------------ the callbacks (OBS's video and audio threads)

void note_max(std::atomic<uint64_t> &m, uint64_t v)
{
	uint64_t prev = m.load(std::memory_order_relaxed);
	while (v > prev && !m.compare_exchange_weak(prev, v)) {
	}
}

// A running average of how long ago the time stamp of what OBS hands over was. One writer per value.
void average_lag(std::atomic<int64_t> &avg, int64_t lag_ns)
{
	const int64_t old = avg.load(std::memory_order_relaxed);
	avg.store(old == kLagUnset ? lag_ns : old + (lag_ns - old) / 8, std::memory_order_relaxed);
}

void video_cb(void *param, video_data *frame)
{
	Global &g = G();
	try {
		g.video_cb_calls++;
		const uint64_t t0 = os_gettime_ns();
		auto *s = static_cast<Session *>(param);
		if (!frame)
			return;
		average_lag(g.v_lag_ns, static_cast<int64_t>(t0) - static_cast<int64_t>(frame->timestamp));
		int idx = -1;
		{
			std::lock_guard<std::mutex> lk(s->vmx);
			if (s->vstop)
				return;
			for (int i = 0; i < kBuffers; i++) {
				if (s->state[i] == kFree) {
					idx = i;
					s->state[i] = kFilling;
					break;
				}
			}
		}
		if (idx < 0) { // cannot happen with three buffers; never wait for the sender
			g.dropped++;
			return;
		}
		const PlaneLayout &l = s->src_layout;
		bool ok = true;
		uint8_t *dst = s->buf[idx].data();
		for (int p = 0; p < l.planes && ok; p++) {
			const uint8_t *src = frame->data[p];
			if (!src) {
				ok = false;
				break;
			}
			const size_t ls = frame->linesize[p];
			if (ls == l.row_bytes[p]) {
				std::memcpy(dst + l.offset[p], src, l.row_bytes[p] * l.rows[p]);
			} else if (ls > l.row_bytes[p]) {
				for (uint32_t r = 0; r < l.rows[p]; r++)
					std::memcpy(dst + l.offset[p] + r * l.row_bytes[p], src + r * ls, l.row_bytes[p]);
			} else {
				ok = false;
			}
		}
		{
			std::lock_guard<std::mutex> lk(s->vmx);
			if (!ok) {
				s->state[idx] = kFree;
				g.dropped++;
				return;
			}
			if (s->waiting >= 0) { // the one that waited has been replaced by a newer one
				s->state[s->waiting] = kFree;
				g.dropped++;
			}
			s->state[idx] = kWaiting;
			s->waiting = idx;
			s->ts[idx] = frame->timestamp;
		}
		s->vcv.notify_one();
		g.video_copies++;
		note_max(g.video_cb_max_ns, os_gettime_ns() - t0);
	} catch (...) {
	}
}

void audio_cb(void *param, size_t, audio_data *data)
{
	Global &g = G();
	try {
		g.audio_cb_calls++;
		auto *s = static_cast<Session *>(param);
		if (!data || data->frames == 0)
			return;
		average_lag(g.a_lag_ns, static_cast<int64_t>(os_gettime_ns()) - static_cast<int64_t>(data->timestamp));
		{
			const int64_t v = g.v_lag_ns.load(std::memory_order_relaxed);
			g.sound_behind_ms.store(v == kLagUnset ? 0 : sound_behind_ms(g.a_lag_ns.load(std::memory_order_relaxed), v),
						std::memory_order_relaxed);
		}
		const uint32_t frames = std::min<uint32_t>(data->frames, kAudioMaxFrames);
		{
			std::lock_guard<std::mutex> lk(s->amx);
			if (s->astop)
				return;
			if (s->acount == kAudioSlots) { // the sender is far behind: the oldest sound goes
				s->ahead = (s->ahead + 1) % kAudioSlots;
				s->acount--;
				g.audio_dropped++;
			}
			AudioSlot &slot = s->slots[(s->ahead + s->acount) % kAudioSlots];
			slot.frames = frames;
			slot.ts = data->timestamp;
			for (uint32_t c = 0; c < s->plan.channels; c++) {
				float *to = slot.data.data() + static_cast<size_t>(c) * frames;
				if (data->data[c])
					std::memcpy(to, data->data[c], frames * sizeof(float));
				else
					std::memset(to, 0, frames * sizeof(float));
			}
			s->acount++;
		}
		s->acv.notify_one();
		g.audio_blocks++;
	} catch (...) {
	}
}

// ------------------------------------------------------------ the sending threads

void fill_black(const Session *s, std::vector<uint8_t> &b)
{
	const PlaneLayout &l = s->out_layout;
	b.assign(l.total, 0);
	if (s->plan.fmt == PixelFormat::Bgra) {
		for (size_t i = 3; i < b.size(); i += 4)
			b[i] = 255;
		return;
	}
	std::memset(b.data(), 16, l.row_bytes[0] * l.rows[0]);
	std::memset(b.data() + l.offset[1], 128, l.total - l.offset[1]);
}

void send_picture(Session *s, NDIlib_send_instance_t inst, uint8_t *data, uint64_t ts)
{
	const NDIlib_v5 *N = s->snd->N;
	NDIlib_video_frame_v2_t vf;
	vf.xres = static_cast<int>(s->plan.out.w);
	vf.yres = static_cast<int>(s->plan.out.h);
	vf.FourCC = fourcc_of(s->plan.fmt);
	vf.frame_rate_N = static_cast<int>(s->plan.rate.num);
	vf.frame_rate_D = static_cast<int>(s->plan.rate.den);
	vf.picture_aspect_ratio = static_cast<float>(s->plan.out.w) / static_cast<float>(s->plan.out.h);
	vf.frame_format_type = NDIlib_frame_format_type_progressive;
	vf.timecode = static_cast<int64_t>(ts / 100);
	vf.p_data = data;
	vf.line_stride_in_bytes = static_cast<int>(s->out_layout.row_bytes[0]);
	vf.p_metadata = nullptr;
	vf.timestamp = 0;
	N->send_send_video_v2(inst, &vf);
}

void video_main(Session *s)
{
	Global &g = G();
	Sender *snd = s->snd; // normal priority until there is a picture to work on
	const NDIlib_send_instance_t inst = snd->inst.load();
	video_scaler_t *scaler = nullptr;
	std::vector<uint8_t> scaled;
	bool usable = inst != nullptr && snd->N && snd->N->send_send_video_v2;
	try {
		if (usable && !(s->plan.out == s->plan.obs)) {
			video_scale_info dst = s->plan.src_info;
			dst.width = s->plan.out.w;
			dst.height = s->plan.out.h;
			if (video_scaler_create(&scaler, &dst, &s->plan.src_info, VIDEO_SCALE_FAST_BILINEAR) !=
			    VIDEO_SCALER_SUCCESS) {
				scaler = nullptr;
				usable = false;
				blog(LOG_WARNING, "%s the picture cannot be scaled", kLog);
			} else {
				scaled.resize(s->out_layout.total);
			}
		}
	} catch (...) {
		usable = false;
	}

	for (;;) {
		int idx;
		uint64_t ts;
		{
			std::unique_lock<std::mutex> lk(s->vmx);
			s->vcv.wait(lk, [s] { return s->vstop || s->waiting >= 0; });
			if (s->vstop)
				break;
			idx = s->waiting;
			s->waiting = -1;
			s->state[idx] = kSending;
			ts = s->ts[idx];
		}
		set_tx_priority(true);
		try {
			if (usable) {
				uint8_t *data = s->buf[idx].data();
				if (scaler) {
					const uint8_t *in[MAX_AV_PLANES] = {};
					uint32_t in_ls[MAX_AV_PLANES] = {};
					uint8_t *out[MAX_AV_PLANES] = {};
					uint32_t out_ls[MAX_AV_PLANES] = {};
					for (int p = 0; p < s->src_layout.planes; p++) {
						in[p] = data + s->src_layout.offset[p];
						in_ls[p] = static_cast<uint32_t>(s->src_layout.row_bytes[p]);
						out[p] = scaled.data() + s->out_layout.offset[p];
						out_ls[p] = static_cast<uint32_t>(s->out_layout.row_bytes[p]);
					}
					if (video_scaler_scale(scaler, out, out_ls, in, in_ls)) {
						send_picture(s, inst, scaled.data(), ts);
						g.sent++;
					} else {
						g.dropped++;
					}
				} else {
					send_picture(s, inst, data, ts);
					g.sent++;
				}
			} else {
				g.dropped++;
			}
		} catch (...) {
		}
		set_tx_priority(false); // OBS's video thread takes this lock too
		std::lock_guard<std::mutex> lk(s->vmx);
		s->state[idx] = kFree;
	}

	// The last receiver has gone: the next one must not see an old picture.
	try {
		if (usable && s->send_black) {
			std::vector<uint8_t> black;
			fill_black(s, black);
			send_picture(s, inst, black.data(), 0);
		}
	} catch (...) {
	}
	if (scaler)
		video_scaler_destroy(scaler);
	snd->users--;
}

void audio_main(Session *s)
{
	Sender *snd = s->snd;
	const NDIlib_send_instance_t inst = snd->inst.load();
	const NDIlib_v5 *N = snd->N;
	const bool usable = inst != nullptr && N && N->send_send_audio_v3;
	std::vector<float> block;
	try {
		block.resize(static_cast<size_t>(s->plan.channels) * kAudioMaxFrames);
	} catch (...) {
		snd->users--;
		return;
	}
	for (;;) {
		uint32_t frames;
		uint64_t ts;
		{
			std::unique_lock<std::mutex> lk(s->amx);
			s->acv.wait(lk, [s] { return s->astop || s->acount > 0; });
			if (s->astop)
				break;
			AudioSlot &slot = s->slots[s->ahead];
			frames = slot.frames;
			ts = slot.ts;
			std::memcpy(block.data(), slot.data.data(), static_cast<size_t>(frames) * s->plan.channels * sizeof(float));
			s->ahead = (s->ahead + 1) % kAudioSlots;
			s->acount--;
		}
		try {
			if (!usable)
				continue;
			const float gain = G().gain.load();
			if (gain != 1.0f) {
				const size_t n = static_cast<size_t>(frames) * s->plan.channels;
				for (size_t i = 0; i < n; i++)
					block[i] *= gain;
			}
			NDIlib_audio_frame_v3_t af;
			af.sample_rate = static_cast<int>(s->plan.sample_rate);
			af.no_channels = static_cast<int>(s->plan.channels);
			af.no_samples = static_cast<int>(frames);
			af.timecode = static_cast<int64_t>(ts / 100);
			af.FourCC = NDIlib_FourCC_audio_type_FLTP;
			af.p_data = reinterpret_cast<uint8_t *>(block.data());
			af.channel_stride_in_bytes = static_cast<int>(frames * sizeof(float));
			af.p_metadata = nullptr;
			af.timestamp = 0;
			N->send_send_audio_v3(inst, &af);
		} catch (...) {
		}
	}
	snd->users--;
}

// ------------------------------------------------------------ the thread of the NDI source

void queue_reconcile();

// Which way the state text and the decisions look at the receivers.
Situation situation_from_mirrors(const Sender *s, int receivers)
{
	Global &g = G();
	Situation sit;
	sit.enabled = g.enabled;
	sit.sender_ready = true;
	sit.blocked = g.blocked_a;
	sit.attached = g.attached;
	sit.format_ok = true; // reconcile looks at the real format; a wrong one is tried again every kRetryMs
	sit.receivers = receivers;
	sit.ms_without_receiver = now_ms() - s->last_rx_ms.load();
	return sit;
}

// Only the current source writes the mirrors that the window reads. "current" and the mirrors change together under
// g.pub (see retire_sender_locked), so that a source on its way out never writes over what the next one has reported.
void set_state(Sender *s, int st)
{
	Global &g = G();
	std::lock_guard<std::mutex> lk(g.pub);
	s->state = st;
	if (s->current)
		g.sender_state = st;
}

void set_receivers(Sender *s, int n)
{
	Global &g = G();
	std::lock_guard<std::mutex> lk(g.pub);
	s->receivers = n;
	if (s->current)
		g.receivers = n;
}

// NDI wants a name only once, and a source that is going away keeps its name until send_destroy has returned. So a new
// source waits for an older one of this process with the same name (the names are those given to send_create).
std::mutex g_names_mx;
std::condition_variable g_names_cv;
std::vector<std::string> g_names;

// false: the sender was told to stop meanwhile. After kNameWaitMs the name is taken anyway.
bool take_name(Sender *s)
{
	const int64_t until = now_ms() + kNameWaitMs;
	std::unique_lock<std::mutex> lk(g_names_mx);
	for (;;) {
		if (std::find(g_names.begin(), g_names.end(), s->name) == g_names.end())
			break;
		if (s->stop)
			return false;
		if (now_ms() >= until) {
			blog(LOG_WARNING, "%s an older NDI source of the same name is still there", kLog);
			break;
		}
		g_names_cv.wait_for(lk, std::chrono::milliseconds(20));
	}
	g_names.push_back(s->name);
	return true;
}

void release_name(const std::string &name)
{
	{
		std::lock_guard<std::mutex> lk(g_names_mx);
		auto it = std::find(g_names.begin(), g_names.end(), name);
		if (it != g_names.end())
			g_names.erase(it);
	}
	g_names_cv.notify_all();
}

// The name NDI really gave the source, "COMPUTER (name)"; "" when it will not say.
std::string read_full_name(Sender *s, NDIlib_send_instance_t inst)
{
	try {
		if (s->N->send_get_source_name)
			if (const NDIlib_source_t *src = s->N->send_get_source_name(inst))
				if (src->p_ndi_name)
					return doctor::clean_text(src->p_ndi_name, 200);
	} catch (...) {
	}
	return std::string();
}

void watch_main(Sender *s)
{
	Global &g = G();
	const RuntimeInfo ri = load_runtime();
	s->N = api();
	if (ri.state != RuntimeState::Ready || !s->N || !s->N->send_create || !s->N->send_get_no_connections ||
	    !s->N->send_destroy) {
		set_state(s, kFailed);
		request_refresh();
		return;
	}
	NDIlib_send_create_t sc;
	sc.p_ndi_name = s->name.c_str();
	sc.p_groups = nullptr;
	sc.clock_video = false;
	sc.clock_audio = false;
	NDIlib_send_instance_t inst = nullptr;
	bool warned = false;
	while (!inst) {
		if (!take_name(s)) {
			s->state = kGone;
			return;
		}
		try {
			inst = s->N->send_create(&sc);
		} catch (...) {
		}
		if (inst)
			break;
		release_name(s->name);
		if (!warned)
			blog(LOG_WARNING, "%s the NDI source could not be made, trying again every few seconds", kLog);
		warned = true;
		set_state(s, kFailed);
		request_refresh();
		std::unique_lock<std::mutex> lk(s->mx);
		s->cv.wait_for(lk, std::chrono::milliseconds(kCreateRetryMs), [s] { return s->stop.load(); });
		if (s->stop) {
			s->state = kGone;
			return;
		}
	}
	s->last_rx_ms = now_ms();
	s->inst = inst;
	const std::string full = read_full_name(s, inst);
	if (full.empty())
		blog(LOG_WARNING, "%s NDI did not tell the name of the source", kLog);
	{
		std::lock_guard<std::mutex> lk(g.pub); // with retire_sender_locked: a retired source never publishes its name
		if (s->current)
			g.active_full = full;
	}
	set_state(s, kRunning);
	blog(LOG_INFO, "%s the NDI source is on the air", kLog);
	request_refresh();

	int prev = -1, prev_behind = 0;
	while (!s->stop) {
		const int64_t t0 = now_ms();
		int n = 0;
		try {
			n = s->N->send_get_no_connections(inst, kWatchWaitMs);
		} catch (...) {
		}
		if (n < 0)
			n = 0;
		const int64_t spent = now_ms() - t0;
		if (spent < kMinLoopMs) {
			std::unique_lock<std::mutex> lk(s->mx);
			s->cv.wait_for(lk, std::chrono::milliseconds(kMinLoopMs - spent), [s] { return s->stop.load(); });
		}
		if (s->stop)
			break;
		if (n > 0)
			s->last_rx_ms = now_ms();
		set_receivers(s, n);
		const int behind = g.sound_behind_ms.load();
		if (n != prev || (behind > 0) != (prev_behind > 0) || std::abs(behind - prev_behind) >= 50) {
			prev = n;
			prev_behind = behind;
			request_refresh();
		}
		if (decide_action(situation_from_mirrors(s, n)) != Action::None && now_ms() >= s->next_retry_ms.load())
			queue_reconcile();
	}

	// The sending threads were told to end before this thread was; they call NDI until they are through.
	const int64_t until = now_ms() + kWorkerStopMs;
	while (s->users > 0 && now_ms() < until)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	set_receivers(s, 0);
	if (s->users > 0) {
		// The library must not be taken away under it, see output_still_running(). Its name stays taken.
		g_sender_left = true;
		blog(LOG_WARNING, "%s a sending thread did not end; the NDI source is left as it is", kLog);
	} else {
		try {
			s->N->send_destroy(inst);
		} catch (...) {
		}
		release_name(s->name);
	}
	s->inst = nullptr;
	s->state = kGone; // the mirror was reset when this source was retired
}

// ------------------------------------------------------------ control (UI thread, with g.ctl)

// limit_ms 0: only what has ended already. Otherwise each thread gets what is left of the limit; one that does not
// end is let go and its session is never freed, because the thread may still be inside it.
void reap_sessions_locked(Global &g, int limit_ms)
{
	const int64_t until = now_ms() + limit_ms;
	for (size_t i = 0; i < g.retired_sessions.size();) {
		Session *s = g.retired_sessions[i];
		bool a = true, v = true;
		if (limit_ms > 0) {
			a = join_worker(s->aworker, static_cast<int>(std::max<int64_t>(0, until - now_ms())));
			v = join_worker(s->vworker, static_cast<int>(std::max<int64_t>(0, until - now_ms())));
		} else {
			a = worker_done(s->aworker) && join_worker(s->aworker, 0);
			v = worker_done(s->vworker) && join_worker(s->vworker, 0);
		}
		if (a)
			s->aworker = nullptr;
		if (v)
			s->vworker = nullptr;
		if (a && v) {
			delete s;
			g.retired_sessions.erase(g.retired_sessions.begin() + static_cast<long>(i));
		} else if (limit_ms > 0) {
			g.retired_sessions.erase(g.retired_sessions.begin() + static_cast<long>(i));
		} else {
			i++;
		}
	}
}

void reap_senders_locked(Global &g, int limit_ms)
{
	const int64_t until = now_ms() + limit_ms;
	for (size_t i = 0; i < g.retired_senders.size();) {
		Sender *s = g.retired_senders[i];
		bool ok;
		if (limit_ms > 0)
			ok = join_worker(s->worker, static_cast<int>(std::max<int64_t>(0, until - now_ms())));
		else
			ok = worker_done(s->worker) && join_worker(s->worker, 0);
		if (ok)
			s->worker = nullptr;
		// A sending thread that hangs in NDI still uses this source when it comes back.
		if (ok && s->users == 0) {
			delete s;
			g.retired_senders.erase(g.retired_senders.begin() + static_cast<long>(i));
		} else if (limit_ms > 0) {
			g.retired_senders.erase(g.retired_senders.begin() + static_cast<long>(i));
		} else {
			i++;
		}
	}
}

void detach_locked(Global &g, bool black)
{
	Session *s = g.sess;
	if (!s)
		return;
	// The callbacks go first. Both calls wait for a callback that is running; neither runs one that needs g.ctl.
	obs_remove_raw_video_callback(video_cb, s);
	obs_remove_raw_audio_callback(0, audio_cb, s);
	s->send_black = black;
	{
		std::lock_guard<std::mutex> lk(s->vmx);
		s->vstop = true;
	}
	{
		std::lock_guard<std::mutex> lk(s->amx);
		s->astop = true;
	}
	s->vcv.notify_all();
	s->acv.notify_all();
	g.retired_sessions.push_back(s);
	g.sess = nullptr;
	g.attached = false;
	g.detaches++;
	g.out_w = g.out_h = g.out_fps_milli = 0;
	g.sound_behind_ms = 0;
	blog(LOG_INFO, "%s the callbacks are off OBS", kLog);
	request_refresh();
}

bool attach_locked(Global &g, const Plan &plan)
{
	Sender *snd = g.sender;
	if (!snd || snd->state != kRunning)
		return false;
	Session *s = nullptr;
	try {
		s = new Session;
		s->plan = plan;
		s->snd = snd;
		s->src_layout = plane_layout(plan.fmt, plan.obs.w, plan.obs.h);
		s->out_layout = plane_layout(plan.fmt, plan.out.w, plan.out.h);
		for (auto &b : s->buf)
			b.resize(s->src_layout.total);
		for (auto &slot : s->slots)
			slot.data.resize(static_cast<size_t>(plan.channels) * kAudioMaxFrames);
		snd->users += 2;
		s->vworker = start_worker("ntj-ndi-tx", [s] { video_main(s); });
		s->aworker = start_worker("ntj-ndi-tx-snd", [s] { audio_main(s); });
		if (!s->vworker || !s->aworker) {
			// A thread that did start has to end before the session goes.
			{
				std::lock_guard<std::mutex> lk(s->vmx);
				s->vstop = true;
			}
			{
				std::lock_guard<std::mutex> lk(s->amx);
				s->astop = true;
			}
			s->vcv.notify_all();
			s->acv.notify_all();
			if (!s->vworker)
				snd->users--;
			if (!s->aworker)
				snd->users--;
			g.retired_sessions.push_back(s);
			return false;
		}
	} catch (...) {
		if (s && !s->vworker && !s->aworker)
			delete s;
		return false;
	}
	snd->last_rx_ms = now_ms();
	g.v_lag_ns = g.a_lag_ns = kLagUnset;
	g.sound_behind_ms = 0;
	obs_add_raw_audio_callback(0, nullptr, audio_cb, s);
	obs_add_raw_video_callback2(nullptr, plan.divisor, video_cb, s);
	g.sess = s;
	g.attached = true;
	g.attaches++;
	g.out_w = plan.out.w;
	g.out_h = plan.out.h;
	g.out_fps_milli = static_cast<uint32_t>(plan.rate.fps() * 1000 + 0.5);
	blog(LOG_INFO, "%s the callbacks are on OBS: %s %ux%u, one picture in %u", kLog, pixel_format_name(plan.fmt), plan.out.w,
	     plan.out.h, plan.divisor);
	request_refresh();
	return true;
}

void retire_sender_locked(Global &g)
{
	Sender *s = g.sender;
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> lk(s->mx);
		s->stop = true;
	}
	s->cv.notify_all();
	{
		std::lock_guard<std::mutex> lk(g.pub);
		s->current = false;
		g.active_full.clear();
		g.sender_state = -1;
		g.receivers = 0;
	}
	g.retired_senders.push_back(s);
	g.sender = nullptr;
	request_refresh();
}

void start_sender_locked(Global &g)
{
	Sender *s = nullptr;
	Worker *w = nullptr;
	// The start values are written before the thread starts. The thread reports "running" by itself and only once: a
	// "starting" written after that would stay in the window for as long as the source runs.
	g.sender_state = kStarting;
	g.receivers = 0;
	try {
		s = new Sender;
		s->name = g.cfg.name;
		w = start_worker("ntj-ndi-watch", [s] { watch_main(s); });
	} catch (...) {
	}
	if (!w) {
		delete s;
		g.sender_state = -1;
		g.start_failed = true;
		return;
	}
	s->worker = w;
	g.start_failed = false;
	g.sender = s;
}

void reconcile_locked(Global &g, bool user_action)
{
	if (g.closing)
		return;
	reap_sessions_locked(g, 0);
	reap_senders_locked(g, 0);
	if (g.sender) {
		const bool failed = g.sender->state == kFailed || g.sender->state == kGone;
		if (!g.cfg.enabled || g.sender->name != g.cfg.name || (failed && user_action)) {
			detach_locked(g, false);
			retire_sender_locked(g);
		}
	}
	if (!g.sender && g.cfg.enabled && user_action)
		start_sender_locked(g);
	if (!g.cfg.enabled)
		g.start_failed = false;

	Plan plan;
	const bool have_plan = make_plan(g.cfg, plan);
	Situation sit;
	sit.enabled = g.cfg.enabled;
	sit.sender_ready = g.sender && g.sender->state == kRunning;
	sit.blocked = g.blocked;
	sit.attached = g.sess != nullptr;
	sit.format_ok = have_plan && plan.fmt != PixelFormat::Unsupported;
	sit.config_changed = g.sess && have_plan && !g.sess->plan.same_as(plan);
	sit.receivers = g.sender ? g.sender->receivers.load() : 0;
	sit.ms_without_receiver = g.sender ? now_ms() - g.sender->last_rx_ms.load() : 0;
	Action a = decide_action(sit);
	if (a == Action::Detach) {
		const bool idle = sit.enabled && sit.sender_ready && !sit.blocked && !sit.config_changed && sit.receivers == 0;
		detach_locked(g, idle);
		sit.attached = false;
		sit.config_changed = false;
		a = decide_action(sit);
	}
	if (a == Action::Attach && have_plan) {
		if (!attach_locked(g, plan) && g.sender)
			g.sender->next_retry_ms = now_ms() + kRetryMs;
	} else if (sit.enabled && sit.sender_ready && sit.receivers > 0 && !sit.attached && g.sender) {
		g.sender->next_retry_ms = now_ms() + kRetryMs; // wrong format, or blocked: look again later
	}
	publish_locked(g);
	request_refresh();
}

void reconcile_task(void *)
{
	Global &g = G();
	g.task_pending = false;
	try {
		if (g.closing)
			return;
		std::lock_guard<std::mutex> lk(g.ctl);
		reconcile_locked(g, false);
	} catch (...) {
	}
}

void queue_reconcile()
{
	Global &g = G();
	const int64_t now = now_ms();
	// A task that was queued and never ran (no user interface) must not block the next one for ever.
	if (g.task_pending.exchange(true) && now - g.task_queued_ms.load() < 2000)
		return;
	g.task_queued_ms = now;
	queue_ui(reconcile_task);
}

void toggle_task(void *)
{
	Global &g = G();
	try {
		if (g.closing)
			return;
		std::lock_guard<std::mutex> lk(g.ctl);
		g.cfg.enabled = !g.cfg.enabled;
		publish_locked(g);
		reconcile_locked(g, true);
	} catch (...) {
	}
}

// Applies a name typed in a window: another NDI source under it, and the name is kept. The same name is nothing to do.
// Only the window's button, the closing of the window and tests come here, never a single letter.
void apply_name(const std::string &typed)
{
	Global &g = G();
	if (g.closing)
		return;
	const std::string name = clean_ndi_name(typed);
	{
		std::lock_guard<std::mutex> lk(g.ctl);
		if (name == g.cfg.name)
			return;
		g.cfg.name = name;
		save_settings(g.cfg);
		publish_locked(g);
		reconcile_locked(g, true);
	}
	request_refresh();
}

void apply_name_task(void *param)
{
	std::unique_ptr<std::string> typed(static_cast<std::string *>(param));
	try {
		apply_name(*typed);
	} catch (...) {
	}
}

// What the window (or a test) sets, except the name. True when a setting changed.
bool apply_settings(const OutputSettings &in)
{
	Global &g = G();
	if (g.closing)
		return false;
	OutputSettings n = sanitize(in);
	{
		std::lock_guard<std::mutex> lk(g.ctl);
		if (n.enabled == g.cfg.enabled && n.start_with_obs == g.cfg.start_with_obs && n.fps == g.cfg.fps &&
		    n.half_size == g.cfg.half_size && n.boost_20db == g.cfg.boost_20db)
			return false; // nothing to draw again: that would take the keyboard focus from the field being typed in
		g.cfg.enabled = n.enabled;
		g.cfg.start_with_obs = n.start_with_obs;
		g.cfg.fps = n.fps;
		g.cfg.half_size = n.half_size;
		g.cfg.boost_20db = n.boost_20db;
		publish_locked(g);
		save_settings(g.cfg);
		reconcile_locked(g, true);
	}
	request_refresh();
	return true;
}

// ------------------------------------------------------------ the thread that pokes windows

void poker_main()
{
	Global &g = G();
	std::unique_lock<std::mutex> lk(g.pmx);
	while (!g.pstop) {
		if (!g.want_poke) {
			g.pcv.wait(lk);
			continue;
		}
		g.want_poke = false;
		lk.unlock();
		try {
			poke_windows();
		} catch (...) {
		}
		lk.lock();
	}
}

void ensure_poker(Global &g)
{
	std::lock_guard<std::mutex> lk(g.pmx);
	if (!g.poker && !g.pstop)
		g.poker = start_worker("ntj-ndi-ui", poker_main);
}

// ------------------------------------------------------------ texts and the window

RuntimeKind runtime_kind(const RuntimeInfo &ri)
{
	switch (ri.state) {
	case RuntimeState::Ready:
		return RuntimeKind::Ready;
	case RuntimeState::Missing:
		return RuntimeKind::Missing;
	case RuntimeState::TooOld:
		return RuntimeKind::TooOld;
	case RuntimeState::CannotLoad:
		return RuntimeKind::CannotLoad;
	default:
		return RuntimeKind::Unknown;
	}
}

StateInput current_state_input()
{
	Global &g = G();
	StateInput in;
	in.enabled = g.enabled;
	const RuntimeInfo ri = runtime_info();
	in.runtime = runtime_kind(ri);
	in.runtime_text = ri.text;
	in.advise_update = ri.advise_update;
	in.dropped = g.dropped;
	// OBS's side, as it is now (not only while the callbacks are on)
	obs_video_info ovi;
	if (obs_get_video() && obs_get_video_info(&ovi)) {
		const bool ok = ovi.output_format == VIDEO_FORMAT_NV12 || ovi.output_format == VIDEO_FORMAT_I420 ||
				ovi.output_format == VIDEO_FORMAT_BGRA;
		in.format_ok = ok;
		in.format_name = ok ? "" : get_video_format_name(ovi.output_format);
		in.full_range = ovi.range == VIDEO_RANGE_FULL;
		const uint32_t div = frame_divisor(ovi.fps_num, ovi.fps_den, g.cfg_fps);
		in.fps = send_rate(ovi.fps_num, ovi.fps_den, div).fps();
		in.size = send_size(ovi.output_width, ovi.output_height, g.cfg_half);
	}
	const int st = g.sender_state;
	in.failed = in.enabled && (st == kFailed || g.start_failed);
	if (st >= 0) {
		in.receivers = g.receivers;
		in.sending = g.attached;
		in.starting = st == kStarting;
		in.sound_behind_ms = g.attached ? g.sound_behind_ms.load() : 0;
	}
	return in;
}

void add_info(obs_properties_t *props, const std::string &name, const std::string &text, Tone tone)
{
	obs_property_t *p = obs_properties_add_text(props, name.c_str(), doctor::clean_text(text, 600).c_str(), OBS_TEXT_INFO);
	obs_property_text_set_info_type(p, tone == Tone::Bad       ? OBS_TEXT_INFO_ERROR
					   : tone == Tone::Warning ? OBS_TEXT_INFO_WARNING
								   : OBS_TEXT_INFO_NORMAL);
	obs_property_text_set_info_word_wrap(p, true);
}

void add_link(obs_properties_t *props, const char *name, const char *label, const char *url)
{
	obs_property_t *p = obs_properties_add_button2(props, name, label, nullptr, nullptr);
	obs_property_button_set_type(p, OBS_BUTTON_URL);
	obs_property_button_set_url(p, const_cast<char *>(url));
}

const char *window_name(void *)
{
	return "NTJ NDI output";
}

// The name field shows what was typed in this window (raw, with its spaces), not the cleaned name that is applied.
void write_settings_to(obs_data_t *d, Window *w)
{
	Global &g = G();
	OutputSettings s;
	{
		std::lock_guard<std::mutex> lk(g.pub);
		s = g.shown;
	}
	if (w) {
		std::lock_guard<std::mutex> lk(w->mx);
		s.name = w->typed;
	}
	obs_data_set_bool(d, "enabled", s.enabled);
	obs_data_set_bool(d, "start_with_obs", s.start_with_obs);
	obs_data_set_string(d, "name", s.name.c_str());
	obs_data_set_int(d, "fps", s.fps);
	obs_data_set_int(d, "size_mode", s.half_size ? 1 : 0);
	obs_data_set_int(d, "sound_mode", s.boost_20db ? 1 : 0);
}

std::string applied_name()
{
	Global &g = G();
	std::lock_guard<std::mutex> lk(g.pub);
	return g.shown.name;
}

void *window_create(obs_data_t *settings, obs_source_t *source)
{
	Window *w = nullptr;
	try {
		Global &g = G();
		w = new Window;
		w->source = source;
		w->typed = applied_name();
		write_settings_to(settings, w);
		w->weak = obs_source_get_weak_source(source);
		{
			std::lock_guard<std::mutex> lk(g.wmx);
			g.windows.push_back({w->weak, w});
		}
		ensure_poker(g);
		return w;
	} catch (...) {
		return w;
	}
}

void window_destroy(void *data)
{
	try {
		Global &g = G();
		auto *w = static_cast<Window *>(data);
		if (!w)
			return;
		{
			std::lock_guard<std::mutex> lk(g.wmx);
			for (auto it = g.windows.begin(); it != g.windows.end(); ++it)
				if (it->w == w) {
					g.windows.erase(it);
					break;
				}
		}
		// OK without the button must work. Cancel is safe: OBS first puts the old settings back, so nothing is pending.
		// This may run on any thread, so the name is applied on the user interface thread.
		const bool pending = w->name_pending;
		const std::string typed = w->typed;
		if (w->weak)
			obs_weak_source_release(w->weak);
		delete w;
		if (pending && !g.closing)
			queue_ui(apply_name_task, new std::string(typed));
	} catch (...) {
	}
}

void window_update(void *data, obs_data_t *settings)
{
	try {
		auto *w = static_cast<Window *>(data);
		OutputSettings s;
		s.enabled = obs_data_get_bool(settings, "enabled");
		s.start_with_obs = obs_data_get_bool(settings, "start_with_obs");
		s.name = obs_data_get_string(settings, "name");
		s.fps = static_cast<int>(obs_data_get_int(settings, "fps"));
		s.half_size = obs_data_get_int(settings, "size_mode") == 1;
		s.boost_20db = obs_data_get_int(settings, "sound_mode") == 1;
		if (w) {
			{
				std::lock_guard<std::mutex> lk(w->mx);
				w->typed = s.name;
			}
			w->name_pending = clean_ndi_name(s.name) != applied_name();
		}
		// The name in s is not used. A window with a name that is being typed is skipped by poke_windows, so when
		// another setting changed in it (the headline depends on it) it is drawn again here, once: the focus is on
		// the control that was just changed, and the typed text stays.
		if (apply_settings(s) && w && w->name_pending && w->source) {
			const int state = G().sender_state; // read before drawing: what comes after it is drawn by poke_windows
			w->waits_from = state == kStarting || state == kFailed ? state : -1;
			obs_source_update_properties(w->source);
		}
	} catch (...) {
	}
}

// The button: the typed name goes on the air now.
bool use_name_clicked(obs_properties_t *, obs_property_t *, void *priv)
{
	try {
		auto *w = static_cast<Window *>(priv);
		if (!w)
			return false;
		std::string typed;
		{
			std::lock_guard<std::mutex> lk(w->mx);
			typed = w->typed;
		}
		apply_name(typed);
		const std::string now = applied_name();
		{
			std::lock_guard<std::mutex> lk(w->mx);
			w->typed = now;
		}
		w->name_pending = false;
		return true;
	} catch (...) {
		return false;
	}
}

obs_properties_t *window_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	try {
		auto *w = static_cast<Window *>(data);
		if (w && w->source) {
			// A hotkey or another window may have changed things since this window was drawn last.
			if (obs_data_t *d = obs_source_get_settings(w->source)) {
				write_settings_to(d, w);
				obs_data_release(d);
			}
		}
		const StateText t = build_state_text(current_state_input());
		add_info(props, "state", t.headline, t.tone);
		if (t.runtime_link)
			add_link(props, "runtime_link", "Download the NDI runtime", kRuntimeUrl);

		obs_properties_add_bool(props, "enabled", "Send OBS's picture and sound over NDI");
		obs_properties_add_bool(props, "start_with_obs", "Start sending when OBS starts");
		obs_properties_add_text(props, "name", "NDI name", OBS_TEXT_DEFAULT);
		obs_properties_add_button2(props, "use_name", "Use this name", use_name_clicked, w);
		add_info(props, "name_help",
			 "A new name is used when you press \"Use this name\" or close this window. Receivers lose the picture "
			 "for a moment when the name changes.",
			 Tone::Normal);
		obs_property_t *fps = obs_properties_add_list(props, "fps", "Pictures per second", OBS_COMBO_TYPE_LIST,
							      OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(fps, "30 (recommended)", 30);
		obs_property_list_add_int(fps, "60", 60);
		obs_property_t *size = obs_properties_add_list(props, "size_mode", "Picture size", OBS_COMBO_TYPE_LIST,
							       OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(size, "Full size, as in OBS", 0);
		obs_property_list_add_int(size, "1280x720 (less network, not less processor)", 1);
		obs_property_t *snd = obs_properties_add_list(props, "sound_mode", "Sound level", OBS_COMBO_TYPE_LIST,
							      OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(snd, "As in OBS", 0);
		obs_property_list_add_int(snd, "+20 dB (NDI's recommendation)", 1);

		for (size_t i = 0; i < t.notes.size(); i++)
			add_info(props, "note_" + std::to_string(i), t.notes[i], Tone::Normal);
		add_info(props, "trademark", kTrademark, Tone::Normal);
		add_link(props, "ndi_link", "ndi.video", kNdiUrl);
	} catch (...) {
	}
	return props;
}

void open_window_task(void *)
{
	Global &g = G();
	try {
		if (g.closing)
			return;
		{
			// A runtime that has been installed since is noticed here.
			std::lock_guard<std::mutex> lk(g.ctl);
			if (g.sender && (g.sender->state == kFailed || g.sender->state == kGone))
				reconcile_locked(g, true);
		}
		obs_data_t *settings = obs_data_create();
		obs_source_t *src = obs_source_create_private(kWindowId, "NTJ NDI output", settings);
		obs_data_release(settings);
		if (!src) {
			blog(LOG_WARNING, "%s the window could not be made", kLog);
			return;
		}
		obs_frontend_open_source_properties(src);
		obs_source_release(src);
	} catch (...) {
	}
}

void menu_cb(void *)
{
	try {
		open_window_task(nullptr);
	} catch (...) {
	}
}

void hotkey_cb(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	try {
		if (pressed && !G().closing)
			queue_ui(toggle_task);
	} catch (...) {
	}
}

void save_cb(obs_data_t *save_data, bool saving, void *)
{
	try {
		Global &g = G();
		if (g.hotkey == OBS_INVALID_HOTKEY_ID)
			return;
		if (saving) {
			obs_data_array_t *a = obs_hotkey_save(g.hotkey);
			obs_data_set_array(save_data, "ntj_ndi_output_hotkey", a);
			obs_data_array_release(a);
		} else {
			// A collection from before this plugin has no entry: its key stays. A key that was removed on purpose is
			// saved as an empty list, which is loaded.
			obs_data_array_t *a = obs_data_get_array(save_data, "ntj_ndi_output_hotkey");
			if (a)
				obs_hotkey_load(g.hotkey, a);
			obs_data_array_release(a);
		}
	} catch (...) {
	}
}

void finished_loading_task(void *)
{
	Global &g = G();
	try {
		if (g.closing)
			return;
		std::lock_guard<std::mutex> lk(g.ctl);
		if (g.cfg.start_with_obs && !g.cfg.enabled) {
			g.cfg.enabled = true;
			publish_locked(g);
		}
		reconcile_locked(g, g.cfg.enabled);
	} catch (...) {
	}
}

void event_cb(enum obs_frontend_event event, void *)
{
	Global &g = G();
	try {
		if (g.closing && event != OBS_FRONTEND_EVENT_EXIT)
			return;
		switch (event) {
		case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING: {
			// OBS resets its video right after this event returns: the callbacks must be off by then.
			std::lock_guard<std::mutex> lk(g.ctl);
			g.blocked = true;
			g.blocked_a = true;
			detach_locked(g, false);
			break;
		}
		case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
			std::lock_guard<std::mutex> lk(g.ctl);
			g.blocked = false;
			g.blocked_a = false;
			reconcile_locked(g, false);
			break;
		}
		case OBS_FRONTEND_EVENT_FINISHED_LOADING: {
			finished_loading_task(nullptr);
			break;
		}
		case OBS_FRONTEND_EVENT_EXIT:
			shut_down_output();
			break;
		default:
			break;
		}
	} catch (...) {
	}
}

void register_window_source()
{
	obs_source_info info = {};
	info.id = kWindowId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_CAP_DISABLED;
	info.get_name = window_name;
	info.create = window_create;
	info.destroy = window_destroy;
	info.update = window_update;
	info.get_properties = window_properties;
	obs_register_source(&info);
}

} // namespace

// ------------------------------------------------------------ the public interface

void register_output(const std::string &config_folder)
{
	Global &g = G();
	try {
		if (g.registered)
			return;
		g.registered = true;
		g_config_folder = config_folder;
		while (g_config_folder.size() > 1 && (g_config_folder.back() == '/' || g_config_folder.back() == '\\'))
			g_config_folder.pop_back();
		g.closing = false;
		{
			std::lock_guard<std::mutex> lk(g.ctl);
			g.cfg = load_settings();
			g.cfg.enabled = false;
			publish_locked(g);
		}
		register_window_source();
	} catch (...) {
	}
}

void output_post_load()
{
	Global &g = G();
	try {
		if (g.post_loaded || g.closing)
			return;
		g.post_loaded = true;
		g.hotkey = obs_hotkey_register_frontend("ntj_ndi_output.toggle", "NTJ NDI output on/off", hotkey_cb, nullptr);
		obs_frontend_add_save_callback(save_cb, nullptr);
		g.save_cb_added = true;
		obs_frontend_add_event_callback(event_cb, nullptr);
		g.event_cb_added = true;
		obs_frontend_add_tools_menu_item("NTJ NDI output", menu_cb, nullptr);
	} catch (...) {
	}
}

void shut_down_output()
{
	Global &g = G();
	try {
		if (g.closing.exchange(true))
			return;
		{
			std::lock_guard<std::mutex> lk(g.ctl);
			// The callbacks first, then the threads, then the NDI source.
			detach_locked(g, false);
			retire_sender_locked(g);
			g.cfg.enabled = false;
			publish_locked(g);
		}
		{
			std::lock_guard<std::mutex> lk(g.pmx);
			g.pstop = true;
		}
		g.pcv.notify_all();
		Worker *poker;
		{
			std::lock_guard<std::mutex> lk(g.ctl);
			reap_sessions_locked(g, kWorkerStopMs);
			reap_senders_locked(g, kSenderStopMs);
		}
		{
			std::lock_guard<std::mutex> lk(g.pmx);
			poker = g.poker;
			g.poker = nullptr;
		}
		if (!join_worker(poker, kWorkerStopMs))
			blog(LOG_WARNING, "%s a thread did not end in time", kLog);
		if (g.hotkey != OBS_INVALID_HOTKEY_ID) {
			obs_hotkey_unregister(g.hotkey);
			g.hotkey = OBS_INVALID_HOTKEY_ID;
		}
		if (g.save_cb_added) {
			obs_frontend_remove_save_callback(save_cb, nullptr);
			g.save_cb_added = false;
		}
		if (g.event_cb_added) {
			obs_frontend_remove_event_callback(event_cb, nullptr);
			g.event_cb_added = false;
		}
		// Each window releases its own weak reference when it ends.
		std::lock_guard<std::mutex> lk(g.wmx);
		g.windows.clear();
	} catch (...) {
	}
}

bool output_still_running()
{
	return g_threads_alive.load() > 0 || g_sender_left.load();
}

OutputStats output_stats()
{
	OutputStats o;
	try {
		Global &g = G();
		o.enabled = g.enabled;
		const StateInput in = current_state_input();
		o.receivers = in.receivers;
		o.sending = in.sending && in.receivers > 0;
		o.width = in.size.w;
		o.height = in.size.h;
		o.fps = in.fps;
		o.sent = g.sent;
		o.dropped = g.dropped;
		o.network_kbps = network_kbps(in.size.w, in.size.h, in.fps, 1);
		o.text = build_state_text(in).headline;
	} catch (...) {
	}
	return o;
}

std::string output_ndi_name()
{
	try {
		Global &g = G();
		std::lock_guard<std::mutex> lk(g.pub);
		return g.active_full;
	} catch (...) {
		return std::string();
	}
}

// For the tests: what the callbacks did, and how many threads of this output are alive.
struct OutputDebug {
	uint64_t video_cb_calls, video_copies, audio_cb_calls, audio_blocks, audio_dropped, attaches, detaches, sent, dropped;
	uint64_t video_cb_max_ns;
	int threads_alive;
	bool attached;
	int64_t video_lag_ns, audio_lag_ns; // averages, INT64_MIN = not measured
	int sound_behind_ms;
};

OutputDebug output_debug();
OutputDebug output_debug()
{
	Global &g = G();
	return {g.video_cb_calls, g.video_copies, g.audio_cb_calls, g.audio_blocks, g.audio_dropped, g.attaches, g.detaches,
		g.sent,           g.dropped,      g.video_cb_max_ns, g_threads_alive.load(), g.attached.load(),
		g.v_lag_ns.load(), g.a_lag_ns.load(), g.sound_behind_ms.load()};
}

} // namespace ntj::ndi
