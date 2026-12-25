// "NTJ Network Picture (transparent)" of the built plugin in a real libobs (no user interface), against the sender of
// tests/fake_sender.hpp. What is drawn is read back from the graphics card (here: Mesa's software renderer) and
// compared: transparency, shadows, parts, clearing, silence, broken connections, wrong addresses, damaged data.
//
// OBS's own filters and transitions are used for the cases in which OBS draws the source into a texture first.
//
// usage: net_picture_headless_test <plugin.so> <plugin data dir> <obs-filters.so> <data dir> <obs-transitions.so> <data dir>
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

#include "check.hpp"
#include "fake_sender.hpp"

// Xlib defines macros such as Bool and None, so it comes after our own headers.
#include <obs-nix-platform.h>
#include <obs.h>
#include <graphics/graphics.h>
#include <util/base.h>
#include <util/bmem.h>
#include <X11/Xlib.h>

static void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}
static void sleep_ms(int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < until) {
		if (f())
			return true;
		sleep_ms(10);
	}
	return f();
}

static std::mutex g_log_mx;
static std::string g_log;
static void log_handler(int level, const char *format, va_list args, void *)
{
	char text[4096];
	vsnprintf(text, sizeof(text), format, args);
	std::lock_guard<std::mutex> lk(g_log_mx);
	g_log += std::string(text) + "\n";
	if (level <= LOG_WARNING)
		std::printf("    log: %s\n", text);
}
static bool logged(const std::string &part)
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	return g_log.find(part) != std::string::npos;
}

// ------------------------------------------------------------------------------------------------- drawing

struct Drawn {
	float r, g, b, a;
};
static obs_source_t *g_drawn = nullptr;

// Draws g_drawn over a ground of one grey, in a colour space, and reads one pixel. The values are those in the
// target: numbers from 0 to 255 for the ordinary space, light from 0 for the others.
static Drawn draw_at(uint32_t x, uint32_t y, float ground, enum gs_color_space space = GS_CS_SRGB)
{
	const enum gs_color_format format = space == GS_CS_SRGB ? GS_RGBA : GS_RGBA16F;
	Drawn d = {-1, -1, -1, -1};
	obs_enter_graphics();
	gs_texrender_t *target = gs_texrender_create(format, GS_ZS_NONE);
	gs_stagesurf_t *copy = gs_stagesurface_create(320, 180, format);
	if (gs_texrender_begin_with_color_space(target, 320, 180, space)) {
		vec4 c;
		vec4_set(&c, ground, ground, ground, 1.0f);
		gs_clear(GS_CLEAR_COLOR, &c, 0, 0);
		gs_ortho(0, 320, 0, 180, -100, 100);
		obs_source_video_render(g_drawn);
		gs_texrender_end(target);
		gs_stage_texture(copy, gs_texrender_get_texture(target));
		uint8_t *data;
		uint32_t line;
		if (gs_stagesurface_map(copy, &data, &line)) {
			if (format == GS_RGBA) {
				const uint8_t *p = data + y * line + x * 4;
				d = {float(p[0]), float(p[1]), float(p[2]), float(p[3])};
			} else {
				const auto *p = reinterpret_cast<const uint16_t *>(data + y * line) + x * 4;
				const auto value = [](uint16_t v) { // half precision; none below 2^-14 matters here
					const int e = (v >> 10) & 31;
					return e ? std::ldexp(1.0f + float(v & 1023) / 1024, e - 15) : 0.0f;
				};
				d = {value(p[0]), value(p[1]), value(p[2]), value(p[3])};
			}
			gs_stagesurface_unmap(copy);
		}
	}
	gs_stagesurface_destroy(copy);
	gs_texrender_destroy(target);
	obs_leave_graphics();
	return d;
}
static bool is(const Drawn &d, float r, float g, float b, float within = 1.01f)
{
	const bool ok = std::fabs(d.r - r) <= within && std::fabs(d.g - g) <= within && std::fabs(d.b - b) <= within;
	if (!ok)
		std::printf("    drawn %.3f %.3f %.3f, not %.3f %.3f %.3f\n", double(d.r), double(d.g), double(d.b), double(r), double(g), double(b));
	return ok;
}
static bool set_canvas(enum video_format format, enum video_colorspace space)
{
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = 30;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = 320;
	ovi.base_height = ovi.output_height = 180;
	ovi.output_format = format;
	ovi.gpu_conversion = true;
	ovi.colorspace = space;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	return obs_reset_video(&ovi) == OBS_VIDEO_SUCCESS;
}

