// The plugin with OBS's real Media Source and a real SRT stream, in a real libobs without a user interface.
//
// The fake phone (tests/fake_phone.py) says what is sent. ffmpeg plays the phone's SRT sender: it calls the PC, tries
// again every second while nobody listens, and starts again when the size changes. The picture is plain white, so the
// output of OBS tells whether it arrived. The sound is a sine as AAC mono 48 kHz, like the phone sends it; its level in
// OBS's mix tells whether it came through the plugin source. Only the Browser Source is a stand-in; it stays black.
//
// usage: srt_test <plugin.so> <plugin data dir> <fake phone port> <obs-ffmpeg.so> <obs-ffmpeg data dir>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

#include "../src/decision.hpp"
#include "../src/http.hpp"

// Xlib defines macros such as Bool and None, so it comes after our own headers.
#include <obs-nix-platform.h>
#include <obs.h>
#include <util/base.h>
#include <X11/Xlib.h>

using mcam::now_ms;

static int g_fail = 0;

static void check(bool ok, const std::string &what)
{
	std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
	std::fflush(stdout);
	if (!ok)
		g_fail++;
}

// Waits for `f` and reports how long it took.
static void expect(const std::string &what, int timeout_ms, const std::function<bool()> &f)
{
	int64_t start = now_ms();
	bool ok = f();
	while (!ok && now_ms() - start < timeout_ms) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		ok = f();
	}
	check(ok, what + " (" + std::to_string(now_ms() - start) + " ms)");
}

// ------------------------------------------------------------------ the phone

static int g_phone_port = 0;
static pid_t g_sender = 0;

