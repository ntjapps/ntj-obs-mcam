// A stand-in for NDI's own library, written from the MIT headers only. See fake_ndi.hpp for what it does and how
// a test uses it. Build it as a shared library with the file name of the real runtime.
//   -DFAKE_NDI_V5_ONLY  leaves out NDIlib_v6_load, like a runtime of version 5 (for the "too old" case)
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // before the NDI headers, which define INFINITE when it is missing
#define PROCESSINGNDILIB_EXPORTS
#endif

#define FAKE_NDI_BUILDING
#include "fake_ndi.hpp"

#include <Processing.NDI.Lib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::mutex g_mu;
std::condition_variable g_cv;

// ---- settings and counters ----------------------------------------------------------------------------------

struct Settings {
	bool version_set = false, version_raw = false;
	std::string version;
	int cpu = -1; // -1 = from the environment
	int destroy_delay_ms = 0, send_delay_us = 0, connect_delay_ms = 0;
	int queue_limit = 0;
	int data_keep = 2;
	bool stall_all = false;
	int connections_all = -1;
	int watchers_all = -1;
	int send_create_failures = 0; // the next this many send_create calls return NULL
};

Settings g_set;
int g_init_calls = 0, g_destroy_calls = 0, g_v6_loads = 0, g_v5_loads = 0;
bool g_initialized = false;
int g_errors = 0;
int g_duplicate_creates = 0; // send_create with a name that a sender (also one in send_destroy) still has
std::string g_last_error;

void fail(const char *fmt, ...) // g_mu must be held
{
	char text[300];
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	g_errors++;
	g_last_error = text;
	std::fprintf(stderr, "fake_ndi: %s\n", text);
}

int64_t now100ns()
{
	static const Clock::time_point start = Clock::now();
	// Starts at 1 s so that a value of 0 can never be a real time.
	return 10000000 + std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() / 100;
}

void copy_text(char *dst, size_t size, const std::string &src)
{
	if (size == 0)
		return;
	size_t n = std::min(size - 1, src.size());
	std::memcpy(dst, src.data(), n);
	dst[n] = 0;
}

template<size_t N> void copy_text(char (&dst)[N], const std::string &src)
{
	copy_text(dst, N, src);
}

int copy_out(char *buffer, size_t size, const std::string &text)
{
	if (buffer && size)
		copy_text(buffer, size, text);
	return (int)text.size();
}

// Windows keeps its own copy of the environment for the C library; the test changes the real one.
bool env_get(const char *name, std::string &out)
{
#ifdef _WIN32
	char buf[256];
	DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
	if (n == 0 || n >= sizeof(buf))
		return false;
	out.assign(buf, n);
	return true;
#else
	const char *v = std::getenv(name);
	if (!v)
		return false;
	out = v;
	return true;
#endif
}

std::string current_version()
{
	if (g_set.version_set) {
		if (g_set.version_raw)
			return g_set.version;
		return "NDI SDK FAKE 10:00:00 Jan  1 2026 " + g_set.version;
	}
	std::string env;
	env_get("FAKE_NDI_VERSION", env);
	return std::string("NDI SDK FAKE 10:00:00 Jan  1 2026 ") + (!env.empty() ? env : "6.4.0.2");
}

bool cpu_supported()
{
	if (g_set.cpu >= 0)
		return g_set.cpu != 0;
	std::string env;
	return !(env_get("FAKE_NDI_CPU", env) && env == "0");
}

// ---- frame formats ------------------------------------------------------------------------------------------

bool known_fourcc(uint32_t f)
{
	switch (f) {
	case NDIlib_FourCC_video_type_UYVY:
	case NDIlib_FourCC_video_type_UYVA:
	case NDIlib_FourCC_video_type_P216:
	case NDIlib_FourCC_video_type_PA16:
	case NDIlib_FourCC_video_type_YV12:
	case NDIlib_FourCC_video_type_I420:
	case NDIlib_FourCC_video_type_NV12:
	case NDIlib_FourCC_video_type_BGRA:
	case NDIlib_FourCC_video_type_BGRX:
	case NDIlib_FourCC_video_type_RGBA:
	case NDIlib_FourCC_video_type_RGBX:
		return true;
	}
	return false;
}

int min_stride(uint32_t f, int xres)
{
	switch (f) {
	case NDIlib_FourCC_video_type_BGRA:
	case NDIlib_FourCC_video_type_BGRX:
	case NDIlib_FourCC_video_type_RGBA:
	case NDIlib_FourCC_video_type_RGBX:
		return 4 * xres;
	case NDIlib_FourCC_video_type_YV12:
	case NDIlib_FourCC_video_type_I420:
	case NDIlib_FourCC_video_type_NV12:
		return xres;
	default: // UYVY, UYVA, P216, PA16
		return 2 * xres;
	}
}

int64_t frame_bytes(uint32_t f, int xres, int yres, int stride)
{
	int64_t s = stride, y = yres;
	switch (f) {
	case NDIlib_FourCC_video_type_UYVA:
		return s * y + (int64_t)xres * y;
	case NDIlib_FourCC_video_type_P216:
		return s * y * 2;
	case NDIlib_FourCC_video_type_PA16:
		return s * y * 3;
	case NDIlib_FourCC_video_type_YV12:
	case NDIlib_FourCC_video_type_I420:
		return s * y + 2 * ((s / 2) * ((y + 1) / 2));
	case NDIlib_FourCC_video_type_NV12:
		return s * y + s * ((y + 1) / 2);
	default:
		return s * y;
	}
}

uint64_t checksum(const void *data, size_t size)
{
	const uint8_t *p = (const uint8_t *)data;
	uint64_t h = 1469598103934665603ull;
	size_t i = 0;
	for (; i + 8 <= size; i += 8) {
		uint64_t w;
		std::memcpy(&w, p + i, 8);
		h = (h ^ w) * 1099511628211ull;
		h ^= h >> 29;
	}
	for (; i < size; i++)
		h = (h ^ p[i]) * 1099511628211ull;
	return h;
}

// ---- sources ------------------------------------------------------------------------------------------------

struct Source {
	std::string name, url;
};
std::vector<Source> g_sources; // added by the test

// ---- receivers ----------------------------------------------------------------------------------------------

struct Frame {
	enum Kind { Video, Audio, Meta, Event } kind = Video;
	int event = 0;
	int xres = 0, yres = 0, stride = 0, rn = 30000, rd = 1001, fmt = 1;
	uint32_t fourcc = 0;
	float aspect = 0;
	int64_t timecode = 0, timestamp = 0;
	std::vector<uint8_t> data; // video bytes, audio floats, or text with its 0
	std::vector<char> text;    // metadata of a video frame, or a metadata frame
	int sr = 0, ch = 0, ns = 0;
};

struct Recv {
	int id = 0;
	bool alive = true;
	std::string source_name, source_url, recv_name;
	int color_format = 0, bandwidth = 0;
	bool fields = false;
	int connect_calls = 0;
	Clock::time_point connect_time;
	int connections_override = -1;
	bool stalled = false;
	int tally_calls = 0;
	bool tally_program = false, tally_preview = false;
	std::vector<std::string> sent_metadata;
	int conn_added = 0, conn_cleared = 0;
	std::deque<Frame> queue;
	std::map<const void *, Frame> out_video, out_audio, out_meta;
	int64_t video_delivered = 0, audio_delivered = 0, meta_delivered = 0;
	int64_t video_dropped = 0, audio_dropped = 0;
	int64_t video_total = 0, audio_total = 0, meta_total = 0;
	int64_t capture_calls = 0, capture_timeouts = 0;
	std::string source_name_out; // for recv_get_source_name
};

std::vector<std::unique_ptr<Recv>> g_recvs; // never freed before reset: handles stay valid memory

