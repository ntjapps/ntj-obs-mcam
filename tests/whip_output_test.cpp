// Tests of "Send program by WHIP" (src/whip/output.cpp) in a real libobs without a user interface, against
// tests/fake_whip.py, while OBS records.
//
//   whip_output_test <port of fake_whip.py> <obs-x264.so> <its data> <obs-ffmpeg.so> <its data> <obs-ffmpeg-mux>
//                    [<obs-webrtc.so> <its data>]
//
// The packages of OBS for Ubuntu have no WHIP output. Without the last two arguments a stand-in takes its place: it asks
// the server like the real one, with a thread that nobody can interrupt, stops with the same codes, and looks at every
// H.264 packet instead of sending it. With them it is OBS's real output, and fake_whip.py must run with --webrtc.
//
// The test plays OBS's window: this is the user interface thread, and it sends the frontend's events. The encoder "on the
// graphics card" is a stand-in too: it is x264 under the name of a card's encoder, and it can be told to be unavailable.
#include <obs.h>
#include <obs-avc.h>
#include <obs-frontend-api.h>
#include <obs-hotkey.h>
#include <obs-nix-platform.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "http.hpp"
#include "whip/logic.hpp"
#include "whip/output.hpp"

// Xlib defines macros such as None, so it comes after our own headers.
#include <X11/Xlib.h>

extern "C" {
size_t fake_menu_count(void);
const char *fake_menu_name(size_t i);
void fake_menu_click(size_t i);
obs_source_t *fake_window_source(void);
void fake_close_window(void);
void fake_fire_event(int event);
size_t fake_event_callbacks(void);
void fake_on_reset_video(void (*fn)(void));
}

using namespace ntj::whip;

namespace {

int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}

// ---- the log: neither the token nor the address may be in a line of ours, and the token in no line at all
const std::string kToken = "Secret-Token-4711", kWrongToken = "Wrong-Token-0815";
std::string g_port;
std::atomic<int> g_leaks_in_log{0};

void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[4096];
	std::vsnprintf(buf, sizeof buf, fmt, args);
	const bool ours = std::strstr(buf, "ntj-whip") != nullptr;
	if (std::strstr(buf, kToken.c_str()) || std::strstr(buf, kWrongToken.c_str()) ||
	    (ours && (std::strstr(buf, "127.0.0.1") || std::strstr(buf, "/whip/"))))
		g_leaks_in_log++;
	if (ours || level <= LOG_WARNING || std::getenv("WHIP_TEST_VERBOSE"))
		std::printf("    [obs %d] %s\n", level, buf);
}

// ---- the user interface thread is this one
std::mutex g_ui_mx;
std::deque<std::pair<obs_task_t, void *>> g_ui;
int64_t g_ui_longest = 0; // the longest that one task or event of ours kept the user interface

template <class F> void timed(F f)
{
	const int64_t t = now_ms();
	f();
	g_ui_longest = std::max(g_ui_longest, now_ms() - t);
}

void ui_handler(obs_task_t task, void *param, bool wait)
{
	if (wait) {
		task(param);
		return;
	}
	std::lock_guard<std::mutex> lk(g_ui_mx);
	g_ui.emplace_back(task, param);
}

void pump()
{
	for (;;) {
		std::pair<obs_task_t, void *> t;
		{
			std::lock_guard<std::mutex> lk(g_ui_mx);
			if (g_ui.empty())
				return;
			t = g_ui.front();
			g_ui.pop_front();
		}
		timed([&] { t.first(t.second); });
	}
}

bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	const int64_t until = now_ms() + timeout_ms;
	for (;;) {
		pump();
		if (f())
			return true;
		if (now_ms() >= until)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
}

void sleep_pumping(int ms)
{
	wait_until([] { return false; }, ms);
}

size_t threads_named(const std::string &part)
{
	size_t n = 0;
	for (const auto &e : std::filesystem::directory_iterator("/proc/self/task")) {
		std::ifstream f(e.path() / "comm");
		std::string name;
		std::getline(f, name);
		n += name.find(part) != std::string::npos;
	}
	return n;
}

// ---- the server
const std::atomic<bool> g_never{false};

std::string server(const char *path, const std::string &json)
{
	const mcam::HttpResult r =
		mcam::http_post("127.0.0.1", std::stoi(g_port), "127.0.0.1", path, "application/json", json, mcam::HttpLimits(), g_never);
	return r.ok ? r.body : std::string();
}

void server_mode(const std::string &mode)
{
	CHECK(!server("/__set", "{\"mode\":\"" + mode + "\",\"token\":\"" + kToken + "\"}").empty());
}

long long stat(const char *name)
{
	obs_data_t *d = obs_data_create_from_json(server("/__stats", "{}").c_str());
	const long long v = d ? obs_data_get_int(d, name) : -1;
	obs_data_release(d);
	return v;
}

std::string server_text(const char *name)
{
	obs_data_t *d = obs_data_create_from_json(server("/__stats", "{}").c_str());
	const std::string v = d ? obs_data_get_string(d, name) : "";
	obs_data_release(d);
	return v;
}

