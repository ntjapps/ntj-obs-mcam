#include "source.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <graphics/graphics.h>
#include <obs-module.h>
#include <util/platform.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ntj::net {

namespace {

// The last size is kept in the scene, so that the item has its place before the sender is there.
constexpr char kLastWidth[] = "last_width";
constexpr char kLastHeight[] = "last_height";
constexpr char kInfo[] = "info";
constexpr uint64_t kAskAgainNs = 5000000000;    // between two requests for a whole picture that could not be stored
constexpr uint64_t kSettledNs = 300000000;      // a state that goes by at once is not told
constexpr uint64_t kWindowOpenNs = 60000000000; // the properties window is kept up to date this long after it was opened

// How the picture is mixed with what is below it.
//
// The sender has made its picture as nearly all programs do: colours and shadows are mixed as the numbers stand, not
// as light. OBS mixes in one of two ways, and which one is decided by the target that is being drawn on:
// - Ordinary canvas (8 bits, GS_CS_SRGB): both are possible. This source does not set OBS_SOURCE_SRGB, which tells OBS
//   to mix it by the numbers. Shadows and half-transparent edges are then exactly those of the sender. As light, a
//   black shadow of one half over white would come out at 188 and not at 128.
// - HDR and 10-bit canvases (floating point): the numbers in the target are light, so nothing else is possible. The
//   colours must then be turned into light before they are multiplied by the alpha, or white on white gets a dark rim.
//   OBS's own effects have no technique for a picture that was multiplied before, hence this small one.
//
// The texture holds colours that were multiplied by the alpha, since only those can be scaled without dark rims.
const char kLightEffect[] = R"(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float multiplier;

sampler_state linear_clamp {
	Filter   = Linear;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct Corner {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

Corner place(Corner c)
{
	Corner o;
	o.pos = mul(float4(c.pos.xyz, 1.0), ViewProj);
	o.uv = c.uv;
	return o;
}

float light(float v)
{
	return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float4 to_light(Corner c) : TARGET
{
	float4 p = image.Sample(linear_clamp, c.uv);
	float3 straight = (p.a > 0.0) ? saturate(p.rgb / p.a) : float3(0.0, 0.0, 0.0);
	return float4(float3(light(straight.r), light(straight.g), light(straight.b)) * (p.a * multiplier), p.a);
}

technique Draw
{
	pass
	{
		vertex_shader = place(c);
		pixel_shader  = to_light(c);
	}
}
)";

struct Source {
	obs_source_t *const source;
	Client client;
	const std::shared_ptr<int> listed = std::make_shared<int>(); // see g_sources
	uint32_t last_width = 1920, last_height = 1080; // from the scene, until the sender tells its size

	// Only with OBS's graphics.
	gs_texture_t *texture = nullptr; // the picture
	gs_texture_t *upload = nullptr;  // takes one part from memory, to be copied into the picture
	gs_effect_t *light = nullptr;
	bool incomplete = false; // the graphics card did not take a part: a whole picture is to be asked for
	uint64_t asked = 0;

	// Only on the thread that calls video_tick.
	State told = State::NoAddress;
	State seen = State::NoAddress;
	uint64_t seen_since = 0;

	std::atomic<uint64_t> window_opened{0};

	explicit Source(obs_source_t *s) : source(s) {}
};

std::mutex g_mx;
std::vector<Source *> g_sources;

Source &of(void *data)
{
	return *static_cast<Source *>(data);
}

void size_of(const Source &s, uint32_t &width, uint32_t &height)
{
	s.client.size(width, height);
	if (!width || !height) {
		width = s.last_width;
		height = s.last_height;
	}
}

// ------------------------------------------------------------------------------------------------- graphics

#ifdef _WIN32
// The graphics card was lost and OBS has made everything anew: the textures are there, but not what was in them.
void lost_nothing(void *) {}
void lost_rebuilt(void *, void *data)
{
	of(data).client.ask_for_whole();
}
#endif

// OBS's Metal renderer (macOS, only when the user chooses it) copies a part only when it ends before the right and the lower edge
// of the texture that it goes into (seen in the source of OBS 33.0.3). There the texture has one row and one column more than the
// picture; they stay transparent and are not drawn.
uint32_t spare()
{
	return gs_get_device_type() == GS_DEVICE_METAL ? 1 : 0;
}

bool has_size(gs_texture_t *texture, uint32_t width, uint32_t height)
{
	return texture && gs_texture_get_width(texture) == width + spare() && gs_texture_get_height(texture) == height + spare();
}

// OBS can only write a whole texture from memory (Map with WRITE_DISCARD in Direct3D 11: what is not written is lost).
// So a part goes into a texture of about its own size, and the graphics card copies it into the picture.
// False when the picture is not complete afterwards.
bool put(Source &s, const Part &part)
{
	if (!has_size(s.texture, part.picture_width, part.picture_height)) {
		if (!part.whole)
			return false;
		gs_texture_destroy(s.texture);
		const uint32_t w = part.picture_width + spare(), h = part.picture_height + spare();
		// Without content, or Direct3D would keep a copy of it for a lost card, and then show that old picture.
		const std::vector<uint8_t> empty(spare() ? static_cast<size_t>(w) * h * 4 : 0);
		const uint8_t *content = empty.data();
		s.texture = gs_texture_create(w, h, GS_RGBA, 1, spare() ? &content : nullptr, 0);
		if (!s.texture)
			return false;
	}
	const uint32_t have_w = s.upload ? gs_texture_get_width(s.upload) : 0, have_h = s.upload ? gs_texture_get_height(s.upload) : 0;
	// Made anew when it is too small, or so large that writing it costs more than it needs to.
	if (have_w < part.width || have_h < part.height ||
	    static_cast<uint64_t>(have_w) * have_h > 4ull * (part.width + 64) * (part.height + 64)) {
		gs_texture_destroy(s.upload);
		s.upload = gs_texture_create((part.width + 63) & ~63u, (part.height + 63) & ~63u, GS_RGBA, 1, nullptr, GS_DYNAMIC);
		if (!s.upload)
			return false;
	}
	uint8_t *to = nullptr;
	uint32_t line = 0;
	if (!gs_texture_map(s.upload, &to, &line))
		return false;
	const size_t row = static_cast<size_t>(part.width) * 4;
	for (uint32_t y = 0; y < part.height; y++)
		std::copy_n(part.pixels.data() + y * row, row, to + static_cast<size_t>(y) * line);
	gs_texture_unmap(s.upload);
	gs_copy_texture_region(s.texture, part.x, part.y, s.upload, 0, 0, part.width, part.height);
	return true;
}

void tell_changes(Source &s)
{
	const uint64_t now = os_gettime_ns();
	const Status status = s.client.status();
	if (status.state != s.seen) {
		s.seen = status.state;
		s.seen_since = now;
	}
	if (s.seen == s.told || now - s.seen_since < kSettledNs || s.seen == State::Connecting)
		return;
	s.told = s.seen;
	blog(is_problem(s.told) ? LOG_WARNING : LOG_INFO, "[ntj-net-picture] '%s': %s", obs_source_get_name(s.source),
	     status_text(status).c_str());
	// Not for a bad address: it may still be being typed, and drawing the window again takes the keyboard away.
	const uint64_t opened = s.window_opened;
	if (opened && now - opened < kWindowOpenNs && s.told != State::NoAddress && s.told != State::BadAddress)
		obs_source_update_properties(s.source);
}

// Every video frame on OBS's graphics thread, also while the source is not shown. Without a new part it only looks
// at a few numbers.
void tick(void *data, float)
{
	Source &s = of(data);
	try {
		if (s.client.waiting()) {
			Part part;
			// Before it is taken: from then on the texture counts as shown, and nobody may draw the old one.
			obs_enter_graphics();
			if (s.client.take(part))
				s.incomplete = !put(s, part);
			if (s.incomplete) { // rather nothing than words that the sender has cleared
				gs_texture_destroy(s.texture);
				s.texture = nullptr;
			}
			obs_leave_graphics();
		}
		if (s.incomplete && os_gettime_ns() - s.asked > kAskAgainNs) {
			s.asked = os_gettime_ns();
			s.incomplete = false; // a new connection begins with a whole picture, however long it takes to arrive
			s.client.ask_for_whole();
		}
		tell_changes(s);
	} catch (...) {
	}
}

void render(void *data, gs_effect_t *)
{
	Source &s = of(data);
	uint32_t width, height;
	size_of(s, width, height);
	if (!s.client.visible() || !has_size(s.texture, width, height))
		return;

	const enum gs_color_space space = gs_get_color_space();
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (space != GS_CS_SRGB && s.light) {
		effect = s.light;
		gs_effect_set_float(gs_effect_get_param_by_name(effect, "multiplier"),
				    space == GS_CS_709_SCRGB ? obs_get_video_sdr_white_level() / 80.0f : 1.0f);
	}
	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), s.texture);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite_subregion(s.texture, 0, 0, 0, width, height);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous);
}