Recv *recv_of(NDIlib_recv_instance_t h) // g_mu held; nullptr and an error when it is not a receiver of this fake
{
	for (auto &r : g_recvs)
		if ((void *)r.get() == (void *)h)
			return r.get();
	fail("a receiver handle that this library never gave out");
	return nullptr;
}

Recv *recv_by_id(int id)
{
	for (auto &r : g_recvs)
		if (r->id == id)
			return r.get();
	return nullptr;
}

// ---- senders ------------------------------------------------------------------------------------------------

struct SentVideo {
	FakeNdiSentVideo info;
	std::vector<uint8_t> copy;
};
struct SentAudio {
	FakeNdiSentAudio info;
	std::vector<uint8_t> copy;
};

struct Send {
	int id = 0;
	bool alive = true;
	bool destroying = false; // send_destroy is running: NDI still knows the name
	std::string name, full_name, groups, failover;
	bool clock_video = false, clock_audio = false;
	int watchers_override = -1;
	bool tally_program = false, tally_preview = false, tally_changed = false;
	std::deque<SentVideo> videos;
	std::deque<SentAudio> audios;
	int64_t video_total = 0, video_async = 0, audio_total = 0, meta_total = 0;
	std::vector<std::string> sent_metadata;
	std::deque<std::vector<char>> meta_in;
	std::map<const void *, std::vector<char>> meta_out;
	int conn_added = 0, conn_cleared = 0;
	int touched = 0, bad = 0;
	// the async frame that the application may not touch yet
	const uint8_t *pending_ptr = nullptr;
	size_t pending_size = 0;
	uint64_t pending_sum = 0;
	int64_t pending_index = -1;
};

std::vector<std::unique_ptr<Send>> g_sends;

Send *send_of(NDIlib_send_instance_t h)
{
	for (auto &s : g_sends)
		if ((void *)s.get() == (void *)h)
			return s.get();
	fail("a sender handle that this library never gave out");
	return nullptr;
}

Send *send_by_id(int id)
{
	for (auto &s : g_sends)
		if (s->id == id)
			return s.get();
	return nullptr;
}

constexpr size_t kKeepFrames = 256;

SentVideo *sent_video_at(Send &s, int64_t index)
{
	if (index < 0)
		index = s.video_total + index;
	if (index < 0 || index >= s.video_total)
		return nullptr;
	int64_t first = s.video_total - (int64_t)s.videos.size();
	if (index < first)
		return nullptr;
	return &s.videos[(size_t)(index - first)];
}

SentAudio *sent_audio_at(Send &s, int64_t index)
{
	if (index < 0)
		index = s.audio_total + index;
	if (index < 0 || index >= s.audio_total)
		return nullptr;
	int64_t first = s.audio_total - (int64_t)s.audios.size();
	if (index < first)
		return nullptr;
	return &s.audios[(size_t)(index - first)];
}

// The application must not touch an async buffer before its next send call.
void check_pending(Send &s)
{
	if (!s.pending_ptr)
		return;
	if (checksum(s.pending_ptr, s.pending_size) != s.pending_sum) {
		SentVideo *v = sent_video_at(s, s.pending_index);
		if (v && !v->info.touched_too_early) {
			v->info.touched_too_early = 1;
			s.touched++;
			fail("sender %d: the buffer of async frame %lld was changed before the next send call", s.id,
			     (long long)s.pending_index);
		}
	}
}

void drop_pending(Send &s)
{
	check_pending(s);
	s.pending_ptr = nullptr;
}

void trim_copies(Send &s)
{
	int keep = std::max(0, g_set.data_keep);
	for (size_t i = 0; i + (size_t)keep < s.videos.size(); i++) {
		if (s.videos[i].info.has_data) {
			s.videos[i].copy.clear();
			s.videos[i].copy.shrink_to_fit();
			s.videos[i].info.has_data = 0;
		}
	}
	for (size_t i = 0; i + (size_t)keep < s.audios.size(); i++) {
		if (s.audios[i].info.has_data) {
			s.audios[i].copy.clear();
			s.audios[i].info.has_data = 0;
		}
	}
}

// ---- finders ------------------------------------------------------------------------------------------------

struct Find {
	int id = 0;
	bool alive = true;
	bool show_local = true;
	std::string groups, extra_ips;
	std::vector<std::string> seen; // the list that the application knows
	std::vector<std::string> names, urls;
	std::vector<NDIlib_source_t> list;
	int64_t get_calls = 0, wait_calls = 0;
};
std::vector<std::unique_ptr<Find>> g_finds;

Find *find_of(NDIlib_find_instance_t h)
{
	for (auto &f : g_finds)
		if ((void *)f.get() == (void *)h)
			return f.get();
	fail("a finder handle that this library never gave out");
	return nullptr;
}

std::string sender_url(const Send &s)
{
	return "127.0.0.1:" + std::to_string(5960 + s.id);
}

std::vector<Source> visible_sources(bool show_local) // g_mu held
{
	std::vector<Source> out = g_sources;
	if (show_local)
		for (auto &s : g_sends)
			if (s->alive)
				out.push_back({s->full_name, sender_url(*s)});
	return out;
}

bool source_exists(const Recv &r)
{
	if (r.source_name.empty() && r.source_url.empty())
		return false;
	for (auto &s : visible_sources(true)) {
		if (!r.source_name.empty() ? s.name == r.source_name : s.url == r.source_url)
			return true;
	}
	return false;
}

int recv_connections(const Recv &r)
{
	int o = r.connections_override >= 0 ? r.connections_override : g_set.connections_all;
	if (o >= 0)
		return o;
	if (!r.alive || !source_exists(r))
		return 0;
	auto since = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - r.connect_time).count();
	return since >= g_set.connect_delay_ms ? 1 : 0;
}

int send_connections(const Send &s)
{
	int o = s.watchers_override >= 0 ? s.watchers_override : g_set.watchers_all;
	if (o >= 0)
		return o;
	int n = 0;
	for (auto &r : g_recvs)
		if (r->alive && r->source_name == s.full_name)
			n++;
	return n;
}

bool recv_is_stalled(const Recv &r)
{
	return r.stalled || g_set.stall_all;
}

void use_check(const char *what) // g_mu held
{
	if (!g_initialized)
		fail("%s was called before NDIlib initialize()", what);
}

void sleep_ms_unlocked(int ms)
{
	if (ms > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// ---- what the library does ----------------------------------------------------------------------------------

bool lib_initialize()
{
	std::lock_guard<std::mutex> l(g_mu);
	if (!cpu_supported())
		return false;
	g_init_calls++;
	g_initialized = true;
	return true;
}

void lib_destroy()
{
	std::lock_guard<std::mutex> l(g_mu);
	g_destroy_calls++;
	g_initialized = false;
}

const char *lib_version()
{
	// Plain arrays, used in turn: thread_local could keep this library from being unloaded, and tests need that.
	static char texts[64][256];
	static std::atomic<unsigned> turn{0};
	char (&text)[256] = texts[turn++ % 64];
	std::lock_guard<std::mutex> l(g_mu);
	copy_text(text, current_version());
	return text;
}

bool lib_is_supported_cpu()
{
	std::lock_guard<std::mutex> l(g_mu);
	return cpu_supported();
}

// finder

NDIlib_find_instance_t lib_find_create_v2(const NDIlib_find_create_t *p)
{
	std::lock_guard<std::mutex> l(g_mu);
	use_check("find_create_v2");
	auto f = std::make_unique<Find>();
	f->id = (int)g_finds.size() + 1;
	f->show_local = p ? p->show_local_sources : true;
	f->groups = p && p->p_groups ? p->p_groups : "";
	f->extra_ips = p && p->p_extra_ips ? p->p_extra_ips : "";
	NDIlib_find_instance_t h = (NDIlib_find_instance_t)f.get();
	g_finds.push_back(std::move(f));
	return h;
}

void lib_find_destroy(NDIlib_find_instance_t h)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Find *f = find_of(h);
		if (!f)
			return;
		if (!f->alive)
			fail("finder %d destroyed twice", f->id);
		f->alive = false;
	}
	sleep_ms_unlocked(g_set.destroy_delay_ms);
}