// ---- the encoder "on the graphics card"
std::atomic<bool> g_card_free{false};
std::atomic<int> g_card_asked{0};

const char *card_name(void *) { return "card"; }
void *card_create(obs_data_t *, obs_encoder_t *encoder)
{
	g_card_asked++;
	if (g_card_free) {
		obs_data_t *d = obs_encoder_get_settings(encoder); // what x264 names in another way
		obs_data_set_string(d, "preset", "veryfast");
		obs_data_set_string(d, "tune", "zerolatency");
		obs_data_set_string(d, "x264opts", "scenecut=0");
		obs_data_release(d);
		return obs_encoder_create_rerouted(encoder, "obs_x264");
	}
	obs_encoder_set_last_error(encoder, "Too many sessions at 10.1.2.3");
	return nullptr;
}
void card_destroy(void *) {}
bool card_encode(void *, struct encoder_frame *, struct encoder_packet *, bool *) { return false; }

void register_card()
{
	obs_encoder_info info = {};
	info.id = "h264_texture_amf";
	info.type = OBS_ENCODER_VIDEO;
	info.codec = "h264";
	info.get_name = card_name;
	info.create = card_create;
	info.destroy = card_destroy;
	info.encode = card_encode;
	obs_register_encoder(&info);
}

// ---- the stand-in for OBS's WHIP output and service
struct FakeService {
	std::string url, token;
};
const char *service_codecs[] = {"h264", nullptr};

void register_stand_in_service()
{
	obs_service_info s = {};
	s.id = "whip_custom";
	s.get_name = [](void *) -> const char * { return "WHIP"; };
	s.create = [](obs_data_t *d, obs_service_t *) -> void * {
		return new FakeService{obs_data_get_string(d, "server"), obs_data_get_string(d, "bearer_token")};
	};
	s.destroy = [](void *p) { delete static_cast<FakeService *>(p); };
	s.get_protocol = [](void *) -> const char * { return "WHIP"; };
	s.get_url = [](void *p) -> const char * { return static_cast<FakeService *>(p)->url.c_str(); };
	s.get_supported_video_codecs = [](void *) -> const char ** { return service_codecs; };
	s.can_try_to_connect = [](void *p) { return !static_cast<FakeService *>(p)->url.empty(); };
	s.get_connect_info = [](void *p, uint32_t type) -> const char * {
		auto *f = static_cast<FakeService *>(p);
		return type == OBS_SERVICE_CONNECT_INFO_SERVER_URL     ? f->url.c_str()
		       : type == OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN ? f->token.c_str()
								       : nullptr;
	};
	obs_register_service(&s);
}

struct Seen {
	std::atomic<int> packets{0}, keys{0}, keys_without_headers{0}, reordered{0}, late_keys{0};
	std::atomic<int64_t> last_key_ms{-1};
	std::atomic<int> profile{0}; // profile_idc of the last sequence header: 100 is High, 244 High 4:4:4
	void clear()
	{
		packets = keys = keys_without_headers = reordered = late_keys = 0;
		last_key_ms = -1;
	}
} g_seen;
std::atomic<obs_output_t *> g_fake_output{nullptr};
std::atomic<int> g_goodbye_ms{0}; // how long the goodbye takes, as with a server that is gone

struct FakeOutput {
	obs_output_t *output;
	std::thread th;
	std::atomic<uint64_t> bytes{0};

	void connect()
	{
		obs_service_t *s = obs_output_get_service(output);
		const Address a = parse_address(obs_service_get_connect_info(s, OBS_SERVICE_CONNECT_INFO_SERVER_URL));
		mcam::HttpLimits lim;
		lim.connect_timeout_ms = lim.read_timeout_ms = lim.total_timeout_ms = 8000;
		const mcam::HttpResult r = mcam::http_post(
			a.host, a.port, a.authority, a.path, "application/sdp", "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n", lim, g_never,
			std::string("Authorization: Bearer ") + obs_service_get_connect_info(s, OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN) +
				"\r\n");
		if (!r.ok)
			obs_output_signal_stop(output, OBS_OUTPUT_CONNECT_FAILED);
		else if (r.status != 201)
			obs_output_signal_stop(output, OBS_OUTPUT_INVALID_STREAM);
		else
			obs_output_begin_data_capture(output, 0);
	}
	void packet(struct encoder_packet *p)
	{
		if (!p)
			return;
		g_seen.packets++;
		if (p->pts != p->dts)
			g_seen.reordered++;
		if (p->keyframe) {
			g_seen.keys++;
			const uint8_t *nal = obs_avc_find_startcode(p->data, p->data + p->size), *end = p->data + p->size;
			bool sps = false, pps = false;
			while (nal < end) {
				while (nal < end && !*(nal++)) {
				}
				if (nal < end) {
					if ((*nal & 31) == 7 && nal + 1 < end) {
						sps = true;
						g_seen.profile = nal[1];
					}
					pps |= (*nal & 31) == 8;
				}
				nal = obs_avc_find_startcode(nal, end);
			}
			if (!sps || !pps)
				g_seen.keys_without_headers++;
			const int64_t at = p->pts * 1000 * p->timebase_num / p->timebase_den, last = g_seen.last_key_ms.exchange(at);
			if (last >= 0 && at - last > 1040)
				g_seen.late_keys++;
		}
		bytes += p->size;
	}
	~FakeOutput()
	{
		if (th.joinable())
			th.join();
	}
};