// It draws itself in any space, so OBS has nothing to convert.
enum gs_color_space color_space(void *, size_t count, const enum gs_color_space *preferred)
{
	return count ? preferred[0] : GS_CS_SRGB;
}

// ------------------------------------------------------------------------------------------------- the source

void update(void *data, obs_data_t *settings)
{
	try {
		of(data).client.set_address(obs_data_get_string(settings, kSettingAddress));
	} catch (...) {
	}
}

// A name lookup that hangs cannot be stopped, and OBS takes the plugin out of memory when it closes. Keep the code then.
void pin_module()
{
#ifdef _WIN32
	HMODULE h = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			   reinterpret_cast<LPCWSTR>(reinterpret_cast<void *>(&pin_module)), &h);
#else
	Dl_info info;
	if (dladdr(reinterpret_cast<void *>(&pin_module), &info) && info.dli_fname)
		dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE);
#endif
}

void destroy(void *data)
{
	Source *s = static_cast<Source *>(data);
	{
		std::lock_guard<std::mutex> lk(g_mx);
		g_sources.erase(std::remove(g_sources.begin(), g_sources.end(), s), g_sources.end());
	}
	if (!s->client.stop()) {
		pin_module();
		blog(LOG_WARNING, "[ntj-net-picture] a connection did not end in time, most likely while it looks up a name; it is left alone");
	}
	obs_enter_graphics();
#ifdef _WIN32
	gs_unregister_loss_callbacks(s);
#endif
	gs_texture_destroy(s->texture);
	gs_texture_destroy(s->upload);
	gs_effect_destroy(s->light);
	obs_leave_graphics();
	delete s;
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	Source *s = nullptr;
	try {
		s = new Source(source);
		const auto side = [&](const char *key, uint32_t &to) {
			const long long v = obs_data_get_int(settings, key);
			if (v >= 1 && v <= kMaxSide)
				to = static_cast<uint32_t>(v);
		};
		side(kLastWidth, s->last_width);
		side(kLastHeight, s->last_height);
		std::lock_guard<std::mutex> lk(g_mx);
		g_sources.push_back(s);
	} catch (...) {
		delete s;
		return nullptr;
	}
	obs_enter_graphics();
	char *error = nullptr;
	s->light = gs_effect_create(kLightEffect, nullptr, &error);
#ifdef _WIN32
	const gs_device_loss callbacks = {lost_nothing, lost_rebuilt, s};
	gs_register_loss_callbacks(&callbacks);
#endif
	obs_leave_graphics();
	if (!s->light)
		blog(LOG_WARNING, "[ntj-net-picture] no effect for HDR canvases, edges may look dark there: %s", error ? error : "");
	bfree(error);
	update(s, settings);
	return s;
}