std::vector<std::string> names_of(const std::vector<Source> &v)
{
	std::vector<std::string> out;
	for (auto &s : v)
		out.push_back(s.name + "|" + s.url);
	return out;
}

bool lib_find_wait_for_sources(NDIlib_find_instance_t h, uint32_t timeout_ms)
{
	std::unique_lock<std::mutex> l(g_mu);
	Find *f = find_of(h);
	if (!f)
		return false;
	f->wait_calls++;
	auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
	for (;;) {
		if (!f->alive)
			return false;
		auto now = names_of(visible_sources(f->show_local));
		if (now != f->seen) {
			f->seen = now;
			return true;
		}
		if (g_cv.wait_until(l, deadline) == std::cv_status::timeout) {
			now = names_of(visible_sources(f->show_local));
			if (now != f->seen) {
				f->seen = now;
				return true;
			}
			return false;
		}
	}
}

const NDIlib_source_t *lib_find_get_current_sources(NDIlib_find_instance_t h, uint32_t *n)
{
	std::lock_guard<std::mutex> l(g_mu);
	Find *f = find_of(h);
	if (!f) {
		if (n)
			*n = 0;
		return nullptr;
	}
	f->get_calls++;
	auto v = visible_sources(f->show_local);
	f->names.clear();
	f->urls.clear();
	for (auto &s : v) {
		f->names.push_back(s.name);
		f->urls.push_back(s.url);
	}
	f->list.clear();
	for (size_t i = 0; i < v.size(); i++) {
		NDIlib_source_t src;
		src.p_ndi_name = f->names[i].c_str();
		src.p_url_address = f->urls[i].c_str();
		f->list.push_back(src);
	}
	if (n)
		*n = (uint32_t)f->list.size();
	return f->list.empty() ? nullptr : f->list.data();
}

// receiver

void connect_to(Recv &r, const NDIlib_source_t *src)
{
	r.source_name = src && src->p_ndi_name ? src->p_ndi_name : "";
	r.source_url = src && src->p_url_address ? src->p_url_address : "";
	r.connect_time = Clock::now();
	if (src)
		r.connect_calls++;
}

NDIlib_recv_instance_t lib_recv_create_v3(const NDIlib_recv_create_v3_t *p)
{
	std::lock_guard<std::mutex> l(g_mu);
	use_check("recv_create_v3");
	auto r = std::make_unique<Recv>();
	r->id = (int)g_recvs.size() + 1;
	if (p) {
		r->color_format = (int)p->color_format;
		r->bandwidth = (int)p->bandwidth;
		r->fields = p->allow_video_fields;
		r->recv_name = p->p_ndi_recv_name ? p->p_ndi_recv_name : "";
		if ((p->source_to_connect_to.p_ndi_name && *p->source_to_connect_to.p_ndi_name) ||
		    (p->source_to_connect_to.p_url_address && *p->source_to_connect_to.p_url_address))
			connect_to(*r, &p->source_to_connect_to);
	}
	r->connect_time = Clock::now();
	NDIlib_recv_instance_t h = (NDIlib_recv_instance_t)r.get();
	g_recvs.push_back(std::move(r));
	return h;
}

void lib_recv_destroy(NDIlib_recv_instance_t h)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Recv *r = recv_of(h);
		if (!r)
			return;
		if (!r->alive) {
			fail("receiver %d destroyed twice", r->id);
			return;
		}
		if (!r->out_video.empty() || !r->out_audio.empty() || !r->out_meta.empty())
			fail("receiver %d destroyed with frames that were not freed", r->id);
		r->alive = false;
		r->queue.clear();
		r->out_video.clear();
		r->out_audio.clear();
		r->out_meta.clear();
	}
	g_cv.notify_all();
	sleep_ms_unlocked(g_set.destroy_delay_ms);
}

void lib_recv_connect(NDIlib_recv_instance_t h, const NDIlib_source_t *src)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Recv *r = recv_of(h);
		if (!r)
			return;
		if (!r->alive) {
			fail("recv_connect on destroyed receiver %d", r->id);
			return;
		}
		connect_to(*r, src);
	}
	g_cv.notify_all();
}

// Waits for the next thing that capture may hand out. Returns the frame, or nothing at a timeout.
NDIlib_frame_type_e capture(NDIlib_recv_instance_t h, NDIlib_video_frame_v2_t *video, NDIlib_audio_frame_v2_t *audio2,
			    NDIlib_audio_frame_v3_t *audio3, NDIlib_metadata_frame_t *meta, uint32_t timeout_ms)
{
	std::unique_lock<std::mutex> l(g_mu);
	use_check("recv_capture");
	Recv *r = recv_of(h);
	if (!r)
		return NDIlib_frame_type_none;
	if (!r->alive) {
		fail("recv_capture on destroyed receiver %d", r->id);
		return NDIlib_frame_type_none;
	}
	r->capture_calls++;
	auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
	for (;;) {
		if (!r->alive)
			return NDIlib_frame_type_none;
		while (!recv_is_stalled(*r) && !r->queue.empty()) {
			Frame f = std::move(r->queue.front());
			r->queue.pop_front();
			switch (f.kind) {
			case Frame::Event:
				return (NDIlib_frame_type_e)f.event;
			case Frame::Video: {
				if (!video)
					continue; // asked for no video: gone
				const void *key = f.data.data();
				auto &o = r->out_video.emplace(key, std::move(f)).first->second;
				*video = NDIlib_video_frame_v2_t();
				video->xres = o.xres;
				video->yres = o.yres;
				video->FourCC = (NDIlib_FourCC_video_type_e)o.fourcc;
				video->frame_rate_N = o.rn;
				video->frame_rate_D = o.rd;
				video->picture_aspect_ratio = o.aspect;
				video->frame_format_type = (NDIlib_frame_format_type_e)o.fmt;
				video->timecode = o.timecode;
				video->p_data = o.data.data();
				video->line_stride_in_bytes = o.stride;
				video->p_metadata = o.text.empty() ? nullptr : o.text.data();
				video->timestamp = o.timestamp;
				r->video_delivered++;
				return NDIlib_frame_type_video;
			}
			case Frame::Audio: {
				if (!audio2 && !audio3)
					continue;
				const void *key = f.data.data();
				auto &o = r->out_audio.emplace(key, std::move(f)).first->second;
				if (audio3) {
					*audio3 = NDIlib_audio_frame_v3_t();
					audio3->sample_rate = o.sr;
					audio3->no_channels = o.ch;
					audio3->no_samples = o.ns;
					audio3->timecode = o.timecode;
					audio3->FourCC = NDIlib_FourCC_audio_type_FLTP;
					audio3->p_data = o.data.data();
					audio3->channel_stride_in_bytes = o.ns * (int)sizeof(float);
					audio3->timestamp = o.timestamp;
				} else {
					*audio2 = NDIlib_audio_frame_v2_t();
					audio2->sample_rate = o.sr;
					audio2->no_channels = o.ch;
					audio2->no_samples = o.ns;
					audio2->timecode = o.timecode;
					audio2->p_data = (float *)o.data.data();
					audio2->channel_stride_in_bytes = o.ns * (int)sizeof(float);
					audio2->timestamp = o.timestamp;
				}
				r->audio_delivered++;
				return NDIlib_frame_type_audio;
			}
			case Frame::Meta: {
				if (!meta)
					continue;
				const void *key = f.text.data();
				auto &o = r->out_meta.emplace(key, std::move(f)).first->second;
				*meta = NDIlib_metadata_frame_t();
				meta->length = (int)o.text.size();
				meta->p_data = o.text.data();
				meta->timecode = o.timecode;
				r->meta_delivered++;
				return NDIlib_frame_type_metadata;
			}
			}
		}
		if (g_cv.wait_until(l, deadline) == std::cv_status::timeout) {
			if (!recv_is_stalled(*r) && !r->queue.empty())
				continue; // something arrived at the last moment
			r->capture_timeouts++;
			return NDIlib_frame_type_none;
		}
	}
}