void register_stand_in_output()
{
	obs_output_info o = {};
	o.id = "whip_output_video";
	o.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE;
	o.encoded_video_codecs = "h264";
	o.protocols = "WHIP";
	o.get_name = [](void *) -> const char * { return "WHIP"; };
	o.create = [](obs_data_t *, obs_output_t *output) -> void * {
		g_fake_output = output;
		return new FakeOutput{output, {}, {}};
	};
	o.destroy = [](void *p) {
		g_fake_output = nullptr;
		std::this_thread::sleep_for(std::chrono::milliseconds(g_goodbye_ms));
		delete static_cast<FakeOutput *>(p);
	};
	o.start = [](void *p) {
		auto *f = static_cast<FakeOutput *>(p);
		if (!obs_output_can_begin_data_capture(f->output, 0) || !obs_output_initialize_encoders(f->output, 0))
			return false;
		f->th = std::thread([f] { f->connect(); });
		return true;
	};
	o.stop = [](void *p, uint64_t) { obs_output_end_data_capture(static_cast<FakeOutput *>(p)->output); };
	o.encoded_packet = [](void *p, struct encoder_packet *packet) { static_cast<FakeOutput *>(p)->packet(packet); };
	o.get_total_bytes = [](void *p) -> uint64_t { return static_cast<FakeOutput *>(p)->bytes; };
	obs_register_output(&o);
}

// ---- a picture that moves
struct Painter {
	std::atomic<bool> run{true};
	std::thread th;
};
void register_painter()
{
	obs_source_info info = {};
	info.id = "ntj_test_picture";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = [](void *) -> const char * { return "test picture"; };
	info.create = [](obs_data_t *, obs_source_t *source) -> void * {
		auto *p = new Painter;
		p->th = std::thread([p, source] {
			std::vector<uint8_t> buf(640 * 360 * 4);
			uint32_t r = 1;
			while (p->run) {
				for (size_t i = 0; i < buf.size(); i += 4) {
					if (i % 64 == 0)
						r = r * 1103515245u + 12345u;
					std::memcpy(&buf[i], &r, 4);
				}
				obs_source_frame f = {};
				f.data[0] = buf.data();
				f.linesize[0] = 640 * 4;
				f.width = 640;
				f.height = 360;
				f.format = VIDEO_FORMAT_BGRA;
				f.full_range = true;
				f.timestamp = os_gettime_ns();
				obs_source_output_video(source, &f);
				std::this_thread::sleep_for(std::chrono::milliseconds(33));
			}
		});
		return p;
	};
	info.destroy = [](void *data) {
		auto *p = static_cast<Painter *>(data);
		p->run = false;
		p->th.join();
		delete p;
	};
	obs_register_source(&info);
}

int reset_video(uint32_t w, uint32_t h, enum video_format format = VIDEO_FORMAT_NV12)
{
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = 30;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = w;
	ovi.base_height = ovi.output_height = h;
	ovi.output_format = format;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	return obs_reset_video(&ovi);
}

bool load_module(const char *bin, const char *data)
{
	obs_module_t *m = nullptr;
	return obs_open_module(&m, bin, data) == MODULE_SUCCESS && obs_init_module(m);
}

// ---- the recording that nothing may touch
struct Recording {
	obs_output_t *output = nullptr;
	obs_encoder_t *video = nullptr, *audio = nullptr;
	std::atomic<int> stops{0};
	std::string file;
	int64_t started_ms = 0;