static bool empty()
{
	const Drawn d = draw_at(5, 5, 0.2f), e = draw_at(100, 60, 0.2f);
	return d.r == 51 && d.g == 51 && e.r == 51 && e.b == 51;
}
static bool becomes_empty(int timeout_ms)
{
	return wait_until(empty, timeout_ms);
}

// ------------------------------------------------------------------------------------------------- the source

static std::string status(obs_source_t *s)
{
	obs_properties_t *props = obs_source_properties(s);
	const std::string text = obs_property_description(obs_properties_get(props, "info"));
	obs_properties_destroy(props);
	return text;
}
static bool says(obs_source_t *s, const std::string &part, int timeout_ms = 3000)
{
	const bool ok = wait_until([&] { return status(s).find(part) != std::string::npos; }, timeout_ms);
	if (!ok)
		std::printf("    status: %s\n", status(s).c_str());
	return ok;
}
static void set_address(obs_source_t *s, const std::string &address)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "address", address.c_str());
	obs_source_update(s, d);
	obs_data_release(d);
}
static obs_source_t *make(const char *name, const std::string &address)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "address", address.c_str());
	obs_source_t *s = obs_source_create("ntj_network_picture", name, d, nullptr);
	obs_data_release(d);
	return s;
}

// The test picture on a target that holds light: from the scene, from the scene with a crop, and drawn by itself.
static void check_light(obs_source_t *source, obs_sceneitem_t *item, enum gs_color_space space)
{
	const float white = space == GS_CS_709_SCRGB ? 200.0f / 80.0f : 1.0f;
	obs_source_t *const scene = g_drawn;
	for (int way = 0; way < 3; way++) {
		const obs_sceneitem_crop crop = {way == 1 ? 5 : 0, 0, 0, 0};
		const uint32_t x = way == 1 ? 0 : 5;
		obs_sceneitem_set_crop(item, &crop);
		g_drawn = way == 2 ? source : scene;
		CHECK(is(draw_at(60 + x, 5, 0, space), 0.5776f * white, 0.1274f * white, 0.0319f * white, 0.01f));
		CHECK(is(draw_at(40 + x, 5, 0, space), 0.502f * white, 0.502f * white, 0.502f * white, 0.01f));
		CHECK(is(draw_at(40 + x, 5, white, space), white, white, white, 0.01f));
		CHECK(is(draw_at(20 + x, 5, white, space), 0.498f * white, 0.498f * white, 0.498f * white, 0.01f));
		CHECK(is(draw_at(x, 5, white, space), white, white, white, 0.01f));
	}
	const obs_sceneitem_crop none = {};
	obs_sceneitem_set_crop(item, &none);
	g_drawn = scene;
}

// Another source that keeps OBS's graphics thread busy between its round of video_tick and the drawing, as a real scene
// does. What the network brings in that time must not be mixed up with what is drawn.
static std::atomic<int> g_busy_ticks{0};
static void register_busy_source()
{
	obs_source_info info = {};
	info.id = "test_busy";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = [](void *) { return "busy"; };
	info.create = [](obs_data_t *, obs_source_t *s) -> void * { return s; };
	info.destroy = [](void *) {};
	info.get_width = info.get_height = [](void *) { return 0u; };
	info.video_tick = [](void *, float) {
		g_busy_ticks++;
		sleep_ms(15);
	};
	obs_register_source(&info);
}
// Counts the video frames in which a grey was drawn that is not to be seen any more.
static std::atomic<int> g_unwanted{-1}, g_unwanted_seen{0}, g_looked{0};
static void look(void *, uint32_t, uint32_t)
{
	const int unwanted = g_unwanted;
	if (unwanted < 0)
		return;
	g_looked++;
	if (draw_at(5, 5, 1).r == float(unwanted))
		g_unwanted_seen++;
}