NDIlib_frame_type_e lib_recv_capture_v2(NDIlib_recv_instance_t h, NDIlib_video_frame_v2_t *v, NDIlib_audio_frame_v2_t *a,
					NDIlib_metadata_frame_t *m, uint32_t t)
{
	return capture(h, v, a, nullptr, m, t);
}

NDIlib_frame_type_e lib_recv_capture_v3(NDIlib_recv_instance_t h, NDIlib_video_frame_v2_t *v, NDIlib_audio_frame_v3_t *a,
					NDIlib_metadata_frame_t *m, uint32_t t)
{
	return capture(h, v, nullptr, a, m, t);
}

void lib_recv_free_video_v2(NDIlib_recv_instance_t h, const NDIlib_video_frame_v2_t *v)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !v)
		return;
	if (!r->out_video.erase(v->p_data))
		fail("receiver %d: free of a video frame that was not handed out or is freed twice", r->id);
}

void free_audio(NDIlib_recv_instance_t h, const void *data)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r)
		return;
	if (!r->out_audio.erase(data))
		fail("receiver %d: free of an audio frame that was not handed out or is freed twice", r->id);
}

void lib_recv_free_audio_v2(NDIlib_recv_instance_t h, const NDIlib_audio_frame_v2_t *a)
{
	if (a)
		free_audio(h, a->p_data);
}

void lib_recv_free_audio_v3(NDIlib_recv_instance_t h, const NDIlib_audio_frame_v3_t *a)
{
	if (a)
		free_audio(h, a->p_data);
}

void lib_recv_free_metadata(NDIlib_recv_instance_t h, const NDIlib_metadata_frame_t *m)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !m)
		return;
	if (!r->out_meta.erase(m->p_data))
		fail("receiver %d: free of a metadata frame that was not handed out or is freed twice", r->id);
}

void lib_recv_free_string(NDIlib_recv_instance_t, const char *s)
{
	std::free((void *)s);
}

bool lib_recv_send_metadata(NDIlib_recv_instance_t h, const NDIlib_metadata_frame_t *m)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !m || !m->p_data)
		return false;
	r->sent_metadata.emplace_back(m->p_data);
	return true;
}

bool lib_recv_set_tally(NDIlib_recv_instance_t h, const NDIlib_tally_t *t)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !t)
		return false;
	r->tally_calls++;
	r->tally_program = t->on_program;
	r->tally_preview = t->on_preview;
	return true;
}

void lib_recv_get_performance(NDIlib_recv_instance_t h, NDIlib_recv_performance_t *total, NDIlib_recv_performance_t *dropped)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r)
		return;
	if (total) {
		total->video_frames = r->video_total;
		total->audio_frames = r->audio_total;
		total->metadata_frames = r->meta_total;
	}
	if (dropped) {
		dropped->video_frames = r->video_dropped;
		dropped->audio_frames = r->audio_dropped;
		dropped->metadata_frames = 0;
	}
}

void lib_recv_get_queue(NDIlib_recv_instance_t h, NDIlib_recv_queue_t *q)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !q)
		return;
	q->video_frames = q->audio_frames = q->metadata_frames = 0;
	for (auto &f : r->queue) {
		if (f.kind == Frame::Video)
			q->video_frames++;
		else if (f.kind == Frame::Audio)
			q->audio_frames++;
		else if (f.kind == Frame::Meta)
			q->metadata_frames++;
	}
}

void lib_recv_add_connection_metadata(NDIlib_recv_instance_t h, const NDIlib_metadata_frame_t *)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Recv *r = recv_of(h))
		r->conn_added++;
}

void lib_recv_clear_connection_metadata(NDIlib_recv_instance_t h)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Recv *r = recv_of(h))
		r->conn_cleared++;
}

int lib_recv_get_no_connections(NDIlib_recv_instance_t h)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	return r ? recv_connections(*r) : 0;
}

bool lib_recv_get_source_name(NDIlib_recv_instance_t h, const char **name, uint32_t)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_of(h);
	if (!r || !name || r->source_name.empty())
		return false;
	*name = strdup(r->source_name.c_str()); // freed with recv_free_string
	return true;
}

const char *lib_recv_get_web_control(NDIlib_recv_instance_t)
{
	return nullptr;
}

bool lib_ptz_false(NDIlib_recv_instance_t)
{
	return false;
}

// sender

NDIlib_send_instance_t lib_send_create(const NDIlib_send_create_t *p)
{
	std::lock_guard<std::mutex> l(g_mu);
	use_check("send_create");
	if (g_set.send_create_failures > 0) {
		g_set.send_create_failures--;
		return nullptr;
	}
	auto s = std::make_unique<Send>();
	s->id = (int)g_sends.size() + 1;
	s->name = p && p->p_ndi_name ? p->p_ndi_name : "";
	for (auto &o : g_sends)
		if (o->name == s->name && (o->alive || o->destroying))
			g_duplicate_creates++;
	s->full_name = std::string(FAKE_NDI_HOST) + " (" + s->name + ")";
	s->groups = p && p->p_groups ? p->p_groups : "";
	s->clock_video = p ? p->clock_video : false;
	s->clock_audio = p ? p->clock_audio : false;
	NDIlib_send_instance_t h = (NDIlib_send_instance_t)s.get();
	g_sends.push_back(std::move(s));
	g_cv.notify_all(); // finders see the new source
	return h;
}

void lib_send_destroy(NDIlib_send_instance_t h)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Send *s = send_of(h);
		if (!s)
			return;
		if (!s->alive) {
			fail("sender %d destroyed twice", s->id);
			return;
		}
		drop_pending(*s);
		s->alive = false;
		s->destroying = true;
		if (!s->meta_out.empty())
			fail("sender %d destroyed with metadata that was not freed", s->id);
		s->meta_out.clear();
	}
	g_cv.notify_all();
	sleep_ms_unlocked(g_set.destroy_delay_ms);
	std::lock_guard<std::mutex> l(g_mu);
	if (Send *s = send_of(h))
		s->destroying = false;
}