	void start(const std::string &path)
	{
		file = path;
		obs_data_t *d = obs_data_create();
		obs_data_set_string(d, "rate_control", "CRF");
		obs_data_set_string(d, "preset", "ultrafast");
		video = obs_video_encoder_create("obs_x264", "rec video", d, nullptr);
		obs_data_release(d);
		audio = obs_audio_encoder_create("ffmpeg_aac", "rec audio", nullptr, 0, nullptr);
		obs_encoder_set_video(video, obs_get_video());
		obs_encoder_set_audio(audio, obs_get_audio());
		d = obs_data_create();
		obs_data_set_string(d, "path", path.c_str());
		output = obs_output_create("ffmpeg_muxer", "rec", d, nullptr);
		obs_data_release(d);
		obs_output_set_video_encoder(output, video);
		obs_output_set_audio_encoder(output, audio, 0);
		signal_handler_connect(obs_output_get_signal_handler(output), "stop",
				       [](void *p, calldata_t *) { static_cast<Recording *>(p)->stops++; }, this);
		CHECK(obs_output_start(output));
		CHECK(wait_until([&] { return obs_output_active(output) && obs_output_get_total_frames(output) > 0; }, 10000));
		started_ms = now_ms();
	}
	void check_untouched()
	{
		CHECK(obs_output_active(output));
		CHECK_EQ(stops.load(), 0);
		CHECK_EQ(obs_output_get_frames_dropped(output), 0);
	}
	void stop()
	{
		check_untouched();
		const double seconds = (now_ms() - started_ms) / 1000.0;
		obs_output_stop(output);
		CHECK(wait_until([&] { return stops > 0 && !obs_output_active(output); }, 15000));
		CHECK_EQ(stops.load(), 1);
		obs_output_release(output);
		obs_encoder_release(video);
		obs_encoder_release(audio);

		// Another program reads the file: every picture is there, in even steps, and can be decoded.
		const std::string list = file + ".txt", errors = file + ".err";
		CHECK(std::system(("ffprobe -v error -select_streams v -show_entries frame=pts_time -of csv=p=0 '" + file + "' > '" + list +
				   "' 2> '" + errors + "'")
					  .c_str()) == 0);
		CHECK(std::system(("ffmpeg -v error -i '" + file + "' -f null - 2>> '" + errors + "'").c_str()) == 0);
		CHECK(std::filesystem::file_size(errors) == 0);
		std::ifstream in(list);
		std::string line;
		int frames = 0, gaps = 0;
		double last = -1;
		while (std::getline(in, line)) {
			if (line.empty())
				continue;
			const double t = std::atof(line.c_str());
			if (last >= 0 && (t - last > 0.040 || t <= last))
				gaps++;
			last = t;
			frames++;
		}
		std::printf("    recorded %.1f s: %d pictures, %d gaps\n", seconds, frames, gaps);
		CHECK_EQ(gaps, 0);
		CHECK(frames > seconds * 30 - 15 && frames < seconds * 30 + 45);
	}
};

// ---- the window
obs_source_t *g_win = nullptr;

std::string state()
{
	obs_properties_t *props = obs_source_properties(g_win);
	std::string out;
	for (obs_property_t *p = obs_properties_first(props); p; obs_property_next(&p)) {
		const std::string name = obs_property_name(p);
		if (name == "state" || name.rfind("note_", 0) == 0)
			out += std::string(obs_property_description(p)) + "\n";
	}
	obs_properties_destroy(props);
	return out;
}

bool says(const std::string &part)
{
	return state().find(part) != std::string::npos;
}

// Changes settings as the properties view does: edit the settings, then update the source.
template <class F> void edit(F f)
{
	obs_data_t *d = obs_source_get_settings(g_win);
	f(d);
	timed([&] { obs_source_update(g_win, d); });
	obs_data_release(d);
}

void set_bool(const char *name, bool on)
{
	edit([&](obs_data_t *d) { obs_data_set_bool(d, name, on); });
}

void set_text(const char *name, const std::string &text)
{
	edit([&](obs_data_t *d) { obs_data_set_string(d, name, text.c_str()); });
}

void press_use()
{
	obs_properties_t *props = obs_source_properties(g_win);
	timed([&] { obs_property_button_clicked(obs_properties_get(props, "use"), g_win); });
	obs_properties_destroy(props);
}

// Opens the window as OBS does (OBSBasicProperties.cpp): it keeps a copy of the settings before it asks for the properties.
obs_data_t *g_old_settings = nullptr;

void open_window()
{
	for (size_t i = 0; i < fake_menu_count(); i++)
		if (std::strcmp(fake_menu_name(i), "Send program by WHIP") == 0)
			fake_menu_click(i);
	g_win = fake_window_source();
	CHECK(g_win != nullptr);
	if (!g_win)
		std::exit(1);
	g_old_settings = obs_data_create();
	obs_data_t *d = obs_source_get_settings(g_win);
	obs_data_apply(g_old_settings, d);
	obs_data_release(d);
	state();
}

// True when X would ask whether the changes shall be kept.
bool x_asks()
{
	obs_data_t *d = obs_source_get_settings(g_win);
	const bool asks = std::strcmp(obs_data_get_json(d), obs_data_get_json(g_old_settings)) != 0;
	obs_data_release(d);
	return asks;
}

enum class Close { Keep, Cancel, Discard }; // OK or X without a question; Cancel; X and then "Discard"

void close_window(Close how)
{
	if (how == Close::Cancel) {
		obs_data_t *d = obs_source_get_settings(g_win);
		obs_data_clear(d);
		obs_data_release(d);
	}
	if (how != Close::Keep)
		timed([&] { obs_source_update(g_win, g_old_settings); });
	if (how == Close::Cancel)
		CHECK(!x_asks()); // or OBS would ask after Cancel
	obs_data_release(g_old_settings);
	g_old_settings = nullptr;
	fake_close_window();
	obs_source_release(g_win);
	g_win = nullptr;
	obs_wait_for_destroy_queue();
	pump();
}