static void phone(const std::string &json)
{
	static std::atomic<bool> never{false};
	// The fake phone is a process of its own: right after its start, or on a busy machine, it may not answer in time.
	// A setting that got lost would make later checks fail for no reason. Setting the same thing twice is harmless.
	const int64_t start = now_ms();
	while (!mcam::http_post("127.0.0.1", g_phone_port, "127.0.0.1", "/__set", "application/json", json, mcam::HttpLimits(), never).ok) {
		if (now_ms() - start > 15000) {
			check(false, "the fake phone answers");
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
}

static void stop_sender()
{
	if (!g_sender)
		return;
	kill(-g_sender, SIGTERM);
	waitpid(g_sender, nullptr, 0);
	g_sender = 0;
}

static void start_sender(int width, int height)
{
	stop_sender();
	std::string size = std::to_string(width) + "x" + std::to_string(height);
	std::string script = "while :; do ffmpeg -nostdin -loglevel quiet -re -f lavfi -i color=white:s=" + size +
			     ":r=30 -f lavfi -i sine=frequency=440:sample_rate=48000 -af volume=4 -c:v libx264"
			     " -preset ultrafast -tune zerolatency -bf 0 -g 30 -b:v 5M -pix_fmt yuv420p -c:a aac -ac 1 -ar 48000"
			     " -f mpegts 'srt://127.0.0.1:9999?mode=caller&latency=120000&streamid=mcam'; sleep 1; done";
	g_sender = fork();
	if (g_sender == 0) {
		setpgid(0, 0);
		execlp("bash", "bash", "-c", script.c_str(), nullptr);
		_exit(127);
	}
	setpgid(g_sender, g_sender);
}

// ------------------------------------------------------------------------ OBS

static std::atomic<int> g_luma{0};

static void raw_video(void *, struct video_data *frame)
{
	// The middle of the NV12 picture.
	g_luma = frame->data[0][180 * frame->linesize[0] + 320];
}

static bool white() { return g_luma > 200; }
static bool black() { return g_luma < 30; }

// The peak of channel 0 of mix 0 since the last call. The sine has a peak of 0.5.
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

static bool sound()
{
	float peak = g_peak.exchange(0);
	return peak > 0.35f && peak < 0.65f;
}

static std::atomic<int> g_browsers{0};

static void register_browser()
{
	obs_source_info info = {};
	info.id = "browser_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = [](void *) { return "stub"; };
	info.create = [](obs_data_t *, obs_source_t *) -> void * {
		g_browsers++;
		return &g_browsers;
	};
	info.destroy = [](void *) { g_browsers--; };
	info.get_width = [](void *) -> uint32_t { return 1280; };
	info.get_height = [](void *) -> uint32_t { return 720; };
	info.video_render = [](void *, gs_effect_t *) {};
	obs_register_source(&info);
}

static void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	std::string text = buf;
	if (level <= LOG_WARNING || text.find("ntj-obs-mcam") != std::string::npos)
		std::printf("    [obs] %s\n", buf);
}

static bool load(const char *path, const char *data)
{
	obs_module_t *module = nullptr;
	return obs_open_module(&module, path, data) == MODULE_SUCCESS && obs_init_module(module);
}

int main(int argc, char **argv)
{
	if (argc != 6) {
		std::printf("usage: srt_test <plugin.so> <plugin data> <fake phone port> <obs-ffmpeg.so> <obs-ffmpeg data>\n");
		return 2;
	}
	g_phone_port = std::atoi(argv[3]);
	base_set_log_handler(log_handler, nullptr);

	obs_startup("en-US", nullptr, nullptr);
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(XOpenDisplay(nullptr));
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
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	if (obs_reset_video(&ovi) != OBS_VIDEO_SUCCESS || !obs_reset_audio(&oai)) {
		std::printf("FAIL  cannot start OBS video and audio\n");
		return 1;
	}
	obs_add_raw_video_callback(nullptr, raw_video, nullptr);
	obs_add_raw_audio_callback(0, nullptr, raw_audio, nullptr);
	register_browser();
	check(load(argv[4], argv[5]), "OBS's own Media Source is loaded");
	check(load(argv[1], argv[2]), "the plugin is loaded");

	// The headless test leaves the fake phone silent.
	phone("{\"mode\":\"normal\"}");
	phone("{\"live\":true,\"protocol\":\"srt\",\"width\":1280,\"height\":720,\"srt\":{\"latencyMs\":120,\"toYou\":true}}");
	start_sender(1280, 720);
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "host", ("127.0.0.1:" + std::to_string(g_phone_port)).c_str());
	obs_source_t *src = obs_source_create("ntj_mcam_source", "mcam", settings, nullptr);
	obs_data_release(settings);
	obs_set_output_source(0, src);
	auto has_size = [&](uint32_t w, uint32_t h) {
		return obs_source_get_width(src) == w && obs_source_get_height(src) == h;
	};

	expect("SRT: the picture arrives", 10000, white);
	check(has_size(1280, 720), "it is 1280 x 720");
	expect("SRT: the sound of the phone is in OBS's mix, at the right level", 5000, sound);
	std::this_thread::sleep_for(std::chrono::seconds(5));
	check(white(), "it is still there after 5 seconds");

	phone("{\"width\":854,\"height\":480}");
	start_sender(854, 480);
	expect("size changed on the phone: 854 x 480 arrives", 15000, [&] { return white() && has_size(854, 480); });
	g_peak = 0; // sound of the old stream does not count
	expect("and its sound too", 5000, sound);

	stop_sender();
	phone("{\"protocol\":\"webrtc\"}");
	expect("switched to WebRTC: the Browser Source takes over", 8000, [] { return g_browsers == 1 && black(); });

	phone("{\"protocol\":\"srt\",\"width\":1280,\"height\":720}");
	start_sender(1280, 720);
	expect("back to SRT: the picture arrives", 10000, [&] { return white() && has_size(1280, 720); });
	expect("the Browser Source is gone", 2000, [] { return g_browsers == 0; });

	stop_sender();
	std::this_thread::sleep_for(std::chrono::seconds(3));
	start_sender(1280, 720);
	expect("the phone lost its Wi-Fi for 3 seconds: goes black", 6000, black);
	expect("and the picture comes back", 15000, white);
	g_peak = 0;
	expect("and the sound", 5000, sound);

	phone("{\"live\":false}");
	stop_sender();
	expect("the phone stops: black", 5000, black);

	obs_set_output_source(0, nullptr);
	obs_source_release(src);
	obs_remove_raw_video_callback(raw_video, nullptr);
	obs_remove_raw_audio_callback(0, raw_audio, nullptr);
	obs_shutdown();
	std::printf("%s\n", g_fail ? "srt test FAILED" : "srt test ok");
	std::fflush(stdout);
	// Ubuntu's obs-ffmpeg.so brings two builds of libsrt into the process, and their cleanup at a normal exit corrupts
	// the heap. It also happens with a Media Source alone, without this plugin.
	_exit(g_fail ? 1 : 0);
}