// Returns false when the call is unusable. g_mu held.
bool take_video(Send &s, const NDIlib_video_frame_v2_t *v, bool async)
{
	drop_pending(s); // the next send call ends the time in which the old buffer may not be touched
	if (!v || !v->p_data) {
		if (!(async && v)) { // async with null data is the way to flush; a null frame is no call at all
			s.bad++;
			fail("sender %d: video frame with no buffer", s.id);
		}
		return false;
	}
	bool known = known_fourcc((uint32_t)v->FourCC);
	bool dims = v->xres > 0 && v->yres > 0;
	if (!known || !dims) {
		s.bad++;
		fail("sender %d: video frame with unknown format or no size (%dx%d)", s.id, v->xres, v->yres);
		return false;
	}
	SentVideo sv;
	FakeNdiSentVideo &i = sv.info;
	i.index = s.video_total;
	i.xres = v->xres;
	i.yres = v->yres;
	i.fourcc = (uint32_t)v->FourCC;
	i.frame_rate_n = v->frame_rate_N;
	i.frame_rate_d = v->frame_rate_D;
	i.aspect = v->picture_aspect_ratio;
	i.format_type = (int)v->frame_format_type;
	i.timecode = v->timecode;
	i.timestamp = v->timestamp;
	i.line_stride = v->line_stride_in_bytes;
	i.async = async;
	i.called_at = now100ns();
	if (v->p_metadata)
		copy_text(i.metadata, std::string(v->p_metadata));
	i.stride_ok = v->line_stride_in_bytes >= min_stride(i.fourcc, i.xres);
	if (!i.stride_ok) {
		s.bad++;
		fail("sender %d: line stride %d is smaller than a line of %d pixels needs", s.id, v->line_stride_in_bytes,
		     v->xres);
		return false;
	}
	i.data_size = frame_bytes(i.fourcc, i.xres, i.yres, i.line_stride);
	i.checksum = checksum(v->p_data, (size_t)i.data_size);
	if (g_set.data_keep > 0) {
		sv.copy.assign(v->p_data, v->p_data + i.data_size);
		i.has_data = 1;
	}
	s.videos.push_back(std::move(sv));
	if (s.videos.size() > kKeepFrames)
		s.videos.pop_front();
	s.video_total++;
	if (async) {
		s.video_async++;
		s.pending_ptr = v->p_data;
		s.pending_size = (size_t)i.data_size;
		s.pending_sum = i.checksum;
		s.pending_index = i.index;
	}
	trim_copies(s);
	return true;
}

void lib_send_send_video_v2(NDIlib_send_instance_t h, const NDIlib_video_frame_v2_t *v)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Send *s = send_of(h);
		if (!s)
			return;
		if (!s->alive) {
			fail("send on destroyed sender %d", s->id);
			return;
		}
		take_video(*s, v, false);
	}
	if (g_set.send_delay_us > 0)
		std::this_thread::sleep_for(std::chrono::microseconds(g_set.send_delay_us));
}

void lib_send_send_video_async_v2(NDIlib_send_instance_t h, const NDIlib_video_frame_v2_t *v)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s)
		return;
	if (!s->alive) {
		fail("send on destroyed sender %d", s->id);
		return;
	}
	take_video(*s, v, true);
}

bool take_audio(Send &s, int kind, int sr, int ch, int ns, int64_t timecode, int64_t timestamp, int channel_stride,
		const void *data, size_t bytes)
{
	if (!data || sr <= 0 || ch <= 0 || ns < 0) {
		s.bad++;
		fail("sender %d: audio frame with no buffer or bad numbers", s.id);
		return false;
	}
	SentAudio sa;
	FakeNdiSentAudio &i = sa.info;
	i.index = s.audio_total;
	i.kind = kind;
	i.sample_rate = sr;
	i.no_channels = ch;
	i.no_samples = ns;
	i.timecode = timecode;
	i.timestamp = timestamp;
	i.channel_stride_in_bytes = channel_stride;
	i.data_size = (int64_t)bytes;
	i.checksum = checksum(data, bytes);
	i.called_at = now100ns();
	if (g_set.data_keep > 0) {
		sa.copy.assign((const uint8_t *)data, (const uint8_t *)data + bytes);
		i.has_data = 1;
	}
	s.audios.push_back(std::move(sa));
	if (s.audios.size() > kKeepFrames)
		s.audios.pop_front();
	s.audio_total++;
	trim_copies(s);
	return true;
}

void send_audio_common(NDIlib_send_instance_t h, int kind, int sr, int ch, int ns, int64_t tc, int64_t ts, int stride,
		       const void *data, size_t bytes)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		Send *s = send_of(h);
		if (!s)
			return;
		if (!s->alive) {
			fail("send on destroyed sender %d", s->id);
			return;
		}
		take_audio(*s, kind, sr, ch, ns, tc, ts, stride, data, bytes);
	}
	if (g_set.send_delay_us > 0)
		std::this_thread::sleep_for(std::chrono::microseconds(g_set.send_delay_us));
}

void lib_send_send_audio_v2(NDIlib_send_instance_t h, const NDIlib_audio_frame_v2_t *a)
{
	if (!a)
		return;
	size_t bytes = (size_t)std::max(0, a->channel_stride_in_bytes) * (size_t)std::max(0, a->no_channels);
	send_audio_common(h, 2, a->sample_rate, a->no_channels, a->no_samples, a->timecode, a->timestamp,
			  a->channel_stride_in_bytes, a->p_data, bytes);
}

void lib_send_send_audio_v3(NDIlib_send_instance_t h, const NDIlib_audio_frame_v3_t *a)
{
	if (!a)
		return;
	size_t bytes = (size_t)std::max(0, a->channel_stride_in_bytes) * (size_t)std::max(0, a->no_channels);
	send_audio_common(h, 3, a->sample_rate, a->no_channels, a->no_samples, a->timecode, a->timestamp,
			  a->channel_stride_in_bytes, a->p_data, bytes);
}

void lib_send_audio_interleaved_16s(NDIlib_send_instance_t h, const NDIlib_audio_frame_interleaved_16s_t *a)
{
	if (!a)
		return;
	send_audio_common(h, 16, a->sample_rate, a->no_channels, a->no_samples, a->timecode, 0, 0, a->p_data,
			  (size_t)std::max(0, a->no_samples) * (size_t)std::max(0, a->no_channels) * sizeof(int16_t));
}

void lib_send_audio_interleaved_32f(NDIlib_send_instance_t h, const NDIlib_audio_frame_interleaved_32f_t *a)
{
	if (!a)
		return;
	send_audio_common(h, 32, a->sample_rate, a->no_channels, a->no_samples, a->timecode, 0, 0, a->p_data,
			  (size_t)std::max(0, a->no_samples) * (size_t)std::max(0, a->no_channels) * sizeof(float));
}

void lib_send_send_metadata(NDIlib_send_instance_t h, const NDIlib_metadata_frame_t *m)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s || !m || !m->p_data)
		return;
	s->meta_total++;
	s->sent_metadata.emplace_back(m->p_data);
	if (s->sent_metadata.size() > kKeepFrames)
		s->sent_metadata.erase(s->sent_metadata.begin()); // index then counts from the oldest kept
}

NDIlib_frame_type_e lib_send_capture(NDIlib_send_instance_t h, NDIlib_metadata_frame_t *m, uint32_t timeout_ms)
{
	std::unique_lock<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s || !m)
		return NDIlib_frame_type_none;
	auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
	for (;;) {
		if (!s->alive)
			return NDIlib_frame_type_none;
		if (!s->meta_in.empty()) {
			std::vector<char> text = std::move(s->meta_in.front());
			s->meta_in.pop_front();
			const void *key = text.data();
			auto &o = s->meta_out.emplace(key, std::move(text)).first->second;
			*m = NDIlib_metadata_frame_t();
			m->length = (int)o.size();
			m->p_data = o.data();
			return NDIlib_frame_type_metadata;
		}
		if (g_cv.wait_until(l, deadline) == std::cv_status::timeout) {
			if (!s->meta_in.empty())
				continue;
			return NDIlib_frame_type_none;
		}
	}
}

void lib_send_free_metadata(NDIlib_send_instance_t h, const NDIlib_metadata_frame_t *m)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s || !m)
		return;
	if (!s->meta_out.erase(m->p_data))
		fail("sender %d: free of metadata that was not handed out or is freed twice", s->id);
}

bool lib_send_get_tally(NDIlib_send_instance_t h, NDIlib_tally_t *t, uint32_t timeout_ms)
{
	std::unique_lock<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s || !t)
		return false;
	if (!s->tally_changed && timeout_ms)
		g_cv.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return s->tally_changed || !s->alive; });
	t->on_program = s->tally_program;
	t->on_preview = s->tally_preview;
	bool changed = s->tally_changed;
	s->tally_changed = false;
	return changed;
}