void press_hotkey()
{
	obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
	obs_enum_hotkeys(
		[](void *p, size_t i, obs_hotkey_t *k) {
			if (std::strcmp(obs_hotkey_get_name(k), "ntj_whip_output.toggle") == 0)
				*static_cast<obs_hotkey_id *>(p) = i;
			return true;
		},
		&id);
	CHECK(id != OBS_INVALID_HOTKEY_ID);
	obs_hotkey_enable_callback_rerouting(true);
	obs_hotkey_trigger_routed_callback(id, true);
	obs_hotkey_trigger_routed_callback(id, false);
	pump();
}

bool idle() // nothing of ours holds OBS's video
{
	return threads_named("ntj-whip") - threads_named("ntj-whip-ui") == 0;
}

const char *kSending = "Sending 360p30";

std::string settings_text(const std::string &dir)
{
	std::ifstream f(dir + "/whip_output.json");
	return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 7 && argc != 9) {
		std::printf("wrong arguments, see the top of the source\n");
		return 2;
	}
	g_port = argv[1];
	const bool real = argc == 9;
	const std::string address = "127.0.0.1:" + g_port + "/whip/main";
	const std::string tmp = std::filesystem::temp_directory_path().string() + "/ntj-whip-test-" + std::to_string(getpid());
	std::filesystem::create_directories(tmp);
	// OBS looks for its helper program next to the program that runs.
	const std::filesystem::path mux = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "obs-ffmpeg-mux";
	std::error_code ec;
	std::filesystem::remove(mux, ec);
	std::filesystem::create_symlink(argv[6], mux);

	XInitThreads();
	base_set_log_handler(log_handler, nullptr);
	Display *dpy = XOpenDisplay(nullptr);
	if (!dpy) {
		std::printf("no X display\n");
		return 2;
	}
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(dpy);
	CHECK(obs_startup("en-US", tmp.c_str(), nullptr));
	obs_audio_info oai = {48000, SPEAKERS_STEREO};
	CHECK(obs_reset_audio(&oai));
	CHECK(reset_video(640, 360) == OBS_VIDEO_SUCCESS);
	if (check::failures())
		return 1;
	obs_set_ui_task_handler(ui_handler);
	CHECK(load_module(argv[2], argv[3]));
	CHECK(load_module(argv[4], argv[5]));
	register_card();
	register_painter();
	obs_source_t *picture = obs_source_create("ntj_test_picture", "picture", nullptr, nullptr);
	obs_set_output_source(0, picture);

	register_output(tmp + "/");
	output_post_load();
	fake_fire_event(OBS_FRONTEND_EVENT_FINISHED_LOADING);
	open_window();

	step("an OBS without a WHIP output says so, and nothing runs");
	CHECK(says("This OBS cannot send by WHIP"));
	set_text("address", address);
	set_bool("enabled", true);
	sleep_pumping(300);
	CHECK(says("This OBS cannot send by WHIP") && !obs_video_active());
	set_bool("enabled", false);
	CHECK(wait_until(idle, 2000));
	set_text("address", "");
	press_use();
	if (real) {
		CHECK(load_module(argv[7], argv[8]));
	} else {
		register_stand_in_service();
		register_stand_in_output();
	}
	CHECK(says("Off. Type the server address first."));

	step("a recording starts; it must not notice anything of what follows");
	Recording rec;
	rec.start(tmp + "/rec.mkv");

	step("nobody at the address: it says so, opens no encoder, and tries again");
	server_mode("201");
	set_text("token", kToken);
	set_text("address", "127.0.0.1:1/whip/main");
	CHECK(settings_text(tmp).find(kToken) == std::string::npos); // typed text is not used letter by letter
	set_bool("enabled", true); // switching on uses what was typed
	CHECK(settings_text(tmp).find("http://127.0.0.1:1/whip/main") != std::string::npos);
	CHECK(wait_until([] { return says("The server does not answer") && says("tried again after 2 s"); }, 5000));
	CHECK(wait_until([] { return says("tried again after 3 s"); }, 6000));
	CHECK_EQ(g_card_asked.load(), 0);

	step("no encoder on the card is free: it says so and does not take x264 by itself");
	set_text("address", address);
	press_use();
	CHECK(wait_until([] { return says("No encoder: no H.264 encoder on the graphics card is free"); }, 6000));
	CHECK(says("Too many sessions") && !says("10.1.2.3")); // OBS's words, without an address
	CHECK(g_card_asked > 0);
	CHECK_EQ(stat("count"), 0);
	rec.check_untouched();

	step("the operator chooses x264: it sends");
	edit([](obs_data_t *d) {
		obs_data_set_int(d, "encoder", 1);
		obs_data_set_int(d, "mbps", 2);
	});
	press_use();
	CHECK(wait_until([] { return says(kSending) && says("encoder x264"); }, 15000));
	CHECK_EQ(stat("count"), 1);
	{
		const mcam::DoctorWhip d = doctor_whip();
		CHECK(d.on && d.sending && !d.on_card && d.mbps == 2 && d.width == 640 && d.height == 360 && d.fps == 30);
		CHECK(d.encoder == ntj::doctor::Encoder::X264);
	}

	step("back to the card, which has room now: a key frame with its headers every second, no B-frames");
	g_card_free = true;
	set_text("address", address);
	edit([](obs_data_t *d) { obs_data_set_int(d, "encoder", 0); });
	g_seen.clear();
	press_use();
	CHECK(wait_until([] { return says(kSending) && says("encoder AMD"); }, 15000));
	if (real) {
		const long long f0 = stat("frames"), k0 = stat("keyframes");
		sleep_pumping(6000);
		const long long frames = stat("frames") - f0, keys = stat("keyframes") - k0;
		std::printf("    the receiver decoded %lld pictures in 6 s, %lld key frames, %lldx%lld\n", frames, keys, stat("width"),
			    stat("height"));
		CHECK(frames > 120);
		CHECK(keys >= 5 && keys <= 8);
		CHECK(stat("width") == 640 && stat("height") == 360);
		CHECK_EQ(stat("audio"), 0);
		CHECK_EQ(stat("sessions"), 1); // the session before said goodbye
		CHECK_EQ(stat("deletes"), 1);
	} else {
		sleep_pumping(6000);
		std::printf("    %d packets, %d key frames\n", g_seen.packets.load(), g_seen.keys.load());
		CHECK(g_seen.packets > 120);
		CHECK(g_seen.keys >= 5 && g_seen.keys <= 9);
		CHECK_EQ(g_seen.keys_without_headers.load(), 0);
		CHECK_EQ(g_seen.reordered.load(), 0);
		CHECK_EQ(g_seen.late_keys.load(), 0);
	}
	CHECK(says(" 2 Mbps") || says(" 1.")); // near the 2 Mbps that were asked for
	std::printf("    %s", state().c_str());
	rec.check_untouched();

	step("a hotkey switches it off and on; a window drawn before does not switch it back");
	{
		press_hotkey();
		obs_data_t *d = obs_source_get_settings(g_win); // still says "on"
		CHECK(wait_until([] { return !doctor_whip().on; }, 2000));
		obs_data_set_string(d, "token", "half ty");
		obs_source_update(g_win, d);
		obs_data_release(d);
		CHECK(!doctor_whip().on);
		CHECK(wait_until(idle, 10000));
		CHECK(says("Off."));
		set_text("token", kToken);
		press_hotkey();
		CHECK(wait_until([] { return says(kSending); }, 15000));
	}

	step("closing the window with Cancel or X does not undo what was switched or used, and drops what was only typed");
	{
		close_window(Close::Keep);
		CHECK(doctor_whip().on);
		for (Close how : {Close::Cancel, Close::Discard}) {
			open_window(); // while it is on
			press_hotkey();
			CHECK(says("Off."));
			CHECK(!x_asks()); // nobody typed anything in it
			close_window(how);
			CHECK(!doctor_whip().on);
			open_window(); // while it is off
			press_hotkey();
			CHECK(!says("Off.") && !x_asks());
			close_window(how);
			CHECK(doctor_whip().on);

			open_window();
			const int before = doctor_whip().mbps, used = before + 1;
			edit([&](obs_data_t *d) { obs_data_set_int(d, "mbps", used); });
			CHECK(x_asks());
			press_use();
			CHECK(!x_asks());
			set_text("address", "127.0.0.1:1/other");
			set_text("token", "only typed");
			CHECK(x_asks());
			close_window(how);
			CHECK(doctor_whip().on);
			CHECK_EQ(doctor_whip().mbps, used);
			CHECK(settings_text(tmp).find("only typed") == std::string::npos);
			CHECK(settings_text(tmp).find(address) != std::string::npos && settings_text(tmp).find(kToken) != std::string::npos);
		}
		open_window();
		edit([](obs_data_t *d) { // the button "Defaults"
			obs_data_clear(d);
			obs_source_update(g_win, nullptr);
		});
		CHECK(doctor_whip().on && settings_text(tmp).find(kToken) != std::string::npos);
		edit([](obs_data_t *d) { obs_data_set_int(d, "mbps", 2); });
		close_window(Close::Keep); // OK uses what was typed
		CHECK_EQ(doctor_whip().mbps, 2);
		open_window();
		CHECK(wait_until([] { return says(kSending); }, 15000));
	}

	step("a wrong token: 401, and it is not tried again until something changes");
	{
		set_text("token", kWrongToken);
		press_use();
		CHECK(wait_until([] { return says("Refused: the token is wrong.") && says("not tried again"); }, 15000));
		const long long posts = stat("count");
		sleep_pumping(5000);
		CHECK_EQ(stat("count"), posts);
		CHECK(!says(kWrongToken));
		set_text("token", "Bearer " + kToken); // as copied from a web page
		press_use();
		// The old token is gone from the disk, and only this user can read the file.
		CHECK(settings_text(tmp).find(kToken) != std::string::npos);
		for (const auto &e : std::filesystem::directory_iterator(tmp)) {
			if (e.path().filename().string().rfind("whip_output", 0) != 0)
				continue;
			CHECK_STR(e.path().filename().string(), "whip_output.json");
			struct stat st;
			CHECK(::stat(e.path().c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
		}
		CHECK(wait_until([] { return says(kSending); }, 15000));
	}
	rec.check_untouched();

	step("somebody else is sending: 409, tried again with growing pauses, and it comes back by itself");
	set_bool("enabled", false);
	CHECK(wait_until(idle, 10000));
	server_mode("409");
	set_bool("enabled", true);
	CHECK(wait_until([] { return says("somebody else is already sending") && says("after 2 s"); }, 6000));
	CHECK(wait_until([] { return says("somebody else is already sending") && says("after 3 s"); }, 8000));
	server_mode("201");
	CHECK(wait_until([] { return says(kSending); }, 15000));

	step("other refusals");
	set_bool("enabled", false);
	CHECK(wait_until(idle, 10000));
	server_mode("503");
	set_bool("enabled", true);
	CHECK(wait_until([] { return says("no room for another sender"); }, 6000));
	set_bool("enabled", false);
	CHECK(wait_until(idle, 10000));
	server_mode("422");
	set_bool("enabled", true);
	CHECK(wait_until([] { return says("Refused by the server") && says("tried again"); }, 6000));
	set_bool("enabled", false);
	CHECK(wait_until(idle, 10000));

	if (!real) { // the stand-in speaks no TLS and takes https for http; for the plugin it makes the difference
		step("https: it stops after three refusals in a row, but not when the server has taken these settings before");
		server_mode("409");
		set_text("address", "https://" + address);
		const long long posts = stat("count");
		set_bool("enabled", true);
		CHECK(wait_until([] { return says("Refused by the server") && says("not tried again"); }, 15000));
		CHECK_EQ(stat("count"), posts + 3);
		server_mode("201");
		set_bool("enabled", false);
		CHECK(wait_until(idle, 10000));
		set_bool("enabled", true);
		CHECK(wait_until([] { return says(kSending); }, 15000));
		server_mode("409"); // the server still has the old connection
		obs_output_signal_stop(g_fake_output, OBS_OUTPUT_DISCONNECTED);
		CHECK(wait_until([] { return says("Refused by the server") && says("tried again after 8 s"); }, 20000));
		server_mode("201");
		CHECK(wait_until([] { return says(kSending); }, 15000));
		set_bool("enabled", false);
		CHECK(wait_until(idle, 10000));
		set_text("address", address);
		press_use();
	}

	step("a slow server: OBS's window goes on working, and it sends in the end");
	server_mode("slow");
	g_ui_longest = 0;
	set_bool("enabled", true);
	sleep_pumping(1500);
	CHECK(says("Connecting..."));
	CHECK(wait_until([] { return says(kSending); }, 15000));
	set_bool("enabled", false);
	CHECK(wait_until(idle, 10000));

	step("a server that never answers; it is switched off in the middle of the second try");
	server_mode("never");
	set_bool("enabled", true);
	CHECK(wait_until([] { return says("no usable answer"); }, 14000));
	CHECK(wait_until([] { return says("Connecting..."); }, 5000));
	sleep_pumping(1000);
	set_bool("enabled", false);
	CHECK(says("Off."));
	set_bool("enabled", true); // and at once on again
	set_bool("enabled", false);
	CHECK(wait_until(idle, 12000));
	std::printf("    OBS's window waited %lld ms at most\n", (long long)g_ui_longest);
	CHECK(g_ui_longest < 300);
	rec.check_untouched();

	step("the connection breaks: it comes back by itself");
	server_mode(real ? "drop" : "201");
	set_bool("enabled", true);
	CHECK(wait_until([] { return says(kSending); }, 15000));
	server_mode("201");
	if (!real)
		obs_output_signal_stop(g_fake_output, OBS_OUTPUT_DISCONNECTED);
	CHECK(wait_until([] { return says("The connection was lost."); }, 60000));
	CHECK(wait_until([] { return says(kSending); }, 15000));

	if (!real) {
		step("the server is gone and the goodbye takes long: the window says so at once, and a profile can change");
		g_goodbye_ms = 5000;
		obs_output_signal_stop(g_fake_output, OBS_OUTPUT_DISCONNECTED);
		CHECK(wait_until([] { return says("The connection was lost. It is tried again in a moment."); }, 1500));
		CHECK(!doctor_whip().sending);
		const int64_t t0 = now_ms();
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
		CHECK(now_ms() - t0 < 1500);
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		g_goodbye_ms = 0;
		CHECK(wait_until([] { return says(kSending); }, 15000));
	}

	step("the recording ends while it goes on sending");
	rec.stop();
	CHECK(says(kSending));

	step("OBS's video: locked while it sends, free for a change of the profile, and it sends the new size");
	CHECK(reset_video(320, 240) == OBS_VIDEO_CURRENTLY_ACTIVE);
	{
		const int64_t t0 = now_ms();
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
		std::printf("    the change of the profile waited %lld ms\n", (long long)(now_ms() - t0));
		CHECK(now_ms() - t0 < 2000);
		CHECK(!obs_video_active());
		CHECK(reset_video(320, 240) == OBS_VIDEO_SUCCESS);
		CHECK(says("changes its profile"));
		const long long posts = stat("count");
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		CHECK(wait_until([] { return says("Sending 240p30"); }, 15000));
		CHECK_EQ(stat("count"), posts + 1);
	}

	step("a new profile: OBS says it only afterwards, and gets another chance to set its video");
	{
		CHECK(reset_video(480, 270) == OBS_VIDEO_CURRENTLY_ACTIVE); // what OBS tries before it says anything
		static int result = 1;
		fake_on_reset_video([] { result = reset_video(480, 270); });
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		CHECK_EQ(result, OBS_VIDEO_SUCCESS);
		CHECK(wait_until([] { return says("Sending 270p30"); }, 15000));
		// Not when nothing of ours was in the way.
		set_bool("enabled", false);
		CHECK(wait_until(idle, 10000));
		result = 1;
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		CHECK_EQ(result, 1);
	}

	step("OBS's colour format is I444 or BGRA: it sends ordinary H.264, as OBS's stream does");
	for (enum video_format format : {VIDEO_FORMAT_I444, VIDEO_FORMAT_BGRA}) {
		CHECK(reset_video(320, 240, format) == OBS_VIDEO_SUCCESS);
		g_seen.clear();
		g_seen.profile = 0;
		const long long frames = real ? stat("frames") : 0;
		set_bool("enabled", true);
		CHECK(wait_until([] { return says("Sending 240p30"); }, 15000));
		if (real) {
			CHECK(wait_until([&] { return stat("frames") > frames + 30; }, 10000));
			CHECK_STR(server_text("format"), "yuv420p");
		} else {
			CHECK(wait_until([] { return g_seen.keys >= 2; }, 5000));
			CHECK_EQ(g_seen.profile.load(), 100);
		}
		set_bool("enabled", false);
		CHECK(wait_until(idle, 10000));
	}
	CHECK(reset_video(320, 240) == OBS_VIDEO_SUCCESS);

	step("a change of the profile while the server is being asked waits for that");
	{
		set_bool("enabled", false);
		CHECK(wait_until(idle, 10000));
		CHECK(!obs_video_active());
		server_mode("slow");
		set_bool("enabled", true);
		sleep_pumping(1000);
		CHECK(obs_video_active()); // held, although no output runs yet
		CHECK(reset_video(640, 360) == OBS_VIDEO_CURRENTLY_ACTIVE);
		const int64_t t0 = now_ms();
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
		std::printf("    it waited %lld ms\n", (long long)(now_ms() - t0));
		CHECK(!obs_video_active());
		CHECK(reset_video(640, 360) == OBS_VIDEO_SUCCESS);
		server_mode("201");
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
		CHECK(wait_until([] { return says(kSending); }, 15000));
	}

	step("start with OBS is kept, being on is not");
	set_bool("start_with_obs", true);
	CHECK(settings_text(tmp).find("\"start_with_obs\":true") != std::string::npos);
	CHECK(settings_text(tmp).find("enabled") == std::string::npos);

	step("OBS closes while it sends");
	{
		const int64_t t0 = now_ms();
		fake_fire_event(OBS_FRONTEND_EVENT_EXIT);
		std::printf("    it took %lld ms\n", (long long)(now_ms() - t0));
		CHECK(now_ms() - t0 < 3000);
		CHECK_EQ(threads_named("ntj-whip"), 0u);
		CHECK(!output_still_running());
		CHECK(!obs_video_active());
		CHECK_EQ(fake_event_callbacks(), 0u);
		set_bool("enabled", false);
		set_bool("enabled", true);
		pump();
		CHECK_EQ(threads_named("ntj-whip"), 0u);
		shut_down_output(); // obs_module_unload comes after EXIT
		if (real) {
			CHECK_EQ(stat("sessions"), 0);
			CHECK_EQ(stat("bad_delete"), 0);
		}
	}
	CHECK_EQ(g_leaks_in_log.load(), 0);

	close_window(Close::Keep);
	obs_set_output_source(0, nullptr);
	obs_source_release(picture);
	pump();
	obs_shutdown();
	const long leaks = bnum_allocs();
	if (leaks)
		std::printf("    %ld leaked allocations\n", leaks);
	CHECK_EQ(leaks, 0);
	XCloseDisplay(dpy);
	std::filesystem::remove_all(tmp);
	std::printf("whip_output_test (%s): %d checks passed, %d failed\n", real ? "OBS's own WHIP output" : "stand-in for OBS's WHIP output",
		    check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