void save(void *data, obs_data_t *settings)
{
	uint32_t width, height;
	of(data).client.size(width, height);
	if (width && height) {
		obs_data_set_int(settings, kLastWidth, width);
		obs_data_set_int(settings, kLastHeight, height);
	}
}

uint32_t get_width(void *data)
{
	uint32_t width, height;
	size_of(of(data), width, height);
	return width;
}

uint32_t get_height(void *data)
{
	uint32_t width, height;
	size_of(of(data), width, height);
	return height;
}

void show_state(obs_property_t *info, Source &s)
{
	const Status status = s.client.status();
	obs_property_set_description(info, status_text(status).c_str());
	obs_property_text_set_info_type(info, is_problem(status.state) || status.slow_network || status.slow_pc ? OBS_TEXT_INFO_WARNING
														: OBS_TEXT_INFO_NORMAL);
}

bool refresh(obs_properties_t *props, obs_property_t *, void *data)
{
	if (!data)
		return false;
	of(data).window_opened = os_gettime_ns();
	show_state(obs_properties_get(props, kInfo), of(data));
	return true;
}

obs_properties_t *properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *address = obs_properties_add_text(props, kSettingAddress, obs_module_text("NetPicture.Address"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(address, obs_module_text("NetPicture.Address.Hint"));
	obs_property_t *info = obs_properties_add_text(props, kInfo, "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(info, true);
	if (data) {
		of(data).window_opened = os_gettime_ns();
		show_state(info, of(data));
	}
	obs_properties_add_button2(props, "refresh", obs_module_text("Refresh"), refresh, data);
	return props;
}

const char *name(void *)
{
	return obs_module_text("NetPicture");
}

} // namespace

void register_source()
{
	obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.save = save;
	info.get_width = get_width;
	info.get_height = get_height;
	info.get_properties = properties;
	info.video_tick = tick;
	info.video_render = render;
	info.video_get_color_space = color_space;
	info.icon_type = OBS_ICON_TYPE_TEXT;
	obs_register_source(&info);
}

std::vector<Load> loads()
{
	std::lock_guard<std::mutex> lk(g_mx);
	std::vector<Load> all;
	for (const Source *s : g_sources)
		all.push_back(s->client.load());
	return all;
}

} // namespace ntj::net