int lib_send_get_no_connections(NDIlib_send_instance_t h, uint32_t)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_of(h);
	return s ? send_connections(*s) : 0;
}

void lib_send_clear_connection_metadata(NDIlib_send_instance_t h)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Send *s = send_of(h))
		s->conn_cleared++;
}

void lib_send_add_connection_metadata(NDIlib_send_instance_t h, const NDIlib_metadata_frame_t *)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Send *s = send_of(h))
		s->conn_added++;
}

void lib_send_set_failover(NDIlib_send_instance_t h, const NDIlib_source_t *src)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Send *s = send_of(h))
		s->failover = src && src->p_ndi_name ? src->p_ndi_name : "";
}

const NDIlib_source_t *lib_send_get_source_name(NDIlib_send_instance_t h)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_of(h);
	if (!s)
		return nullptr;
	struct Place {
		char name[256], url[64];
		NDIlib_source_t src;
	};
	static Place places[64];
	static unsigned turn = 0;
	Place &p = places[turn++ % 64];
	copy_text(p.name, s->full_name);
	copy_text(p.url, sender_url(*s));
	p.src.p_ndi_name = p.name;
	p.src.p_url_address = p.url;
	return &p.src;
}

// the table

const NDIlib_v6_3 *table()
{
	static NDIlib_v6_3 t;
	static bool filled = false;
	if (!filled) {
		std::memset(&t, 0, sizeof(t));
		t.initialize = lib_initialize;
		t.destroy = lib_destroy;
		t.version = lib_version;
		t.is_supported_CPU = lib_is_supported_cpu;
		t.find_create_v2 = lib_find_create_v2;
		t.find_destroy = lib_find_destroy;
		t.find_wait_for_sources = lib_find_wait_for_sources;
		t.find_get_current_sources = lib_find_get_current_sources;
		t.recv_create_v3 = lib_recv_create_v3;
		t.recv_destroy = lib_recv_destroy;
		t.recv_connect = lib_recv_connect;
		t.recv_capture_v2 = lib_recv_capture_v2;
		t.recv_capture_v3 = lib_recv_capture_v3;
		t.recv_free_video_v2 = lib_recv_free_video_v2;
		t.recv_free_audio_v2 = lib_recv_free_audio_v2;
		t.recv_free_audio_v3 = lib_recv_free_audio_v3;
		t.recv_free_metadata = lib_recv_free_metadata;
		t.recv_free_string = lib_recv_free_string;
		t.recv_send_metadata = lib_recv_send_metadata;
		t.recv_set_tally = lib_recv_set_tally;
		t.recv_get_performance = lib_recv_get_performance;
		t.recv_get_queue = lib_recv_get_queue;
		t.recv_get_no_connections = lib_recv_get_no_connections;
		t.recv_add_connection_metadata = lib_recv_add_connection_metadata;
		t.recv_clear_connection_metadata = lib_recv_clear_connection_metadata;
		t.recv_get_source_name = lib_recv_get_source_name;
		t.recv_get_web_control = lib_recv_get_web_control;
		t.recv_ptz_is_supported = lib_ptz_false;
		t.send_create = lib_send_create;
		t.send_destroy = lib_send_destroy;
		t.send_send_video_v2 = lib_send_send_video_v2;
		t.send_send_video_async_v2 = lib_send_send_video_async_v2;
		t.send_send_audio_v2 = lib_send_send_audio_v2;
		t.send_send_audio_v3 = lib_send_send_audio_v3;
		t.util_send_send_audio_interleaved_16s = lib_send_audio_interleaved_16s;
		t.util_send_send_audio_interleaved_32f = lib_send_audio_interleaved_32f;
		t.send_send_metadata = lib_send_send_metadata;
		t.send_capture = lib_send_capture;
		t.send_free_metadata = lib_send_free_metadata;
		t.send_get_tally = lib_send_get_tally;
		t.send_get_no_connections = lib_send_get_no_connections;
		t.send_add_connection_metadata = lib_send_add_connection_metadata;
		t.send_clear_connection_metadata = lib_send_clear_connection_metadata;
		t.send_set_failover = lib_send_set_failover;
		t.send_get_source_name = lib_send_get_source_name;
		std::string hole;
		if (env_get("FAKE_NDI_HOLE", hole)) // a runtime with a hole in its table, for the loader's check
			t.recv_capture_v3 = nullptr;
		filled = true;
	}
	return &t;
}

// ---- the same for the control functions ---------------------------------------------------------------------

bool fill_video(const FakeNdiVideoSpec *spec, Frame &f)
{
	if (!spec || spec->xres <= 0 || spec->yres <= 0 || !known_fourcc(spec->fourcc))
		return false;
	f.kind = Frame::Video;
	f.xres = spec->xres;
	f.yres = spec->yres;
	f.fourcc = spec->fourcc;
	f.stride = spec->line_stride > 0 ? spec->line_stride : min_stride(spec->fourcc, spec->xres);
	f.rn = spec->frame_rate_n;
	f.rd = spec->frame_rate_d;
	f.aspect = spec->aspect > 0 ? spec->aspect : (float)spec->xres / (float)spec->yres;
	f.fmt = spec->format_type;
	f.timestamp = spec->timestamp ? spec->timestamp : now100ns();
	f.timecode = spec->timecode ? spec->timecode : f.timestamp;
	size_t bytes = (size_t)frame_bytes(f.fourcc, f.xres, f.yres, f.stride);
	if (spec->data)
		f.data.assign(spec->data, spec->data + bytes);
	else
		f.data.assign(bytes, spec->fill);
	if (spec->metadata && *spec->metadata)
		f.text.assign(spec->metadata, spec->metadata + std::strlen(spec->metadata) + 1);
	return true;
}

bool fill_audio(const FakeNdiAudioSpec *spec, Frame &f)
{
	if (!spec || spec->sample_rate <= 0 || spec->no_channels <= 0 || spec->no_samples <= 0)
		return false;
	f.kind = Frame::Audio;
	f.sr = spec->sample_rate;
	f.ch = spec->no_channels;
	f.ns = spec->no_samples;
	f.timestamp = spec->timestamp ? spec->timestamp : now100ns();
	f.timecode = spec->timecode ? spec->timecode : f.timestamp;
	size_t n = (size_t)f.ch * (size_t)f.ns;
	f.data.resize(n * sizeof(float));
	if (spec->data) {
		std::memcpy(f.data.data(), spec->data, n * sizeof(float));
	} else {
		for (size_t i = 0; i < n; i++)
			std::memcpy(f.data.data() + i * sizeof(float), &spec->level, sizeof(float));
	}
	return true;
}

void fill_meta(const char *text, Frame &f)
{
	f.kind = Frame::Meta;
	std::string t = text ? text : "";
	f.text.assign(t.c_str(), t.c_str() + t.size() + 1);
	f.timecode = now100ns();
}

bool enqueue(Recv *r, Frame &&f) // g_mu held
{
	if (!r || !r->alive)
		return false;
	if (f.kind == Frame::Video) {
		r->video_total++;
		r->queue.push_back(std::move(f));
		if (g_set.queue_limit > 0) {
			int videos = 0;
			for (auto &q : r->queue)
				videos += q.kind == Frame::Video;
			for (auto it = r->queue.begin(); videos > g_set.queue_limit && it != r->queue.end();) {
				if (it->kind == Frame::Video) {
					it = r->queue.erase(it);
					videos--;
					r->video_dropped++;
				} else {
					++it;
				}
			}
		}
	} else {
		if (f.kind == Frame::Audio)
			r->audio_total++;
		else if (f.kind == Frame::Meta)
			r->meta_total++;
		r->queue.push_back(std::move(f));
	}
	return true;
}

