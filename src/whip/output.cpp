// Sends OBS's program picture to a WHIP server. See output.hpp and the README.
//
// OBS has the parts: the output "whip_output_video", the service "whip_custom" and its H.264 encoders. OBS's own window
// offers WHIP only in place of the stream. Here a second output runs next to it, with an encoder of its own on OBS's
// main video. Nothing of the stream or the recording is touched: no encoder is shared, and no call goes to another output.
//
// Who does what
//   UI thread      the window, the hotkey, OBS's events. It never starts, stops or releases the output: OBS's WHIP output
//                  waits for the server in those calls, up to 8 seconds, and cannot be interrupted.
//   ntj-whip       makes one connection after the other and ends them. It runs only while sending is switched on.
//   ntj-whip-ui    asks open settings windows to draw again when they would say something else.
//
// OBS may reset its video, and free what an encoder points at, whenever no output is active. Our encoder exists before
// that: OBS makes it first and then asks the server. So a raw video callback that does nothing holds OBS's video from
// before the encoder is made until the output is active, or until both are gone again (class VideoHold). OBS then
// answers a reset with "video is active", as it does during a stream.
//
// Locks: g.ctl guards what the thread should do, and is held for a few instructions only. g.pub guards what is shown.
#include "output.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <obs.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "doctor/text.hpp"
#include "http.hpp"
#include "logic.hpp"

// util/threading.h is not usable with mingw; this one function is all that is needed from it.
extern "C" void os_set_thread_name(const char *name);