static std::atomic<int> g_window_updates{0};

int main(int argc, char **argv)
{
	if (argc != 7) {
		std::printf("usage: net_picture_headless_test <plugin.so> <plugin data dir> <obs-filters.so> <data dir> "
			    "<obs-transitions.so> <data dir>\n");
		return 2;
	}
	setenv("NDI_RUNTIME_DIR_V6", "/nonexistent", 1);
	XInitThreads();
	base_set_log_handler(log_handler, nullptr);
	Display *dpy = XOpenDisplay(nullptr);
	if (!dpy) {
		std::printf("no X display\n");
		return 2;
	}
	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(dpy);
	CHECK(obs_startup("en-US", nullptr, nullptr));
	CHECK(set_canvas(VIDEO_FORMAT_NV12, VIDEO_CS_709));
	obs_audio_info oai = {48000, SPEAKERS_STEREO};
	CHECK(obs_reset_audio(&oai));
	obs_module_t *module = nullptr;
	CHECK(obs_open_module(&module, argv[1], argv[2]) == MODULE_SUCCESS);
	if (check::failures())
		return 1;
	CHECK(obs_init_module(module));
	for (int i = 3; i < 7; i += 2)
		CHECK(obs_open_module(&module, argv[i], argv[i + 1]) == MODULE_SUCCESS && obs_init_module(module));
	obs_post_load_modules();
	CHECK_STR(obs_source_get_display_name("ntj_network_picture"), "NTJ Network Picture (transparent)");
	CHECK(!(obs_get_source_output_flags("ntj_network_picture") & OBS_SOURCE_SRGB));
	CHECK(!logged("no effect for HDR"));

	FakeSender sender;
	obs_scene_t *scene = obs_scene_create("scene");
	g_drawn = obs_scene_get_source(scene);
	obs_set_output_source(0, g_drawn);

	step("without an address: nothing is drawn, and it says what to do");
	obs_source_t *words = make("words", "");
	obs_sceneitem_t *item = obs_scene_add(scene, words);
	signal_handler_connect(obs_source_get_signal_handler(words), "update_properties", [](void *, calldata_t *) { g_window_updates++; }, nullptr);
	CHECK(says(words, "Paste the address"));
	CHECK(empty());
	CHECK(obs_source_get_width(words) == 1920 && obs_source_get_height(words) == 1080);

	step("a picture with transparency: a shadow, an edge, solid and empty places");
	const auto ground = [](uint32_t x, uint32_t) {
		return x < 20 ? Rgba{} : x < 40 ? Rgba{0, 0, 0, 128} : x < 60 ? Rgba{255, 255, 255, 128} : x < 80 ? Rgba{200, 100, 50, 255} : Rgba{200, 100, 50, 64};
	};
	sender.on_receiver([&] {
		sender.hello(320, 180);
		sender.picture(1, true, 0, 0, 320, 180, ground);
	});
	set_address(words, sender.address());
	CHECK(says(words, "Receiving 320x180"));
	CHECK(wait_until([&] { return sender.was_shown(1); }, 1000));
	CHECK(obs_source_get_width(words) == 320 && obs_source_get_height(words) == 180);
	CHECK(wait_until([] { return g_window_updates > 0; }, 1500)); // the window shows it by itself
	CHECK(is(draw_at(10, 5, 1), 255, 255, 255));
	CHECK(is(draw_at(30, 5, 1), 127, 127, 127)); // as the sender mixes it, not the 188 of light
	CHECK(is(draw_at(50, 5, 0), 128, 128, 128));
	CHECK(is(draw_at(50, 5, 1), 255, 255, 255)); // no dark rim on white
	CHECK(is(draw_at(70, 5, 1), 200, 100, 50));
	CHECK(is(draw_at(100, 5, 0), 50, 25, 13));

	step("the same with a crop and 'SRGB Off', which goes over a texture of the scene");
	obs_sceneitem_set_blending_method(item, OBS_BLEND_METHOD_SRGB_OFF);
	CHECK(is(draw_at(30, 5, 1), 127, 127, 127));
	CHECK(is(draw_at(50, 5, 1), 255, 255, 255));
	const obs_sceneitem_crop crop = {5, 0, 0, 0};
	obs_sceneitem_set_crop(item, &crop);
	CHECK(is(draw_at(25, 5, 1), 127, 127, 127));
	const obs_sceneitem_crop no_crop = {};
	obs_sceneitem_set_crop(item, &no_crop);
	obs_sceneitem_set_blending_method(item, OBS_BLEND_METHOD_DEFAULT);

	step("other ways in which OBS draws it into a texture first: a filter, a scene in a scene, a show transition");
	{
		// As light by default, as the README says, and by the numbers with 'SRGB Off'. Solid colours are right in both.
		const auto mixes = [&](obs_sceneitem_t *of, uint32_t left, const char *what) {
			for (const bool off : {false, true}) {
				obs_sceneitem_set_blending_method(of, off ? OBS_BLEND_METHOD_SRGB_OFF : OBS_BLEND_METHOD_DEFAULT);
				const Drawn shadow = draw_at(30 - left, 5, 1), edge = draw_at(50 - left, 5, 1);
				std::printf("    %s%s: shadow %.0f, edge %.0f\n", what, off ? ", SRGB Off" : "", double(shadow.r), double(edge.r));
				if (off)
					CHECK(is(shadow, 127, 127, 127) && is(edge, 255, 255, 255));
				else
					CHECK(shadow.r >= 186 && shadow.r <= 189);
				CHECK(is(draw_at(70 - left, 5, 1), 200, 100, 50) && is(draw_at(10 - left, 5, 1), 255, 255, 255));
			}
			obs_sceneitem_set_blending_method(of, OBS_BLEND_METHOD_DEFAULT);
			CHECK(is(draw_at(70 - left, 5, 1), 200, 100, 50));
		};
		obs_sceneitem_set_crop(item, &crop);
		mixes(item, 5, "crop");
		obs_sceneitem_set_crop(item, &no_crop);

		obs_data_t *settings = obs_data_create();
		obs_data_set_int(settings, "left", 5);
		obs_source_t *filter = obs_source_create_private("crop_filter", "filter", settings);
		obs_data_release(settings);
		CHECK(filter != nullptr);
		obs_source_filter_add(words, filter);
		CHECK(wait_until([&] { return obs_source_get_width(words) == 315; }, 1000));
		mixes(item, 5, "filter");
		obs_source_filter_remove(words, filter);
		obs_source_release(filter);
		CHECK(wait_until([&] { return obs_source_get_width(words) == 320; }, 1000));
		CHECK(is(draw_at(30, 5, 1), 127, 127, 127));

		obs_scene_t *outer = obs_scene_create("outer");
		obs_sceneitem_t *inner = obs_scene_add(outer, g_drawn);
		obs_source_t *const before = g_drawn;
		g_drawn = obs_scene_get_source(outer);
		mixes(inner, 0, "scene in a scene");
		g_drawn = before;
		obs_sceneitem_remove(inner);
		obs_source_remove(obs_scene_get_source(outer));
		obs_scene_release(outer);

		obs_source_t *fade = obs_source_create_private("fade_transition", "fade", nullptr);
		CHECK(fade != nullptr);
		obs_sceneitem_set_transition(item, true, fade);
		obs_sceneitem_set_transition_duration(item, true, 1500);
		for (const bool off : {false, true}) {
			obs_sceneitem_set_blending_method(item, off ? OBS_BLEND_METHOD_SRGB_OFF : OBS_BLEND_METHOD_DEFAULT);
			obs_sceneitem_set_visible(item, false);
			CHECK(empty());
			obs_sceneitem_set_visible(item, true);
			float shadow = 255, solid = 255;
			int late = 0;
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
			while (std::chrono::steady_clock::now() < until) {
				obs_enter_graphics(); // nothing moves meanwhile
				const float at = obs_transition_get_time(fade);
				if (at > 0.9f && at < 1) {
					late++;
					shadow = std::min(shadow, draw_at(30, 5, 1).r);
					solid = std::min(solid, draw_at(70, 5, 1).r);
				}
				obs_leave_graphics();
				if (at >= 1 && late)
					break;
				sleep_ms(5);
			}
			std::printf("    show transition%s, near its end: shadow %.0f, solid %.0f\n", off ? ", SRGB Off" : "", double(shadow), double(solid));
			CHECK(late > 0 && solid >= 199 && solid <= 212);
			CHECK(off ? shadow < 150 : shadow > 180);
			CHECK(wait_until([] { return is(draw_at(30, 5, 1), 127, 127, 127); }, 1000)); // and after it
		}
		obs_sceneitem_set_blending_method(item, OBS_BLEND_METHOD_DEFAULT);
		obs_sceneitem_set_transition(item, true, nullptr);
		obs_source_release(fade);
	}

	step("10-bit and HDR canvases mix light: right colours, no dark rim, the brightness that OBS gives white");
	CHECK(set_canvas(VIDEO_FORMAT_P010, VIDEO_CS_709));
	CHECK(wait_until([&] { return sender.was_shown(1); }, 1000));
	check_light(words, item, GS_CS_SRGB_16F);
	CHECK(set_canvas(VIDEO_FORMAT_P010, VIDEO_CS_2100_PQ));
	obs_set_video_levels(200.0f, 1000.0f);
	check_light(words, item, GS_CS_709_EXTENDED);
	check_light(words, item, GS_CS_709_SCRGB); // a window on an HDR screen
	CHECK(set_canvas(VIDEO_FORMAT_NV12, VIDEO_CS_709));
	CHECK(is(draw_at(30, 5, 1), 127, 127, 127)); // the picture is still there

	step("changed parts, of many sizes; what is around them stays");
	CHECK(sender.filled(2, false, 100, 50, 10, 20, {0, 255, 0, 255}));
	CHECK(wait_until([&] { return sender.was_shown(2); }, 1000));
	CHECK(is(draw_at(100, 50, 0), 0, 255, 0) && is(draw_at(109, 69, 0), 0, 255, 0));
	CHECK(is(draw_at(99, 50, 0), 50, 25, 13) && is(draw_at(110, 69, 0), 50, 25, 13) && is(draw_at(100, 49, 0), 50, 25, 13) &&
	      is(draw_at(100, 70, 0), 50, 25, 13));
	CHECK(sender.picture(3, false, 319, 0, 1, 180, [](uint32_t, uint32_t y) { return Rgba{static_cast<uint8_t>(y), 0, 0, 255}; }));
	CHECK(sender.picture(4, false, 0, 179, 319, 1, [](uint32_t x, uint32_t) { return Rgba{0, static_cast<uint8_t>(x / 2), 0, 255}; }));
	CHECK(wait_until([&] { return sender.was_shown(4); }, 1000));
	CHECK(is(draw_at(319, 77, 0), 77, 0, 0) && is(draw_at(200, 179, 0), 0, 100, 0) && is(draw_at(105, 60, 0), 0, 255, 0));

	step("clearing: a part, and everything");
	CHECK(sender.filled(5, false, 100, 50, 10, 20, {}));
	CHECK(wait_until([&] { return sender.was_shown(5); }, 1000));
	CHECK(is(draw_at(105, 60, 1), 255, 255, 255));
	CHECK(sender.filled(6, false, 0, 0, 320, 180, {}));
	CHECK(wait_until([&] { return sender.was_shown(6); }, 1000));
	CHECK(empty());

	step("not shown in any scene: it stays connected, and what comes is there at once");
	obs_sceneitem_set_visible(item, false);
	CHECK(sender.filled(7, false, 0, 0, 320, 180, {9, 9, 9, 255}));
	CHECK(wait_until([&] { return sender.was_shown(7); }, 1000));
	CHECK(empty());
	obs_sceneitem_set_visible(item, true);
	CHECK(is(draw_at(5, 5, 1), 9, 9, 9));

	step("another size");
	CHECK(sender.hello(160, 90));
	CHECK(wait_until([&] { return obs_source_get_width(words) == 160 && obs_source_get_height(words) == 90; }, 1000));
	CHECK(empty());
	CHECK(sender.filled(8, true, 0, 0, 160, 90, {1, 2, 3, 255}));
	CHECK(wait_until([&] { return sender.was_shown(8); }, 1000));
	CHECK(is(draw_at(159, 89, 1), 1, 2, 3) && is(draw_at(160, 89, 1), 255, 255, 255));

	step("the size is kept with the scene");
	{
		obs_source_save(words);
		obs_data_t *d = obs_source_get_settings(words);
		CHECK(obs_data_get_int(d, "last_width") == 160 && obs_data_get_int(d, "last_height") == 90);
		obs_data_set_string(d, "address", "");
		obs_source_t *again = obs_source_create("ntj_network_picture", "again", d, nullptr);
		CHECK(obs_source_get_width(again) == 160 && obs_source_get_height(again) == 90);
		obs_source_release(again);
		obs_data_set_string(d, "address", sender.address().c_str());
		obs_data_release(d);
	}

	step("a broken connection: the picture stays while a new one is made");
	sender.on_receiver([&] {
		sender.hello(160, 90);
		sender.filled(9, true, 0, 0, 160, 90, {4, 5, 6, 255});
	});
	sender.drop();
	bool gap = false;
	CHECK(wait_until([&] {
		const Drawn d = draw_at(5, 5, 1);
		gap = gap || d.r > 200;
		return d.r == 4;
	}, 3000));
	CHECK(!gap);

	step("a copy of the source is the same source: no second connection");
	{
		const int taken = sender.connections;
		obs_source_t *copy = obs_source_duplicate(words, "copy", false);
		CHECK(copy == words);
		obs_source_release(copy);
		obs_scene_t *scenes_copy = obs_scene_duplicate(scene, "copy of the scene", OBS_SCENE_DUP_COPY);
		CHECK(obs_scene_find_source(scenes_copy, "words") != nullptr);
		FakeSender beside(sender); // would take another connection
		sleep_ms(500);
		CHECK(beside.connections == 0 && sender.connections == taken);
		obs_source_remove(obs_scene_get_source(scenes_copy));
		obs_scene_release(scenes_copy);
		CHECK(is(draw_at(5, 5, 1), 4, 5, 6));
	}

	step("two sources with one address, the second one loaded from a saved scene collection");
	{
		FakeSender beside(sender);
		beside.on_receiver([&] {
			beside.hello(160, 90);
			beside.filled(1, true, 0, 0, 160, 90, {40, 50, 60, 255});
		});
		obs_data_t *saved = obs_save_source(words);
		obs_data_set_string(saved, "name", "words again");
		obs_data_erase(saved, "uuid");
		obs_source_t *again = obs_load_source(saved);
		obs_data_release(saved);
		CHECK(again && again != words && obs_source_get_width(again) == 160);
		CHECK(wait_until([&] { return beside.was_shown(1); }, 3000));
		obs_source_t *const before = g_drawn;
		const auto drawn = [&](obs_source_t *s) {
			g_drawn = s;
			const Drawn d = draw_at(5, 5, 1);
			g_drawn = before;
			return d;
		};
		CHECK(is(drawn(words), 4, 5, 6) && is(drawn(again), 40, 50, 60));
		CHECK(beside.filled(2, false, 0, 0, 160, 90, {}));
		CHECK(wait_until([&] { return beside.was_shown(2); }, 1000));
		CHECK(is(drawn(words), 4, 5, 6) && is(drawn(again), 255, 255, 255));
		// One goes, the other one stays.
		obs_source_release(again);
		obs_wait_for_destroy_queue();
		CHECK(wait_until([&] { return !beside.connected; }, 1000));
		sleep_ms(300);
		CHECK(sender.connected && is(drawn(words), 4, 5, 6));
	}

	step("silence: transparent after 3 seconds, and back when the sender is");
	sender.signs = false;
	sleep_ms(2300);
	CHECK(is(draw_at(5, 5, 1), 4, 5, 6));
	sender.on_receiver(nullptr);
	CHECK(becomes_empty(1500));
	sender.signs = true;
	sender.on_receiver([&] {
		sender.hello(160, 90);
		sender.filled(10, true, 0, 0, 160, 90, {7, 7, 7, 255});
	});
	sender.drop();
	CHECK(wait_until([] { return draw_at(5, 5, 1).r == 7; }, 12000));

	step("the program is ended and started again");
	sender.stop_listening();
	CHECK(says(words, "nothing answers at 127.0.0.1"));
	CHECK(becomes_empty(3500));
	CHECK(sender.listen_again());
	CHECK(wait_until([] { return draw_at(5, 5, 1).r == 7; }, 12000));

	step("the address is withdrawn: it says so, the picture goes, and it asks less and less often");
	sender.refuse = 404;
	sender.drop();
	CHECK(says(words, "wrong, or it was withdrawn", 12000));
	CHECK(becomes_empty(3500));
	int before = sender.connections;
	sleep_ms(4000);
	CHECK(sender.connections - before <= 2);
	sender.refuse = 0;
	CHECK(wait_until([] { return draw_at(5, 5, 1).r == 7; }, 12000));

	step("damaged and hostile data: OBS goes on, and nothing of it is drawn");
	const std::string good = make_png(160, 90, [](uint32_t, uint32_t) { return Rgba{250, 0, 0, 255}; });
	std::string cut = good;
	cut.resize(good.size() / 2);
	std::vector<std::string> bad = {
		server_frame(2, picture_message(1, true, 0, 0, 160, 90, cut)),
		server_frame(2, picture_message(1, true, 1, 0, 160, 90, good)),
		server_frame(2, picture_message(1, false, 0, 0, 160, 90, good)),
		std::string("\x82\x7F\x7F\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 10),
		server_frame(1, "{\"hello\":1,\"width\":99999,\"height\":99999}"),
		std::string(5000, '\xFF'),
	};
	for (const std::string &b : bad) {
		sender.on_receiver([&sender, b] {
			sender.hello(160, 90);
			sender.send_raw(b);
		});
		set_address(words, "");
		CHECK(says(words, "Paste the address"));
		before = sender.receivers;
		set_address(words, sender.address());
		CHECK(says(words, "cannot be read"));
		CHECK(empty());
		CHECK(sender.receivers > before);
	}
	const uint32_t frames = obs_get_total_frames();
	sleep_ms(500);
	CHECK(obs_get_total_frames() > frames + 5);

	step("many pictures at once: no more than OBS shows are worked on, and the last one is there");
	sender.on_receiver([&] { sender.hello(160, 90); });
	set_address(words, "");
	CHECK(says(words, "Paste the address"));
	before = sender.receivers;
	set_address(words, sender.address());
	CHECK(wait_until([&] { return sender.receivers > before; }, 3000));
	for (uint32_t i = 1; i <= 90; i++)
		CHECK(sender.filled(i, i == 1, 0, 0, 160, 90, {static_cast<uint8_t>(i), 0, 0, 255}));
	CHECK(wait_until([&] { return sender.was_shown(90); }, 8000));
	CHECK(is(draw_at(5, 5, 1), 90, 0, 0));
	CHECK(says(words, "pictures a second"));

	step("a picture that comes back: not one frame of the old one, however the network and the drawing meet");
	{
		register_busy_source();
		obs_source_t *busy = obs_source_create_private("test_busy", "busy", nullptr);
		obs_add_main_render_callback(look, nullptr);
		uint8_t grey = 90; // is shown now
		for (int round = 0; round < 40; round++) {
			set_address(words, "");
			CHECK(becomes_empty(1000));
			g_unwanted = grey;
			grey = grey == 100 ? 110 : 100;
			sender.on_receiver([&sender, grey, round] {
				sleep_ms(round * 7 % 33); // at another moment of the frame each time
				sender.hello(160, 90);
				sender.filled(1, true, 0, 0, 160, 90, {grey, grey, grey, 255});
			});
			set_address(words, sender.address());
			CHECK(wait_until([&] { return draw_at(5, 5, 1).r == grey; }, 3000));
			g_unwanted = -1;
		}
		obs_remove_main_render_callback(look, nullptr);
		obs_source_release(busy);
		std::printf("    looked at %d frames\n", g_looked.load());
		CHECK(g_looked > 40 && g_busy_ticks > 40);
		CHECK_EQ(g_unwanted_seen.load(), 0);
	}

	step("removed while it connects, and while a picture is on its way");
	const auto released_in = [](obs_source_t *s) {
		obs_weak_source_t *weak = obs_source_get_weak_source(s);
		const auto begin = std::chrono::steady_clock::now();
		obs_source_release(s);
		obs_wait_for_destroy_queue();
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
		obs_weak_source_release(weak);
		return ms;
	};
	obs_source_t *other = make("hangs", "ws://192.0.2.1:8088/x"); // reserved for documents, nobody is there
	sleep_ms(200);
	CHECK(released_in(other) < 700);
	{
		FakeSender second;
		second.mode = FakeSender::Mode::NoAnswer;
		other = make("no answer", second.address());
		CHECK(wait_until([&] { return second.connections == 1; }, 2000));
		CHECK(released_in(other) < 700);
		second.mode = FakeSender::Mode::Good;
		for (int i = 0; i < 5; i++) {
			other = make("busy", second.address());
			CHECK(wait_until([&] { return second.connected.load(); }, 3000));
			second.hello(320, 180);
			second.picture(1, true, 0, 0, 320, 180, ground);
			CHECK(released_in(other) < 700);
			CHECK(wait_until([&] { return !second.connected; }, 1000));
		}
	}

	step("the address, which holds a secret, is in no log line");
	CHECK(logged("[ntj-net-picture] 'words': Receiving 320x180"));
	CHECK(!logged("kept-to-itself"));

	step("OBS closes while it receives and while another one connects");
	obs_source_t *closing = make("closing", "ws://192.0.2.1:8088/x");
	obs_sceneitem_t *closing_item = obs_scene_add(scene, closing);
	obs_source_release(closing);
	const auto begin = std::chrono::steady_clock::now();
	obs_set_output_source(0, nullptr);
	for (obs_sceneitem_t *i : {closing_item, item})
		obs_sceneitem_remove(i);
	for (obs_source_t *s : {words, g_drawn}) { // as OBS's window does; a scene is also held by its canvas
		obs_source_remove(s);
		obs_source_release(s);
	}
	obs_wait_for_destroy_queue();
	CHECK(wait_until([&] { return !sender.connected; }, 2000));
	obs_shutdown();
	CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(4));
	CHECK_EQ(bnum_allocs(), 0L);
	XCloseDisplay(dpy);
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