template<class Make> int push_to_id(int id, Make make)
{
	Frame f;
	if (!make(f))
		return 0;
	int ok;
	{
		std::lock_guard<std::mutex> l(g_mu);
		ok = enqueue(recv_by_id(id), std::move(f)) ? 1 : 0;
	}
	g_cv.notify_all();
	return ok;
}

template<class Make> int push_to_source(const char *name, Make make)
{
	Frame proto;
	if (!name || !make(proto))
		return 0;
	int n = 0;
	{
		std::lock_guard<std::mutex> l(g_mu);
		for (auto &r : g_recvs) {
			if (!r->alive || r->source_name != name)
				continue;
			Frame copy = proto;
			if (enqueue(r.get(), std::move(copy)))
				n++;
		}
	}
	g_cv.notify_all();
	return n;
}

} // namespace

// ---- exports of the real library ----------------------------------------------------------------------------

PROCESSINGNDILIB_API bool NDIlib_initialize(void)
{
	return lib_initialize();
}

PROCESSINGNDILIB_API void NDIlib_destroy(void)
{
	lib_destroy();
}

PROCESSINGNDILIB_API const char *NDIlib_version(void)
{
	return lib_version();
}

PROCESSINGNDILIB_API bool NDIlib_is_supported_CPU(void)
{
	return lib_is_supported_cpu();
}

#ifndef FAKE_NDI_V5_ONLY
PROCESSINGNDILIB_API const NDIlib_v6_3 *NDIlib_v6_3_load(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_v6_loads++;
	return table();
}

PROCESSINGNDILIB_API const NDIlib_v6 *NDIlib_v6_load(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_v6_loads++;
	return table();
}
#endif

PROCESSINGNDILIB_API const NDIlib_v5 *NDIlib_v5_load(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_v5_loads++;
	return table();
}

// ---- controls (fake_ndi.hpp) --------------------------------------------------------------------------------

void fake_ndi_reset(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set = Settings();
	g_sources.clear();
	g_recvs.clear();
	g_sends.clear();
	g_finds.clear();
	g_init_calls = g_destroy_calls = g_v6_loads = g_v5_loads = 0;
	g_initialized = false;
	g_errors = 0;
	g_duplicate_creates = 0;
	g_last_error.clear();
	g_cv.notify_all();
}

int64_t fake_ndi_now_100ns(void)
{
	return now100ns();
}

void fake_ndi_set_version(const char *dotted)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.version_set = true;
	g_set.version_raw = false;
	g_set.version = dotted ? dotted : "";
}

void fake_ndi_set_version_text(const char *raw)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.version_set = true;
	g_set.version_raw = true;
	g_set.version = raw ? raw : "";
}

void fake_ndi_set_cpu_supported(int yes)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.cpu = yes ? 1 : 0;
}

#define FAKE_GETTER(name, expr)               \
	int name(void)                        \
	{                                     \
		std::lock_guard<std::mutex> l(g_mu); \
		return (expr);                \
	}
FAKE_GETTER(fake_ndi_initialize_calls, g_init_calls)
FAKE_GETTER(fake_ndi_destroy_calls, g_destroy_calls)
FAKE_GETTER(fake_ndi_initialized, g_initialized ? 1 : 0)
FAKE_GETTER(fake_ndi_v6_load_calls, g_v6_loads)
FAKE_GETTER(fake_ndi_v5_load_calls, g_v5_loads)
FAKE_GETTER(fake_ndi_error_count, g_errors)

int fake_ndi_last_error(char *buffer, size_t size)
{
	std::lock_guard<std::mutex> l(g_mu);
	return copy_out(buffer, size, g_last_error);
}

void fake_ndi_set_destroy_delay_ms(int ms)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.destroy_delay_ms = ms;
}

int fake_ndi_duplicate_creates(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	return g_duplicate_creates;
}

void fake_ndi_set_send_create_failures(int count)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.send_create_failures = count;
}

void fake_ndi_set_send_delay_us(int us)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.send_delay_us = us;
}

void fake_ndi_set_connect_delay_ms(int ms)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.connect_delay_ms = ms;
}

void fake_ndi_add_source(const char *full_name, const char *url)
{
	if (!full_name)
		return;
	{
		std::lock_guard<std::mutex> l(g_mu);
		std::string u = url ? url : "127.0.0.1:5961";
		for (auto &s : g_sources)
			if (s.name == full_name) {
				s.url = u;
				goto done;
			}
		g_sources.push_back({full_name, u});
	}
done:
	g_cv.notify_all();
}

void fake_ndi_remove_source(const char *full_name)
{
	if (!full_name)
		return;
	{
		std::lock_guard<std::mutex> l(g_mu);
		g_sources.erase(std::remove_if(g_sources.begin(), g_sources.end(),
					       [&](const Source &s) { return s.name == full_name; }),
				g_sources.end());
	}
	g_cv.notify_all();
}

void fake_ndi_clear_sources(void)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		g_sources.clear();
	}
	g_cv.notify_all();
}

int fake_ndi_source_count(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	return (int)visible_sources(true).size();
}

int fake_ndi_finder_count(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	int n = 0;
	for (auto &f : g_finds)
		n += f->alive;
	return n;
}

int fake_ndi_finder_last(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	return g_finds.empty() ? 0 : g_finds.back()->id;
}

int fake_ndi_finder_info(int id, FakeNdiFinderInfo *out)
{
	std::lock_guard<std::mutex> l(g_mu);
	for (auto &f : g_finds) {
		if (f->id != id)
			continue;
		if (out) {
			*out = FakeNdiFinderInfo();
			out->id = f->id;
			out->alive = f->alive;
			out->show_local_sources = f->show_local;
			copy_text(out->groups, f->groups);
			copy_text(out->extra_ips, f->extra_ips);
			out->get_calls = f->get_calls;
			out->wait_calls = f->wait_calls;
		}
		return 1;
	}
	return 0;
}

int fake_ndi_receiver_count(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	int n = 0;
	for (auto &r : g_recvs)
		n += r->alive;
	return n;
}

int fake_ndi_receiver_last(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	return g_recvs.empty() ? 0 : g_recvs.back()->id;
}

int fake_ndi_receiver_find(const char *name)
{
	if (!name)
		return 0;
	std::lock_guard<std::mutex> l(g_mu);
	for (auto it = g_recvs.rbegin(); it != g_recvs.rend(); ++it)
		if ((*it)->alive && ((*it)->source_name == name || (*it)->source_url == name))
			return (*it)->id;
	return 0;
}

int fake_ndi_receiver_info(int id, FakeNdiRecvInfo *out)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_by_id(id);
	if (!r)
		return 0;
	if (out) {
		*out = FakeNdiRecvInfo();
		out->id = r->id;
		out->alive = r->alive;
		copy_text(out->source_name, r->source_name);
		copy_text(out->source_url, r->source_url);
		out->color_format = r->color_format;
		out->bandwidth = r->bandwidth;
		out->allow_video_fields = r->fields;
		copy_text(out->recv_name, r->recv_name);
		out->connect_calls = r->connect_calls;
		out->connections = recv_connections(*r);
		out->tally_calls = r->tally_calls;
		out->tally_program = r->tally_program;
		out->tally_preview = r->tally_preview;
		out->metadata_sent = (int)r->sent_metadata.size();
		if (!r->sent_metadata.empty())
			copy_text(out->last_metadata_sent, r->sent_metadata.back());
		out->connection_metadata_added = r->conn_added;
		out->connection_metadata_cleared = r->conn_cleared;
		for (auto &f : r->queue) {
			out->video_queued += f.kind == Frame::Video;
			out->audio_queued += f.kind == Frame::Audio;
			out->metadata_queued += f.kind == Frame::Meta;
		}
		out->video_outstanding = (int)r->out_video.size();
		out->audio_outstanding = (int)r->out_audio.size();
		out->metadata_outstanding = (int)r->out_meta.size();
		out->video_delivered = r->video_delivered;
		out->audio_delivered = r->audio_delivered;
		out->metadata_delivered = r->meta_delivered;
		out->video_dropped = r->video_dropped;
		out->audio_dropped = r->audio_dropped;
		out->capture_calls = r->capture_calls;
		out->capture_timeouts = r->capture_timeouts;
		out->stalled = recv_is_stalled(*r);
	}
	return 1;
}