namespace ntj::whip {

namespace {

constexpr const char *kLog = "[ntj-whip]";
constexpr const char *kTitle = "Send program by WHIP";
constexpr const char *kWindowId = "ntj_whip_output_window";
constexpr const char *kOutputId = "whip_output_video";
constexpr const char *kServiceId = "whip_custom";
constexpr const char *kHotkeyData = "ntj_whip_output_hotkey";

constexpr int kReachMs = 3000;        // how long the server's port may take to answer
constexpr int kConnectMs = 15000;     // OBS gives up after 8 s by itself; this is for a build that does not
constexpr int kNothingPassesMs = 8000; // accepted, and no picture went out: say so
constexpr int kNoPictureMs = 30000;   // and start again
constexpr int kEndCaptureMs = 5000;   // how long OBS may take to let go of the encoder
constexpr int kGraceMs = 300;         // OBS's own threads finish their last lines after "not active"
constexpr int kVideoFreeMs = 9500;    // how long a profile change waits: a question to the server takes 8 s at most
constexpr int kExitMs = 18000;        // a question and a goodbye, or two goodbyes after a lost connection, 8 s each at most
constexpr int kTickMs = 250;

int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

// ------------------------------------------------------------ threads

std::atomic<int> g_threads_alive{0};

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

// nullptr when the thread cannot start.
Worker *start_worker(const char *name, void (*fn)())
{
	auto *w = new Worker;
	g_threads_alive++;
	try {
		w->th = std::thread([w, name, fn] {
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

// Waits at most `ms`. A thread that does not end is let go and its Worker is never freed.
bool join_worker(Worker *w, int ms)
{
	if (!w)
		return true;
	const int64_t until = now_ms() + ms;
	while (!w->done && now_ms() < until)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	if (!w->done) {
		w->th.detach();
		pin_module();
		return false;
	}
	w->th.join();
	delete w;
	return true;
}

// ------------------------------------------------------------ global state

// What a window knows besides OBS's settings object: what was typed and is not used yet.
struct Window {
	obs_source_t *source = nullptr;    // not owned
	obs_weak_source_t *weak = nullptr; // the one in Global::windows
	std::mutex mx;
	Settings typed;                     // under mx; address and token as typed
	std::atomic<bool> pending{false};   // typed is not what is used
	std::atomic<bool> enabled{false}, start_with_obs{false}; // the switches as they stand in this window
};

struct WindowRef {
	obs_weak_source_t *weak;
	Window *w;
};

struct Shown {
	Phase phase = Phase::Off;
	Failure failure = Failure::None;
	std::string detail;
	int retry_s = 0;
	std::string encoder;
	doctor::Encoder encoder_kind = doctor::Encoder::None;
	double mbps = 0;
	uint64_t lost = 0;
	bool nothing_passes = false;
};

struct Global {
	std::mutex ctl;
	std::condition_variable cv; // with ctl: something for the thread, or something it waits for
	Settings cfg;
	uint64_t version = 0;   // counts every change that needs a new connection, and every switching on
	bool paused = false;    // OBS is changing its profile
	Worker *worker = nullptr;
	bool worker_runs = false; // false: it will not look at anything any more, and ends in a moment
	std::atomic<bool> stop_now{false}; // the connection that is being made or runs is not wanted any more

	bool registered = false, post_loaded = false;
	bool event_cb_added = false, save_cb_added = false;
	obs_hotkey_id hotkey = OBS_INVALID_HOTKEY_ID;
	std::atomic<bool> closing{false};
	std::atomic<bool> video_held{false}; // an encoder of ours points at OBS's video

	std::mutex pub;
	Settings shown_cfg;
	Shown shown;

	std::mutex pmx;
	std::condition_variable pcv;
	bool want_poke = false, pstop = false;
	Worker *poker = nullptr;

	std::mutex wmx;
	std::vector<WindowRef> windows;
};

Global &G()
{
	static Global *g = new Global; // never freed: tasks and callbacks may still come after the last use
	return *g;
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

void show(const std::function<void(Shown &)> &change)
{
	Global &g = G();
	{
		std::lock_guard<std::mutex> lk(g.pub);
		change(g.shown);
	}
	request_refresh();
}

void queue_ui(obs_task_t task, void *param = nullptr)
{
	obs_queue_task(OBS_TASK_UI, task, param, false);
}

// ------------------------------------------------------------ settings on disk

std::string g_config_folder;

std::string settings_file()
{
	return g_config_folder.empty() ? std::string() : g_config_folder + "/whip_output.json";
}

Settings load_settings()
{
	Settings s;
	const std::string file = settings_file();
	obs_data_t *d = file.empty() ? nullptr : obs_data_create_from_json_file(file.c_str());
	if (!d)
		return s;
	s.start_with_obs = obs_data_get_bool(d, "start_with_obs");
	s.address = obs_data_get_string(d, "address");
	s.token = obs_data_get_string(d, "token");
	if (obs_data_has_user_value(d, "mbps"))
		s.mbps = static_cast<int>(obs_data_get_int(d, "mbps"));
	s.encoder = std::strcmp(obs_data_get_string(d, "encoder"), "x264") == 0 ? EncoderChoice::X264 : EncoderChoice::Card;
	obs_data_release(d);
	return sanitize(s);
}

void save_settings(const Settings &s)
{
	const std::string file = settings_file();
	if (file.empty())
		return;
	os_mkdirs(g_config_folder.c_str());
	obs_data_t *d = obs_data_create();
	obs_data_set_bool(d, "start_with_obs", s.start_with_obs);
	obs_data_set_string(d, "address", s.address.c_str());
	obs_data_set_string(d, "token", s.token.c_str());
	obs_data_set_int(d, "mbps", s.mbps);
	obs_data_set_string(d, "encoder", s.encoder == EncoderChoice::X264 ? "x264" : "card");
#ifndef _WIN32
	// The token is in it: nobody else on this PC may read it. OBS writes into the file that is there and keeps its rights.
	const std::string part = file + ".tmp";
	const int fd = open(part.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0) {
		if (fchmod(fd, 0600) != 0)
			blog(LOG_WARNING, "%s the rights of the settings file could not be set", kLog);
		close(fd);
	}
#endif
	// No backup file: a token that was replaced or deleted would stay in it.
	if (!obs_data_save_json_safe(d, file.c_str(), "tmp", nullptr))
		blog(LOG_WARNING, "%s the settings could not be saved", kLog);
	obs_data_release(d);
}

// ------------------------------------------------------------ what this OBS has

bool obs_has_whip()
{
	return obs_get_output_flags(kOutputId) != 0;
}

std::vector<std::string> h264_encoders()
{
	std::vector<std::string> out;
	const char *id = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
		const char *codec = obs_get_encoder_codec(id);
		if (codec && std::strcmp(codec, "h264") == 0 && obs_get_encoder_type(id) == OBS_ENCODER_VIDEO)
			out.push_back(id);
	}
	return out;
}

// ------------------------------------------------------------ one connection (thread ntj-whip)

// Shared with OBS's signals, which may come from any thread of OBS and also while the output is released.
struct Signals {
	std::mutex mx;
	std::condition_variable cv;
	bool started = false, stopped = false;
	int code = 0;
	std::string error;
};

void on_start(void *data, calldata_t *)
{
	auto *s = static_cast<Signals *>(data);
	{
		std::lock_guard<std::mutex> lk(s->mx);
		s->started = true;
	}
	s->cv.notify_all();
}

void on_stop(void *data, calldata_t *cd)
{
	auto *s = static_cast<Signals *>(data);
	try {
		std::lock_guard<std::mutex> lk(s->mx);
		if (!s->stopped) {
			s->code = static_cast<int>(calldata_int(cd, "code"));
			const char *e = calldata_string(cd, "last_error");
			s->error = e ? e : "";
		}
		s->stopped = true;
	} catch (...) {
	}
	s->cv.notify_all();
}

void hold_cb(void *, struct video_data *) {}

// See the top of the file. It is put on by the UI thread, because only there no reset of the video can be under way. OBS
// brings a picture out of the graphics card for it, so it stays only as long as it is needed.
class VideoHold {
	struct Request {
		std::mutex mx;
		std::condition_variable cv;
		bool wanted = true, on = false, done = false;
	};
	std::shared_ptr<Request> r = std::make_shared<Request>();

public:
	// False when it is not wanted any more, or OBS's UI thread does not come round to it.
	bool take()
	{
		auto *param = new std::shared_ptr<Request>(r);
		queue_ui(
			[](void *p) {
				std::unique_ptr<std::shared_ptr<Request>> req(static_cast<std::shared_ptr<Request> *>(p));
				Request &q = **req;
				std::lock_guard<std::mutex> lk(q.mx);
				if (q.wanted && obs_get_video()) {
					G().video_held = true;
					obs_add_raw_video_callback2(nullptr, 1000, hold_cb, &q);
					q.on = true;
				}
				q.done = true;
				q.cv.notify_all();
			},
			param);
		std::unique_lock<std::mutex> lk(r->mx);
		const int64_t until = now_ms() + 10000;
		while (!r->done && now_ms() < until && !G().stop_now)
			r->cv.wait_for(lk, std::chrono::milliseconds(50));
		r->wanted = false; // a task that comes later does nothing
		return r->on;
	}
	void release()
	{
		std::lock_guard<std::mutex> lk(r->mx);
		r->wanted = false;
		if (r->on)
			obs_remove_raw_video_callback(hold_cb, r.get());
		r->on = false;
	}
	~VideoHold() { release(); }
};

void video_free()
{
	Global &g = G();
	{
		std::lock_guard<std::mutex> lk(g.ctl);
		g.video_held = false;
	}
	g.cv.notify_all();
}

struct Connection {
	Signals signals;
	obs_service_t *service = nullptr;
	obs_encoder_t *encoder = nullptr;
	obs_output_t *output = nullptr;
	bool holds_video = false; // the running encoder does it, and VideoHold not any more

	void watch(bool on)
	{
		signal_handler_t *sh = obs_output_get_signal_handler(output);
		(on ? signal_handler_connect : signal_handler_disconnect)(sh, "start", on_start, &signals);
		(on ? signal_handler_connect : signal_handler_disconnect)(sh, "stop", on_stop, &signals);
	}

	// Makes the output with this encoder and starts it. False, with what OBS said, when the encoder does not work.
	bool start(const Settings &cfg, const EncoderKind &kind, std::string &error)
	{
		obs_data_t *d = obs_data_create();
		obs_data_set_string(d, "service", "WHIP");
		obs_data_set_string(d, "server", cfg.address.c_str());
		obs_data_set_string(d, "bearer_token", cfg.token.c_str());
		service = obs_service_create_private(kServiceId, "ntj whip service", d);
		obs_data_release(d);

		d = obs_data_create();
		const EncoderSettings es = encoder_settings(kind, cfg.mbps);
		for (const auto &v : es.strings)
			obs_data_set_string(d, v.first.c_str(), v.second.c_str());
		for (const auto &v : es.ints)
			obs_data_set_int(d, v.first.c_str(), v.second);
		for (const auto &v : es.bools)
			obs_data_set_bool(d, v.first.c_str(), v.second);
		// What the service of OBS wants of an encoder. OBS's own window asks it for the stream; for this output nobody else does.
		if (service)
			obs_service_apply_encoder_settings(service, d, nullptr);
		encoder = obs_video_encoder_create(kind.id.c_str(), "ntj whip encoder", d, nullptr);
		obs_data_release(d);

		output = obs_output_create(kOutputId, "ntj whip output", nullptr, nullptr);
		if (!service || !encoder || !output)
			return false;
		// As OBS does it for its stream: from I444 or RGB an encoder would make H.264 4:4:4, which receivers do not decode.
		switch (video_output_get_format(obs_get_video())) {
		case VIDEO_FORMAT_I420:
		case VIDEO_FORMAT_NV12:
		case VIDEO_FORMAT_I010:
		case VIDEO_FORMAT_P010: break;
		default: obs_encoder_set_preferred_video_format(encoder, VIDEO_FORMAT_NV12);
		}
		obs_encoder_set_video(encoder, obs_get_video());
		obs_output_set_video_encoder(output, encoder);
		obs_output_set_service(output, service);
		obs_output_set_reconnect_settings(output, 0, 0); // this file has its own pauses
		watch(true);
		if (obs_output_start(output))
			return true;
		const char *e = obs_output_get_last_error(output);
		if (!e || !*e)
			e = obs_encoder_get_last_error(encoder);
		error = e ? e : "";
		return false;
	}

	bool was_started()
	{
		std::lock_guard<std::mutex> lk(signals.mx);
		return signals.started;
	}

	// Lets go of OBS's video first, which takes milliseconds, and then of the output, which says goodbye to the server.
	// Must not be called while OBS is still asking the server (`signals` has neither start nor stop).
	void end()
	{
		if (output) {
			if (obs_output_active(output)) {
				obs_output_end_data_capture(output);
				const int64_t until = now_ms() + kEndCaptureMs;
				while (obs_output_active(output) && now_ms() < until)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				video_free();
			} else if (holds_video) {
				video_free(); // OBS stopped it by itself; the goodbye below can take long
			}
			if (was_started())
				std::this_thread::sleep_for(std::chrono::milliseconds(kGraceMs));
			watch(false);
			obs_output_release(output);
		}
		if (encoder)
			obs_encoder_release(encoder);
		if (service)
			obs_service_release(service);
		output = nullptr;
		encoder = nullptr;
		service = nullptr;
	}
	~Connection() { end(); }
};

bool wanted()
{
	return !G().stop_now;
}

// What the thread reports. The UI thread sets stop_now first and then what is shown, so an old report never covers that.
void report(const std::function<void(Shown &)> &change)
{
	show([&](Shown &s) {
		if (wanted())
			change(s);
	});
}

// OBS says only that the server refused. One more question, with the token and without an offer, brings the reason.
Failure ask_why(const Settings &cfg, const Address &a)
{
	if (a.https)
		return Failure::Refused; // our small HTTP client has no TLS
	mcam::HttpLimits lim;
	lim.read_timeout_ms = 3000;
	lim.total_timeout_ms = 4000;
	const std::string auth = cfg.token.empty() ? "" : "Authorization: Bearer " + cfg.token + "\r\n";
	const mcam::HttpResult r =
		mcam::http_post(a.host, a.port, a.authority, a.path, "application/sdp", "v=0\r\n", lim, G().stop_now, auth);
	return r.ok ? failure_from_status(r.status) : Failure::Refused;
}

std::string obs_words(const std::string &s)
{
	return doctor::redact(doctor::clean_text(s, 200));
}

struct Result {
	Failure failure = Failure::None;
	std::string detail;
	bool accepted = false; // the server said yes
	int64_t sent_ms = 0;   // how long pictures went out
};

Result connect_and_send(const Settings &cfg)
{
	Result res;
	const Address a = parse_address(cfg.address);
	auto fail = [&](Failure f, const std::string &detail = std::string()) {
		res.failure = f;
		res.detail = obs_words(detail);
		return res;
	};
	// Without a server no encoder is opened: a card has few places, and OBS would wait 8 seconds.
	bool no_route;
	if (!mcam::tcp_reachable(a.host, a.port, kReachMs, G().stop_now, no_route)) {
#ifdef __APPLE__
		if (no_route)
			return fail(Failure::NotAllowed);
#endif
		return fail(Failure::Unreachable);
	}

	struct FreeAtEnd {
		~FreeAtEnd() { video_free(); }
	} free_at_end; // after `hold`, which goes after the connection
	VideoHold hold;
	if (!hold.take())
		return fail(Failure::Internal);

	std::unique_ptr<Connection> c;
	EncoderKind kind;
	std::string error;
	for (const EncoderKind &k : encoder_candidates(h264_encoders(), cfg.encoder)) {
		if (!wanted())
			return res;
		auto next = std::make_unique<Connection>();
		std::string e;
		if (next->start(cfg, k, e)) {
			c = std::move(next);
			kind = k;
			break;
		}
		if (error.empty())
			error = e;
		if (!next->output || !next->service)
			return fail(Failure::Internal);
	}
	if (!c)
		return fail(Failure::NoEncoder, error);
	report([&](Shown &s) {
		s.encoder = kind.title;
		s.encoder_kind = kind.doctor;
	});

	Signals &sig = c->signals;
	{
		// Also when it is not wanted any more: the question to the server cannot be taken back.
		std::unique_lock<std::mutex> lk(sig.mx);
		const int64_t until = now_ms() + kConnectMs;
		while (!sig.started && !sig.stopped && now_ms() < until)
			sig.cv.wait_for(lk, std::chrono::milliseconds(100));
	}
	auto stopped = [&] {
		std::lock_guard<std::mutex> lk(sig.mx);
		return sig.stopped;
	};
	// Says so first: the goodbye to a server that is gone takes up to 16 seconds.
	auto end_after_failure = [&] {
		report([&](Shown &s) {
			s = Shown();
			s.phase = Phase::Waiting;
			s.failure = res.failure;
			s.detail = res.detail;
		});
		c->end();
	};
	auto why = [&](Failure otherwise) {
		int code;
		std::string e;
		{
			std::lock_guard<std::mutex> lk(sig.mx);
			code = sig.code;
			e = sig.error;
		}
		if (code == OBS_OUTPUT_INVALID_STREAM) {
			c->end();
			return fail(wanted() ? ask_why(cfg, a) : Failure::Refused, e);
		}
		fail(code == OBS_OUTPUT_ENCODE_ERROR ? Failure::NoEncoder : otherwise, e);
		end_after_failure();
		return res;
	};
	{
		std::unique_lock<std::mutex> lk(sig.mx);
		if (!sig.started) {
			lk.unlock();
			return why(Failure::NoAnswer);
		}
	}
	c->holds_video = true;
	hold.release(); // the running encoder holds OBS's video now
	res.accepted = true;
	report([](Shown &s) { s.phase = Phase::Accepted; });

	const int64_t accepted_at = now_ms();
	const uint32_t skipped0 = video_output_get_skipped_frames(obs_get_video());
	int64_t first_ms = 0, rate_ms = accepted_at, shown_ms = 0;
	uint64_t rate_bytes = 0;
	while (wanted() && !stopped()) {
		{
			std::unique_lock<std::mutex> lk(sig.mx);
			if (!sig.stopped)
				sig.cv.wait_for(lk, std::chrono::milliseconds(kTickMs));
		}
		const int64_t now = now_ms();
		const uint64_t bytes = obs_output_get_total_bytes(c->output);
		if (!first_ms) {
			if (bytes > 0) {
				first_ms = rate_ms = now;
				rate_bytes = bytes;
				blog(LOG_INFO, "%s sending, encoder %s, %d Mbps", kLog, kind.title.c_str(), cfg.mbps);
			} else if (now - accepted_at > kNoPictureMs) {
				fail(Failure::NoPicture);
				end_after_failure();
				return res;
			} else if (now - accepted_at > kNothingPassesMs && shown_ms == 0) {
				shown_ms = now;
				report([](Shown &s) { s.nothing_passes = true; });
			}
			continue;
		}
		if (now - rate_ms < 1000)
			continue;
		const double mbps = bytes > rate_bytes ? static_cast<double>(bytes - rate_bytes) * 8.0 / 1000.0 /
								 static_cast<double>(now - rate_ms)
						       : 0;
		const uint32_t lost = video_output_get_skipped_frames(obs_get_video()) - skipped0;
		rate_ms = now;
		rate_bytes = bytes;
		report([&](Shown &s) {
			s.phase = Phase::Sending;
			s.nothing_passes = false;
			s.mbps = mbps;
			s.lost = lost;
		});
	}
	res.sent_ms = first_ms ? now_ms() - first_ms : 0;
	if (stopped())
		return why(first_ms ? Failure::Lost : Failure::NoPicture);
	c->end();
	return res;
}

void worker_main()
{
	Global &g = G();
	Tries tries;
	uint64_t seen = 0;
	for (;;) {
		Settings cfg;
		{
			std::unique_lock<std::mutex> lk(g.ctl);
			if (g.closing || !g.cfg.enabled) {
				g.worker_runs = false;
				show([](Shown &s) { s = Shown(); });
				return;
			}
			if (g.paused) {
				show([](Shown &s) { s.phase = Phase::Paused; });
				g.cv.wait(lk);
				continue;
			}
			g.stop_now = false;
			cfg = g.cfg;
			if (seen != g.version)
				tries = Tries();
			seen = g.version;
		}
		if (!parse_address(cfg.address).ok || !obs_has_whip()) {
			std::unique_lock<std::mutex> lk(g.ctl);
			g.cv.wait(lk, [&] { return g.closing || !g.cfg.enabled || g.version != seen; });
			continue;
		}
		report([](Shown &s) {
			s = Shown();
			s.phase = Phase::Connecting;
		});
		Result r;
		try {
			r = connect_and_send(cfg);
		} catch (...) {
			r.failure = Failure::Internal;
			video_free();
		}
		if (!wanted() || r.failure == Failure::None)
			continue; // switched off, changed, or a profile change: the top of the loop knows
		const bool over = tries.failed(r.failure, parse_address(cfg.address).https, r.accepted, r.sent_ms);
		const int pause = tries.pause_ms();
		StateInput words; // the log gets the same sentence, which has neither the address nor the token
		words.enabled = true;
		words.https = parse_address(cfg.address).https;
		words.phase = over ? Phase::Stopped : Phase::Waiting;
		words.failure = r.failure;
		words.choice = cfg.encoder;
		words.retry_in_s = pause / 1000;
		blog(LOG_WARNING, "%s %s%s%s", kLog, build_state_text(words).headline.c_str(), r.detail.empty() ? "" : " OBS says: ",
		     r.detail.c_str());
		// Under the lock, so that nothing changes between what is said and the waiting for a change.
		std::unique_lock<std::mutex> lk(g.ctl);
		if (!wanted())
			continue;
		show([&](Shown &s) {
			s.phase = words.phase;
			s.failure = r.failure;
			s.detail = r.detail;
			s.retry_s = words.retry_in_s;
		});
		auto changed = [&] { return g.closing || !g.cfg.enabled || g.paused || g.version != seen; };
		if (!over) {
			g.cv.wait_for(lk, std::chrono::milliseconds(pause), changed);
		} else {
			g.cv.wait(lk, [&] { return g.closing || !g.cfg.enabled || g.version != seen; });
		}
	}
}

// ------------------------------------------------------------ what the UI thread changes

void publish_locked(Global &g)
{
	std::lock_guard<std::mutex> lk(g.pub);
	g.shown_cfg = g.cfg;
}

// Starts the thread when sending is on, and tells it that something changed. The thread ends by itself when it is off.
void apply_locked(Global &g, bool new_connection)
{
	if (new_connection || !g.cfg.enabled) {
		g.version++;
		g.stop_now = true;
		show([](Shown &s) {
			s = Shown();
			s.phase = Phase::Connecting;
		});
	}
	publish_locked(g);
	if (g.cfg.enabled && !g.closing && !g.worker_runs) {
		join_worker(g.worker, 1000);
		g.worker = start_worker("ntj-whip", worker_main);
		g.worker_runs = g.worker != nullptr;
	}
	g.cv.notify_all();
}

// On the UI thread. The settings as they shall be from now on.
void apply_settings(const Settings &in)
{
	Global &g = G();
	const Settings n = sanitize(in);
	{
		std::lock_guard<std::mutex> lk(g.ctl);
		if (g.closing)
			return;
		const bool turned_on = n.enabled && !g.cfg.enabled, connection = !same_connection(n, g.cfg);
		const bool changed = connection || n.enabled != g.cfg.enabled || n.start_with_obs != g.cfg.start_with_obs;
		if (!changed)
			return; // nothing to draw again: that would take the keyboard focus from the field being typed in
		g.cfg = n;
		save_settings(g.cfg);
		apply_locked(g, turned_on || connection);
	}
	request_refresh();
}

Settings applied()
{
	Global &g = G();
	std::lock_guard<std::mutex> lk(g.pub);
	return g.shown_cfg;
}

void toggle_task(void *)
{
	try {
		Settings s = applied();
		s.enabled = !s.enabled;
		apply_settings(s);
	} catch (...) {
	}
}

// ------------------------------------------------------------ the windows

StateInput state_input()
{
	Global &g = G();
	StateInput in;
	in.obs_has_whip = obs_has_whip();
	Settings cfg;
	{
		std::lock_guard<std::mutex> lk(g.pub);
		cfg = g.shown_cfg;
		in.phase = g.shown.phase;
		in.failure = g.shown.failure;
		in.detail = g.shown.detail;
		in.encoder = g.shown.encoder;
		in.mbps = g.shown.mbps;
		in.lost = g.shown.lost;
		in.nothing_passes = g.shown.nothing_passes;
		in.retry_in_s = g.shown.retry_s;
	}
	const Address a = parse_address(cfg.address);
	in.enabled = cfg.enabled;
	in.choice = cfg.encoder;
	in.address_ok = a.ok;
	in.address_error = a.error;
	in.https = a.https;
	obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.fps_den) {
		in.width = static_cast<int>(ovi.output_width);
		in.height = static_cast<int>(ovi.output_height);
		in.fps = static_cast<double>(ovi.fps_num) / ovi.fps_den;
	}
	return in;
}

void poke_windows()
{
	Global &g = G();
	std::vector<obs_source_t *> open;
	{
		std::lock_guard<std::mutex> lk(g.wmx);
		for (const WindowRef &r : g.windows) {
			// A window with something typed is left alone: drawing it again takes the keyboard focus away.
			if (r.w->pending)
				continue;
			if (obs_source_t *s = obs_weak_source_get_source(r.weak))
				open.push_back(s);
		}
	}
	for (obs_source_t *s : open) {
		obs_source_update_properties(s);
		obs_source_release(s);
	}
}

// Everything that a window shows, except what is typed. Never logged: the address and the token are in it.
std::string drawn_key(const StateInput &in, const Settings &s)
{
	const StateText t = build_state_text(in);
	std::string k = t.headline;
	for (const std::string &n : t.notes)
		k += "\n" + n;
	return k + "\n" + (s.enabled ? "1" : "0") + (s.start_with_obs ? "1" : "0") + (s.encoder == EncoderChoice::X264 ? "1" : "0") +
	       std::to_string(s.mbps) + "\n" + s.address + "\n" + s.token;
}

void poker_main()
{
	Global &g = G();
	std::string last;
	std::unique_lock<std::mutex> lk(g.pmx);
	while (!g.pstop) {
		if (!g.want_poke) {
			g.pcv.wait(lk);
			continue;
		}
		g.want_poke = false;
		lk.unlock();
		try {
			// Drawing a window again closes a list that is open in it, so only when it would say something else.
			const StateInput in = state_input();
			const std::string now = drawn_key(in, applied());
			if (now != last)
				poke_windows();
			last = now;
		} catch (...) {
		}
		lk.lock();
	}
}

void add_info(obs_properties_t *props, const std::string &name, const std::string &text, Tone tone = Tone::Normal)
{
	obs_property_t *p = obs_properties_add_text(props, name.c_str(), doctor::clean_text(text, 600).c_str(), OBS_TEXT_INFO);
	obs_property_text_set_info_type(p, tone == Tone::Bad       ? OBS_TEXT_INFO_ERROR
					   : tone == Tone::Warning ? OBS_TEXT_INFO_WARNING
								   : OBS_TEXT_INFO_NORMAL);
	obs_property_text_set_info_word_wrap(p, true);
}

const char *window_name(void *)
{
	return kTitle;
}

Settings typed_in(Window *w)
{
	std::lock_guard<std::mutex> lk(w->mx);
	return w->typed;
}

// The switches show what is used now (a hotkey may have changed it), the fields what was typed in this window.
//
// What is used now is written as OBS's default values, so the settings themselves hold only what the operator typed and has
// not used yet. OBS compares the settings when the window is closed with X, and asks only when there is such a thing.
//
// With Cancel, with X and "Discard" and with "Defaults", OBS puts back the settings from when the window was opened and
// calls window_update. That must not undo what was switched or used since then, also by the hotkey. The mark tells it
// apart from an edit: it is a default value inside an object, and OBS copies objects without their default values.
void write_settings_to(obs_data_t *d, Window *w)
{
	const Settings now = applied();
	w->enabled = now.enabled;
	w->start_with_obs = now.start_with_obs;
	obs_data_unset_user_value(d, "enabled");
	obs_data_unset_user_value(d, "start_with_obs");
	if (!w->pending) {
		{
			std::lock_guard<std::mutex> lk(w->mx);
			w->typed = now;
		}
		for (const char *name : {"address", "token", "mbps", "encoder"})
			obs_data_unset_user_value(d, name);
	}
	obs_data_set_default_bool(d, "enabled", now.enabled);
	obs_data_set_default_bool(d, "start_with_obs", now.start_with_obs);
	obs_data_set_default_string(d, "address", now.address.c_str());
	obs_data_set_default_string(d, "token", now.token.c_str());
	obs_data_set_default_int(d, "mbps", now.mbps);
	obs_data_set_default_int(d, "encoder", now.encoder == EncoderChoice::X264 ? 1 : 0);
	obs_data_t *mark = obs_data_create();
	obs_data_set_default_bool(mark, "drawn", true);
	obs_data_set_obj(d, "window", mark);
	obs_data_release(mark);
}

// False when OBS has put old settings back, see above.
bool is_edit(obs_data_t *settings)
{
	obs_data_t *mark = obs_data_get_obj(settings, "window");
	const bool drawn = mark && obs_data_get_bool(mark, "drawn");
	obs_data_release(mark);
	return drawn;
}

void use_typed(const Settings &typed, bool enabled)
{
	Settings s = typed;
	s.enabled = enabled;
	s.start_with_obs = applied().start_with_obs;
	apply_settings(s);
}

void *window_create(obs_data_t *settings, obs_source_t *source)
{
	Window *w = nullptr;
	try {
		Global &g = G();
		w = new Window;
		w->source = source;
		write_settings_to(settings, w);
		w->weak = obs_source_get_weak_source(source);
		{
			std::lock_guard<std::mutex> lk(g.wmx);
			g.windows.push_back({w->weak, w});
		}
		std::lock_guard<std::mutex> lk(g.pmx);
		if (!g.poker && !g.pstop)
			g.poker = start_worker("ntj-whip-ui", poker_main);
	} catch (...) {
	}
	return w;
}

void window_destroy(void *data)
{
	auto *w = static_cast<Window *>(data);
	if (!w)
		return;
	try {
		Global &g = G();
		{
			std::lock_guard<std::mutex> lk(g.wmx);
			g.windows.erase(std::remove_if(g.windows.begin(), g.windows.end(),
						       [&](const WindowRef &r) { return r.w == w; }),
					g.windows.end());
		}
		// Closing with OK uses what was typed. With Cancel window_update has dropped it. This may run on any thread.
		if (w->pending && !g.closing)
			queue_ui(
				[](void *p) {
					std::unique_ptr<Settings> s(static_cast<Settings *>(p));
					try {
						use_typed(*s, applied().enabled);
					} catch (...) {
					}
				},
				new Settings(typed_in(w)));
	} catch (...) {
	}
	if (w->weak)
		obs_weak_source_release(w->weak);
	delete w;
}

void window_update(void *data, obs_data_t *settings)
{
	try {
		auto *w = static_cast<Window *>(data);
		if (!w)
			return;
		if (!is_edit(settings)) {
			w->pending = false;
			write_settings_to(settings, w);
			return;
		}
		Settings s;
		s.enabled = obs_data_get_bool(settings, "enabled");
		s.start_with_obs = obs_data_get_bool(settings, "start_with_obs");
		s.address = obs_data_get_string(settings, "address");
		s.token = obs_data_get_string(settings, "token");
		s.mbps = static_cast<int>(obs_data_get_int(settings, "mbps"));
		s.encoder = obs_data_get_int(settings, "encoder") == 1 ? EncoderChoice::X264 : EncoderChoice::Card;
		{
			std::lock_guard<std::mutex> lk(w->mx);
			w->typed = s;
		}
		w->pending = !same_connection(sanitize(s), applied());
		// A switch counts only when it was moved in this window: a hotkey may have changed it since the window was drawn.
		if (w->start_with_obs.exchange(s.start_with_obs) != s.start_with_obs) {
			Settings n = applied();
			n.start_with_obs = s.start_with_obs;
			apply_settings(n);
		}
		if (w->enabled.exchange(s.enabled) != s.enabled) {
			w->pending = false;
			use_typed(s, s.enabled); // whoever types an address and then switches on means that address
		}
	} catch (...) {
	}
}

bool use_clicked(obs_properties_t *, obs_property_t *, void *priv)
{
	try {
		if (auto *w = static_cast<Window *>(priv)) {
			w->pending = false;
			use_typed(typed_in(w), applied().enabled);
			if (obs_data_t *d = obs_source_get_settings(w->source)) {
				write_settings_to(d, w);
				obs_data_release(d);
			}
		}
	} catch (...) {
	}
	return true;
}

obs_properties_t *window_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	try {
		auto *w = static_cast<Window *>(data);
		if (!w)
			return props;
		if (obs_data_t *d = obs_source_get_settings(w->source)) {
			write_settings_to(d, w);
			obs_data_release(d);
		}
		const StateText t = build_state_text(state_input());
		add_info(props, "state", t.headline, t.tone);
		for (size_t i = 0; i < t.notes.size(); i++)
			add_info(props, "note_" + std::to_string(i), t.notes[i]);

		obs_properties_add_bool(props, "enabled", "Send OBS's picture by WHIP");
		obs_properties_add_bool(props, "start_with_obs", "Start sending when OBS starts");
		obs_properties_add_text(props, "address", "Server address", OBS_TEXT_DEFAULT);
		obs_properties_add_text(props, "token", "Token", OBS_TEXT_PASSWORD);
		obs_property_t *p = obs_properties_add_int_slider(props, "mbps", "Bit rate", kMinMbps, kMaxMbps, 1);
		obs_property_int_set_suffix(p, " Mbps");
		p = obs_properties_add_list(props, "encoder", "Encoder", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, "On the graphics card (recommended)", 0);
		obs_property_list_add_int(p, "x264, on the processor", 1);
		obs_properties_add_button2(props, "use", "Use these settings", use_clicked, w);
		add_info(props, "use_help",
			 "Address, token, bit rate and encoder are used when you press \"Use these settings\", switch sending on, or "
			 "close this window with OK. While it is sending, that interrupts the picture for a moment. Cancel drops only what "
			 "is not used yet.");
		add_info(props, "about",
			 "The picture goes out without sound, next to OBS's stream and recording. While it is sending, OBS keeps its "
			 "video settings locked, as during a stream.");
	} catch (...) {
	}
	return props;
}

void menu_cb(void *)
{
	try {
		if (G().closing)
			return;
		obs_data_t *settings = obs_data_create();
		obs_source_t *src = obs_source_create_private(kWindowId, kTitle, settings);
		obs_data_release(settings);
		if (!src)
			return;
		obs_frontend_open_source_properties(src);
		obs_source_release(src);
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
			obs_data_set_array(save_data, kHotkeyData, a);
			obs_data_array_release(a);
		} else if (obs_data_array_t *a = obs_data_get_array(save_data, kHotkeyData)) {
			// A collection from before this has no entry: its key stays.
			obs_hotkey_load(g.hotkey, a);
			obs_data_array_release(a);
		}
	} catch (...) {
	}
}

// OBS resets its video right after PROFILE_CHANGING. The scene collection needs no pause: a reset that OBS tries there is
// refused while a picture goes out, as during a stream, and OBS goes on.
void pause(bool on)
{
	Global &g = G();
	std::unique_lock<std::mutex> lk(g.ctl);
	g.paused = on;
	if (on) {
		g.stop_now = true;
		if (g.worker_runs)
			show([](Shown &s) { s.phase = s.phase == Phase::Stopped ? s.phase : Phase::Paused; });
	}
	g.cv.notify_all();
	if (on)
		g.cv.wait_for(lk, std::chrono::milliseconds(kVideoFreeMs), [&] { return !g.video_held; });
}

// OBS does not say PROFILE_CHANGING when a profile is made, copied or renamed. It then tried to reset its video while our
// encoder held it, and would go on with the size of the old profile. So let go now, and ask OBS to do it again.
void profile_changed()
{
	Global &g = G();
	bool missed;
	{
		std::lock_guard<std::mutex> lk(g.ctl);
		missed = !g.paused && g.cfg.enabled && !g.closing;
	}
	if (missed) {
		pause(true);
		obs_frontend_reset_video();
	}
	pause(false);
}

void event_cb(enum obs_frontend_event event, void *)
{
	try {
		switch (event) {
		case OBS_FRONTEND_EVENT_PROFILE_CHANGING: pause(true); break;
		case OBS_FRONTEND_EVENT_PROFILE_CHANGED: profile_changed(); break;
		case OBS_FRONTEND_EVENT_FINISHED_LOADING: {
			Settings s = applied();
			if (s.start_with_obs && !s.enabled) {
				s.enabled = true;
				apply_settings(s);
			}
			break;
		}
		case OBS_FRONTEND_EVENT_EXIT: shut_down_output(); break;
		default: break;
		}
	} catch (...) {
	}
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
		{
			std::lock_guard<std::mutex> lk(g.ctl);
			g.cfg = load_settings();
			publish_locked(g);
		}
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
		g.hotkey = obs_hotkey_register_frontend("ntj_whip_output.toggle", "Send program by WHIP on/off", hotkey_cb, nullptr);
		obs_frontend_add_save_callback(save_cb, nullptr);
		g.save_cb_added = true;
		obs_frontend_add_event_callback(event_cb, nullptr);
		g.event_cb_added = true;
		obs_frontend_add_tools_menu_item(kTitle, menu_cb, nullptr);
	} catch (...) {
	}
}

void shut_down_output()
{
	Global &g = G();
	try {
		Worker *worker, *poker;
		{
			std::lock_guard<std::mutex> lk(g.ctl);
			if (g.closing.exchange(true))
				return;
			g.cfg.enabled = false;
			g.stop_now = true;
			publish_locked(g);
			worker = g.worker;
			g.worker = nullptr;
		}
		g.cv.notify_all();
		{
			std::lock_guard<std::mutex> lk(g.pmx);
			g.pstop = true;
			poker = g.poker;
			g.poker = nullptr;
		}
		g.pcv.notify_all();
		if (!join_worker(worker, kExitMs))
			blog(LOG_WARNING, "%s OBS's WHIP output did not end in time", kLog);
		join_worker(poker, 2000);
		if (g.hotkey != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(g.hotkey);
		g.hotkey = OBS_INVALID_HOTKEY_ID;
		if (g.save_cb_added)
			obs_frontend_remove_save_callback(save_cb, nullptr);
		if (g.event_cb_added)
			obs_frontend_remove_event_callback(event_cb, nullptr);
		g.save_cb_added = g.event_cb_added = false;
	} catch (...) {
	}
}

bool output_still_running()
{
	return g_threads_alive.load() > 0;
}

mcam::DoctorWhip doctor_whip()
{
	mcam::DoctorWhip d;
	try {
		Global &g = G();
		const StateInput in = state_input();
		d.on = in.enabled && in.address_ok && in.obs_has_whip;
		d.sending = in.phase == Phase::Accepted || in.phase == Phase::Sending;
		d.width = in.width;
		d.height = in.height;
		d.fps = in.fps;
		std::lock_guard<std::mutex> lk(g.pub);
		d.mbps = g.shown_cfg.mbps;
		d.on_card = g.shown_cfg.encoder == EncoderChoice::Card;
		d.encoder = g.shown.encoder_kind;
	} catch (...) {
	}
	return d;
}

} // namespace ntj::whip