int fake_ndi_push_video(int id, const FakeNdiVideoSpec *spec)
{
	return push_to_id(id, [&](Frame &f) { return fill_video(spec, f); });
}

int fake_ndi_push_audio(int id, const FakeNdiAudioSpec *spec)
{
	return push_to_id(id, [&](Frame &f) { return fill_audio(spec, f); });
}

int fake_ndi_push_metadata(int id, const char *text)
{
	return push_to_id(id, [&](Frame &f) {
		fill_meta(text, f);
		return true;
	});
}

int fake_ndi_push_event(int id, int type)
{
	return push_to_id(id, [&](Frame &f) {
		f.kind = Frame::Event;
		f.event = type;
		return true;
	});
}

int fake_ndi_push_video_to_source(const char *name, const FakeNdiVideoSpec *spec)
{
	return push_to_source(name, [&](Frame &f) { return fill_video(spec, f); });
}

int fake_ndi_push_audio_to_source(const char *name, const FakeNdiAudioSpec *spec)
{
	return push_to_source(name, [&](Frame &f) { return fill_audio(spec, f); });
}

int fake_ndi_push_metadata_to_source(const char *name, const char *text)
{
	return push_to_source(name, [&](Frame &f) {
		fill_meta(text, f);
		return true;
	});
}

void fake_ndi_set_stall(int id, int on)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		if (id == 0)
			g_set.stall_all = on != 0;
		else if (Recv *r = recv_by_id(id))
			r->stalled = on != 0;
	}
	g_cv.notify_all();
}

void fake_ndi_set_recv_connections(int id, int count)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (id == 0)
		g_set.connections_all = count;
	else if (Recv *r = recv_by_id(id))
		r->connections_override = count;
}

void fake_ndi_drop_frames(int id, int video, int audio)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Recv *r = recv_by_id(id)) {
		r->video_dropped += video;
		r->video_total += video;
		r->audio_dropped += audio;
		r->audio_total += audio;
	}
}

void fake_ndi_set_queue_limit(int n)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.queue_limit = n;
}

int fake_ndi_recv_sent_metadata(int id, int index, char *buffer, size_t size)
{
	std::lock_guard<std::mutex> l(g_mu);
	Recv *r = recv_by_id(id);
	if (!r || index < 0 || (size_t)index >= r->sent_metadata.size())
		return -1;
	return copy_out(buffer, size, r->sent_metadata[(size_t)index]);
}

int fake_ndi_sender_count(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	int n = 0;
	for (auto &s : g_sends)
		n += s->alive;
	return n;
}

int fake_ndi_sender_last(void)
{
	std::lock_guard<std::mutex> l(g_mu);
	return g_sends.empty() ? 0 : g_sends.back()->id;
}

int fake_ndi_sender_find(const char *name)
{
	if (!name)
		return 0;
	std::lock_guard<std::mutex> l(g_mu);
	for (auto it = g_sends.rbegin(); it != g_sends.rend(); ++it)
		if ((*it)->alive && ((*it)->name == name || (*it)->full_name == name))
			return (*it)->id;
	return 0;
}

int fake_ndi_sender_info(int id, FakeNdiSendInfo *out)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	if (!s)
		return 0;
	if (s->alive)
		check_pending(*s);
	if (out) {
		*out = FakeNdiSendInfo();
		out->id = s->id;
		out->alive = s->alive;
		copy_text(out->name, s->name);
		copy_text(out->full_name, s->full_name);
		copy_text(out->groups, s->groups);
		out->clock_video = s->clock_video;
		out->clock_audio = s->clock_audio;
		out->connections = send_connections(*s);
		out->video_frames = s->video_total;
		out->video_async_frames = s->video_async;
		out->audio_frames = s->audio_total;
		out->metadata_sent = s->meta_total;
		out->connection_metadata_added = s->conn_added;
		out->connection_metadata_cleared = s->conn_cleared;
		out->tally_program = s->tally_program;
		out->tally_preview = s->tally_preview;
		copy_text(out->failover, s->failover);
		out->touched_too_early = s->touched;
		out->bad_calls = s->bad;
	}
	return 1;
}

void fake_ndi_set_watchers(int id, int count)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (id == 0)
		g_set.watchers_all = count;
	else if (Send *s = send_by_id(id))
		s->watchers_override = count;
}

void fake_ndi_set_sender_tally(int id, int on_program, int on_preview)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		if (Send *s = send_by_id(id)) {
			s->tally_program = on_program != 0;
			s->tally_preview = on_preview != 0;
			s->tally_changed = true;
		}
	}
	g_cv.notify_all();
}

void fake_ndi_sender_push_metadata(int id, const char *text)
{
	{
		std::lock_guard<std::mutex> l(g_mu);
		if (Send *s = send_by_id(id)) {
			std::string t = text ? text : "";
			s->meta_in.emplace_back(t.c_str(), t.c_str() + t.size() + 1);
		}
	}
	g_cv.notify_all();
}

int fake_ndi_sender_video(int id, int64_t index, FakeNdiSentVideo *out)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	if (!s)
		return 0;
	if (s->alive)
		check_pending(*s);
	SentVideo *v = sent_video_at(*s, index);
	if (!v)
		return 0;
	if (out)
		*out = v->info;
	return 1;
}

int fake_ndi_sender_audio(int id, int64_t index, FakeNdiSentAudio *out)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	if (!s)
		return 0;
	SentAudio *a = sent_audio_at(*s, index);
	if (!a)
		return 0;
	if (out)
		*out = a->info;
	return 1;
}

int64_t fake_ndi_sender_video_data(int id, int64_t index, uint8_t *buffer, size_t cap)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	SentVideo *v = s ? sent_video_at(*s, index) : nullptr;
	if (!v || !v->info.has_data)
		return -1;
	if (buffer)
		std::memcpy(buffer, v->copy.data(), std::min(cap, v->copy.size()));
	return (int64_t)v->copy.size();
}

int64_t fake_ndi_sender_audio_data(int id, int64_t index, uint8_t *buffer, size_t cap)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	SentAudio *a = s ? sent_audio_at(*s, index) : nullptr;
	if (!a || !a->info.has_data)
		return -1;
	if (buffer)
		std::memcpy(buffer, a->copy.data(), std::min(cap, a->copy.size()));
	return (int64_t)a->copy.size();
}

void fake_ndi_set_sender_data_keep(int frames)
{
	std::lock_guard<std::mutex> l(g_mu);
	g_set.data_keep = frames;
}

int fake_ndi_sender_sent_metadata(int id, int index, char *buffer, size_t size)
{
	std::lock_guard<std::mutex> l(g_mu);
	Send *s = send_by_id(id);
	if (!s || index < 0 || (size_t)index >= s->sent_metadata.size())
		return -1;
	return copy_out(buffer, size, s->sent_metadata[(size_t)index]);
}

void fake_ndi_sender_check_now(int id)
{
	std::lock_guard<std::mutex> l(g_mu);
	if (Send *s = send_by_id(id))
		check_pending(*s);
}
